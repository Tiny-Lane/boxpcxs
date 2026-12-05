#pragma once

#include <d3d12.h>
#include <algorithm>

namespace pc_compat::binding_common {

// Zero backingBytes means the registry does not know a more restrictive span.
// A known span must never be widened to the native allocation.
[[nodiscard]] inline UINT64 RootBufferRemaining(
    const D3D12_RESOURCE_DESC& desc, UINT64 offset, UINT64 backingBytes,
    UINT64 nativeBaseOffset = 0ull) noexcept
{
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || nativeBaseOffset > desc.Width) return 0ull;
    const UINT64 nativeBytes = desc.Width - nativeBaseOffset;
    const UINT64 limit = backingBytes ? (std::min)(nativeBytes, backingBytes) : nativeBytes;
    return offset < limit ? limit - offset : 0ull;
}

[[nodiscard]] inline bool CanBindRootBuffer(
    D3D12_ROOT_PARAMETER_TYPE type, const D3D12_RESOURCE_DESC& desc,
    UINT64 offset, UINT64 backingBytes, UINT64 minCbvBytes, UINT64 nativeBaseOffset = 0ull) noexcept
{
    const UINT64 remaining = RootBufferRemaining(desc, offset, backingBytes, nativeBaseOffset);
    if (remaining == 0ull) return false;
    // The desktop root descriptor takes a native GPU VA. Its alignment can
    // differ from that of the title address or the offset within its window.
    const UINT64 nativeOffset = nativeBaseOffset + offset;
    switch (type) {
    case D3D12_ROOT_PARAMETER_TYPE_CBV:
        return remaining >= minCbvBytes && nativeOffset % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT == 0ull;
    case D3D12_ROOT_PARAMETER_TYPE_SRV:
        return remaining >= sizeof(UINT) && nativeOffset % sizeof(UINT) == 0ull &&
            (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0;
    case D3D12_ROOT_PARAMETER_TYPE_UAV:
        return remaining >= sizeof(UINT) && nativeOffset % sizeof(UINT) == 0ull &&
            (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    default:
        return false;
    }
}

} // namespace pc_compat::binding_common
