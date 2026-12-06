#pragma once

#include "scarlett_buffer_alias_layout.h"

#include <d3d12.h>
#include <unordered_map>
#include <utility>

namespace pc_compat {

struct WritableBufferTileLayout {
    std::vector<UINT64> nativeOrigins;
    std::vector<UINT> heapTileOffsets;
    UINT uniqueTileCount = 0u;
};

// Give each window a linear virtual range and assign one heap tile to each
// physical tile. A window can cross several physical runs, but D3D12 cannot
// assemble one 64 KiB virtual tile from independently mapped 4 KiB pieces.
// Keep the result unpublished until the caller validates its physical lease.
inline HRESULT BuildWritableBufferTileLayout(std::span<const WritableBufferAliasWindow> windows,
    WritableBufferTileLayout& out) noexcept
try
{
    if (windows.empty()) return E_INVALIDARG;
    constexpr UINT64 pageBytes = 4096ull;
    constexpr UINT64 tileBytes = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
    constexpr UINT64 tileMask = tileBytes - 1ull;
    const auto firstByte = [](const XMemCompatPhysicalLayoutSpan& span) noexcept {
        return span.firstPfn * pageBytes + (span.cpuVa & (pageBytes - 1ull));
    };
    WritableBufferTileLayout result;
    result.nativeOrigins.reserve(windows.size());
    std::unordered_map<UINT64, UINT> tileByPhysical;
    for (const auto& window : windows) {
        if (!window.logicalBytes || window.spans.empty()) return E_INVALIDARG;
        const auto virtualBase = static_cast<UINT64>(result.heapTileOffsets.size()) * tileBytes;
        const auto firstOffset = firstByte(window.spans.front()) & tileMask;
        if (window.logicalBytes > UINT64_MAX - virtualBase - firstOffset) return E_BOUNDS;
        const UINT64 virtualOrigin = virtualBase + firstOffset;
        const UINT64 virtualLimit = virtualOrigin + window.logicalBytes;
        if ((virtualLimit - 1ull) / tileBytes >= UINT_MAX) return E_BOUNDS;
        result.nativeOrigins.push_back(virtualOrigin);

        UINT64 covered = 0ull;
        for (const auto& span : window.spans) {
            if (span.sourceOffset >= window.logicalBytes) break;
            if (span.sourceOffset != covered || !span.bytes || !span.firstPfn || !span.cpuVa ||
                span.firstPfn > UINT64_MAX / pageBytes) return DXGI_ERROR_UNSUPPORTED;
            UINT64 physical = firstByte(span);
            UINT64 virtualAddress = virtualOrigin + covered;
            UINT64 bytes = (std::min)(span.bytes, window.logicalBytes - covered);
            if ((physical & tileMask) != (virtualAddress & tileMask) || bytes - 1ull > UINT64_MAX - physical) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            covered += bytes;
            while (bytes) {
                const UINT64 physicalTile = physical / tileBytes;
                const auto slot = tileByPhysical.try_emplace(physicalTile, result.uniqueTileCount);
                if (slot.second) ++result.uniqueTileCount;
                const auto virtualTile = static_cast<size_t>(virtualAddress / tileBytes);
                if (virtualTile == result.heapTileOffsets.size()) {
                    result.heapTileOffsets.push_back(slot.first->second);
                } else if (result.heapTileOffsets[virtualTile] != slot.first->second) {
                    return DXGI_ERROR_UNSUPPORTED;
                }
                const UINT64 step = (std::min)(bytes, tileBytes - (virtualAddress & tileMask));
                virtualAddress += step;
                physical += step;
                bytes -= step;
            }
        }
        if (covered != window.logicalBytes) return DXGI_ERROR_UNSUPPORTED;
    }
    out = std::move(result);
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
catch (const std::length_error&) { return E_OUTOFMEMORY; }

} // namespace pc_compat
