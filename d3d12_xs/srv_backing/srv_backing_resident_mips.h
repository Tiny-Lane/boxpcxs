#pragma once

#include "../uma_upload/uma_upload_detile.h"
#include "srv_backing_layout.h"
#include <vector>

namespace pc_compat::srv_backing {

inline bool IsPacked2DTailMip(const ScarlettTextureLayout& layout, UINT mip) noexcept
{
    return !layout.volume && layout.mips[mip].inMipTail && layout.pattern2d != nullptr;
}

// This leaf consumes either a previously guarded snapshot or a probed guest
// window. SEH still covers the latter if the mapping changes before detiling.
inline __declspec(noinline) bool DetileSubresourceToScratchSeh(
    const ScarlettTextureLayout& layout, UINT mipIdx, const std::byte* srcPtr,
    size_t availBytes, std::byte* dstScratch, size_t linearBytes,
    UINT rowBytes, UINT heightElements, UINT elemBytes, UINT slice) noexcept
{
    __try {
        return uma_upload_detail::TransferSubresource<false>(
            layout, mipIdx, srcPtr, availBytes, dstScratch, linearBytes,
            rowBytes, heightElements, 1u, elemBytes, /*expandB4G4R4A4=*/false, slice);
    } __except (uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        return false;
    }
}

// Classify the active texels of one packed mip. A non-zero byte in a sibling
// mip or in the tile's padding says nothing about this mip's contents.
inline bool TryScanPackedTailMip(const ScarlettTextureLayout& layout, UINT slice, UINT mipIdx,
                                  const std::byte* src, size_t srcBytes, bool& outNonZero) noexcept
{
    outNonZero = false;
    const auto& mip = layout.mips[mipIdx];
    const size_t elemBytes = layout.format.bytes;
    if (!elemBytes || !mip.widthElements || !mip.heightElements ||
        mip.widthElements > UINT_MAX / elemBytes) return false;
    const UINT rowBytes = static_cast<UINT>(mip.widthElements * elemBytes);
    if (mip.heightElements > srcBytes / rowBytes) return false;
    const size_t linearBytes = size_t(rowBytes) * mip.heightElements;
    static thread_local std::unique_ptr<std::byte[]> scratch;
    static thread_local size_t scratchCapacity = 0u;
    if (!uma_upload_detail::EnsurePackedScratch(scratch, scratchCapacity, linearBytes) ||
        !DetileSubresourceToScratchSeh(layout, mipIdx, src, srcBytes, scratch.get(), linearBytes,
                                      rowBytes, mip.heightElements, static_cast<UINT>(elemBytes), slice)) {
        return false;
    }
    outNonZero = uma_upload_detail::StreamFindFirstNonZeroUmaUnchecked(scratch.get(), linearBytes) < linearBytes;
    return true;
}

inline bool ScanPackedTailMipHasNonZeroBytesSeh(
    const ScarlettTextureLayout& layout, UINT slice, UINT mipIdx, UINT64 baseVa,
    bool* outExactScan = nullptr) noexcept
{
    if (outExactScan) *outExactScan = false;
    if (!baseVa || mipIdx >= layout.mipLevels || slice >= layout.slices ||
        !IsPacked2DTailMip(layout, mipIdx) ||
        (slice && layout.arrayStrideBytes > SIZE_MAX / slice)) return false;
    const auto& mip = layout.mips[mipIdx];
    const size_t sliceOff = size_t(slice) * layout.arrayStrideBytes;
    const size_t subBytes = layout.SubresourceBytes(mip);
    if (!subBytes || sliceOff > layout.totalSizeBytes ||
        mip.offsetBytes > layout.totalSizeBytes - sliceOff) return false;
    const size_t srcOff = sliceOff + mip.offsetBytes;
    if (subBytes > layout.totalSizeBytes - srcOff || srcOff > UINT64_MAX - baseVa) return false;
    const UINT64 srcVa = baseVa + srcOff;
    const auto probe = QueryUmaRangeStateFastCached(srcVa, subBytes);
    if (!probe.readable) return false;
    const UINT64 readVa = probe.cpuVa ? probe.cpuVa : srcVa;
    bool nonZero = false;
    if (!TryScanPackedTailMip(layout, slice, mipIdx,
            reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(readVa)), subBytes, nonZero)) return false;
    if (outExactScan) *outExactScan = (readVa == srcVa);
    return nonZero;
}

// Safely copies only committed mips [minMip .. layout.mipLevels - 1] into a zero-padded
// buffer of layout.totalSizeBytes without touching mips < minMip (preserving PAGE_GUARD on mip 0).
inline bool ReadResidentMipsIntoBuffer(
    const ScarlettTextureLayout& layout,
    UINT64 titleAddr,
    UINT minMip,
    std::vector<std::byte>& outBuf,
    bool& outAnyNonZero,
    UINT* outFirstNonZeroMip = nullptr,
    std::vector<UINT>* outResidentSubresources = nullptr) noexcept
{
    const auto clearSnapshot = [&]() noexcept {
        outBuf.clear();
        outAnyNonZero = false;
        if (outFirstNonZeroMip) *outFirstNonZeroMip = UINT_MAX;
        if (outResidentSubresources) outResidentSubresources->clear();
        return false;
    };
    clearSnapshot();
    if (titleAddr == 0ull || layout.totalSizeBytes == 0u || minMip >= layout.mipLevels) {
        return false;
    }
    // Probe only segments belonging to each mip, retaining their resolved aliases.
    std::vector<pc_compat::uma_upload::UmaRangeProbeResult> probes;
    bool allocated = false;
    bool anyCopied = false;
    for (UINT slice = 0u; slice < layout.slices; ++slice) {
        if (slice && layout.arrayStrideBytes > SIZE_MAX / slice) break;
        const size_t sliceBase = static_cast<size_t>(slice) * layout.arrayStrideBytes;
        for (UINT mip = minMip; mip < layout.mipLevels; ++mip) {
            const auto& m = layout.mips[mip];
            const auto storage = layout.SubresourceStorage(m);
            const size_t spanBytes = storage.SpanBytes();
            if (!spanBytes || sliceBase > layout.totalSizeBytes ||
                m.offsetBytes > layout.totalSizeBytes - sliceBase) continue;
            const size_t dstOff = sliceBase + m.offsetBytes;
            if (spanBytes > layout.totalSizeBytes - dstOff ||
                dstOff > UINT64_MAX - titleAddr ||
                spanBytes > UINT64_MAX - titleAddr - dstOff) continue;

            // Retain resolved aliases across the probe and copy phases. The
            // shared walker excludes gaps and coalesces contiguous ranges.
            const uintptr_t base = static_cast<uintptr_t>(titleAddr + dstOff);
            const UINT segments = storage.strideBytes == storage.segmentBytes ? 1u : storage.count;
            try {
                probes.resize(segments);
            } catch (...) {
                return clearSnapshot();
            }
            size_t probeIndex = 0u;
            if (!uma_upload_detail::VisitStorageSegments(storage, base,
                    [&](uintptr_t va, size_t, size_t bytes) noexcept {
                        auto& probe = probes[probeIndex++];
                        probe = uma_upload::QueryUmaRangeStateZeroExcept(va, bytes);
                        return probe.readable && probe.cpuVa != 0ull;
                    })) continue;
            if (!allocated) {
                try {
                    outBuf.assign(layout.totalSizeBytes, std::byte{0});
                    if (outResidentSubresources) {
                        outResidentSubresources->reserve(size_t(layout.slices) * (layout.mipLevels - minMip));
                    }
                } catch (...) {
                    return clearSnapshot();
                }
                allocated = true;
            }
            probeIndex = 0u;
            const bool needScan = !outAnyNonZero || (outFirstNonZeroMip != nullptr && mip < *outFirstNonZeroMip);
            const bool scanPackedMip = needScan && IsPacked2DTailMip(layout, mip);
            bool segNonZero = false;
            const bool copied = uma_upload_detail::VisitStorageSegments(storage, base,
                [&](uintptr_t va, size_t, size_t bytes) noexcept {
                    auto* dst = outBuf.data() + dstOff + (va - base);
                    if (!uma_upload::CopyProbedUmaBytes(va, probes[probeIndex++], dst, bytes))
                        return false;
                    if (needScan && !segNonZero && !scanPackedMip) {
                        return uma_upload_detail::ScanUmaBytesGuarded(dst, bytes, segNonZero);
                    }
                    return true;
                });
            if (!copied || (scanPackedMip && !TryScanPackedTailMip(
                    layout, slice, mip, outBuf.data() + dstOff, spanBytes, segNonZero))) {
                // A remap raced the probe; discard the partial snapshot.
                return clearSnapshot();
            }
            // A copied zero mip is resident; a skipped mip only looks zero in outBuf.
            if (outResidentSubresources) {
                outResidentSubresources->push_back(slice * layout.mipLevels + mip);
            }
            if (segNonZero) {
                outAnyNonZero = true;
                if (outFirstNonZeroMip && mip < *outFirstNonZeroMip) {
                    *outFirstNonZeroMip = mip;
                }
            }
            anyCopied = true;
        }
    }
    return anyCopied;
}

} // namespace pc_compat::srv_backing
