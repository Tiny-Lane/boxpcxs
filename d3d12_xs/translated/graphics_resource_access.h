#pragma once

#include "resource_access.h"

namespace pc_compat::translated_gfx {
struct GraphicsUavAccess;
}

namespace pc_compat::d3d12_internal {
struct ScarlettCommandList;
namespace translated_gfx_detail {
struct TranslatedResolvers;

void InvalidateIndirectBatchAfterGraphics(
    ScarlettCommandList& list,
    const translated_shader_cache::TranslatedGraphicsPlan& plan,
    const TranslatedResolvers& resolvers) noexcept;
void InvalidateIndirectBatchAfterGraphics(
    ScarlettCommandList& list,
    const translated_shader_cache::TranslatedGraphicsPlan& plan,
    const TranslatedResolvers& resolvers,
    const translated_gfx::GraphicsUavAccess& uavAccess) noexcept;
}
}

namespace pc_compat::translated_gfx {

struct GraphicsUavAccess {
    translated_resource_access::UavWriteKinds writes;
    translated_resource_access::UavWriteKinds opaque;
};

[[nodiscard]] inline GraphicsUavAccess ClassifyGraphicsUavAccess(
    const translated_shader_cache::TranslatedGraphicsPlan& plan) noexcept
{
    using namespace translated_resource_access;
    const bool rootUav = HasRootUav(plan);
    const auto classify = [&](const auto& stage) noexcept {
        return ClassifyStageUavAccess(stage, stage.psv0, plan.featureMask,
            plan.memory.Required(), rootUav);
    };
    const auto primary = classify(plan.hasMs ? plan.ms : plan.vs);
    const auto pixel = plan.hasPs ? classify(plan.ps) : StageUavAccess{};
    return {{primary.writes.buffer || pixel.writes.buffer,
             primary.writes.texture || pixel.writes.texture},
            {(primary.opaqueBuffer && primary.writes.buffer) || (pixel.opaqueBuffer && pixel.writes.buffer),
             (primary.opaqueTexture && primary.writes.texture) || (pixel.opaqueTexture && pixel.writes.texture)}};
}

[[nodiscard]] inline bool MayWriteGraphicsBufferUav(
    const translated_shader_cache::TranslatedGraphicsPlan& plan) noexcept
{
    return ClassifyGraphicsUavAccess(plan).writes.buffer;
}

} // namespace pc_compat::translated_gfx
