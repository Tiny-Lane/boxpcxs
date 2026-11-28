#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace pc_compat {

// Neutral translated shader cache contract constants for 16-bit half-view places.
inline constexpr uint32_t kHalfViewsFeatureBit = 1u << 9u;
inline constexpr uint32_t kHalfViewsTargetFlag = 1u << 2u;
inline constexpr uint32_t kHalfViewsRecordVersion = 3u;

struct HalfViewPlace {
    uint8_t rootSlot = 0u;
    uint32_t dwordOffset = 0u;

    [[nodiscard]] constexpr bool IsDescriptorSlotAligned() const noexcept
    {
        return (dwordOffset & 7u) == 0u;
    }

    [[nodiscard]] constexpr uint32_t DescriptorIndex() const noexcept
    {
        return dwordOffset / 8u;
    }

    [[nodiscard]] constexpr uint64_t ByteOffset() const noexcept
    {
        return static_cast<uint64_t>(dwordOffset) * 4ull;
    }

    [[nodiscard]] constexpr bool operator==(const HalfViewPlace& other) const noexcept = default;

    [[nodiscard]] constexpr bool operator<(const HalfViewPlace& other) const noexcept
    {
        if (rootSlot != other.rootSlot) {
            return rootSlot < other.rootSlot;
        }
        return dwordOffset < other.dwordOffset;
    }
};

struct HalfViewPcshTableSpan {
    uint8_t slot = 0u;
    bool hasCbv = false;
    uint32_t descriptors = 0u;
};

// Collects sorted, deduplicated relative descriptor indices belonging to
// rootSlot into a caller-supplied stack buffer (zero heap allocation).
// Returns false only if outRelativeSlots overflows maxOut.
// outRequiredSpan receives max(relativeSlot + 1) across all aligned places for
// rootSlot (even if some lie beyond tableSlotLimit), allowing callers to expand
// leased table spans to cover every half-view place.
inline bool CollectHalfViewRelativeSlotsForTable(
    std::span<const HalfViewPlace> places,
    uint8_t rootSlot,
    uint32_t tableSlotLimit,
    uint32_t* outRelativeSlots,
    uint32_t maxOut,
    uint32_t& outCount,
    uint32_t* outRequiredSpan = nullptr,
    uint32_t* outUnalignedCount = nullptr) noexcept
{
    outCount = 0u;
    if (outRequiredSpan) {
        *outRequiredSpan = 0u;
    }
    if (outUnalignedCount) {
        *outUnalignedCount = 0u;
    }

    uint32_t requiredSpan = 0u;
    uint32_t unaligned = 0u;
    bool overflowed = false;

    for (const HalfViewPlace& place : places) {
        if (place.rootSlot != rootSlot) {
            continue;
        }
        if (!place.IsDescriptorSlotAligned()) {
            ++unaligned;
            continue;
        }
        const uint32_t relIdx = place.DescriptorIndex();
        if (relIdx < UINT32_MAX) {
            requiredSpan = (std::max)(requiredSpan, relIdx + 1u);
        }
        if (tableSlotLimit != 0u && relIdx >= tableSlotLimit) {
            continue;
        }
        bool duplicate = false;
        for (uint32_t i = 0u; i < outCount; ++i) {
            if (outRelativeSlots && outRelativeSlots[i] == relIdx) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            continue;
        }
        if (!outRelativeSlots || outCount >= maxOut) {
            overflowed = true;
            continue;
        }
        outRelativeSlots[outCount++] = relIdx;
    }

    if (outRelativeSlots && outCount > 1u) {
        std::sort(outRelativeSlots, outRelativeSlots + outCount);
    }
    if (outRequiredSpan) {
        *outRequiredSpan = requiredSpan;
    }
    if (outUnalignedCount) {
        *outUnalignedCount = unaligned;
    }
    return !overflowed;
}

[[nodiscard]] inline bool IsRelativeSlotHalfView(
    std::span<const uint32_t> sortedRelativeSlots,
    uint32_t relIdx) noexcept
{
    if (sortedRelativeSlots.empty()) {
        return false;
    }
    if (sortedRelativeSlots.size() <= 8u) {
        for (const uint32_t candidate : sortedRelativeSlots) {
            if (candidate == relIdx) {
                return true;
            }
            if (candidate > relIdx) {
                return false;
            }
        }
        return false;
    }
    return std::binary_search(sortedRelativeSlots.begin(), sortedRelativeSlots.end(), relIdx);
}

// Deterministic 64-bit signature of the sorted half-view relative slots active
// on a table lease. Returns 0 when no half-view overrides are active.
[[nodiscard]] inline uint64_t ComputeHalfViewOverrideSignature(
    std::span<const uint32_t> sortedRelativeSlots) noexcept
{
    if (sortedRelativeSlots.empty()) {
        return 0ull;
    }
    uint64_t h = 0xCBF29CE484222325ull;
    for (const uint32_t slot : sortedRelativeSlots) {
        h ^= static_cast<uint64_t>(slot) + 1ull;
        h *= 0x100000001B3ull;
        h ^= (h >> 33u);
    }
    return (h != 0ull) ? h : 1ull;
}

// Merges half-view places from two pipeline stages (e.g. VS/MS + PS) into a
// canonically sorted, deduplicated list.
inline bool MergeStageHalfViewPlaces(
    std::span<const HalfViewPlace> stageA,
    std::span<const HalfViewPlace> stageB,
    std::vector<HalfViewPlace>& outMerged) noexcept
try
{
    outMerged.clear();
    outMerged.reserve(stageA.size() + stageB.size());
    outMerged.insert(outMerged.end(), stageA.begin(), stageA.end());
    outMerged.insert(outMerged.end(), stageB.begin(), stageB.end());
    std::sort(outMerged.begin(), outMerged.end());
    outMerged.erase(std::unique(outMerged.begin(), outMerged.end()), outMerged.end());
    return true;
}
catch (...) {
    outMerged.clear();
    return false;
}

namespace view_reconcile_detail {

inline uint32_t ReadLeU32(const uint8_t* p) noexcept
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) |
           (static_cast<uint32_t>(p[3]) << 24u);
}

inline void AppendLeU32(std::vector<uint8_t>& out, uint32_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16u) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24u) & 0xFFu));
}

} // namespace view_reconcile_detail

// Parses the trailing metadata section of a PCSH v3 record (immediately after
// the DXIL payload):
//   [u32 tableSpanCount][u32 halfViewCount]
//   tableSpanCount * [u8 slot, u8 hasCbv, u8 0, u8 0, u32 descriptorCount]
//   halfViewCount  * [u8 rootSlot, u8 0, u16 0, u32 dwordOffset]
// Enforces strict ascending canonical ordering and fail-closed validation.
inline bool ParsePcshV3Trailer(
    std::span<const uint8_t> trailerBytes,
    std::vector<HalfViewPcshTableSpan>& outTableSpans,
    std::vector<HalfViewPlace>& outHalfViews,
    uint32_t maxTableSpans = 256u,
    uint32_t maxHalfViews = 512u) noexcept
try
{
    outTableSpans.clear();
    outHalfViews.clear();
    if (trailerBytes.size() < 8u || (trailerBytes.size() % 8u) != 0u) {
        return false;
    }

    const uint8_t* const p = trailerBytes.data();
    const uint32_t spanCount = view_reconcile_detail::ReadLeU32(p);
    const uint32_t halfViewCount = view_reconcile_detail::ReadLeU32(p + 4u);
    if (spanCount > maxTableSpans || halfViewCount == 0u || halfViewCount > maxHalfViews) {
        return false;
    }
    const size_t expectedSize =
        8u + (static_cast<size_t>(spanCount) + static_cast<size_t>(halfViewCount)) * 8u;
    if (trailerBytes.size() != expectedSize) {
        return false;
    }

    size_t off = 8u;
    outTableSpans.reserve(spanCount);
    for (uint32_t i = 0u; i < spanCount; ++i) {
        const uint8_t slot = p[off];
        const uint8_t hasCbv = p[off + 1u];
        const uint32_t count = view_reconcile_detail::ReadLeU32(p + off + 4u);
        if (hasCbv > 1u || p[off + 2u] != 0u || p[off + 3u] != 0u || count == 0u ||
            (!outTableSpans.empty() && outTableSpans.back().slot >= slot)) {
            outTableSpans.clear();
            outHalfViews.clear();
            return false;
        }
        outTableSpans.push_back(HalfViewPcshTableSpan{slot, hasCbv != 0u, count});
        off += 8u;
    }

    outHalfViews.reserve(halfViewCount);
    for (uint32_t i = 0u; i < halfViewCount; ++i) {
        const uint8_t rootSlot = p[off];
        if (p[off + 1u] != 0u || p[off + 2u] != 0u || p[off + 3u] != 0u) {
            outTableSpans.clear();
            outHalfViews.clear();
            return false;
        }
        const uint32_t dwordOffset = view_reconcile_detail::ReadLeU32(p + off + 4u);
        const HalfViewPlace place{rootSlot, dwordOffset};
        if (!outHalfViews.empty() && !(outHalfViews.back() < place)) {
            outTableSpans.clear();
            outHalfViews.clear();
            return false;
        }
        outHalfViews.push_back(place);
        off += 8u;
    }

    return true;
}
catch (...) {
    outTableSpans.clear();
    outHalfViews.clear();
    return false;
}

// Serializes a canonical PCSH v3 trailer (sorted spans + sorted unique
// half-view places). Returns false if halfViews is empty or inputs are invalid.
inline bool AppendPcshV3Trailer(
    std::span<const HalfViewPcshTableSpan> tableSpans,
    std::span<const HalfViewPlace> halfViews,
    std::vector<uint8_t>& outBytes) noexcept
try
{
    if (halfViews.empty()) {
        return false;
    }
    for (size_t i = 0u; i < tableSpans.size(); ++i) {
        if (tableSpans[i].descriptors == 0u) {
            return false;
        }
        if (i > 0u && tableSpans[i - 1u].slot >= tableSpans[i].slot) {
            return false;
        }
    }
    for (size_t i = 1u; i < halfViews.size(); ++i) {
        if (!(halfViews[i - 1u] < halfViews[i])) {
            return false;
        }
    }

    const size_t addBytes = 8u + (tableSpans.size() + halfViews.size()) * 8u;
    outBytes.reserve(outBytes.size() + addBytes);
    view_reconcile_detail::AppendLeU32(outBytes, static_cast<uint32_t>(tableSpans.size()));
    view_reconcile_detail::AppendLeU32(outBytes, static_cast<uint32_t>(halfViews.size()));
    for (const auto& span : tableSpans) {
        outBytes.push_back(span.slot);
        outBytes.push_back(span.hasCbv ? 1u : 0u);
        outBytes.push_back(0u);
        outBytes.push_back(0u);
        view_reconcile_detail::AppendLeU32(outBytes, span.descriptors);
    }
    for (const auto& place : halfViews) {
        outBytes.push_back(place.rootSlot);
        outBytes.push_back(0u);
        outBytes.push_back(0u);
        outBytes.push_back(0u);
        view_reconcile_detail::AppendLeU32(outBytes, place.dwordOffset);
    }
    return true;
}
catch (...) {
    return false;
}

} // namespace pc_compat
