#pragma once

// Static per-(PSO, RootSignature) binding pre-resolution shared by Compute,
// Indirect Compute, and Graphics recording paths. Pre-computes immutable
// user-data runs, descriptor-table spans, half-view metadata, and special
// user-data maps once per live (plan, root) pair so hot dispatches and draws
// avoid repeated O(U + R + H) metadata scans and root-signature walks.

#include "../../scarlett_compute_translation.h"
#include "../../scarlett_translated_shader_cache.h"
#include "../../translated/compute_resource_access.h"

#include <algorithm>
#include <array>
#include <climits>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

namespace pc_compat::d3d12_internal::binding_detail {

// Shared helper for SlotMemory page-directory dispatch preparation across
// Compute and Graphics: packs staged root constants with a zero separator
// between distinct root parameters so adjacent slots cannot form a fake 64-bit
// address.
template <typename TryGetPaddedFn>
inline size_t CollectSeparatedRootConstants(
    TryGetPaddedFn&& tryGetPadded,
    std::array<uint32_t, 64u>& outConstants) noexcept
{
    size_t count = 0u;
    for (UINT slot = 0u;
         slot < pc_compat::scarlett_compute::StagedRootConstants::kMaxParams &&
         count < outConstants.size();
         ++slot) {
        const UINT32* ptr = nullptr;
        UINT stagedCount = 0u;
        if (!tryGetPadded(slot, ptr, stagedCount) || !ptr) {
            continue;
        }
        const UINT take = (std::min)(
            stagedCount, static_cast<UINT>(outConstants.size() - count));
        for (UINT i = 0u; i < take; ++i) {
            outConstants[count++] = ptr[i];
        }
        if (count < outConstants.size()) {
            outConstants[count++] = 0u;
        }
    }
    return count;
}

// Immutable static binding plan pre-resolved once per live
// (TranslatedComputePlan, RootSignatureCatalog::Entry) pair.
struct PreResolvedComputeBinding {
    struct ConstRun {
        uint8_t titleSlot = 0u;
        uint8_t destUdIndex = 0u;
        uint8_t srcDword = 0u;
        uint8_t count = 0u;
        bool rootAllowsZeroFallback = false;
        uint32_t rootNum32BitValues = 0u;
    };

    struct TableSlotPlan {
        static constexpr size_t kMaxUdTargets = 8u;
        uint8_t titleSlot = 0u;
        uint8_t udIndexCount = 0u;
        std::array<uint8_t, kMaxUdTargets> udIndices{};
        bool boundedTable = false;
        bool shaderMayReadCbv = false;
        bool mayAccessBufferSrv = true;
        bool mayAccessTextureSrv = true;
        bool mayAccessUav = true;
        bool hasExactAccessFlags = false;
        bool reqFullSpan = false;
        bool samplerTable = false;
        bool slotHasHalfViews = false;
        bool halfViewStaticError = false;
        const char* halfViewStaticFailReason = nullptr;
        UINT shaderSpanDescriptors = 0u;
        UINT baseTableCount = 0u;
        UINT halfRequiredSpan = 0u;
        uint64_t halfViewSig = 0ull;
        uint32_t halfViewOffset = 0u;
        uint32_t halfViewCount = 0u;
    };

    struct SpecialUdEntry {
        uint32_t udIndex = 0u;
        uint8_t slot = 0u;
        uint32_t otherCode = 0u;
        uint32_t dword = 0u;
    };

    struct MemRootAddrSlot {
        uint8_t slot = 0u;
        bool rootParamIsUav = false;
    };

    struct MemViewAddrEntry {
        uint8_t slot = 0u;
        uint32_t dword = 0u;
    };

    struct RootDescViewBias {
        static constexpr size_t kMaxTargets = 4u;
        uint8_t count = 0u;
        std::array<uint8_t, kMaxTargets> udIndices{};
        bool overflowed = false;
    };

    pc_compat::scarlett_compute::ComputeResourceAccess access{};
    bool indexesGlobalHeap = false;
    bool hasSlotStrides = false;
    bool needsBindlessUmaRefresh = false;
    bool hasRootDescriptors = false;
    bool hasBoundedRoots = false;
    bool readsBvhState = false;
    bool hasViewAddrSpecialUd = false;
    bool hasDispatchThreadsXUd = false;
    bool hasRootAddrUd = false;
    bool hasTableUd = false;
    bool planHasHalfViews = false;
    bool halfViewsStaticValid = true;
    bool halfViewsFailIsLimit = false;
    uint8_t halfViewsStaticFailSlot = 0u;
    const char* halfViewsStaticFailReason = nullptr;

    uint32_t effectiveUdCount = 1u;
    bool canUseFastPack = false;

    std::vector<uint8_t> halfViewRequiredSlots;
    std::vector<ConstRun> constRuns;
    std::vector<TableSlotPlan> tables;
    std::vector<uint32_t> flatHalfViewSlots;
    std::vector<SpecialUdEntry> specialUds;
    std::vector<MemRootAddrSlot> memRootAddrSlots;
    std::vector<MemViewAddrEntry> memViewAddrEntries;
    std::vector<uint8_t> memBuilderUavRootSlots;
    std::vector<RootDescViewBias> rootDescViewBias;

    [[nodiscard]] std::span<const uint32_t> HalfViewSlotsFor(const TableSlotPlan& t) const noexcept
    {
        if (t.halfViewCount == 0u ||
            t.halfViewOffset > flatHalfViewSlots.size() ||
            t.halfViewCount > flatHalfViewSlots.size() - t.halfViewOffset) {
            return {};
        }
        return std::span<const uint32_t>(
            flatHalfViewSlots.data() + t.halfViewOffset, t.halfViewCount);
    }
};

// Acquires or builds a cached PreResolvedComputeBinding in a bounded,
// ABA-proof (weak_ptr-validated) thread-local cache. Returns nullptr on OOM.
const PreResolvedComputeBinding* AcquirePreResolvedComputeBinding(
    const std::shared_ptr<const pc_compat::translated_shader_cache::TranslatedComputePlan>& planSp,
    const std::shared_ptr<const pc_compat::scarlett_compute::RootSignatureCatalog::Entry>& rootSp) noexcept;

// Pre-resolved static descriptor-table span specs across active graphics stages
// (VS/MS + optional PS) for ResolveTableEx.
struct PreResolvedGraphicsTablePlan {
    struct SlotSpec {
        uint8_t slot = 0u;
        UINT shaderDescriptors = 0u;
        bool shaderHasCbv = false;
        bool needsRootFallback = false;
        bool allStagesExactAccess = true;
        uint8_t unionAccessFlags = 0u;
    };

    std::vector<SlotSpec> slots;
    bool hasAnyTableUd = false;
};

// Acquires or builds a cached PreResolvedGraphicsTablePlan in a bounded,
// ABA-proof thread-local cache. Returns nullptr on OOM.
const PreResolvedGraphicsTablePlan* AcquirePreResolvedGraphicsTablePlan(
    const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& plan) noexcept;

} // namespace pc_compat::d3d12_internal::binding_detail
