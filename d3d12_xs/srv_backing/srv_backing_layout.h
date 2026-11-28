#pragma once

#include "../../xg_xs/rdna2_tiling.h"
#include "../uma_upload/uma_upload_memory.h"

#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace pc_compat::srv_backing {

inline constexpr UINT kExplicitSwizzleFlag = 0x100u;
inline constexpr size_t kLinearRowPitchAlignment = 256u;
inline constexpr size_t k4KbTileBytes = 4096u;
inline constexpr size_t k64KbTileBytes = 65536u;

struct MipLayout {
    UINT widthElements = 0;
    UINT heightElements = 0;
    UINT realDepth = 1;
    UINT paddedDepthOrArray = 1;
    UINT pitchElements = 0;
    UINT paddedHeightElements = 0;
    UINT rowPitchBytes = 0;
    size_t offsetBytes = 0;
    size_t slice2DSizeBytes = 0;
    size_t sizeBytes = 0;
    bool inMipTail = false;
    UINT tailX = 0;
    UINT tailY = 0;
};

struct TextureLayout {
    rdna2::Format format{};
    bool volume = false;
    UINT slices = 1;
    UINT mipLevels = 1;
    UINT tailMip = 0;
    const rdna2::Pattern* pattern2d = nullptr;
    const rdna2::Pattern3D* pattern3d = nullptr;
    size_t baseAlignmentBytes = kLinearRowPitchAlignment;
    size_t arrayStrideBytes = 0;
    size_t mip0Bytes = 0;
    size_t minResidentBytes = 0;
    size_t totalBytes = 0;
    std::array<MipLayout, XG_MAX_MIPS> mips{};
};

inline bool IsReadableCommittedMemory(UINT64 addr) noexcept
{
    if (!addr) {
        return false;
    }
    const auto probe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(addr, 1u);
    return probe.readable && probe.state == MEM_COMMIT;
}

inline bool IsReadableProtect(DWORD protect) noexcept
{
    if ((protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
        return false;
    }
    const DWORD base = protect & 0xFFu;
    return base == PAGE_READONLY || base == PAGE_READWRITE || base == PAGE_WRITECOPY ||
           base == PAGE_EXECUTE_READ || base == PAGE_EXECUTE_READWRITE || base == PAGE_EXECUTE_WRITECOPY;
}

inline bool IsReadableCommittedRange(UINT64 addr, UINT64 bytes) noexcept
{
    if (!addr || !bytes || addr > UINT64_MAX - bytes) {
        return false;
    }
    if (bytes > static_cast<UINT64>((std::numeric_limits<size_t>::max)())) {
        return false;
    }
    const auto probe =
        pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(addr, static_cast<size_t>(bytes));
    return probe.readable && probe.state == MEM_COMMIT;
}

inline bool ReadUmaMemorySafe(UINT64 addr, size_t totalBytes, std::vector<std::byte>& outBuf) noexcept
{
    if (!addr || !totalBytes || addr > UINT64_MAX - static_cast<UINT64>(totalBytes)) {
        return false;
    }
    try {
        outBuf.assign(totalBytes, std::byte{0});
    } catch (...) {
        return false;
    }
    if (pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(addr, outBuf.data(), totalBytes)) {
        return true;
    }
    // Partial commit fallback: copy every readable MEM_COMMIT region intersecting [addr, addr + totalBytes).
    // Prefer lock-free xmem/UMA 64 KiB slice checks and fall back to VirtualQuery ONLY for non-xmem regions.
    constexpr UINT64 kXmemSliceBytes = 65536ull;
    const HANDLE proc = GetCurrentProcess();
    UINT64 cursor = addr;
    const UINT64 end = addr + static_cast<UINT64>(totalBytes);
    bool anyRead = false;
    while (cursor < end) {
        const UINT64 nextAligned = (cursor & ~(kXmemSliceBytes - 1ull)) + kXmemSliceBytes;
        const UINT64 sliceEnd = (nextAligned > cursor) ? (std::min)(end, nextAligned) : end;
        const size_t sliceLen = static_cast<size_t>(sliceEnd - cursor);
        const auto probe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(cursor, sliceLen);
        if (probe.readable && probe.cpuVa != 0ull) {
            const size_t dstOff = static_cast<size_t>(cursor - addr);
            if (pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(
                    probe.cpuVa, outBuf.data() + dstOff, sliceLen)) {
                anyRead = true;
            }
            cursor = sliceEnd;
            continue;
        }
        if (probe.state == MEM_RESERVE) {
            cursor = sliceEnd;
            continue;
        }
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<const void*>(static_cast<UINT_PTR>(cursor)), &mbi, sizeof(mbi)) ||
            mbi.RegionSize == 0u) {
            break;
        }
        const UINT64 regionBase = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(mbi.BaseAddress));
        const UINT64 regionSize = static_cast<UINT64>(mbi.RegionSize);
        const UINT64 regionEnd = (regionBase > UINT64_MAX - regionSize) ? UINT64_MAX : (regionBase + regionSize);
        if (regionEnd <= cursor) {
            break;
        }
        const UINT64 chunkEnd = (std::min)(end, regionEnd);
        if (mbi.State == MEM_COMMIT && IsReadableProtect(mbi.Protect)) {
            const size_t dstOff = static_cast<size_t>(cursor - addr);
            const size_t chunkLen = static_cast<size_t>(chunkEnd - cursor);
            SIZE_T got = 0;
            if (ReadProcessMemory(proc, reinterpret_cast<const void*>(static_cast<UINT_PTR>(cursor)),
                                  outBuf.data() + dstOff, chunkLen, &got) && got > 0u) {
                anyRead = true;
            }
        }
        cursor = chunkEnd;
    }
    return anyRead;
}

inline const rdna2::Pattern* Pattern2DFor(XG_SWIZZLE_MODE mode, UINT bytesPerElement) noexcept
{
    if (!bytesPerElement || (bytesPerElement & (bytesPerElement - 1u)) != 0u || bytesPerElement > 16u) {
        return nullptr;
    }
    const unsigned index = static_cast<unsigned>(std::countr_zero(bytesPerElement));
    if (rdna2::isXorSwizzleMode(mode)) {
        rdna2::logUnsupportedXorSwizzleMode(mode, false, bytesPerElement);
    }
    switch (mode) {
    case XG_SWIZZLE_MODE_256B_S:
        return &rdna2::tile256B_S[index];
    case XG_SWIZZLE_MODE_256B_D:
    case XG_SWIZZLE_MODE_256B_R:
        return &rdna2::tile256B_D[index];
    case XG_SWIZZLE_MODE_4KB_Z:
    case XG_SWIZZLE_MODE_4KB_S:
    case XG_SWIZZLE_MODE_4KB_Z_X:
    case XG_SWIZZLE_MODE_4KB_S_X:
        return &rdna2::tile4KiB_S[index];
    case XG_SWIZZLE_MODE_4KB_D:
    case XG_SWIZZLE_MODE_4KB_R:
    case XG_SWIZZLE_MODE_4KB_D_X:
    case XG_SWIZZLE_MODE_4KB_R_X:
        return &rdna2::tile4KiB_D[index];
    case XG_SWIZZLE_MODE_64KB_Z:
    case XG_SWIZZLE_MODE_64KB_S:
    case XG_SWIZZLE_MODE_64KB_Z_T:
    case XG_SWIZZLE_MODE_64KB_S_T:
    case XG_SWIZZLE_MODE_64KB_Z_X:
    case XG_SWIZZLE_MODE_64KB_S_X:
        return &rdna2::tile64KiB_S[index];
    case XG_SWIZZLE_MODE_64KB_D:
    case XG_SWIZZLE_MODE_64KB_R:
    case XG_SWIZZLE_MODE_64KB_D_T:
    case XG_SWIZZLE_MODE_64KB_R_T:
    case XG_SWIZZLE_MODE_64KB_D_X:
    case XG_SWIZZLE_MODE_64KB_R_X:
        return &rdna2::tile64KiB_D[index];
    default:
        return nullptr;
    }
}

inline const rdna2::Pattern3D* Pattern3DFor(XG_SWIZZLE_MODE mode, UINT bytesPerElement) noexcept
{
    if (!bytesPerElement || (bytesPerElement & (bytesPerElement - 1u)) != 0u || bytesPerElement > 16u) {
        return nullptr;
    }
    const unsigned index = static_cast<unsigned>(std::countr_zero(bytesPerElement));
    if (rdna2::isXorSwizzleMode(mode)) {
        rdna2::logUnsupportedXorSwizzleMode(mode, true, bytesPerElement);
    }
    // Thick 3D modes (_S / _D) use 3D microtiles with block[2] > 1.
    // Thin 3D modes (_Z / _R, e.g. 64KB_Z_X / 64KB_R_X) return nullptr here so
    // ComputeScarlettTextureLayout selects Pattern2DFor with block[2] == 1.
    switch (mode) {
    case XG_SWIZZLE_MODE_256B_S:
    case XG_SWIZZLE_MODE_256B_D:
        return &rdna2::tile256B_3D[index];
    case XG_SWIZZLE_MODE_4KB_S:
    case XG_SWIZZLE_MODE_4KB_D:
    case XG_SWIZZLE_MODE_4KB_S_X:
    case XG_SWIZZLE_MODE_4KB_D_X:
        return &rdna2::tile4KiB_3D[index];
    case XG_SWIZZLE_MODE_64KB_S:
    case XG_SWIZZLE_MODE_64KB_D:
    case XG_SWIZZLE_MODE_64KB_S_T:
    case XG_SWIZZLE_MODE_64KB_D_T:
    case XG_SWIZZLE_MODE_64KB_S_X:
    case XG_SWIZZLE_MODE_64KB_D_X:
        return &rdna2::tile64KiB_3D[index];
    default:
        return nullptr;
    }
}

inline constexpr bool IsZOrderSwizzleMode(XG_SWIZZLE_MODE mode) noexcept
{
    return mode == XG_SWIZZLE_MODE_4KB_Z || mode == XG_SWIZZLE_MODE_4KB_Z_X ||
           mode == XG_SWIZZLE_MODE_64KB_Z || mode == XG_SWIZZLE_MODE_64KB_Z_T ||
           mode == XG_SWIZZLE_MODE_64KB_Z_X;
}

inline constexpr bool IsThick3DSwizzleMode(XG_SWIZZLE_MODE mode) noexcept
{
    switch (mode) {
    case XG_SWIZZLE_MODE_256B_S:
    case XG_SWIZZLE_MODE_256B_D:
    case XG_SWIZZLE_MODE_4KB_S:
    case XG_SWIZZLE_MODE_4KB_D:
    case XG_SWIZZLE_MODE_4KB_S_X:
    case XG_SWIZZLE_MODE_4KB_D_X:
    case XG_SWIZZLE_MODE_64KB_S:
    case XG_SWIZZLE_MODE_64KB_D:
    case XG_SWIZZLE_MODE_64KB_S_T:
    case XG_SWIZZLE_MODE_64KB_D_T:
    case XG_SWIZZLE_MODE_64KB_S_X:
    case XG_SWIZZLE_MODE_64KB_D_X:
        return true;
    default:
        return false;
    }
}

inline XG_SWIZZLE_MODE ResolveSwizzleMode(const D3D12_RESOURCE_DESC& desc, rdna2::Format fmt) noexcept
{
    static_cast<void>(fmt);
    const UINT rawLayout = static_cast<UINT>(desc.Layout);
    if (rawLayout == static_cast<UINT>(D3D12_TEXTURE_LAYOUT_ROW_MAJOR) || rawLayout == kExplicitSwizzleFlag) {
        return XG_SWIZZLE_MODE_LINEAR;
    }
    if ((rawLayout & kExplicitSwizzleFlag) != 0u) {
        return static_cast<XG_SWIZZLE_MODE>(rawLayout & ~kExplicitSwizzleFlag);
    }
    if (rawLayout == static_cast<UINT>(D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE)) {
        return XG_SWIZZLE_MODE_64KB_S;
    }
    if (rawLayout == static_cast<UINT>(D3D12_TEXTURE_LAYOUT_UNKNOWN)) {
        if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
            (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
             desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)) {
            return XG_SWIZZLE_MODE_LINEAR;
        }
        if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u) {
            return XG_SWIZZLE_MODE_64KB_Z;
        }
        if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0u) {
            return XG_SWIZZLE_MODE_64KB_R;
        }
        return XG_SWIZZLE_MODE_4KB_S;
    }
    return XG_SWIZZLE_MODE_LINEAR;
}

inline bool ComputeScarlettTextureLayout(const D3D12_RESOURCE_DESC& desc, TextureLayout& out) noexcept
{
    constexpr UINT kMicroBlock256_2D[5][2] = {
        {16u, 16u}, {16u, 8u}, {8u, 8u}, {8u, 4u}, {4u, 4u}
    };
    constexpr UINT kMicroBlock256_3D[5][3] = {
        {8u, 4u, 8u}, {4u, 4u, 8u}, {4u, 4u, 4u}, {4u, 2u, 4u}, {2u, 2u, 4u}
    };

    out = {};
    const rdna2::Format fmt = rdna2::describe(desc.Format);
    if (!fmt.bytes || !fmt.texels || !std::has_single_bit(fmt.bytes) || fmt.bytes > 16u) {
        return false;
    }
    const bool volume = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D);
    const UINT mips = desc.MipLevels ? static_cast<UINT>(desc.MipLevels) : 1u;
    if (mips > XG_MAX_MIPS || !desc.Width || !desc.Height || !desc.DepthOrArraySize) {
        return false;
    }

    const XG_SWIZZLE_MODE mode = ResolveSwizzleMode(desc, fmt);
    const rdna2::Pattern* pat2d = nullptr;
    const rdna2::Pattern3D* pat3d = nullptr;
    if (mode != XG_SWIZZLE_MODE_LINEAR) {
        if (volume && IsThick3DSwizzleMode(mode)) {
            pat3d = Pattern3DFor(mode, fmt.bytes);
            if (!pat3d) {
                return false;
            }
        } else {
            pat2d = Pattern2DFor(mode, fmt.bytes);
            if (!pat2d) {
                return false;
            }
        }
    }

    out.format = fmt;
    out.volume = volume;
    out.slices = volume ? 1u : static_cast<UINT>(desc.DepthOrArraySize);
    out.mipLevels = mips;
    out.tailMip = mips;
    out.pattern2d = pat2d;
    out.pattern3d = pat3d;
    out.baseAlignmentBytes = pat3d
        ? static_cast<size_t>(pat3d->elements()) * fmt.bytes
        : (pat2d ? static_cast<size_t>(pat2d->pitchWidth) * pat2d->pitchHeight * fmt.bytes
                 : kLinearRowPitchAlignment);

    const UINT mip0W = (static_cast<UINT>(desc.Width) + fmt.texels - 1u) / fmt.texels;
    const UINT mip0H = (desc.Height + fmt.texels - 1u) / fmt.texels;
    UINT paddedW[XG_MAX_MIPS]{};
    UINT paddedH[XG_MAX_MIPS]{};
    for (UINT level = 0; level < mips; ++level) {
        auto& mip = out.mips[level];
        const UINT mipW = (std::max)(1u, static_cast<UINT>(desc.Width) >> level);
        const UINT mipH = (std::max)(1u, desc.Height >> level);
        mip.widthElements = (mipW + fmt.texels - 1u) / fmt.texels;
        mip.heightElements = (mipH + fmt.texels - 1u) / fmt.texels;
        paddedW[level] = (mip0W + ((1u << level) - 1u)) >> level;
        paddedH[level] = (mip0H + ((1u << level) - 1u)) >> level;
        mip.realDepth = volume ? (std::max)(1u, static_cast<UINT>(desc.DepthOrArraySize) >> level) : 1u;
        mip.paddedDepthOrArray = pat3d
            ? static_cast<UINT>(rdna2::align(mip.realDepth, pat3d->depth()))
            : mip.realDepth;
    }

    const bool isTiled = (pat2d != nullptr || pat3d != nullptr);
    if (isTiled) {
        const size_t tileSize = out.baseAlignmentBytes;
        const UINT blockLog2 = static_cast<UINT>(std::countr_zero(tileSize));
        const UINT bpeShift = static_cast<UINT>(std::countr_zero(fmt.bytes));
        const UINT blockW = pat3d ? pat3d->width() : pat2d->pitchWidth;
        const UINT blockH = pat3d ? pat3d->height() : pat2d->pitchHeight;
        const UINT blockD = pat3d ? pat3d->depth() : 1u;
        UINT tail = mips;
        size_t cursor = 0u;

        if (mips > 1u && blockLog2 >= 12u) {
            UINT tailMaxW = blockW;
            UINT tailMaxH = blockH;
            if (pat3d) {
                if (blockLog2 % 3u == 0u) {
                    tailMaxH >>= 1u;
                } else if (blockLog2 % 3u == 1u) {
                    tailMaxW >>= 1u;
                }
            } else {
                tailMaxW >>= 1u;
            }
            UINT fixedMaxW = tailMaxW;
            UINT fixedMaxH = tailMaxH;
            if (!volume && IsZOrderSwizzleMode(mode) && bpeShift <= 1u) {
                const UINT microW2 = kMicroBlock256_2D[bpeShift][0];
                const UINT microH2 = kMicroBlock256_2D[bpeShift][1];
                fixedMaxW /= (microW2 / kMicroBlock256_2D[2][0]);
                fixedMaxH /= (microH2 / kMicroBlock256_2D[2][1]);
            }
            const UINT effective = pat3d ? (blockLog2 - (blockLog2 - 8u) / 3u) : blockLog2;
            const UINT maxInTail = (effective <= 11u) ? (1u + (1u << (effective - 9u))) : (effective - 4u);
            for (UINT level = 0u; level < mips; ++level) {
                if (paddedW[level] <= fixedMaxW && paddedH[level] <= fixedMaxH &&
                    (mips - level) <= maxInTail) {
                    tail = level;
                    break;
                }
            }
            out.tailMip = tail;

            if (tail < mips) {
                cursor = tileSize;
                const UINT microW = pat3d ? kMicroBlock256_3D[bpeShift][0] : kMicroBlock256_2D[bpeShift][0];
                const UINT microH = pat3d ? kMicroBlock256_3D[bpeShift][1] : kMicroBlock256_2D[bpeShift][1];
                UINT pw = tailMaxW;
                UINT ph = tailMaxH;
                for (UINT level = tail; level < mips; ++level) {
                    auto& mip = out.mips[level];
                    const UINT m = maxInTail - 1u - (level - tail);
                    const UINT tailOff = (m > 6u) ? (16u << m) : (m << 8u);
                    UINT tx = 0u;
                    UINT ty = 0u;
                    for (UINT b = 0u; b < 6u; ++b) {
                        tx |= ((tailOff >> (9u + 2u * b)) & 1u) << b;
                        ty |= ((tailOff >> (8u + 2u * b)) & 1u) << b;
                    }
                    if ((blockLog2 & 1u) != 0u) {
                        const UINT tmp = tx;
                        tx = ty;
                        ty = tmp;
                        if ((bpeShift & 1u) != 0u) {
                            ty = (ty << 1u) | (tx & 1u);
                            tx >>= 1u;
                        }
                    }
                    mip.inMipTail = true;
                    mip.tailX = tx * microW;
                    mip.tailY = ty * microH;
                    mip.pitchElements = pw;
                    mip.paddedHeightElements = ph;
                    mip.rowPitchBytes = pw * fmt.bytes;
                    if (pat3d) {
                        mip.offsetBytes = 0u;
                        mip.slice2DSizeBytes = tileSize / blockD;
                        mip.sizeBytes = mip.slice2DSizeBytes * mip.paddedDepthOrArray;
                    } else {
                        mip.offsetBytes = tailOff;
                        mip.slice2DSizeBytes = static_cast<size_t>(pw) * ph * fmt.bytes;
                        mip.sizeBytes = mip.slice2DSizeBytes * mip.paddedDepthOrArray;
                    }
                    pw = (std::max)(pw >> 1u, microW);
                    ph = (std::max)(ph >> 1u, microH);
                }
            }
        }

        for (UINT idx = tail; idx > 0u; --idx) {
            const UINT level = idx - 1u;
            auto& mip = out.mips[level];
            mip.inMipTail = false;
            mip.tailX = 0u;
            mip.tailY = 0u;
            const UINT wBasis = (mips == 1u) ? mip.widthElements : paddedW[level];
            const UINT hBasis = (mips == 1u) ? mip.heightElements : paddedH[level];
            mip.pitchElements = static_cast<UINT>(rdna2::align(wBasis, blockW));
            mip.paddedHeightElements = static_cast<UINT>(rdna2::align(hBasis, blockH));
            mip.offsetBytes = cursor;
            mip.slice2DSizeBytes = static_cast<size_t>(mip.pitchElements) * mip.paddedHeightElements * fmt.bytes;
            mip.rowPitchBytes = mip.pitchElements * fmt.bytes;
            mip.sizeBytes = mip.slice2DSizeBytes * mip.paddedDepthOrArray;
            cursor += mip.slice2DSizeBytes * blockD;
        }

        const size_t totalSlabs = pat3d
            ? (rdna2::align(static_cast<size_t>(desc.DepthOrArraySize), blockD) / blockD)
            : (volume ? static_cast<size_t>(desc.DepthOrArraySize) : static_cast<size_t>(out.slices));
        out.arrayStrideBytes = cursor;
        out.totalBytes = cursor * totalSlabs;
        out.mip0Bytes = volume ? out.mips[0].sizeBytes : out.mips[0].slice2DSizeBytes;
        if (mips == 1u) {
            out.minResidentBytes = out.mip0Bytes;
        } else if (tail < mips) {
            out.minResidentBytes = tileSize;
        } else {
            out.minResidentBytes = volume ? out.mips[mips - 1u].sizeBytes : out.mips[mips - 1u].slice2DSizeBytes;
        }
    } else {
        out.tailMip = mips;
        size_t cursor = 0u;
        for (UINT level = 0; level < mips; ++level) {
            auto& mip = out.mips[level];
            mip.inMipTail = false;
            mip.tailX = 0u;
            mip.tailY = 0u;
            mip.pitchElements = static_cast<UINT>(
                rdna2::align(static_cast<size_t>(mip.widthElements) * fmt.bytes, kLinearRowPitchAlignment) /
                fmt.bytes);
            mip.paddedHeightElements = mip.heightElements;
            mip.offsetBytes = cursor;
            mip.slice2DSizeBytes = static_cast<size_t>(mip.pitchElements) * mip.paddedHeightElements * fmt.bytes;
            cursor += mip.slice2DSizeBytes * (volume ? mip.paddedDepthOrArray : 1u);
            mip.rowPitchBytes = mip.pitchElements * fmt.bytes;
            mip.sizeBytes = mip.slice2DSizeBytes * mip.paddedDepthOrArray;
        }
        out.arrayStrideBytes = cursor;
        out.totalBytes = cursor * out.slices;
        out.mip0Bytes = volume ? out.mips[0].sizeBytes : out.mips[0].slice2DSizeBytes;
        out.minResidentBytes = out.mip0Bytes;
    }
    return out.totalBytes > 0u && out.mip0Bytes > 0u && out.minResidentBytes > 0u;
}

inline size_t OffsetWithinMip2D(const TextureLayout& layout, const MipLayout& mip,
                                UINT x, UINT y) noexcept
{
    if (!layout.pattern2d) {
        return static_cast<size_t>(y) * mip.rowPitchBytes + static_cast<size_t>(x) * layout.format.bytes;
    }
    if (mip.inMipTail) {
        return static_cast<size_t>(layout.pattern2d->encode(x + mip.tailX, y + mip.tailY)) * layout.format.bytes;
    }
    const UINT w = layout.pattern2d->width();
    const UINT h = layout.pattern2d->height();
    const size_t tile = static_cast<size_t>(y / h) * (mip.pitchElements / w) + (x / w);
    return (tile * w * h + layout.pattern2d->encode(x % w, y % h)) * layout.format.bytes;
}

inline size_t OffsetWithinMip3D(const TextureLayout& layout, const MipLayout& mip,
                                UINT x, UINT y, UINT z) noexcept
{
    const UINT w = layout.pattern3d->width();
    const UINT h = layout.pattern3d->height();
    const UINT d = layout.pattern3d->depth();
    const UINT lz = z % d;
    if (mip.inMipTail) {
        return static_cast<size_t>(layout.pattern3d->encode(x + mip.tailX, y + mip.tailY, lz)) *
               layout.format.bytes;
    }
    const size_t tilesX = static_cast<size_t>(mip.pitchElements / w);
    const size_t tile = static_cast<size_t>(y / h) * tilesX + (x / w);
    return (tile * layout.pattern3d->elements() + layout.pattern3d->encode(x % w, y % h, lz)) *
           layout.format.bytes;
}

inline void DetileSubresource(const TextureLayout& layout, UINT slice, UINT level,
                              const std::byte* srcData, size_t srcTotalBytes,
                              std::byte* dstSub, size_t dstSubCapacity,
                              size_t dstRowPitch, size_t dstSlicePitch,
                              UINT dstRows, UINT dstDepth, size_t dstRowBytes) noexcept
{
    const auto& mip = layout.mips[level];
    const UINT bpe = layout.format.bytes;
    const UINT copyHeight = (std::min)(mip.heightElements, dstRows);
    const UINT copyDepth = (std::min)(mip.realDepth, dstDepth);
    const size_t copyRowBytes = (std::min)(static_cast<size_t>(mip.widthElements) * bpe, dstRowBytes);
    const UINT copyWidthElems = static_cast<UINT>(copyRowBytes / bpe);

    if (layout.pattern3d) {
        const UINT tileW = layout.pattern3d->width();
        const UINT tileH = layout.pattern3d->height();
        const UINT tileD = layout.pattern3d->depth();
        if (mip.inMipTail &&
            (copyWidthElems + mip.tailX > tileW || copyHeight + mip.tailY > tileH)) {
            return;
        }
        for (UINT z = 0u; z < copyDepth; ++z) {
            const size_t dstSliceOff = static_cast<size_t>(z) * dstSlicePitch;
            const size_t slabBase = static_cast<size_t>(z / tileD) * layout.arrayStrideBytes +
                                    (mip.inMipTail ? 0u : mip.offsetBytes);
            for (UINT y = 0u; y < copyHeight; ++y) {
                const size_t dstRowOff = dstSliceOff + static_cast<size_t>(y) * dstRowPitch;
                for (UINT x = 0u; x < copyWidthElems; ++x) {
                    const size_t dstOff = dstRowOff + static_cast<size_t>(x) * bpe;
                    const size_t innerOff = OffsetWithinMip3D(layout, mip, x, y, z);
                    if (slabBase <= srcTotalBytes && innerOff <= srcTotalBytes - slabBase &&
                        bpe <= srcTotalBytes - slabBase - innerOff &&
                        dstOff <= dstSubCapacity && bpe <= dstSubCapacity - dstOff) {
                        const size_t srcOff = slabBase + innerOff;
                        std::memcpy(dstSub + dstOff, srcData + srcOff, bpe);
                    }
                }
            }
        }
        return;
    }

    if (!layout.pattern2d) {
        const size_t base = mip.offsetBytes + static_cast<size_t>(slice) * layout.arrayStrideBytes;
        for (UINT z = 0u; z < copyDepth; ++z) {
            const size_t dstSliceOff = static_cast<size_t>(z) * dstSlicePitch;
            const size_t srcSliceOff = base + static_cast<size_t>(z) * mip.slice2DSizeBytes;
            for (UINT y = 0u; y < copyHeight; ++y) {
                const size_t dstOff = dstSliceOff + static_cast<size_t>(y) * dstRowPitch;
                const size_t srcOff = srcSliceOff + static_cast<size_t>(y) * mip.rowPitchBytes;
                if (srcOff <= srcTotalBytes && copyRowBytes <= srcTotalBytes - srcOff &&
                    dstOff <= dstSubCapacity && copyRowBytes <= dstSubCapacity - dstOff) {
                    std::memcpy(dstSub + dstOff, srcData + srcOff, copyRowBytes);
                }
            }
        }
        return;
    }

    if (mip.inMipTail &&
        (copyWidthElems + mip.tailX > layout.pattern2d->width() ||
         copyHeight + mip.tailY > layout.pattern2d->height())) {
        return;
    }
    for (UINT z = 0u; z < copyDepth; ++z) {
        const size_t dstSliceOff = static_cast<size_t>(z) * dstSlicePitch;
        const size_t sliceIdx = layout.volume ? static_cast<size_t>(z) : static_cast<size_t>(slice);
        const size_t sliceBase = sliceIdx * layout.arrayStrideBytes;
        const size_t base = mip.inMipTail ? sliceBase : (sliceBase + mip.offsetBytes);
        for (UINT y = 0u; y < copyHeight; ++y) {
            const size_t dstRowOff = dstSliceOff + static_cast<size_t>(y) * dstRowPitch;
            for (UINT x = 0u; x < copyWidthElems; ++x) {
                const size_t dstOff = dstRowOff + static_cast<size_t>(x) * bpe;
                const size_t innerOff = OffsetWithinMip2D(layout, mip, x, y);
                if (mip.inMipTail &&
                    (innerOff > layout.baseAlignmentBytes || bpe > layout.baseAlignmentBytes - innerOff)) {
                    continue;
                }
                if (base <= srcTotalBytes && innerOff <= srcTotalBytes - base &&
                    bpe <= srcTotalBytes - base - innerOff &&
                    dstOff <= dstSubCapacity && bpe <= dstSubCapacity - dstOff) {
                    const size_t srcOff = base + innerOff;
                    std::memcpy(dstSub + dstOff, srcData + srcOff, bpe);
                }
            }
        }
    }
}

} // namespace pc_compat::srv_backing
