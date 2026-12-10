#include "transfer.h"
#include "rdna2_fast_transfer.h"

namespace rdna2 {
namespace transfer_detail {

template <bool Into, bool ExpandB4G4R4A4>
__forceinline void copyElement(TiledBytePtr<Into> tiledBase, LinearBytePtr<Into> linearBase,
                               size_t tiledOff, size_t linearOff, UINT srcBpe) noexcept {
    if constexpr (!Into && ExpandB4G4R4A4) {
        uint16_t packed = 0u;
        std::memcpy(&packed, tiledBase + tiledOff, sizeof(packed));
        convertB4G4R4A4ToR8G8B8A8(packed, linearBase + linearOff);
    } else {
        switch (srcBpe) {
        case 1u:  copyFixed<Into, 1u>(tiledBase, linearBase, tiledOff, linearOff); break;
        case 2u:  copyFixed<Into, 2u>(tiledBase, linearBase, tiledOff, linearOff); break;
        case 4u:  copyFixed<Into, 4u>(tiledBase, linearBase, tiledOff, linearOff); break;
        case 8u:  copyFixed<Into, 8u>(tiledBase, linearBase, tiledOff, linearOff); break;
        case 16u: copyFixed<Into, 16u>(tiledBase, linearBase, tiledOff, linearOff); break;
        default:
            if constexpr (Into) {
                std::memcpy(tiledBase + tiledOff, linearBase + linearOff, srcBpe);
            } else {
                std::memcpy(linearBase + linearOff, tiledBase + tiledOff, srcBpe);
            }
            break;
        }
    }
}

// Overflow-checked validation of a 2D/3D linear buffer footprint.

// Advance by whole physical slabs; reserve only the active window of the
// last slab so mip chains and guard pages between slabs are never touched.
inline bool validateTiledSpan(size_t count, size_t stride, size_t bytes, size_t capacity) noexcept
{
    return count && bytes && (count == 1u ||
        (stride >= bytes && stride <= (SIZE_MAX - bytes) / (count - 1u))) &&
        (count - 1u) * stride + bytes <= capacity;
}

inline size_t tileRowSpan(UINT width, UINT height, UINT pitch,
                          UINT tileW, UINT tileH, size_t tileBytes,
                          bool tail, UINT tailX, UINT tailY) noexcept
{
    if (tail) return width <= tileW && height <= tileH &&
        tailX <= tileW - width && tailY <= tileH - height ? tileBytes : 0u;
    if (pitch < width || (pitch & (tileW - 1u)) != 0u) return 0u;
    const size_t tilesX = pitch / tileW;
    const size_t tilesY = (static_cast<size_t>(height) + tileH - 1u) / tileH;
    if (tilesX == 0u || tilesY > SIZE_MAX / tilesX || tilesX * tilesY > SIZE_MAX / tileBytes)
        return 0u;
    return tilesX * tilesY * tileBytes;
}

inline bool validPaddedHeight(UINT height, UINT padded, UINT tileHeight) noexcept
{
    return padded == 0u || (padded >= height && (padded & (tileHeight - 1u)) == 0u);
}

inline bool validTransferElements(UINT tiledBytes, UINT linearBytes, bool expand) noexcept
{
    return expand ? tiledBytes == 2u && linearBytes == 4u : tiledBytes == linearBytes;
}

// Additive addressing is separable on X and Y. Evaluate each axis once to
// bound all active elements before touching a compact 2D mip-tail window.
inline bool validateCompactTail(const FastPattern2D& pat, const Tiled2DTransferDesc& d) noexcept
{
    UINT minX = UINT_MAX, maxX = 0u, minY = UINT_MAX, maxY = 0u;
    for (UINT x = 0u; x < d.widthElements; ++x) {
        const UINT offset = pat.xByte[d.tailX + x];
        minX = (std::min)(minX, offset);
        maxX = (std::max)(maxX, offset);
    }
    for (UINT y = 0u; y < d.heightElements; ++y) {
        const UINT offset = pat.yByte[d.tailY + y];
        minY = (std::min)(minY, offset);
        maxY = (std::max)(maxY, offset);
    }
    if (minX + minY < d.tailBaseBytes) return false;
    const size_t span = maxX + maxY - d.tailBaseBytes + pat.bpe;
    return span <= d.tiledSliceLimitBytes &&
        validateTiledSpan(d.depthSlices, d.tiledSliceStrideBytes, span, d.tiledCapacityBytes);
}

template <bool Into, bool Expand, class Offset>
void copyElements(UINT width, UINT height, UINT depth, UINT sourceBytes, UINT linearBytes,
                  size_t rowPitch, size_t slicePitch, TiledBytePtr<Into> tiled,
                  LinearBytePtr<Into> linear, Offset offset) noexcept
{
    for (UINT z = 0u; z < depth; ++z) {
        for (UINT y = 0u; y < height; ++y) {
            const size_t linearRow = size_t(z) * slicePitch + size_t(y) * rowPitch;
            const auto tiledRowOffset = offset(y, z);
            for (UINT x = 0u; x < width; ++x) {
                copyElement<Into, Expand>(tiled, linear, tiledRowOffset(x),
                    linearRow + size_t(x) * linearBytes, sourceBytes);
            }
        }
    }
}

} // namespace transfer_detail

template <bool Into, bool ExpandB4G4R4A4>
bool transferLinearSubresource(
    const LinearTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept
{
    static_assert(!(Into && ExpandB4G4R4A4), "B4G4R4A4 expansion is only valid when detiling");
    if (!tiledBase || !linearBase) return false;
    if constexpr (ExpandB4G4R4A4) {
        if (d.srcElemBytes != 2u || d.linearElemBytes != 4u) return false;
    } else {
        if (d.srcElemBytes != d.linearElemBytes) return false;
    }
    if (!transfer_detail::validateLinearSpan(
            d.widthElements, d.heightElements, d.depthSlices,
            d.srcElemBytes, d.tiledRowPitchBytes, d.tiledSliceStrideBytes, d.tiledCapacityBytes) ||
        !transfer_detail::validateLinearSpan(
            d.widthElements, d.heightElements, d.depthSlices,
            d.linearElemBytes, d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearCapacityBytes)) {
        return false;
    }

    const size_t srcRowBytes = static_cast<size_t>(d.widthElements) * d.srcElemBytes;
    if constexpr (!ExpandB4G4R4A4) {
        const bool tightRows = (d.linearRowPitchBytes == srcRowBytes && d.tiledRowPitchBytes == srcRowBytes);
        if (tightRows) {
            const size_t activeSliceBytes = static_cast<size_t>(d.heightElements) * srcRowBytes;
            if (d.depthSlices == 1u ||
                (d.linearSlicePitchBytes == activeSliceBytes &&
                 d.tiledSliceStrideBytes == activeSliceBytes)) {
                const size_t totalBytes = static_cast<size_t>(d.depthSlices) * activeSliceBytes;
                if constexpr (Into) {
                    std::memcpy(tiledBase, linearBase, totalBytes);
                } else {
                    std::memcpy(linearBase, tiledBase, totalBytes);
                }
                return true;
            }
            for (UINT z = 0u; z < d.depthSlices; ++z) {
                const size_t tiledOff = static_cast<size_t>(z) * d.tiledSliceStrideBytes;
                const size_t linearOff = static_cast<size_t>(z) * d.linearSlicePitchBytes;
                if constexpr (Into) {
                    std::memcpy(tiledBase + tiledOff, linearBase + linearOff, activeSliceBytes);
                } else {
                    std::memcpy(linearBase + linearOff, tiledBase + tiledOff, activeSliceBytes);
                }
            }
            return true;
        }
        for (UINT z = 0u; z < d.depthSlices; ++z) {
            const size_t tiledSlice = static_cast<size_t>(z) * d.tiledSliceStrideBytes;
            const size_t linearSlice = static_cast<size_t>(z) * d.linearSlicePitchBytes;
            for (UINT y = 0u; y < d.heightElements; ++y) {
                const size_t tiledOff = tiledSlice + static_cast<size_t>(y) * d.tiledRowPitchBytes;
                const size_t linearOff = linearSlice + static_cast<size_t>(y) * d.linearRowPitchBytes;
                if constexpr (Into) {
                    std::memcpy(tiledBase + tiledOff, linearBase + linearOff, srcRowBytes);
                } else {
                    std::memcpy(linearBase + linearOff, tiledBase + tiledOff, srcRowBytes);
                }
            }
        }
        return true;
    } else {
        for (UINT z = 0u; z < d.depthSlices; ++z) {
            const size_t tiledSlice = static_cast<size_t>(z) * d.tiledSliceStrideBytes;
            const size_t linearSlice = static_cast<size_t>(z) * d.linearSlicePitchBytes;
            for (UINT y = 0u; y < d.heightElements; ++y) {
                const size_t tiledRow = tiledSlice + static_cast<size_t>(y) * d.tiledRowPitchBytes;
                const size_t linearRow = linearSlice + static_cast<size_t>(y) * d.linearRowPitchBytes;
                for (UINT x = 0u; x < d.widthElements; ++x) {
                    transfer_detail::copyElement<false, true>(
                        tiledBase, linearBase,
                        tiledRow + static_cast<size_t>(x) * 2u,
                        linearRow + static_cast<size_t>(x) * 4u, 2u);
                }
            }
        }
        return true;
    }
}

template <bool Into, bool ExpandB4G4R4A4>
bool transferTiled2DSubresource(
    const FastPattern2D& pat,
    const Tiled2DTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept
{
    static_assert(!(Into && ExpandB4G4R4A4));
    using namespace transfer_detail;
    if (!tiledBase || !linearBase || !pat.tileW || !pat.tileH || !pat.tileBytes ||
        !validTransferElements(pat.bpe, d.linearElemBytes, ExpandB4G4R4A4) ||
        !validateLinearSpan(d.widthElements, d.heightElements, d.depthSlices, d.linearElemBytes,
            d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearCapacityBytes)) {
        return false;
    }
    const size_t sliceBytes = tileRowSpan(d.widthElements, d.heightElements, d.pitchElements,
        pat.tileW, pat.tileH, pat.tileBytes, d.inMipTail, d.tailX, d.tailY);
    if (!sliceBytes) return false;

    // Tail windows may begin inside the tile and may omit unrelated data.
    // A SIMD kernel based at the whole tile is valid only when all of it is accessible.
    const bool hasFullSlices = d.tailBaseBytes == 0u && sliceBytes <= d.tiledSliceLimitBytes &&
        validateTiledSpan(d.depthSlices, d.tiledSliceStrideBytes, sliceBytes, d.tiledCapacityBytes);
    if (d.inMipTail && !hasFullSlices) {
        if (!validateCompactTail(pat, d)) return false;
    } else if (!hasFullSlices || (!d.inMipTail &&
               !validPaddedHeight(d.heightElements, d.paddedHeightElements, pat.tileH))) {
        return false;
    }

    if constexpr (!ExpandB4G4R4A4) {
        if (hasFullSlices) {
            fast_transfer::transferTiled2DFast<Into>(pat, d, tiledBase, linearBase);
            return true;
        }
    }
    copyElements<Into, ExpandB4G4R4A4>(
        d.widthElements, d.heightElements, d.depthSlices, pat.bpe, d.linearElemBytes,
        d.linearRowPitchBytes, d.linearSlicePitchBytes, tiledBase, linearBase, [&](UINT y, UINT z) {
            const size_t slice = size_t(z) * d.tiledSliceStrideBytes;

            const size_t tilesX = d.pitchElements >> pat.xShift;
            const size_t row = slice + (d.inMipTail ? pat.yByte[d.tailY + y] :
                size_t(y >> pat.yShift) * tilesX * pat.tileBytes + pat.yByte[y & pat.yMask]);
            return [&, row](UINT x) {
                return d.inMipTail ? row + pat.xByte[d.tailX + x] - d.tailBaseBytes :
                    row + size_t(x >> pat.xShift) * pat.tileBytes + pat.xByte[x & pat.xMask];
            };
        });
    return true;
}

template <bool Into, bool ExpandB4G4R4A4>
bool transferTiled3DSubresource(
    const FastPattern3D& pat,
    const Tiled3DTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept
{
    static_assert(!(Into && ExpandB4G4R4A4));
    using namespace transfer_detail;
    if (!tiledBase || !linearBase || !pat.tileW || !pat.tileH || !pat.tileD || !pat.tileBytes ||
        !validTransferElements(pat.bpe, d.linearElemBytes, ExpandB4G4R4A4) ||
        (d.paddedDepth && d.paddedDepth < d.depthSlices) ||
        !validateLinearSpan(d.widthElements, d.heightElements, d.depthSlices, d.linearElemBytes,
            d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearCapacityBytes)) {
        return false;
    }
    const size_t slabBytes = tileRowSpan(d.widthElements, d.heightElements, d.pitchElements,
        pat.tileW, pat.tileH, pat.tileBytes, d.inMipTail, d.tailX, d.tailY);
    if ((!d.inMipTail && !validPaddedHeight(d.heightElements, d.paddedHeightElements, pat.tileH)) ||
        slabBytes > d.tiledSlabLimitBytes ||
        !validateTiledSpan(computeTotalSlabs(d.depthSlices, pat.tileD),
            d.tiledSlabStrideBytes, slabBytes, d.tiledCapacityBytes)) {
        return false;
    }

    if constexpr (!ExpandB4G4R4A4) {
        fast_transfer::transferTiled3DFast<Into>(pat, d, tiledBase, linearBase);
    } else {
        copyElements<Into, ExpandB4G4R4A4>(
            d.widthElements, d.heightElements, d.depthSlices, pat.bpe, d.linearElemBytes,
            d.linearRowPitchBytes, d.linearSlicePitchBytes, tiledBase, linearBase, [&](UINT y, UINT z) {
                const size_t slab = size_t(z >> pat.zShift) * d.tiledSlabStrideBytes + pat.zByte[z & pat.zMask];
                const size_t tilesX = d.pitchElements >> pat.xShift;
                const size_t row = slab + (d.inMipTail ? pat.yByte[d.tailY + y] :
                    size_t(y >> pat.yShift) * tilesX * pat.tileBytes + pat.yByte[y & pat.yMask]);
                return [&, row](UINT x) {
                    return d.inMipTail ? row + pat.xByte[d.tailX + x] :
                        row + size_t(x >> pat.xShift) * pat.tileBytes + pat.xByte[x & pat.xMask];
                };
            });
    }
    return true;
}

template <bool Into, bool ExpandB4G4R4A4>
bool transferXorSubresource(
    const XorEquation& eq,
    const XorTransferDesc& d,
    TiledBytePtr<Into> tiledBase,
    LinearBytePtr<Into> linearBase) noexcept
{
    static_assert(!(Into && ExpandB4G4R4A4));
    using namespace transfer_detail;
    const auto* fast = fast_transfer::fastXorFor(&eq);
    if (!tiledBase || !linearBase || !fast || fast->bpe != d.srcElemBytes ||
        fast->tileW != d.tileW || fast->tileH != d.tileH || fast->tileD != d.tileD ||
        fast->tileBytes != d.tileBytes ||
        !validTransferElements(d.srcElemBytes, d.linearElemBytes, ExpandB4G4R4A4) ||
        (!d.volume && d.depthSlices != 1u) ||
        !validateLinearSpan(d.widthElements, d.heightElements, d.depthSlices, d.linearElemBytes,
            d.linearRowPitchBytes, d.linearSlicePitchBytes, d.linearCapacityBytes)) {
        return false;
    }
    const size_t slabBytes = tileRowSpan(d.widthElements, d.heightElements, d.pitchElements,
        d.tileW, d.tileH, d.tileBytes, d.inMipTail, d.tailX, d.tailY);
    if (slabBytes > d.tiledSlabLimitBytes ||
        !validateTiledSpan(computeTotalSlabs(d.depthSlices, d.tileD),
            d.tiledSlabStrideBytes, slabBytes, d.tiledCapacityBytes)) {
        return false;
    }

    if constexpr (!ExpandB4G4R4A4) {
        fast_transfer::transferXorFast<Into>(eq, *fast, d, tiledBase, linearBase);
    } else {
        // Packed B4G4R4A4 expands element-wise. Keep the same exact XOR address
        // (including high coordinate bits) as SIMD, without copying adjacent pixels.
        copyElements<Into, ExpandB4G4R4A4>(
            d.widthElements, d.heightElements, d.depthSlices, d.srcElemBytes, d.linearElemBytes,
            d.linearRowPitchBytes, d.linearSlicePitchBytes, tiledBase, linearBase, [&](UINT y, UINT z) {
                const size_t slab = size_t(z >> fast->zShift) * d.tiledSlabStrideBytes;
                const auto row = xorTileRow(eq, fast->xShift, fast->yShift, d.pitchElements >> fast->xShift,
                    d.tileBytes, d.inMipTail, d.tailX, d.tailY, y, d.volume ? z : d.arraySlice);
                return [&, slab, row](UINT x) { return slab + row.tileBase(x) + row.local(eq, x); };
            });
    }
    return true;
}

template bool transferLinearSubresource<true, false>(
    const LinearTransferDesc&, TiledBytePtr<true>, LinearBytePtr<true>) noexcept;

template bool transferLinearSubresource<false, false>(
    const LinearTransferDesc&, TiledBytePtr<false>, LinearBytePtr<false>) noexcept;

template bool transferLinearSubresource<false, true>(
    const LinearTransferDesc&, TiledBytePtr<false>, LinearBytePtr<false>) noexcept;

template bool transferTiled2DSubresource<true, false>(
    const FastPattern2D&, const Tiled2DTransferDesc&, TiledBytePtr<true>, LinearBytePtr<true>) noexcept;

template bool transferTiled2DSubresource<false, false>(
    const FastPattern2D&, const Tiled2DTransferDesc&, TiledBytePtr<false>, LinearBytePtr<false>) noexcept;

template bool transferTiled2DSubresource<false, true>(
    const FastPattern2D&, const Tiled2DTransferDesc&, TiledBytePtr<false>, LinearBytePtr<false>) noexcept;

template bool transferTiled3DSubresource<true, false>(
    const FastPattern3D&, const Tiled3DTransferDesc&, TiledBytePtr<true>, LinearBytePtr<true>) noexcept;

template bool transferTiled3DSubresource<false, false>(
    const FastPattern3D&, const Tiled3DTransferDesc&, TiledBytePtr<false>, LinearBytePtr<false>) noexcept;

template bool transferTiled3DSubresource<false, true>(
    const FastPattern3D&, const Tiled3DTransferDesc&, TiledBytePtr<false>, LinearBytePtr<false>) noexcept;

template bool transferXorSubresource<true, false>(
    const XorEquation&, const XorTransferDesc&, TiledBytePtr<true>, LinearBytePtr<true>) noexcept;

template bool transferXorSubresource<false, false>(
    const XorEquation&, const XorTransferDesc&, TiledBytePtr<false>, LinearBytePtr<false>) noexcept;

template bool transferXorSubresource<false, true>(
    const XorEquation&, const XorTransferDesc&, TiledBytePtr<false>, LinearBytePtr<false>) noexcept;

} // namespace rdna2
