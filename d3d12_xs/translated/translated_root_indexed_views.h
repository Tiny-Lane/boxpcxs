#pragma once

#include "../scarlett_translated_shader_cache.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>

namespace pc_compat::translated_gfx {

inline constexpr size_t kMaxRootIndexedTableSlots = 16u;
inline constexpr size_t kMaxRootIndexedViewsPerDraw = 64u;
inline constexpr UINT64 kScarlettDescriptorStrideBytes = 32ull;

// Describes one descriptor table slot whose dynamic view indices were
// evaluated from stage.rootIndexedViews against the current staged root
// constants. Callers must resolve and retain at least requiredSpan contiguous
// descriptors without silent truncation.
struct RootIndexedTableRequest {
    uint8_t tableSlot = 0u;
    UINT64 titleHandle = 0ull;
    UINT baseTableSpan = 0u;
    UINT requiredSpan = 0u;
    std::span<const uint32_t> relativeIndices;
    bool hasCbv = false;
    // Number of leading base-table slots ([0, basePrepareSkipSpan)) that the
    // caller has already covered through every base-range consumer (texture
    // sync, buffer refresh including the summary-consumption window, alias
    // scan, and RAW/shadow handling). PrepareRootIndexedTableScoped skips
    // prepareSourceView only for relIndex < min(basePrepareSkipSpan,
    // baseTableSpan). The default 0 prepares every index (fail-safe for
    // callers that cannot certify base-range coverage).
    //
    // A caller may plan this span from the scan-limit bound alone
    // (ComputeRootIndexedBasePrepareSkipSpan with buffer coverage =
    // RootIndexedUmaScanLimit(baseTableSpan)) instead of a pre-scan, but
    // must then re-certify it against a fresh post-materialization scan
    // and prepare every selected index the fresh scan does not prove
    // covered. Never reuse a skip span computed from a stale snapshot.
    UINT basePrepareSkipSpan = 0u;
};

// Result returned by a caller's root-indexed table resolver. All fields are
// verified by the bridge; failing to certify lifetimeRetained or returning a
// span shorter than request.requiredSpan fails closed.
struct ResolvedRootIndexedTable {
    ID3D12DescriptorHeap* heap = nullptr;
    UINT heapIndex = 0u;
    UINT resolvedSpan = 0u;
    bool isSampler = false;
    bool lifetimeRetained = false;
};

using ResolveRootIndexedTableFn = bool (*)(
    void* context,
    const RootIndexedTableRequest& request,
    ResolvedRootIndexedTable& out) noexcept;

enum class RootIndexedCollectStatus : uint32_t {
    Ok = 0u,
    MissingMetadata = 1u,
    ConstantUnbound = 2u,
    TableUnbound = 3u,
    IndexOverflow = 4u,
    LimitExceeded = 5u,
};

struct RootIndexedViewPlan {
    struct Group {
        uint8_t tableSlot = 0u;
        UINT64 titleHandle = 0ull;
        UINT baseTableSpan = 0u;
        UINT requiredSpan = 0u;
        uint16_t indexOffset = 0u;
        uint16_t indexCount = 0u;
        bool hasCbv = false;
    };

    std::array<Group, kMaxRootIndexedTableSlots> groups{};
    size_t groupCount = 0u;
    std::array<uint32_t, kMaxRootIndexedViewsPerDraw> indices{};
    size_t indexCount = 0u;

    [[nodiscard]] RootIndexedTableRequest MakeRequest(size_t groupIndex) const noexcept
    {
        if (groupIndex >= groupCount) {
            return {};
        }
        const auto& g = groups[groupIndex];
        return RootIndexedTableRequest{
            g.tableSlot,
            g.titleHandle,
            g.baseTableSpan,
            g.requiredSpan,
            std::span<const uint32_t>(indices.data() + g.indexOffset, g.indexCount),
            g.hasCbv,
        };
    }
};

// Effective UMA table-scan window. This mirrors UmaTableScanLimit in
// core/uma/uma_buffer_refresh.h (256 slots above 1024, otherwise at most
// 512); keep the two in sync. It bounds both the summary-consumption window
// (TryRefreshTableUmaBuffersFromSummary requires coveredSlotCount >=
// UmaTableScanLimit(refreshCount) and consumes entries with
// relativeSlot < that span) and the token-scan fallback window in
// RefreshTranslatedTableUmaBuffers.
[[nodiscard]] inline constexpr UINT RootIndexedUmaScanLimit(UINT tableCount) noexcept
{
    if (tableCount > 1024u) {
        return 256u;
    }
    return tableCount < 512u ? tableCount : 512u;
}

// Intersection of the actual coverage ranges of every base-range consumer.
// Only slots inside every range may skip per-slot preparation; slots at or
// beyond any range must still go through prepareSourceView. Buffer and
// summary coverage inputs must already be effective windows (for example
// UmaTableScanLimit(refreshCount)), not logical table widths.
[[nodiscard]] inline constexpr UINT ComputeRootIndexedBasePrepareSkipSpan(
    UINT baseTableSpan, UINT textureCoverage, UINT bufferCoverage, UINT aliasCoverage) noexcept
{
    UINT span = baseTableSpan;
    if (textureCoverage < span) {
        span = textureCoverage;
    }
    if (bufferCoverage < span) {
        span = bufferCoverage;
    }
    if (aliasCoverage < span) {
        span = aliasCoverage;
    }
    return span;
}

// Overflow-safe computation of the title descriptor byte address for one
// relative view index inside a descriptor table.
[[nodiscard]] inline bool ComputeRootIndexedSourceHandle(
    UINT64 titleTableHandle, uint32_t relIndex, UINT64& outSourceHandle) noexcept
{
    outSourceHandle = 0ull;
    if (titleTableHandle == 0ull) {
        return false;
    }
    const UINT64 byteOffset = UINT64{relIndex} * kScarlettDescriptorStrideBytes;
    if (byteOffset > (std::numeric_limits<UINT64>::max)() - titleTableHandle) {
        return false;
    }
    outSourceHandle = titleTableHandle + byteOffset;
    return true;
}

// Evaluates all stage.rootIndexedViews across active graphics stages using
// getConstDword (matching the root constants marshaled into user data) and
// groups sorted, deduplicated relative indices per tableSlot with zero heap
// allocations.
template <typename GetConstFn, typename GetTableHandleFn>
[[nodiscard]] inline RootIndexedCollectStatus CollectRootIndexedViewPlan(
    const translated_shader_cache::TranslatedStagePlan* const* stages,
    size_t stageCount,
    GetConstFn&& getConstDword,
    GetTableHandleFn&& getTableHandle,
    RootIndexedViewPlan& outPlan,
    const char** outError = nullptr) noexcept
{
    outPlan = {};
    if (outError) {
        *outError = nullptr;
    }

    struct RawEntry {
        uint8_t groupIdx = 0u;
        uint32_t relIndex = 0u;
    };
    std::array<RawEntry, kMaxRootIndexedViewsPerDraw> rawEntries{};
    size_t rawCount = 0u;

    const auto findOrAddGroup = [&](uint8_t tableSlot, size_t& outGroupIdx) noexcept -> RootIndexedCollectStatus {
        for (size_t i = 0u; i < outPlan.groupCount; ++i) {
            if (outPlan.groups[i].tableSlot == tableSlot) {
                outGroupIdx = i;
                return RootIndexedCollectStatus::Ok;
            }
        }
        UINT64 titleHandle = 0ull;
        if (!getTableHandle(tableSlot, titleHandle) || titleHandle == 0ull) {
            if (outError) {
                *outError = "translated-root-indexed-table-unbound";
            }
            return RootIndexedCollectStatus::TableUnbound;
        }
        if (outPlan.groupCount >= kMaxRootIndexedTableSlots) {
            if (outError) {
                *outError = "translated-root-indexed-views-limit-exceeded";
            }
            return RootIndexedCollectStatus::LimitExceeded;
        }
        UINT baseSpan = 0u;
        bool hasCbv = false;
        for (size_t s = 0u; s < stageCount; ++s) {
            if (!stages[s]) {
                continue;
            }
            const auto span = stages[s]->TableSpan(tableSlot);
            if (span.descriptors > baseSpan) {
                baseSpan = span.descriptors;
            }
            hasCbv |= span.hasCbv;
        }
        outGroupIdx = outPlan.groupCount++;
        auto& g = outPlan.groups[outGroupIdx];
        g.tableSlot = tableSlot;
        g.titleHandle = titleHandle;
        g.baseTableSpan = baseSpan;
        g.requiredSpan = baseSpan;
        g.hasCbv = hasCbv;
        return RootIndexedCollectStatus::Ok;
    };

    for (size_t s = 0u; s < stageCount; ++s) {
        const auto* stage = stages[s];
        if (!stage) {
            continue;
        }
        for (const auto& spec : stage->rootIndexedViews) {
            uint32_t constVal = 0u;
            if (!getConstDword(spec.constantSlot, spec.constantDword, constVal)) {
                if (outError) {
                    *outError = "translated-root-indexed-constant-unbound";
                }
                return RootIndexedCollectStatus::ConstantUnbound;
            }
            size_t groupIdx = 0u;
            const auto groupStatus = findOrAddGroup(spec.tableSlot, groupIdx);
            if (groupStatus != RootIndexedCollectStatus::Ok) {
                return groupStatus;
            }
            const uint32_t relIndex =
                translated_shader_cache::TranslatedStagePlan::EvaluateRootIndexedDescriptorIndex(
                    spec, constVal);
            if (relIndex == (std::numeric_limits<uint32_t>::max)()) {
                if (outError) {
                    *outError = "translated-root-indexed-view-overflow";
                }
                return RootIndexedCollectStatus::IndexOverflow;
            }
            if (rawCount >= kMaxRootIndexedViewsPerDraw) {
                if (outError) {
                    *outError = "translated-root-indexed-views-limit-exceeded";
                }
                return RootIndexedCollectStatus::LimitExceeded;
            }
            rawEntries[rawCount++] = RawEntry{static_cast<uint8_t>(groupIdx), relIndex};
        }
    }

    if (rawCount == 0u) {
        if (outError) {
            *outError = "translated-root-indexed-views-missing-metadata";
        }
        return RootIndexedCollectStatus::MissingMetadata;
    }

    std::sort(rawEntries.begin(), rawEntries.begin() + static_cast<std::ptrdiff_t>(rawCount),
        [](const RawEntry& a, const RawEntry& b) noexcept {
            if (a.groupIdx != b.groupIdx) {
                return a.groupIdx < b.groupIdx;
            }
            return a.relIndex < b.relIndex;
        });

    for (size_t i = 0u; i < rawCount; ++i) {
        if (i > 0u &&
            rawEntries[i].groupIdx == rawEntries[i - 1u].groupIdx &&
            rawEntries[i].relIndex == rawEntries[i - 1u].relIndex) {
            continue;
        }
        auto& g = outPlan.groups[rawEntries[i].groupIdx];
        if (g.indexCount == 0u) {
            g.indexOffset = static_cast<uint16_t>(outPlan.indexCount);
        }
        outPlan.indices[outPlan.indexCount++] = rawEntries[i].relIndex;
        ++g.indexCount;
        const UINT needed = rawEntries[i].relIndex + 1u;
        if (needed > g.requiredSpan) {
            g.requiredSpan = needed;
        }
    }

    return RootIndexedCollectStatus::Ok;
}

// Strict fail-closed invariant check for a resolved root-indexed table.
[[nodiscard]] inline bool ValidateResolvedRootIndexedTable(
    const RootIndexedTableRequest& req,
    const ResolvedRootIndexedTable& resolved,
    ID3D12DescriptorHeap* boundViewHeap,
    UINT viewHeapCount,
    UINT viewHeapLimit,
    const char** outError = nullptr,
    bool* outIsHeapError = nullptr) noexcept
{
    const auto fail = [&](const char* msg, bool isHeapError) noexcept {
        if (outError) {
            *outError = msg;
        }
        if (outIsHeapError) {
            *outIsHeapError = isHeapError;
        }
        return false;
    };

    if (!resolved.heap || !boundViewHeap || resolved.heap != boundViewHeap) {
        return fail("translated-root-indexed-table-heap-not-bound", true);
    }
    if (resolved.isSampler) {
        return fail("translated-root-indexed-table-is-sampler", true);
    }
    if (!resolved.lifetimeRetained) {
        return fail("translated-root-indexed-lifetime-unretained", false);
    }
    if (req.requiredSpan == 0u || req.relativeIndices.empty() ||
        resolved.resolvedSpan < req.requiredSpan) {
        return fail("translated-root-indexed-span-truncated", false);
    }
    const UINT64 baseIndex = UINT64{resolved.heapIndex};
    const UINT64 spanEnd = baseIndex + UINT64{resolved.resolvedSpan};
    if (baseIndex >= UINT64{viewHeapCount} ||
        spanEnd > UINT64{viewHeapCount} ||
        baseIndex * kScarlettDescriptorStrideBytes > UINT64{(std::numeric_limits<uint32_t>::max)()}) {
        return fail("translated-root-indexed-view-oob", true);
    }
    if (viewHeapLimit != 0u &&
        (baseIndex >= UINT64{viewHeapLimit} ||
         baseIndex + UINT64{req.requiredSpan} > UINT64{viewHeapLimit})) {
        return fail("translated-root-indexed-view-oob", true);
    }
    for (const uint32_t relIndex : req.relativeIndices) {
        if (relIndex >= resolved.resolvedSpan) {
            return fail("translated-root-indexed-span-truncated", false);
        }
        const UINT64 absIndex = baseIndex + UINT64{relIndex};
        if (absIndex >= UINT64{viewHeapCount} ||
            (viewHeapLimit != 0u && absIndex >= UINT64{viewHeapLimit})) {
            return fail("translated-root-indexed-view-oob", true);
        }
    }
    return true;
}

// Lightweight RAII rollback guard for transactional resource/lease retention.
template <typename RollbackFn>
class ScopedRetentionRollback {
public:
    explicit ScopedRetentionRollback(RollbackFn rollback) noexcept
        : rollback_(std::move(rollback))
    {
    }

    ~ScopedRetentionRollback() noexcept
    {
        if (!committed_) {
            rollback_();
        }
    }

    ScopedRetentionRollback(const ScopedRetentionRollback&) = delete;
    ScopedRetentionRollback& operator=(const ScopedRetentionRollback&) = delete;
    ScopedRetentionRollback(ScopedRetentionRollback&&) = delete;
    ScopedRetentionRollback& operator=(ScopedRetentionRollback&&) = delete;

    void Commit() noexcept { committed_ = true; }

private:
    RollbackFn rollback_;
    bool committed_ = false;
};

// Scoped transactional helper for callers implementing ResolveRootIndexedTableFn.
// Enforces exact full-span resolution (no silent truncation), per-view source
// materialization/UMA/shadow sync, and atomic rollback of retained resources,
// heaps, and dynamic table leases if any step fails.
//
// Callback contracts:
//   resolveSpan(const RootIndexedTableRequest&, ResolvedRootIndexedTable&) -> bool
//     Resolves the contiguous table covering at least req.requiredSpan descriptors.
//   retainTable(const ResolvedRootIndexedTable&) -> bool
//     Retains the descriptor heap / dynamic lease for GPU lifetime.
//   prepareSourceView(uint8_t tableSlot, UINT64 sourceHandle, uint32_t relIndex,
//                     UINT absHeapIndex) -> bool
//     Ensures the exact view at sourceHandle is materialized, synced (UMA/alias/
//     UAV shadow), and its backing resource is retained on the command list.
//     Indices inside req.basePrepareSkipSpan (clamped to req.baseTableSpan)
//     are not passed to this callback: the caller must have certified that
//     every base-range consumer actually covers that prefix. All other
//     indices are passed here exactly once. Per-index bounds checks still
//     run for every index.
//   rollback() -> void
//     Restores command list retention containers (transferResources,
//     boundDescriptorHeaps, dynamicTableLeases) to their pre-call sizes.
template <typename ResolveSpanFn, typename RetainTableFn, typename PrepareSourceViewFn, typename RollbackFn>
[[nodiscard]] inline bool PrepareRootIndexedTableScoped(
    const RootIndexedTableRequest& req,
    ResolveSpanFn&& resolveSpan,
    RetainTableFn&& retainTable,
    PrepareSourceViewFn&& prepareSourceView,
    RollbackFn&& rollback,
    ID3D12DescriptorHeap* boundViewHeap,
    UINT viewHeapCount,
    UINT viewHeapLimit,
    ResolvedRootIndexedTable& out,
    const char** outError = nullptr) noexcept
{
    out = {};
    if (outError) {
        *outError = nullptr;
    }
    if (req.titleHandle == 0ull || req.requiredSpan == 0u || req.relativeIndices.empty()) {
        if (outError) {
            *outError = "translated-root-indexed-invalid-request";
        }
        return false;
    }

    ScopedRetentionRollback guard(std::forward<RollbackFn>(rollback));

    ResolvedRootIndexedTable candidate{};
    if (!resolveSpan(req, candidate)) {
        if (outError) {
            *outError = "translated-root-indexed-table-resolve-failed";
        }
        return false;
    }
    if (candidate.isSampler || !candidate.heap || !boundViewHeap || candidate.heap != boundViewHeap) {
        if (outError) {
            *outError = candidate.isSampler
                ? "translated-root-indexed-table-is-sampler"
                : "translated-root-indexed-table-heap-not-bound";
        }
        return false;
    }
    if (candidate.resolvedSpan < req.requiredSpan) {
        if (outError) {
            *outError = "translated-root-indexed-span-truncated";
        }
        return false;
    }
    if (!retainTable(candidate)) {
        if (outError) {
            *outError = "translated-root-indexed-lifetime-unretained";
        }
        return false;
    }

    const UINT basePrepareSkipSpan =
        (std::min)(req.basePrepareSkipSpan, req.baseTableSpan);
    for (const uint32_t relIndex : req.relativeIndices) {
        UINT64 sourceHandle = 0ull;
        if (!ComputeRootIndexedSourceHandle(req.titleHandle, relIndex, sourceHandle)) {
            if (outError) {
                *outError = "translated-root-indexed-source-overflow";
            }
            return false;
        }
        const UINT64 absIndex64 = UINT64{candidate.heapIndex} + UINT64{relIndex};
        if (absIndex64 >= UINT64{viewHeapCount} ||
            (viewHeapLimit != 0u && absIndex64 >= UINT64{viewHeapLimit})) {
            if (outError) {
                *outError = "translated-root-indexed-view-oob";
            }
            return false;
        }
        if (relIndex < basePrepareSkipSpan) {
            continue;
        }
        if (!prepareSourceView(
                req.tableSlot, sourceHandle, relIndex, static_cast<UINT>(absIndex64))) {
            if (outError) {
                *outError = "translated-root-indexed-source-view-failed";
            }
            return false;
        }
    }

    candidate.lifetimeRetained = true;
    if (!ValidateResolvedRootIndexedTable(
            req, candidate, boundViewHeap, viewHeapCount, viewHeapLimit, outError)) {
        return false;
    }

    guard.Commit();
    out = candidate;
    return true;
}

} // namespace pc_compat::translated_gfx
