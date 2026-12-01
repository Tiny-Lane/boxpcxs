#pragma once

#include "uma_upload_layout.h"
#include "uma_subresource_transfer.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace pc_compat {

// Convert a single 16-bit DXGI_FORMAT_B4G4R4A4_UNORM texel (B=[3:0], G=[7:4],
// R=[11:8], A=[15:12]) into 32-bit DXGI_FORMAT_R8G8B8A8_UNORM bytes.
inline void ConvertB4G4R4A4ToR8G8B8A8(uint16_t packed, std::byte* dstRgba) noexcept
{
    rdna2::convertB4G4R4A4ToR8G8B8A8(packed, dstRgba);
}

namespace uma_upload_detail {

// Packed staging is an explicit representation, never inferred from buffer length.
enum class SubresourceSource { Physical, Packed };

// Out-of-line fallback only when a caller synthesizes a custom Pattern outside
// the standard precomputed RDNA2 tables; keeps TransferSubresource's stack frame
// tiny on the SEH-guarded linear path.
template <bool Into>
inline __declspec(noinline) bool TransferTiled2DCustomPattern(
    const rdna2::Pattern& pat, UINT bpeShift, const rdna2::Tiled2DTransferDesc& td,
    rdna2::TiledBytePtr<Into> tiled, rdna2::LinearBytePtr<Into> linear, bool expand) noexcept
{
    const rdna2::FastPattern2D built = rdna2::buildFastPattern2D(pat, bpeShift);
    if constexpr (!Into) {
        if (expand) return rdna2::transferTiled2DSubresource<false, true>(built, td, tiled, linear);
    } else {
        static_cast<void>(expand);
    }
    return rdna2::transferTiled2DSubresource<Into, false>(built, td, tiled, linear);
}

template <bool Into>
inline __declspec(noinline) bool TransferTiled3DCustomPattern(
    const rdna2::Pattern3D& pat, UINT bpeShift, const rdna2::Tiled3DTransferDesc& td,
    rdna2::TiledBytePtr<Into> tiled, rdna2::LinearBytePtr<Into> linear, bool expand) noexcept
{
    const rdna2::FastPattern3D built = rdna2::buildFastPattern3D(pat, bpeShift);
    if constexpr (!Into) {
        if (expand) return rdna2::transferTiled3DSubresource<false, true>(built, td, tiled, linear);
    } else {
        static_cast<void>(expand);
    }
    return rdna2::transferTiled3DSubresource<Into, false>(built, td, tiled, linear);
}

// The storage walker is direction independent and backed by the shared RDNA2
// CPU transfer core in common/rdna2_layout_core.h (zero heap allocations).
// Into=true writes only active elements into an existing tiled allocation,
// preserving padding and neighbours.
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
    const UINT64 dstSlicePitch64 = static_cast<UINT64>(dstRowPitch) * static_cast<UINT64>(dstNumRows);
    if (dstSlicePitch64 > SIZE_MAX) {
        return false;
    }
    const size_t dstSlicePitch = static_cast<size_t>(dstSlicePitch64);
    if (!rdna2::transfer_detail::validateLinearSpan(
            widthElems, heightElems, depthSlices, dstElemBytes,
            dstRowPitch, dstSlicePitch, dstSubCapacity)) {
        return false;
    }

    auto storage = layout.TransferStorage(mip);
    if (source == SubresourceSource::Packed) storage.strideBytes = storage.segmentBytes;
    const bool tiled = layout.pattern2d || layout.pattern3d;
    if (!storage.SpanBytes() || storage.SpanBytes() > umaSubBytes) return false;

    // Full-coordinate GF(2) equation. High coordinate bits and the array/depth
    // index participate in the bank/pipe XOR; never mask them to a microtile.
    if (layout.xorEquation) {
        if (!tiled) return false;
        rdna2::XorTransferDesc td{};
        td.widthElements = widthElems;
        td.heightElements = heightElems;
        td.depthSlices = depthSlices;
        td.pitchElements = mip.pitchElements;
        td.tileW = layout.pattern3d ? layout.pattern3d->width() : layout.pattern2d->width();
        td.tileH = layout.pattern3d ? layout.pattern3d->height() : layout.pattern2d->height();
        td.tileD = layout.pattern3d ? layout.pattern3d->depth() : 1u;
        td.tileBytes = layout.baseAlignmentBytes;
        td.srcElemBytes = srcElemBytes;
        td.linearElemBytes = dstElemBytes;
        td.tiledSlabStrideBytes = storage.strideBytes;
        td.tiledCapacityBytes = umaSubBytes;
        td.linearRowPitchBytes = dstRowPitch;
        td.linearSlicePitchBytes = dstSlicePitch;
        td.linearCapacityBytes = dstSubCapacity;
        td.arraySlice = arraySlice;
        td.tailX = mip.tailX;
        td.tailY = mip.tailY;
        td.volume = layout.volume;
        td.inMipTail = mip.inMipTail;
        if constexpr (!Into) {
            if (expandB4G4R4A4) {
                return rdna2::transferXorSubresource<false, true>(*layout.xorEquation, td, umaSubData, dstSubBase);
            }
        }
        return rdna2::transferXorSubresource<Into, false>(*layout.xorEquation, td, umaSubData, dstSubBase);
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
        rdna2::LinearTransferDesc td{};
        td.widthElements = widthElems;
        td.heightElements = heightElems;
        td.depthSlices = depthSlices;
        td.srcElemBytes = srcElemBytes;
        td.linearElemBytes = dstElemBytes;
        td.tiledRowPitchBytes = mip.rowPitchBytes;
        td.tiledSliceStrideBytes = storage.strideBytes;
        td.tiledCapacityBytes = umaSubBytes;
        td.linearRowPitchBytes = dstRowPitch;
        td.linearSlicePitchBytes = dstSlicePitch;
        td.linearCapacityBytes = dstSubCapacity;
        if constexpr (!Into) {
            if (expandB4G4R4A4) {
                return rdna2::transferLinearSubresource<false, true>(td, umaSubData, dstSubBase);
            }
        }
        return rdna2::transferLinearSubresource<Into, false>(td, umaSubData, dstSubBase);
    }

    if (!rdna2::isValidElementBytes(srcElemBytes)) {
        return false;
    }
    const UINT bpeShift = static_cast<UINT>(std::countr_zero(srcElemBytes));

    // Swizzled thick 3D RDNA2 path (including 3D mip-tails and depth-slab grouping).
    if (layout.pattern3d) {
        rdna2::Tiled3DTransferDesc td{};
        td.widthElements = widthElems;
        td.heightElements = heightElems;
        td.depthSlices = depthSlices;
        td.pitchElements = mip.pitchElements;
        td.paddedHeightElements = mip.paddedHeightElements;
        td.paddedDepth = mip.paddedDepth;
        td.linearElemBytes = dstElemBytes;
        td.tiledSlabStrideBytes = storage.strideBytes;
        td.tiledSlabLimitBytes = storage.segmentBytes;
        td.tiledCapacityBytes = umaSubBytes;
        td.linearRowPitchBytes = dstRowPitch;
        td.linearSlicePitchBytes = dstSlicePitch;
        td.linearCapacityBytes = dstSubCapacity;
        td.tailX = mip.tailX;
        td.tailY = mip.tailY;
        td.inMipTail = mip.inMipTail;
        if (const rdna2::FastPattern3D* fast3d = rdna2::fastPattern3DForPattern(layout.pattern3d, srcElemBytes)) {
            if constexpr (!Into) {
                if (expandB4G4R4A4) {
                    return rdna2::transferTiled3DSubresource<false, true>(*fast3d, td, umaSubData, dstSubBase);
                }
            }
            return rdna2::transferTiled3DSubresource<Into, false>(*fast3d, td, umaSubData, dstSubBase);
        }
        return TransferTiled3DCustomPattern<Into>(*layout.pattern3d, bpeShift, td, umaSubData, dstSubBase, expandB4G4R4A4);
    }

    // Swizzled 2D / 1D / thin 3D RDNA2 path (including 2D mip-tail with exact tailX/tailY).
    if (mip.inMipTail && mip.slice2DSizeBytes < size_t(srcElemBytes)) {
        return false;
    }
    const size_t sliceLimit = mip.inMipTail
        ? (std::min)(umaSubBytes, storage.segmentBytes)
        : ((depthSlices > 1u) ? storage.segmentBytes : umaSubBytes);
    rdna2::Tiled2DTransferDesc td{};
    td.widthElements = widthElems;
    td.heightElements = heightElems;
    td.depthSlices = depthSlices;
    td.pitchElements = mip.pitchElements;
    td.paddedHeightElements = mip.paddedHeightElements;
    td.linearElemBytes = dstElemBytes;
    td.tiledSliceStrideBytes = storage.strideBytes;
    td.tiledSliceLimitBytes = sliceLimit;
    td.tiledCapacityBytes = umaSubBytes;
    td.tailBaseBytes = mip.inMipTail ? mip.offsetBytes : 0u;
    td.linearRowPitchBytes = dstRowPitch;
    td.linearSlicePitchBytes = dstSlicePitch;
    td.linearCapacityBytes = dstSubCapacity;
    td.tailX = mip.tailX;
    td.tailY = mip.tailY;
    td.inMipTail = mip.inMipTail;
    if (const rdna2::FastPattern2D* fast2d = rdna2::fastPattern2DForPattern(layout.pattern2d, srcElemBytes)) {
        if constexpr (!Into) {
            if (expandB4G4R4A4) {
                return rdna2::transferTiled2DSubresource<false, true>(*fast2d, td, umaSubData, dstSubBase);
            }
        }
        return rdna2::transferTiled2DSubresource<Into, false>(*fast2d, td, umaSubData, dstSubBase);
    }
    return TransferTiled2DCustomPattern<Into>(*layout.pattern2d, bpeShift, td, umaSubData, dstSubBase, expandB4G4R4A4);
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

// The linear branch of TransferSubresource uses only trivial locals and
// row copies. Keep SEH outside that kernel so direct and packed uploads
// share the exact same footprint validation and format conversion.
inline __declspec(noinline) bool CopyLinearSubresourceFromUmaGuarded(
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
    if (layout.pattern2d || layout.pattern3d || layout.xorEquation) return false;
    __try {
        // Linear array slices have identical relative addresses; the pointer
        // already denotes the requested slice.
        return TransferSubresource<false>(layout, level, umaSubData, umaSubBytes,
            dstSubBase, dstSubCapacity, dstRowPitch, dstNumRows, dstDepth,
            dstElemBytes, expandB4G4R4A4, 0u);
    } __except (FilterUmaAccessException(GetExceptionCode())) {
        outUnreadable = true;
        return false;
    }
}

} // namespace uma_upload_detail

} // namespace pc_compat
