#pragma once

#include "layout_core.h"

namespace rdna2 {

template <bool Into>
using TiledBytePtr = std::conditional_t<Into, std::byte*, const std::byte*>;

template <bool Into>
using LinearBytePtr = std::conditional_t<Into, const std::byte*, std::byte*>;

inline void convertB4G4R4A4ToR8G8B8A8(uint16_t packed, std::byte* dstRgba) noexcept {
    const uint8_t b4 = static_cast<uint8_t>((packed >> 0u) & 0xFu);
    const uint8_t g4 = static_cast<uint8_t>((packed >> 4u) & 0xFu);
    const uint8_t r4 = static_cast<uint8_t>((packed >> 8u) & 0xFu);
    const uint8_t a4 = static_cast<uint8_t>((packed >> 12u) & 0xFu);
    dstRgba[0] = static_cast<std::byte>((r4 << 4u) | r4);
    dstRgba[1] = static_cast<std::byte>((g4 << 4u) | g4);
    dstRgba[2] = static_cast<std::byte>((b4 << 4u) | b4);
    dstRgba[3] = static_cast<std::byte>((a4 << 4u) | a4);
}

namespace transfer_detail {

inline constexpr bool validateLinearSpan(
    UINT widthElements, UINT heightElements, UINT depthSlices,
    UINT elemBytes, size_t rowPitchBytes, size_t slicePitchBytes,
    size_t capacityBytes) noexcept
{
    if (widthElements == 0u || heightElements == 0u || depthSlices == 0u || elemBytes == 0u) {
        return false;
    }
    if (static_cast<size_t>(widthElements) > SIZE_MAX / elemBytes) {
        return false;
    }
    const size_t rowBytes = static_cast<size_t>(widthElements) * elemBytes;
    if (rowPitchBytes < rowBytes) {
        return false;
    }
    if (static_cast<size_t>(heightElements - 1u) > SIZE_MAX / rowPitchBytes) {
        return false;
    }
    const size_t lastRowOff = static_cast<size_t>(heightElements - 1u) * rowPitchBytes;
    if (rowBytes > SIZE_MAX - lastRowOff) {
        return false;
    }
    if (depthSlices > 1u && slicePitchBytes > SIZE_MAX / static_cast<size_t>(depthSlices - 1u)) {
        return false;
    }
    const size_t lastSliceOff = (depthSlices > 1u)
        ? static_cast<size_t>(depthSlices - 1u) * slicePitchBytes
        : 0u;
    if (lastRowOff + rowBytes > SIZE_MAX - lastSliceOff) {
        return false;
    }
    return (lastSliceOff + lastRowOff + rowBytes) <= capacityBytes;
}

} // namespace transfer_detail

struct LinearTransferDesc {
    UINT widthElements = 0u;
    UINT heightElements = 0u;
    UINT depthSlices = 1u;
    UINT srcElemBytes = 0u;
    UINT linearElemBytes = 0u;
    size_t tiledRowPitchBytes = 0u;
    size_t tiledSliceStrideBytes = 0u;
    size_t linearRowPitchBytes = 0u;
    size_t linearSlicePitchBytes = 0u;
    size_t tiledCapacityBytes = SIZE_MAX;
    size_t linearCapacityBytes = SIZE_MAX;
};

// Trivial locals only (no C++ destructors or allocations), safe under MSVC SEH.
template <bool Into, bool ExpandB4G4R4A4 = false>
bool transferLinearSubresource(
    const LinearTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept;

struct Tiled2DTransferDesc {
    UINT widthElements = 0u;
    UINT heightElements = 0u;
    UINT depthSlices = 1u;
    UINT pitchElements = 0u;
    UINT paddedHeightElements = 0u;
    UINT linearElemBytes = 0u;
    size_t tiledSliceStrideBytes = 0u;
    size_t tiledSliceLimitBytes = SIZE_MAX;
    size_t tiledCapacityBytes = SIZE_MAX;
    size_t tailBaseBytes = 0u;
    size_t linearRowPitchBytes = 0u;
    size_t linearSlicePitchBytes = 0u;
    size_t linearCapacityBytes = SIZE_MAX;
    UINT tailX = 0u;
    UINT tailY = 0u;
    bool inMipTail = false;
};

template <bool Into, bool ExpandB4G4R4A4 = false>
bool transferTiled2DSubresource(
    const FastPattern2D& pat,
    const Tiled2DTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept;

struct Tiled3DTransferDesc {
    UINT widthElements = 0u;
    UINT heightElements = 0u;
    UINT depthSlices = 1u;
    UINT pitchElements = 0u;
    UINT paddedHeightElements = 0u;
    UINT paddedDepth = 0u;
    UINT linearElemBytes = 0u;
    size_t tiledSlabStrideBytes = 0u;
    size_t tiledSlabLimitBytes = SIZE_MAX;
    size_t tiledCapacityBytes = SIZE_MAX;
    size_t linearRowPitchBytes = 0u;
    size_t linearSlicePitchBytes = 0u;
    size_t linearCapacityBytes = SIZE_MAX;
    UINT tailX = 0u;
    UINT tailY = 0u;
    bool inMipTail = false;
};


template <bool Into, bool ExpandB4G4R4A4 = false>
bool transferTiled3DSubresource(
    const FastPattern3D& pat,
    const Tiled3DTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept;

struct XorTransferDesc {
    UINT widthElements = 0u;
    UINT heightElements = 0u;
    UINT depthSlices = 1u;
    UINT pitchElements = 0u;
    UINT tileW = 0u;
    UINT tileH = 0u;
    UINT tileD = 1u;
    size_t tileBytes = 0u;
    UINT srcElemBytes = 0u;
    UINT linearElemBytes = 0u;
    size_t tiledSlabStrideBytes = 0u;
    size_t tiledSlabLimitBytes = SIZE_MAX;
    size_t tiledCapacityBytes = SIZE_MAX;
    size_t linearRowPitchBytes = 0u;
    size_t linearSlicePitchBytes = 0u;
    size_t linearCapacityBytes = SIZE_MAX;
    UINT arraySlice = 0u;
    UINT tailX = 0u;
    UINT tailY = 0u;
    bool volume = false;
    bool inMipTail = false;
};


template <bool Into, bool ExpandB4G4R4A4 = false>
bool transferXorSubresource(
    const XorEquation& eq,
    const XorTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept;

} // namespace rdna2
