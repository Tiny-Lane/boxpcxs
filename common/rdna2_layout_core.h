#pragma once

#include "../xg_xs/rdna2_tiling.h"
#include <bit>
#include <cstdint>

namespace rdna2 {

// Layout math shared by XG's public metadata and D3D12's transfer windows.
// A nominal tail offset is not necessarily a safe start of a physical copy.
constexpr UINT mipElements(UINT dimension, UINT level, UINT texels) noexcept {
    const UINT shifted = level < 32u ? dimension >> level : 0u;
    return ((shifted ? shifted : 1u) + texels - 1u) / texels;
}

struct TiledMipStorage {
    UINT pitchElements = 0u;
    UINT paddedHeight = 0u;
    MipTailLocation tailLocation{};
    size_t offsetBytes = 0u;
    size_t nominalSliceBytes = 0u;
};
struct TiledMipChain {
    MipTailPlan tail{};
    TiledMipStorage mips[XG_MAX_MIPS]{};
    size_t slabStrideBytes = 0u;
};

// Inputs have already been validated by the respective descriptor frontends.
// For thick layouts a slab spans blockD depth slices.
constexpr TiledMipChain planTiledMipChain(
    UINT levels, UINT width, UINT height, Format format,
    UINT blockW, UINT blockH, UINT blockD, bool thick, bool volume,
    XG_SWIZZLE_MODE mode) noexcept
{
    TiledMipChain result{};
    UINT paddedW[XG_MAX_MIPS]{}, paddedH[XG_MAX_MIPS]{};
    for (UINT level = 0u; level < levels; ++level) {
        paddedW[level] = paddedMipElements(width, level, format.texels);
        paddedH[level] = paddedMipElements(height, level, format.texels);
    }
    const size_t tileBytes = size_t(blockW) * blockH * blockD * format.bytes;
    const UINT blockLog2 = static_cast<UINT>(std::countr_zero(tileBytes));
    const UINT bpeShift = static_cast<UINT>(std::countr_zero(format.bytes));
    result.tail = planMipTail(levels, paddedW, paddedH, blockLog2, blockW, blockH,
                              bpeShift, thick, volume, mode);
    size_t cursor = 0u;
    if (result.tail.first < levels) {
        cursor = tileBytes;
        UINT pitch = result.tail.width, heightElements = result.tail.height;
        for (UINT level = result.tail.first; level < levels; ++level) {
            auto& mip = result.mips[level];
            mip.pitchElements = pitch;
            mip.paddedHeight = heightElements;
            mip.tailLocation = mipTailLocation(result.tail, level, blockLog2, bpeShift);
            mip.offsetBytes = mip.tailLocation.offsetBytes;
            mip.nominalSliceBytes = size_t(pitch) * heightElements * format.bytes;
            pitch = (pitch >> 1u) > result.tail.microW ? pitch >> 1u : result.tail.microW;
            heightElements = (heightElements >> 1u) > result.tail.microH
                ? heightElements >> 1u : result.tail.microH;
        }
    }
    for (UINT i = result.tail.first; i > 0u; --i) {
        const UINT level = i - 1u;
        auto& mip = result.mips[level];
        const UINT w = levels == 1u ? mipElements(width, level, format.texels) : paddedW[level];
        const UINT h = levels == 1u ? mipElements(height, level, format.texels) : paddedH[level];
        mip.pitchElements = static_cast<UINT>(align(w, blockW));
        mip.paddedHeight = static_cast<UINT>(align(h, blockH));
        mip.offsetBytes = cursor;
        mip.nominalSliceBytes = size_t(mip.pitchElements) * mip.paddedHeight * format.bytes;
        cursor += mip.nominalSliceBytes * blockD;
    }
    result.slabStrideBytes = cursor;
    return result;
}

} // namespace rdna2
