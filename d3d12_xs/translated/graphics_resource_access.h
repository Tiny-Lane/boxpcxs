#pragma once

#include "resource_access.h"

namespace pc_compat::d3d12_internal {
struct ScarlettCommandList;
namespace translated_gfx_detail {
struct TranslatedResolvers;

void InvalidateIndirectBatchAfterGraphics(
    ScarlettCommandList& list,
    const translated_shader_cache::TranslatedGraphicsPlan& plan,
    const TranslatedResolvers& resolvers) noexcept;
}
}

namespace pc_compat::translated_gfx {

// PSV0 covers declared UAVs. Heap and slot-memory writes can bypass it.
[[nodiscard]] inline bool HasOpaqueGraphicsUavAccess(
    const translated_shader_cache::TranslatedGraphicsPlan& plan) noexcept
{
    using namespace translated_resource_access;
    const auto& primary = plan.hasMs ? plan.ms : plan.vs;
    return HasOpaqueAccess(plan) || HasOpaqueStageAccess(primary, primary.psv0) ||
        (plan.hasPs && HasOpaqueStageAccess(plan.ps, plan.ps.psv0));
}

[[nodiscard]] inline bool MayWriteGraphicsUav(
    const translated_shader_cache::TranslatedGraphicsPlan& plan) noexcept
{
    const auto& primary = plan.hasMs ? plan.ms : plan.vs;
    return HasOpaqueGraphicsUavAccess(plan) || translated_resource_access::HasRootUav(plan) ||
        primary.psv0.uavCount != 0u || (plan.hasPs && plan.ps.psv0.uavCount != 0u);
}

[[nodiscard]] inline bool HasUnknownGraphicsUavWrites(
    const translated_shader_cache::TranslatedGraphicsPlan& plan,
    bool incompleteTableAccess) noexcept
{
    return HasOpaqueGraphicsUavAccess(plan) || (incompleteTableAccess && MayWriteGraphicsUav(plan));
}

} // namespace pc_compat::translated_gfx
