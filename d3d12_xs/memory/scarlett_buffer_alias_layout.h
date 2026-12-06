#pragma once

#include "../../xmem/xmem_region_metadata.h"

#include <dxgi.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

namespace pc_compat {

struct WritableBufferAliasWindow {
    UINT64 logicalBytes = 0ull;
    std::span<const XMemCompatPhysicalLayoutSpan> spans;
};

namespace buffer_alias_layout_detail {

constexpr size_t kNoLink = SIZE_MAX;

struct ByteRange {
    UINT64 physicalBegin;
    UINT64 physicalEnd;
    UINT64 logicalOffset;
    UINT64 nativeBegin;
    size_t window;

    UINT64 NativeEnd() const noexcept { return nativeBegin + (physicalEnd - physicalBegin); }
};

struct OriginLink {
    size_t otherWindow;
    size_t next;
    UINT64 ownOffset;
    UINT64 otherOffset;
};

// Origins are initially relative to window 0. A negative origin is valid
// until the lowest origin is moved to zero. Keep the full 64-bit magnitude.
struct RelativeOrigin {
    UINT64 magnitude = 0ull;
    bool negative = false;

    bool operator==(const RelativeOrigin&) const noexcept = default;

    bool AddDifference(UINT64 addend, UINT64 subtrahend) noexcept
    {
        const bool differenceNegative = addend < subtrahend;
        const UINT64 difference = differenceNegative ? subtrahend - addend : addend - subtrahend;
        if (negative == differenceNegative) {
            if (difference > UINT64_MAX - magnitude) return false;
            magnitude += difference;
        } else if (difference > magnitude) {
            magnitude = difference - magnitude;
            negative = differenceNegative;
        } else {
            magnitude -= difference;
            if (!magnitude) negative = false;
        }
        return true;
    }
};

} // namespace buffer_alias_layout_detail

// Solve one connected family from a single physical layout observation. The
// caller must separately validate the mapping lease and resource lifetimes.
// Origins are returned in input order. Failures leave both outputs untouched.
inline HRESULT SolveWritableBufferAliasLayout(std::span<const WritableBufferAliasWindow> windows,
    std::span<UINT64> nativeOrigins, UINT64& nativeBytes) noexcept
try
{
    using namespace buffer_alias_layout_detail;
    if (windows.empty() || nativeOrigins.size() != windows.size()) return E_INVALIDARG;

    constexpr UINT64 kPhysicalPageShift = 12u;
    constexpr UINT64 kPhysicalPageMask = (UINT64{1} << kPhysicalPageShift) - 1ull;
    std::vector<ByteRange> ranges;
    for (size_t i = 0u; i < windows.size(); ++i) {
        const auto& window = windows[i];
        if (!window.logicalBytes) return E_INVALIDARG;
        UINT64 covered = 0ull;
        for (const auto& span : window.spans) {
            if (span.sourceOffset >= window.logicalBytes) continue;
            if (span.sourceOffset != covered || !span.bytes || !span.firstPfn || !span.cpuVa ||
                span.firstPfn > (UINT64_MAX >> kPhysicalPageShift)) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            // PFN identity also covers live GPU pages that are not CPU committed.
            const UINT64 physical = (span.firstPfn << kPhysicalPageShift) | (span.cpuVa & kPhysicalPageMask);
            const UINT64 bytes = (std::min)(span.bytes, window.logicalBytes - span.sourceOffset);
            if (bytes > UINT64_MAX - physical) return DXGI_ERROR_UNSUPPORTED;
            ranges.push_back({physical, physical + bytes, span.sourceOffset, 0ull, i});
            covered += bytes;
        }
        if (covered != window.logicalBytes) return DXGI_ERROR_UNSUPPORTED;
    }

    std::sort(ranges.begin(), ranges.end(), [](const ByteRange& a, const ByteRange& b) {
        return a.physicalBegin < b.physicalBegin;
    });
    std::vector<size_t> linkHeads(windows.size(), kNoLink);
    std::vector<OriginLink> links;
    const auto connect = [&](size_t from, size_t to, UINT64 fromOffset, UINT64 toOffset) {
        links.push_back({to, linkHeads[from], fromOffset, toOffset});
        linkHeads[from] = links.size() - 1u;
    };

    // All earlier intervals covering this start agree via overlaps already
    // visited. Comparing to the one reaching farthest is sufficient.
    const ByteRange* active = &ranges.front();
    for (const auto& range : std::span<const ByteRange>{ranges}.subspan(1u)) {
        if (range.physicalBegin < active->physicalEnd) {
            const UINT64 activeOffset = active->logicalOffset + (range.physicalBegin - active->physicalBegin);
            if (active->window == range.window) {
                if (activeOffset != range.logicalOffset) return DXGI_ERROR_UNSUPPORTED;
            } else {
                connect(active->window, range.window, activeOffset, range.logicalOffset);
                connect(range.window, active->window, range.logicalOffset, activeOffset);
            }
        }
        if (range.physicalEnd > active->physicalEnd) active = &range;
    }

    std::vector<std::optional<RelativeOrigin>> origins(windows.size());
    origins[0] = RelativeOrigin{};
    std::vector<size_t> queue{0u};
    UINT64 minimumMagnitude = 0ull;
    for (size_t i = 0u; i < queue.size(); ++i) {
        const size_t window = queue[i];
        for (size_t j = linkHeads[window]; j != kNoLink; j = links[j].next) {
            const auto& link = links[j];
            RelativeOrigin candidate = *origins[window];
            if (!candidate.AddDifference(link.ownOffset, link.otherOffset)) return DXGI_ERROR_UNSUPPORTED;
            auto& known = origins[link.otherWindow];
            if (known) {
                if (*known != candidate) return DXGI_ERROR_UNSUPPORTED;
                continue;
            }
            known = candidate;
            if (candidate.negative) minimumMagnitude = (std::max)(minimumMagnitude, candidate.magnitude);
            queue.push_back(link.otherWindow);
        }
    }
    if (queue.size() != windows.size()) return DXGI_ERROR_UNSUPPORTED;

    std::vector<UINT64> normalizedOrigins;
    normalizedOrigins.reserve(windows.size());
    UINT64 solvedBytes = 0ull;
    for (size_t i = 0u; i < windows.size(); ++i) {
        auto origin = *origins[i];
        if (!origin.AddDifference(minimumMagnitude, 0ull) || origin.negative ||
            windows[i].logicalBytes > UINT64_MAX - origin.magnitude) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        normalizedOrigins.push_back(origin.magnitude);
        solvedBytes = (std::max)(solvedBytes, origin.magnitude + windows[i].logicalBytes);
    }

    // The reverse sweep proves that the solved native ranges never collapse
    // distinct physical bytes onto the same address.
    for (auto& range : ranges) range.nativeBegin = normalizedOrigins[range.window] + range.logicalOffset;
    std::sort(ranges.begin(), ranges.end(), [](const ByteRange& a, const ByteRange& b) {
        return a.nativeBegin < b.nativeBegin;
    });
    active = &ranges.front();
    for (const auto& range : std::span<const ByteRange>{ranges}.subspan(1u)) {
        if (range.nativeBegin < active->NativeEnd() &&
            range.physicalBegin != active->physicalBegin + (range.nativeBegin - active->nativeBegin)) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        if (range.NativeEnd() > active->NativeEnd()) active = &range;
    }

    std::copy(normalizedOrigins.begin(), normalizedOrigins.end(), nativeOrigins.begin());
    nativeBytes = solvedBytes;
    return S_OK;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
catch (const std::length_error&) { return E_OUTOFMEMORY; }

} // namespace pc_compat
