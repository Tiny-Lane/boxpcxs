#pragma once

#include "uma_upload_layout.h"
#include "uma_subresource_transfer.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>
#include <type_traits>

namespace pc_compat {

// Convert a single 16-bit DXGI_FORMAT_B4G4R4A4_UNORM texel (B=[3:0], G=[7:4],
// R=[11:8], A=[15:12]) into 32-bit DXGI_FORMAT_R8G8B8A8_UNORM bytes.
inline void ConvertB4G4R4A4ToR8G8B8A8(uint16_t packed, std::byte* dstRgba) noexcept
{
    const uint8_t b4 = static_cast<uint8_t>((packed >> 0u) & 0xFu);
    const uint8_t g4 = static_cast<uint8_t>((packed >> 4u) & 0xFu);
    const uint8_t r4 = static_cast<uint8_t>((packed >> 8u) & 0xFu);
    const uint8_t a4 = static_cast<uint8_t>((packed >> 12u) & 0xFu);
    dstRgba[0] = static_cast<std::byte>((r4 << 4u) | r4);
    dstRgba[1] = static_cast<std::byte>((g4 << 4u) | g4);
    dstRgba[2] = static_cast<std::byte>((b4 << 4u) | b4);
    dstRgba[3] = static_cast<std::byte>((a4 << 4u) | a4);
}

namespace uma_upload_detail {

// Packed staging is an explicit representation, never inferred from buffer length.
enum class SubresourceSource { Physical, Packed };

// The storage walker is direction independent. Into=true writes only active
// elements into an existing tiled allocation, preserving padding and neighbours.
template<bool Into>
inline void TransferElement(
    std::conditional_t<Into, std::byte*, const std::byte*> tiled,
    std::conditional_t<Into, const std::byte*, std::byte*> linear,
    size_t bytes, bool expand) noexcept
{
    if constexpr (Into) {
        std::memcpy(tiled, linear, bytes);
    } else if (expand) {
        uint16_t packed;
        std::memcpy(&packed, tiled, sizeof(packed));
        ConvertB4G4R4A4ToR8G8B8A8(packed, linear);
    } else {
        std::memcpy(linear, tiled, bytes);
    }
}

template<bool Into>
inline void TransferLinearRow(
    std::conditional_t<Into, std::byte*, const std::byte*> tiled,
    std::conditional_t<Into, const std::byte*, std::byte*> linear,
    size_t bytes, UINT width, bool expand) noexcept
{
    if constexpr (Into) {
        std::memcpy(tiled, linear, bytes);
    } else if (!expand) {
        std::memcpy(linear, tiled, bytes);
    } else {
        for (UINT x = 0; x < width; ++x)
            TransferElement<false>(tiled + size_t(x) * 2u, linear + size_t(x) * 4u, 2u, true);
    }
}

template<bool Into>
inline bool TransferSubresource(const ScarlettTextureLayout& layout,
                                       UINT level,
                                       std::conditional_t<Into, std::byte*, const std::byte*> umaSubData,
                                       size_t umaSubBytes,
                                       std::conditional_t<Into, const std::byte*, std::byte*> dstSubBase,
                                       size_t dstSubCapacity,
                                       UINT dstRowPitch,
                                       UINT dstNumRows,
                                       UINT dstDepth,
                                       UINT dstElemBytes,
                                       bool expandB4G4R4A4,
                                       UINT arraySlice,
                                       SubresourceSource source = SubresourceSource::Physical) noexcept
{
    if (level >= layout.mipLevels || level >= XG_MAX_MIPS || !umaSubData || !dstSubBase) {
        return false;
    }
    if (arraySlice >= layout.slices || (Into && expandB4G4R4A4)) return false;
    const auto& mip = layout.mips[level];
    const UINT srcElemBytes = layout.format.bytes;
    const UINT widthElems = mip.widthElements;
    const UINT heightElems = mip.heightElements;
    const UINT depthSlices = layout.volume ? mip.realDepth : 1u;

    if (srcElemBytes == 0u || dstElemBytes == 0u ||
        widthElems == 0u || heightElems == 0u || depthSlices == 0u) {
        return false;
    }
    if (!expandB4G4R4A4 && dstElemBytes != srcElemBytes) {
        return false;
    }
    if (expandB4G4R4A4 && (srcElemBytes != 2u || dstElemBytes != 4u)) {
        return false;
    }
    if (layout.pattern3d && (!layout.volume || layout.pattern2d != nullptr)) {
        return false;
    }

    if (dstNumRows != heightElems || dstDepth != depthSlices) {
        return false;
    }
    const UINT64 dstRowBytes64 = static_cast<UINT64>(widthElems) * static_cast<UINT64>(dstElemBytes);
    if (dstRowBytes64 == 0ull || dstRowBytes64 > SIZE_MAX || dstRowPitch < dstRowBytes64) {
        return false;
    }
    const size_t dstRowBytes = static_cast<size_t>(dstRowBytes64);
    const UINT64 dstSlicePitch64 = static_cast<UINT64>(dstRowPitch) * static_cast<UINT64>(dstNumRows);
    if (dstSlicePitch64 > SIZE_MAX) {
        return false;
    }
    const size_t dstSlicePitch = static_cast<size_t>(dstSlicePitch64);
    const UINT64 lastSliceOff64 = static_cast<UINT64>(depthSlices - 1u) * dstSlicePitch64;
    const UINT64 lastRowOff64 = static_cast<UINT64>(heightElems - 1u) * static_cast<UINT64>(dstRowPitch);
    if (lastSliceOff64 > SIZE_MAX || lastRowOff64 > SIZE_MAX - lastSliceOff64 ||
        dstRowBytes > SIZE_MAX - static_cast<size_t>(lastSliceOff64 + lastRowOff64)) {
        return false;
    }
    const size_t lastWrittenEnd = static_cast<size_t>(lastSliceOff64 + lastRowOff64) + dstRowBytes;
    if (lastWrittenEnd > dstSubCapacity) {
        return false;
    }

    auto storage = layout.SubresourceStorage(mip);
    if (source == SubresourceSource::Packed) storage.strideBytes = storage.segmentBytes;
    const bool tiled = layout.pattern2d || layout.pattern3d;
    if (tiled && (!storage.SpanBytes() || storage.SpanBytes() > umaSubBytes)) return false;
    if (!tiled && (source == SubresourceSource::Packed || !layout.LinearReadBytes(mip) ||
        layout.LinearReadBytes(mip) > umaSubBytes)) return false;

    // Full-coordinate GF(2) equation. High coordinate bits and the array/depth
    // index participate in the bank/pipe XOR; never mask them to a microtile.
    if (layout.xorEquation) {
        if (!tiled) return false;
        const UINT tileW = layout.pattern3d ? layout.pattern3d->width() : layout.pattern2d->width();
        const UINT tileH = layout.pattern3d ? layout.pattern3d->height() : layout.pattern2d->height();
        const UINT tileD = layout.pattern3d ? layout.pattern3d->depth() : 1u;
        const size_t tileBytes = layout.baseAlignmentBytes;
        const size_t tilesX = mip.inMipTail ? 1u : mip.pitchElements / tileW;
        if (!tilesX || !tileBytes) return false;
        const UINT xShift = static_cast<UINT>(std::countr_zero(tileW));
        const UINT yShift = static_cast<UINT>(std::countr_zero(tileH));
        const auto& eq = *layout.xorEquation;
        for (UINT z = 0u; z < depthSlices; ++z) {
            const size_t slab = layout.volume ? size_t(z / tileD) * storage.strideBytes : 0u;
            const UINT addressZ = layout.volume ? z : arraySlice;
            for (UINT y = 0u; y < heightElems; ++y) {
                const auto row = rdna2::xorTileRow(eq, xShift, yShift, tilesX, tileBytes,
                    mip.inMipTail, mip.tailX, mip.tailY, y, addressZ);
                auto* dstRow = dstSubBase + size_t(z) * dstSlicePitch + size_t(y) * dstRowPitch;
                for (UINT x = 0u; x < widthElems; ++x) {
                    const size_t local = row.local(eq, x);
                    const size_t off = slab + row.tileBase(x) + local;
                    if (local >= tileBytes || off > umaSubBytes || srcElemBytes > umaSubBytes - off) return false;
                    TransferElement<Into>(umaSubData + off, dstRow + size_t(x) * dstElemBytes,
                                          srcElemBytes, expandB4G4R4A4);
                }
            }
        }
        return true;
    }

    // Fast linear path (1D, 2D, 2D-array slice, or 3D volume).
    if (!layout.pattern2d && !layout.pattern3d) {
        const size_t srcRowBytes = size_t(widthElems) * size_t(srcElemBytes);
        if (mip.rowPitchBytes < srcRowBytes) {
            return false;
        }
        if (depthSlices > 1u &&
            (size_t(heightElems) > SIZE_MAX / size_t(mip.rowPitchBytes) ||
             mip.slice2DSizeBytes < size_t(heightElems) * size_t(mip.rowPitchBytes))) {
            return false;
        }
        const size_t srcDepthStride = layout.LinearDepthStrideBytes(mip);
        if (depthSlices > 1u && srcDepthStride < mip.slice2DSizeBytes) return false;
        for (UINT z = 0u; z < depthSlices; ++z) {
            if (srcDepthStride > 0u && size_t(z) > umaSubBytes / srcDepthStride) {
                return false;
            }
            const size_t srcSliceOff = size_t(z) * srcDepthStride;
            const size_t dstSliceOff = size_t(z) * dstSlicePitch;
            for (UINT y = 0u; y < heightElems; ++y) {
                if (size_t(y) > (umaSubBytes - srcSliceOff) / size_t(mip.rowPitchBytes)) {
                    return false;
                }
                const size_t srcRowOff = srcSliceOff + size_t(y) * size_t(mip.rowPitchBytes);
                if (srcRowOff > umaSubBytes || srcRowBytes > umaSubBytes - srcRowOff) {
                    return false;
                }
                auto* dstRow = dstSubBase + dstSliceOff + size_t(y) * size_t(dstRowPitch);
                auto* srcRow = umaSubData + srcRowOff;
                TransferLinearRow<Into>(srcRow, dstRow, srcRowBytes, widthElems, expandB4G4R4A4);
            }
        }
        return true;
    }

    // Swizzled thick 3D RDNA2 path (including 3D mip-tails and depth-slab grouping).
    if (layout.pattern3d) {
        const auto& pat = *layout.pattern3d;
        const UINT tileW = pat.width();
        const UINT tileH = pat.height();
        const UINT tileD = pat.depth();
        const size_t tileElems = pat.elements();
        if (tileW == 0u || tileH == 0u || tileD == 0u || tileElems == 0u || mip.paddedDepth < depthSlices) {
            return false;
        }
        if (mip.inMipTail) {
            if (widthElems > tileW || heightElems > tileH ||
                mip.tailX > tileW - widthElems || mip.tailY > tileH - heightElems) {
                return false;
            }
        } else if (mip.pitchElements < widthElems || mip.paddedHeightElements < heightElems ||
                   (mip.pitchElements % tileW) != 0u || (mip.paddedHeightElements % tileH) != 0u) {
            return false;
        }
        const size_t tilesX = mip.inMipTail ? 1u : size_t(mip.pitchElements / tileW);
        const size_t mipSlabBytes = storage.segmentBytes;
        const size_t slabStrideBytes = storage.strideBytes;

        constexpr UINT kStackWidth = 256u;
        std::array<size_t, kStackWidth> stackXTileBase{};
        std::array<UINT, kStackWidth> stackXBitsEncoded{};
        std::vector<size_t> xTileBase;
        std::vector<UINT> xBitsEncoded;
        size_t* xTileBasePtr = stackXTileBase.data();
        UINT* xBitsEncodedPtr = stackXBitsEncoded.data();
        if (widthElems > kStackWidth) {
            try {
                xTileBase.resize(widthElems);
                xBitsEncoded.resize(widthElems);
            } catch (...) {
                return false;
            }
            xTileBasePtr = xTileBase.data();
            xBitsEncodedPtr = xBitsEncoded.data();
        }
        for (UINT x = 0u; x < widthElems; ++x) {
            xTileBasePtr[x] = mip.inMipTail ? 0u : (size_t(x / tileW) * tileElems);
            xBitsEncodedPtr[x] = pat.encode(mip.inMipTail ? (x + mip.tailX) : (x % tileW), 0u, 0u);
        }

        for (UINT z = 0u; z < depthSlices; ++z) {
            const size_t dstSliceOff = size_t(z) * dstSlicePitch;
            const size_t slabIdx = size_t(z / tileD);
            if (slabStrideBytes > 0u && slabIdx > umaSubBytes / slabStrideBytes) {
                return false;
            }
            const size_t slabBaseBytes = slabIdx * slabStrideBytes;
            const UINT zMod = z % tileD;
            for (UINT y = 0u; y < heightElems; ++y) {
                const size_t yTileBase = mip.inMipTail ? 0u : (size_t(y / tileH) * tilesX * tileElems);
                const UINT zyBitsEncoded = pat.encode(0u, mip.inMipTail ? (y + mip.tailY) : (y % tileH), zMod);
                auto* dstRow = dstSubBase + dstSliceOff + size_t(y) * size_t(dstRowPitch);
                for (UINT x = 0u; x < widthElems; ++x) {
                    const size_t elemIndex = yTileBase + xTileBasePtr[x] + size_t(xBitsEncodedPtr[x] | zyBitsEncoded);
                    if (elemIndex > mipSlabBytes / size_t(srcElemBytes)) {
                        return false;
                    }
                    const size_t inSlabOff = elemIndex * size_t(srcElemBytes);
                    if (inSlabOff > mipSlabBytes || srcElemBytes > mipSlabBytes - inSlabOff ||
                        slabBaseBytes > umaSubBytes || inSlabOff > umaSubBytes - slabBaseBytes ||
                        srcElemBytes > umaSubBytes - slabBaseBytes - inSlabOff) {
                        return false;
                    }
                    const size_t srcOff = slabBaseBytes + inSlabOff;
                    TransferElement<Into>(umaSubData + srcOff, dstRow + size_t(x) * dstElemBytes,
                                          srcElemBytes, expandB4G4R4A4);
                }
            }
        }
        return true;
    }

    // Swizzled 2D / 1D / thin 3D RDNA2 path (including 2D mip-tail with exact tailX/tailY).
    const auto& pat = *layout.pattern2d;
    const UINT tileW = pat.width();
    const UINT tileH = pat.height();
    const size_t tileElems = size_t(tileW) * size_t(tileH);
    if (tileW == 0u || tileH == 0u || tileElems == 0u) {
        return false;
    }
    if (mip.inMipTail) {
        if (widthElems > tileW || heightElems > tileH ||
            mip.tailX > tileW - widthElems || mip.tailY > tileH - heightElems ||
            mip.slice2DSizeBytes < size_t(srcElemBytes)) {
            return false;
        }
    } else if (mip.pitchElements < widthElems || mip.paddedHeightElements < heightElems ||
               (mip.pitchElements % tileW) != 0u || (mip.paddedHeightElements % tileH) != 0u) {
        return false;
    }
    const size_t tilesX = mip.inMipTail ? 1u : size_t(mip.pitchElements / tileW);
    const size_t sliceDataBytes = storage.segmentBytes;
    const size_t sliceStrideBytes = storage.strideBytes;
    const size_t tailBaseBytes = mip.inMipTail ? mip.offsetBytes : 0u;
    const size_t sliceLimit = mip.inMipTail
        ? (std::min)(umaSubBytes, sliceDataBytes)
        : ((depthSlices > 1u) ? sliceDataBytes : umaSubBytes);

    constexpr UINT kStackWidth = 256u;
    std::array<size_t, kStackWidth> stackXTileBase{};
    std::array<UINT, kStackWidth> stackXBitsEncoded{};
    std::vector<size_t> xTileBase;
    std::vector<UINT> xBitsEncoded;
    size_t* xTileBasePtr = stackXTileBase.data();
    UINT* xBitsEncodedPtr = stackXBitsEncoded.data();
    if (widthElems > kStackWidth) {
        try {
            xTileBase.resize(widthElems);
            xBitsEncoded.resize(widthElems);
        } catch (...) {
            return false;
        }
        xTileBasePtr = xTileBase.data();
        xBitsEncodedPtr = xBitsEncoded.data();
    }
    for (UINT x = 0u; x < widthElems; ++x) {
        xTileBasePtr[x] = mip.inMipTail ? 0u : size_t(x / tileW) * tileElems;
        xBitsEncodedPtr[x] = pat.encode(mip.inMipTail ? (x + mip.tailX) : (x % tileW), 0u);
    }

    for (UINT z = 0u; z < depthSlices; ++z) {
        const size_t dstSliceOff = size_t(z) * dstSlicePitch;
        if (sliceStrideBytes > 0u && size_t(z) > umaSubBytes / sliceStrideBytes) {
            return false;
        }
        const size_t srcSliceBase = size_t(z) * sliceStrideBytes;
        for (UINT y = 0u; y < heightElems; ++y) {
            const size_t yTileBase = mip.inMipTail ? 0u : size_t(y / tileH) * tilesX * tileElems;
            const UINT yBitsEncoded = pat.encode(0u, mip.inMipTail ? (y + mip.tailY) : (y % tileH));
            auto* dstRow = dstSubBase + dstSliceOff + size_t(y) * size_t(dstRowPitch);
            for (UINT x = 0u; x < widthElems; ++x) {
                const size_t elemIndex = yTileBase + xTileBasePtr[x] + size_t(xBitsEncodedPtr[x] | yBitsEncoded);
                if (elemIndex > SIZE_MAX / size_t(srcElemBytes)) {
                    return false;
                }
                const size_t byteInTile = elemIndex * size_t(srcElemBytes);
                if (byteInTile < tailBaseBytes) {
                    return false;
                }
                const size_t inSliceOff = byteInTile - tailBaseBytes;
                if (inSliceOff > sliceLimit || srcElemBytes > sliceLimit - inSliceOff ||
                    srcSliceBase > umaSubBytes || inSliceOff > umaSubBytes - srcSliceBase ||
                    srcElemBytes > umaSubBytes - srcSliceBase - inSliceOff) {
                    return false;
                }
                const size_t srcOff = srcSliceBase + inSliceOff;
                TransferElement<Into>(umaSubData + srcOff, dstRow + size_t(x) * dstElemBytes,
                                          srcElemBytes, expandB4G4R4A4);
            }
        }
    }
    return true;
}

inline bool DetileSubresourceToStaging(const ScarlettTextureLayout& layout, UINT level,
    const std::byte* tiled, size_t tiledBytes, std::byte* linear, size_t linearBytes,
    UINT rowPitch, UINT rows, UINT depth, UINT elementBytes, bool expand, UINT arraySlice,
    SubresourceSource source = SubresourceSource::Physical) noexcept
{
    return TransferSubresource<false>(layout, level, tiled, tiledBytes, linear, linearBytes,
        rowPitch, rows, depth, elementBytes, expand, arraySlice, source);
}

// CPU-side inverse for already accessible storage. Synchronization and UMA
// mapping publication belong to the readback caller, not this copy kernel.
inline bool TileSubresourceFromLinear(const ScarlettTextureLayout& layout, UINT level,
    std::byte* tiled, size_t tiledBytes, const std::byte* linear, size_t linearBytes,
    UINT rowPitch, UINT rows, UINT depth, UINT arraySlice) noexcept
{
    return TransferSubresource<true>(layout, level, tiled, tiledBytes, linear, linearBytes,
        rowPitch, rows, depth, layout.format.bytes, false, arraySlice);
}

inline __declspec(noinline) bool CopyLinearRowsGuarded(
    const std::byte* umaSubData,
    std::byte* dstSubBase,
    UINT depthSlices,
    UINT heightElems,
    UINT widthElems,
    size_t srcSlicePitch,
    size_t srcRowPitch,
    size_t srcRowBytes,
    size_t dstSlicePitch,
    size_t dstRowPitch,
    bool expandB4G4R4A4) noexcept
{
    __try {
        for (UINT z = 0u; z < depthSlices; ++z) {
            const std::byte* srcSlice = umaSubData + static_cast<size_t>(z) * srcSlicePitch;
            std::byte* dstSlice = dstSubBase + static_cast<size_t>(z) * dstSlicePitch;
            for (UINT y = 0u; y < heightElems; ++y) {
                const std::byte* srcRow = srcSlice + static_cast<size_t>(y) * srcRowPitch;
                std::byte* dstRow = dstSlice + static_cast<size_t>(y) * dstRowPitch;
                TransferLinearRow<false>(srcRow, dstRow, srcRowBytes, widthElems, expandB4G4R4A4);
            }
        }
        return true;
    } __except (FilterUmaAccessException(GetExceptionCode())) {
        return false;
    }
}

inline bool CopyLinearSubresourceFromUmaGuarded(
    const ScarlettTextureLayout& layout,
    UINT level,
    const std::byte* umaSubData,
    size_t umaSubBytes,
    std::byte* dstSubBase,
    size_t dstSubCapacity,
    UINT dstRowPitch,
    UINT dstNumRows,
    UINT dstDepth,
    UINT dstElemBytes,
    bool expandB4G4R4A4,
    bool& outUnreadable) noexcept
{
    outUnreadable = false;
    if (level >= layout.mipLevels || level >= XG_MAX_MIPS || !umaSubData || !dstSubBase) {
        return false;
    }
    if (layout.pattern2d != nullptr || layout.pattern3d != nullptr) {
        return false;
    }
    const auto& mip = layout.mips[level];
    const UINT srcElemBytes = layout.format.bytes;
    const UINT widthElems = mip.widthElements;
    const UINT heightElems = mip.heightElements;
    const UINT depthSlices = layout.volume ? mip.realDepth : 1u;

    if (srcElemBytes == 0u || dstElemBytes == 0u ||
        widthElems == 0u || heightElems == 0u || depthSlices == 0u) {
        return false;
    }
    if (!expandB4G4R4A4 && dstElemBytes != srcElemBytes) {
        return false;
    }
    if (expandB4G4R4A4 && (srcElemBytes != 2u || dstElemBytes != 4u)) {
        return false;
    }
    if (dstNumRows != heightElems || dstDepth != depthSlices) {
        return false;
    }

    const UINT64 dstRowBytes64 = static_cast<UINT64>(widthElems) * static_cast<UINT64>(dstElemBytes);
    if (dstRowBytes64 == 0ull || dstRowBytes64 > SIZE_MAX || dstRowPitch < dstRowBytes64) {
        return false;
    }
    const size_t dstRowBytes = static_cast<size_t>(dstRowBytes64);
    const UINT64 dstSlicePitch64 = static_cast<UINT64>(dstRowPitch) * static_cast<UINT64>(dstNumRows);
    if (dstSlicePitch64 > SIZE_MAX) {
        return false;
    }
    const size_t dstSlicePitch = static_cast<size_t>(dstSlicePitch64);
    const UINT64 lastDstSliceOff64 = static_cast<UINT64>(depthSlices - 1u) * dstSlicePitch64;
    const UINT64 lastDstRowOff64 = static_cast<UINT64>(heightElems - 1u) * static_cast<UINT64>(dstRowPitch);
    if (lastDstSliceOff64 > SIZE_MAX || lastDstRowOff64 > SIZE_MAX - lastDstSliceOff64 ||
        dstRowBytes > SIZE_MAX - static_cast<size_t>(lastDstSliceOff64 + lastDstRowOff64)) {
        return false;
    }
    const size_t lastDstEnd = static_cast<size_t>(lastDstSliceOff64 + lastDstRowOff64) + dstRowBytes;
    if (lastDstEnd > dstSubCapacity) {
        return false;
    }

    const UINT64 srcRowBytes64 = static_cast<UINT64>(widthElems) * static_cast<UINT64>(srcElemBytes);
    if (srcRowBytes64 == 0ull || srcRowBytes64 > SIZE_MAX || mip.rowPitchBytes < srcRowBytes64) {
        return false;
    }
    const size_t srcRowBytes = static_cast<size_t>(srcRowBytes64);
    const size_t srcRowPitch = static_cast<size_t>(mip.rowPitchBytes);
    if (depthSlices > 1u &&
        (static_cast<size_t>(heightElems) > SIZE_MAX / srcRowPitch ||
         mip.slice2DSizeBytes < static_cast<size_t>(heightElems) * srcRowPitch)) {
        return false;
    }
    const size_t srcDepthStride = layout.LinearDepthStrideBytes(mip);
    if (depthSlices > 1u &&
        (srcDepthStride == 0u || srcDepthStride < mip.slice2DSizeBytes ||
         static_cast<size_t>(depthSlices - 1u) > umaSubBytes / srcDepthStride)) {
        return false;
    }
    const size_t lastSrcSliceOff = (depthSlices > 1u)
        ? (static_cast<size_t>(depthSlices - 1u) * srcDepthStride)
        : 0u;
    if (static_cast<size_t>(heightElems - 1u) > (umaSubBytes - lastSrcSliceOff) / srcRowPitch) {
        return false;
    }
    const size_t lastSrcRowOff = lastSrcSliceOff + static_cast<size_t>(heightElems - 1u) * srcRowPitch;
    if (lastSrcRowOff > umaSubBytes || srcRowBytes > umaSubBytes - lastSrcRowOff) {
        return false;
    }

    if (!CopyLinearRowsGuarded(
            umaSubData,
            dstSubBase,
            depthSlices,
            heightElems,
            widthElems,
            srcDepthStride,
            srcRowPitch,
            srcRowBytes,
            dstSlicePitch,
            static_cast<size_t>(dstRowPitch),
            expandB4G4R4A4)) {
        outUnreadable = true;
        return false;
    }
    return true;
}

} // namespace uma_upload_detail

} // namespace pc_compat
