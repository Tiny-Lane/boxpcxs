#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace pc_compat {

// Neutral translated shader cache contract constants for 16-bit half-view places.
inline constexpr uint32_t kHalfViewsFeatureBit = 1u << 9u;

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

    [[nodiscard]] constexpr bool operator==(const HalfViewPlace& other) const noexcept = default;

    [[nodiscard]] constexpr bool operator<(const HalfViewPlace& other) const noexcept
    {
        if (rootSlot != other.rootSlot) {
            return rootSlot < other.rootSlot;
        }
        return dwordOffset < other.dwordOffset;
    }
};

// Descriptor-table access flags shared by the binding planner and recorder.
inline constexpr uint8_t kShaderTableAccessClassified  = 1u << 0u;
inline constexpr uint8_t kShaderTableAccessCbv         = 1u << 1u;
inline constexpr uint8_t kShaderTableAccessBufferSrv   = 1u << 2u;
inline constexpr uint8_t kShaderTableAccessTextureSrv  = 1u << 3u;
inline constexpr uint8_t kShaderTableAccessBufferUav   = 1u << 4u;
inline constexpr uint8_t kShaderTableAccessTextureUav  = 1u << 5u;
inline constexpr uint8_t kShaderTableAccessDynamicSpan = 1u << 6u;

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

} // namespace pc_compat
