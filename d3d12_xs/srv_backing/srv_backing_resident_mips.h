#pragma once

#include "../uma_upload/uma_subresource_transfer.h"
#include <vector>

namespace pc_compat::srv_backing {

// Safely copies only committed mips [minMip .. layout.mipLevels - 1] into a zero-padded
// buffer of layout.totalSizeBytes without touching mips < minMip (preserving PAGE_GUARD on mip 0).
inline bool ReadResidentMipsIntoBuffer(
    const ScarlettTextureLayout& layout,
    UINT64 titleAddr,
    UINT minMip,
    std::vector<std::byte>& outBuf,
    bool& outAnyNonZero,
    UINT* outFirstNonZeroMip = nullptr) noexcept
{
    outAnyNonZero = false;
    if (outFirstNonZeroMip) *outFirstNonZeroMip = UINT_MAX;
    outBuf.clear();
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
                outBuf.clear();
                outAnyNonZero = false;
                if (outFirstNonZeroMip) *outFirstNonZeroMip = UINT_MAX;
                return false;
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
                } catch (...) {
                    return false;
                }
                allocated = true;
            }
            probeIndex = 0u;
            const bool needScan = !outAnyNonZero || (outFirstNonZeroMip != nullptr && mip < *outFirstNonZeroMip);
            bool segNonZero = false;
            const bool copied = uma_upload_detail::VisitStorageSegments(storage, base,
                [&](uintptr_t va, size_t, size_t bytes) noexcept {
                    auto* dst = outBuf.data() + dstOff + (va - base);
                    if (!uma_upload::CopyProbedUmaBytes(va, probes[probeIndex++], dst, bytes))
                        return false;
                    if (needScan && !segNonZero) {
                        return uma_upload_detail::ScanUmaBytesGuarded(dst, bytes, segNonZero);
                    }
                    return true;
                });
            if (!copied) {
                // A remap raced the probe; discard the partial snapshot.
                outBuf.clear();
                outAnyNonZero = false;
                if (outFirstNonZeroMip) *outFirstNonZeroMip = UINT_MAX;
                return false;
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
