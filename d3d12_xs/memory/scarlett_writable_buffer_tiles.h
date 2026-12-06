#pragma once

#include "scarlett_buffer_alias_layout.h"

#include <d3d12.h>
#include <algorithm>
#include <vector>

namespace pc_compat {

struct WritableBufferTileLayout {
    static constexpr UINT64 TileBytes = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;

    std::vector<UINT64> nativeOrigins;
    std::vector<UINT> heapTileOffsets;
    UINT uniqueTileCount = 0u;
    std::vector<UINT> aliasStarts;
    std::vector<UINT> aliasTiles;

    UINT64 StorageBytes() const noexcept { return UINT64{uniqueTileCount} * TileBytes; }
    UINT64 NativeBytes() const noexcept { return heapTileOffsets.size() * TileBytes; }

    // Compare the physical byte sequence, not just the first tile. Two views
    // can share the first tile and diverge at the next mapping boundary.
    bool MapsSameStorage(UINT64 first, UINT64 second, UINT64 bytes) const noexcept
    {
        const UINT64 lastStart = (std::max)(first, second);
        if (!bytes || lastStart >= NativeBytes() || bytes > NativeBytes() - lastStart ||
            first % TileBytes != second % TileBytes) return false;
        const UINT64 firstTile = first / TileBytes;
        const UINT64 secondTile = second / TileBytes;
        const UINT64 tiles = (first % TileBytes + bytes - 1ull) / TileBytes + 1ull;
        return std::equal(heapTileOffsets.begin() + firstTile, heapTileOffsets.begin() + firstTile + tiles,
            heapTileOffsets.begin() + secondTile);
    }

    bool OverlapsStorage(UINT64 begin, UINT64 end, UINT64 otherBegin, UINT64 otherEnd) const noexcept
    {
        end = (std::min)(end, NativeBytes());
        otherEnd = (std::min)(otherEnd, NativeBytes());
        if (begin >= end || otherBegin >= otherEnd) return false;
        while (begin < end) {
            const UINT64 inTile = begin % TileBytes;
            const UINT64 bytes = (std::min)(end - begin, TileBytes - inTile);
            const size_t tile = heapTileOffsets[begin / TileBytes];
            for (UINT i = aliasStarts[tile]; i < aliasStarts[tile + 1u]; ++i) {
                const UINT64 alias = UINT64{aliasTiles[i]} * TileBytes + inTile;
                if (alias < otherEnd && otherBegin < alias + bytes) return true;
            }
            begin += bytes;
        }
        return false;
    }

    // The first virtual tiles address the heap in order. Internal copies use
    // this view so each physical byte appears once regardless of title aliases.
    template <typename Visit>
    void VisitStorageRanges(UINT64 begin, UINT64 end, Visit&& visit) const
    {
        end = (std::min)(end, NativeBytes());
        while (begin < end) {
            const size_t tile = static_cast<size_t>(begin / TileBytes);
            const UINT64 inTile = begin % TileBytes;
            const UINT64 storage = UINT64{heapTileOffsets[tile]} * TileBytes + inTile;
            UINT64 bytes = (std::min)(end - begin, TileBytes - inTile);
            for (size_t next = tile + 1u; begin + bytes < end &&
                    heapTileOffsets[next] == UINT64{heapTileOffsets[tile]} + (next - tile); ++next) {
                bytes += (std::min)(end - begin - bytes, TileBytes);
            }
            visit(begin, storage, bytes);
            begin += bytes;
        }
    }

    template <typename Visit>
    void VisitAliasedRanges(UINT64 begin, UINT64 end, Visit&& visit) const
    {
        VisitStorageRanges(begin, end, [&](UINT64, UINT64 storage, UINT64 bytes) {
            const UINT64 limit = storage + bytes;
            while (storage < limit) {
                const auto tile = static_cast<size_t>(storage / TileBytes);
                const UINT64 inTile = storage % TileBytes;
                const UINT64 part = (std::min)(limit - storage, TileBytes - inTile);
                for (UINT i = aliasStarts[tile]; i < aliasStarts[tile + 1u]; ++i) {
                    const UINT64 alias = UINT64{aliasTiles[i]} * TileBytes + inTile;
                    visit(alias, alias + part);
                }
                storage += part;
            }
        });
    }
};

// Give each window a linear virtual range and assign one heap tile to each
// physical tile. A window can cross several physical runs, but D3D12 cannot
// assemble one 64 KiB virtual tile from independently mapped 4 KiB pieces.
// Keep the result unpublished until the caller validates its physical lease.
HRESULT BuildWritableBufferTileLayout(std::span<const WritableBufferAliasWindow> windows,
    WritableBufferTileLayout& out) noexcept;

} // namespace pc_compat
