#pragma once

// Internal barrier normalization, batch coalescing, external-pass per-resource
// host-state contract (C03), and fixed-function state deduplication helpers (P05).
//
// Safe to include both from d3d12_xs core TUs (cmdlist_barriers_queries.cpp,
// d3d12_xs_cmdlist_graphics_state.cpp, d3d12_xs_cmdlist_core.cpp) and from
// standalone CPU/GPU regression tests.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <d3d12.h>
#include "../../scarlett_resource_format_policy.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace pc_compat::d3d12_internal {

struct ScarlettCommandList;

// ---------------------------------------------------------------------------
// 1. Enhanced Barrier Normalization & Native Barrier Batch Coalescing (C03/P04)
// ---------------------------------------------------------------------------
namespace barrier_contract {

enum class EnhancedSplitKind : uint8_t {
    None = 0u,
    Begin = 1u,
    End = 2u,
};

struct NormalizedBarrierSide {
    D3D12_BARRIER_SYNC sync = D3D12_BARRIER_SYNC_NONE;
    D3D12_BARRIER_ACCESS access = D3D12_BARRIER_ACCESS_NO_ACCESS;
    D3D12_BARRIER_LAYOUT layout = D3D12_BARRIER_LAYOUT_COMMON;
    bool widenedSyncNone = false;
    bool strippedExtraSyncAllBits = false;
    bool strippedMalformedSplitBits = false;
    bool strippedMixedNoAccessBit = false;
    bool remappedDepthUavLayout = false;
    bool remappedDisplayLayout = false;
};

struct NormalizedBarrierPair {
    NormalizedBarrierSide before{};
    NormalizedBarrierSide after{};
    EnhancedSplitKind splitKind = EnhancedSplitKind::None;
    bool collapsedDoubleSplit = false;
};

inline constexpr uint32_t kWriteAccessMask =
    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_RENDER_TARGET) |
    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_UNORDERED_ACCESS) |
    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE) |
    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_STREAM_OUTPUT) |
    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_COPY_DEST) |
    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_RESOLVE_DEST) |
    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE) |
    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_DECODE_WRITE) |
    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_PROCESS_WRITE) |
    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_ENCODE_WRITE);

inline constexpr uint32_t kTextureWriteAccessMask =
    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_RENDER_TARGET) |
    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_UNORDERED_ACCESS) |
    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE) |
    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_COPY_DEST) |
    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_RESOLVE_DEST) |
    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_DECODE_WRITE) |
    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_PROCESS_WRITE) |
    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_ENCODE_WRITE);

inline constexpr bool IsEnhancedWriteAccess(D3D12_BARRIER_ACCESS access) noexcept
{
    return access != D3D12_BARRIER_ACCESS_NO_ACCESS &&
           (static_cast<uint32_t>(access) & kWriteAccessMask) != 0u;
}

inline constexpr bool IsEnhancedTextureWriteAccess(D3D12_BARRIER_ACCESS access) noexcept
{
    return access != D3D12_BARRIER_ACCESS_NO_ACCESS &&
           (static_cast<uint32_t>(access) & kTextureWriteAccessMask) != 0u;
}

inline constexpr bool IsEnhancedUavLayout(D3D12_BARRIER_LAYOUT desktopLayout) noexcept
{
    switch (desktopLayout) {
    case D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS:
    case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS:
        return true;
    default:
        return false;
    }
}

inline constexpr bool IsEnhancedWriteLayout(D3D12_BARRIER_LAYOUT desktopLayout) noexcept
{
    switch (desktopLayout) {
    case D3D12_BARRIER_LAYOUT_RENDER_TARGET:
    case D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS:
    case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS:
    case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE:
    case D3D12_BARRIER_LAYOUT_COPY_DEST:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_DEST:
    case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_DEST:
    case D3D12_BARRIER_LAYOUT_RESOLVE_DEST:
    case D3D12_BARRIER_LAYOUT_VIDEO_DECODE_WRITE:
    case D3D12_BARRIER_LAYOUT_VIDEO_PROCESS_WRITE:
    case D3D12_BARRIER_LAYOUT_VIDEO_ENCODE_WRITE:
        return true;
    default:
        return false;
    }
}

inline constexpr bool IsEnhancedUavOrCopyWriteLayout(D3D12_BARRIER_LAYOUT desktopLayout) noexcept
{
    switch (desktopLayout) {
    case D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS:
    case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS:
    case D3D12_BARRIER_LAYOUT_COPY_DEST:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_DEST:
    case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_DEST:
    case D3D12_BARRIER_LAYOUT_RESOLVE_DEST:
    case D3D12_BARRIER_LAYOUT_VIDEO_DECODE_WRITE:
    case D3D12_BARRIER_LAYOUT_VIDEO_PROCESS_WRITE:
    case D3D12_BARRIER_LAYOUT_VIDEO_ENCODE_WRITE:
        return true;
    default:
        return false;
    }
}

inline constexpr bool IsEnhancedCommonLayout(D3D12_BARRIER_LAYOUT desktopLayout) noexcept
{
    switch (desktopLayout) {
    case D3D12_BARRIER_LAYOUT_COMMON:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON:
    case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COMMON:
        return true;
    default:
        return false;
    }
}

// Normalizes one side (before or after) of an Enhanced Barrier entry:
// - Strips invalid combinations of ACCESS_NO_ACCESS with other access bits.
// - Maps console display/present layout (31) to COMMON.
// - Maps UNORDERED_ACCESS layout on depth-stencil textures to COMMON so depth
//   textures never enter an illegal desktop UAV state while color twins remain ordered.
// - Keeps SYNC_SPLIT explicit; strips illegal extra bits combined with SYNC_SPLIT.
// - Keeps SYNC_ALL solo (never OR'd with narrower stage bits).
// - Preserves SYNC_NONE only when paired with ACCESS_NO_ACCESS; conservatively
//   widens illegal SYNC_NONE + active access to SYNC_ALL so real hazards are kept.
inline constexpr NormalizedBarrierSide NormalizeEnhancedBarrierSide(
    D3D12_BARRIER_LAYOUT rawLayout,
    D3D12_BARRIER_ACCESS rawAccess,
    D3D12_BARRIER_SYNC rawSync,
    bool isTexture,
    bool isDepthStencil) noexcept
{
    NormalizedBarrierSide out{};
    constexpr uint32_t kNoAccessBit = static_cast<uint32_t>(D3D12_BARRIER_ACCESS_NO_ACCESS);
    constexpr uint32_t kSyncNone = static_cast<uint32_t>(D3D12_BARRIER_SYNC_NONE);
    constexpr uint32_t kSyncAll = static_cast<uint32_t>(D3D12_BARRIER_SYNC_ALL);
    constexpr uint32_t kSyncSplit = static_cast<uint32_t>(D3D12_BARRIER_SYNC_SPLIT);
    constexpr uint32_t kSyncCopy = static_cast<uint32_t>(D3D12_BARRIER_SYNC_COPY);

    uint32_t accessBits = static_cast<uint32_t>(rawAccess);
    if ((accessBits & kNoAccessBit) != 0u && (accessBits & ~kNoAccessBit) != 0u) {
        accessBits &= ~kNoAccessBit;
        out.strippedMixedNoAccessBit = true;
    }
    uint32_t syncBits = static_cast<uint32_t>(rawSync);
    D3D12_BARRIER_LAYOUT layout = isTexture
        ? pc_compat::TranslateScarlettBarrierLayoutToDesktop(rawLayout)
        : D3D12_BARRIER_LAYOUT_COMMON;

    if (isTexture) {
        if (static_cast<UINT>(rawLayout) == pc_compat::kScarlettBarrierLayoutPresent) {
            out.remappedDisplayLayout = true;
            layout = D3D12_BARRIER_LAYOUT_COMMON;
            if (accessBits != kNoAccessBit) {
                accessBits = static_cast<uint32_t>(D3D12_BARRIER_ACCESS_COMMON);
                if (syncBits != kSyncSplit) {
                    syncBits = kSyncAll;
                }
            }
        } else if (isDepthStencil && IsEnhancedUavLayout(layout)) {
            out.remappedDepthUavLayout = true;
            layout = D3D12_BARRIER_LAYOUT_COMMON;
            if (accessBits != kNoAccessBit) {
                accessBits = static_cast<uint32_t>(D3D12_BARRIER_ACCESS_COMMON);
                if (syncBits != kSyncNone && syncBits != kSyncSplit && (syncBits & kSyncAll) == 0u) {
                    syncBits |= kSyncCopy;
                }
            }
        }
    }

    if (syncBits == kSyncSplit) {
        out.sync = D3D12_BARRIER_SYNC_SPLIT;
    } else if ((syncBits & kSyncSplit) != 0u) {
        out.strippedMalformedSplitBits = true;
        out.sync = D3D12_BARRIER_SYNC_ALL;
    } else if ((syncBits & kSyncAll) != 0u) {
        if (syncBits != kSyncAll) {
            out.strippedExtraSyncAllBits = true;
        }
        out.sync = D3D12_BARRIER_SYNC_ALL;
    } else if (syncBits == kSyncNone) {
        if (accessBits == kNoAccessBit) {
            out.sync = D3D12_BARRIER_SYNC_NONE;
        } else {
            out.widenedSyncNone = true;
            out.sync = D3D12_BARRIER_SYNC_ALL;
        }
    } else {
        out.sync = static_cast<D3D12_BARRIER_SYNC>(syncBits);
    }

    out.access = static_cast<D3D12_BARRIER_ACCESS>(accessBits);
    out.layout = layout;
    return out;
}

inline constexpr NormalizedBarrierPair NormalizeEnhancedBarrierPair(
    D3D12_BARRIER_LAYOUT rawLayoutBefore,
    D3D12_BARRIER_ACCESS rawAccessBefore,
    D3D12_BARRIER_SYNC rawSyncBefore,
    D3D12_BARRIER_LAYOUT rawLayoutAfter,
    D3D12_BARRIER_ACCESS rawAccessAfter,
    D3D12_BARRIER_SYNC rawSyncAfter,
    bool isTexture,
    bool isDepthStencil) noexcept
{
    NormalizedBarrierPair pair{};
    pair.before = NormalizeEnhancedBarrierSide(
        rawLayoutBefore, rawAccessBefore, rawSyncBefore, isTexture, isDepthStencil);
    pair.after = NormalizeEnhancedBarrierSide(
        rawLayoutAfter, rawAccessAfter, rawSyncAfter, isTexture, isDepthStencil);

    const bool beforeSplit = (pair.before.sync == D3D12_BARRIER_SYNC_SPLIT);
    const bool afterSplit = (pair.after.sync == D3D12_BARRIER_SYNC_SPLIT);
    if (beforeSplit && afterSplit) {
        pair.collapsedDoubleSplit = true;
        pair.splitKind = EnhancedSplitKind::None;
        pair.before.sync = D3D12_BARRIER_SYNC_ALL;
        pair.after.sync = D3D12_BARRIER_SYNC_ALL;
    } else if (afterSplit) {
        pair.splitKind = EnhancedSplitKind::Begin;
    } else if (beforeSplit) {
        pair.splitKind = EnhancedSplitKind::End;
    } else {
        pair.splitKind = EnhancedSplitKind::None;
    }
    return pair;
}

// Strips legacy resource states that desktop D3D12 forbids for a resource's
// creation flags (e.g. UNORDERED_ACCESS or RENDER_TARGET on depth-stencil
// textures, or UNORDERED_ACCESS on any resource without ALLOW_UNORDERED_ACCESS).
inline constexpr D3D12_RESOURCE_STATES SanitizeLegacyStateForResourceFlags(
    D3D12_RESOURCE_STATES sanitizedByListType,
    bool isDepthStencil,
    bool allowsUav) noexcept
{
    uint32_t bits = static_cast<uint32_t>(sanitizedByListType);
    if (isDepthStencil || !allowsUav) {
        bits &= ~static_cast<uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    if (isDepthStencil) {
        bits &= ~static_cast<uint32_t>(D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    return static_cast<D3D12_RESOURCE_STATES>(bits);
}

inline bool SubresourcesOverlap(UINT a, UINT b) noexcept
{
    return a == b ||
           a == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ||
           b == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
}

inline bool BarrierEntryTouchesResource(
    const D3D12_RESOURCE_BARRIER& barrier, ID3D12Resource* resource) noexcept
{
    switch (barrier.Type) {
    case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
        return barrier.Transition.pResource == resource;
    case D3D12_RESOURCE_BARRIER_TYPE_UAV:
        return barrier.UAV.pResource == nullptr || barrier.UAV.pResource == resource;
    case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
        return barrier.Aliasing.pResourceBefore == nullptr ||
               barrier.Aliasing.pResourceAfter == nullptr ||
               barrier.Aliasing.pResourceBefore == resource ||
               barrier.Aliasing.pResourceAfter == resource;
    default:
        return true;
    }
}

// Coalesces redundant native barriers within a single barrier submission batch
// (zero intervening GPU work) while strictly preserving every real ordering hazard:
// - Deduplicates repeated UAV barriers on the same resource or under a global UAV.
// - Subsumes a contiguous trailing run of targeted UAV barriers when a global UAV
//   follows with no intervening transition/aliasing barrier.
// - Chains consecutive non-split transitions A->B + B->C on the same subresource,
//   cancelling non-UAV round-trips A->B->A and preserving UAV flush semantics if
//   UNORDERED_ACCESS participates.
// - Collapses back-to-back matching BEGIN_ONLY + END_ONLY split transitions into
//   a single non-split transition and deduplicates identical aliasing barriers.
template <bool TrackComparisons>
inline size_t CoalesceNativeBarrierBatchImpl(
    D3D12_RESOURCE_BARRIER* barriers,
    size_t count,
    size_t* outCoalescedCount,
    size_t* outComparisonCount) noexcept
{
    if (outCoalescedCount) {
        *outCoalescedCount = 0u;
    }
    if constexpr (TrackComparisons) {
        if (outComparisonCount) {
            *outComparisonCount = 0u;
        }
    } else {
        static_cast<void>(outComparisonCount);
    }
    if (!barriers || count <= 1u) {
        if (barriers && count == 1u &&
            barriers[0].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
            barriers[0].Transition.StateBefore == barriers[0].Transition.StateAfter) {
            if (outCoalescedCount) {
                *outCoalescedCount = 1u;
            }
            return 0u;
        }
        return count;
    }

    size_t outCount = 0u;
    size_t coalesced = 0u;
    size_t comparisons = 0u;

    for (size_t idx = 0u; idx < count; ++idx) {
        const D3D12_RESOURCE_BARRIER b = barriers[idx];
        if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            if (b.UAV.pResource == nullptr) {
                bool dupGlobal = false;
                size_t uavRunStart = outCount;
                for (size_t k = outCount; k > 0u; --k) {
                    if constexpr (TrackComparisons) {
                        ++comparisons;
                    }
                    const auto& prev = barriers[k - 1u];
                    if (prev.Type != D3D12_RESOURCE_BARRIER_TYPE_UAV) {
                        break;
                    }
                    if (prev.UAV.pResource == nullptr) {
                        dupGlobal = true;
                        break;
                    }
                    uavRunStart = k - 1u;
                }
                if (dupGlobal) {
                    ++coalesced;
                    continue;
                }
                if (uavRunStart < outCount) {
                    coalesced += (outCount - uavRunStart);
                    outCount = uavRunStart;
                }
                barriers[outCount++] = b;
                continue;
            }

            bool covered = false;
            for (size_t k = outCount; k > 0u; --k) {
                if constexpr (TrackComparisons) {
                    ++comparisons;
                }
                const auto& prev = barriers[k - 1u];
                if (prev.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV &&
                    (prev.UAV.pResource == b.UAV.pResource || prev.UAV.pResource == nullptr)) {
                    covered = true;
                    break;
                }
                if (BarrierEntryTouchesResource(prev, b.UAV.pResource)) {
                    break;
                }
            }
            if (covered) {
                ++coalesced;
                continue;
            }
            barriers[outCount++] = b;
            continue;
        }

        if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            if (b.Transition.StateBefore == b.Transition.StateAfter) {
                ++coalesced;
                continue;
            }
            bool handled = false;
            for (size_t k = outCount; k > 0u; --k) {
                if constexpr (TrackComparisons) {
                    ++comparisons;
                }
                auto& prev = barriers[k - 1u];
                if (!BarrierEntryTouchesResource(prev, b.Transition.pResource)) {
                    continue;
                }
                if (prev.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
                    prev.Transition.pResource == b.Transition.pResource) {
                    if (!SubresourcesOverlap(prev.Transition.Subresource, b.Transition.Subresource)) {
                        continue;
                    }
                    if (prev.Transition.Subresource == b.Transition.Subresource) {
                        if (prev.Flags == D3D12_RESOURCE_BARRIER_FLAG_NONE &&
                            b.Flags == D3D12_RESOURCE_BARRIER_FLAG_NONE) {
                            if (prev.Transition.StateBefore == b.Transition.StateBefore &&
                                prev.Transition.StateAfter == b.Transition.StateAfter) {
                                ++coalesced;
                                handled = true;
                                break;
                            }
                            if (prev.Transition.StateAfter == b.Transition.StateBefore) {
                                if (prev.Transition.StateBefore == b.Transition.StateAfter) {
                                    const bool involvesUav =
                                        ((prev.Transition.StateBefore | prev.Transition.StateAfter) &
                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS) != 0;
                                    if (involvesUav) {
                                        D3D12_RESOURCE_BARRIER uav{};
                                        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                                        uav.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                                        uav.UAV.pResource = prev.Transition.pResource;
                                        prev = uav;
                                        ++coalesced;
                                    } else {
                                        for (size_t s = k - 1u; s + 1u < outCount; ++s) {
                                            barriers[s] = barriers[s + 1u];
                                        }
                                        --outCount;
                                        coalesced += 2u;
                                    }
                                    handled = true;
                                    break;
                                }
                                prev.Transition.StateAfter = b.Transition.StateAfter;
                                ++coalesced;
                                handled = true;
                                break;
                            }
                        } else if (prev.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY &&
                                   b.Flags == D3D12_RESOURCE_BARRIER_FLAG_END_ONLY &&
                                   prev.Transition.StateBefore == b.Transition.StateBefore &&
                                   prev.Transition.StateAfter == b.Transition.StateAfter) {
                            prev.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                            ++coalesced;
                            handled = true;
                            break;
                        } else if (prev.Flags == b.Flags &&
                                   prev.Transition.StateBefore == b.Transition.StateBefore &&
                                   prev.Transition.StateAfter == b.Transition.StateAfter) {
                            ++coalesced;
                            handled = true;
                            break;
                        }
                    }
                }
                break;
            }
            if (!handled) {
                barriers[outCount++] = b;
            }
            continue;
        }

        if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
            bool dupAlias = false;
            for (size_t k = outCount; k > 0u; --k) {
                if constexpr (TrackComparisons) {
                    ++comparisons;
                }
                const auto& prev = barriers[k - 1u];
                if (prev.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING &&
                    prev.Aliasing.pResourceBefore == b.Aliasing.pResourceBefore &&
                    prev.Aliasing.pResourceAfter == b.Aliasing.pResourceAfter) {
                    dupAlias = true;
                    break;
                }
                if (b.Aliasing.pResourceBefore == nullptr ||
                    b.Aliasing.pResourceAfter == nullptr ||
                    BarrierEntryTouchesResource(prev, b.Aliasing.pResourceBefore) ||
                    BarrierEntryTouchesResource(prev, b.Aliasing.pResourceAfter)) {
                    break;
                }
            }
            if (dupAlias) {
                ++coalesced;
                continue;
            }
            barriers[outCount++] = b;
            continue;
        }

        barriers[outCount++] = b;
    }

    if (outCoalescedCount) {
        *outCoalescedCount = coalesced;
    }
    if constexpr (TrackComparisons) {
        if (outComparisonCount) {
            *outComparisonCount = comparisons;
        }
    } else {
        static_cast<void>(comparisons);
    }
    return outCount;
}

inline size_t CoalesceNativeBarrierBatch(
    D3D12_RESOURCE_BARRIER* barriers,
    size_t count,
    size_t* outCoalescedCount = nullptr,
    size_t* outComparisonCount = nullptr) noexcept
{
    if (outComparisonCount) {
        return CoalesceNativeBarrierBatchImpl<true>(
            barriers, count, outCoalescedCount, outComparisonCount);
    }
    return CoalesceNativeBarrierBatchImpl<false>(
        barriers, count, outCoalescedCount, nullptr);
}

struct BarrierCoalesceProfileStats {
    // Combined totals across BarrierX + ResourceBarrierSlowPath (CoalesceNativeBarrierBatch).
    UINT64 batchCount = 0ull;
    UINT64 totalInputBarriers = 0ull;
    UINT64 totalOutputBarriers = 0ull;
    UINT64 totalComparisons = 0ull;
    UINT64 maxComparisons = 0ull;
    UINT64 totalTicks = 0ull;
    double selfMs = 0.0;

    // ResourceBarrierSlowPath (CoalesceNativeBarrierBatch) breakdown.
    UINT64 rbBatchCount = 0ull;
    UINT64 rbInputBarriers = 0ull;
    UINT64 rbOutputBarriers = 0ull;
    UINT64 rbComparisons = 0ull;
    UINT64 rbMaxComparisons = 0ull;
    UINT64 rbTicks = 0ull;
    double rbSelfMs = 0.0;
    UINT32 rbSizeP95 = 0u;
    UINT32 rbSizeP99 = 0u;
    UINT32 rbSizeMax = 0u;

    // BarrierX intra-call dedup/coalescing breakdown.
    UINT64 bxBatchCount = 0ull;
    UINT64 bxInputBarriers = 0ull;
    UINT64 bxOutputBarriers = 0ull;
    UINT64 bxCoalesced = 0ull;
    UINT64 bxComparisons = 0ull;
    UINT64 bxMaxComparisons = 0ull;
    UINT64 bxTicks = 0ull;
    double bxSelfMs = 0.0;
    UINT32 bxSizeP95 = 0u;
    UINT32 bxSizeP99 = 0u;
    UINT32 bxSizeMax = 0u;
};

[[nodiscard]] BarrierCoalesceProfileStats SnapshotBarrierCoalesceProfile() noexcept;

struct BarrierNormalizationStats {
    UINT64 widenedSyncNone = 0ull;
    UINT64 strippedExtraSyncAll = 0ull;
    UINT64 normalizedSplitBarriers = 0ull;
    UINT64 remappedDepthUavLayouts = 0ull;
    UINT64 coalescedBarriers = 0ull;
    UINT64 externalPassAcquires = 0ull;
    UINT64 externalPassRestores = 0ull;
};

[[nodiscard]] BarrierNormalizationStats SnapshotBarrierNormalizationTelemetry() noexcept;

} // namespace barrier_contract

// ---------------------------------------------------------------------------
// 2. Fixed-Function State Comparison & Dedup Telemetry (P05)
// ---------------------------------------------------------------------------
namespace fixed_function_state {

inline bool FloatBitEqual(FLOAT a, FLOAT b) noexcept
{
    return std::bit_cast<UINT32>(a) == std::bit_cast<UINT32>(b);
}

template <size_t N>
inline bool FloatArrayBitEqual(const std::array<FLOAT, N>& a, const std::array<FLOAT, N>& b) noexcept
{
    for (size_t i = 0u; i < N; ++i) {
        if (!FloatBitEqual(a[i], b[i])) {
            return false;
        }
    }
    return true;
}

inline bool ViewportBitEqual(const D3D12_VIEWPORT& a, const D3D12_VIEWPORT& b) noexcept
{
    return FloatBitEqual(a.TopLeftX, b.TopLeftX) &&
           FloatBitEqual(a.TopLeftY, b.TopLeftY) &&
           FloatBitEqual(a.Width, b.Width) &&
           FloatBitEqual(a.Height, b.Height) &&
           FloatBitEqual(a.MinDepth, b.MinDepth) &&
           FloatBitEqual(a.MaxDepth, b.MaxDepth);
}

inline bool ViewportsBitEqual(
    const D3D12_VIEWPORT* a, const D3D12_VIEWPORT* b, UINT count) noexcept
{
    for (UINT i = 0u; i < count; ++i) {
        if (!ViewportBitEqual(a[i], b[i])) {
            return false;
        }
    }
    return true;
}

inline bool RectEqual(const D3D12_RECT& a, const D3D12_RECT& b) noexcept
{
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

inline bool RectsEqual(const D3D12_RECT* a, const D3D12_RECT* b, UINT count) noexcept
{
    for (UINT i = 0u; i < count; ++i) {
        if (!RectEqual(a[i], b[i])) {
            return false;
        }
    }
    return true;
}

struct FixedFunctionDedupAtomics {
    std::atomic<UINT64> stencilEmitted{0ull};
    std::atomic<UINT64> stencilDeduped{0ull};
    std::atomic<UINT64> blendEmitted{0ull};
    std::atomic<UINT64> blendDeduped{0ull};
    std::atomic<UINT64> viewportEmitted{0ull};
    std::atomic<UINT64> viewportDeduped{0ull};
    std::atomic<UINT64> scissorEmitted{0ull};
    std::atomic<UINT64> scissorDeduped{0ull};
    std::atomic<UINT64> depthBoundsEmitted{0ull};
    std::atomic<UINT64> depthBoundsDeduped{0ull};
    std::atomic<UINT64> depthBoundsList1CachedHits{0ull};
    std::atomic<UINT64> clobberInvalidations{0ull};
};

struct FixedFunctionDedupStats {
    UINT64 stencilEmitted = 0ull;
    UINT64 stencilDeduped = 0ull;
    UINT64 blendEmitted = 0ull;
    UINT64 blendDeduped = 0ull;
    UINT64 viewportEmitted = 0ull;
    UINT64 viewportDeduped = 0ull;
    UINT64 scissorEmitted = 0ull;
    UINT64 scissorDeduped = 0ull;
    UINT64 depthBoundsEmitted = 0ull;
    UINT64 depthBoundsDeduped = 0ull;
    UINT64 depthBoundsList1CachedHits = 0ull;
    UINT64 clobberInvalidations = 0ull;
};

FixedFunctionDedupAtomics& GetFixedFunctionDedupAtomics() noexcept;
[[nodiscard]] FixedFunctionDedupStats SnapshotFixedFunctionDedupTelemetry() noexcept;

} // namespace fixed_function_state

// ---------------------------------------------------------------------------
// 3. Per-Resource Command-List State Query / External-Pass Contract (C03)
// ---------------------------------------------------------------------------
namespace cmdlist_barrier_state {

struct ResourceHostStateQuery {
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    bool trackedInTextureStates = false;
    bool hasMixedSubresourceStates = false;
    bool managedCommonRest = false;
    bool trackedStatefulTransition = false;
    bool splitTransitionInFlight = false;
    bool fixedHeapState = false;
};

struct ExternalPassResourceRequest {
    ID3D12Resource* resource = nullptr;
    UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    D3D12_RESOURCE_STATES requiredState = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES callerDeclaredState = D3D12_RESOURCE_STATE_COMMON;
    bool isWrite = false;
};

struct ExternalPassResourceSnapshot {
    ID3D12Resource* nativeResource = nullptr;
    UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    D3D12_RESOURCE_STATES uniformStateBefore = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES stateDuring = D3D12_RESOURCE_STATE_COMMON;
    bool usedTextureStatesTracker = false;
    bool wasTrackedInTextureStates = false;
    bool hadMixedSubresources = false;
    bool isWrite = false;
    bool skippedFixedHeap = false;
    bool emittedPreTransition = false;
    bool hadStatefulTrackerEntry = false;
    D3D12_RESOURCE_STATES statefulPriorState = D3D12_RESOURCE_STATE_COMMON;
    bool statefulPriorSplitInFlight = false;
    std::vector<D3D12_RESOURCE_STATES> savedSubresourceStates;
};

struct ExternalPassStateScope {
    ScarlettCommandList* owner = nullptr;
    UINT64 recordingGeneration = 0ull;
    ID3D12GraphicsCommandList* nativeList = nullptr;
    std::vector<ExternalPassResourceSnapshot> resources;
    bool active = false;
};

// Queries the true native host resource state on this command list without mutating state.
// Accepts either a ScarlettResource wrapper or a raw native ID3D12Resource*.
[[nodiscard]] ResourceHostStateQuery QueryResourceHostState(
    ScarlettCommandList& list,
    ID3D12Resource* resource,
    UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
    D3D12_RESOURCE_STATES callerDeclaredState = D3D12_RESOURCE_STATE_COMMON) noexcept;

// Flushes pending barriers and transitions a single resource strictly from its true host state
// to `request.requiredState`, capturing the exact pre-pass state in `outSnapshot`.
[[nodiscard]] HRESULT TransitionResourceForExternalPass(
    ScarlettCommandList& list,
    const ExternalPassResourceRequest& request,
    ExternalPassResourceSnapshot& outSnapshot) noexcept;

// Batch-transitions ONLY the listed resources for an external/internal pass (deduplicating
// repeated resources, rolling back atomically if any transition fails), without disturbing
// unrelated tracked textures on the command list.
[[nodiscard]] HRESULT BeginExternalPassResources(
    ScarlettCommandList& list,
    std::span<const ExternalPassResourceRequest> requests,
    ExternalPassStateScope& outScope) noexcept;

// Restores a single resource back to its exact pre-pass state (including mixed subresource
// restoration and deterministic trailing UAV ordering for written resources).
[[nodiscard]] HRESULT RestoreResourceAfterExternalPass(
    ScarlettCommandList& list,
    ExternalPassResourceSnapshot& snapshot) noexcept;

// Restores all resources acquired by `BeginExternalPassResources`, marks written resources in
// GPU ownership trackers, invalidates cached desktop pipeline/root/fixed-function state, and
// bumps the P05 clobber epoch.
[[nodiscard]] HRESULT EndExternalPassResources(
    ExternalPassStateScope& scope) noexcept;

// Invalidates cached native fixed-function state (StencilRef, BlendFactor, Viewports, Scissors,
// DepthBounds, Topology) on `list` and increments its per-list clobber epoch.
void NotifyNativeFixedFunctionStateClobbered(ScarlettCommandList& list) noexcept;

// Returns the monotonic clobber epoch for `list` (for diagnostics and regression oracles).
[[nodiscard]] UINT64 QueryFixedFunctionClobberEpoch(const ScarlettCommandList& list) noexcept;

// Clears per-list stateful transition tracking (e.g. on Reset, ClearState, or Present).
void ResetStatefulResourceTracking(const ScarlettCommandList& list) noexcept;

// Records a forwarded legacy state transition on a non-COMMON-invariant resource so subsequent
// host-state queries and external pass brackets reflect the true native state.
void NoteStatefulResourceTransition(
    const ScarlettCommandList& list,
    ID3D12Resource* nativeResource,
    UINT subresource,
    D3D12_RESOURCE_STATES stateAfter,
    D3D12_RESOURCE_BARRIER_FLAGS flags) noexcept;

} // namespace cmdlist_barrier_state

} // namespace pc_compat::d3d12_internal
