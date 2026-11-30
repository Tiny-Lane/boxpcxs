#pragma once

#include "../scarlett_compute_translation.h"

#include <algorithm>

namespace pc_compat::scarlett_compute {

// PSV0 describes declared resources, not arbitrary SM 6.6 heap accesses or
// the emulated GPU address space. Never manufacture a successful reflection
// result from PCSH binding metadata.
struct ComputeResourceAccess {
    bool mayWriteUav = false;
    bool opaqueUavAccess = false;

    [[nodiscard]] bool HasUnknownWrites(bool unscannedViewTable,
                                        bool unresolvedUav) const noexcept
    {
        return opaqueUavAccess || unresolvedUav || (mayWriteUav && unscannedViewTable);
    }

    [[nodiscard]] bool NeedsGlobalBarrier(bool indirect, bool unscannedViewTable,
                                          bool unresolvedUav) const noexcept
    {
        return HasUnknownWrites(unscannedViewTable, unresolvedUav) ||
            (indirect && mayWriteUav);
    }
};

[[nodiscard]] inline ComputeResourceAccess ClassifyComputeResourceAccess(
    const translated_shader_cache::TranslatedComputePlan& plan,
    const ComputePsv0Counts& psv) noexcept
{
    using namespace translated_shader_cache;
    // Stride metadata can be consumed by dynamically addressed resources.
    // Until the pack carries a per-access read/write summary, do not certify
    // these shaders as read-only for indirect-clamp reuse.
    constexpr uint32_t kOpaqueFeatures = kFeatDirectHeap | kFeatSlotMemory |
        kFeatRootIndexedViews | kFeatSlotStrides | kFeatSlotTableStrides;
    const bool opaque = !psv.parsed || plan.memory.Required() ||
        ((plan.featureMask | plan.cs.featureMask) & kOpaqueFeatures) != 0u;
    const bool rootUav = std::any_of(plan.rootDescriptors.begin(), plan.rootDescriptors.end(),
        [](const auto& root) { return root.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV; });
    const bool table = std::any_of(plan.cs.userData.begin(), plan.cs.userData.end(),
        [](const auto& ud) { return ud.rootKind == kRootKindTable; });
    return {opaque || psv.uavCount != 0u || rootUav || table, opaque};
}

} // namespace pc_compat::scarlett_compute
