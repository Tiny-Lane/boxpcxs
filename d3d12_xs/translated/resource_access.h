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

    const bool directHeap = psv.hasDirectHeapOp || (features & kFeatDirectHeap) != 0u;
    const bool rootIndexedUav = psv.uavCount != 0u &&
        (stage.HasRootIndexedViews() || (features & kFeatRootIndexedViews) != 0u);
    if (psv.dxilOpsParsed) {
        const UavWriteKinds writes{
            psv.hasBufferUavWriteOp || psv.hasAtomicUavOp,
            psv.hasTextureUavWriteOp || psv.hasAtomicUavOp};
        // Unreflected writes cannot be assigned to the set of bound writers.
        return {writes, directHeap || rootIndexedUav || psv.uavCount == 0u || psv.hasUnknownUavOp};
    }

    // Legacy PSV0-only plans can prove absence only within declared bindings.
    const bool opaque = directHeap || rootIndexedUav;
    const bool mayWrite = opaque || psv.uavCount != 0u || rootUav;
    return {{mayWrite, mayWrite}, opaque};
}

} // namespace pc_compat::translated_resource_access
