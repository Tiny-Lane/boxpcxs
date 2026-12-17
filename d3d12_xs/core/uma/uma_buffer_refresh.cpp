#include "uma_buffer_refresh_internal.h"
#include "uma_sync_shared.h"
#include "../cmdlist/cmdlist_core_internal.h"

#include "../../../common/phase_profile_clock.h"
#include "../../../common/scarlett_native_unwrap.h"
#include "../../memory/scarlett_mapped_identity.h"
#include "../../memory/scarlett_memory_domains.h"
#include "../../memory/scarlett_writable_buffer_publication.h"
#include "../../scarlett_compute_binding.h"
#include "../../uma_upload/uma_upload_memory.h"

#if defined(_DEBUG)
#include "../../scarlett_resource_proxy.h"
#include <cassert>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal::uma_refresh_detail {
namespace {

using Microsoft::WRL::ComPtr;

bool StageUmaBufferPayload(
    ThreadStagingBlock& staging,
    ID3D12Device& device,
    std::span<const std::byte> payload,
    ComPtr<ID3D12Resource>& outResource,
    UINT64& outOffset) noexcept
{
    std::byte* mapped = nullptr;
    bool needsUnmap = false;
    if (!staging.Allocate(device, payload.size(), outResource, mapped, outOffset, needsUnmap) ||
        !outResource || !mapped) {
        return false;
    }
    std::memcpy(mapped, payload.data(), payload.size());
    if (needsUnmap) {
        const D3D12_RANGE written{0u, payload.size()};
        outResource->Unmap(0u, &written);
    }
    return true;
}

HRESULT RecordInlineUmaBufferCopies(
    const UmaBufferRefreshContext& ctx,
    ID3D12Resource* nativeBuffer,
    UINT64 nativeBaseOffset,
    ID3D12Resource* staging,
    UINT64 stagingOffset,
    std::span<const DirtySlice> slices) noexcept
{
    if (!cmdlist_core_detail::RetainTransferResourceDedup(*ctx.transferResources, nativeBuffer) ||
        !cmdlist_core_detail::RetainTransferResourceDedup(*ctx.transferResources, staging)) {
        return E_OUTOFMEMORY;
    }
    if (IsWritableBufferUseTracked(nativeBuffer)) {
        if (ctx.writableBufferOwnership) {
            auto& changes = *ctx.writableBufferOwnership;
            const auto start = changes.size();
            try {
                for (const auto& slice : slices) {
                    const UINT64 begin = nativeBaseOffset + slice.dstOffset;
                    changes.push_back({nativeBuffer, {begin, begin + slice.bytes}, WritableBufferOwner::CpuUpload});
                }
            } catch (...) {
                changes.resize(start);
                return E_OUTOFMEMORY;
            }
        } else {
            GpuWrittenResourceTracker::Instance().MarkUnprovenMigrationOwnership(nativeBuffer);
        }
    }

    const bool copyQueueImplicitCommon = (ctx.cmdList->GetType() == D3D12_COMMAND_LIST_TYPE_COPY);
    const auto previousState = ctx.computeRecording
        ? ctx.computeRecording->UmaPoolStateBeforeCopy(nativeBuffer)
        : D3D12_RESOURCE_STATE_COMMON;
    const bool needsTransition = !copyQueueImplicitCommon && previousState != D3D12_RESOURCE_STATE_COPY_DEST;
    if (needsTransition) {
        D3D12_RESOURCE_BARRIER toCopy{};
        toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy.Transition = {nativeBuffer, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                             previousState, D3D12_RESOURCE_STATE_COPY_DEST};
        ctx.cmdList->ResourceBarrier(1u, &toCopy);
    }
    for (const auto& slice : slices) {
        ctx.cmdList->CopyBufferRegion(
            nativeBuffer, nativeBaseOffset + slice.dstOffset, staging,
            stagingOffset + static_cast<UINT64>(slice.payloadOffset), slice.bytes);
    }
    if (ctx.onGpuBufferCopy && ctx.listKey) {
        ctx.onGpuBufferCopy(ctx.listKey, nativeBuffer);
    }
    if (needsTransition) {
        D3D12_RESOURCE_BARRIER restore{};
        restore.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        restore.Transition = {nativeBuffer, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_COPY_DEST, previousState};
        ctx.cmdList->ResourceBarrier(1u, &restore);
    }
    return S_OK;
}

void AppendDirtySlice(
    std::vector<DirtySlice>& slices,
    std::vector<std::byte>& payload,
    UINT64 dstOffset,
    const std::byte* data,
    UINT64 bytes)
{
    if (!data || bytes == 0ull) {
        return;
    }
    const size_t payloadOffset = payload.size();
    payload.insert(payload.end(), data, data + static_cast<size_t>(bytes));
    if (!slices.empty()) {
        auto& prev = slices.back();
        if (prev.dstOffset + prev.bytes == dstOffset &&
            prev.payloadOffset + prev.bytes == payloadOffset) {
            prev.bytes += bytes;
            return;
        }
    }
    slices.push_back(DirtySlice{dstOffset, payloadOffset, bytes});
}

// Appends CPU-owned sub-spans of [pageOff, pageOff + pageLen) after subtracting
// GPU-written intervals. Returns true if at least one byte was appended.
bool AppendPageExcludingGpuWritten(
    std::vector<DirtySlice>& slices,
    std::vector<std::byte>& payload,
    UINT64 pageOff,
    const std::byte* pageData,
    UINT64 pageLen,
    bool gpuWhole,
    const std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange>& gpuRanges,
    UINT64& ioGpuSkippedPages)
{
    if (gpuWhole) {
        ++ioGpuSkippedPages;
        return false;
    }
    if (gpuRanges.empty()) {
        AppendDirtySlice(slices, payload, pageOff, pageData, pageLen);
        return true;
    }
    const UINT64 pageEnd = pageOff + pageLen;
    UINT64 cursor = pageOff;
    bool appendedAny = false;
    const auto first = std::upper_bound(
        gpuRanges.begin(), gpuRanges.end(), pageOff,
        [](UINT64 value, const pc_compat::GpuWrittenResourceTracker::ByteRange& r) noexcept {
            return value < r.end;
        });
    for (auto it = first; it != gpuRanges.end() && it->begin < pageEnd; ++it) {
        if (it->begin > cursor) {
            const UINT64 segEnd = (std::min)(it->begin, pageEnd);
            const UINT64 segLen = segEnd - cursor;
            AppendDirtySlice(slices, payload, cursor, pageData + (cursor - pageOff), segLen);
            appendedAny = true;
        }
        if (it->end >= pageEnd) {
            cursor = pageEnd;
            break;
        }
        if (it->end > cursor) {
            cursor = it->end;
        }
    }
    if (cursor < pageEnd) {
        AppendDirtySlice(slices, payload, cursor, pageData + (cursor - pageOff), pageEnd - cursor);
        appendedAny = true;
    }
    if (!appendedAny) {
        ++ioGpuSkippedPages;
    }
    return appendedAny;
}

enum class PageGpuCoverage : uint8_t {
    None = 0u,
    Partial = 1u,
    Full = 2u,
};

PageGpuCoverage ClassifyPageGpuWritten(
    UINT64 pageOff,
    UINT64 pageLen,
    bool gpuWhole,
    const std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange>& gpuRanges) noexcept
{
    if (gpuWhole) {
        return PageGpuCoverage::Full;
    }
    if (gpuRanges.empty() || pageLen == 0ull) {
        return PageGpuCoverage::None;
    }
    const UINT64 pageEnd = pageOff + pageLen;
    const auto it = std::upper_bound(
        gpuRanges.begin(), gpuRanges.end(), pageOff,
        [](UINT64 value, const pc_compat::GpuWrittenResourceTracker::ByteRange& r) noexcept {
            return value < r.end;
        });
    if (it == gpuRanges.end() || it->begin >= pageEnd) {
        return PageGpuCoverage::None;
    }
    if (it->begin <= pageOff && it->end >= pageEnd) {
        return PageGpuCoverage::Full;
    }
    return PageGpuCoverage::Partial;
}

UINT64 ProjectedPageUploadHashKey(
    UINT64 pageOff, UINT64 pageLen, PageGpuCoverage coverage,
    const std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange>& gpuRanges) noexcept
{
    // A hash from a clipped upload is valid only under the same protection.
    // Ignore ownership changes elsewhere in the native buffer.
    if (coverage == PageGpuCoverage::None) return 0ull;
    if (coverage == PageGpuCoverage::Full) return UINT64_MAX;
    using pc_compat::d3d12_internal::cmdlist3d::uma_internal::SplitMix64;
    const UINT64 pageEnd = pageOff + pageLen;
    const auto first = std::upper_bound(
        gpuRanges.begin(), gpuRanges.end(), pageOff,
        [](UINT64 value, const pc_compat::GpuWrittenResourceTracker::ByteRange& r) noexcept {
            return value < r.end;
        });
    UINT64 key = 0ull;
    for (auto it = first; it != gpuRanges.end() && it->begin < pageEnd; ++it) {
        const UINT64 begin = (std::max)(it->begin, pageOff) - pageOff;
        const UINT64 end = (std::min)(it->end, pageEnd) - pageOff;
        key = SplitMix64(key ^ (begin << 32u) ^ end);
    }
    return key == 0ull || key == UINT64_MAX ? 1ull : key;
}

// Appends exact changed DWORD-aligned runs between liveData and baselineData within
// [subBegin, subEnd) (page-relative), recording reclaimed native-buffer byte
// intervals so neighboring GPU-written bytes in the same 4 KiB page stay intact.
// Keeps dirtySlices and pendingGpuClears strictly 1:1 on exact 4-byte-aligned
// changed runs without bridging across unchanged gaps (bridging <= 28B gaps
// clobbers 24B GPU-written fields inside 80B projected structs).
bool AppendChangedRunsInSubrange(
    std::vector<DirtySlice>& slices,
    std::vector<std::byte>& payload,
    std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange>& pendingGpuClears,
    UINT64 nativeBaseOffset,
    UINT64 pageOff,
    const std::byte* liveData,
    const std::byte* baselineData,
    size_t subBegin,
    size_t subEnd,
    size_t existingGpuRangeCount = 0u)
{
    if (!liveData || !baselineData || subBegin >= subEnd) {
        return false;
    }
    constexpr size_t kMaxInteriorSplitRanges = 128u;
    bool appendedAny = false;
    size_t i = subBegin;
    while (i < subEnd) {
        while (i + 8u <= subEnd &&
               std::memcmp(liveData + i, baselineData + i, 8u) == 0) {
            i += 8u;
        }
        while (i < subEnd && liveData[i] == baselineData[i]) {
            ++i;
        }
        if (i >= subEnd) {
            break;
        }
        // Align each changed run to 4-byte DWORD boundaries within [subBegin, subEnd)
        // so rewriting a 32-bit float/uint whose low/high bytes happen to match the
        // old baseline (e.g. 0x00000000 <-> 0x3F800000 / 0xBF800000) overwrites and
        // reclaims the entire 32-bit word instead of leaving stale GPU bytes behind.
        const size_t runBegin = (std::max)(subBegin, i & ~size_t{3u});
        size_t runEnd = (std::min)(subEnd, (i + 4u) & ~size_t{3u});
        i = runEnd;
        while (i < subEnd) {
            const size_t nextDwordEnd = (std::min)(subEnd, (i + 4u) & ~size_t{3u});
            if (std::memcmp(liveData + i, baselineData + i, nextDwordEnd - i) == 0) {
                break;
            }
            runEnd = nextDwordEnd;
            i = nextDwordEnd;
        }
        const UINT64 runBytes = static_cast<UINT64>(runEnd - runBegin);
        const UINT64 dstOff = pageOff + static_cast<UINT64>(runBegin);
        AppendDirtySlice(slices, payload, dstOff, liveData + runBegin, runBytes);
        const UINT64 nativeBegin = nativeBaseOffset + dstOff;
        const UINT64 nativeEnd = nativeBaseOffset + dstOff + runBytes;
        const bool touchesSubEdge = (runBegin == subBegin || runEnd == subEnd);
        if (!pendingGpuClears.empty() && pendingGpuClears.back().end == nativeBegin) {
            pendingGpuClears.back().end = nativeEnd;
        } else if (touchesSubEdge ||
                   (existingGpuRangeCount + pendingGpuClears.size()) < kMaxInteriorSplitRanges) {
            pendingGpuClears.push_back(
                pc_compat::GpuWrittenResourceTracker::ByteRange{nativeBegin, nativeEnd});
        }
        appendedAny = true;
    }
    return appendedAny;
}

// Projected-buffer page merger:
// - Non-GPU-written gaps are uploaded via AppendDirtySlice.
// - GPU-written intervals are byte-diffed against baselineData (when available) so
//   genuine CPU writes inside GPU-written intervals upload ONLY exact changed byte runs
//   and reclaim GpuWrittenResourceTracker ownership strictly for those runs.
bool AppendProjectedPageWithChangedRuns(
    std::vector<DirtySlice>& slices,
    std::vector<std::byte>& payload,
    std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange>& pendingGpuClears,
    UINT64 nativeBaseOffset,
    UINT64 pageOff,
    const std::byte* liveData,
    UINT64 pageLen,
    const std::byte* baselineData,
    bool gpuWhole,
    const std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange>& gpuRanges,
    UINT64& ioGpuSkippedPages,
    bool& outReclaimedAnyGpu)
{
    outReclaimedAnyGpu = false;
    if (pageLen == 0ull || !liveData) {
        return false;
    }
    if (gpuWhole) {
        if (!baselineData) {
            ++ioGpuSkippedPages;
            return false;
        }
        outReclaimedAnyGpu = AppendChangedRunsInSubrange(
            slices, payload, pendingGpuClears, nativeBaseOffset, pageOff,
            liveData, baselineData, 0u, static_cast<size_t>(pageLen), 1u);
        if (!outReclaimedAnyGpu) {
            ++ioGpuSkippedPages;
        }
        return outReclaimedAnyGpu;
    }
    if (gpuRanges.empty()) {
        AppendDirtySlice(slices, payload, pageOff, liveData, pageLen);
        return true;
    }
    const UINT64 pageEnd = pageOff + pageLen;
    UINT64 cursor = pageOff;
    bool appendedAny = false;
    const auto first = std::upper_bound(
        gpuRanges.begin(), gpuRanges.end(), pageOff,
        [](UINT64 value, const pc_compat::GpuWrittenResourceTracker::ByteRange& r) noexcept {
            return value < r.end;
        });
    for (auto it = first; it != gpuRanges.end() && it->begin < pageEnd; ++it) {
        if (it->begin > cursor) {
            const UINT64 gapEnd = (std::min)(it->begin, pageEnd);
            AppendDirtySlice(slices, payload, cursor, liveData + (cursor - pageOff), gapEnd - cursor);
            appendedAny = true;
            cursor = gapEnd;
        }
        const UINT64 gpuBegin = (std::max)(it->begin, cursor);
        const UINT64 gpuEnd = (std::min)(it->end, pageEnd);
        if (gpuEnd > gpuBegin) {
            if (baselineData &&
                AppendChangedRunsInSubrange(
                    slices, payload, pendingGpuClears, nativeBaseOffset, pageOff,
                    liveData, baselineData,
                    static_cast<size_t>(gpuBegin - pageOff),
                    static_cast<size_t>(gpuEnd - pageOff),
                    gpuRanges.size())) {
                appendedAny = true;
                outReclaimedAnyGpu = true;
            }
            cursor = gpuEnd;
        }
        if (cursor >= pageEnd) {
            break;
        }
    }
    if (cursor < pageEnd) {
        AppendDirtySlice(slices, payload, cursor, liveData + (cursor - pageOff), pageEnd - cursor);
        appendedAny = true;
    }
    if (!appendedAny) {
        ++ioGpuSkippedPages;
    }
    return appendedAny;
}

// Recomputes ProjectedPageUploadHashKey after subtracting newly reclaimed byte runs
// on [pageOff, pageOff + pageLen) so the next refresh hits subPageHashes immediately.
UINT64 ProjectedPageUploadHashKeyAfterClears(
    UINT64 nativeBaseOffset,
    UINT64 pageOff,
    UINT64 pageLen,
    bool gpuWhole,
    const std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange>& gpuRanges,
    const std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange>& pendingGpuClears,
    size_t clearBeginIdx) noexcept
{
    const UINT64 pageEnd = pageOff + pageLen;
    std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange> rem;
    try {
        if (gpuWhole) {
            rem.push_back({pageOff, pageEnd});
        } else {
            const auto first = std::upper_bound(
                gpuRanges.begin(), gpuRanges.end(), pageOff,
                [](UINT64 value, const pc_compat::GpuWrittenResourceTracker::ByteRange& r) noexcept {
                    return value < r.end;
                });
            for (auto it = first; it != gpuRanges.end() && it->begin < pageEnd; ++it) {
                const UINT64 b = (std::max)(it->begin, pageOff);
                const UINT64 e = (std::min)(it->end, pageEnd);
                if (e > b) {
                    rem.push_back({b, e});
                }
            }
        }
        if (!rem.empty()) {
            // gpuRanges is sorted and disjoint (hence so is rem), and the
            // clears appended for this page are in ascending native order.
            // Clip them to the page and merge overlaps/adjacencies once,
            // then subtract with a single merge pass over rem x clears.
            // Emission stays per rem piece, so rem boundaries (including
            // adjacent pieces) are preserved exactly as sequential
            // subtraction preserved them.
            std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange> clears;
            if (clearBeginIdx < pendingGpuClears.size()) {
                clears.reserve(pendingGpuClears.size() - clearBeginIdx);
            }
            for (size_t ci = clearBeginIdx; ci < pendingGpuClears.size(); ++ci) {
                const auto& c = pendingGpuClears[ci];
                if (c.end <= nativeBaseOffset) continue;
                const UINT64 cb = (c.begin > nativeBaseOffset) ? (c.begin - nativeBaseOffset) : 0ull;
                const UINT64 ce = c.end - nativeBaseOffset;
                if (ce <= pageOff || cb >= pageEnd) continue;
                const UINT64 clippedBegin = (std::max)(cb, pageOff);
                const UINT64 clippedEnd = (std::min)(ce, pageEnd);
                if (clippedEnd <= clippedBegin) {
                    continue;
                }
                if (!clears.empty() && clippedBegin <= clears.back().end) {
                    clears.back().end = (std::max)(clears.back().end, clippedEnd);
                } else {
                    clears.push_back({clippedBegin, clippedEnd});
                }
            }
            std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange> remaining;
            remaining.reserve(rem.size() + clears.size());
            size_t clearIdx = 0u;
            for (const auto& r : rem) {
                while (clearIdx < clears.size() && clears[clearIdx].end <= r.begin) {
                    ++clearIdx;
                }
                UINT64 cursor = r.begin;
                for (size_t cj = clearIdx; cj < clears.size() && clears[cj].begin < r.end; ++cj) {
                    const auto& c = clears[cj];
                    if (c.begin > cursor) {
                        remaining.push_back({cursor, c.begin});
                    }
                    if (c.end > cursor) {
                        cursor = c.end;
                    }
                    if (cursor >= r.end) {
                        break;
                    }
                }
                if (cursor < r.end) {
                    remaining.push_back({cursor, r.end});
                }
            }
            rem.swap(remaining);
        }
    } catch (...) {
        return 1ull;
    }
    if (rem.empty()) {
        return 0ull;
    }
    if (rem.size() == 1u && rem[0].begin == pageOff && rem[0].end == pageEnd) {
        return UINT64_MAX;
    }
    return ProjectedPageUploadHashKey(pageOff, pageLen, PageGpuCoverage::Partial, rem);
}

// Returns true iff any byte protected in (prevWhole, prevRanges) is no longer
// protected in (curWhole, curRanges). Both vectors are sorted & disjoint.
bool DidGpuProtectionShrink(
    bool prevWhole,
    const std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange>& prevRanges,
    bool curWhole,
    const std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange>& curRanges) noexcept
{
    if (curWhole) {
        return false;
    }
    if (prevWhole) {
        return true;
    }
    size_t ci = 0u;
    for (const auto& p : prevRanges) {
        while (ci < curRanges.size() && curRanges[ci].end <= p.begin) {
            ++ci;
        }
        if (ci >= curRanges.size() || curRanges[ci].begin > p.begin || curRanges[ci].end < p.end) {
            return true;
        }
    }
    return false;
}

UINT64 QueryRangeRadixMax(
    const pc_compat::UmaPageEpochRadix& radix,
    UINT64 titleBase,
    UINT64 cpuBase,
    UINT64 offset,
    UINT64 bytes) noexcept
{
    if (bytes == 0ull) {
        return 0ull;
    }
    UINT64 maxEp = 0ull;
    if (cpuBase >= 0x10000ull && offset <= UINT64_MAX - cpuBase) {
        maxEp = radix.RangeMaxEpoch(cpuBase + offset, bytes);
    }
    if (titleBase >= 0x10000ull && offset <= UINT64_MAX - titleBase &&
        ((titleBase & ~(kSubPageBytes - 1ull)) != (cpuBase & ~(kSubPageBytes - 1ull)))) {
        const UINT64 titleEp = radix.RangeMaxEpoch(titleBase + offset, bytes);
        if (titleEp > maxEp) {
            maxEp = titleEp;
        }
    }
    return maxEp;
}

UINT64 QueryBlockRadixMax(
    const pc_compat::UmaPageEpochRadix& radix,
    UINT64 titlePage,
    UINT64 canonPage,
    UINT64 cpuAliasPage) noexcept
{
    UINT64 maxEp = radix.RangeMaxEpoch(titlePage, kTitlePageBytes);
    if (canonPage >= 0x10000ull && canonPage != titlePage) {
        const UINT64 canonEp = radix.RangeMaxEpoch(canonPage, kTitlePageBytes);
        if (canonEp > maxEp) {
            maxEp = canonEp;
        }
    }
    if (cpuAliasPage >= 0x10000ull && cpuAliasPage != titlePage && cpuAliasPage != canonPage) {
        const UINT64 aliasEp = radix.RangeMaxEpoch(cpuAliasPage, kTitlePageBytes);
        if (aliasEp > maxEp) {
            maxEp = aliasEp;
        }
    }
    return maxEp;
}

UINT64 AugmentRadixMaxWithRoSummaryEpochs(
    const pc_compat::UmaPageEpochRadix& radix,
    UINT64 maxEp,
    UINT64 syncedEpoch,
    UINT64 canonFirstPage,
    UINT64 canonLastPage,
    UINT64 aliasFirstPage,
    UINT64 aliasLastPage,
    UINT64 peerFirstPage = 0ull,
    UINT64 peerLastPage = 0ull) noexcept
{
    if (maxEp <= syncedEpoch &&
        canonFirstPage >= 0x10000ull &&
        canonLastPage >= canonFirstPage) {
        const UINT64 canonEp = radix.RangeMaxEpoch(
            canonFirstPage,
            (canonLastPage - canonFirstPage) + kTitlePageBytes);
        if (canonEp > maxEp) {
            maxEp = canonEp;
        }
    }
    if (maxEp <= syncedEpoch &&
        aliasFirstPage >= 0x10000ull &&
        aliasLastPage >= aliasFirstPage) {
        const UINT64 aliasEp = radix.RangeMaxEpoch(
            aliasFirstPage,
            (aliasLastPage - aliasFirstPage) + kTitlePageBytes);
        if (aliasEp > maxEp) {
            maxEp = aliasEp;
        }
    }
    if (maxEp <= syncedEpoch &&
        peerFirstPage >= 0x10000ull &&
        peerLastPage >= peerFirstPage) {
        const UINT64 peerEp = radix.RangeMaxEpoch(
            peerFirstPage,
            (peerLastPage - peerFirstPage) + kTitlePageBytes);
        if (peerEp > maxEp) {
            maxEp = peerEp;
        }
    }
    return maxEp;
}

UINT64 QueryRoSubSummaryRadixMax(
    const pc_compat::UmaPageEpochRadix& radix,
    const BufferSyncRecord& rec) noexcept
{
    const UINT64 subStartPage =
        rec.roBasePage + (static_cast<UINT64>(rec.roSubFirstBlk) << kLargePageShift);
    const UINT64 subEndPage =
        rec.roBasePage + (static_cast<UINT64>(rec.roSubLastBlk + 1u) << kLargePageShift);
    const UINT64 subOff = (subStartPage > rec.titleBaseAddr)
        ? (subStartPage - rec.titleBaseAddr) : 0ull;
    const UINT64 subEnd = (subEndPage > rec.titleBaseAddr)
        ? (std::min)(rec.effectiveSpan, subEndPage - rec.titleBaseAddr) : 0ull;
    const UINT64 rangeMaxEp = (subEnd > subOff)
        ? QueryRangeRadixMax(radix, rec.titleBaseAddr, rec.cpuBaseAddr, subOff, subEnd - subOff)
        : 0ull;
    return AugmentRadixMaxWithRoSummaryEpochs(
        radix, rangeMaxEp, rec.roSubSyncedEpoch,
        rec.roSubCanonFirstPage, rec.roSubCanonLastPage,
        rec.roSubAliasFirstPage, rec.roSubAliasLastPage);
}

UINT64 GetBlockSyncedEpoch(const BufferSyncRecord& rec, size_t blockIdx) noexcept
{
    if (!rec.blockSyncedEpoch.empty()) {
        return rec.EffectiveBlockEpoch(blockIdx);
    }
    return rec.syncedEpoch;
}

bool EnsureRoBlocksAllocated(BufferSyncRecord& rec) noexcept
{
    if (!rec.roBlocks.empty()) {
        return true;
    }
    if (rec.titleBaseAddr < 0x10000ull || rec.effectiveSpan == 0ull) {
        return false;
    }
    const UINT64 baseAligned = rec.titleBaseAddr & ~(kTitlePageBytes - 1ull);
    const UINT64 endMinusOne = (rec.effectiveSpan - 1ull <= UINT64_MAX - rec.titleBaseAddr)
        ? (rec.titleBaseAddr + rec.effectiveSpan - 1ull)
        : UINT64_MAX;
    const UINT64 lastAligned = endMinusOne & ~(kTitlePageBytes - 1ull);
    const UINT64 blockCount64 = ((lastAligned - baseAligned) >> kLargePageShift) + 1ull;
    if (blockCount64 == 0ull || blockCount64 > 262144ull) {
        return false;
    }
    try {
        rec.roBlocks.assign(static_cast<size_t>(blockCount64), RoBlockState{});
        rec.roBasePage = baseAligned;
        if (rec.blockSyncedEpoch.empty()) {
            rec.AssignBlockEpochs(static_cast<size_t>(blockCount64), rec.syncedEpoch);
        } else if (rec.blockSyncedEpoch.size() < static_cast<size_t>(blockCount64)) {
            rec.ResizeBlockEpochs(static_cast<size_t>(blockCount64), 0ull);
        }
        return true;
    } catch (...) {
        rec.roBlocks.clear();
        rec.roBasePage = 0ull;
        return false;
    }
}

bool EnsureSubPageHashesAllocated(BufferSyncRecord& rec) noexcept
{
    const size_t numPages4k =
        static_cast<size_t>((rec.effectiveSpan + kSubPageBytes - 1ull) >> kSmallPageShift);
    if (rec.subPageHashes.size() >= numPages4k) {
        return true;
    }
    try {
        rec.subPageHashes.resize(numPages4k, 0ull);
        rec.subPageHashValidBits.resize((numPages4k + 7u) >> 3u, 0u);
        return true;
    } catch (...) {
        return false;
    }
}

void ResolveBlockAliasPages(
    const BufferSyncRecord& rec,
    bool isStreaming,
    UINT64 titlePage,
    UINT64& outCanonPage,
    UINT64& outCpuAliasPage) noexcept
{
    if (isStreaming) {
        outCanonPage = pc_compat::CanonicalizeStreamingPageAddress(titlePage);
        const UINT64 cpuAliasRaw = pc_compat::TranslateScarlettUmaAlias(titlePage);
        outCpuAliasPage = (cpuAliasRaw >= 0x10000ull)
            ? (cpuAliasRaw & ~(kTitlePageBytes - 1ull))
            : 0ull;
        return;
    }
    outCanonPage = titlePage;
    if (rec.cpuBaseAddr >= 0x10000ull) {
        if (rec.cpuBaseAddr == rec.titleBaseAddr) {
            outCpuAliasPage = titlePage;
            return;
        }
        if (titlePage >= rec.titleBaseAddr) {
            const UINT64 off = titlePage - rec.titleBaseAddr;
            if (off < rec.effectiveSpan && off <= UINT64_MAX - rec.cpuBaseAddr) {
                outCpuAliasPage = (rec.cpuBaseAddr + off) & ~(kTitlePageBytes - 1ull);
                return;
            }
        }
    }
    const UINT64 cpuAliasRaw = pc_compat::TranslateScarlettUmaAlias(titlePage);
    outCpuAliasPage = (cpuAliasRaw >= 0x10000ull)
        ? (cpuAliasRaw & ~(kTitlePageBytes - 1ull))
        : 0ull;
}

pc_compat::uma_upload::UmaRangeProbeResult ProbeBlockCpuRange(
    const BufferSyncRecord& rec,
    bool isStreaming,
    UINT64 titlePage,
    UINT64 cpuAliasPage,
    size_t firstPage4k,
    size_t lastPage4k) noexcept
{
    const UINT64 spanStartOff = static_cast<UINT64>(firstPage4k) << kSmallPageShift;
    const UINT64 spanEndOff = (std::min)(
        rec.effectiveSpan, static_cast<UINT64>(lastPage4k + 1u) << kSmallPageShift);
    pc_compat::uma_upload::UmaRangeProbeResult probe{};
    if (!isStreaming && rec.cpuBaseAddr >= 0x10000ull &&
        spanStartOff <= UINT64_MAX - rec.cpuBaseAddr) {
        // Direct SEH-guarded CPU VA without per-block ::VirtualQuery / XMem probes.
        probe.state = MEM_COMMIT;
        probe.readable = true;
        probe.cpuVa = rec.cpuBaseAddr + spanStartOff;
    } else if (!isStreaming && cpuAliasPage >= 0x10000ull &&
               spanEndOff > spanStartOff &&
               spanStartOff <= UINT64_MAX - rec.titleBaseAddr &&
               (rec.titleBaseAddr + spanStartOff) >= titlePage &&
               (rec.titleBaseAddr + spanEndOff) <= (titlePage + kTitlePageBytes)) {
        probe.state = MEM_COMMIT;
        probe.readable = true;
        probe.cpuVa = cpuAliasPage + ((rec.titleBaseAddr + spanStartOff) - titlePage);
    } else if (spanEndOff > spanStartOff &&
               (spanEndOff - spanStartOff) <= kTitlePageBytes &&
               spanStartOff <= UINT64_MAX - rec.titleBaseAddr) {
        probe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
            rec.titleBaseAddr + spanStartOff,
            static_cast<size_t>(spanEndOff - spanStartOff));
    }
    return probe;
}

bool EnsureRadixLeavesPreAllocatedLocked(
    BufferSyncRecord& rec,
    pc_compat::UmaPageEpochRadix& radix) noexcept
{
    if (rec.radixLeavesPreAllocated) {
        return true;
    }
    if (rec.titleBaseAddr < 0x10000ull || rec.effectiveSpan == 0ull) {
        return false;
    }
    bool ok = radix.EnsureRangeAllocated(rec.titleBaseAddr, rec.effectiveSpan);
    if (rec.cpuBaseAddr >= 0x10000ull && rec.cpuBaseAddr != rec.titleBaseAddr) {
        ok = radix.EnsureRangeAllocated(rec.cpuBaseAddr, rec.effectiveSpan) && ok;
    }
    const bool isStreaming = (rec.domain == SyncDomain::StreamingPool);
    if ((isStreaming || (rec.domain == SyncDomain::SectionOrNoWw && rec.cpuBaseAddr == 0ull)) &&
        !rec.roBlocks.empty() && rec.roBasePage >= 0x10000ull) {
        UINT64 lastCanonLeaf = UINT64_MAX;
        UINT64 lastAliasLeaf = UINT64_MAX;
        for (size_t b = 0u; b < rec.roBlocks.size(); ++b) {
            const UINT64 titlePage = rec.roBasePage + (static_cast<UINT64>(b) << kLargePageShift);
            UINT64 canonPage = titlePage;
            UINT64 aliasPage = 0ull;
            ResolveBlockAliasPages(rec, isStreaming, titlePage, canonPage, aliasPage);
            if (canonPage >= 0x10000ull && canonPage != titlePage) {
                const UINT64 canonLeaf = canonPage >> 22u;
                if (canonLeaf != lastCanonLeaf) {
                    lastCanonLeaf = canonLeaf;
                    ok = radix.EnsureRangeAllocated(canonPage, kTitlePageBytes) && ok;
                }
            }
            if (aliasPage >= 0x10000ull && aliasPage != titlePage && aliasPage != canonPage) {
                const UINT64 aliasLeaf = aliasPage >> 22u;
                if (aliasLeaf != lastAliasLeaf) {
                    lastAliasLeaf = aliasLeaf;
                    ok = radix.EnsureRangeAllocated(aliasPage, kTitlePageBytes) && ok;
                }
            }
        }
    }
    rec.radixLeavesPreAllocated = ok;
    return ok;
}

bool IsRoBlockStillClean(
    RoBlockState& blk,
    const pc_compat::ScarlettReadOnlyPageGuard& roGuard,
    UINT64 curXmemGen) noexcept;

// Revalidates armed single-alias XMem RO blocks across [beginIdx, endIdx) in
// batched 128-page single-lock XMem calls instead of per-page lock acquisitions.
// Returns true iff EVERY block in [beginIdx, endIdx) is armed (1) or GpuOnly (2)
// and verified clean at curXmemGen.
bool RevalidateRoBlocksBatch(
    std::vector<RoBlockState>& roBlocks,
    size_t beginIdx,
    size_t endIdx,
    const pc_compat::ScarlettReadOnlyPageGuard& roGuard,
    UINT64 curXmemGen,
    bool stopOnNonClean) noexcept
{
    using RoGuard = pc_compat::ScarlettReadOnlyPageGuard;
    constexpr size_t kBatchMax = RoGuard::kMaxBatchArmPages;
    std::array<RoGuard::ContiguousXmemCheckBlock, kBatchMax> checkBatch{};
    std::array<uint8_t, kBatchMax> stillClean{};
    std::array<uint64_t, kBatchMax> newGen{};

    const size_t limit = (std::min)(endIdx, roBlocks.size());
    bool allClean = true;
    size_t b = beginIdx;
    while (b < limit) {
        auto& blk = roBlocks[b];
        if (blk.armed == 2u) {
            ++b;
            continue;
        }
        if (blk.armed != 1u || blk.primaryPage < 0x10000ull || blk.roEpoch == 0ull) {
            allClean = false;
            if (stopOnNonClean) return false;
            ++b;
            continue;
        }
        const bool batchableAlias =
            (blk.aliasCount == 1u && blk.peerPage == 0ull) ||
            (blk.aliasCount == 2u && blk.peerPage >= 0x10000ull);
        if (blk.physicalId != 0ull && curXmemGen != 0ull &&
            blk.observedGlobalMapGen < curXmemGen &&
            batchableAlias && blk.aliasSetHash != 0ull) {
            size_t runLen = 0u;
            const UINT64 runStartPage = blk.primaryPage;
            while (b + runLen < limit && runLen < kBatchMax) {
                const auto& nb = roBlocks[b + runLen];
                const bool nbBatchable =
                    (nb.aliasCount == 1u && nb.peerPage == 0ull) ||
                    (nb.aliasCount == 2u && nb.peerPage >= 0x10000ull);
                if (nb.armed != 1u || nb.physicalId == 0ull ||
                    !nbBatchable || nb.aliasSetHash == 0ull ||
                    nb.roEpoch == 0ull || nb.observedGlobalMapGen >= curXmemGen ||
                    nb.primaryPage != runStartPage + (static_cast<UINT64>(runLen) << kLargePageShift)) {
                    break;
                }
                checkBatch[runLen] = RoGuard::ContiguousXmemCheckBlock{
                    nb.primaryPage, nb.pfnSlot, nb.roEpoch,
                    nb.physicalId, nb.sectionMapEpoch, nb.aliasSetHash,
                    nb.observedGlobalMapGen, nb.peerPage, static_cast<uint32_t>(nb.aliasCount)};
                ++runLen;
            }
            if (runLen >= 2u) {
                const size_t checked = roGuard.VerifyContiguousXmemSingleAliasRunClean(
                    std::span<const RoGuard::ContiguousXmemCheckBlock>(checkBatch.data(), runLen),
                    curXmemGen,
                    std::span<uint8_t>(stillClean.data(), runLen),
                    std::span<uint64_t>(newGen.data(), runLen));
                for (size_t k = 0u; k < checked; ++k) {
                    if (stillClean[k] != 0u) {
                        if (newGen[k] > roBlocks[b + k].observedGlobalMapGen) {
                            roBlocks[b + k].observedGlobalMapGen = newGen[k];
                        }
                    } else {
                        allClean = false;
                        if (stopOnNonClean) return false;
                    }
                }
                if (checked < runLen) {
                    allClean = false;
                    if (stopOnNonClean) return false;
                }
                b += runLen;
                continue;
            }
        }
        if (!IsRoBlockStillClean(blk, roGuard, curXmemGen)) {
            allClean = false;
            if (stopOnNonClean) return false;
        }
        ++b;
    }
    return allClean;
}

inline void AdvanceAtomicMax(std::atomic<UINT64>& target, UINT64 value) noexcept
{
    UINT64 cur = target.load(std::memory_order_relaxed);
    while (cur < value &&
           !target.compare_exchange_weak(
               cur, value, std::memory_order_release, std::memory_order_relaxed)) {
    }
}

// Walks contiguous VirtualQuery segments covering [cpuStart, cpuStart + spanBytes)
// to determine whether any committed segment uses PAGE_WRITECOMBINE. Ignores
// PAGE_READONLY vs PAGE_READWRITE splits caused by RO-guard arming (which
// previously broke single-segment RegionSize >= effectiveSpan checks and forced
// slow Write-Combined streaming hashes on normal Write-Back RAM). A reserved gap
// contributes no cache policy; this does not grant read access to it.
bool ProbeCpuRangeIsWriteCombined(
    UINT64 cpuStart, UINT64 spanBytes) noexcept
{
    if (cpuStart < 0x10000ull || spanBytes == 0ull || spanBytes > UINT64_MAX - cpuStart) {
        return true;
    }
    const UINT64 spanEnd = cpuStart + spanBytes;
    UINT64 cursor = cpuStart;
    bool sawAnyCommit = false;
    bool sawNonMappedCommit = false;
    constexpr uint32_t kMaxSegments = 512u;
    for (uint32_t seg = 0u; seg < kMaxSegments && cursor < spanEnd; ++seg) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(
                reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(cursor)),
                &mbi, sizeof(mbi)) != sizeof(mbi)) {
            return true;
        }
        if (mbi.State == MEM_COMMIT) {
            if ((mbi.Protect & PAGE_WRITECOMBINE) != 0u) {
                return true;
            }
            if (mbi.Type != MEM_MAPPED) {
                sawNonMappedCommit = true;
            }
            sawAnyCommit = true;
        } else if (mbi.State != MEM_RESERVE) {
            return true;
        }
        const UINT64 segBase = static_cast<UINT64>(reinterpret_cast<uintptr_t>(mbi.BaseAddress));
        const UINT64 segSize = static_cast<UINT64>(mbi.RegionSize);
        if (segSize == 0ull || segBase > cursor || segSize > UINT64_MAX - segBase) {
            return true;
        }
        const UINT64 segEnd = segBase + segSize;
        if (segEnd <= cursor) {
            return true;
        }
        cursor = segEnd;
    }
    // XMem physical section views (MEM_MAPPED) are always PAGE_READWRITE WB RAM
    // even when RO-guard splits a large buffer into >512 VAD protection runs.
    if (cursor < spanEnd && sawAnyCommit && !sawNonMappedCommit) {
        return false;
    }
    return !sawAnyCommit || cursor < spanEnd;
}

void ClassifyBufferDomainLocked(
    BufferSyncRecord& rec,
    const UmaBufferRefreshContext& ctx,
    ThreadLocalScratch& tls,
    UINT64 curXmemGen,
    UINT64 curStreamRemapEpoch,
    pc_compat::UmaPageEpochRadix& radix,
    UINT64& outInitialNativeWwEpoch,
    bool& outRoSummaryRevalidated) noexcept
{
    outInitialNativeWwEpoch = 0ull;
    outRoSummaryRevalidated = false;
    if (rec.domain == SyncDomain::InPlaceOrReadback) {
        return;
    }
    if (rec.domain == SyncDomain::StreamingPool) {
        if (rec.cachedStreamRemapEpoch == curStreamRemapEpoch) {
            static_cast<void>(EnsureRadixLeavesPreAllocatedLocked(rec, radix));
            return;
        }
        // Streaming pool addresses remain inside Pool A / Pool B, but a pool remap
        // invalidates cached RO summary/leaves; per-block RO proofs & radix re-validate.
        rec.cachedStreamRemapEpoch = curStreamRemapEpoch;
        rec.ClearRoSummariesLocked();
        rec.radixLeavesPreAllocated = false;
        static_cast<void>(EnsureRadixLeavesPreAllocatedLocked(rec, radix));
        return;
    }
    // XmemWriteWatch buffers live in MEM_PRIVATE XMemVirtualAlloc reservations whose VA
    // never moves on unrelated physical texture mapping bumps (curXmemGen). Only an explicit
    // domain invalidation (e.g. failed WriteWatch probe after VirtualFree) reclassifies them.
    if (rec.domain == SyncDomain::XmemWriteWatch) {
        rec.cachedXmemGen.store(curXmemGen, std::memory_order_release);
        static_cast<void>(EnsureRadixLeavesPreAllocatedLocked(rec, radix));
        return;
    }
    const UINT64 prevCachedXmemGen = rec.cachedXmemGen.load(std::memory_order_acquire);
    const bool xmemRemapped =
        (rec.domain != SyncDomain::Unclassified &&
         curXmemGen != 0ull &&
         prevCachedXmemGen != 0ull &&
         prevCachedXmemGen != curXmemGen);
    if (rec.domain != SyncDomain::Unclassified && !xmemRemapped) {
        static_cast<void>(EnsureRadixLeavesPreAllocatedLocked(rec, radix));
        return;
    }
    // Lock-free 2ns SectionOrNoWw fast path on unrelated XMem texture streaming bumps:
    // if this buffer's own 4 MiB section chunks never remapped/unmapped/freed, advance
    // cachedXmemGen and armed blocks' observedGlobalMapGen in O(1) with ZERO XMem locks!
    if (xmemRemapped && rec.domain == SyncDomain::SectionOrNoWw &&
        rec.hasXmemSectionEpoch && IsXMemSectionRangeUnchangedFast(rec.xmemSectionEpoch)) {
        rec.cachedXmemGen.store(curXmemGen, std::memory_order_release);
        for (auto& blk : rec.roBlocks) {
            if (blk.armed == 1u && blk.physicalId != 0ull && blk.observedGlobalMapGen < curXmemGen) {
                blk.observedGlobalMapGen = curXmemGen;
            }
        }
        outRoSummaryRevalidated = (rec.roSummaryAllCleanArmed || rec.roSubSummaryValid);
        static_cast<void>(EnsureRadixLeavesPreAllocatedLocked(rec, radix));
        return;
    }
    // Fast-path SectionOrNoWw revalidation on unrelated XMem texture streaming bumps:
    // verify per-section sectionMapEpoch in batched single-lock XMem calls without
    // re-probing XMem/VirtualQuery per 64 KiB page.
    if (xmemRemapped && rec.domain == SyncDomain::SectionOrNoWw && !rec.roBlocks.empty()) {
        auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
        const bool profEnabled = PhaseProfileEnabled();
        const UINT64 revalStart = profEnabled ? UmaQpcNow() : 0ull;
        if (rec.roSummaryAllCleanArmed) {
            const bool ok = RevalidateRoBlocksBatch(
                rec.roBlocks, 0u, rec.roBlocks.size(), roGuard, curXmemGen, /*stopOnNonClean=*/true);
            if (profEnabled) {
                g_stats.profRoRevalTicks.fetch_add(UmaQpcNow() - revalStart, std::memory_order_relaxed);
            }
            if (ok) {
                rec.cachedXmemGen.store(curXmemGen, std::memory_order_release);
                rec.hasXmemSectionEpoch = QueryXMemBufferSectionRangeEpochFast(
                    rec.titleBaseAddr, rec.cpuBaseAddr, rec.effectiveSpan, rec.xmemSectionEpoch);
                outRoSummaryRevalidated = true;
                static_cast<void>(EnsureRadixLeavesPreAllocatedLocked(rec, radix));
                return;
            }
        } else if (rec.roSubSummaryValid && rec.roSubLastBlk < rec.roBlocks.size()) {
            const bool ok = RevalidateRoBlocksBatch(
                rec.roBlocks, rec.roSubFirstBlk, rec.roSubLastBlk + 1u,
                roGuard, curXmemGen, /*stopOnNonClean=*/true);
            if (profEnabled) {
                g_stats.profRoRevalTicks.fetch_add(UmaQpcNow() - revalStart, std::memory_order_relaxed);
            }
            if (ok) {
                rec.cachedXmemGen.store(curXmemGen, std::memory_order_release);
                rec.hasXmemSectionEpoch = QueryXMemBufferSectionRangeEpochFast(
                    rec.titleBaseAddr, rec.cpuBaseAddr, rec.effectiveSpan, rec.xmemSectionEpoch);
                outRoSummaryRevalidated = true;
                static_cast<void>(EnsureRadixLeavesPreAllocatedLocked(rec, radix));
                return;
            }
            rec.roSubSummaryValid = false;
        }
        rec.roArmedSubsetValid = false;
        rec.roUnarmedBlocks.clear();
    }

    const SyncDomain prevDomain = rec.domain;
    const UINT64 prevCpuBase = rec.cpuBaseAddr;
    const bool prevCpuPagesWriteCombined = rec.cpuPagesWriteCombined;

    if (pc_compat::IsAddressInStreamingPagePool(rec.titleBaseAddr, rec.effectiveSpan)) {
        rec.SetDomain(SyncDomain::StreamingPool);
        rec.cpuBaseAddr = 0ull;
        rec.xmemVadBase = 0ull;
        // XMem streaming pool mappings use MapViewOfFile3(..., PAGE_READWRITE) WB RAM.
        rec.cpuPagesWriteCombined = false;
        rec.nativeWwJournal = nullptr;
        rec.cachedStreamRemapEpoch = curStreamRemapEpoch;
        static_cast<void>(EnsureRoBlocksAllocated(rec));
    } else {
        UINT64 cpuStart = 0ull;
        if (ResolveContiguousCpuRange(rec.titleBaseAddr, rec.effectiveSpan, cpuStart) &&
            cpuStart >= 0x10000ull) {
            rec.cpuBaseAddr = cpuStart;
            MEMORY_BASIC_INFORMATION cpuMbi{};
            const bool haveCpuMbi =
                (::VirtualQuery(
                     reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(cpuStart)),
                     &cpuMbi, sizeof(cpuMbi)) == sizeof(cpuMbi));
            if (haveCpuMbi && cpuMbi.State == MEM_COMMIT) {
                const UINT64 mbiBase = static_cast<UINT64>(reinterpret_cast<uintptr_t>(cpuMbi.BaseAddress));
                const bool coversSpan =
                    (mbiBase <= cpuStart) &&
                    (static_cast<UINT64>(cpuMbi.RegionSize) <= UINT64_MAX - mbiBase) &&
                    (rec.effectiveSpan <= UINT64_MAX - cpuStart) &&
                    (mbiBase + static_cast<UINT64>(cpuMbi.RegionSize) >= cpuStart + rec.effectiveSpan);
                if (coversSpan) {
                    rec.cpuPagesWriteCombined = ((cpuMbi.Protect & PAGE_WRITECOMBINE) != 0u);
                } else if ((cpuMbi.Protect & PAGE_WRITECOMBINE) != 0u) {
                    rec.cpuPagesWriteCombined = true;
                } else {
                    rec.cpuPagesWriteCombined = ProbeCpuRangeIsWriteCombined(
                        cpuStart, rec.effectiveSpan);
                }
            } else if (haveCpuMbi && cpuMbi.State == MEM_RESERVE) {
                rec.cpuPagesWriteCombined = ProbeCpuRangeIsWriteCombined(
                    cpuStart, rec.effectiveSpan);
            } else {
                rec.cpuPagesWriteCombined = true;
            }
            auto& sharedJournal = GetWriteWatchJournal();
            if (sharedJournal.HasXmemWriteWatch(
                    reinterpret_cast<const void*>(static_cast<uintptr_t>(cpuStart)),
                    static_cast<size_t>(rec.effectiveSpan))) {
                rec.SetDomain(SyncDomain::XmemWriteWatch);
                rec.nativeWwJournal = nullptr;
                rec.xmemVadBase = (haveCpuMbi && cpuMbi.AllocationBase != nullptr)
                    ? static_cast<UINT64>(reinterpret_cast<uintptr_t>(cpuMbi.AllocationBase))
                    : 0ull;
            } else if (ctx.writeWatchJournal != nullptr) {
                rec.xmemVadBase = 0ull;
                tls.nativeWwDirty.clear();
                uint64_t obsEpoch = 0ull;
                const auto st = ctx.writeWatchJournal->QueryDirtySubPagesDetailed(
                    reinterpret_cast<const void*>(static_cast<uintptr_t>(cpuStart)),
                    static_cast<size_t>(rec.effectiveSpan),
                    0ull,
                    tls.nativeWwDirty,
                    obsEpoch);
                if (st == pc_compat::ScarlettWriteWatchJournal::QueryStatus::Ok) {
                    rec.SetDomain(SyncDomain::NativeWriteWatch);
                    rec.nativeWwJournal = ctx.writeWatchJournal;
                    outInitialNativeWwEpoch = obsEpoch;
                } else {
                    rec.SetDomain(SyncDomain::SectionOrNoWw);
                    rec.nativeWwJournal = nullptr;
                    static_cast<void>(EnsureRoBlocksAllocated(rec));
                }
            } else {
                rec.xmemVadBase = 0ull;
                rec.SetDomain(SyncDomain::SectionOrNoWw);
                rec.nativeWwJournal = nullptr;
                static_cast<void>(EnsureRoBlocksAllocated(rec));
            }
        } else {
            // Partially-committed MEM_WRITE_WATCH arenas (XMemVirtualAlloc MEM_RESERVE +
            // partial MEM_COMMIT) fail contiguous MEM_COMMIT ResolveContiguousCpuRange, yet
            // XMem's writeWatchRegions still covers the entire reservation and scanInitial4kPage
            // skips MEM_RESERVE holes natively. Classify them into XmemWriteWatch directly!
            auto& sharedJournal = GetWriteWatchJournal();
            if (rec.effectiveSpan <= SIZE_MAX &&
                sharedJournal.HasXmemWriteWatch(
                    reinterpret_cast<const void*>(static_cast<uintptr_t>(rec.titleBaseAddr)),
                    static_cast<size_t>(rec.effectiveSpan))) {
                rec.cpuBaseAddr = rec.titleBaseAddr;
                rec.SetDomain(SyncDomain::XmemWriteWatch);
                rec.nativeWwJournal = nullptr;
                rec.cpuPagesWriteCombined = ProbeCpuRangeIsWriteCombined(
                    rec.titleBaseAddr, rec.effectiveSpan);
                MEMORY_BASIC_INFORMATION wwMbi{};
                if (::VirtualQuery(
                        reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(rec.titleBaseAddr)),
                        &wwMbi, sizeof(wwMbi)) == sizeof(wwMbi) &&
                    wwMbi.AllocationBase != nullptr) {
                    rec.xmemVadBase = static_cast<UINT64>(reinterpret_cast<uintptr_t>(wwMbi.AllocationBase));
                } else {
                    rec.xmemVadBase = 0ull;
                }
            } else {
                // Bulk-mapped (>= 128 MiB) SEC_RESERVE physical pools can have uncommitted
                // pages that fail VirtualQuery-based ResolveContiguousCpuRange while XMem's
                // lock-free QueryUmaRange still knows their exact contiguous direct/peer base.
                UINT64 umaCpu = 0ull;
                if (rec.effectiveSpan <= SIZE_MAX &&
                    pc_compat::mapped_identity::QueryUmaRange(
                        rec.titleBaseAddr, static_cast<SIZE_T>(rec.effectiveSpan), &umaCpu) == MEM_COMMIT &&
                    umaCpu >= 0x10000ull) {
                    rec.cpuBaseAddr = umaCpu;
                    rec.cpuPagesWriteCombined = ProbeCpuRangeIsWriteCombined(
                        umaCpu, rec.effectiveSpan);
                } else {
                    rec.cpuBaseAddr = 0ull;
                    rec.cpuPagesWriteCombined = ProbeCpuRangeIsWriteCombined(
                        rec.titleBaseAddr, rec.effectiveSpan);
                }
                rec.xmemVadBase = 0ull;
                rec.SetDomain(SyncDomain::SectionOrNoWw);
                rec.nativeWwJournal = nullptr;
                static_cast<void>(EnsureRoBlocksAllocated(rec));
            }
        }
    }

    // If an XMem remap changed the backing VA or sync domain, invalidate synced epochs
    // so the new physical backing is cleanly landed on the next pass.
    if (xmemRemapped && (rec.domain != prevDomain || rec.cpuBaseAddr != prevCpuBase)) {
        rec.syncedEpoch = 0ull;
        rec.ResetBlockEpochsToZero();
        for (auto& blk : rec.roBlocks) {
            blk.armed = 0u;
            blk.cleanHashStreak = 0u;
            blk.faultBackoff = 0u;
        }
        rec.ClearRoSummariesLocked();
        rec.radixLeavesPreAllocated = false;
    }
    if (rec.cpuPagesWriteCombined != prevCpuPagesWriteCombined ||
        (rec.domain == SyncDomain::StreamingPool) != (prevDomain == SyncDomain::StreamingPool)) {
        std::fill(rec.subPageHashValidBits.begin(), rec.subPageHashValidBits.end(), uint8_t{0u});
    }
    rec.cachedXmemGen.store(curXmemGen, std::memory_order_release);
    if (rec.domain == SyncDomain::SectionOrNoWw) {
        rec.hasXmemSectionEpoch = QueryXMemBufferSectionRangeEpochFast(
            rec.titleBaseAddr, rec.cpuBaseAddr, rec.effectiveSpan, rec.xmemSectionEpoch);
    } else {
        rec.hasXmemSectionEpoch = false;
        rec.xmemSectionEpoch = {};
    }
    static_cast<void>(EnsureRadixLeavesPreAllocatedLocked(rec, radix));
}

bool IsRoBlockStillClean(
    RoBlockState& blk,
    const pc_compat::ScarlettReadOnlyPageGuard& roGuard,
    UINT64 curXmemGen) noexcept
{
    if (blk.armed == 0u || blk.primaryPage < 0x10000ull || blk.roEpoch == 0ull) {
        return false;
    }
    if (blk.physicalId != 0ull) {
        if (curXmemGen != 0ull && blk.observedGlobalMapGen >= curXmemGen) {
            return roGuard.IsPageStillClean(blk.primaryPage, blk.pfnSlot, blk.roEpoch) &&
                   (blk.peerPage == 0ull ||
                    roGuard.IsPageStillClean(blk.peerPage, blk.pfnSlot, blk.roEpoch));
        }
        uint64_t obsGen = blk.observedGlobalMapGen;
        const bool clean = roGuard.IsXmemMappedPageStillClean(
            blk.primaryPage, blk.pfnSlot, blk.roEpoch,
            blk.physicalId, blk.sectionMapEpoch,
            static_cast<uint32_t>(blk.aliasCount), blk.aliasSetHash, obsGen);
        if (clean && obsGen > blk.observedGlobalMapGen) {
            blk.observedGlobalMapGen = obsGen;
        }
        return clean;
    }
    return roGuard.IsPageStillClean(blk.primaryPage, blk.pfnSlot, blk.roEpoch) &&
           (blk.peerPage == 0ull ||
            roGuard.IsPageStillClean(blk.peerPage, blk.pfnSlot, blk.roEpoch));
}

} // namespace

UmaBufferRefreshResult SyncBufferRangeNow(
    const UmaBufferRefreshContext& ctx,
    const std::shared_ptr<BufferSyncRecord>& rec,
    const UmaBufferBinding& binding,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    UINT64 offsetBytes,
    UINT64 rangeBytes,
    UINT64 preDrainedRadixEpoch,
    uint32_t* ioRoArmBudget,
    const BatchSyncContext* batchSync,
    BatchStatDelta* ioStats) noexcept
{
    UmaBufferRefreshResult result{};
    if (!rec || !nativeBuffer || titleBaseAddr < 0x10000ull || rangeBytes == 0ull ||
        !binding.IsCurrent(nativeBuffer)) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }

    const bool profEnabled = batchSync ? batchSync->phaseProfileEnabled : PhaseProfileEnabled();
    ThreadLocalScratch* const tlsPtr = TryGetTlsScratch();
    if (!tlsPtr) {
        result.status = UmaBufferRefreshStatus::Error;
        return result;
    }
    auto& tls = *tlsPtr;

    const auto recordWwSkips = [&](UINT64 n) noexcept {
        if (n == 0ull) {
            return;
        }
        if (ioStats) {
            ioStats->writeWatchSkips += n;
        } else {
            g_stats.writeWatchSkips.fetch_add(n, std::memory_order_relaxed);
        }
    };
    const auto recordRoCleanSkips = [&](UINT64 n) noexcept {
        if (n == 0ull) {
            return;
        }
        if (ioStats) {
            ioStats->roGuardCleanSkips += n;
        } else {
            g_stats.roGuardCleanSkips.fetch_add(n, std::memory_order_relaxed);
        }
    };
    const auto recordSharedHit = [&]() noexcept {
        if (ioStats) {
            ++ioStats->sharedLockHits;
        } else {
            g_stats.sharedLockHits.fetch_add(1ull, std::memory_order_relaxed);
        }
    };

    // Lock-free / shared-lock clean fast path for already-landed buffers across
    // XmemWriteWatch (<=4 MiB and >4 MiB rings) and StreamingPool / SectionOrNoWw
    // (avoiding exclusive lock contention and per-block loops on clean buffers).
    auto& radix = pc_compat::UmaPageEpochRadix::SharedInstance();
    const UINT64 curXmemGen = batchSync ? batchSync->curXmemGen : QueryXMemMappingGenerationFast();
    const UINT64 curStreamRemapEpoch = batchSync
        ? batchSync->curStreamRemapEpoch
        : g_streamingPoolRemapEpoch.load(std::memory_order_acquire);
    UINT64 effectiveDrainEpoch = preDrainedRadixEpoch;

    if (!ctx.forceRescan) {
        std::shared_lock<std::shared_mutex> sharedLock(rec->syncMutex);
        if (!rec->alive.load(std::memory_order_acquire) || rec->nativeBuffer != nativeBuffer) {
            result.status = UmaBufferRefreshStatus::SkippedInvalid;
            return result;
        }
        if (rec->initialized.load(std::memory_order_acquire) &&
            rec->titleBaseAddr == titleBaseAddr &&
            rec->backingBytes == backingBytes &&
            (binding.token == 0ull || rec->binding == binding)) {
            if (rec->domain == SyncDomain::InPlaceOrReadback) {
                result.status = (rec->heapType == D3D12_HEAP_TYPE_READBACK)
                    ? UmaBufferRefreshStatus::SkippedReadbackHeap
                    : UmaBufferRefreshStatus::UpToDate;
                return result;
            }
            if (rec->landed &&
                rec->domain == SyncDomain::XmemWriteWatch &&
                effectiveDrainEpoch != 0ull &&
                offsetBytes < rec->effectiveSpan) {
                const UINT64 clampedEnd = (rangeBytes <= rec->effectiveSpan - offsetBytes)
                    ? (offsetBytes + rangeBytes)
                    : rec->effectiveSpan;
                const UINT64 numPages = (clampedEnd > offsetBytes)
                    ? (((clampedEnd - 1ull) >> kSmallPageShift) - (offsetBytes >> kSmallPageShift) + 1ull)
                    : 0ull;
                if (rec->blockSyncedEpoch.empty()) {
                    if (rec->syncedEpoch > 0ull) {
                        const UINT64 liveRadixEp = radix.CurrentEpoch();
                        const UINT64 cachedCleanEp = rec->fastCleanRadixEpoch.load(std::memory_order_acquire);
                        bool wholeClean = (cachedCleanEp >= liveRadixEp && liveRadixEp > 0ull);
                        if (!wholeClean) {
                            const UINT64 maxEp = QueryRangeRadixMax(
                                radix, rec->titleBaseAddr, rec->cpuBaseAddr, 0ull, rec->effectiveSpan);
                            if (maxEp <= rec->syncedEpoch) {
                                wholeClean = true;
                                if (batchSync && batchSync->haveQuiescentRadixEpoch &&
                                    batchSync->quiescentRadixEpoch > 0ull) {
                                    AdvanceAtomicMax(rec->fastCleanRadixEpoch, batchSync->quiescentRadixEpoch);
                                }
                            }
                        }
                        if (wholeClean) {
                            recordWwSkips(numPages);
                            recordSharedHit();
                            result.status = UmaBufferRefreshStatus::UpToDate;
                            return result;
                        }
                    }
                } else {
                    const size_t firstBlk = static_cast<size_t>(offsetBytes >> kLargePageShift);
                    const size_t lastBlk = (std::min)(
                        static_cast<size_t>((clampedEnd - 1ull) >> kLargePageShift),
                        rec->blockSyncedEpoch.size() - 1u);
                    const UINT64 minBlkEp = rec->QueryMinBlockEpoch(firstBlk, lastBlk);
                    if (minBlkEp > 0ull) {
                        const UINT64 blkBegin = static_cast<UINT64>(firstBlk) << kLargePageShift;
                        const UINT64 blkEnd = (std::min)(
                            rec->effectiveSpan, static_cast<UINT64>(lastBlk + 1u) << kLargePageShift);
                        const UINT64 maxEp = QueryRangeRadixMax(
                            radix, rec->titleBaseAddr, rec->cpuBaseAddr, blkBegin, blkEnd - blkBegin);
                        if (maxEp <= minBlkEp) {
                            recordWwSkips(numPages);
                            recordSharedHit();
                            result.status = UmaBufferRefreshStatus::UpToDate;
                            return result;
                        }
                    }
                }
            } else if (rec->landed &&
                       (rec->domain == SyncDomain::StreamingPool ||
                        rec->domain == SyncDomain::SectionOrNoWw) &&
                       rec->radixLeavesPreAllocated &&
                       offsetBytes < rec->effectiveSpan) {
                bool domainEpochClean = false;
                if (rec->domain == SyncDomain::StreamingPool) {
                    domainEpochClean = (rec->cachedStreamRemapEpoch == curStreamRemapEpoch);
                } else {
                    const UINT64 recXmemGen = rec->cachedXmemGen.load(std::memory_order_acquire);
                    if (recXmemGen == curXmemGen) {
                        domainEpochClean = true;
                    } else if (rec->hasXmemSectionEpoch &&
                               IsXMemSectionRangeUnchangedFast(rec->xmemSectionEpoch)) {
                        domainEpochClean = true;
                        if (curXmemGen != 0ull) {
                            AdvanceAtomicMax(rec->cachedXmemGen, curXmemGen);
                        }
                    }
                }
                const bool projectedProtectionClean = !binding.isProjectedBuffer || [&]() noexcept {
                    const auto& gpuTrk = pc_compat::GpuWrittenResourceTracker::Instance();
                    return (rec->projectedLastReclaimEpoch != UINT64_MAX &&
                            rec->projectedLastReclaimEpoch == gpuTrk.CpuReclaimEpoch()) ||
                           (rec->projectedLastGpuShardEpoch != UINT64_MAX &&
                            rec->projectedLastGpuShardEpoch == gpuTrk.ShardWriteEpoch(nativeBuffer));
                }();
                if (domainEpochClean && projectedProtectionClean) {
                    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
                    if (rec->roSummaryAllCleanArmed && rec->roSummarySyncedEpoch > 0ull) {
                        const uint64_t prevSeq = rec->roSummaryFaultSeq.load(std::memory_order_acquire);
                        uint64_t obsSeq = prevSeq;
                        const bool noRoFault = (rec->roSummaryFirstPage == 0ull) ||
                            !roGuard.HasFaultOverlapRangesSince(
                                prevSeq,
                                rec->roSummaryFirstPage, rec->roSummaryLastPage,
                                rec->roSummaryPeerFirstPage, rec->roSummaryPeerLastPage,
                                &obsSeq);
                        if (noRoFault) {
                            if (obsSeq > prevSeq) {
                                AdvanceAtomicMax(rec->roSummaryFaultSeq, obsSeq);
                            }
                            const UINT64 liveRadixEp = radix.CurrentEpoch();
                            const UINT64 cachedCleanEp = rec->fastCleanRadixEpoch.load(std::memory_order_acquire);
                            bool radixClean = (cachedCleanEp >= liveRadixEp && liveRadixEp > 0ull);
                            if (!radixClean) {
                                UINT64 maxEp = QueryRangeRadixMax(
                                    radix, rec->titleBaseAddr, rec->cpuBaseAddr, 0ull, rec->effectiveSpan);
                                maxEp = AugmentRadixMaxWithRoSummaryEpochs(
                                    radix, maxEp, rec->roSummarySyncedEpoch,
                                    rec->roSummaryCanonFirstPage, rec->roSummaryCanonLastPage,
                                    rec->roSummaryAliasFirstPage, rec->roSummaryAliasLastPage);
                                if (maxEp <= rec->roSummarySyncedEpoch) {
                                    radixClean = true;
                                    if (batchSync && batchSync->haveQuiescentRadixEpoch &&
                                        batchSync->quiescentRadixEpoch > 0ull) {
                                        AdvanceAtomicMax(rec->fastCleanRadixEpoch, batchSync->quiescentRadixEpoch);
                                    }
                                }
                            }
                            if (radixClean) {
                                recordRoCleanSkips(static_cast<UINT64>(rec->roBlocks.size()));
                                recordSharedHit();
                                result.status = UmaBufferRefreshStatus::UpToDate;
                                return result;
                            }
                        }
                    } else if (rec->roSubSummaryValid && rec->roSubSyncedEpoch > 0ull &&
                               rec->roBasePage >= 0x10000ull && !rec->roBlocks.empty()) {
                        const UINT64 clampedEnd = (rangeBytes <= rec->effectiveSpan - offsetBytes)
                            ? (offsetBytes + rangeBytes)
                            : rec->effectiveSpan;
                        const UINT64 reqStartVa = rec->titleBaseAddr + offsetBytes;
                        const UINT64 reqEndVa = rec->titleBaseAddr + clampedEnd;
                        const UINT64 firstPageVa = reqStartVa & ~(kTitlePageBytes - 1ull);
                        const UINT64 lastPageVa = (reqEndVa - 1ull) & ~(kTitlePageBytes - 1ull);
                        const size_t reqFirstBlk = (firstPageVa >= rec->roBasePage)
                            ? static_cast<size_t>((firstPageVa - rec->roBasePage) >> kLargePageShift)
                            : 0u;
                        const size_t reqLastBlk = (lastPageVa >= rec->roBasePage)
                            ? (std::min)(
                                  static_cast<size_t>((lastPageVa - rec->roBasePage) >> kLargePageShift),
                                  rec->roBlocks.size() - 1u)
                            : 0u;
                        if (reqFirstBlk >= rec->roSubFirstBlk && reqLastBlk <= rec->roSubLastBlk) {
                            const uint64_t prevSeq = rec->roSubFaultSeq.load(std::memory_order_acquire);
                            uint64_t obsSeq = prevSeq;
                            const bool noRoFault = (rec->roSubFirstPage == 0ull) ||
                                !roGuard.HasFaultOverlapRangesSince(
                                    prevSeq,
                                    rec->roSubFirstPage, rec->roSubLastPage,
                                    rec->roSubPeerFirstPage, rec->roSubPeerLastPage,
                                    &obsSeq);
                            if (noRoFault) {
                                if (obsSeq > prevSeq) {
                                    AdvanceAtomicMax(rec->roSubFaultSeq, obsSeq);
                                }
                                const UINT64 maxEp = QueryRoSubSummaryRadixMax(radix, *rec);
                                if (maxEp <= rec->roSubSyncedEpoch) {
                                    recordRoCleanSkips(static_cast<UINT64>(reqLastBlk - reqFirstBlk + 1u));
                                    recordSharedHit();
                                    result.status = UmaBufferRefreshStatus::UpToDate;
                                    return result;
                                }
                            }
                        }
                    } else if (rec->roArmedSubsetValid && rec->roArmedSubsetMinEpoch > 0ull &&
                               rec->domain == SyncDomain::SectionOrNoWw &&
                               rec->roBasePage >= 0x10000ull && !rec->roBlocks.empty()) {
                        const UINT64 clampedEnd = (rangeBytes <= rec->effectiveSpan - offsetBytes)
                            ? (offsetBytes + rangeBytes)
                            : rec->effectiveSpan;
                        const UINT64 reqStartVa = rec->titleBaseAddr + offsetBytes;
                        const UINT64 reqEndVa = rec->titleBaseAddr + clampedEnd;
                        const UINT64 firstPageVa = reqStartVa & ~(kTitlePageBytes - 1ull);
                        const UINT64 lastPageVa = (reqEndVa - 1ull) & ~(kTitlePageBytes - 1ull);
                        const size_t reqFirstBlk = (firstPageVa >= rec->roBasePage)
                            ? static_cast<size_t>((firstPageVa - rec->roBasePage) >> kLargePageShift)
                            : 0u;
                        const size_t reqLastBlk = (lastPageVa >= rec->roBasePage)
                            ? (std::min)(
                                  static_cast<size_t>((lastPageVa - rec->roBasePage) >> kLargePageShift),
                                  rec->roBlocks.size() - 1u)
                            : 0u;
                        const auto itHot = std::lower_bound(
                            rec->roUnarmedBlocks.begin(), rec->roUnarmedBlocks.end(),
                            static_cast<uint32_t>(reqFirstBlk));
                        const bool spanHasZeroHotBlocks =
                            (reqFirstBlk <= reqLastBlk) &&
                            (itHot == rec->roUnarmedBlocks.end() ||
                             *itHot > static_cast<uint32_t>(reqLastBlk));
                        if (spanHasZeroHotBlocks) {
                            const uint64_t prevSeq = rec->roArmedSubsetFaultSeq.load(std::memory_order_acquire);
                            uint64_t obsSeq = prevSeq;
                            const bool noRoFault = (rec->roArmedSubsetFirstPage == 0ull) ||
                                !roGuard.HasFaultOverlapRangesSince(
                                    prevSeq,
                                    rec->roArmedSubsetFirstPage, rec->roArmedSubsetLastPage,
                                    rec->roArmedSubsetPeerFirstPage, rec->roArmedSubsetPeerLastPage,
                                    &obsSeq);
                            if (noRoFault) {
                                if (obsSeq > prevSeq) {
                                    AdvanceAtomicMax(rec->roArmedSubsetFaultSeq, obsSeq);
                                }
                                const UINT64 subStartPage =
                                    rec->roBasePage + (static_cast<UINT64>(reqFirstBlk) << kLargePageShift);
                                const UINT64 subEndPage =
                                    rec->roBasePage + (static_cast<UINT64>(reqLastBlk + 1u) << kLargePageShift);
                                const UINT64 subOff = (subStartPage > rec->titleBaseAddr)
                                    ? (subStartPage - rec->titleBaseAddr) : 0ull;
                                const UINT64 subEnd = (subEndPage > rec->titleBaseAddr)
                                    ? (std::min)(rec->effectiveSpan, subEndPage - rec->titleBaseAddr) : 0ull;
                                UINT64 maxEp = (subEnd > subOff)
                                    ? QueryRangeRadixMax(
                                          radix, rec->titleBaseAddr, rec->cpuBaseAddr, subOff, subEnd - subOff)
                                    : 0ull;
                                maxEp = AugmentRadixMaxWithRoSummaryEpochs(
                                    radix, maxEp, rec->roArmedSubsetMinEpoch,
                                    rec->roArmedSubsetCanonFirstPage, rec->roArmedSubsetCanonLastPage,
                                    rec->roArmedSubsetAliasFirstPage, rec->roArmedSubsetAliasLastPage,
                                    rec->roArmedSubsetPeerFirstPage, rec->roArmedSubsetPeerLastPage);
                                if (maxEp <= rec->roArmedSubsetMinEpoch) {
                                    recordRoCleanSkips(static_cast<UINT64>(reqLastBlk - reqFirstBlk + 1u));
                                    recordSharedHit();
                                    result.status = UmaBufferRefreshStatus::UpToDate;
                                    return result;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    std::unique_lock<std::shared_mutex> exclLock(rec->syncMutex);
    if (!rec->alive.load(std::memory_order_acquire) || rec->nativeBuffer != nativeBuffer ||
        !binding.IsCurrent(nativeBuffer)) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }

    const bool hasValidCmdListForDefault =
        ctx.deferGpuCopyToPrologue ||
        (ctx.cmdList != nullptr && ctx.transferResources != nullptr &&
         ctx.cmdList->GetType() != D3D12_COMMAND_LIST_TYPE_BUNDLE);

    if (!rec->initialized.load(std::memory_order_acquire)) {
        // Immediate callers never went through RecordListDeferredBufferRef; respect existing
        // GPU-written ranges during initial landing.
        rec->initialWasGpuWritten.store(true, std::memory_order_release);
    }
    const bool wasLandedBeforeSync =
        rec->initialized.load(std::memory_order_acquire) &&
        rec->titleBaseAddr == titleBaseAddr &&
        rec->backingBytes == backingBytes &&
        (binding.token == 0ull || rec->binding == binding) &&
        rec->landed;

    bool deferredLazy = false;
    bool wholeGpuSkip = false;
    if (!InitializeBufferRecordLocked(
            *rec, nativeBuffer, titleBaseAddr, backingBytes, binding,
            ctx.isInPlace, ctx.deferUntilReferenced, hasValidCmdListForDefault,
            ctx.forceRescan, deferredLazy, wholeGpuSkip)) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    if (rec->domain == SyncDomain::InPlaceOrReadback) {
        result.status = (rec->heapType == D3D12_HEAP_TYPE_READBACK)
            ? UmaBufferRefreshStatus::SkippedReadbackHeap
            : UmaBufferRefreshStatus::UpToDate;
        return result;
    }
    if (deferredLazy) {
        g_stats.lazyLandDeferred.fetch_add(1ull, std::memory_order_relaxed);
        result.status = UmaBufferRefreshStatus::DeferredLazyLanding;
        return result;
    }
    if (wholeGpuSkip) {
        g_stats.gpuWrittenSkips.fetch_add(1ull, std::memory_order_relaxed);
        result.status = UmaBufferRefreshStatus::SkippedGpuWritten;
        return result;
    }
    if (!rec->isCpuWritableHeap && !hasValidCmdListForDefault) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }

    if (offsetBytes >= rec->effectiveSpan) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    const UINT64 reqBegin = offsetBytes;
    const UINT64 reqEnd = (rangeBytes <= rec->effectiveSpan - reqBegin)
        ? (reqBegin + rangeBytes)
        : rec->effectiveSpan;
    const UINT64 nativeBaseOffset = binding.nativeBaseOffset;
    const size_t reqFirstPage4k = static_cast<size_t>(reqBegin >> kSmallPageShift);
    const size_t reqLastPage4k = static_cast<size_t>((reqEnd - 1ull) >> kSmallPageShift);
    const UINT64 reqPage4kCount = static_cast<UINT64>(reqLastPage4k - reqFirstPage4k + 1u);

    UINT64 initialNativeWwEpoch = 0ull;
    bool roSummaryRevalidated = false;
    ClassifyBufferDomainLocked(
        *rec, ctx, tls, curXmemGen, curStreamRemapEpoch, radix,
        initialNativeWwEpoch, roSummaryRevalidated);

    UINT64 guardedBegin = 0ull;
    UINT64 guardedEnd = rec->effectiveSpan;
    std::optional<UINT64> guardedMappingGeneration;
    if (ctx.requireGpuReadOnlyUpload) {
        // The scanner can upload more than the requested bytes. Native WriteWatch
        // and whole-buffer XMem WriteWatch can copy the whole backing; block scans
        // can copy any 4 KiB page in each referenced 64 KiB block.
        const bool blockScoped = rec->domain == SyncDomain::SectionOrNoWw ||
            rec->domain == SyncDomain::StreamingPool ||
            (rec->domain == SyncDomain::XmemWriteWatch && !rec->blockSyncedEpoch.empty());
        if (blockScoped && (titleBaseAddr & (kTitlePageBytes - 1ull)) == 0ull) {
            guardedBegin = reqBegin & ~(kTitlePageBytes - 1ull);
            guardedEnd = (std::min)(rec->effectiveSpan,
                ((reqEnd - 1ull) & ~(kTitlePageBytes - 1ull)) + kTitlePageBytes);
        }
        const UINT64 guardedBytes = guardedEnd - guardedBegin;
        if (guardedEnd > UINT64_MAX - titleBaseAddr ||
            pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(
                nativeBuffer, nativeBaseOffset + guardedBegin, guardedBytes)) {
            result.status = UmaBufferRefreshStatus::SkippedGpuWritten;
            return result;
        }
        const auto metadata = pc_compat::QueryScarlettXMemRegionMetadata(titleBaseAddr + guardedBegin, guardedBytes);
        constexpr DWORD kGpuReadOnly = pc_compat::kPageGraphicsReadOnly |
            pc_compat::kPageGraphicsExecute | pc_compat::kPageGraphicsExecuteRead;
        constexpr DWORD kGpuWrite = pc_compat::kPageGraphicsReadWrite | pc_compat::kPageGraphicsExecuteReadWrite;
        if (!metadata.mappingGeneration || !metadata.hasOriginalProtect ||
            (metadata.originalProtect & kGpuReadOnly) == 0u || (metadata.originalProtect & kGpuWrite) != 0u) {
            result.status = UmaBufferRefreshStatus::SkippedGpuWritten;
            return result;
        }
        guardedMappingGeneration = metadata.mappingGeneration;
    }

    // If SectionOrNoWw merely revalidated its per-section RO proofs across an unrelated
    // XMem texture streaming bump, return UpToDate immediately if fault log & radix are clean.
    const bool projectedRevalClean = !binding.isProjectedBuffer || [&]() noexcept {
        const auto& gpuTrk = pc_compat::GpuWrittenResourceTracker::Instance();
        return (rec->projectedLastReclaimEpoch != UINT64_MAX &&
                rec->projectedLastReclaimEpoch == gpuTrk.CpuReclaimEpoch()) ||
               (rec->projectedLastGpuShardEpoch != UINT64_MAX &&
                rec->projectedLastGpuShardEpoch == gpuTrk.ShardWriteEpoch(nativeBuffer));
    }();
    if (roSummaryRevalidated && projectedRevalClean && !ctx.forceRescan && rec->radixLeavesPreAllocated) {
        auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
        if (rec->roSummaryAllCleanArmed && rec->roSummarySyncedEpoch > 0ull) {
            const uint64_t prevSeq = rec->roSummaryFaultSeq.load(std::memory_order_relaxed);
            uint64_t obsSeq = prevSeq;
            const bool noRoFault = (rec->roSummaryFirstPage == 0ull) ||
                !roGuard.HasFaultOverlapRangesSince(
                    prevSeq,
                    rec->roSummaryFirstPage, rec->roSummaryLastPage,
                    rec->roSummaryPeerFirstPage, rec->roSummaryPeerLastPage,
                    &obsSeq);
            if (noRoFault) {
                if (obsSeq > prevSeq) {
                    rec->roSummaryFaultSeq.store(obsSeq, std::memory_order_release);
                }
                UINT64 maxEp = QueryRangeRadixMax(
                    radix, rec->titleBaseAddr, rec->cpuBaseAddr, 0ull, rec->effectiveSpan);
                maxEp = AugmentRadixMaxWithRoSummaryEpochs(
                    radix, maxEp, rec->roSummarySyncedEpoch,
                    rec->roSummaryCanonFirstPage, rec->roSummaryCanonLastPage,
                    rec->roSummaryAliasFirstPage, rec->roSummaryAliasLastPage);
                if (maxEp <= rec->roSummarySyncedEpoch) {
                    recordRoCleanSkips(static_cast<UINT64>(rec->roBlocks.size()));
                    result.status = UmaBufferRefreshStatus::UpToDate;
                    return result;
                }
            }
        } else if (rec->roSubSummaryValid && rec->roSubSyncedEpoch > 0ull &&
                   rec->roBasePage >= 0x10000ull && !rec->roBlocks.empty()) {
            const UINT64 reqStartVa = rec->titleBaseAddr + reqBegin;
            const UINT64 reqEndVa = rec->titleBaseAddr + reqEnd;
            const UINT64 firstPageVa = reqStartVa & ~(kTitlePageBytes - 1ull);
            const UINT64 lastPageVa = (reqEndVa - 1ull) & ~(kTitlePageBytes - 1ull);
            const size_t reqFirstBlk = (firstPageVa >= rec->roBasePage)
                ? static_cast<size_t>((firstPageVa - rec->roBasePage) >> kLargePageShift)
                : 0u;
            const size_t reqLastBlk = (lastPageVa >= rec->roBasePage)
                ? (std::min)(
                      static_cast<size_t>((lastPageVa - rec->roBasePage) >> kLargePageShift),
                      rec->roBlocks.size() - 1u)
                : 0u;
            if (reqFirstBlk >= rec->roSubFirstBlk && reqLastBlk <= rec->roSubLastBlk) {
                const uint64_t prevSeq = rec->roSubFaultSeq.load(std::memory_order_relaxed);
                uint64_t obsSeq = prevSeq;
                const bool noRoFault = (rec->roSubFirstPage == 0ull) ||
                    !roGuard.HasFaultOverlapRangesSince(
                        prevSeq,
                        rec->roSubFirstPage, rec->roSubLastPage,
                        rec->roSubPeerFirstPage, rec->roSubPeerLastPage,
                        &obsSeq);
                if (noRoFault) {
                    if (obsSeq > prevSeq) {
                        rec->roSubFaultSeq.store(obsSeq, std::memory_order_release);
                    }
                    const UINT64 maxEp = QueryRoSubSummaryRadixMax(radix, *rec);
                    if (maxEp <= rec->roSubSyncedEpoch) {
                        recordRoCleanSkips(static_cast<UINT64>(reqLastBlk - reqFirstBlk + 1u));
                        result.status = UmaBufferRefreshStatus::UpToDate;
                        return result;
                    }
                }
            }
        }
    }

    // Clear whole-buffer fastCleanRadixEpoch whenever exclusive-lock scan runs.
    rec->fastCleanRadixEpoch.store(0ull, std::memory_order_relaxed);

    // Prepare reusable TLS scratch buffers.
    tls.dirtyPayload.clear();
    tls.dirtySlices.clear();
    tls.gpuWrittenRanges.clear();
    if (tls.pageReadBuf.size() < kSubPageBytes) {
        try {
            tls.pageReadBuf.resize(kSubPageBytes);
        } catch (...) {
            g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
            result.status = UmaBufferRefreshStatus::Error;
            return result;
        }
    }

    auto& gpuTracker = pc_compat::GpuWrittenResourceTracker::Instance();
    bool gpuWhole = false;
    HRESULT gpuSnapHr = S_FALSE;
    const bool checkGpuWritten =
        binding.isProjectedBuffer || !rec->isCpuWritableHeap || rec->heapType == D3D12_HEAP_TYPE_GPU_UPLOAD;
    if (checkGpuWritten) {
        const UINT64 curGpuShardEpoch = gpuTracker.ShardWriteEpoch(nativeBuffer);
        if (rec->cachedNoGpuWriteEpoch.load(std::memory_order_acquire) != curGpuShardEpoch) {
            gpuSnapHr = gpuTracker.GetRangeSnapshot(nativeBuffer, tls.gpuWrittenRanges, gpuWhole);
            if (gpuSnapHr == S_OK && binding.isProjectedBuffer && !gpuWhole) {
                // Native ownership is shared by every title projection. Clip it
                // to this window and rebase it for the guest-relative scanners.
                const UINT64 nativeEnd = nativeBaseOffset + rec->effectiveSpan;
                size_t count = 0u;
                for (const auto range : tls.gpuWrittenRanges) {
                    if (range.end <= nativeBaseOffset) continue;
                    if (range.begin >= nativeEnd) break;
                    tls.gpuWrittenRanges[count++] = {
                        (std::max)(range.begin, nativeBaseOffset) - nativeBaseOffset,
                        (std::min)(range.end, nativeEnd) - nativeBaseOffset};
                }
                tls.gpuWrittenRanges.resize(count);
                if (count == 0u) gpuSnapHr = S_FALSE;
            }
            if (gpuSnapHr == S_FALSE && curGpuShardEpoch != UINT64_MAX) {
                rec->cachedNoGpuWriteEpoch.store(curGpuShardEpoch, std::memory_order_release);
            } else if (gpuSnapHr == S_OK) {
                rec->cachedNoGpuWriteEpoch.store(UINT64_MAX, std::memory_order_release);
            }
        }
        // Immediate inline refreshes during command-list recording (e.g. HWRT BLAS/TLAS
        // ResolveConsoleBuffer) must also respect P0-R2 deferred UAV writes recorded earlier
        // on the same command list (including across WritableBufferTileLayout alias tiles).
        if (!gpuWhole && !ctx.deferGpuCopyToPrologue && !ctx.deferSyncToSubmit && ctx.listKey != nullptr) {
            if (AppendListDeferredGpuWriteRanges(
                    ctx.listKey, ctx.listIdentity, ctx.listRecordingGeneration,
                    nativeBuffer, nativeBaseOffset, rec->effectiveSpan,
                    tls.gpuWrittenRanges, gpuWhole)) {
                gpuSnapHr = S_OK;
                rec->cachedNoGpuWriteEpoch.store(UINT64_MAX, std::memory_order_release);
            }
        }
    }
    const bool hasAnyGpuWritten = (gpuSnapHr == S_OK);
    if (FAILED(gpuSnapHr)) {
        // Conservative fail-safe on OOM.
        gpuWhole = true;
    }
    const UINT64 curCpuReclaimEpoch = binding.isProjectedBuffer ? gpuTracker.CpuReclaimEpoch() : 0ull;
    const UINT64 curProjGpuShardEpoch = binding.isProjectedBuffer ? gpuTracker.ShardWriteEpoch(nativeBuffer) : 0ull;
    static const std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange> kEmptyGpuRanges;
    const bool projectedGpuProtectionShrank = binding.isProjectedBuffer &&
        rec->projectedLastReclaimEpoch != UINT64_MAX &&
        rec->projectedLastReclaimEpoch != curCpuReclaimEpoch &&
        rec->projectedLastGpuShardEpoch != curProjGpuShardEpoch &&
        DidGpuProtectionShrink(
            rec->projectedLastGpuWhole, rec->projectedLastGpuRanges,
            gpuWhole && (hasAnyGpuWritten || FAILED(gpuSnapHr)),
            hasAnyGpuWritten ? tls.gpuWrittenRanges : kEmptyGpuRanges);
    // Only the VERY FIRST landing of a CPU-initialized buffer (before it ever landed once)
    // overrides a MarkWritten recorded in the same initial deferred command list (PHASE7A-DS-01).
    // On ALL subsequent submits (including later unlanded blocks of >4 MiB shared buffers),
    // GPU-written ranges are ALWAYS respected so GPU output is never clobbered by stale CPU RAM.
    const bool isFirstLandingOfCpuInitBuffer =
        (!wasLandedBeforeSync && !rec->initialWasGpuWritten.load(std::memory_order_acquire));
    // A projected window can share an already-active native backing. Its first
    // landing cannot claim bytes written through another view of that backing.
    const bool respectGpuWritten = binding.isProjectedBuffer
        ? (hasAnyGpuWritten || FAILED(gpuSnapHr))
        : (hasAnyGpuWritten && !isFirstLandingOfCpuInitBuffer);

    UINT64 gpuSkippedPages = 0ull;
    UINT64 totalPagesInspected = 0ull;

    // Pending state mutations committed ONLY after the upload succeeds.
    struct PendingSubHashCommit {
        size_t page4kIdx = 0u;
        UINT64 hash = 0ull;
    };
    struct PendingRoCommit {
        size_t blockIdx = 0u;
        RoBlockState state{};
        UINT64 blockEpoch = 0ull;
    };
    struct PendingBlockEpochCommit {
        size_t blockIdx = 0u;
        UINT64 epoch = 0ull;
    };
    struct PendingBlockRangeAdvance {
        bool active = false;
        size_t firstBlk = 0u;
        size_t lastBlk = 0u;
        UINT64 epoch = 0ull;
    };
    struct PendingProjectedBaselineCommit {
        size_t page4kIdx = 0u;
        size_t payloadOffset = 0u;
        UINT64 pageLen = 0ull;
        bool isNonZero = false;
    };
    struct PendingPartialGpuSubHashCommit {
        size_t page4kIdx = 0u;
        UINT64 rangeKey = 0ull;
        UINT64 subHash = 0ull;
        bool erase = false;
    };
    std::vector<size_t> pendingUploadedPageBits;
    std::vector<PendingSubHashCommit> pendingSubHashes;
    std::array<bool, 3> pendingBoundaryHashValid{};
    std::array<UINT64, 3> pendingBoundaryHashVal{};
    const size_t totalBufferPages4k =
        static_cast<size_t>((rec->effectiveSpan + kSubPageBytes - 1ull) >> kSmallPageShift);
    const size_t lastBufferPage4k = (totalBufferPages4k > 0u) ? (totalBufferPages4k - 1u) : 0u;
    const bool hasUnalignedHeadPage =
        !binding.isProjectedBuffer && ((rec->titleBaseAddr & (kSubPageBytes - 1ull)) != 0ull);
    const bool hasUnalignedTailPage =
        !binding.isProjectedBuffer &&
        (((rec->titleBaseAddr + rec->effectiveSpan) & (kSubPageBytes - 1ull)) != 0ull);
    const UINT64 tailOsPage = (rec->effectiveSpan > 0ull)
        ? ((rec->titleBaseAddr + rec->effectiveSpan - 1ull) & ~(kSubPageBytes - 1ull))
        : 0ull;
    const bool hasSharedPenultimateTailPage =
        hasUnalignedHeadPage && hasUnalignedTailPage && lastBufferPage4k >= 2u &&
        (rec->titleBaseAddr + (static_cast<UINT64>(lastBufferPage4k) << kSmallPageShift)) > tailOsPage;
    const auto boundarySlotForPage = [&](size_t p) noexcept -> int {
        if (p == 0u && (hasUnalignedHeadPage || (lastBufferPage4k == 0u && hasUnalignedTailPage))) {
            return 0;
        }
        if (lastBufferPage4k > 0u && p == lastBufferPage4k && hasUnalignedTailPage) {
            return 1;
        }
        if (hasSharedPenultimateTailPage && p == (lastBufferPage4k - 1u)) {
            return 2;
        }
        return -1;
    };
    // Per-4KiB content-hash baseline for XmemWriteWatch / NativeWriteWatch buffers
    // up to 64 MiB (0.2% RAM overhead, <= 128 KiB/buffer): protects ALL interior and
    // boundary GPU-written pages against spurious dirty epochs (sibling writes on
    // shared OS pages, WriteWatch spills, or coarse invalidations) while still
    // uploading any genuine CPU modification immediately.
    constexpr UINT64 kMaxWwSubPageHashSpanBytes = 64ull * 1024ull * 1024ull;
    const bool trackWwPageHashes =
        !binding.isProjectedBuffer &&
        (rec->domain == SyncDomain::XmemWriteWatch || rec->domain == SyncDomain::NativeWriteWatch) &&
        rec->effectiveSpan > 0ull &&
        rec->effectiveSpan <= kMaxWwSubPageHashSpanBytes &&
        EnsureSubPageHashesAllocated(*rec);
    const bool wwHashFastWb = !rec->cpuPagesWriteCombined;
    std::vector<PendingRoCommit> pendingRoBlocks;
    std::vector<PendingBlockEpochCommit> pendingBlocksToAdvance;
    std::vector<PendingProjectedBaselineCommit> pendingProjectedBaselines;
    std::vector<std::byte> pendingProjectedBaselinePayload;
    std::vector<PendingPartialGpuSubHashCommit> pendingPartialGpuSubHashes;
    std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange> pendingGpuClears;
    const UINT64 nativeResourceWidth = (binding.isProjectedBuffer && hasAnyGpuWritten)
        ? nativeBuffer->GetDesc().Width
        : rec->effectiveSpan;
    const bool supportsChangedRunsBaseline = binding.isProjectedBuffer;
    const auto queueProjectedBaseline = [&](size_t p, const std::byte* data, UINT64 len, bool isNonZero) noexcept {
        if (!supportsChangedRunsBaseline || len == 0ull) {
            return;
        }
        try {
            size_t payloadOff = 0u;
            if (isNonZero && data) {
                payloadOff = pendingProjectedBaselinePayload.size();
                pendingProjectedBaselinePayload.insert(
                    pendingProjectedBaselinePayload.end(),
                    data, data + static_cast<size_t>(len));
            }
            pendingProjectedBaselines.push_back(
                PendingProjectedBaselineCommit{p, payloadOff, len, isNonZero});
        } catch (...) {
        }
    };
    PendingBlockRangeAdvance pendingRangeAdvance{};
    UINT64 pendingFloorEpoch = 0ull;
    bool advanceWholeEpoch = false;
    UINT64 targetSyncedEpoch = 0ull;
    UINT64 targetNativeWwEpoch = rec->nativeWwEpoch;
    UINT64 preRoLoopFaultSeq = 0ull;
    bool ranRoDomain = false;
    bool anyRoReadFailed = false;
    bool anyRoUnarmedInLoop = false;
    bool usedArmedSubsetSkip = false;
    size_t roLoopFirstBlk = 0u;
    size_t roLoopLastBlk = 0u;

    const auto readDirectOrTitleUmaPage = [&](UINT64 pageOff, UINT64 pageLen) noexcept -> bool {
        if ((rec->domain == SyncDomain::XmemWriteWatch || rec->domain == SyncDomain::NativeWriteWatch) &&
            rec->cpuBaseAddr >= 0x10000ull &&
            pageOff <= UINT64_MAX - rec->cpuBaseAddr) {
            if (CopyCpuUmaRangeGuarded(
                    rec->cpuBaseAddr + pageOff, tls.pageReadBuf.data(), static_cast<size_t>(pageLen))) {
                return true;
            }
            if (rec->titleBaseAddr == rec->cpuBaseAddr) {
                return false;
            }
        }
        return ReadTitleUmaRange(rec->titleBaseAddr + pageOff, tls.pageReadBuf.data(), static_cast<size_t>(pageLen));
    };

    // Windows MEM_WRITE_WATCH marks virgin demand-zero PTEs dirty on the very first
    // read (MiResolveDemandZeroFault). Pre-touching committed pages that
    // scanInitial4kPage() is about to read BEFORE resetting/draining WriteWatch
    // guarantees initial scans never leave false kernel WriteWatch dirty bits on
    // untouched zero pages (which would otherwise overwrite subsequent GPU output
    // with all-zeros on the very next submit), while staying 100% linearizable for
    // any concurrent CPU write during scanInitial4kPage().
    const auto preTouchDemandZeroPages = [&](size_t pFirst, size_t pLast,
                                             size_t* outMaxReserveEndPage = nullptr) noexcept -> bool {
        if (outMaxReserveEndPage) {
            *outMaxReserveEndPage = 0u;
        }
        if ((rec->domain != SyncDomain::XmemWriteWatch && rec->domain != SyncDomain::NativeWriteWatch) ||
            rec->cpuBaseAddr < 0x10000ull || pFirst > pLast) {
            return false;
        }
        bool touchedAny = false;
        for (size_t p = pFirst; p <= pLast; ++p) {
            const UINT64 pageOff = static_cast<UINT64>(p) << kSmallPageShift;
            if (pageOff >= rec->effectiveSpan || pageOff > UINT64_MAX - rec->cpuBaseAddr) {
                break;
            }
            const UINT64 pageLen = (std::min)(kSubPageBytes, rec->effectiveSpan - pageOff);
            const int bSlot = boundarySlotForPage(p);
            const bool initialFullGpu = respectGpuWritten &&
                ClassifyPageGpuWritten(pageOff, pageLen, gpuWhole, tls.gpuWrittenRanges) == PageGpuCoverage::Full;
            if (initialFullGpu && !binding.isProjectedBuffer && !trackWwPageHashes && bSlot < 0) {
                continue;
            }
            const UINT64 pageCpu = rec->cpuBaseAddr + pageOff;
            std::byte dummy{};
            if (CopyCpuUmaRangeGuarded(pageCpu, &dummy, 1u)) {
                touchedAny = true;
                if (pageLen > 1ull && (pageLen - 1ull) <= UINT64_MAX - pageCpu) {
                    const UINT64 lastByteCpu = pageCpu + (pageLen - 1ull);
                    if ((lastByteCpu >> kSmallPageShift) != (pageCpu >> kSmallPageShift)) {
                        static_cast<void>(CopyCpuUmaRangeGuarded(lastByteCpu, &dummy, 1u));
                    }
                }
                continue;
            }
            if (rec->domain == SyncDomain::XmemWriteWatch) {
                MEMORY_BASIC_INFORMATION mbi{};
                if (::VirtualQuery(
                        reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(pageCpu)),
                        &mbi, sizeof(mbi)) == sizeof(mbi) &&
                    mbi.State == MEM_RESERVE && mbi.RegionSize > 0u) {
                    const UINT64 regBase = static_cast<UINT64>(reinterpret_cast<uintptr_t>(mbi.BaseAddress));
                    if (regBase <= pageCpu && mbi.RegionSize <= UINT64_MAX - regBase) {
                        const UINT64 regEnd = regBase + static_cast<UINT64>(mbi.RegionSize);
                        if (regEnd > pageCpu) {
                            const UINT64 remPages = (regEnd - pageCpu) >> kSmallPageShift;
                            if (remPages > 1ull) {
                                const size_t skip = static_cast<size_t>(remPages - 1ull);
                                if (outMaxReserveEndPage) {
                                    const size_t resEnd = (skip <= SIZE_MAX - p) ? (p + skip) : SIZE_MAX;
                                    if (resEnd > *outMaxReserveEndPage) {
                                        *outMaxReserveEndPage = resEnd;
                                    }
                                }
                                p += (std::min)(skip, pLast - p);
                            }
                        }
                    }
                }
            }
        }
        return touchedAny;
    };

    const auto scanInitial4kPage = [&](size_t p, bool& ioReadFailed, size_t* outSkipReservePages = nullptr) noexcept {
        if (outSkipReservePages) {
            *outSkipReservePages = 0u;
        }
        ++totalPagesInspected;
        const UINT64 pageOff = static_cast<UINT64>(p) << kSmallPageShift;
        const UINT64 pageLen = (std::min)(kSubPageBytes, rec->effectiveSpan - pageOff);
        const int bSlot = boundarySlotForPage(p);
        const bool initialFullGpu = respectGpuWritten &&
            ClassifyPageGpuWritten(pageOff, pageLen, gpuWhole, tls.gpuWrittenRanges) == PageGpuCoverage::Full;
        if (initialFullGpu && !binding.isProjectedBuffer) {
            if (trackWwPageHashes || bSlot >= 0) {
                if (readDirectOrTitleUmaPage(pageOff, pageLen)) {
                    bool bNz = false;
                    if (trackWwPageHashes) {
                        const UINT64 pageHash = HashAndProbePageForDomain(
                            tls.pageReadBuf.data(), static_cast<size_t>(pageLen), bNz, wwHashFastWb);
                        try {
                            pendingSubHashes.push_back(PendingSubHashCommit{p, pageHash});
                        } catch (...) {
                            ioReadFailed = true;
                        }
                    } else if (bSlot >= 0) {
                        pendingBoundaryHashVal[static_cast<size_t>(bSlot)] =
                            HashAndProbePage(tls.pageReadBuf.data(), static_cast<size_t>(pageLen), bNz);
                        pendingBoundaryHashValid[static_cast<size_t>(bSlot)] = true;
                    }
                } else if (rec->domain == SyncDomain::XmemWriteWatch &&
                           rec->cpuBaseAddr >= 0x10000ull &&
                           pageOff <= UINT64_MAX - rec->cpuBaseAddr &&
                           outSkipReservePages) {
                    const UINT64 pageCpu = rec->cpuBaseAddr + pageOff;
                    MEMORY_BASIC_INFORMATION mbi{};
                    if (::VirtualQuery(
                            reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(pageCpu)),
                            &mbi, sizeof(mbi)) == sizeof(mbi) &&
                        mbi.State == MEM_RESERVE && mbi.RegionSize > 0u) {
                        const UINT64 regBase = static_cast<UINT64>(reinterpret_cast<uintptr_t>(mbi.BaseAddress));
                        if (regBase <= pageCpu && mbi.RegionSize <= UINT64_MAX - regBase) {
                            const UINT64 regEnd = regBase + static_cast<UINT64>(mbi.RegionSize);
                            if (regEnd > pageCpu) {
                                const UINT64 remPages = (regEnd - pageCpu) >> kSmallPageShift;
                                if (remPages > 1ull) {
                                    *outSkipReservePages = static_cast<size_t>(remPages - 1ull);
                                }
                            }
                        }
                    }
                }
            }
            ++gpuSkippedPages;
            return;
        }
        if (!readDirectOrTitleUmaPage(pageOff, pageLen)) {
            if (initialFullGpu) {
                ++gpuSkippedPages;
                return;
            }
            // In partially committed MEM_WRITE_WATCH arenas, uncommitted MEM_RESERVE holes
            // are demand-zero and will be flagged automatically by GetWriteWatch once committed
            // and written by CPU; skip the entire reserved span without failing the scan.
            if (rec->domain == SyncDomain::XmemWriteWatch &&
                rec->cpuBaseAddr >= 0x10000ull &&
                pageOff <= UINT64_MAX - rec->cpuBaseAddr) {
                const UINT64 pageCpu = rec->cpuBaseAddr + pageOff;
                MEMORY_BASIC_INFORMATION mbi{};
                if (::VirtualQuery(
                        reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(pageCpu)),
                        &mbi, sizeof(mbi)) == sizeof(mbi) &&
                    mbi.State == MEM_RESERVE) {
                    g_stats.zeroPageSkips.fetch_add(1ull, std::memory_order_relaxed);
                    if (outSkipReservePages && mbi.RegionSize > 0u) {
                        const UINT64 regBase = static_cast<UINT64>(reinterpret_cast<uintptr_t>(mbi.BaseAddress));
                        if (regBase <= pageCpu && mbi.RegionSize <= UINT64_MAX - regBase) {
                            const UINT64 regEnd = regBase + static_cast<UINT64>(mbi.RegionSize);
                            if (regEnd > pageCpu) {
                                const UINT64 remPages = (regEnd - pageCpu) >> kSmallPageShift;
                                if (remPages > 1ull) {
                                    *outSkipReservePages = static_cast<size_t>(remPages - 1ull);
                                }
                            }
                        }
                    }
                    return;
                }
            }
            ioReadFailed = true;
            return;
        }
        bool hasNonZero = false;
        if (trackWwPageHashes) {
            const UINT64 pageHash = HashAndProbePageForDomain(
                tls.pageReadBuf.data(), static_cast<size_t>(pageLen), hasNonZero, wwHashFastWb);
            try {
                pendingSubHashes.push_back(PendingSubHashCommit{p, pageHash});
            } catch (...) {
                ioReadFailed = true;
            }
        } else if (bSlot >= 0) {
            pendingBoundaryHashVal[static_cast<size_t>(bSlot)] =
                HashAndProbePage(tls.pageReadBuf.data(), static_cast<size_t>(pageLen), hasNonZero);
            pendingBoundaryHashValid[static_cast<size_t>(bSlot)] = true;
        } else {
            hasNonZero = HasNonZeroBytes(tls.pageReadBuf.data(), static_cast<size_t>(pageLen));
        }
        if (initialFullGpu) {
            // Seed projected CPU baseline WITHOUT uploading over GPU-owned bytes so
            // subsequent CPU writes inside this page reclaim strictly changed byte runs.
            queueProjectedBaseline(p, tls.pageReadBuf.data(), pageLen, hasNonZero);
            ++gpuSkippedPages;
            return;
        }
        if (!binding.isProjectedBuffer && !hasNonZero && !rec->IsPageUploaded(p)) {
            g_stats.zeroPageSkips.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
        try {
            const bool appended = respectGpuWritten
                ? AppendPageExcludingGpuWritten(
                      tls.dirtySlices, tls.dirtyPayload, pageOff,
                      tls.pageReadBuf.data(), pageLen, gpuWhole, tls.gpuWrittenRanges, gpuSkippedPages)
                : (AppendDirtySlice(tls.dirtySlices, tls.dirtyPayload, pageOff, tls.pageReadBuf.data(), pageLen),
                   true);
            if (appended) {
                pendingUploadedPageBits.push_back(p);
            }
            if (binding.isProjectedBuffer) {
                queueProjectedBaseline(p, tls.pageReadBuf.data(), pageLen, hasNonZero);
            }
        } catch (...) {
            ioReadFailed = true;
        }
    };

    const auto uploadDirty4kPage = [&](size_t p, bool clearGpuWritten, bool& ioReadFailed) noexcept -> bool {
        ++totalPagesInspected;
        const UINT64 pageOff = static_cast<UINT64>(p) << kSmallPageShift;
        const UINT64 pageLen = (std::min)(kSubPageBytes, rec->effectiveSpan - pageOff);
        if (!readDirectOrTitleUmaPage(pageOff, pageLen)) {
            ioReadFailed = true;
            return false;
        }
        const int bSlot = boundarySlotForPage(p);
        bool hasNonZero = false;
        UINT64 pageHash = 0ull;
        UINT64 boundaryHash = 0ull;
        if (trackWwPageHashes) {
            pageHash = HashAndProbePageForDomain(
                tls.pageReadBuf.data(), static_cast<size_t>(pageLen), hasNonZero, wwHashFastWb);
        } else if (bSlot >= 0) {
            boundaryHash = HashAndProbePage(tls.pageReadBuf.data(), static_cast<size_t>(pageLen), hasNonZero);
        } else {
            hasNonZero = HasNonZeroBytes(tls.pageReadBuf.data(), static_cast<size_t>(pageLen));
        }
        const PageGpuCoverage gpuCov = hasAnyGpuWritten
            ? ClassifyPageGpuWritten(pageOff, pageLen, gpuWhole, tls.gpuWrittenRanges)
            : PageGpuCoverage::None;
        const bool overlapsGpu = (gpuCov != PageGpuCoverage::None);
        if (trackWwPageHashes && respectGpuWritten && overlapsGpu && !ctx.forceRescan &&
            rec->HasSubPageHash(p) && rec->subPageHashes[p] == pageHash) {
            // Spurious WriteWatch dirty epoch on a GPU-written page (sibling write on
            // shared OS 4 KiB page or coarse invalidation): zero bytes in [pageOff,
            // pageOff + pageLen) changed since the last CPU/readback baseline, so
            // preserve GPU-written ownership without uploading stale CPU bytes.
            ++gpuSkippedPages;
            return false;
        }
        if (!trackWwPageHashes && !binding.isProjectedBuffer && respectGpuWritten && overlapsGpu &&
            bSlot >= 0 && rec->hasBoundaryPageHash[static_cast<size_t>(bSlot)] &&
            rec->boundaryPageHash[static_cast<size_t>(bSlot)] == boundaryHash) {
            // Unaligned boundary OS 4 KiB page dirtied by an adjacent allocation outside
            // this buffer: zero bytes inside [pageOff, pageOff + pageLen) changed, so
            // preserve GPU-written ownership without uploading stale CPU bytes.
            ++gpuSkippedPages;
            return false;
        }
        if (!binding.isProjectedBuffer && !hasNonZero && !rec->IsPageUploaded(p) && !overlapsGpu) {
            if (trackWwPageHashes) {
                try {
                    pendingSubHashes.push_back(PendingSubHashCommit{p, pageHash});
                } catch (...) {
                }
            } else if (bSlot >= 0) {
                pendingBoundaryHashVal[static_cast<size_t>(bSlot)] = boundaryHash;
                pendingBoundaryHashValid[static_cast<size_t>(bSlot)] = true;
            }
            g_stats.zeroPageSkips.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
        try {
            if (binding.isProjectedBuffer) {
                bool appended = false;
                if (respectGpuWritten && overlapsGpu) {
                    bool reclaimedAnyGpu = false;
                    appended = AppendProjectedPageWithChangedRuns(
                        tls.dirtySlices, tls.dirtyPayload, pendingGpuClears,
                        nativeBaseOffset, pageOff, tls.pageReadBuf.data(), pageLen,
                        rec->GetProjectedBaselineBytes(p), gpuWhole, tls.gpuWrittenRanges,
                        gpuSkippedPages, reclaimedAnyGpu);
                    static_cast<void>(reclaimedAnyGpu);
                } else {
                    AppendDirtySlice(tls.dirtySlices, tls.dirtyPayload, pageOff, tls.pageReadBuf.data(), pageLen);
                    appended = true;
                }
                queueProjectedBaseline(p, tls.pageReadBuf.data(), pageLen, hasNonZero);
                if (!appended) {
                    return false;
                }
                pendingUploadedPageBits.push_back(p);
                return true;
            }
            if (trackWwPageHashes) {
                pendingSubHashes.push_back(PendingSubHashCommit{p, pageHash});
            } else if (bSlot >= 0) {
                pendingBoundaryHashVal[static_cast<size_t>(bSlot)] = boundaryHash;
                pendingBoundaryHashValid[static_cast<size_t>(bSlot)] = true;
            }
            if (respectGpuWritten && gpuCov == PageGpuCoverage::Partial) {
                UINT64 curRangeKey = 0ull;
                UINT64 curSubHash = 0ull;
                if (ComputePartialGpuSubrangeHash(
                        tls.pageReadBuf.data(), pageOff, pageLen,
                        tls.gpuWrittenRanges, curRangeKey, curSubHash)) {
                    const auto pit = rec->partialGpuSubHashes.find(p);
                    if (pit != rec->partialGpuSubHashes.end() &&
                        pit->second.rangeKey == curRangeKey) {
                        if (pit->second.subHash == curSubHash) {
                            // CPU only modified the non-GPU half of this shared 4 KiB page.
                            const bool appended = AppendPageExcludingGpuWritten(
                                tls.dirtySlices, tls.dirtyPayload, pageOff,
                                tls.pageReadBuf.data(), pageLen, gpuWhole, tls.gpuWrittenRanges, gpuSkippedPages);
                            if (appended) {
                                pendingUploadedPageBits.push_back(p);
                            }
                            return appended;
                        }
                        pendingPartialGpuSubHashes.push_back(
                            PendingPartialGpuSubHashCommit{p, 0ull, 0ull, /*erase=*/true});
                    }
                }
            }
            AppendDirtySlice(tls.dirtySlices, tls.dirtyPayload, pageOff, tls.pageReadBuf.data(), pageLen);
            pendingUploadedPageBits.push_back(p);
            if (clearGpuWritten && overlapsGpu) {
                static_cast<void>(gpuTracker.ClearWrittenRange(
                    nativeBuffer, pageOff, pageOff + pageLen, rec->effectiveSpan));
            }
            return true;
        } catch (...) {
            ioReadFailed = true;
            return false;
        }
    };

    const UINT64 loopStartTicks = profEnabled ? UmaQpcNow() : 0ull;
    UINT64 fallbackWwTicks = 0ull;

    // -----------------------------------------------------------------------
    // Domain 1: XMem MEM_WRITE_WATCH -> UmaPageEpochRadix
    // -----------------------------------------------------------------------
    if (rec->domain == SyncDomain::XmemWriteWatch) {
        if (effectiveDrainEpoch == 0ull && rec->cpuBaseAddr >= 0x10000ull) {
            // Range-scoped fallback drain covering ONLY this buffer's referenced span
            // (used by immediate callers or a newly-classified buffer's first submit).
            UINT64 drainStartOff = 0ull;
            UINT64 drainEndOff = rec->effectiveSpan;
            if (!rec->blockSyncedEpoch.empty()) {
                const size_t dFirstBlk = static_cast<size_t>(reqBegin >> kLargePageShift);
                const size_t dLastBlk = (std::min)(
                    static_cast<size_t>((reqEnd - 1ull) >> kLargePageShift),
                    rec->blockSyncedEpoch.size() - 1u);
                drainStartOff = static_cast<UINT64>(dFirstBlk) << kLargePageShift;
                drainEndOff = (std::min)(
                    rec->effectiveSpan, static_cast<UINT64>(dLastBlk + 1u) << kLargePageShift);
            }
            if (drainEndOff > drainStartOff && drainStartOff <= UINT64_MAX - rec->cpuBaseAddr) {
                const UINT64 spanStart = rec->cpuBaseAddr + drainStartOff;
                const UINT64 spanLen = drainEndOff - drainStartOff;
                const UINT64 spanEnd = (spanLen <= UINT64_MAX - spanStart)
                    ? (spanStart + spanLen)
                    : UINT64_MAX;
                const pc_compat::ScarlettWriteWatchJournal::XmemPageRange singleSpan{
                    static_cast<uintptr_t>(spanStart),
                    static_cast<uintptr_t>(spanEnd),
                    static_cast<uintptr_t>(rec->xmemVadBase)};
                const UINT64 wwStart = profEnabled ? UmaQpcNow() : 0ull;
                uint64_t singleWwSyscalls = 0ull;
                bool singleDrainOk = true;
                effectiveDrainEpoch = GetWriteWatchJournal().DrainXmemRangesToRadix(
                    std::span<const pc_compat::ScarlettWriteWatchJournal::XmemPageRange>(&singleSpan, 1u),
                    &singleWwSyscalls, nullptr, &singleDrainOk);
                if (!singleDrainOk) {
                    // Backing MEM_PRIVATE WriteWatch region was freed/remapped: reclassify next pass.
                    rec->SetDomain(SyncDomain::Unclassified);
                    rec->xmemVadBase = 0ull;
                }
                if (effectiveDrainEpoch == 0ull) {
                    effectiveDrainEpoch = radix.CurrentEpoch();
                }
                g_stats.wwDrainCalls.fetch_add(1ull, std::memory_order_relaxed);
                if (profEnabled) {
                    fallbackWwTicks = UmaQpcNow() - wwStart;
                    g_stats.profRangeWwTicks.fetch_add(fallbackWwTicks, std::memory_order_relaxed);
                    g_stats.profWwCalls.fetch_add(1ull, std::memory_order_relaxed);
                    g_stats.profWwSyscalls.fetch_add(singleWwSyscalls, std::memory_order_relaxed);
                }
            }
        }

        if (rec->blockSyncedEpoch.empty()) {
            // Buffer <= 4 MiB: whole-buffer epoch tracking.
            const size_t totalPages4k =
                static_cast<size_t>((rec->effectiveSpan + kSubPageBytes - 1ull) >> kSmallPageShift);
            if (rec->syncedEpoch > 0ull && !ctx.forceRescan) {
                const UINT64 maxEp = QueryRangeRadixMax(
                    radix, rec->titleBaseAddr, rec->cpuBaseAddr, 0ull, rec->effectiveSpan);
                if (maxEp <= rec->syncedEpoch) {
                    // Leave rec->syncedEpoch untouched on clean return so concurrent
                    // cross-stripe epoch advances can never skip a pending dirty stamp.
                    g_stats.writeWatchSkips.fetch_add(reqPage4kCount, std::memory_order_relaxed);
                    result.status = UmaBufferRefreshStatus::UpToDate;
                    return result;
                }
                UINT64 observedDirtyMax = maxEp;
                std::vector<size_t> dirtyPages;
                bool dirtyCollectFailed = false;
                const auto collectDirty = [&](UINT64 queryBase) noexcept {
                    if (queryBase < 0x10000ull) {
                        return;
                    }
                    const UINT64 baseAligned = queryBase & ~(kSubPageBytes - 1ull);
                    const bool baseUnaligned = (queryBase != baseAligned);
                    radix.ForEachDirtyPageSince(
                        queryBase, rec->effectiveSpan, rec->syncedEpoch,
                        [&](uint64_t dirtyPageVa, uint64_t pageEp) noexcept {
                            if (pageEp > observedDirtyMax) {
                                observedDirtyMax = pageEp;
                            }
                            if (dirtyPageVa >= baseAligned) {
                                const size_t p = static_cast<size_t>((dirtyPageVa - baseAligned) >> kSmallPageShift);
                                if (baseUnaligned && p > 0u && (p - 1u) < totalPages4k) {
                                    try { dirtyPages.push_back(p - 1u); } catch (...) { dirtyCollectFailed = true; }
                                }
                                if (p < totalPages4k) {
                                    try { dirtyPages.push_back(p); } catch (...) { dirtyCollectFailed = true; }
                                }
                            }
                        });
                };
                collectDirty(rec->cpuBaseAddr);
                if ((rec->titleBaseAddr & ~(kSubPageBytes - 1ull)) !=
                    (rec->cpuBaseAddr & ~(kSubPageBytes - 1ull))) {
                    collectDirty(rec->titleBaseAddr);
                }
                if (dirtyPages.size() > 1u) {
                    std::sort(dirtyPages.begin(), dirtyPages.end());
                    dirtyPages.erase(std::unique(dirtyPages.begin(), dirtyPages.end()), dirtyPages.end());
                }
                UINT64 uploadedDirty = 0ull;
                bool anyReadFailed = dirtyCollectFailed;
                for (size_t p : dirtyPages) {
                    if (uploadDirty4kPage(p, /*clearGpuWritten=*/true, anyReadFailed)) {
                        ++uploadedDirty;
                    }
                }
                if (uploadedDirty != 0ull) {
                    g_stats.writeWatchDirty.fetch_add(uploadedDirty, std::memory_order_relaxed);
                }
                if (!anyReadFailed) {
                    targetSyncedEpoch = (std::max)(rec->syncedEpoch, observedDirtyMax);
                    advanceWholeEpoch = true;
                }
            } else {
                // Initial upload (or forceRescan): pre-touch demand-zero pages and drain
                // WriteWatch BEFORE sampling initMaxEp & reading CPU bytes.
                if (rec->cpuBaseAddr >= 0x10000ull && totalPages4k > 0u &&
                    preTouchDemandZeroPages(0u, totalPages4k - 1u)) {
                    const UINT64 spanStart = rec->cpuBaseAddr;
                    const UINT64 spanEnd = (rec->effectiveSpan <= UINT64_MAX - spanStart)
                        ? (spanStart + rec->effectiveSpan)
                        : UINT64_MAX;
                    const pc_compat::ScarlettWriteWatchJournal::XmemPageRange touchSpan{
                        static_cast<uintptr_t>(spanStart),
                        static_cast<uintptr_t>(spanEnd),
                        static_cast<uintptr_t>(rec->xmemVadBase)};
                    static_cast<void>(GetWriteWatchJournal().DrainXmemRangesToRadix(
                        std::span<const pc_compat::ScarlettWriteWatchJournal::XmemPageRange>(&touchSpan, 1u)));
                }
                const UINT64 initMaxEp = QueryRangeRadixMax(
                    radix, rec->titleBaseAddr, rec->cpuBaseAddr, 0ull, rec->effectiveSpan);
                bool anyReadFailed = false;
                for (size_t p = 0u; p < totalPages4k; ++p) {
                    size_t skipReserve = 0u;
                    scanInitial4kPage(p, anyReadFailed, &skipReserve);
                    if (skipReserve > 0u) {
                        p += (std::min)(skipReserve, totalPages4k - 1u - p);
                    }
                }
                if (!anyReadFailed) {
                    targetSyncedEpoch = (std::max)(initMaxEp, 1ull);
                    advanceWholeEpoch = true;
                }
            }
        } else {
            // Buffer > 4 MiB (ring buffer / giant arena): per-64KiB-block partial-range epochs
            // with O(1) whole-buffer / 4 MiB chunk min summaries and O(dirty) radix fast path!
            const size_t firstBlk = static_cast<size_t>(reqBegin >> kLargePageShift);
            const size_t lastBlk = (std::min)(
                static_cast<size_t>((reqEnd - 1ull) >> kLargePageShift),
                rec->blockSyncedEpoch.size() - 1u);
            const UINT64 minBlkEp = rec->QueryMinBlockEpoch(firstBlk, lastBlk);
            const UINT64 spanBlkBegin = static_cast<UINT64>(firstBlk) << kLargePageShift;
            const UINT64 spanBlkEnd = (std::min)(
                rec->effectiveSpan, static_cast<UINT64>(lastBlk + 1u) << kLargePageShift);
            if (minBlkEp > 0ull && !ctx.forceRescan) {
                const UINT64 maxEp = QueryRangeRadixMax(
                    radix, rec->titleBaseAddr, rec->cpuBaseAddr, spanBlkBegin, spanBlkEnd - spanBlkBegin);
                if (maxEp <= minBlkEp) {
                    g_stats.writeWatchSkips.fetch_add(reqPage4kCount, std::memory_order_relaxed);
                    result.status = UmaBufferRefreshStatus::UpToDate;
                    return result;
                }
            }

            // Snapshot a linearizable quiescent radix epoch BEFORE scanning so clean siblings
            // can safely catch up (spin briefly to ride out ~100 ns concurrent ScopedStamp).
            uint64_t quiescentPreEp = 0ull;
            bool haveQuiescentEp = false;
            if (!ctx.forceRescan) {
                for (uint32_t spin = 0u; spin < 16u; ++spin) {
                    if (radix.TrySnapshotQuiescentEpoch(quiescentPreEp)) {
                        haveQuiescentEp = true;
                        break;
                    }
#if defined(_M_X64) || defined(__x86_64__)
                    _mm_pause();
#endif
                }
            }

            if (minBlkEp > 0ull && !ctx.forceRescan && spanBlkEnd > spanBlkBegin) {
                // O(dirty pages) fast path: ALL blocks in [firstBlk..lastBlk] are already landed,
                // so run ONE ForEachDirtyPageSince across [spanBlkBegin, spanBlkEnd) (skipping
                // clean 4 MiB L2 leaves in 2 ns) instead of walking thousands of 64 KiB blocks.
                const size_t spanFirstPage = static_cast<size_t>(spanBlkBegin >> kSmallPageShift);
                const size_t spanLastPage = static_cast<size_t>((spanBlkEnd - 1ull) >> kSmallPageShift);
                tls.wwDirtyPages.clear();
                bool spanCollectFailed = false;
                const auto collectSpanDirty = [&](UINT64 baseVa) noexcept {
                    if (baseVa < 0x10000ull || spanBlkBegin > UINT64_MAX - baseVa) {
                        return;
                    }
                    const UINT64 baseAligned = baseVa & ~(kSubPageBytes - 1ull);
                    const bool baseUnaligned = (baseVa != baseAligned);
                    radix.ForEachDirtyPageSince(
                        baseVa + spanBlkBegin, spanBlkEnd - spanBlkBegin, minBlkEp,
                        [&](uint64_t dirtyPageVa, uint64_t pageEp) noexcept {
                            if (dirtyPageVa >= baseAligned) {
                                const size_t p = static_cast<size_t>((dirtyPageVa - baseAligned) >> kSmallPageShift);
                                if (baseUnaligned && p > 0u) {
                                    const size_t prevP = p - 1u;
                                    if (prevP >= spanFirstPage && prevP <= spanLastPage &&
                                        pageEp > rec->EffectiveBlockEpoch(prevP >> 4u)) {
                                        try { tls.wwDirtyPages.emplace_back(prevP, pageEp); } catch (...) { spanCollectFailed = true; }
                                    }
                                }
                                if (p >= spanFirstPage && p <= spanLastPage) {
                                    const size_t b = p >> 4u;
                                    if (pageEp > rec->EffectiveBlockEpoch(b)) {
                                        try { tls.wwDirtyPages.emplace_back(p, pageEp); } catch (...) { spanCollectFailed = true; }
                                    }
                                }
                            }
                        });
                };
                collectSpanDirty(rec->cpuBaseAddr);
                if ((rec->titleBaseAddr & ~(kSubPageBytes - 1ull)) !=
                    (rec->cpuBaseAddr & ~(kSubPageBytes - 1ull))) {
                    collectSpanDirty(rec->titleBaseAddr);
                }
                if (tls.wwDirtyPages.size() > 1u) {
                    std::sort(
                        tls.wwDirtyPages.begin(), tls.wwDirtyPages.end(),
                        [](const std::pair<size_t, UINT64>& lhs, const std::pair<size_t, UINT64>& rhs) noexcept {
                            return lhs.first < rhs.first;
                        });
                    size_t wIdx = 0u;
                    for (size_t rIdx = 0u; rIdx < tls.wwDirtyPages.size(); ++rIdx) {
                        if (wIdx > 0u && tls.wwDirtyPages[wIdx - 1u].first == tls.wwDirtyPages[rIdx].first) {
                            if (tls.wwDirtyPages[rIdx].second > tls.wwDirtyPages[wIdx - 1u].second) {
                                tls.wwDirtyPages[wIdx - 1u].second = tls.wwDirtyPages[rIdx].second;
                            }
                        } else {
                            tls.wwDirtyPages[wIdx++] = tls.wwDirtyPages[rIdx];
                        }
                    }
                    tls.wwDirtyPages.resize(wIdx);
                }

                UINT64 uploadedDirty = 0ull;
                bool anyReadFailed = false;
                const bool wholeSpanRef = (firstBlk == 0u && lastBlk + 1u == rec->blockSyncedEpoch.size());
                const UINT64 floorCand = haveQuiescentEp ? static_cast<UINT64>(quiescentPreEp) : 0ull;
                for (size_t idx = 0u; idx < tls.wwDirtyPages.size(); ) {
                    const size_t curBlk = tls.wwDirtyPages[idx].first >> 4u;
                    bool blkReadFailed = false;
                    UINT64 blkMaxEp = rec->EffectiveBlockEpoch(curBlk);
                    while (idx < tls.wwDirtyPages.size() && (tls.wwDirtyPages[idx].first >> 4u) == curBlk) {
                        const size_t p = tls.wwDirtyPages[idx].first;
                        const UINT64 pEp = tls.wwDirtyPages[idx].second;
                        if (pEp > blkMaxEp) {
                            blkMaxEp = pEp;
                        }
                        if (uploadDirty4kPage(p, /*clearGpuWritten=*/true, blkReadFailed)) {
                            ++uploadedDirty;
                        }
                        ++idx;
                    }
                    if (blkReadFailed) {
                        anyReadFailed = true;
                    } else if (!spanCollectFailed && (!wholeSpanRef || !haveQuiescentEp || blkMaxEp > floorCand)) {
                        const UINT64 targetEp = (std::max)(blkMaxEp, floorCand);
                        try { pendingBlocksToAdvance.push_back(PendingBlockEpochCommit{curBlk, targetEp}); } catch (...) { anyReadFailed = true; }
                    }
                }
                if (!anyReadFailed && !spanCollectFailed && haveQuiescentEp) {
                    if (wholeSpanRef) {
                        if (floorCand > pendingFloorEpoch) {
                            pendingFloorEpoch = floorCand;
                        }
                    } else {
                        pendingRangeAdvance = PendingBlockRangeAdvance{true, firstBlk, lastBlk, floorCand};
                    }
                }
                const size_t totalSpanPages = (spanLastPage - spanFirstPage) + 1u;
                const UINT64 cleanPagesSkipped = (totalSpanPages > tls.wwDirtyPages.size())
                    ? static_cast<UINT64>(totalSpanPages - tls.wwDirtyPages.size())
                    : 0ull;
                if (cleanPagesSkipped != 0ull) {
                    g_stats.writeWatchSkips.fetch_add(cleanPagesSkipped, std::memory_order_relaxed);
                }
                if (uploadedDirty != 0ull) {
                    g_stats.writeWatchDirty.fetch_add(uploadedDirty, std::memory_order_relaxed);
                }
            } else {
                // Pre-touch committed pages in unlanded 64 KiB blocks and drain them ONCE
                // before scanInitial4kPage() so demand-zero read faults never leave false
                // kernel WriteWatch dirty bits on virgin zero pages.
                if (rec->cpuBaseAddr >= 0x10000ull) {
                    std::vector<pc_compat::ScarlettWriteWatchJournal::XmemPageRange> touchSpans;
                    size_t skipReserveBlkEnd = 0u;
                    for (size_t b = firstBlk; b <= lastBlk; ++b) {
                        if (b < skipReserveBlkEnd) {
                            continue;
                        }
                        if (!ctx.forceRescan && rec->EffectiveBlockEpoch(b) != 0ull) {
                            continue;
                        }
                        const UINT64 blkOff = static_cast<UINT64>(b) << kLargePageShift;
                        const UINT64 blkEnd = (std::min)(rec->effectiveSpan, blkOff + kTitlePageBytes);
                        if (blkEnd <= blkOff || blkOff > UINT64_MAX - rec->cpuBaseAddr) {
                            continue;
                        }
                        const size_t pFirst = static_cast<size_t>(blkOff >> kSmallPageShift);
                        const size_t pLast = static_cast<size_t>((blkEnd - 1ull) >> kSmallPageShift);
                        size_t maxResEndPage = 0u;
                        if (preTouchDemandZeroPages(pFirst, pLast, &maxResEndPage)) {
                            const UINT64 sStart = rec->cpuBaseAddr + blkOff;
                            const UINT64 sEnd = (blkEnd <= UINT64_MAX - rec->cpuBaseAddr)
                                ? (rec->cpuBaseAddr + blkEnd)
                                : UINT64_MAX;
                            try {
                                if (!touchSpans.empty() &&
                                    static_cast<uintptr_t>(sStart) <= touchSpans.back().end) {
                                    if (static_cast<uintptr_t>(sEnd) > touchSpans.back().end) {
                                        touchSpans.back().end = static_cast<uintptr_t>(sEnd);
                                    }
                                } else {
                                    touchSpans.push_back(pc_compat::ScarlettWriteWatchJournal::XmemPageRange{
                                        static_cast<uintptr_t>(sStart),
                                        static_cast<uintptr_t>(sEnd),
                                        static_cast<uintptr_t>(rec->xmemVadBase)});
                                }
                            } catch (...) {
                            }
                        }
                        if (maxResEndPage > pLast) {
                            const size_t resEndBlk = maxResEndPage >> 4u;
                            if (resEndBlk > b) {
                                skipReserveBlkEnd = (std::min)(lastBlk + 1u, resEndBlk);
                            }
                        }
                    }
                    if (!touchSpans.empty()) {
                        static_cast<void>(GetWriteWatchJournal().DrainXmemRangesToRadix(touchSpans));
                    }
                }
                UINT64 uploadedDirty = 0ull;
                UINT64 cleanPagesSkipped = 0ull;
                size_t cleanBumpMinBlk = SIZE_MAX;
                size_t cleanBumpMaxBlk = 0u;
                for (size_t b = firstBlk; b <= lastBlk; ++b) {
                    const UINT64 blkOff = static_cast<UINT64>(b) << kLargePageShift;
                    const UINT64 blkEnd = (std::min)(rec->effectiveSpan, blkOff + kTitlePageBytes);
                    if (blkEnd <= blkOff) {
                        continue;
                    }
                    const UINT64 blkLen = blkEnd - blkOff;
                    const size_t pFirst = static_cast<size_t>(blkOff >> kSmallPageShift);
                    const size_t pLast = static_cast<size_t>((blkEnd - 1ull) >> kSmallPageShift);
                    const UINT64 blkEp = rec->EffectiveBlockEpoch(b);
                    if (blkEp == 0ull || ctx.forceRescan) {
                        const UINT64 initBlkEp = QueryRangeRadixMax(
                            radix, rec->titleBaseAddr, rec->cpuBaseAddr, blkOff, blkLen);
                        bool blkReadFailed = false;
                        size_t maxReserveEndPage = 0u;
                        for (size_t p = pFirst; p <= pLast; ++p) {
                            size_t skipReserve = 0u;
                            scanInitial4kPage(p, blkReadFailed, &skipReserve);
                            if (skipReserve > 0u) {
                                const size_t resEnd = (skipReserve <= SIZE_MAX - p) ? (p + skipReserve) : SIZE_MAX;
                                if (resEnd > maxReserveEndPage) {
                                    maxReserveEndPage = resEnd;
                                }
                                p += (std::min)(skipReserve, pLast - p);
                            }
                        }
                        if (!blkReadFailed) {
                            const UINT64 targetEp = (std::max)(
                                initBlkEp,
                                (std::max)(haveQuiescentEp ? static_cast<UINT64>(quiescentPreEp) : 0ull, 1ull));
                            try { pendingBlocksToAdvance.push_back(PendingBlockEpochCommit{b, targetEp}); } catch (...) {}
                            // If a MEM_RESERVE hole spans across subsequent unlanded 64 KiB blocks,
                            // fast-forward past all fully-reserved blocks in ONE radix check instead of
                            // repeating SEH + ::VirtualQuery on every 64 KiB block across hundreds of MiB.
                            if (maxReserveEndPage > pLast && b < lastBlk) {
                                size_t holeEndBlk = b;
                                UINT64 holeSkippedPages = 0ull;
                                while (holeEndBlk < lastBlk) {
                                    const size_t nb = holeEndBlk + 1u;
                                    if (!ctx.forceRescan && rec->EffectiveBlockEpoch(nb) != 0ull) {
                                        break;
                                    }
                                    const UINT64 nbOff = static_cast<UINT64>(nb) << kLargePageShift;
                                    const UINT64 nbEnd = (std::min)(rec->effectiveSpan, nbOff + kTitlePageBytes);
                                    if (nbEnd <= nbOff) {
                                        break;
                                    }
                                    const size_t nbLastP = static_cast<size_t>((nbEnd - 1ull) >> kSmallPageShift);
                                    if (nbLastP > maxReserveEndPage) {
                                        break;
                                    }
                                    holeSkippedPages += static_cast<UINT64>(
                                        nbLastP - static_cast<size_t>(nbOff >> kSmallPageShift) + 1u);
                                    holeEndBlk = nb;
                                }
                                if (holeEndBlk > b) {
                                    const UINT64 holeStartOff = static_cast<UINT64>(b + 1u) << kLargePageShift;
                                    const UINT64 holeEndOff = (std::min)(
                                        rec->effectiveSpan, static_cast<UINT64>(holeEndBlk + 1u) << kLargePageShift);
                                    const UINT64 holeRadixEp = QueryRangeRadixMax(
                                        radix, rec->titleBaseAddr, rec->cpuBaseAddr,
                                        holeStartOff, holeEndOff - holeStartOff);
                                    const UINT64 holeTargetEp = (std::max)(
                                        holeRadixEp,
                                        (std::max)(haveQuiescentEp ? static_cast<UINT64>(quiescentPreEp) : 0ull, 1ull));
                                    for (size_t nb = b + 1u; nb <= holeEndBlk; ++nb) {
                                        try { pendingBlocksToAdvance.push_back(PendingBlockEpochCommit{nb, holeTargetEp}); } catch (...) {}
                                    }
                                    if (holeSkippedPages != 0ull) {
                                        g_stats.zeroPageSkips.fetch_add(holeSkippedPages, std::memory_order_relaxed);
                                        totalPagesInspected += holeSkippedPages;
                                    }
                                    b = holeEndBlk;
                                }
                            }
                        }
                    } else {
                        const UINT64 maxEp = QueryRangeRadixMax(
                            radix, rec->titleBaseAddr, rec->cpuBaseAddr, blkOff, blkLen);
                        if (maxEp <= blkEp) {
                            if (haveQuiescentEp && quiescentPreEp > blkEp) {
                                rec->blockSyncedEpoch[b] = quiescentPreEp;
                                if (b < cleanBumpMinBlk) cleanBumpMinBlk = b;
                                if (b > cleanBumpMaxBlk) cleanBumpMaxBlk = b;
                            }
                            cleanPagesSkipped += static_cast<UINT64>(pLast - pFirst + 1u);
                            continue;
                        }
                        UINT64 observedBlkMax = maxEp;
                        tls.wwDirtyPages.clear();
                        const auto collectBlkDirty = [&](UINT64 baseVa) noexcept {
                            if (baseVa < 0x10000ull || blkOff > UINT64_MAX - baseVa) {
                                return;
                            }
                            const UINT64 baseAligned = baseVa & ~(kSubPageBytes - 1ull);
                            const bool baseUnaligned = (baseVa != baseAligned);
                            radix.ForEachDirtyPageSince(
                                baseVa + blkOff, blkLen, blkEp,
                                [&](uint64_t dirtyPageVa, uint64_t pageEp) noexcept {
                                    if (pageEp > observedBlkMax) {
                                        observedBlkMax = pageEp;
                                    }
                                    if (dirtyPageVa >= baseAligned) {
                                        const size_t p = static_cast<size_t>((dirtyPageVa - baseAligned) >> kSmallPageShift);
                                        if (baseUnaligned && p > 0u && (p - 1u) >= pFirst && (p - 1u) <= pLast) {
                                            try { tls.wwDirtyPages.emplace_back(p - 1u, pageEp); } catch (...) {}
                                        }
                                        if (p >= pFirst && p <= pLast) {
                                            try { tls.wwDirtyPages.emplace_back(p, pageEp); } catch (...) {}
                                        }
                                    }
                                });
                        };
                        collectBlkDirty(rec->cpuBaseAddr);
                        if ((rec->titleBaseAddr & ~(kSubPageBytes - 1ull)) !=
                            (rec->cpuBaseAddr & ~(kSubPageBytes - 1ull))) {
                            collectBlkDirty(rec->titleBaseAddr);
                        }
                        if (tls.wwDirtyPages.size() > 1u) {
                            std::sort(
                                tls.wwDirtyPages.begin(), tls.wwDirtyPages.end(),
                                [](const std::pair<size_t, UINT64>& lhs, const std::pair<size_t, UINT64>& rhs) noexcept {
                                    return lhs.first < rhs.first;
                                });
                            tls.wwDirtyPages.erase(
                                std::unique(
                                    tls.wwDirtyPages.begin(), tls.wwDirtyPages.end(),
                                    [](const std::pair<size_t, UINT64>& lhs, const std::pair<size_t, UINT64>& rhs) noexcept {
                                        return lhs.first == rhs.first;
                                    }),
                                tls.wwDirtyPages.end());
                        }
                        bool blkReadFailed = false;
                        for (const auto& dp : tls.wwDirtyPages) {
                            if (uploadDirty4kPage(dp.first, /*clearGpuWritten=*/true, blkReadFailed)) {
                                ++uploadedDirty;
                            }
                        }
                        if (!blkReadFailed) {
                            const UINT64 targetEp = (std::max)(
                                blkEp,
                                (std::max)(observedBlkMax, haveQuiescentEp ? static_cast<UINT64>(quiescentPreEp) : 0ull));
                            try { pendingBlocksToAdvance.push_back(PendingBlockEpochCommit{b, targetEp}); } catch (...) {}
                        }
                    }
                }
                if (cleanBumpMinBlk <= cleanBumpMaxBlk) {
                    rec->RecomputeBlockMinChunks(
                        cleanBumpMinBlk >> BufferSyncRecord::kBlockChunkShift,
                        cleanBumpMaxBlk >> BufferSyncRecord::kBlockChunkShift);
                }
                if (cleanPagesSkipped != 0ull) {
                    g_stats.writeWatchSkips.fetch_add(cleanPagesSkipped, std::memory_order_relaxed);
                }
                if (uploadedDirty != 0ull) {
                    g_stats.writeWatchDirty.fetch_add(uploadedDirty, std::memory_order_relaxed);
                }
            }
        }
    }
    // -----------------------------------------------------------------------
    // Domain 2: Caller-owned Native VirtualAlloc(MEM_WRITE_WATCH)
    // -----------------------------------------------------------------------
    else if (rec->domain == SyncDomain::NativeWriteWatch && rec->nativeWwJournal != nullptr) {
        tls.nativeWwDirty.clear();
        uint64_t obsEpoch = initialNativeWwEpoch;
        if (rec->syncedEpoch == 0ull || ctx.forceRescan) {
            const size_t totalPages4k =
                static_cast<size_t>((rec->effectiveSpan + kSubPageBytes - 1ull) >> kSmallPageShift);
            const bool touchedDemandZero =
                (rec->cpuBaseAddr >= 0x10000ull && totalPages4k > 0u) &&
                preTouchDemandZeroPages(0u, totalPages4k - 1u);
            if (obsEpoch == 0ull || touchedDemandZero) {
                tls.nativeWwDirty.clear();
                static_cast<void>(rec->nativeWwJournal->QueryDirtySubPagesDetailed(
                    reinterpret_cast<const void*>(static_cast<uintptr_t>(rec->cpuBaseAddr)),
                    static_cast<size_t>(rec->effectiveSpan),
                    0ull,
                    tls.nativeWwDirty,
                    obsEpoch));
            }
            bool anyReadFailed = false;
            for (size_t p = 0u; p < totalPages4k; ++p) {
                scanInitial4kPage(p, anyReadFailed);
            }
            if (!anyReadFailed) {
                targetNativeWwEpoch = obsEpoch;
                targetSyncedEpoch = (std::max)(radix.CurrentEpoch(), 1ull);
                advanceWholeEpoch = true;
            }
        } else {
            const auto st = rec->nativeWwJournal->QueryDirtySubPagesDetailed(
                reinterpret_cast<const void*>(static_cast<uintptr_t>(rec->cpuBaseAddr)),
                static_cast<size_t>(rec->effectiveSpan),
                rec->nativeWwEpoch,
                tls.nativeWwDirty,
                obsEpoch);
            if (st == pc_compat::ScarlettWriteWatchJournal::QueryStatus::Ok) {
                if (tls.nativeWwDirty.empty()) {
                    rec->nativeWwEpoch = obsEpoch;
                    g_stats.writeWatchSkips.fetch_add(reqPage4kCount, std::memory_order_relaxed);
                    result.status = UmaBufferRefreshStatus::UpToDate;
                    return result;
                }
                UINT64 uploadedDirty = 0ull;
                bool anyReadFailed = false;
                for (const auto& dr : tls.nativeWwDirty) {
                    if (dr.sizeBytes == 0u || dr.offsetBytes >= rec->effectiveSpan) {
                        continue;
                    }
                    const UINT64 dEnd = (std::min)(rec->effectiveSpan, dr.offsetBytes + dr.sizeBytes);
                    const size_t pFirst = static_cast<size_t>(dr.offsetBytes >> kSmallPageShift);
                    const size_t pLast = static_cast<size_t>((dEnd - 1ull) >> kSmallPageShift);
                    for (size_t p = pFirst; p <= pLast; ++p) {
                        if (uploadDirty4kPage(p, /*clearGpuWritten=*/true, anyReadFailed)) {
                            ++uploadedDirty;
                        }
                    }
                }
                if (!anyReadFailed) {
                    targetNativeWwEpoch = obsEpoch;
                }
                if (uploadedDirty != 0ull) {
                    g_stats.writeWatchDirty.fetch_add(uploadedDirty, std::memory_order_relaxed);
                }
            } else {
                // Fallback to full scan if native WW unexpectedly failed.
                const size_t totalPages4k =
                    static_cast<size_t>((rec->effectiveSpan + kSubPageBytes - 1ull) >> kSmallPageShift);
                bool anyReadFailed = false;
                for (size_t p = 0u; p < totalPages4k; ++p) {
                    scanInitial4kPage(p, anyReadFailed);
                }
            }
        }
    }
    // -----------------------------------------------------------------------
    // Domain 3 & 4: StreamingPool (GpuOnly 0-cost skip + DualMapped RO) & SectionOrNoWw
    // -----------------------------------------------------------------------
    else {
        if (!EnsureRoBlocksAllocated(*rec)) {
            result.status = UmaBufferRefreshStatus::Error;
            return result;
        }
        auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
        // Enable RO-guard on projected SectionOrNoWw buffers as well (teardown/revocation
        // disarms armed pages cleanly, and DidGpuProtectionShrink detects external
        // ClearWrittenRange without forcing brute-force WC hashing of clean 174 MiB heaps).
        const bool roEnabled = roGuard.IsEnabled();
        const bool isStreaming = (rec->domain == SyncDomain::StreamingPool);
        ranRoDomain = true;
        preRoLoopFaultSeq = roGuard.CurrentFaultLogSeq();
        rec->roSummaryAllCleanArmed = false;
        rec->roSubSummaryValid = false;

        const UINT64 reqStartVa = rec->titleBaseAddr + reqBegin;
        const UINT64 reqEndVa = rec->titleBaseAddr + reqEnd;
        const UINT64 firstPageVa = reqStartVa & ~(kTitlePageBytes - 1ull);
        const UINT64 lastPageVa = (reqEndVa - 1ull) & ~(kTitlePageBytes - 1ull);
        const size_t firstBlk = (firstPageVa >= rec->roBasePage)
            ? static_cast<size_t>((firstPageVa - rec->roBasePage) >> kLargePageShift)
            : 0u;
        const size_t lastBlk = (lastPageVa >= rec->roBasePage)
            ? (std::min)(
                  static_cast<size_t>((lastPageVa - rec->roBasePage) >> kLargePageShift),
                  rec->roBlocks.size() - 1u)
            : 0u;
        roLoopFirstBlk = firstBlk;
        roLoopLastBlk = lastBlk;

        // Pre-query radix max once across the entire referenced span for non-streaming
        // buffers so clean blocks skip per-block radix tree traversals (even for partially
        // committed pools where rec->cpuBaseAddr == 0ull).
        bool haveSpanRadixMax = false;
        bool haveSpanTitleRadixMax = false;
        UINT64 spanRadixMax = 0ull;
        if (!isStreaming && firstBlk <= lastBlk) {
            const UINT64 spanStartPage = rec->roBasePage + (static_cast<UINT64>(firstBlk) << kLargePageShift);
            const UINT64 spanEndPage = rec->roBasePage + (static_cast<UINT64>(lastBlk + 1u) << kLargePageShift);
            if (rec->cpuBaseAddr >= 0x10000ull) {
                const UINT64 spanBufBegin = (spanStartPage > rec->titleBaseAddr)
                    ? (spanStartPage - rec->titleBaseAddr) : 0ull;
                const UINT64 spanBufEnd = (spanEndPage > rec->titleBaseAddr)
                    ? (std::min)(rec->effectiveSpan, spanEndPage - rec->titleBaseAddr) : 0ull;
                if (spanBufEnd > spanBufBegin) {
                    spanRadixMax = QueryRangeRadixMax(
                        radix, rec->titleBaseAddr, rec->cpuBaseAddr, spanBufBegin, spanBufEnd - spanBufBegin);
                    haveSpanRadixMax = true;
                }
            } else if (spanEndPage > spanStartPage && spanStartPage >= 0x10000ull) {
                spanRadixMax = radix.RangeMaxEpoch(spanStartPage, spanEndPage - spanStartPage);
                haveSpanTitleRadixMax = true;
            }
        }

        // Batched contiguous VirtualProtect(PAGE_READONLY) scratch: up to 128 pages (8 MiB)
        // armed per single syscall so large static/GPU-written buffers never starve RO-arming.
        constexpr size_t kRoBatchMax = pc_compat::ScarlettReadOnlyPageGuard::kMaxBatchArmPages;
        size_t batchArmedBegin = 0u;
        size_t batchArmedEnd = 0u;
        std::array<RoBlockState, kRoBatchMax> batchArmedStates{};
        std::array<pc_compat::ScarlettReadOnlyPageGuard::XmemMappedPageGuardProof, kRoBatchMax> batchProofs{};

        // Adaptive RO-guard stability policy on the submit-deferred production path:
        // - Any block that previously faulted or was disarmed by readback must survive
        //   exponentially increasing clean passes (2, 4, 8) before re-arming, balancing
        //   VirtualProtect avoidance on hot buffers against over-hashing cold-after-fault blocks.
        // - Small (<= 256 KiB) virgin CPU buffers require 1 clean pass.
        // - Large (> 256 KiB) virgin static & GPU-written buffers arm immediately in 8 MiB runs.
        const bool isGpuWholeProtected = (gpuWhole && respectGpuWritten && !ctx.forceRescan);
        const bool isDeferredSubmit = (ioRoArmBudget != nullptr || ctx.deferGpuCopyToPrologue);
        const auto requiredCleanStreakForBlock = [&](const RoBlockState& blk) noexcept -> uint8_t {
            if (!isDeferredSubmit) {
                return 0u;
            }
            if (blk.faultBackoff > 0u) {
                const uint32_t shift = (std::min<uint32_t>)(static_cast<uint32_t>(blk.faultBackoff - 1u), 2u);
                return static_cast<uint8_t>(2u << shift);
            }
            if (rec->roBlocks.size() <= 4u && !isGpuWholeProtected) {
                return 1u;
            }
            return 0u;
        };

        // O(1) armed-subset fast skip for mixed hot/cold SectionOrNoWw buffers:
        // when all armed blocks are verified clean via fault log + radix epoch, jump
        // directly to ONLY the hot blocks in rec->roUnarmedBlocks within [firstBlk..lastBlk].
        UINT64 localRoCleanSkips = 0ull;
        size_t subsetHotBegin = 0u;
        size_t subsetHotEnd = 0u;
        if (!isStreaming && !ctx.forceRescan && !projectedGpuProtectionShrank &&
            rec->roArmedSubsetValid &&
            rec->radixLeavesPreAllocated && rec->roArmedSubsetMinEpoch > 0ull &&
            !rec->roUnarmedBlocks.empty() && firstBlk <= lastBlk &&
            (haveSpanRadixMax || haveSpanTitleRadixMax)) {
            const uint64_t prevSubSeq = rec->roArmedSubsetFaultSeq.load(std::memory_order_relaxed);
            uint64_t obsSubSeq = prevSubSeq;
            const bool noArmedFault = (rec->roArmedSubsetFirstPage == 0ull) ||
                !roGuard.HasFaultOverlapRangesSince(
                    prevSubSeq,
                    rec->roArmedSubsetFirstPage, rec->roArmedSubsetLastPage,
                    rec->roArmedSubsetPeerFirstPage, rec->roArmedSubsetPeerLastPage,
                    &obsSubSeq);
            if (noArmedFault) {
                UINT64 subsetRadixMax = spanRadixMax;
                subsetRadixMax = AugmentRadixMaxWithRoSummaryEpochs(
                    radix, subsetRadixMax, rec->roArmedSubsetMinEpoch,
                    rec->roArmedSubsetCanonFirstPage, rec->roArmedSubsetCanonLastPage,
                    rec->roArmedSubsetAliasFirstPage, rec->roArmedSubsetAliasLastPage,
                    rec->roArmedSubsetPeerFirstPage, rec->roArmedSubsetPeerLastPage);
                if (subsetRadixMax <= rec->roArmedSubsetMinEpoch) {
                    if (obsSubSeq > prevSubSeq) {
                        rec->roArmedSubsetFaultSeq.store(obsSubSeq, std::memory_order_release);
                    }
                    const auto itBeg = std::lower_bound(
                        rec->roUnarmedBlocks.begin(), rec->roUnarmedBlocks.end(),
                        static_cast<uint32_t>(firstBlk));
                    const auto itEnd = std::upper_bound(
                        itBeg, rec->roUnarmedBlocks.end(),
                        static_cast<uint32_t>(lastBlk));
                    subsetHotBegin = static_cast<size_t>(itBeg - rec->roUnarmedBlocks.begin());
                    subsetHotEnd = static_cast<size_t>(itEnd - rec->roUnarmedBlocks.begin());
                    const size_t rangeBlockCount = lastBlk - firstBlk + 1u;
                    const size_t hotCount = subsetHotEnd - subsetHotBegin;
                    if (rangeBlockCount > hotCount) {
                        localRoCleanSkips += static_cast<UINT64>(rangeBlockCount - hotCount);
                    }
                    usedArmedSubsetSkip = true;
                }
            }
        }
        if (!usedArmedSubsetSkip) {
            rec->roArmedSubsetValid = false;
            rec->roUnarmedBlocks.clear();
        }

        const size_t iterCount = usedArmedSubsetSkip
            ? (subsetHotEnd - subsetHotBegin)
            : (firstBlk <= lastBlk ? (lastBlk - firstBlk + 1u) : 0u);
        for (size_t iterIdx = 0u; iterIdx < iterCount; ++iterIdx) {
            const size_t b = usedArmedSubsetSkip
                ? static_cast<size_t>(rec->roUnarmedBlocks[subsetHotBegin + iterIdx])
                : (firstBlk + iterIdx);
            const UINT64 titlePage = rec->roBasePage + (static_cast<UINT64>(b) << kLargePageShift);
            auto& roBlk = rec->roBlocks[b];
            UINT64 canonPage = titlePage;
            UINT64 cpuAliasPage = 0ull;
            if (!isStreaming && roBlk.armed == 1u && roBlk.primaryPage >= 0x10000ull) {
                // Already-armed non-streaming block: reuse stored armed primary/peer pages
                // directly instead of calling TranslateScarlettUmaAlias (XMem query) per block.
                canonPage = titlePage;
                cpuAliasPage = roBlk.primaryPage;
            } else {
                ResolveBlockAliasPages(*rec, isStreaming, titlePage, canonPage, cpuAliasPage);
            }

            const UINT64 blkBufBegin = (titlePage > rec->titleBaseAddr)
                ? (titlePage - rec->titleBaseAddr)
                : 0ull;
            const UINT64 blkEndVa = (titlePage <= UINT64_MAX - kTitlePageBytes)
                ? (titlePage + kTitlePageBytes)
                : UINT64_MAX;
            const UINT64 blkBufEnd = (blkEndVa > rec->titleBaseAddr)
                ? (std::min)(rec->effectiveSpan, blkEndVa - rec->titleBaseAddr)
                : 0ull;
            if (blkBufEnd <= blkBufBegin) {
                continue;
            }

            const UINT64 blkSynced = GetBlockSyncedEpoch(*rec, b);
            const bool spanDirectClean =
                (blkSynced > 0ull && spanRadixMax <= blkSynced) &&
                (haveSpanRadixMax ||
                 (haveSpanTitleRadixMax && !isStreaming && canonPage == titlePage &&
                  (cpuAliasPage == 0ull || cpuAliasPage == titlePage) &&
                  (roBlk.armed != 1u || roBlk.peerPage == 0ull)));
            UINT64 blkRadixMax = spanDirectClean
                ? spanRadixMax
                : QueryBlockRadixMax(radix, titlePage, canonPage, cpuAliasPage);
            if (!spanDirectClean && !isStreaming && roBlk.armed == 1u &&
                roBlk.peerPage >= 0x10000ull && roBlk.peerPage != titlePage &&
                roBlk.peerPage != canonPage && roBlk.peerPage != cpuAliasPage) {
                const UINT64 peerEp = radix.RangeMaxEpoch(roBlk.peerPage, kTitlePageBytes);
                if (peerEp > blkRadixMax) {
                    blkRadixMax = peerEp;
                }
            }

            // GpuOnly 0-cost skip (woken up ONLY by DirectStorage MarkDirectStorageDirtyRange).
            if (isStreaming) {
                const auto streamInfo = pc_compat::QueryStreamingPageInfo(titlePage);
                if (streamInfo.kind == pc_compat::StreamingPageKind::Unmapped) {
                    roBlk.armed = 0u;
                    anyRoUnarmedInLoop = true;
                    continue;
                }
                if (streamInfo.kind == pc_compat::StreamingPageKind::GpuOnly) {
                    roBlk.armed = 2u;
                    roBlk.primaryPage = 0ull;
                    roBlk.peerPage = 0ull;
                    if (blkSynced > 0ull && blkRadixMax <= blkSynced && !ctx.forceRescan) {
                        g_stats.gpuOnlySkips.fetch_add(1ull, std::memory_order_relaxed);
                        continue;
                    }
                    // Initial landing or DirectStorage write to this GpuOnly page:
                    // upload and advance block epoch only if all 4 KiB page reads succeeded.
                    const size_t pFirst = static_cast<size_t>(blkBufBegin >> kSmallPageShift);
                    const size_t pLast = static_cast<size_t>((blkBufEnd - 1ull) >> kSmallPageShift);
                    bool gpuOnlyReadFailed = false;
                    for (size_t p = pFirst; p <= pLast; ++p) {
                        if (blkSynced == 0ull) {
                            scanInitial4kPage(p, gpuOnlyReadFailed);
                        } else {
                            static_cast<void>(uploadDirty4kPage(p, /*clearGpuWritten=*/true, gpuOnlyReadFailed));
                        }
                    }
                    if (!gpuOnlyReadFailed) {
                        try {
                            pendingBlocksToAdvance.push_back(
                                PendingBlockEpochCommit{b, (std::max)(blkRadixMax, 1ull)});
                        } catch (...) {
                        }
                    } else {
                        anyRoReadFailed = true;
                    }
                    continue;
                }
            }

            bool armedBeforeRead = false;
            bool wasAlreadyArmedBeforeBlock = false;
            bool roFaultedThisBlock = false;
            bool disarmedThisSubmit = false;
            RoBlockState candidateRo{};
            if (roBlk.armed == 1u && !ctx.forceRescan) {
                const bool needsXmemReval =
                    (roBlk.physicalId != 0ull && curXmemGen != 0ull &&
                     roBlk.observedGlobalMapGen < curXmemGen);
                const bool batchableAlias =
                    (roBlk.aliasCount == 1u && roBlk.peerPage == 0ull) ||
                    (roBlk.aliasCount == 2u && roBlk.peerPage >= 0x10000ull);
                if (needsXmemReval && batchableAlias && roBlk.aliasSetHash != 0ull) {
                    const UINT64 revalStart = profEnabled ? UmaQpcNow() : 0ull;
                    static_cast<void>(RevalidateRoBlocksBatch(
                        rec->roBlocks, b, (std::min)(lastBlk + 1u, b + kRoBatchMax),
                        roGuard, curXmemGen, /*stopOnNonClean=*/false));
                    if (profEnabled) {
                        g_stats.profRoRevalTicks.fetch_add(UmaQpcNow() - revalStart, std::memory_order_relaxed);
                    }
                }
                const bool stillNeedsReval =
                    (roBlk.physicalId != 0ull && curXmemGen != 0ull &&
                     roBlk.observedGlobalMapGen < curXmemGen);
                const UINT64 singleRevalStart = (profEnabled && stillNeedsReval) ? UmaQpcNow() : 0ull;
                const bool roClean = IsRoBlockStillClean(roBlk, roGuard, curXmemGen);
                if (profEnabled && stillNeedsReval) {
                    g_stats.profRoRevalTicks.fetch_add(UmaQpcNow() - singleRevalStart, std::memory_order_relaxed);
                }
                const bool radixClean = (blkSynced > 0ull && blkRadixMax <= blkSynced);
                if (roClean && radixClean && !projectedGpuProtectionShrank) {
                    ++localRoCleanSkips;
                    continue;
                }
                if (roClean) {
                    // Page is still PAGE_READONLY; keep guard armed without redundant VirtualProtect
                    // and re-verify sub-page hashes + advance block epoch cleanly.
                    armedBeforeRead = true;
                    wasAlreadyArmedBeforeBlock = true;
                    candidateRo = roBlk;
                } else {
                    // Only a real CPU write VEH fault since this block was armed proves
                    // CPU wrote to this 64 KiB page. Sibling readback DisarmRange() or
                    // XMem remaps must NEVER spoof a CPU reclaim event over GPU-written
                    // buffers (e.g. indirect-arg / count / hair VB buffers) sharing the page.
                    const auto primarySt = (roBlk.primaryPage >= 0x10000ull)
                        ? roGuard.QueryPageState(roBlk.primaryPage)
                        : pc_compat::ScarlettReadOnlyPageGuard::PageGuardState{};
                    const auto peerSt = (roBlk.peerPage >= 0x10000ull)
                        ? roGuard.QueryPageState(roBlk.peerPage)
                        : pc_compat::ScarlettReadOnlyPageGuard::PageGuardState{};
                    roFaultedThisBlock =
                        (primarySt.lastVehFaultEpoch > roBlk.roEpoch) ||
                        (peerSt.lastVehFaultEpoch > roBlk.roEpoch);
                    disarmedThisSubmit = true;
                    roBlk.armed = 0u;
                    roBlk.cleanHashStreak = 0u;
                    if (roFaultedThisBlock && roBlk.faultBackoff < 8u) {
                        ++roBlk.faultBackoff;
                    }
                    // Non-VEH disarms (sibling GPU readback or XMem remap) keep
                    // faultBackoff unchanged so GPU-written blocks re-arm immediately
                    // on this submit (hitting O(1) roClean on the next submit), while
                    // disarmedThisSubmit forces one baseline-hash-diff check for this
                    // disarm window so CPU writes while disarmed are never missed.
                }
            } else if (roBlk.armed == 2u) {
                // Transitioned from GpuOnly to CPU-writable: clear sentinel before arming.
                roBlk.armed = 0u;
                roBlk.cleanHashStreak = 0u;
            }

            const bool radixWakeupThisBlock = (blkSynced > 0ull && blkRadixMax > blkSynced);
            const bool blockHasCpuReclaimEvent = roFaultedThisBlock || radixWakeupThisBlock;
            const bool maySkipGpuWholeReadHash =
                isGpuWholeProtected && !blockHasCpuReclaimEvent && !disarmedThisSubmit &&
                (wasAlreadyArmedBeforeBlock || (roEnabled && !ctx.forceRescan && roBlk.faultBackoff == 0u));

            if (!maySkipGpuWholeReadHash && !EnsureSubPageHashesAllocated(*rec)) {
                g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
                result.status = UmaBufferRefreshStatus::Error;
                return result;
            }

            // Linearizable RO-Guard arming (batched contiguous VirtualProtect for runs >= 2
            // non-streaming blocks, single-page fallback otherwise):
            const uint8_t reqStreak = requiredCleanStreakForBlock(roBlk);
            const bool roStabilityReady = (roBlk.cleanHashStreak >= reqStreak);
            const bool roBudgetAllows = (!ioRoArmBudget ||
                (roBlk.faultBackoff == 0u ? (*ioRoArmBudget > 0u) : (*ioRoArmBudget > 12u)));
            if (!armedBeforeRead && roEnabled && !ctx.forceRescan && roStabilityReady) {
                if (b >= batchArmedBegin && b < batchArmedEnd) {
                    const auto& preArmed = batchArmedStates[b - batchArmedBegin];
                    if (preArmed.armed == 1u) {
                        armedBeforeRead = true;
                        candidateRo = preArmed;
                    }
                } else if (roBudgetAllows) {
                    UINT64 armPage = titlePage;
                    UINT64 streamPeer = 0ull;
                    uint32_t streamPfn = pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
                    if (isStreaming) {
                        uint64_t poolA = 0ull;
                        uint64_t poolB = 0ull;
                        if (pc_compat::ResolveStreamingPoolPeerPages(titlePage, poolA, poolB)) {
                            armPage = poolA;
                            streamPeer = (poolB != poolA) ? poolB : 0ull;
                        }
                        const auto si = pc_compat::QueryStreamingPageInfo(titlePage);
                        streamPfn = si.pfnSlot;
                    } else if (cpuAliasPage >= 0x10000ull) {
                        armPage = cpuAliasPage;
                    }

                    const auto headPgState = roGuard.QueryPageState(armPage);
                    const bool headCanTryArm =
                        !headPgState.faultCooldownActive &&
                        (!headPgState.backedOff || headPgState.backoffCooldownElapsed);
                    if (headCanTryArm) {
                        const UINT64 armStartTicks = profEnabled ? UmaQpcNow() : 0ull;
                        bool batchHandled = false;
                        if (!isStreaming && b < lastBlk) {
                            const size_t maxLookahead = (std::min)(lastBlk - b + 1u, kRoBatchMax);
                            size_t contigRun = 1u;
                            for (size_t k = 1u; k < maxLookahead; ++k) {
                                const auto& nextBlk = rec->roBlocks[b + k];
                                if (nextBlk.armed != 0u ||
                                    nextBlk.cleanHashStreak < requiredCleanStreakForBlock(nextBlk)) {
                                    break;
                                }
                                const UINT64 nextTitle = rec->roBasePage + (static_cast<UINT64>(b + k) << kLargePageShift);
                                UINT64 nextCanon = nextTitle;
                                UINT64 nextAliasPage = 0ull;
                                ResolveBlockAliasPages(*rec, false, nextTitle, nextCanon, nextAliasPage);
                                const UINT64 nextArmPage = (nextAliasPage >= 0x10000ull) ? nextAliasPage : nextTitle;
                                if (nextArmPage != armPage + (static_cast<UINT64>(k) << kLargePageShift)) {
                                    break;
                                }
                                ++contigRun;
                            }
                            if (contigRun >= 2u) {
                                uint64_t batchEpoch = 0ull;
                                bool sawPrivateMem = false;
                                size_t skipUnarmablePages = 0u;
                                size_t armedRun = roGuard.TryArmContiguousXmemSingleAliasRun(
                                    armPage, contigRun,
                                    std::span<pc_compat::ScarlettReadOnlyPageGuard::XmemMappedPageGuardProof>(
                                        batchProofs.data(), contigRun),
                                    batchEpoch, &sawPrivateMem, &skipUnarmablePages);
                                if (armedRun >= 2u) {
                                    if (ioRoArmBudget && *ioRoArmBudget > 0u) {
                                        --(*ioRoArmBudget);
                                    }
                                    g_stats.profRoArmCalls.fetch_add(1ull, std::memory_order_relaxed);
                                    batchArmedBegin = b;
                                    batchArmedEnd = b + armedRun;
                                    for (size_t k = 0u; k < armedRun; ++k) {
                                        RoBlockState st{};
                                        const auto& xp = batchProofs[k];
                                        if (xp.primaryPage >= 0x10000ull) {
                                            st.primaryPage = xp.primaryPage;
                                            st.peerPage = xp.peerPage;
                                            st.aliasSetHash = xp.aliasSetHash;
                                            st.physicalId = xp.physicalId;
                                            st.sectionMapEpoch = xp.sectionMapEpoch;
                                            st.observedGlobalMapGen = xp.observedGlobalMapGen;
                                            st.roEpoch = batchEpoch;
                                            st.pfnSlot = xp.pfnSlot;
                                            st.aliasCount = static_cast<uint8_t>(xp.writableAliasCount);
                                            st.armed = 1u;
                                            const uint8_t prevBackoff = rec->roBlocks[b + k].faultBackoff;
                                            st.cleanHashStreak = (std::max<uint8_t>)(rec->roBlocks[b + k].cleanHashStreak, 1u);
                                            st.faultBackoff = (prevBackoff > 1u && st.cleanHashStreak >= 8u)
                                                ? static_cast<uint8_t>(prevBackoff - 1u)
                                                : prevBackoff;
                                        }
                                        batchArmedStates[k] = st;
                                    }
                                    if (batchArmedStates[0].armed == 1u) {
                                        armedBeforeRead = true;
                                        candidateRo = batchArmedStates[0];
                                    }
                                    batchHandled = true;
                                } else if (skipUnarmablePages > 0u) {
                                    // Contiguous uncommitted SEC_RESERVE / >2-alias / non-writable run:
                                    // back off all skipped blocks in O(1) without repeating single-page
                                    // VirtualQuery + XMem lock probes on every block of every submit
                                    // and without burning VirtualProtect budget for cold SectionOrNoWw blocks.
                                    g_stats.profRoArmFails.fetch_add(1ull, std::memory_order_relaxed);
                                    const size_t skipCount = (std::min)(skipUnarmablePages, lastBlk - b + 1u);
                                    for (size_t k = 0u; k < skipCount; ++k) {
                                        auto& sb = rec->roBlocks[b + k];
                                        sb.cleanHashStreak = 0u;
                                        if (sb.faultBackoff < 5u) {
                                            ++sb.faultBackoff;
                                        }
                                    }
                                    batchHandled = true;
                                } else if (sawPrivateMem) {
                                    uint64_t privAllocBase = 0ull;
                                    armedRun = roGuard.TryArmContiguousPrivateRun(
                                        armPage, contigRun, privAllocBase, batchEpoch);
                                    if (armedRun >= 2u && privAllocBase != 0ull) {
                                        if (ioRoArmBudget && *ioRoArmBudget > 0u) {
                                            --(*ioRoArmBudget);
                                        }
                                        g_stats.profRoArmCalls.fetch_add(1ull, std::memory_order_relaxed);
                                        batchArmedBegin = b;
                                        batchArmedEnd = b + armedRun;
                                        for (size_t k = 0u; k < armedRun; ++k) {
                                            RoBlockState st{};
                                            st.primaryPage = armPage + (static_cast<UINT64>(k) << kLargePageShift);
                                            st.peerPage = 0ull;
                                            st.roEpoch = batchEpoch;
                                            st.pfnSlot = pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
                                            st.armed = 1u;
                                            const uint8_t prevBackoff = rec->roBlocks[b + k].faultBackoff;
                                            st.cleanHashStreak = (std::max<uint8_t>)(rec->roBlocks[b + k].cleanHashStreak, 1u);
                                            st.faultBackoff = (prevBackoff > 1u && st.cleanHashStreak >= 8u)
                                                ? static_cast<uint8_t>(prevBackoff - 1u)
                                                : prevBackoff;
                                            batchArmedStates[k] = st;
                                        }
                                        armedBeforeRead = true;
                                        candidateRo = batchArmedStates[0];
                                        batchHandled = true;
                                    }
                                }
                            }
                        }

                        if (!batchHandled) {
                            if (ioRoArmBudget && *ioRoArmBudget > 0u) {
                                --(*ioRoArmBudget);
                            }
                            pc_compat::ScarlettReadOnlyPageGuard::XmemMappedPageGuardProof xProof{};
                            uint64_t armedEp = 0ull;
                            pc_compat::ScarlettReadOnlyPageGuard::XmemArmStatus xStatus =
                                pc_compat::ScarlettReadOnlyPageGuard::XmemArmStatus::Failed;
                            if (roGuard.TryArmXmemMappedPage(armPage, xProof, armedEp, &xStatus)) {
                                armedBeforeRead = true;
                                candidateRo.primaryPage = xProof.primaryPage;
                                candidateRo.peerPage = xProof.peerPage;
                                candidateRo.aliasSetHash = xProof.aliasSetHash;
                                candidateRo.physicalId = xProof.physicalId;
                                candidateRo.sectionMapEpoch = xProof.sectionMapEpoch;
                                candidateRo.observedGlobalMapGen = xProof.observedGlobalMapGen;
                                candidateRo.roEpoch = armedEp;
                                candidateRo.pfnSlot = xProof.pfnSlot;
                                candidateRo.aliasCount = static_cast<uint8_t>(xProof.writableAliasCount);
                                candidateRo.armed = 1u;
                                candidateRo.cleanHashStreak = (std::max<uint8_t>)(roBlk.cleanHashStreak, 1u);
                                candidateRo.faultBackoff = (roBlk.faultBackoff > 1u && candidateRo.cleanHashStreak >= 8u)
                                    ? static_cast<uint8_t>(roBlk.faultBackoff - 1u)
                                    : roBlk.faultBackoff;
                                g_stats.profRoArmCalls.fetch_add(1ull, std::memory_order_relaxed);
                            } else if (xStatus == pc_compat::ScarlettReadOnlyPageGuard::XmemArmStatus::NotXmemMapped) {
                                const uint64_t privBase =
                                    pc_compat::ScarlettReadOnlyPageGuard::QueryPrivateWritableAllocationBase(armPage);
                                if ((isStreaming || privBase != 0ull) &&
                                    roGuard.TryArmPage(armPage, streamPeer, streamPfn, armedEp)) {
                                    armedBeforeRead = true;
                                    candidateRo.primaryPage = armPage;
                                    candidateRo.peerPage = streamPeer;
                                    candidateRo.roEpoch = armedEp;
                                    candidateRo.pfnSlot = streamPfn;
                                    candidateRo.armed = 1u;
                                    candidateRo.cleanHashStreak = (std::max<uint8_t>)(roBlk.cleanHashStreak, 1u);
                                    candidateRo.faultBackoff = (roBlk.faultBackoff > 1u && candidateRo.cleanHashStreak >= 8u)
                                        ? static_cast<uint8_t>(roBlk.faultBackoff - 1u)
                                        : roBlk.faultBackoff;
                                    g_stats.profRoArmCalls.fetch_add(1ull, std::memory_order_relaxed);
                                }
                            }
                            if (!armedBeforeRead) {
                                g_stats.profRoArmFails.fetch_add(1ull, std::memory_order_relaxed);
                                roBlk.cleanHashStreak = 0u;
                                if (roBlk.faultBackoff < 5u) {
                                    ++roBlk.faultBackoff;
                                }
                            }
                        }
                        if (profEnabled) {
                            g_stats.profRoArmTicks.fetch_add(UmaQpcNow() - armStartTicks, std::memory_order_relaxed);
                        }
                    }
                }
            }

            // Sample post-arm radix watermark BEFORE reading bytes so any subsequent
            // DirectStorage write receives a strictly newer epoch.
            const UINT64 postArmRadixEpoch = (std::max)(
                (spanDirectClean && !armedBeforeRead)
                    ? spanRadixMax
                    : QueryBlockRadixMax(radix, titlePage, canonPage, cpuAliasPage),
                1ull);

            // When RO-guard was NOT continuously armed across the interval since the prior
            // sync (e.g. block entered fault backoff/cooldown or remained unarmed), VEH could
            // not fire on CPU writes. Never trust !roFaultedThisBlock to skip GPU-written
            // pages; fall back to baseline-hash-diff reclaim so genuine CPU writes while
            // RO-guard is disarmed are never silently dropped.
            const bool roUnarmedWindow =
                !wasAlreadyArmedBeforeBlock &&
                (disarmedThisSubmit || roBlk.faultBackoff > 0u || !armedBeforeRead);
            const bool skipGpuWholeReadHash =
                isGpuWholeProtected && !blockHasCpuReclaimEvent && !roUnarmedWindow;
            if (!skipGpuWholeReadHash && !EnsureSubPageHashesAllocated(*rec)) {
                g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
                result.status = UmaBufferRefreshStatus::Error;
                return result;
            }

            // Whole-buffer GPU-written fast skip with ZERO CPU reads & ZERO CPU hashes:
            // GPU owns all bytes of this block and no CPU VEH fault / DirectStorage write
            // occurred while RO-guard remained continuously armed (or newly armed virgin).
            if (skipGpuWholeReadHash) {
                const UINT64 blkPages4k =
                    ((blkBufEnd - 1ull) >> kSmallPageShift) - (blkBufBegin >> kSmallPageShift) + 1ull;
                totalPagesInspected += blkPages4k;
                gpuSkippedPages += blkPages4k;
                // Before arming RO-guard for the first time on <= 4 MiB GPU-written buffers
                // (indirect args, count buffers, hair VBs, frame scratch), seed baseline CPU
                // sub-page hashes WITHOUT uploading so a subsequent real CPU VEH write on a
                // sibling buffer sharing the same 64 KiB page never mistakes pre-existing
                // non-zero CPU template bytes for a CPU reclaim write.
                if (armedBeforeRead && !wasAlreadyArmedBeforeBlock &&
                    rec->effectiveSpan <= kWholeBufferSyncCapBytes &&
                    EnsureSubPageHashesAllocated(*rec)) {
                    const size_t seedFirst = static_cast<size_t>(blkBufBegin >> kSmallPageShift);
                    const size_t seedLast = static_cast<size_t>((blkBufEnd - 1ull) >> kSmallPageShift);
                    bool anyMissingSeed = false;
                    for (size_t p = seedFirst; p <= seedLast; ++p) {
                        if (!rec->HasSubPageHash(p)) {
                            anyMissingSeed = true;
                            break;
                        }
                    }
                    if (anyMissingSeed) {
                        const UINT64 seedStartOff = static_cast<UINT64>(seedFirst) << kSmallPageShift;
                        const bool useFastWbSeed = !rec->cpuPagesWriteCombined;
                        pc_compat::uma_upload::UmaRangeProbeResult seedProbe = ProbeBlockCpuRange(
                            *rec, isStreaming, titlePage, cpuAliasPage, seedFirst, seedLast);
                        for (size_t p = seedFirst; p <= seedLast; ++p) {
                            if (rec->HasSubPageHash(p)) {
                                continue;
                            }
                            const UINT64 pageOff = static_cast<UINT64>(p) << kSmallPageShift;
                            const UINT64 pageLen = (std::min)(kSubPageBytes, rec->effectiveSpan - pageOff);
                            UINT64 seedHash = 0ull;
                            bool seedNonZero = false;
                            bool seeded = false;
                            if (seedProbe.readable && seedProbe.cpuVa >= 0x10000ull) {
                                seeded = HashAndProbeCpuUmaRangeGuarded(
                                    seedProbe.cpuVa + (pageOff - seedStartOff),
                                    static_cast<size_t>(pageLen), seedHash, seedNonZero, useFastWbSeed);
                            }
                            if (!seeded &&
                                ReadTitleUmaRange(
                                    rec->titleBaseAddr + pageOff, tls.pageReadBuf.data(),
                                    static_cast<size_t>(pageLen))) {
                                seedHash = HashAndProbePageForDomain(
                                    tls.pageReadBuf.data(), static_cast<size_t>(pageLen), seedNonZero, useFastWbSeed);
                                seeded = true;
                            }
                            if (seeded) {
                                try {
                                    pendingSubHashes.push_back(PendingSubHashCommit{p, seedHash});
                                } catch (...) {
                                }
                            }
                        }
                    }
                }
                if (armedBeforeRead &&
                    roGuard.IsPageStillClean(candidateRo.primaryPage, candidateRo.pfnSlot, candidateRo.roEpoch) &&
                    (candidateRo.peerPage == 0ull ||
                     roGuard.IsPageStillClean(candidateRo.peerPage, candidateRo.pfnSlot, candidateRo.roEpoch))) {
                    try {
                        pendingRoBlocks.push_back(PendingRoCommit{b, candidateRo, postArmRadixEpoch});
                    } catch (...) {
                    }
                } else {
                    anyRoUnarmedInLoop = true;
                    try {
                        pendingBlocksToAdvance.push_back(PendingBlockEpochCommit{b, postArmRadixEpoch});
                    } catch (...) {
                    }
                    if (!armedBeforeRead && roBlk.faultBackoff > 0u && roBlk.cleanHashStreak < 32u) {
                        ++roBlk.cleanHashStreak;
                    }
                }
                continue;
            }

            const bool scanWholeBlock = armedBeforeRead || radixWakeupThisBlock;
            const UINT64 scanBegin = scanWholeBlock ? blkBufBegin : (std::max)(blkBufBegin, reqBegin);
            const UINT64 scanEnd = scanWholeBlock ? blkBufEnd : (std::min)(blkBufEnd, reqEnd);
            if (scanEnd <= scanBegin) {
                continue;
            }
            const size_t pFirst = static_cast<size_t>(scanBegin >> kSmallPageShift);
            const size_t pLast = static_cast<size_t>((scanEnd - 1ull) >> kSmallPageShift);
            const UINT64 hashStart = profEnabled ? UmaQpcNow() : 0ull;
            bool blockHadHashChange = false;
            bool blockReadFailed = false;
            size_t blockPagesHashed = 0u;
            const bool isRealVehRoFault = roFaultedThisBlock;
            // Single 64 KiB block probe instead of up to 16 per-4 KiB XMem/VirtualQuery
            // probes, paired with zero-copy direct streaming CRC32C on already-hashed
            // pages (copying into tls.pageReadBuf ONLY when a page's hash actually changed).
            const UINT64 scanSpanStartOff = static_cast<UINT64>(pFirst) << kSmallPageShift;
            const bool useFastWbHash = !rec->cpuPagesWriteCombined;
            pc_compat::uma_upload::UmaRangeProbeResult blockProbe = ProbeBlockCpuRange(
                *rec, isStreaming, titlePage, cpuAliasPage, pFirst, pLast);
            UINT64 localHashSkips = 0ull;
            UINT64 localHashHotSub = 0ull;
            UINT64 localHashNonStream = 0ull;
            UINT64 localHashStream = 0ull;
            UINT64 localZeroSkips = 0ull;
            const size_t blkPageCount = (pLast - pFirst) + 1u;
            bool handledWholeBlockFast = false;
            if (blockProbe.readable && blockProbe.cpuVa >= 0x10000ull &&
                !ctx.forceRescan && !respectGpuWritten && !radixWakeupThisBlock &&
                blkPageCount <= 16u) {
                bool allHaveHash = true;
                for (size_t p = pFirst; p <= pLast; ++p) {
                    if (!rec->HasSubPageHash(p)) {
                        allHaveHash = false;
                        break;
                    }
                }
                if (allHaveHash) {
                    const UINT64 lastPageOff = static_cast<UINT64>(pLast) << kSmallPageShift;
                    const UINT64 lastPageLen = (std::min)(kSubPageBytes, rec->effectiveSpan - lastPageOff);
                    UINT64 blkHashes[16]{};
                    bool blkAllZero[16]{};
                    // The direct physical span generation is captured before the full hash and re-verified after it:
                    // when the generation is stable, the same hash pass has already proven the all-zero page, so the copy and re-hash full scan can be omitted; when it changes or is unavailable,
                    // keep the original per-page copy scan semantics.
                    const UINT64 directSpanGenBefore = QueryXMemMappingGenerationFast();
                    if (HashAndProbeBlockPagesGuarded(
                            blockProbe.cpuVa, blkPageCount, lastPageLen,
                            useFastWbHash, blkHashes, blkAllZero)) {
                        const bool directSpanStable = directSpanGenBefore != 0ull &&
                            QueryXMemMappingGenerationFast() == directSpanGenBefore;
                        handledWholeBlockFast = true;
                        totalPagesInspected += static_cast<UINT64>(blkPageCount);
                        for (size_t i = 0u; i < blkPageCount; ++i) {
                            const size_t p = pFirst + i;
                            if (rec->subPageHashes[p] == blkHashes[i]) {
                                ++blockPagesHashed;
                                ++localHashSkips;
                                if (isStreaming) {
                                    ++localHashStream;
                                } else {
                                    ++localHashHotSub;
                                    ++localHashNonStream;
                                }
                                continue;
                            }
                            const UINT64 pageOff = static_cast<UINT64>(p) << kSmallPageShift;
                            const UINT64 pageLen = (std::min)(kSubPageBytes, rec->effectiveSpan - pageOff);
                            const UINT64 pageCpuVa = blockProbe.cpuVa + (pageOff - scanSpanStartOff);
                            // Only when the full hash has proven this page all-zero and the direct physical span generation re-verifies as stable,
                            // substitute a local zero page for the direct copy and re-hash; the submit hash is this pass's full hash value,
                            // bit-identical to the original staging-page re-hash for all-zero pages. Otherwise keep the original scan.
                            const bool zeroKnown = directSpanStable && blkAllZero[i];
                            bool copiedPage = false;
                            bool stagedNz = false;
                            UINT64 stagedH = 0ull;
                            if (zeroKnown) {
                                std::memset(tls.pageReadBuf.data(), 0, static_cast<size_t>(pageLen));
                                copiedPage = true;
                                stagedH = blkHashes[i];
                            } else {
                                copiedPage = CopyCpuUmaRangeGuarded(
                                    pageCpuVa, tls.pageReadBuf.data(), static_cast<size_t>(pageLen));
                                if (!copiedPage) {
                                    copiedPage = ReadTitleUmaRange(
                                        rec->titleBaseAddr + pageOff, tls.pageReadBuf.data(),
                                        static_cast<size_t>(pageLen));
                                }
                                if (!copiedPage) {
                                    blockReadFailed = true;
                                    anyRoReadFailed = true;
                                    continue;
                                }
                                stagedH = HashAndProbePageForDomain(
                                    tls.pageReadBuf.data(), static_cast<size_t>(pageLen), stagedNz, useFastWbHash);
                            }
                            static_cast<void>(stagedNz);
                            ++blockPagesHashed;
                            if (isStreaming) {
                                ++localHashStream;
                            } else {
                                ++localHashHotSub;
                                ++localHashNonStream;
                            }
                            if (rec->subPageHashes[p] == stagedH) {
                                ++localHashSkips;
                                continue;
                            }
                            blockHadHashChange = true;
                            try {
                                pendingSubHashes.push_back(PendingSubHashCommit{p, stagedH});
                            } catch (...) {
                            }
                            try {
                                AppendDirtySlice(tls.dirtySlices, tls.dirtyPayload, pageOff,
                                                 tls.pageReadBuf.data(), pageLen);
                                pendingUploadedPageBits.push_back(p);
                                if (binding.isProjectedBuffer) {
                                    queueProjectedBaseline(p, tls.pageReadBuf.data(), pageLen, stagedNz);
                                }
                                if (!binding.isProjectedBuffer && hasAnyGpuWritten &&
                                    (gpuWhole || ClassifyPageGpuWritten(pageOff, pageLen, false, tls.gpuWrittenRanges) != PageGpuCoverage::None)) {
                                    static_cast<void>(gpuTracker.ClearWrittenRange(
                                        nativeBuffer, pageOff, pageOff + pageLen, rec->effectiveSpan));
                                }
                            } catch (...) {
                            }
                        }
                    } else {
                        pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(
                            rec->titleBaseAddr + scanSpanStartOff);
                        if (blockProbe.cpuVa != rec->titleBaseAddr + scanSpanStartOff) {
                            pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(blockProbe.cpuVa);
                        }
                        blockProbe.readable = false;
                    }
                }
            }
            for (size_t p = pFirst; !handledWholeBlockFast && p <= pLast; ++p) {
                ++totalPagesInspected;
                const UINT64 pageOff = static_cast<UINT64>(p) << kSmallPageShift;
                const UINT64 pageLen = (std::min)(kSubPageBytes, rec->effectiveSpan - pageOff);
                const PageGpuCoverage gpuCov = respectGpuWritten
                    ? ClassifyPageGpuWritten(pageOff, pageLen, gpuWhole, tls.gpuWrittenRanges)
                    : PageGpuCoverage::None;
                const bool pageRadixDirty = radixWakeupThisBlock &&
                    (QueryRangeRadixMax(radix, rec->titleBaseAddr, rec->cpuBaseAddr, pageOff, pageLen) > blkSynced);
                const bool pageHasCpuReclaimEvent = roFaultedThisBlock || pageRadixDirty;
                const bool hadHash = rec->HasSubPageHash(p);
                // When RO-guard was disarmed for this block (backoff/cooldown/unarmable) on a
                // non-projected buffer and we already recorded a baseline CPU hash, hash-diff
                // proves a genuine CPU write without VEH and without clobbering untouched
                // GPU-written pages. Projected buffers MUST NOT reclaim unarmed Full pages via
                // hash-diff because pre-GPU CPU writes can differ from an earlier baseline
                // (TOCTOU) and clobber GPU outputs / split whole-resource protection on the parent.
                const bool allowUnarmedHashDiffReclaim =
                    !binding.isProjectedBuffer && roUnarmedWindow && hadHash;
                // Without a verified CPU reclaim event or baseline-hash-diff proof on THIS page,
                // a fully GPU-written 4 KiB page must NEVER be overwritten with stale CPU bytes.
                // Seed its baseline CPU hash (and exact 4 KiB bytes for projected buffers) once
                // without uploading so subsequent genuine CPU writes reclaim cleanly.
                if (gpuCov == PageGpuCoverage::Full && !pageHasCpuReclaimEvent &&
                    !allowUnarmedHashDiffReclaim && !ctx.forceRescan) {
                    const bool shouldSeedBaselineHash = !hadHash &&
                        (roUnarmedWindow || (armedBeforeRead && !wasAlreadyArmedBeforeBlock));
                    if (shouldSeedBaselineHash) {
                        UINT64 seedHash = 0ull;
                        bool seedNonZero = false;
                        bool seeded = false;
                        if (binding.isProjectedBuffer) {
                            // Capture exact 4 KiB CPU baseline bytes alongside the hash so
                            // subsequent CPU writes inside this projected GPU-written page diff
                            // and upload strictly changed byte runs without clobbering siblings.
                            if (blockProbe.readable && blockProbe.cpuVa >= 0x10000ull) {
                                seeded = CopyCpuUmaRangeGuarded(
                                    blockProbe.cpuVa + (pageOff - scanSpanStartOff),
                                    tls.pageReadBuf.data(), static_cast<size_t>(pageLen));
                            }
                            if (!seeded) {
                                seeded = ReadTitleUmaRange(
                                    rec->titleBaseAddr + pageOff, tls.pageReadBuf.data(),
                                    static_cast<size_t>(pageLen));
                            }
                            if (seeded) {
                                seedHash = HashAndProbePageForDomain(
                                    tls.pageReadBuf.data(), static_cast<size_t>(pageLen), seedNonZero, useFastWbHash);
                                queueProjectedBaseline(p, tls.pageReadBuf.data(), pageLen, seedNonZero);
                            }
                        } else {
                            if (blockProbe.readable && blockProbe.cpuVa >= 0x10000ull) {
                                seeded = HashAndProbeCpuUmaRangeGuarded(
                                    blockProbe.cpuVa + (pageOff - scanSpanStartOff),
                                    static_cast<size_t>(pageLen), seedHash, seedNonZero, useFastWbHash);
                            }
                            if (!seeded &&
                                ReadTitleUmaRange(
                                    rec->titleBaseAddr + pageOff, tls.pageReadBuf.data(),
                                    static_cast<size_t>(pageLen))) {
                                seedHash = HashAndProbePageForDomain(
                                    tls.pageReadBuf.data(), static_cast<size_t>(pageLen), seedNonZero, useFastWbHash);
                                seeded = true;
                            }
                        }
                        if (seeded) {
                            const UINT64 seedKey =
                                (binding.isProjectedBuffer && rec->domain == SyncDomain::SectionOrNoWw)
                                    ? UINT64_MAX
                                    : 0ull;
                            try {
                                pendingSubHashes.push_back(PendingSubHashCommit{p, seedHash ^ seedKey});
                            } catch (...) {
                            }
                        }
                    }
                    ++gpuSkippedPages;
                    continue;
                }
                const bool overlapsGpu = (gpuCov != PageGpuCoverage::None);
                const UINT64 uploadHashKey =
                    (binding.isProjectedBuffer && rec->domain == SyncDomain::SectionOrNoWw)
                        ? ProjectedPageUploadHashKey(pageOff, pageLen, gpuCov, tls.gpuWrittenRanges)
                        : 0ull;
                // Explicit per-4K DirectStorage / readback write over a GPU-written page
                // must upload even if CPU RAM happens to match an older baseline hash.
                const bool explicitDirectStorageOverGpu = overlapsGpu && pageRadixDirty && !isRealVehRoFault;
                bool hasNonZero = false;
                UINT64 h = 0ull;
                bool readAndHashed = false;
                if (blockProbe.readable && blockProbe.cpuVa >= 0x10000ull) {
                    const UINT64 pageCpuVa = blockProbe.cpuVa + (pageOff - scanSpanStartOff);
                    if (hadHash && !ctx.forceRescan && !explicitDirectStorageOverGpu) {
                        if (HashAndProbeCpuUmaRangeGuarded(
                                pageCpuVa, static_cast<size_t>(pageLen), h, hasNonZero, useFastWbHash)) {
                            if (rec->subPageHashes[p] == (h ^ uploadHashKey)) {
                                ++blockPagesHashed;
                                ++localHashSkips;
                                if (isStreaming) {
                                    ++localHashStream;
                                } else {
                                    ++localHashHotSub;
                                    ++localHashNonStream;
                                }
                                continue;
                            }
                            // Hash changed: snapshot exact bytes into tls.pageReadBuf and hash
                            // the staged snapshot so pendingSubHashes always matches uploaded bytes.
                            if (CopyCpuUmaRangeGuarded(
                                    pageCpuVa, tls.pageReadBuf.data(), static_cast<size_t>(pageLen))) {
                                h = HashAndProbePageForDomain(
                                    tls.pageReadBuf.data(), static_cast<size_t>(pageLen), hasNonZero, useFastWbHash);
                                readAndHashed = true;
                            } else {
                                pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(
                                    rec->titleBaseAddr + pageOff);
                                if (pageCpuVa != rec->titleBaseAddr + pageOff) {
                                    pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(pageCpuVa);
                                }
                                blockProbe.readable = false;
                            }
                        } else {
                            pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(
                                rec->titleBaseAddr + pageOff);
                            if (pageCpuVa != rec->titleBaseAddr + pageOff) {
                                pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(pageCpuVa);
                            }
                            blockProbe.readable = false;
                        }
                    } else {
                        if (CopyCpuUmaRangeGuarded(
                                pageCpuVa, tls.pageReadBuf.data(), static_cast<size_t>(pageLen))) {
                            h = HashAndProbePageForDomain(
                                tls.pageReadBuf.data(), static_cast<size_t>(pageLen), hasNonZero, useFastWbHash);
                            readAndHashed = true;
                        } else {
                            pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(
                                rec->titleBaseAddr + pageOff);
                            if (pageCpuVa != rec->titleBaseAddr + pageOff) {
                                pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(pageCpuVa);
                            }
                            blockProbe.readable = false;
                        }
                    }
                }
                if (!readAndHashed) {
                    if (!ReadTitleUmaRange(
                            rec->titleBaseAddr + pageOff, tls.pageReadBuf.data(), static_cast<size_t>(pageLen))) {
                        blockReadFailed = true;
                        anyRoReadFailed = true;
                        continue;
                    }
                    h = HashAndProbePageForDomain(
                        tls.pageReadBuf.data(), static_cast<size_t>(pageLen), hasNonZero, useFastWbHash);
                }
                ++blockPagesHashed;
                if (isStreaming) {
                    ++localHashStream;
                } else {
                    ++localHashHotSub;
                    ++localHashNonStream;
                }
                const UINT64 uploadHash = h ^ uploadHashKey;
                if (hadHash && rec->subPageHashes[p] == uploadHash && !ctx.forceRescan && !explicitDirectStorageOverGpu) {
                    ++localHashSkips;
                    continue;
                }
                blockHadHashChange = true;
                // Allow CPU zero-writes to overwrite a GPU-written virgin page ONLY on an
                // explicit per-4K DirectStorage radix dirty mark (not a coarse 64 KiB VEH fault,
                // which stamps all 16 4-KiB subpages of the faulted 64 KiB block).
                const bool allowVirginZeroReclaim = explicitDirectStorageOverGpu;
                if (!binding.isProjectedBuffer && !hadHash && !hasNonZero &&
                    !rec->IsPageUploaded(p) && !allowVirginZeroReclaim) {
                    try {
                        pendingSubHashes.push_back(PendingSubHashCommit{p, h});
                    } catch (...) {
                    }
                    ++localZeroSkips;
                    continue;
                }
                try {
                    UINT64 commitUploadHash = uploadHash;
                    if (binding.isProjectedBuffer) {
                        bool appended = false;
                        if (respectGpuWritten && overlapsGpu) {
                            const size_t clearStartIdx = pendingGpuClears.size();
                            const UINT64 prevClearEnd = (clearStartIdx > 0u)
                                ? pendingGpuClears.back().end
                                : 0ull;
                            bool reclaimedAnyGpu = false;
                            appended = AppendProjectedPageWithChangedRuns(
                                tls.dirtySlices, tls.dirtyPayload, pendingGpuClears,
                                nativeBaseOffset, pageOff, tls.pageReadBuf.data(), pageLen,
                                rec->GetProjectedBaselineBytes(p), gpuWhole, tls.gpuWrittenRanges,
                                gpuSkippedPages, reclaimedAnyGpu);
                            if (reclaimedAnyGpu && rec->domain == SyncDomain::SectionOrNoWw) {
                                // When an adjacent-page clear merges into the existing tail item, size does not grow; only the tail end expands.
                                // Include the tail item in the intersection range and let the hash function clip it to this page's range,
                                // so this page's cleared part is not missed. When the tail does not expand, keep the original start index.
                                const bool prevTailExtended = clearStartIdx > 0u &&
                                    pendingGpuClears.size() >= clearStartIdx &&
                                    pendingGpuClears[clearStartIdx - 1u].end != prevClearEnd;
                                const size_t effectiveClearStartIdx = prevTailExtended
                                    ? (clearStartIdx - 1u)
                                    : clearStartIdx;
                                commitUploadHash = h ^ ProjectedPageUploadHashKeyAfterClears(
                                    nativeBaseOffset, pageOff, pageLen, gpuWhole,
                                    tls.gpuWrittenRanges, pendingGpuClears, effectiveClearStartIdx);
                            }
                        } else {
                            AppendDirtySlice(
                                tls.dirtySlices, tls.dirtyPayload, pageOff, tls.pageReadBuf.data(), pageLen);
                            appended = true;
                        }
                        if (appended) {
                            pendingUploadedPageBits.push_back(p);
                        }
                        queueProjectedBaseline(p, tls.pageReadBuf.data(), pageLen, hasNonZero);
                    } else {
                        bool allowFullPageGpuReclaim = false;
                        if (explicitDirectStorageOverGpu) {
                            allowFullPageGpuReclaim = true;
                        } else if (respectGpuWritten && gpuCov == PageGpuCoverage::Partial) {
                            UINT64 curRangeKey = 0ull;
                            UINT64 curSubHash = 0ull;
                            if (ComputePartialGpuSubrangeHash(
                                    tls.pageReadBuf.data(), pageOff, pageLen,
                                    tls.gpuWrittenRanges, curRangeKey, curSubHash)) {
                                const auto pit = rec->partialGpuSubHashes.find(p);
                                if (pit != rec->partialGpuSubHashes.end() &&
                                    pit->second.rangeKey == curRangeKey) {
                                    if (pit->second.subHash != curSubHash) {
                                        // CPU genuinely mutated bytes inside the GPU-written
                                        // subrange (e.g. ring wraparound): reclaim full 4 KiB
                                        // page cleanly while preserving 0.0f DWORDs.
                                        allowFullPageGpuReclaim = true;
                                        pendingPartialGpuSubHashes.push_back(
                                            PendingPartialGpuSubHashCommit{p, 0ull, 0ull, /*erase=*/true});
                                    }
                                } else {
                                    // Seed baseline for this Partial GPU subrange without
                                    // clobbering it; upload only non-GPU bytes below.
                                    pendingPartialGpuSubHashes.push_back(
                                        PendingPartialGpuSubHashCommit{p, curRangeKey, curSubHash, /*erase=*/false});
                                }
                            }
                        } else {
                            allowFullPageGpuReclaim =
                                pageHasCpuReclaimEvent || allowUnarmedHashDiffReclaim;
                        }
                        if (!respectGpuWritten || !overlapsGpu || allowFullPageGpuReclaim) {
                            // Verified CPU reclaim (full-page VEH/hash-diff, per-4K DirectStorage
                            // wakeup, or verified CPU mutation inside a Partial GPU subrange) or
                            // non-GPU page: upload full 4 KiB page and reclaim GPU ownership.
                            AppendDirtySlice(
                                tls.dirtySlices, tls.dirtyPayload, pageOff, tls.pageReadBuf.data(), pageLen);
                            pendingUploadedPageBits.push_back(p);
                            if (hasAnyGpuWritten && (overlapsGpu || gpuWhole)) {
                                static_cast<void>(gpuTracker.ClearWrittenRange(
                                    nativeBuffer, pageOff, pageOff + pageLen, rec->effectiveSpan));
                                commitUploadHash = h;
                            }
                        } else {
                            // Respect partial GPU-written intervals when CPU only wrote sibling
                            // non-GPU bytes inside the same 4 KiB page.
                            const bool appended = AppendPageExcludingGpuWritten(
                                tls.dirtySlices, tls.dirtyPayload, pageOff,
                                tls.pageReadBuf.data(), pageLen, gpuWhole, tls.gpuWrittenRanges, gpuSkippedPages);
                            if (appended) {
                                pendingUploadedPageBits.push_back(p);
                            }
                        }
                    }
                    pendingSubHashes.push_back(PendingSubHashCommit{p, commitUploadHash});
                } catch (...) {
                }
            }
            if (localHashSkips != 0ull) {
                g_stats.hashSkips.fetch_add(localHashSkips, std::memory_order_relaxed);
            }
            if (localHashHotSub != 0ull) {
                g_stats.hashHotSubPages.fetch_add(localHashHotSub, std::memory_order_relaxed);
            }
            if (localHashNonStream != 0ull) {
                g_stats.hashFullNonStreamPages.fetch_add(localHashNonStream, std::memory_order_relaxed);
            }
            if (localHashStream != 0ull) {
                g_stats.hashFullStreamPages.fetch_add(localHashStream, std::memory_order_relaxed);
            }
            if (localZeroSkips != 0ull) {
                g_stats.zeroPageSkips.fetch_add(localZeroSkips, std::memory_order_relaxed);
            }
            if (profEnabled) {
                g_stats.profRangeHashTicks.fetch_add(UmaQpcNow() - hashStart, std::memory_order_relaxed);
                if (blockPagesHashed != 0u) {
                    if (useFastWbHash) {
                        g_stats.profHashWbPages.fetch_add(
                            static_cast<UINT64>(blockPagesHashed), std::memory_order_relaxed);
                    } else {
                        g_stats.profHashWcPages.fetch_add(
                            static_cast<UINT64>(blockPagesHashed), std::memory_order_relaxed);
                    }
                }
            }

            // Never advance blockSyncedEpoch or commit RO-guard if any 4 KiB page read
            // in this block failed so transiently unreadable pages retry on next submit.
            if (blockReadFailed) {
                anyRoUnarmedInLoop = true;
                roBlk.armed = 0u;
                roBlk.cleanHashStreak = 0u;
                if (armedBeforeRead && !wasAlreadyArmedBeforeBlock && candidateRo.primaryPage >= 0x10000ull) {
                    roGuard.DisarmRange(candidateRo.primaryPage, kTitlePageBytes);
                }
            } else if (armedBeforeRead &&
                       roGuard.IsPageStillClean(candidateRo.primaryPage, candidateRo.pfnSlot, candidateRo.roEpoch) &&
                       (candidateRo.peerPage == 0ull ||
                        roGuard.IsPageStillClean(candidateRo.peerPage, candidateRo.pfnSlot, candidateRo.roEpoch))) {
                try {
                    pendingRoBlocks.push_back(PendingRoCommit{b, candidateRo, postArmRadixEpoch});
                } catch (...) {
                }
            } else {
                anyRoUnarmedInLoop = true;
                // Advance blockSyncedEpoch ONLY when the full 64 KiB block was scanned
                // so partial sub-block scans never swallow pending DirectStorage radix
                // marks on sibling 4 KiB pages within the same block.
                if (scanBegin <= blkBufBegin && scanEnd >= blkBufEnd) {
                    try {
                        pendingBlocksToAdvance.push_back(PendingBlockEpochCommit{b, postArmRadixEpoch});
                    } catch (...) {
                    }
                }
                if (!armedBeforeRead) {
                    if (!blockHadHashChange && blockPagesHashed > 0u) {
                        if (roBlk.cleanHashStreak < 32u) {
                            ++roBlk.cleanHashStreak;
                        }
                    } else {
                        roBlk.cleanHashStreak = 0u;
                    }
                }
            }
        }
        if (localRoCleanSkips != 0ull) {
            recordRoCleanSkips(localRoCleanSkips);
        }
    }

    if (profEnabled) {
        const UINT64 rawLoopTicks = UmaQpcNow() - loopStartTicks;
        const UINT64 netLoopTicks = (rawLoopTicks >= fallbackWwTicks) ? (rawLoopTicks - fallbackWwTicks) : 0ull;
        g_stats.profRangeLoopTicks.fetch_add(netLoopTicks, std::memory_order_relaxed);
        if (!ranRoDomain) {
            g_stats.profRangeLoopWwTicks.fetch_add(netLoopTicks, std::memory_order_relaxed);
        }
    }

    const auto commitState = [&]() noexcept {
        for (size_t p : pendingUploadedPageBits) {
            rec->SetPageUploaded(p);
        }
        for (const auto& sh : pendingSubHashes) {
            rec->SetSubPageHash(sh.page4kIdx, sh.hash);
        }
        for (size_t s = 0u; s < rec->boundaryPageHash.size(); ++s) {
            if (pendingBoundaryHashValid[s]) {
                rec->boundaryPageHash[s] = pendingBoundaryHashVal[s];
                rec->hasBoundaryPageHash[s] = true;
            }
        }
        for (const auto& pb : pendingProjectedBaselines) {
            const std::byte* src = (pb.isNonZero && pb.payloadOffset < pendingProjectedBaselinePayload.size())
                ? (pendingProjectedBaselinePayload.data() + pb.payloadOffset)
                : nullptr;
            rec->StoreProjectedBaseline(pb.page4kIdx, src, static_cast<size_t>(pb.pageLen), pb.isNonZero);
        }
        for (const auto& psh : pendingPartialGpuSubHashes) {
            if (psh.erase) {
                rec->partialGpuSubHashes.erase(psh.page4kIdx);
            } else {
                try {
                    if (rec->partialGpuSubHashes.size() >= BufferSyncRecord::kMaxPartialGpuSubHashes &&
                        rec->partialGpuSubHashes.find(psh.page4kIdx) == rec->partialGpuSubHashes.end()) {
                        rec->partialGpuSubHashes.clear();
                    }
                    rec->partialGpuSubHashes[psh.page4kIdx] =
                        BufferSyncRecord::PartialGpuSubHashEntry{psh.rangeKey, psh.subHash};
                } catch (...) {
                }
            }
        }
        for (const auto& clr : pendingGpuClears) {
            if (clr.end > clr.begin) {
                static_cast<void>(gpuTracker.ClearWrittenRange(
                    nativeBuffer, clr.begin, clr.end, nativeResourceWidth));
            }
        }
        if (binding.isProjectedBuffer) {
            if (!pendingGpuClears.empty()) {
                bool postWhole = false;
                std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange> postRanges;
                const HRESULT postHr = gpuTracker.GetRangeSnapshot(nativeBuffer, postRanges, postWhole);
                if (postHr == S_OK && !postWhole) {
                    const UINT64 nativeEnd = nativeBaseOffset + rec->effectiveSpan;
                    size_t cnt = 0u;
                    for (const auto& r : postRanges) {
                        if (r.end <= nativeBaseOffset) continue;
                        if (r.begin >= nativeEnd) break;
                        postRanges[cnt++] = {
                            (std::max)(r.begin, nativeBaseOffset) - nativeBaseOffset,
                            (std::min)(r.end, nativeEnd) - nativeBaseOffset};
                    }
                    postRanges.resize(cnt);
                } else if (postHr != S_OK) {
                    postWhole = FAILED(postHr);
                    postRanges.clear();
                }
                rec->projectedLastGpuWhole = postWhole;
                rec->projectedLastGpuRanges.swap(postRanges);
            } else {
                rec->projectedLastGpuWhole = gpuWhole && (hasAnyGpuWritten || FAILED(gpuSnapHr));
                if (hasAnyGpuWritten && !gpuWhole) {
                    rec->projectedLastGpuRanges = tls.gpuWrittenRanges;
                } else {
                    rec->projectedLastGpuRanges.clear();
                }
            }
            rec->projectedLastReclaimEpoch = gpuTracker.CpuReclaimEpoch();
            rec->projectedLastGpuShardEpoch = gpuTracker.ShardWriteEpoch(nativeBuffer);
        }
        size_t dirtyBlkMin = SIZE_MAX;
        size_t dirtyBlkMax = 0u;
        for (const auto& rc : pendingRoBlocks) {
            if (rc.blockIdx < rec->roBlocks.size()) {
                rec->roBlocks[rc.blockIdx] = rc.state;
            }
            if (rc.blockIdx < rec->blockSyncedEpoch.size() &&
                rc.blockEpoch > rec->blockSyncedEpoch[rc.blockIdx]) {
                rec->blockSyncedEpoch[rc.blockIdx] = rc.blockEpoch;
                if (rc.blockIdx < dirtyBlkMin) dirtyBlkMin = rc.blockIdx;
                if (rc.blockIdx > dirtyBlkMax) dirtyBlkMax = rc.blockIdx;
            }
        }
        for (const auto& bc : pendingBlocksToAdvance) {
            if (bc.blockIdx < rec->blockSyncedEpoch.size() &&
                bc.epoch > rec->blockSyncedEpoch[bc.blockIdx]) {
                rec->blockSyncedEpoch[bc.blockIdx] = bc.epoch;
                if (bc.blockIdx < dirtyBlkMin) dirtyBlkMin = bc.blockIdx;
                if (bc.blockIdx > dirtyBlkMax) dirtyBlkMax = bc.blockIdx;
            }
        }
        if (pendingRangeAdvance.active && !rec->blockSyncedEpoch.empty()) {
            const size_t rFirst = pendingRangeAdvance.firstBlk;
            const size_t rLast = (std::min)(pendingRangeAdvance.lastBlk, rec->blockSyncedEpoch.size() - 1u);
            for (size_t b = rFirst; b <= rLast; ++b) {
                if (rec->blockSyncedEpoch[b] > 0ull && rec->EffectiveBlockEpoch(b) < pendingRangeAdvance.epoch) {
                    rec->blockSyncedEpoch[b] = pendingRangeAdvance.epoch;
                    if (b < dirtyBlkMin) dirtyBlkMin = b;
                    if (b > dirtyBlkMax) dirtyBlkMax = b;
                }
            }
        }
        if (dirtyBlkMin <= dirtyBlkMax && !rec->blockSyncedEpoch.empty()) {
            rec->RecomputeBlockMinChunks(
                dirtyBlkMin >> BufferSyncRecord::kBlockChunkShift,
                dirtyBlkMax >> BufferSyncRecord::kBlockChunkShift);
        }
        if (pendingFloorEpoch > 0ull) {
            rec->RaiseLandedBlocksFloor(pendingFloorEpoch);
        }
        if (advanceWholeEpoch && targetSyncedEpoch > rec->syncedEpoch) {
            rec->syncedEpoch = targetSyncedEpoch;
        }
        if (rec->domain == SyncDomain::NativeWriteWatch && targetNativeWwEpoch > rec->nativeWwEpoch) {
            rec->nativeWwEpoch = targetNativeWwEpoch;
        }
        // Refresh O(1) shared-lock clean summary for StreamingPool / SectionOrNoWw buffers
        // (up to 256 MiB / 4096 blocks whole-buffer, or clean sub-range [roLoopFirstBlk..roLoopLastBlk]
        // when the whole buffer is larger or has hot blocks outside this referenced span).
        constexpr size_t kMaxRoSummaryBlocks = 4096u;
        if (ranRoDomain && !ctx.forceRescan && !anyRoReadFailed && rec->radixLeavesPreAllocated &&
            !rec->roBlocks.empty() && rec->roBlocks.size() <= rec->blockSyncedEpoch.size()) {
            auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
            const bool isStreamDom = (rec->domain == SyncDomain::StreamingPool);

            struct BuiltSummary {
                bool ok = false;
                UINT64 minBlkEp = UINT64_MAX;
                UINT64 primFirst = 0ull;
                UINT64 primLast = 0ull;
                UINT64 peerFirst = 0ull;
                UINT64 peerLast = 0ull;
                UINT64 canonFirst = 0ull;
                UINT64 canonLast = 0ull;
                UINT64 aliasFirst = 0ull;
                UINT64 aliasLast = 0ull;
            };
            const auto buildSummaryForRange = [&](size_t sFirst, size_t sLast) noexcept -> BuiltSummary {
                BuiltSummary out{};
                if (sFirst > sLast || sLast >= rec->roBlocks.size() ||
                    (sLast - sFirst + 1u) > kMaxRoSummaryBlocks) {
                    return out;
                }
                // Fast pre-pass: reject immediately if any block is unarmed or unsynced
                // before invoking any XMem/RO checks.
                for (size_t b = sFirst; b <= sLast; ++b) {
                    const auto& blk = rec->roBlocks[b];
                    if (rec->EffectiveBlockEpoch(b) == 0ull || (blk.armed != 1u && blk.armed != 2u)) {
                        return out;
                    }
                }
                const bool summarySectionUnchanged =
                    !isStreamDom &&
                    rec->hasXmemSectionEpoch &&
                    IsXMemSectionRangeUnchangedFast(rec->xmemSectionEpoch);
                if (summarySectionUnchanged) {
                    for (size_t b = sFirst; b <= sLast; ++b) {
                        auto& blk = rec->roBlocks[b];
                        if (blk.armed == 1u && blk.physicalId != 0ull && blk.observedGlobalMapGen < curXmemGen) {
                            blk.observedGlobalMapGen = curXmemGen;
                        }
                    }
                }
                if (!RevalidateRoBlocksBatch(
                        rec->roBlocks, sFirst, sLast + 1u, roGuard, curXmemGen, /*stopOnNonClean=*/true)) {
                    return out;
                }
                UINT64 minBlkEp = UINT64_MAX;
                UINT64 minPrim = UINT64_MAX;
                UINT64 maxPrim = 0ull;
                UINT64 minPeer = UINT64_MAX;
                UINT64 maxPeer = 0ull;
                UINT64 minCanon = UINT64_MAX;
                UINT64 maxCanon = 0ull;
                UINT64 minAlias = UINT64_MAX;
                UINT64 maxAlias = 0ull;
                for (size_t b = sFirst; b <= sLast; ++b) {
                    const auto& blk = rec->roBlocks[b];
                    const UINT64 ep = rec->EffectiveBlockEpoch(b);
                    if (blk.armed == 1u) {
                        if (blk.primaryPage < minPrim) minPrim = blk.primaryPage;
                        if (blk.primaryPage > maxPrim) maxPrim = blk.primaryPage;
                        if (blk.peerPage >= 0x10000ull) {
                            if (blk.peerPage < minPeer) minPeer = blk.peerPage;
                            if (blk.peerPage > maxPeer) maxPeer = blk.peerPage;
                        }
                    }
                    if (ep < minBlkEp) {
                        minBlkEp = ep;
                    }
                    if (isStreamDom || rec->cpuBaseAddr == 0ull) {
                        const UINT64 titlePage = rec->roBasePage + (static_cast<UINT64>(b) << kLargePageShift);
                        UINT64 canonPage = titlePage;
                        UINT64 aliasPage = 0ull;
                        if (!isStreamDom && blk.armed == 1u && blk.primaryPage >= 0x10000ull) {
                            aliasPage = blk.primaryPage;
                        } else {
                            ResolveBlockAliasPages(*rec, isStreamDom, titlePage, canonPage, aliasPage);
                        }
                        if (canonPage >= 0x10000ull && canonPage != titlePage) {
                            if (canonPage < minCanon) minCanon = canonPage;
                            if (canonPage > maxCanon) maxCanon = canonPage;
                        }
                        if (aliasPage >= 0x10000ull && aliasPage != titlePage && aliasPage != canonPage) {
                            if (aliasPage < minAlias) minAlias = aliasPage;
                            if (aliasPage > maxAlias) maxAlias = aliasPage;
                        }
                    }
                }
                constexpr UINT64 kMaxRoSummarySpanBytes = 256ull * 1024ull * 1024ull;
                const bool canonCompact =
                    (maxCanon == 0ull) || (maxCanon >= minCanon && (maxCanon - minCanon) <= kMaxRoSummarySpanBytes);
                const bool aliasCompact =
                    (maxAlias == 0ull) || (maxAlias >= minAlias && (maxAlias - minAlias) <= kMaxRoSummarySpanBytes);
                if (minBlkEp == UINT64_MAX || !canonCompact || !aliasCompact) {
                    return out;
                }
                const UINT64 sPrimFirst = (maxPrim != 0ull) ? minPrim : 0ull;
                const UINT64 sPrimLast = (maxPrim != 0ull) ? maxPrim : 0ull;
                const UINT64 sPeerFirst = (maxPeer != 0ull) ? minPeer : 0ull;
                const UINT64 sPeerLast = (maxPeer != 0ull) ? maxPeer : 0ull;
                if (sPrimFirst != 0ull &&
                    roGuard.HasFaultOverlapRangesSince(
                        preRoLoopFaultSeq, sPrimFirst, sPrimLast, sPeerFirst, sPeerLast)) {
                    return out;
                }
                out.ok = true;
                out.minBlkEp = minBlkEp;
                out.primFirst = sPrimFirst;
                out.primLast = sPrimLast;
                out.peerFirst = sPeerFirst;
                out.peerLast = sPeerLast;
                out.canonFirst = (maxCanon != 0ull) ? minCanon : 0ull;
                out.canonLast = (maxCanon != 0ull) ? maxCanon : 0ull;
                out.aliasFirst = (maxAlias != 0ull) ? minAlias : 0ull;
                out.aliasLast = (maxAlias != 0ull) ? maxAlias : 0ull;
                return out;
            };

            bool builtWhole = false;
            const bool wholeBlockedByLoop =
                anyRoUnarmedInLoop && roLoopFirstBlk == 0u && (roLoopLastBlk + 1u) == rec->roBlocks.size();
            if (!wholeBlockedByLoop && !usedArmedSubsetSkip && rec->roBlocks.size() <= kMaxRoSummaryBlocks) {
                const auto whole = buildSummaryForRange(0u, rec->roBlocks.size() - 1u);
                if (whole.ok) {
                    rec->roSummaryFaultSeq.store(preRoLoopFaultSeq, std::memory_order_release);
                    rec->roSummarySyncedEpoch = whole.minBlkEp;
                    rec->roSummaryFirstPage = whole.primFirst;
                    rec->roSummaryLastPage = whole.primLast;
                    rec->roSummaryPeerFirstPage = whole.peerFirst;
                    rec->roSummaryPeerLastPage = whole.peerLast;
                    rec->roSummaryCanonFirstPage = whole.canonFirst;
                    rec->roSummaryCanonLastPage = whole.canonLast;
                    rec->roSummaryAliasFirstPage = whole.aliasFirst;
                    rec->roSummaryAliasLastPage = whole.aliasLast;
                    rec->roSummaryAllCleanArmed = true;
                    rec->roSubSummaryValid = false;
                    rec->roArmedSubsetValid = false;
                    rec->roUnarmedBlocks.clear();
                    builtWhole = true;
                }
            }
            if (!builtWhole && !anyRoUnarmedInLoop && !usedArmedSubsetSkip &&
                roLoopFirstBlk <= roLoopLastBlk &&
                ((roLoopLastBlk - roLoopFirstBlk + 1u) < rec->roBlocks.size() ||
                 rec->roBlocks.size() > kMaxRoSummaryBlocks)) {
                const auto sub = buildSummaryForRange(roLoopFirstBlk, roLoopLastBlk);
                if (sub.ok) {
                    rec->roSubFirstBlk = roLoopFirstBlk;
                    rec->roSubLastBlk = roLoopLastBlk;
                    rec->roSubFaultSeq.store(preRoLoopFaultSeq, std::memory_order_release);
                    rec->roSubSyncedEpoch = sub.minBlkEp;
                    rec->roSubFirstPage = sub.primFirst;
                    rec->roSubLastPage = sub.primLast;
                    rec->roSubPeerFirstPage = sub.peerFirst;
                    rec->roSubPeerLastPage = sub.peerLast;
                    rec->roSubCanonFirstPage = sub.canonFirst;
                    rec->roSubCanonLastPage = sub.canonLast;
                    rec->roSubAliasFirstPage = sub.aliasFirst;
                    rec->roSubAliasLastPage = sub.aliasLast;
                    rec->roSubSummaryValid = true;
                    rec->roArmedSubsetValid = false;
                    rec->roUnarmedBlocks.clear();
                }
            }
            // Mixed hot/cold SectionOrNoWw armed-subset summary:
            // - If we already used the O(1) armed-subset skip and no block changed arming,
            //   keep roArmedSubsetValid in O(1) (just checking no concurrent armed-block fault).
            // - Otherwise, if >= 50% of blocks are cleanly armed, build roArmedSubsetValid
            //   so future submits skip all cold armed blocks in O(1).
            if (usedArmedSubsetSkip && pendingRoBlocks.empty()) {
                const uint64_t curSubSeq = rec->roArmedSubsetFaultSeq.load(std::memory_order_relaxed);
                uint64_t obsSubSeq = curSubSeq;
                const bool stillClean = (rec->roArmedSubsetFirstPage == 0ull) ||
                    !roGuard.HasFaultOverlapRangesSince(
                        curSubSeq,
                        rec->roArmedSubsetFirstPage, rec->roArmedSubsetLastPage,
                        rec->roArmedSubsetPeerFirstPage, rec->roArmedSubsetPeerLastPage,
                        &obsSubSeq);
                if (stillClean) {
                    if (obsSubSeq > curSubSeq) {
                        rec->roArmedSubsetFaultSeq.store(obsSubSeq, std::memory_order_release);
                    }
                    rec->roArmedSubsetValid = true;
                } else {
                    rec->roArmedSubsetValid = false;
                    rec->roUnarmedBlocks.clear();
                }
            } else if (!builtWhole && !rec->roSubSummaryValid && !isStreamDom &&
                       rec->roBlocks.size() >= 8u && rec->roBlocks.size() <= kMaxRoSummaryBlocks) {
                rec->roArmedSubsetValid = false;
                rec->roUnarmedBlocks.clear();
                size_t armedCount = 0u;
                size_t unarmedCount = 0u;
                for (size_t b = 0u; b < rec->roBlocks.size(); ++b) {
                    const auto& blk = rec->roBlocks[b];
                    if (blk.armed == 1u && rec->EffectiveBlockEpoch(b) > 0ull) {
                        ++armedCount;
                    } else {
                        ++unarmedCount;
                    }
                }
                if (unarmedCount == 0u) {
                    const auto whole = buildSummaryForRange(0u, rec->roBlocks.size() - 1u);
                    if (whole.ok) {
                        rec->roSummaryFaultSeq.store(preRoLoopFaultSeq, std::memory_order_release);
                        rec->roSummarySyncedEpoch = whole.minBlkEp;
                        rec->roSummaryFirstPage = whole.primFirst;
                        rec->roSummaryLastPage = whole.primLast;
                        rec->roSummaryPeerFirstPage = whole.peerFirst;
                        rec->roSummaryPeerLastPage = whole.peerLast;
                        rec->roSummaryCanonFirstPage = whole.canonFirst;
                        rec->roSummaryCanonLastPage = whole.canonLast;
                        rec->roSummaryAliasFirstPage = whole.aliasFirst;
                        rec->roSummaryAliasLastPage = whole.aliasLast;
                        rec->roSummaryAllCleanArmed = true;
                        rec->roSubSummaryValid = false;
                    }
                } else if (armedCount >= 4u && unarmedCount * 2u <= rec->roBlocks.size()) {
                    const bool subsetSectionUnchanged =
                        rec->hasXmemSectionEpoch && IsXMemSectionRangeUnchangedFast(rec->xmemSectionEpoch);
                    UINT64 minBlkEp = UINT64_MAX;
                    UINT64 minPrim = UINT64_MAX, maxPrim = 0ull;
                    UINT64 minPeer = UINT64_MAX, maxPeer = 0ull;
                    UINT64 minCanon = UINT64_MAX, maxCanon = 0ull;
                    UINT64 minAlias = UINT64_MAX, maxAlias = 0ull;
                    bool allArmedClean = true;
                    try {
                        rec->roUnarmedBlocks.reserve(unarmedCount);
                        for (size_t b = 0u; b < rec->roBlocks.size(); ++b) {
                            auto& blk = rec->roBlocks[b];
                            const UINT64 ep = rec->EffectiveBlockEpoch(b);
                            if (blk.armed != 1u || ep == 0ull) {
                                rec->roUnarmedBlocks.push_back(static_cast<uint32_t>(b));
                                continue;
                            }
                            if (subsetSectionUnchanged && blk.physicalId != 0ull &&
                                blk.observedGlobalMapGen < curXmemGen) {
                                blk.observedGlobalMapGen = curXmemGen;
                            }
                            if (!IsRoBlockStillClean(blk, roGuard, curXmemGen)) {
                                allArmedClean = false;
                                break;
                            }
                            if (blk.primaryPage < minPrim) minPrim = blk.primaryPage;
                            if (blk.primaryPage > maxPrim) maxPrim = blk.primaryPage;
                            if (blk.peerPage >= 0x10000ull) {
                                if (blk.peerPage < minPeer) minPeer = blk.peerPage;
                                if (blk.peerPage > maxPeer) maxPeer = blk.peerPage;
                            }
                            if (ep < minBlkEp) minBlkEp = ep;
                            if (rec->cpuBaseAddr == 0ull) {
                                const UINT64 titlePage =
                                    rec->roBasePage + (static_cast<UINT64>(b) << kLargePageShift);
                                UINT64 canonPage = titlePage;
                                UINT64 aliasPage = (blk.primaryPage >= 0x10000ull) ? blk.primaryPage : 0ull;
                                if (aliasPage == 0ull) {
                                    ResolveBlockAliasPages(*rec, false, titlePage, canonPage, aliasPage);
                                }
                                if (canonPage >= 0x10000ull && canonPage != titlePage) {
                                    if (canonPage < minCanon) minCanon = canonPage;
                                    if (canonPage > maxCanon) maxCanon = canonPage;
                                }
                                if (aliasPage >= 0x10000ull && aliasPage != titlePage && aliasPage != canonPage) {
                                    if (aliasPage < minAlias) minAlias = aliasPage;
                                    if (aliasPage > maxAlias) maxAlias = aliasPage;
                                }
                            }
                        }
                    } catch (...) {
                        allArmedClean = false;
                    }
                    constexpr UINT64 kMaxRoSummarySpanBytes = 256ull * 1024ull * 1024ull;
                    const bool peerCompact =
                        (maxPeer == 0ull) || (maxPeer >= minPeer && (maxPeer - minPeer) <= kMaxRoSummarySpanBytes);
                    const bool canonCompact =
                        (maxCanon == 0ull) || (maxCanon >= minCanon && (maxCanon - minCanon) <= kMaxRoSummarySpanBytes);
                    const bool aliasCompact =
                        (maxAlias == 0ull) || (maxAlias >= minAlias && (maxAlias - minAlias) <= kMaxRoSummarySpanBytes);
                    const UINT64 sPrimFirst = (maxPrim != 0ull) ? minPrim : 0ull;
                    const UINT64 sPrimLast = (maxPrim != 0ull) ? maxPrim : 0ull;
                    const UINT64 sPeerFirst = (maxPeer != 0ull) ? minPeer : 0ull;
                    const UINT64 sPeerLast = (maxPeer != 0ull) ? maxPeer : 0ull;
                    if (allArmedClean && minBlkEp != UINT64_MAX && peerCompact && canonCompact && aliasCompact &&
                        (sPrimFirst == 0ull ||
                         !roGuard.HasFaultOverlapRangesSince(
                             preRoLoopFaultSeq, sPrimFirst, sPrimLast, sPeerFirst, sPeerLast))) {
                        rec->roArmedSubsetFaultSeq.store(preRoLoopFaultSeq, std::memory_order_release);
                        rec->roArmedSubsetMinEpoch = minBlkEp;
                        rec->roArmedSubsetFirstPage = sPrimFirst;
                        rec->roArmedSubsetLastPage = sPrimLast;
                        rec->roArmedSubsetPeerFirstPage = sPeerFirst;
                        rec->roArmedSubsetPeerLastPage = sPeerLast;
                        rec->roArmedSubsetCanonFirstPage = (maxCanon != 0ull) ? minCanon : 0ull;
                        rec->roArmedSubsetCanonLastPage = (maxCanon != 0ull) ? maxCanon : 0ull;
                        rec->roArmedSubsetAliasFirstPage = (maxAlias != 0ull) ? minAlias : 0ull;
                        rec->roArmedSubsetAliasLastPage = (maxAlias != 0ull) ? maxAlias : 0ull;
                        rec->roArmedSubsetValid = true;
                    } else {
                        rec->roUnarmedBlocks.clear();
                    }
                }
            }
        }
        if (gpuSkippedPages > 0ull) {
            g_stats.gpuWrittenSkips.fetch_add(gpuSkippedPages, std::memory_order_relaxed);
        }
        // Once initial sync completes, future dirty writes always override GPU-written ranges.
        rec->initialWasGpuWritten.store(true, std::memory_order_release);
    };

    if (guardedMappingGeneration &&
        (QueryXMemMappingGenerationFast() != *guardedMappingGeneration ||
         std::any_of(tls.dirtySlices.begin(), tls.dirtySlices.end(), [&](const DirtySlice& slice) noexcept {
             return slice.dstOffset < guardedBegin || slice.dstOffset >= guardedEnd ||
                 slice.bytes > guardedEnd - slice.dstOffset;
         }))) {
        result.status = UmaBufferRefreshStatus::SkippedGpuWritten;
        return result;
    }

    if (!binding.IsCurrent(nativeBuffer)) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    if (tls.dirtySlices.empty() || tls.dirtyPayload.empty()) {
        commitState();
        if (gpuSkippedPages > 0ull && gpuSkippedPages == totalPagesInspected) {
            result.status = UmaBufferRefreshStatus::SkippedGpuWritten;
        } else {
            result.status = UmaBufferRefreshStatus::UpToDate;
        }
        return result;
    }

    const UINT64 uploadStartTicks = profEnabled ? UmaQpcNow() : 0ull;
    const UINT64 totalDirtyBytes = static_cast<UINT64>(tls.dirtyPayload.size());

    if (rec->isCpuWritableHeap) {
        void* mapped = nullptr;
        constexpr D3D12_RANGE kNoRead{0u, 0u};
        if (FAILED(nativeBuffer->Map(0u, &kNoRead, &mapped)) || !mapped) {
            g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
            result.status = UmaBufferRefreshStatus::Error;
            return result;
        }
        auto* const dstBytes = static_cast<std::byte*>(mapped);
        UINT64 minOff = UINT64_MAX;
        UINT64 maxEnd = 0ull;
        for (const auto& s : tls.dirtySlices) {
            if (s.bytes == 0ull ||
                s.dstOffset > rec->effectiveSpan ||
                s.bytes > rec->effectiveSpan - s.dstOffset ||
                s.payloadOffset > tls.dirtyPayload.size() ||
                s.bytes > tls.dirtyPayload.size() - s.payloadOffset) {
                continue;
            }
            const UINT64 dstOffset = nativeBaseOffset + s.dstOffset;
            std::memcpy(dstBytes + dstOffset, tls.dirtyPayload.data() + s.payloadOffset,
                        static_cast<size_t>(s.bytes));
            minOff = (std::min)(minOff, dstOffset);
            maxEnd = (std::max)(maxEnd, dstOffset + s.bytes);
        }
        const D3D12_RANGE writtenRange{
            static_cast<SIZE_T>(minOff <= maxEnd ? minOff : 0ull),
            static_cast<SIZE_T>(minOff <= maxEnd ? maxEnd : 0ull)};
        nativeBuffer->Unmap(0u, &writtenRange);

        commitState();
        g_stats.uploadHeapSyncs.fetch_add(1ull, std::memory_order_relaxed);
        g_stats.uploadHeapBytes.fetch_add(totalDirtyBytes, std::memory_order_relaxed);
        if (profEnabled) {
            g_stats.profRangeUploadTicks.fetch_add(UmaQpcNow() - uploadStartTicks, std::memory_order_relaxed);
        }
        result.status = UmaBufferRefreshStatus::SyncedUploadHeap;
        result.recordedGpuCopy = false;
        return result;
    }

    ID3D12Device* device = ctx.device;
    ComPtr<ID3D12Device> deviceHold;
    if (FAILED(nativeBuffer->GetDevice(IID_PPV_ARGS(deviceHold.GetAddressOf()))) || !deviceHold) {
        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
        result.status = UmaBufferRefreshStatus::Error;
        return result;
    }
    if (!device) {
        device = deviceHold.Get();
    } else if (deviceHold.Get() != device) {
        ComPtr<IUnknown> ctxDevUnk;
        ComPtr<IUnknown> resDevUnk;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(ctxDevUnk.GetAddressOf()))) ||
            FAILED(deviceHold->QueryInterface(IID_PPV_ARGS(resDevUnk.GetAddressOf()))) ||
            ctxDevUnk.Get() != resDevUnk.Get()) {
            g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
            result.status = UmaBufferRefreshStatus::Error;
            return result;
        }
    }

    ComPtr<ID3D12Resource> stagingRes;
    UINT64 stagingOffset = 0ull;
    if (!StageUmaBufferPayload(tls.staging, *device, tls.dirtyPayload, stagingRes, stagingOffset)) {
        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
        result.status = UmaBufferRefreshStatus::Error;
        return result;
    }

    if (guardedMappingGeneration &&
        (QueryXMemMappingGenerationFast() != *guardedMappingGeneration ||
         gpuTracker.IsRangeWritten(nativeBuffer, nativeBaseOffset + guardedBegin, guardedEnd - guardedBegin))) {
        result.status = UmaBufferRefreshStatus::SkippedGpuWritten;
        return result;
    }
    if (!binding.IsCurrent(nativeBuffer)) {
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }

    if (ctx.deferGpuCopyToPrologue) {
        if (!EnqueueUmaBufferPrologueCopies(
                device, rec, binding, nativeBuffer, stagingRes.Get(), stagingOffset, tls.dirtySlices)) {
            g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
            result.status = UmaBufferRefreshStatus::Error;
            return result;
        }
        if (ctx.onGpuBufferCopy && ctx.listKey) {
            ctx.onGpuBufferCopy(ctx.listKey, nativeBuffer);
        }
    } else if (FAILED(RecordInlineUmaBufferCopies(
                   ctx, nativeBuffer, nativeBaseOffset, stagingRes.Get(), stagingOffset, tls.dirtySlices))) {
        g_stats.errors.fetch_add(1ull, std::memory_order_relaxed);
        result.status = UmaBufferRefreshStatus::Error;
        return result;
    }

    commitState();
    g_stats.defaultHeapSyncs.fetch_add(1ull, std::memory_order_relaxed);
    g_stats.defaultHeapBytes.fetch_add(totalDirtyBytes, std::memory_order_relaxed);
    if (profEnabled) {
        g_stats.profRangeUploadTicks.fetch_add(UmaQpcNow() - uploadStartTicks, std::memory_order_relaxed);
    }
    if (ctx.outRecordedGpuCopy) {
        *ctx.outRecordedGpuCopy = true;
    }
    result.status = UmaBufferRefreshStatus::SyncedDefaultHeap;
    result.recordedGpuCopy = true;
    return result;
}

} // namespace pc_compat::d3d12_internal::uma_refresh_detail

namespace pc_compat::d3d12_internal {

using namespace uma_refresh_detail;

HRESULT RecordExplicitCpuBufferUpload(
    const UmaBufferRefreshContext& ctx,
    ID3D12Resource* nativeBuffer,
    UINT64 bindingToken,
    UINT64 titleAddress,
    UINT64 nativeOffset,
    std::span<const std::byte> payload) noexcept
{
    if (!ctx.cmdList || !ctx.transferResources || !ctx.resourceRegistry || !nativeBuffer) {
        return E_INVALIDARG;
    }
    if (!bindingToken || titleAddress < 0x10000ull || payload.empty() ||
        payload.size() > UINT64_MAX - titleAddress || ctx.isInPlace || ctx.requireGpuReadOnlyUpload) {
        return S_FALSE;
    }
    const auto listType = ctx.cmdList->GetType();
    if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT && listType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        return S_FALSE;
    }
    const auto desc = nativeBuffer->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || nativeOffset >= desc.Width ||
        payload.size() > desc.Width - nativeOffset) {
        return S_FALSE;
    }

    D3D12_HEAP_PROPERTIES heap{};
    UINT32 inPlaceTag = 0u;
    UINT tagBytes = sizeof(inPlaceTag);
    if (FAILED(GetBufferBackingHeapProperties(*nativeBuffer, &heap, nullptr)) ||
        (heap.Type != D3D12_HEAP_TYPE_DEFAULT &&
         (heap.Type != D3D12_HEAP_TYPE_CUSTOM || heap.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE)) ||
        (SUCCEEDED(nativeBuffer->GetPrivateData(kScarlettInPlaceBufferGuid, &tagBytes, &inPlaceTag)) &&
         tagBytes == sizeof(inPlaceTag) && inPlaceTag == kScarlettInPlaceBufferTag) ||
        (IsWritableBufferUseTracked(nativeBuffer) && !ctx.writableBufferOwnership)) {
        return S_FALSE;
    }

    auto& registry = *ctx.resourceRegistry;
    ScarlettResourceAddressRegistry::ResolvedEntry registration{};
    if (!registry.ResolveBufferRegistration(bindingToken, registration) ||
        registration.native.Get() != nativeBuffer || titleAddress < registration.baseAddress) {
        return S_FALSE;
    }
    const UINT64 titleOffset = titleAddress - registration.baseAddress;
    if (titleOffset >= registration.backingBytes ||
        payload.size() > registration.backingBytes - titleOffset ||
        nativeOffset < registration.nativeBaseOffset ||
        nativeOffset - registration.nativeBaseOffset != titleOffset) {
        return S_FALSE;
    }
    bool hasBackingLayout = false;
    const auto layout = GetWritableBufferRegistrationLayout(registration, &hasBackingLayout);
    if (hasBackingLayout && !layout) {
        return S_FALSE;
    }

    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Device> recordingDevice;
    HRESULT hr = nativeBuffer->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
    if (FAILED(hr)) return hr;
    hr = ctx.cmdList->GetDevice(IID_PPV_ARGS(recordingDevice.GetAddressOf()));
    if (FAILED(hr)) return hr;
    if (!device || device.Get() != recordingDevice.Get() || (ctx.device && ctx.device != device.Get())) {
        return E_INVALIDARG;
    }

    auto* const tls = TryGetTlsScratch();
    ComPtr<ID3D12Resource> staging;
    UINT64 stagingOffset = 0ull;
    if (!tls || !StageUmaBufferPayload(tls->staging, *device.Get(), payload, staging, stagingOffset)) {
        return E_OUTOFMEMORY;
    }
    // Recheck after staging allocation. Submit-time validation of a retained
    // backing lease is independent of the current title address.
    if (layout) {
        const XMemCompatPhysicalLayoutLease* const leases[]{layout.get()};
        if (mapped_identity::WithPhysicalLayoutLeases(leases,
                [](void*) noexcept -> HRESULT { return S_OK; }, nullptr) != S_OK) {
            return S_FALSE;
        }
    }
    if (!registry.IsNativeBindingCurrent(nativeBuffer, bindingToken)) {
        return S_FALSE;
    }
    if (registration.proxy &&
        !cmdlist_core_detail::RetainTransferResourceDedup(*ctx.transferResources, registration.proxy.Get())) {
        return E_OUTOFMEMORY;
    }

    // Keep the page hashes and recorder-side GPU protection unchanged. This
    // recording owns an immutable byte version, including on native replay.
    const DirtySlice slice{nativeOffset, 0u, payload.size()};
    hr = RecordInlineUmaBufferCopies(ctx, nativeBuffer, 0ull, staging.Get(), stagingOffset, std::span(&slice, 1u));
    if (hr == S_OK && ctx.outRecordedGpuCopy) {
        *ctx.outRecordedGpuCopy = true;
    }
    return hr;
}

static UmaBufferRefreshResult RefreshUmaBufferRangeImpl(
    const UmaBufferRefreshContext& ctx,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    UINT64 offsetBytes,
    UINT64 rangeBytes,
    UINT64 bindingToken,
    UINT64 nativeBaseOffset,
    bool isProjectedBuffer,
    bool resourceIsNative,
    DeferredBufferRef* capture = nullptr) noexcept
{
    UmaBufferRefreshResult result{};
    if (!UmaBufferRefreshEnabled()) {
        result.status = UmaBufferRefreshStatus::Disabled;
        return result;
    }
    EnsureDirectStorageNotifyConnected();

    ID3D12Resource* const inputResource = nativeBuffer;
    const bool deferredHotPath =
        !capture && ctx.deferSyncToSubmit && !ctx.forceRescan && ctx.listKey != nullptr && !ctx.isInPlace;
    const UINT64 bucketGeneration =
        (ctx.listRecordingGeneration != 0ull) ? ctx.listRecordingGeneration : ctx.listGeneration;
    ThreadLocalScratch* tlsPtr = nullptr;
    ThreadLocalScratch::CmdListBindingCache::ListSlot* listCacheSlot = nullptr;
    size_t cacheSlotIdx = 0u;
    UINT64 curRegInstGen = 0ull;
    UINT64 curRegEpoch = 0ull;
    bool regCacheEligible = (bindingToken == 0ull);
    bool hadStaleListBindEpoch = false;
    ID3D12Resource* prevListBindNative = nullptr;
    // Hold a strong reference from lookup so weak expiry during revalidation cannot by itself classify the bind as local.
    std::shared_ptr<BufferSyncRecord> prevListBindRec;
    if (deferredHotPath && inputResource != nullptr && titleBaseAddr >= 0x10000ull &&
        rangeBytes != 0ull &&
        (isProjectedBuffer || nativeBaseOffset == 0ull) &&
        (!isProjectedBuffer || (bindingToken != 0ull && backingBytes != 0ull &&
            backingBytes <= UINT64_MAX - nativeBaseOffset &&
            backingBytes <= UINT64_MAX - titleBaseAddr))) {
        if (bindingToken != 0ull && ctx.resourceRegistry != nullptr) {
            curRegEpoch = ctx.resourceRegistry->BufferMutationEpoch();
            regCacheEligible = ((curRegEpoch & 1ull) == 0ull);
        }
        if (regCacheEligible) {
            tlsPtr = TryGetTlsScratch();
            if (tlsPtr) {
                if (bindingToken != 0ull) {
                    curRegInstGen = tlsPtr->registryTracker.InstanceGenFor(ctx.resourceRegistry);
                }
                const UINT64 curResetEp = g_resetEpoch.load(std::memory_order_acquire);
                const UINT64 curForgetEp = g_listForgetEpoch.load(std::memory_order_acquire);
                listCacheSlot = &tlsPtr->listBindingCache.AcquireListSlot(
                    ctx.device, ctx.listKey, ctx.listIdentity, bucketGeneration,
                    curResetEp, curForgetEp);
                uint64_t h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(inputResource)) >> 4u;
                h ^= bindingToken * 0x9E3779B97F4A7C15ull;
                h ^= nativeBaseOffset * 0xBF58476D1CE4E5B9ull;
                h ^= h >> 33u;
                h *= 0xFF51AFD7ED558CCDull;
                h ^= h >> 33u;
                cacheSlotIdx = static_cast<size_t>(h) &
                    (ThreadLocalScratch::CmdListBindingCache::kSlots - 1u);
                if (listCacheSlot->slotGen[cacheSlotIdx] == listCacheSlot->entryGen) {
                    auto& e = listCacheSlot->entries[cacheSlotIdx];
                    if (e.inputResource == inputResource &&
                        e.titleBaseAddr == titleBaseAddr &&
                        e.backingBytes == backingBytes &&
                        e.bindingToken == bindingToken &&
                        e.nativeBaseOffset == nativeBaseOffset &&
                        e.isProjectedBuffer == isProjectedBuffer &&
                        e.requireGpuReadOnlyUpload == ctx.requireGpuReadOnlyUpload &&
                        (bindingToken == 0ull || e.registryInstanceGen == curRegInstGen)) {
                        if (bindingToken != 0ull && e.registryEpoch != curRegEpoch) {
                            hadStaleListBindEpoch = true;
                            prevListBindNative = e.nativeBuffer;
                            prevListBindRec = e.record.lock();
                        } else {
                            if (e.skipKind != 0u) {
                                AddPendingHotCall(*tlsPtr);
                                tlsPtr->pendingHot.listCacheHits.fetch_add(1ull, std::memory_order_relaxed);
                                result.status = UmaBufferRefreshStatus::UpToDate;
                                return result;
                            }
                            if (e.clampedSpan == 0ull || offsetBytes >= e.clampedSpan) {
                                AddPendingHotCall(*tlsPtr);
                                result.status = UmaBufferRefreshStatus::SkippedInvalid;
                                return result;
                            }
                            const UINT64 endBytes = (rangeBytes <= e.clampedSpan - offsetBytes)
                                ? (offsetBytes + rangeBytes)
                                : e.clampedSpan;
                            if (offsetBytes >= e.coveredBegin && endBytes <= e.coveredEnd) {
                                AddPendingHotCall(*tlsPtr);
                                tlsPtr->pendingHot.memoSkips.fetch_add(1ull, std::memory_order_relaxed);
                                tlsPtr->pendingHot.listCacheHits.fetch_add(1ull, std::memory_order_relaxed);
                                result.status = UmaBufferRefreshStatus::UpToDate;
                                return result;
                            }
                            if (auto rec = e.record.lock()) {
                                if (rec->alive.load(std::memory_order_acquire) &&
                                    rec->nativeBuffer == e.nativeBuffer) {
                                    const uint8_t curSkip = rec->bindlessSkipKind.load(std::memory_order_acquire);
                                    if (curSkip != 0u) {
                                        e.skipKind = curSkip;
                                        AddPendingHotCall(*tlsPtr);
                                        tlsPtr->pendingHot.listCacheHits.fetch_add(1ull, std::memory_order_relaxed);
                                        result.status = UmaBufferRefreshStatus::UpToDate;
                                        return result;
                                    }
                                    UmaBufferBinding fastBinding;
                                    fastBinding.token = bindingToken;
                                    fastBinding.nativeBaseOffset = nativeBaseOffset;
                                    fastBinding.isProjectedBuffer = isProjectedBuffer;
                                    if (bindingToken != 0ull && ctx.resourceRegistry) {
                                        fastBinding.registry = ctx.resourceRegistry->weak_from_this();
                                    }
                                    const bool recorded = RecordListDeferredBufferRefWithBucket(
                                        listCacheSlot->bucketOpaque, ctx.device, ctx.listKey,
                                        ctx.listIdentity, bucketGeneration,
                                        rec, e.nativeBuffer, titleBaseAddr, backingBytes,
                                        offsetBytes, endBytes, ctx.requireGpuReadOnlyUpload, fastBinding);
                                    if (recorded) {
                                        if (offsetBytes <= e.coveredEnd && endBytes >= e.coveredBegin) {
                                            e.coveredBegin = (std::min)(e.coveredBegin, offsetBytes);
                                            e.coveredEnd = (std::max)(e.coveredEnd, endBytes);
                                        } else {
                                            e.coveredBegin = offsetBytes;
                                            e.coveredEnd = endBytes;
                                        }
                                        AddPendingHotCall(*tlsPtr);
                                        tlsPtr->pendingHot.memoSkips.fetch_add(1ull, std::memory_order_relaxed);
                                        tlsPtr->pendingHot.listCacheHits.fetch_add(1ull, std::memory_order_relaxed);
                                        result.status = UmaBufferRefreshStatus::UpToDate;
                                        return result;
                                    }
                                    // Recording failed: fall through to the
                                    // general path (eventually immediate sync)
                                    // instead of reporting the range covered.
                                }
                            }
                            listCacheSlot->slotGen[cacheSlotIdx] = 0u;
                        }
                    }
                }
                // Reached without a hit return: the eligible lookup missed.
                tlsPtr->pendingHot.listCacheMisses.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
    }

    ComPtr<ID3D12Resource> unwrappedNative;
    bool wasWrapped = false;
    if (nativeBuffer && !resourceIsNative) {
        if (!pc_compat::UnwrapScarlettNativeResource(nativeBuffer, unwrappedNative, &wasWrapped)) {
            if (hadStaleListBindEpoch) {
                g_stats.attrListBindInvalidLocal.fetch_add(1ull, std::memory_order_relaxed);
            }
            result.status = UmaBufferRefreshStatus::SkippedInvalid;
            return result;
        }
        if (wasWrapped) {
            nativeBuffer = unwrappedNative.Get();
        }
    }
    if (!nativeBuffer || titleBaseAddr < 0x10000ull || rangeBytes == 0ull ||
        (!isProjectedBuffer && nativeBaseOffset != 0ull) ||
        (isProjectedBuffer && (bindingToken == 0ull || backingBytes == 0ull ||
            backingBytes > UINT64_MAX - nativeBaseOffset || backingBytes > UINT64_MAX - titleBaseAddr))) {
        if (hadStaleListBindEpoch) {
            g_stats.attrListBindInvalidLocal.fetch_add(1ull, std::memory_order_relaxed);
        }
        result.status = UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    if (tlsPtr) {
        AddPendingHotCall(*tlsPtr);
    } else {
        g_stats.calls.fetch_add(1ull, std::memory_order_relaxed);
    }
    if (ctx.isInPlace) {
        result.status = UmaBufferRefreshStatus::UpToDate;
        return result;
    }

    UmaBufferBinding binding;
    binding.nativeBaseOffset = nativeBaseOffset;
    binding.isProjectedBuffer = isProjectedBuffer;
    if (bindingToken != 0ull) {
        binding.token = bindingToken;
        if (ctx.resourceRegistry) {
            binding.registry = ctx.resourceRegistry->weak_from_this();
        }
        if (!binding.IsCurrent(nativeBuffer)) {
            if (hadStaleListBindEpoch) {
                g_stats.attrListBindInvalidLocal.fetch_add(1ull, std::memory_order_relaxed);
            }
            result.status = UmaBufferRefreshStatus::SkippedInvalid;
            return result;
        }
    }

    auto rec = AcquireBufferRecord(nativeBuffer, binding);
    if (!rec) {
        if (hadStaleListBindEpoch) {
            g_stats.attrListBindInvalidLocal.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (tlsPtr) FlushPendingHotStats(*tlsPtr);
        result.status = binding.IsCurrent(nativeBuffer)
            ? UmaBufferRefreshStatus::Error : UmaBufferRefreshStatus::SkippedInvalid;
        return result;
    }
    if (hadStaleListBindEpoch) {
        const bool sameBind =
            (nativeBuffer == prevListBindNative) &&
            (prevListBindRec != nullptr) &&
            (prevListBindRec.get() == rec.get()) &&
            rec->alive.load(std::memory_order_acquire);
        if (sameBind && ctx.resourceRegistry &&
            ctx.resourceRegistry->BufferMutationEpoch() == curRegEpoch) {
            g_stats.attrListBindInvalidUnrelated.fetch_add(1ull, std::memory_order_relaxed);
        } else if (!sameBind) {
            g_stats.attrListBindInvalidLocal.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    const auto storeListCacheEntry = [&](uint8_t skipKindVal, UINT64 spanVal, UINT64 covBegin, UINT64 covEnd) noexcept {
        if (!listCacheSlot || (wasWrapped && bindingToken == 0ull)) {
            return;
        }
        if (bindingToken != 0ull &&
            (!ctx.resourceRegistry || ctx.resourceRegistry->BufferMutationEpoch() != curRegEpoch)) {
            return;
        }
        auto& dst = listCacheSlot->entries[cacheSlotIdx];
        dst.inputResource = inputResource;
        dst.nativeBuffer = nativeBuffer;
        dst.titleBaseAddr = titleBaseAddr;
        dst.backingBytes = backingBytes;
        dst.bindingToken = bindingToken;
        dst.nativeBaseOffset = nativeBaseOffset;
        dst.clampedSpan = spanVal;
        dst.coveredBegin = covBegin;
        dst.coveredEnd = covEnd;
        dst.registryInstanceGen = curRegInstGen;
        dst.registryEpoch = curRegEpoch;
        dst.record = rec;
        dst.skipKind = skipKindVal;
        dst.isProjectedBuffer = isProjectedBuffer;
        dst.requireGpuReadOnlyUpload = ctx.requireGpuReadOnlyUpload;
        listCacheSlot->slotGen[cacheSlotIdx] = listCacheSlot->entryGen;
        if (tlsPtr) {
            tlsPtr->pendingHot.listCacheInserts.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            g_stats.listCacheInserts.fetch_add(1ull, std::memory_order_relaxed);
        }
    };
    if (const uint8_t skipKind = rec->bindlessSkipKind.load(std::memory_order_acquire); skipKind != 0u) {
        storeListCacheEntry(skipKind, 0ull, 0ull, 0ull);
        result.status = UmaBufferRefreshStatus::UpToDate;
        return result;
    }

    // Phase 7A Submission-Grouped Deferred Recording Path:
    // Record (nativeBuffer, offset, end) into listKey's O(1) dedup bucket and defer
    // WriteWatch draining, radix checks, and upload staging until ExecuteCommandLists.
    if (capture || (ctx.deferSyncToSubmit && !ctx.forceRescan && ctx.listKey != nullptr)) {
        if (!rec->initialized.load(std::memory_order_acquire)) {
            std::unique_lock<std::shared_mutex> initLock(rec->syncMutex);
            if (!rec->alive.load(std::memory_order_acquire) || !binding.IsCurrent(nativeBuffer)) {
                result.status = UmaBufferRefreshStatus::SkippedInvalid;
                return result;
            }
            if (!rec->initialized.load(std::memory_order_relaxed)) {
                // Snapshot GPU-written ownership NOW (before any subsequent MarkWritten on
                // this draw/dispatch) so CPU-initialized RW UAV buffers land cleanly at submit.
                // Monotonic OR preserves any concurrent NoteSubmittedGpuWriteOnUmaBuffer(true).
                auto& tracker = pc_compat::GpuWrittenResourceTracker::Instance();
                const bool alreadyGpuWritten =
                    rec->initialWasGpuWritten.load(std::memory_order_acquire) ||
                    ctx.requireGpuReadOnlyUpload ||
                    (isProjectedBuffer ? tracker.IsRangeWritten(nativeBuffer, nativeBaseOffset, backingBytes)
                                       : tracker.QueryOwnership(nativeBuffer).ownership !=
                                             pc_compat::GpuWrittenResourceTracker::ResourceOwnership::CpuOwned);
                if (alreadyGpuWritten) {
                    rec->initialWasGpuWritten.store(true, std::memory_order_release);
                }
                bool deferredLazy = false;
                bool wholeGpuSkip = false;
                if (!InitializeBufferRecordLocked(
                    *rec, nativeBuffer, titleBaseAddr, backingBytes, binding,
                    ctx.isInPlace, /*deferUntilReferenced=*/true, /*hasValidCmdListForDefault=*/false,
                    /*forceRescan=*/false, deferredLazy, wholeGpuSkip) && isProjectedBuffer) {
                    result.status = UmaBufferRefreshStatus::SkippedInvalid;
                    return result;
                }
            }
        }
        if (const uint8_t skipKind = rec->bindlessSkipKind.load(std::memory_order_acquire); skipKind != 0u) {
            storeListCacheEntry(skipKind, 0ull, 0ull, 0ull);
            result.status = UmaBufferRefreshStatus::UpToDate;
            return result;
        }
        const UINT64 clampedSpan = (bindingToken == 0ull && rec->effectiveSpan > 0ull)
            ? rec->effectiveSpan : backingBytes;
        if (clampedSpan == 0ull || offsetBytes >= clampedSpan) {
            result.status = UmaBufferRefreshStatus::SkippedInvalid;
            return result;
        }
        const UINT64 endBytes = (rangeBytes <= clampedSpan - offsetBytes)
            ? (offsetBytes + rangeBytes)
            : clampedSpan;
        if (capture) {
            *capture = {rec, rec.get(), nativeBuffer, titleBaseAddr, backingBytes, offsetBytes, endBytes,
                        ctx.requireGpuReadOnlyUpload, std::move(binding)};
            result.status = UmaBufferRefreshStatus::UpToDate;
            return result;
        }
        std::weak_ptr<void> fallbackBucket;
        if (!RecordListDeferredBufferRefWithBucket(
                listCacheSlot ? listCacheSlot->bucketOpaque : fallbackBucket,
                ctx.device, ctx.listKey, ctx.listIdentity, bucketGeneration,
                rec, nativeBuffer, titleBaseAddr, backingBytes, offsetBytes, endBytes,
                ctx.requireGpuReadOnlyUpload, binding)) {
            // Deferred registration failed; sync immediately rather than
            // reporting the range covered and losing the refresh.
            return SyncBufferRangeNow(
                ctx, rec, binding, nativeBuffer, titleBaseAddr, backingBytes, offsetBytes, rangeBytes,
                /*preDrainedRadixEpoch=*/0ull);
        }
        storeListCacheEntry(0u, clampedSpan, offsetBytes, endBytes);
        if (tlsPtr) {
            tlsPtr->pendingHot.memoSkips.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            g_stats.memoSkips.fetch_add(1ull, std::memory_order_relaxed);
        }
        result.status = UmaBufferRefreshStatus::UpToDate;
        result.recordedGpuCopy = false;
        return result;
    }

    // Immediate path (unit tests, forceRescan, or callers without listKey).
    return SyncBufferRangeNow(
        ctx, rec, binding, nativeBuffer, titleBaseAddr, backingBytes, offsetBytes, rangeBytes,
        /*preDrainedRadixEpoch=*/0ull);
}

UmaBufferRefreshResult uma_refresh_detail::CaptureBindlessDeferredBufferRef(
    const UmaBufferRefreshContext& ctx,
    const ThreadLocalScratch::CoalescedBufferSpan& span,
    DeferredBufferRef& out) noexcept
{
    out = {};
    return RefreshUmaBufferRangeImpl(
        ctx, span.res, span.baseAddress, span.backingBytes, span.begin, span.end - span.begin, span.bindingToken,
        span.nativeBaseOffset, span.isProjectedBuffer, /*resourceIsNative=*/true, &out);
}

UmaBufferRefreshResult RefreshUmaBufferRange(
    const UmaBufferRefreshContext& ctx,
    ID3D12Resource* resource,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    UINT64 offsetBytes,
    UINT64 rangeBytes,
    UINT64 bindingToken,
    UINT64 nativeBaseOffset,
    bool isProjectedBuffer) noexcept
{
    return RefreshUmaBufferRangeImpl(
        ctx, resource, titleBaseAddr, backingBytes, offsetBytes, rangeBytes,
        bindingToken, nativeBaseOffset, isProjectedBuffer, /*resourceIsNative=*/false);
}

UmaBufferRefreshResult RefreshUnwrappedUmaBufferRange(
    const UmaBufferRefreshContext& ctx,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    UINT64 offsetBytes,
    UINT64 rangeBytes,
    UINT64 bindingToken,
    UINT64 nativeBaseOffset,
    bool isProjectedBuffer) noexcept
{
#if defined(_DEBUG)
    assert(pc_compat::ScarlettResource::TryFromResource(nativeBuffer) == nullptr);
#endif
    return RefreshUmaBufferRangeImpl(
        ctx, nativeBuffer, titleBaseAddr, backingBytes, offsetBytes, rangeBytes,
        bindingToken, nativeBaseOffset, isProjectedBuffer, /*resourceIsNative=*/true);
}

namespace {

using PfnUmaQueryMappedIdentityRange = decltype(&XMemCompatQueryMappedIdentityRange);

PfnUmaQueryMappedIdentityRange ResolveUmaQueryMappedIdentityRange() noexcept
{
    static std::atomic<PfnUmaQueryMappedIdentityRange> s_fn{nullptr};
    static std::atomic<HMODULE> s_checkedMod{nullptr};
    auto fn = s_fn.load(std::memory_order_acquire);
    if (!fn) {
        if (const HMODULE mod = ::GetModuleHandleW(L"xmem.dll")) {
            if (mod != s_checkedMod.load(std::memory_order_acquire)) {
                fn = reinterpret_cast<PfnUmaQueryMappedIdentityRange>(
                    ::GetProcAddress(mod, "XMemCompatQueryMappedIdentityRange"));
                if (fn) {
                    s_fn.store(fn, std::memory_order_release);
                }
                s_checkedMod.store(mod, std::memory_order_release);
            } else {
                fn = s_fn.load(std::memory_order_acquire);
            }
        }
    }
    return fn;
}

} // namespace

HRESULT BuildSubmissionUmaPlan(
    ID3D12Device* desktopDevice,
    std::span<const UmaSubmittedListKey> submittedLists,
    bool buildReadbackWaitRanges,
    SubmissionUmaPlan& outPlan) noexcept
{
    outPlan.Clear();
    if (submittedLists.empty()) {
        return S_OK;
    }
    const bool profEnabled = PhaseProfileEnabled();
    const UINT64 colStart = profEnabled ? UmaQpcNow() : 0ull;
    const bool collectUma = (desktopDevice != nullptr) && UmaBufferRefreshEnabled();
    static thread_local SubmissionUmaAccessRefs access;
    static thread_local std::vector<const DeferredBufferRef*> orderedRefs;
    // Read each bucket once. Shared access plans are retained rather than
    // expanded under a recording's bucket lock.
    const HRESULT collectionHr = CollectSubmissionBatchForLists(
        desktopDevice, submittedLists, collectUma ? &access : nullptr, &outPlan.gpuWrites);
    if (FAILED(collectionHr)) return collectionHr;
    MergeGpuWriteRangesInPlace(outPlan.gpuWrites);

    if (!collectUma || access.Empty()) {
        if (profEnabled) {
            g_stats.profSyncCollectTicks.fetch_add(UmaQpcNow() - colStart, std::memory_order_relaxed);
        }
        return S_OK;
    }

    const auto lessRange = [](const DeferredBufferRef& a, const DeferredBufferRef& b) noexcept {
        if (a.nativeBuffer != b.nativeBuffer) return a.nativeBuffer < b.nativeBuffer;
        if (a.requireGpuReadOnlyUpload != b.requireGpuReadOnlyUpload)
            return a.requireGpuReadOnlyUpload < b.requireGpuReadOnlyUpload;
        if (a.binding.token != b.binding.token) return a.binding.token < b.binding.token;
        if (a.begin != b.begin) return a.begin < b.begin;
        return a.end < b.end;
    };
    const auto sameBacking = [](const DeferredBufferRef& a, const DeferredBufferRef& b) noexcept {
        return a.nativeBuffer == b.nativeBuffer && a.titleBaseAddr == b.titleBaseAddr &&
            a.backingBytes == b.backingBytes && a.requireGpuReadOnlyUpload == b.requireGpuReadOnlyUpload &&
            a.binding == b.binding && a.recordRaw == b.recordRaw &&
            !a.record.owner_before(b.record) && !b.record.owner_before(a.record);
    };
    const auto appendMergedEntries = [&](size_t count, auto refAt) {
        for (size_t i = 0u; i < count;) {
            auto& ref = refAt(i++);
            auto rec = ref.record.lock();
            if (!rec) continue;

            // Keep the same record pin for the gap policy and final entry.
            // Sorted ranges have the earliest begin for this merged interval.
            UINT64 end = ref.end;
            bool allowGapMerge = !ref.requireGpuReadOnlyUpload && ref.backingBytes <= kTitlePageBytes;
            if (i < count && !ref.requireGpuReadOnlyUpload && !allowGapMerge &&
                ref.backingBytes <= kWholeBufferSyncCapBytes) {
                const uint8_t dom = rec->domainSnapshot.load(std::memory_order_acquire);
                allowGapMerge = dom == static_cast<uint8_t>(SyncDomain::XmemWriteWatch) ||
                    dom == static_cast<uint8_t>(SyncDomain::NativeWriteWatch);
            }
            while (i < count && (allowGapMerge || refAt(i).begin <= end) && sameBacking(ref, refAt(i))) {
                end = (std::max)(end, refAt(i).end);
                ++i;
            }
            if (end <= ref.begin || !ref.nativeBuffer || !rec->alive.load(std::memory_order_acquire) ||
                rec->nativeBuffer != ref.nativeBuffer ||
                rec->bindlessSkipKind.load(std::memory_order_acquire) != 0u ||
                !ref.binding.IsCurrent(ref.nativeBuffer)) {
                continue;
            }
            outPlan.entries.push_back(SubmissionUmaPlan::Entry{
                std::move(rec),
                ref.nativeBuffer,
                ref.titleBaseAddr,
                ref.backingBytes,
                ref.begin,
                end,
                ref.requireGpuReadOnlyUpload,
                std::move(ref.binding)});
        }
    };
    try {
        if (access.bindlessPlans.empty()) {
            std::sort(access.ranges.begin(), access.ranges.end(), lessRange);
            appendMergedEntries(access.ranges.size(), [&](size_t i) -> DeferredBufferRef& { return access.ranges[i]; });
        } else {
            // Only order borrowed references when immutable plans participate.
            // The retained plans and local ranges keep every pointer valid.
            size_t count = access.ranges.size();
            for (const auto& plan : access.bindlessPlans) count += plan->refs.size();
            orderedRefs.reserve(count);
            for (const auto& ref : access.ranges) orderedRefs.push_back(&ref);
            for (const auto& plan : access.bindlessPlans) {
                for (const auto& ref : plan->refs) orderedRefs.push_back(&ref);
            }
            std::sort(orderedRefs.begin(), orderedRefs.end(), [&](const auto* a, const auto* b) noexcept {
                return lessRange(*a, *b);
            });
            appendMergedEntries(orderedRefs.size(), [&](size_t i) -> const DeferredBufferRef& { return *orderedRefs[i]; });
        }
    } catch (...) {
        orderedRefs.clear();
        access.Clear();
        outPlan.Clear();
        return E_OUTOFMEMORY;
    }
    orderedRefs.clear();
    access.Clear();

    outPlan.mappingGen = QueryXMemMappingGenerationFast();
    if (buildReadbackWaitRanges && !outPlan.entries.empty()) {
        const auto queryIdentityRange = ResolveUmaQueryMappedIdentityRange();
        std::array<XMemCompatPageIdentityEntry, 64u> pageIdentities{};
        std::vector<pc_compat::ReadbackPublicationRange> physScratch;
        auto& outRanges = outPlan.readbackWaitRanges;
        try {
            outRanges.reserve(outPlan.entries.size() * 2u);
            for (const auto& entry : outPlan.entries) {
                if (entry.titleBaseAddr < 0x10000ull || entry.end <= entry.begin) {
                    continue;
                }
                const UINT64 span = entry.end - entry.begin;
                if (entry.begin > UINT64_MAX - entry.titleBaseAddr ||
                    span > UINT64_MAX - (entry.titleBaseAddr + entry.begin)) {
                    continue;
                }
                const ID3D12Resource* const consumerNative = entry.nativeBuffer;
                const UINT64 rawBegin = entry.titleBaseAddr + entry.begin;
                outRanges.push_back(DeferredUmaSyncRange{
                    pc_compat::ReadbackPublicationRange{rawBegin, rawBegin + span}, consumerNative});
                UINT64 cachedCpuBase = 0ull;
                if (entry.record && entry.record->initialized.load(std::memory_order_acquire)) {
                    cachedCpuBase = entry.record->cpuBaseAddr;
                }
                if (cachedCpuBase >= 0x10000ull &&
                    cachedCpuBase != entry.titleBaseAddr &&
                    entry.begin <= UINT64_MAX - cachedCpuBase &&
                    span <= UINT64_MAX - (cachedCpuBase + entry.begin)) {
                    const UINT64 cpuBegin = cachedCpuBase + entry.begin;
                    outRanges.push_back(DeferredUmaSyncRange{
                        pc_compat::ReadbackPublicationRange{cpuBegin, cpuBegin + span}, consumerNative});
                }
                if (queryIdentityRange && span <= kWholeBufferSyncCapBytes) {
                    UINT32 pageCount = 0u;
                    UINT64 mappingGen = 0ull;
                    if (queryIdentityRange(
                            rawBegin, static_cast<SIZE_T>(span),
                            pageIdentities.data(), static_cast<UINT32>(pageIdentities.size()),
                            &pageCount, &mappingGen) != FALSE &&
                        pageCount > 0u) {
                        UINT64 curRaw = rawBegin;
                        UINT64 rem = span;
                        for (UINT32 pi = 0u; pi < pageCount && rem > 0ull; ++pi) {
                            const UINT64 chunk =
                                (std::min)(rem, kTitlePageBytes - (curRaw & (kTitlePageBytes - 1ull)));
                            const auto& id = pageIdentities[pi];
                            if (id.cpuVa >= 0x10000ull && id.cpuVa != curRaw &&
                                chunk <= UINT64_MAX - id.cpuVa) {
                                outRanges.push_back(DeferredUmaSyncRange{
                                    pc_compat::ReadbackPublicationRange{id.cpuVa, id.cpuVa + chunk},
                                    consumerNative});
                            }
                            if (id.physicalPfn != 0ull) {
                                physScratch.clear();
                                pc_compat::AppendReadbackPhysicalRange(
                                    physScratch, id.physicalPfn, id.cpuVa ? id.cpuVa : curRaw, chunk);
                                for (const auto& pr : physScratch) {
                                    outRanges.push_back(DeferredUmaSyncRange{pr, consumerNative});
                                }
                            }
                            curRaw += chunk;
                            rem -= chunk;
                        }
                    }
                }
            }
        } catch (...) {
            outPlan.Clear();
            return E_OUTOFMEMORY;
        }
        if (outRanges.size() > 1u) {
            std::sort(outRanges.begin(), outRanges.end(),
                [](const DeferredUmaSyncRange& a, const DeferredUmaSyncRange& b) noexcept {
                    if (a.range.begin != b.range.begin) return a.range.begin < b.range.begin;
                    return a.nativeBuffer < b.nativeBuffer;
                });
            size_t used = 0u;
            for (const auto& r : outRanges) {
                if (used > 0u &&
                    outRanges[used - 1u].nativeBuffer == r.nativeBuffer &&
                    r.range.begin <= outRanges[used - 1u].range.end) {
                    outRanges[used - 1u].range.end =
                        (std::max)(outRanges[used - 1u].range.end, r.range.end);
                } else {
                    outRanges[used++] = r;
                }
            }
            outRanges.resize(used);
        }
    }

    if (profEnabled) {
        g_stats.profSyncCollectTicks.fetch_add(UmaQpcNow() - colStart, std::memory_order_relaxed);
    }
    return S_OK;
}

// Checked form for the queue submission path; the void entry below keeps
// existing test and helper callers source-compatible.
HRESULT ExecuteSubmissionUmaPlanChecked(
    ID3D12Device* desktopDevice,
    const SubmissionUmaPlan& plan,
    bool waitedForReadbacks) noexcept
{
    if (plan.entries.empty()) {
        return S_OK;
    }
    if (!desktopDevice) {
        return E_INVALIDARG;
    }
    if (!UmaBufferRefreshEnabled()) {
        return S_OK;
    }
    HRESULT executeResult = S_OK;
    EnsureDirectStorageNotifyConnected();
    const bool profEnabled = PhaseProfileEnabled();
    const UINT64 l1Start = profEnabled ? UmaQpcNow() : 0ull;
    const UINT64 curXmemGenNow = QueryXMemMappingGenerationFast();
    const bool revalidateBindings = waitedForReadbacks && (curXmemGenNow != plan.mappingGen);

    // Phase 14 Locality-Bucketed (16 MiB) XMem WriteWatch Drain over already-pinned entries.
    static thread_local std::vector<pc_compat::ScarlettWriteWatchJournal::XmemPageRange> tlXmemRanges;
    static thread_local std::vector<uint8_t> tlXmemSpanOk;
    static thread_local std::vector<size_t> tlBatchToXmemIdx;
    static thread_local std::vector<uint8_t> tlEntryLive;
    tlXmemRanges.clear();
    bool hasDrainMask = false;
    try {
        tlBatchToXmemIdx.assign(plan.entries.size(), SIZE_MAX);
        tlEntryLive.assign(plan.entries.size(), 0u);
        hasDrainMask = true;
    } catch (...) {
        tlBatchToXmemIdx.clear();
        tlEntryLive.clear();
    }
    for (size_t i = 0u; hasDrainMask && i < plan.entries.size(); ++i) {
        const auto& entry = plan.entries[i];
        const auto& rec = entry.record;
        if (!rec || !rec->alive.load(std::memory_order_acquire) ||
            rec->nativeBuffer != entry.nativeBuffer || entry.end <= entry.begin ||
            rec->bindlessSkipKind.load(std::memory_order_acquire) != 0u ||
            (revalidateBindings && !entry.binding.IsCurrent(entry.nativeBuffer))) {
            continue;
        }
        tlEntryLive[i] = 1u;
        const uint8_t domSnap = rec->domainSnapshot.load(std::memory_order_acquire);
        if (domSnap != static_cast<uint8_t>(SyncDomain::XmemWriteWatch) &&
            domSnap != static_cast<uint8_t>(SyncDomain::Unclassified)) {
            continue;
        }
        std::shared_lock<std::shared_mutex> sl(rec->syncMutex);
        if (!rec->alive.load(std::memory_order_acquire) ||
            rec->nativeBuffer != entry.nativeBuffer ||
            (entry.binding.token != 0ull && rec->binding != entry.binding) ||
            rec->effectiveSpan == 0ull) {
            continue;
        }
        UINT64 cpuBase = 0ull;
        UINT64 vadBase = 0ull;
        bool useBlockSlice = false;
        if (rec->domain == SyncDomain::XmemWriteWatch) {
            if (rec->cpuBaseAddr < 0x10000ull) {
                continue;
            }
            cpuBase = rec->cpuBaseAddr;
            vadBase = rec->xmemVadBase;
            useBlockSlice = !rec->blockSyncedEpoch.empty();
        } else if (rec->domain == SyncDomain::Unclassified &&
                   rec->initialized.load(std::memory_order_acquire) &&
                   rec->titleBaseAddr >= 0x10000ull &&
                   rec->effectiveSpan <= SIZE_MAX) {
            UINT64 probeCpu = 0ull;
            if (ResolveContiguousCpuRange(rec->titleBaseAddr, rec->effectiveSpan, probeCpu) &&
                probeCpu >= 0x10000ull &&
                GetWriteWatchJournal().HasXmemWriteWatch(
                    reinterpret_cast<const void*>(static_cast<uintptr_t>(probeCpu)),
                    static_cast<size_t>(rec->effectiveSpan))) {
                cpuBase = probeCpu;
            } else if (GetWriteWatchJournal().HasXmemWriteWatch(
                           reinterpret_cast<const void*>(static_cast<uintptr_t>(rec->titleBaseAddr)),
                           static_cast<size_t>(rec->effectiveSpan))) {
                cpuBase = rec->titleBaseAddr;
            } else {
                continue;
            }
            MEMORY_BASIC_INFORMATION wwMbi{};
            if (::VirtualQuery(
                    reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(cpuBase)),
                    &wwMbi, sizeof(wwMbi)) == sizeof(wwMbi) &&
                wwMbi.AllocationBase != nullptr) {
                vadBase = static_cast<UINT64>(reinterpret_cast<uintptr_t>(wwMbi.AllocationBase));
            }
            useBlockSlice = (rec->effectiveSpan > kWholeBufferSyncCapBytes);
        } else {
            continue;
        }
        UINT64 drainBegin = 0ull;
        UINT64 drainEnd = rec->effectiveSpan;
        if (useBlockSlice) {
            const UINT64 reqBegin = (std::min)(entry.begin, rec->effectiveSpan);
            const UINT64 reqEnd = (std::min)(entry.end, rec->effectiveSpan);
            if (reqEnd <= reqBegin) {
                continue;
            }
            const size_t numBlocks = !rec->blockSyncedEpoch.empty()
                ? rec->blockSyncedEpoch.size()
                : static_cast<size_t>((rec->effectiveSpan + kTitlePageBytes - 1ull) >> kLargePageShift);
            if (numBlocks == 0u) {
                continue;
            }
            const size_t firstBlk = static_cast<size_t>(reqBegin >> kLargePageShift);
            const size_t lastBlk = (std::min)(
                static_cast<size_t>((reqEnd - 1ull) >> kLargePageShift),
                numBlocks - 1u);
            drainBegin = static_cast<UINT64>(firstBlk) << kLargePageShift;
            drainEnd = (std::min)(rec->effectiveSpan, static_cast<UINT64>(lastBlk + 1u) << kLargePageShift);
        }
        if (drainEnd > drainBegin && drainBegin <= UINT64_MAX - cpuBase) {
            const UINT64 spanStart = cpuBase + drainBegin;
            const UINT64 spanLen = drainEnd - drainBegin;
            const UINT64 spanEnd = (spanLen <= UINT64_MAX - spanStart)
                ? (spanStart + spanLen)
                : UINT64_MAX;
            constexpr UINT64 kMaxCoalescedSpanBytes = 16ull << 20u;
            const UINT64 vadKey =
                (spanLen < kMaxCoalescedSpanBytes &&
                 vadBase != 0ull && spanStart >= vadBase)
                ? vadBase
                : 0ull;
            try {
                const size_t xIdx = tlXmemRanges.size();
                tlXmemRanges.push_back(pc_compat::ScarlettWriteWatchJournal::XmemPageRange{
                    static_cast<uintptr_t>(spanStart),
                    static_cast<uintptr_t>(spanEnd),
                    static_cast<uintptr_t>(vadKey)});
                tlBatchToXmemIdx[i] = xIdx;
            } catch (...) {
            }
        }
    }
    if (profEnabled) {
        g_stats.profSyncLoop1Ticks.fetch_add(UmaQpcNow() - l1Start, std::memory_order_relaxed);
    }

    uint64_t drainEpoch = 0ull;
    if (!tlXmemRanges.empty()) {
        const UINT64 wwStart = profEnabled ? UmaQpcNow() : 0ull;
        try {
            tlXmemSpanOk.assign(tlXmemRanges.size(), 0u);
        } catch (...) {
            tlXmemSpanOk.clear();
        }
        uint64_t batchWwSyscalls = 0ull;
        drainEpoch = GetWriteWatchJournal().DrainXmemRangesToRadix(
            tlXmemRanges, &batchWwSyscalls, nullptr, nullptr, tlXmemSpanOk);
        if (drainEpoch == 0ull) {
            drainEpoch = pc_compat::UmaPageEpochRadix::SharedInstance().CurrentEpoch();
        }
        g_stats.wwDrainCalls.fetch_add(1ull, std::memory_order_relaxed);
        if (profEnabled) {
            g_stats.profRangeWwTicks.fetch_add(UmaQpcNow() - wwStart, std::memory_order_relaxed);
            g_stats.profWwCalls.fetch_add(1ull, std::memory_order_relaxed);
            g_stats.profWwSyscalls.fetch_add(batchWwSyscalls, std::memory_order_relaxed);
        }
    }

    const UINT64 l2Start = profEnabled ? UmaQpcNow() : 0ull;
    BatchSyncContext batchSync{};
    batchSync.curXmemGen = QueryXMemMappingGenerationFast();
    batchSync.curStreamRemapEpoch = g_streamingPoolRemapEpoch.load(std::memory_order_acquire);
    batchSync.phaseProfileEnabled = profEnabled;
    uint64_t qRadixEp = 0ull;
    if (pc_compat::UmaPageEpochRadix::SharedInstance().TrySnapshotQuiescentEpoch(qRadixEp)) {
        batchSync.quiescentRadixEpoch = qRadixEp;
        batchSync.haveQuiescentRadixEpoch = true;
    }
    BatchStatDelta batchStats{};

    UmaBufferRefreshContext batchCtx{};
    batchCtx.device = desktopDevice;
    batchCtx.deferGpuCopyToPrologue = true;
    constexpr uint32_t kMaxRoArmSyscallsPerSubmit = 24u;
    uint32_t submitRoArmBudget = kMaxRoArmSyscallsPerSubmit;
    for (size_t i = 0u; i < plan.entries.size(); ++i) {
        const auto& entry = plan.entries[i];
        if (hasDrainMask && i < tlEntryLive.size()) {
            if (tlEntryLive[i] == 0u) {
                continue;
            }
        } else {
            if (!entry.record || !entry.record->alive.load(std::memory_order_acquire) ||
                entry.record->nativeBuffer != entry.nativeBuffer || entry.end <= entry.begin ||
                (revalidateBindings && !entry.binding.IsCurrent(entry.nativeBuffer))) {
                continue;
            }
        }
        uint64_t preDrained = 0ull;
        if (drainEpoch != 0ull && hasDrainMask && i < tlBatchToXmemIdx.size()) {
            const size_t xIdx = tlBatchToXmemIdx[i];
            if (xIdx < tlXmemSpanOk.size() && tlXmemSpanOk[xIdx] != 0u) {
                preDrained = drainEpoch;
            }
        }
        batchCtx.requireGpuReadOnlyUpload = entry.requireGpuReadOnlyUpload;
        const UmaBufferRefreshResult syncResult = SyncBufferRangeNow(
            batchCtx, entry.record, entry.binding, entry.nativeBuffer, entry.titleBaseAddr,
            entry.backingBytes, entry.begin, entry.end - entry.begin, preDrained, &submitRoArmBudget,
            &batchSync, &batchStats);
        if (syncResult.status == UmaBufferRefreshStatus::Error ||
            syncResult.status == UmaBufferRefreshStatus::Disabled) {
            executeResult = E_FAIL;
            break;
        }
        if (syncResult.status == UmaBufferRefreshStatus::SkippedInvalid) {
            // An expired binding or dead record is a superseded range and passes;
            // the same status on a still-valid entry is a hard failure.
            const bool superseded = !entry.record ||
                !entry.record->alive.load(std::memory_order_acquire) ||
                entry.record->nativeBuffer != entry.nativeBuffer ||
                entry.record->bindlessSkipKind.load(std::memory_order_acquire) != 0u ||
                !entry.binding.IsCurrent(entry.nativeBuffer);
            if (!superseded) {
                executeResult = E_FAIL;
                break;
            }
        }
    }
    if (batchStats.writeWatchSkips != 0ull) {
        g_stats.writeWatchSkips.fetch_add(batchStats.writeWatchSkips, std::memory_order_relaxed);
    }
    if (batchStats.roGuardCleanSkips != 0ull) {
        g_stats.roGuardCleanSkips.fetch_add(batchStats.roGuardCleanSkips, std::memory_order_relaxed);
    }
    if (batchStats.sharedLockHits != 0ull) {
        g_stats.sharedLockHits.fetch_add(batchStats.sharedLockHits, std::memory_order_relaxed);
    }
    if (profEnabled) {
        g_stats.profSyncLoop2Ticks.fetch_add(UmaQpcNow() - l2Start, std::memory_order_relaxed);
    }
    return executeResult;
}

void ExecuteSubmissionUmaPlan(
    ID3D12Device* desktopDevice,
    const SubmissionUmaPlan& plan,
    bool waitedForReadbacks) noexcept
{
    static_cast<void>(ExecuteSubmissionUmaPlanChecked(desktopDevice, plan, waitedForReadbacks));
}

} // namespace pc_compat::d3d12_internal
