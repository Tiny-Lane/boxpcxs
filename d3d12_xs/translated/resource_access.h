#pragma once

#include "../scarlett_translated_shader_cache.h"

#include <algorithm>

namespace pc_compat::translated_resource_access {

struct UavWriteKinds {
    bool buffer = false;
    bool texture = false;

    [[nodiscard]] bool Any() const noexcept { return buffer || texture; }
};

struct StageUavAccess {
    UavWriteKinds writes;
    bool opaque = false;
};

template<class Plan>
[[nodiscard]] inline bool HasRootUav(const Plan& plan) noexcept
{
    return std::any_of(plan.rootDescriptors.begin(), plan.rootDescriptors.end(),
        [](const auto& root) { return root.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV; });
}

[[nodiscard]] inline StageUavAccess ClassifyStageUavAccess(
    const translated_shader_cache::TranslatedStagePlan& stage,
    const ComputePsv0Counts& psv,
    uint32_t planFeatures,
    bool slotMemory,
    bool rootUav) noexcept
{
    using namespace translated_shader_cache;
    const auto features = stage.featureMask | planFeatures;
    if (slotMemory || (features & kFeatSlotMemory) != 0u ||
        !psv.parsed || psv.dxilOpsInvalid) {
        return {{true, true}, true};
    }

    const bool stageHasPrecise = HasPreciseDirectHeapClass(stage.featureMask);
    const bool planHasPrecise =
        !stageHasPrecise && stage.featureMask == 0u && HasPreciseDirectHeapClass(planFeatures);
    const bool preciseDirectHeap = stageHasPrecise || planHasPrecise;
    const uint32_t directFeatures = stageHasPrecise ? stage.featureMask : features;
    const bool directHeapUav = preciseDirectHeap
        ? UsesDirectResourceHeapUav(directFeatures)
        : (psv.hasDirectHeapOp || (features & kFeatDirectHeap) != 0u);
    const bool hasBoundTable = stage.HasBoundViewTable();
    const bool rootIndexedUav = (psv.uavCount != 0u || preciseDirectHeap) &&
        (stage.HasRootIndexedViews() || (features & kFeatRootIndexedViews) != 0u);
    if (psv.dxilOpsParsed) {
        const UavWriteKinds writes{
            psv.hasBufferUavWriteOp || psv.hasAtomicUavOp,
            psv.hasTextureUavWriteOp || psv.hasAtomicUavOp};
        // Unreflected writes cannot be assigned to the set of bound writers.
        // With precise direct-heap classification, ordinary Victory table UAVs
        // (which lower through SM6.6 createHandleFromHeap with psv.uavCount == 0)
        // are accounted for via bound root tables unless directHeapUav is set.
        const bool unreflectedUav = preciseDirectHeap
            ? (psv.uavCount == 0u && !rootUav && !hasBoundTable)
            : (psv.uavCount == 0u);
        return {writes, directHeapUav || rootIndexedUav || unreflectedUav || psv.hasUnknownUavOp};
    }

    // Legacy PSV0-only plans can prove absence only within declared bindings.
    const bool opaque = directHeapUav || rootIndexedUav;
    const bool mayWrite = opaque || psv.uavCount != 0u || rootUav;
    return {{mayWrite, mayWrite}, opaque};
}

} // namespace pc_compat::translated_resource_access
