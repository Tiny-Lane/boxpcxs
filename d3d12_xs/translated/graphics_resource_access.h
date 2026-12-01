#pragma once

#include "resource_access.h"

namespace pc_compat::translated_gfx {

// PCSH currently describes binding locations, not every dynamic UAV access.
// In particular, no explicit root UAV does NOT imply a read-only shader.
// Only certify graphics without opaque/table accesses as non-UAV writers.
[[nodiscard]] inline bool MayWriteGraphicsUav(
    const translated_shader_cache::TranslatedGraphicsPlan& plan) noexcept
{
    using namespace translated_resource_access;
    if (HasOpaqueAccess(plan) || HasRootUav(plan)) {
        return true;
    }
    const auto mayWriteStage = [](const translated_shader_cache::TranslatedStagePlan& stage) noexcept {
        return HasOpaqueStageAccess(stage) || HasTableAccess(stage);
    };
    return mayWriteStage(plan.hasMs ? plan.ms : plan.vs) ||
        (plan.hasPs && mayWriteStage(plan.ps));
}

} // namespace pc_compat::translated_gfx
