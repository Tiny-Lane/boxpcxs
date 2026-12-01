#pragma once

#include "../scarlett_translated_shader_cache.h"

#include <algorithm>

namespace pc_compat::translated_resource_access {

// PCSH binding metadata cannot describe every dynamically indexed write.
inline constexpr uint32_t kOpaqueFeatures =
    translated_shader_cache::kFeatDirectHeap | translated_shader_cache::kFeatSlotMemory |
    translated_shader_cache::kFeatRootIndexedViews | translated_shader_cache::kFeatSlotStrides |
    translated_shader_cache::kFeatSlotTableStrides;

template<class Plan>
[[nodiscard]] inline bool HasOpaqueAccess(const Plan& plan) noexcept
{
    return plan.memory.Required() || (plan.featureMask & kOpaqueFeatures) != 0u;
}

[[nodiscard]] inline bool HasOpaqueStageAccess(
    const translated_shader_cache::TranslatedStagePlan& stage) noexcept
{
    return (stage.featureMask & kOpaqueFeatures) != 0u;
}

template<class Plan>
[[nodiscard]] inline bool HasRootUav(const Plan& plan) noexcept
{
    return std::any_of(plan.rootDescriptors.begin(), plan.rootDescriptors.end(),
        [](const auto& root) { return root.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV; });
}

[[nodiscard]] inline bool HasTableAccess(
    const translated_shader_cache::TranslatedStagePlan& stage) noexcept
{
    return std::any_of(stage.userData.begin(), stage.userData.end(), [](const auto& ud) {
        return ud.rootKind == translated_shader_cache::kRootKindTable;
    });
}

} // namespace pc_compat::translated_resource_access
