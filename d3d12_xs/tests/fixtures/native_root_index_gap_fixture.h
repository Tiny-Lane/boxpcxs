#pragma once

#include "../../translated/translated_root_indexed_views.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace pc_compat::test_fixtures {

// CPU-only coverage for the root-indexed collection and preparation gaps:
// unwritten vs written-zero root dwords, masked sub-index values (already
// extracted by the producer; RootIndexedViewSpec carries no mask or right
// shift), wrapped shift-add evaluation, excess shift, missing table, and
// target indices outside the resolved span or view heap. The fake heap
// pointer is never dereferenced (pointer equality and numeric bounds only),
// mirroring RunRootIndexedBasePrepareCoverage in test.cpp.
inline bool RunNativeRootIndexGapChecks()
{
    using RivSpec = pc_compat::translated_shader_cache::RootIndexedViewSpec;
    using StagePlan = pc_compat::translated_shader_cache::TranslatedStagePlan;
    using TableSpan = pc_compat::translated_shader_cache::TranslatedTableSpan;
    namespace gfx = pc_compat::translated_gfx;

    const auto check = [](bool condition, const char* step) {
        if (!condition) {
            std::fprintf(stderr, "FAIL: root-indexed gap coverage: %s\n", step);
        }
        return condition;
    };
    bool ok = true;

    // Strict constant source: only dwords recorded as written resolve;
    // anything else returns false instead of a zero-filled value.
    struct WrittenDword {
        uint8_t slot;
        uint32_t dword;
        uint32_t value;
    };
    const auto collectOne = [&](const RivSpec& spec, const WrittenDword* written,
                                size_t writtenCount, bool tableBound,
                                gfx::RootIndexedViewPlan& plan, const char*& error) {
        StagePlan stage{};
        stage.rootIndexedViews.push_back(spec);
        stage.tableSpans.push_back(TableSpan{spec.tableSlot, false, 4u, 0u, 0u});
        const StagePlan* stages[] = {&stage};
        const auto getConst = [&](uint8_t slot, uint32_t dword, uint32_t& out) noexcept -> bool {
            for (size_t i = 0u; i < writtenCount; ++i) {
                if (written[i].slot == slot && written[i].dword == dword) {
                    out = written[i].value;
                    return true;
                }
            }
            return false;
        };
        const auto getTable = [&](uint8_t slot, UINT64& out) noexcept -> bool {
            if (!tableBound || slot != spec.tableSlot) {
                return false;
            }
            out = 0x10000ull;
            return true;
        };
        error = nullptr;
        return gfx::CollectRootIndexedViewPlan(stages, 1u, getConst, getTable, plan, &error);
    };

    gfx::RootIndexedViewPlan plan{};
    const char* error = nullptr;
    RivSpec spec{};
    spec.tableSlot = 0u;
    spec.constantSlot = 1u;
    spec.constantDword = 0u;
    spec.shift = 5u;
    spec.byteOffset = 64u;

    // A written zero is bound and selects the byteOffset slot.
    const WrittenDword writtenZero[] = {{1u, 0u, 0u}};
    ok = check(collectOne(spec, writtenZero, 1u, true, plan, error) ==
                   gfx::RootIndexedCollectStatus::Ok &&
               plan.groupCount == 1u && plan.indexCount == 1u && plan.indices[0] == 2u &&
               plan.groups[0].requiredSpan == 4u,
               "written zero constant selects the base offset slot") && ok;

    // The same dword never written must be rejected, not read as zero.
    ok = check(collectOne(spec, nullptr, 0u, true, plan, error) ==
                   gfx::RootIndexedCollectStatus::ConstantUnbound &&
               error != nullptr &&
               std::strcmp(error, "translated-root-indexed-constant-unbound") == 0,
               "unwritten root dword is ConstantUnbound") && ok;

    // Masked sub-index: the value reaching the collector is the extracted
    // subfield (5), so (64 + (5 << 5)) >> 5 == 7 and the span expands to 8.
    const WrittenDword writtenSubIndex[] = {{1u, 0u, 5u}};
    ok = check(collectOne(spec, writtenSubIndex, 1u, true, plan, error) ==
                   gfx::RootIndexedCollectStatus::Ok &&
               plan.indexCount == 1u && plan.indices[0] == 7u &&
               plan.groups[0].requiredSpan == 8u,
               "masked sub-index value expands the required span") && ok;

    // Settled semantics: the byte address wraps in 32 bits and the result
    // is truncated by >>5, matching EvaluateRootIndexedDescriptorIndex.
    const WrittenDword writtenWrap[] = {{1u, 0u, 0xFFFFFFFFu}};
    ok = check(collectOne(spec, writtenWrap, 1u, true, plan, error) ==
                   gfx::RootIndexedCollectStatus::Ok &&
               plan.indexCount == 1u && plan.indices[0] == 1u,
               "wrapped shift-add matches the wrapping byte address") && ok;

    // Unaligned byte offsets truncate the same way (48 >> 5 == 1).
    spec.byteOffset = 48u;
    ok = check(collectOne(spec, writtenZero, 1u, true, plan, error) ==
                   gfx::RootIndexedCollectStatus::Ok &&
               plan.indexCount == 1u && plan.indices[0] == 1u,
               "unaligned byte offset truncates by the shift") && ok;
    spec.byteOffset = 64u;

    // An excess shift reaches the sentinel and is rejected as overflow.
    const WrittenDword writtenOne[] = {{1u, 0u, 1u}};
    spec.shift = 33u;
    ok = check(collectOne(spec, writtenOne, 1u, true, plan, error) ==
                   gfx::RootIndexedCollectStatus::IndexOverflow &&
               error != nullptr &&
               std::strcmp(error, "translated-root-indexed-view-overflow") == 0,
               "excess shift is IndexOverflow") && ok;
    spec.shift = 5u;

    // No bound title table is TableUnbound.
    const WrittenDword writtenThree[] = {{1u, 0u, 3u}};
    ok = check(collectOne(spec, writtenThree, 1u, false, plan, error) ==
                   gfx::RootIndexedCollectStatus::TableUnbound,
               "unbound title table is TableUnbound") && ok;

    // A stage without root-indexed views has no metadata to collect.
    {
        StagePlan emptyStage{};
        const StagePlan* stages[] = {&emptyStage};
        const auto getConst = [](uint8_t, uint32_t, uint32_t& out) noexcept -> bool {
            out = 0u;
            return true;
        };
        const auto getTable = [](uint8_t, UINT64& out) noexcept -> bool {
            out = 0x10000ull;
            return true;
        };
        error = nullptr;
        ok = check(gfx::CollectRootIndexedViewPlan(stages, 1u, getConst, getTable, plan, &error) ==
                       gfx::RootIndexedCollectStatus::MissingMetadata,
                   "stage without views is MissingMetadata") && ok;
    }

    // A maximal plain index (shift 0) expands the required span in the
    // collector; PrepareRootIndexedTableScoped below rejects it against
    // the real heap bound instead of preparing it.
    spec.shift = 0u;
    spec.byteOffset = 0u;
    ok = check(collectOne(spec, writtenWrap, 1u, true, plan, error) ==
                   gfx::RootIndexedCollectStatus::Ok &&
               plan.indexCount == 1u && plan.indices[0] == 0x07FFFFFFu &&
               plan.groups[0].requiredSpan == 0x08000000u,
               "maximal plain index expands the required span") && ok;

    auto* const fakeHeap =
        reinterpret_cast<ID3D12DescriptorHeap*>(static_cast<uintptr_t>(0x10000u));
    const auto runPrepare = [&](const std::vector<uint32_t>& indices, UINT requiredSpan,
                                UINT resolvedSpan, UINT heapCount,
                                std::vector<uint32_t>& prepared, int& rollbackCount,
                                const char*& prepareError, bool& retained) {
        gfx::RootIndexedTableRequest req{};
        req.tableSlot = 0u;
        req.titleHandle = 0x10000ull;
        req.baseTableSpan = 0u;
        req.requiredSpan = requiredSpan;
        req.relativeIndices = std::span<const uint32_t>(indices.data(), indices.size());
        prepareError = nullptr;
        gfx::ResolvedRootIndexedTable out{};
        const bool preparedOk = gfx::PrepareRootIndexedTableScoped(
            req,
            [&](const gfx::RootIndexedTableRequest&, gfx::ResolvedRootIndexedTable& candidate) noexcept {
                candidate.heap = fakeHeap;
                candidate.heapIndex = 0u;
                candidate.resolvedSpan = resolvedSpan;
                candidate.isSampler = false;
                candidate.lifetimeRetained = false;
                return true;
            },
            [](const gfx::ResolvedRootIndexedTable&) noexcept { return true; },
            [&](uint8_t, UINT64, uint32_t relIndex, UINT) noexcept {
                prepared.push_back(relIndex);
                return true;
            },
            [&]() noexcept { ++rollbackCount; },
            fakeHeap, heapCount, 0u, out, &prepareError);
        retained = out.lifetimeRetained;
        return preparedOk;
    };

    std::vector<uint32_t> prepared;
    int rollbackCount = 0;
    bool retained = false;

    // In-span control: the single index is prepared exactly once.
    ok = check(runPrepare({3u}, 4u, 4u, 8192u, prepared, rollbackCount, error, retained) &&
               prepared == std::vector<uint32_t>{3u} && rollbackCount == 0 && retained,
               "in-span index prepares once without rollback") && ok;

    // Target outside the resolved span: rejected before prepareSourceView
    // runs for that index, with rollback, even though the heap has room.
    prepared.clear();
    rollbackCount = 0;
    ok = check(!runPrepare({700u, 3u}, 4u, 4u, 8192u, prepared, rollbackCount, error, retained) &&
               prepared.empty() && rollbackCount == 1 && !retained &&
               error != nullptr &&
               std::strcmp(error, "translated-root-indexed-span-truncated") == 0,
               "index beyond resolved span is rejected before preparation") && ok;

    // Target inside the resolved span but beyond the view heap is OOB.
    prepared.clear();
    rollbackCount = 0;
    ok = check(!runPrepare({700u}, 701u, 701u, 512u, prepared, rollbackCount, error, retained) &&
               prepared.empty() && rollbackCount == 1 && !retained &&
               error != nullptr &&
               std::strcmp(error, "translated-root-indexed-view-oob") == 0,
               "index beyond view heap is rejected as out of bounds") && ok;

    // The standalone validator applies the same per-index target bound.
    {
        gfx::RootIndexedTableRequest req{};
        req.tableSlot = 0u;
        req.titleHandle = 0x10000ull;
        req.baseTableSpan = 0u;
        req.requiredSpan = 4u;
        const uint32_t indices[] = {700u};
        req.relativeIndices = std::span<const uint32_t>(indices, 1u);
        gfx::ResolvedRootIndexedTable resolved{};
        resolved.heap = fakeHeap;
        resolved.heapIndex = 0u;
        resolved.resolvedSpan = 512u;
        resolved.isSampler = false;
        resolved.lifetimeRetained = true;
        error = nullptr;
        ok = check(!gfx::ValidateResolvedRootIndexedTable(req, resolved, fakeHeap, 8192u, 0u, &error) &&
                   error != nullptr &&
                   std::strcmp(error, "translated-root-indexed-span-truncated") == 0,
                   "validator rejects an index beyond the resolved span") && ok;
    }

    if (ok) {
        std::puts("PASS: root-indexed gap coverage (unwritten, masked, wrapped, overflow, out-of-range)");
    }
    return ok;
}

} // namespace pc_compat::test_fixtures
