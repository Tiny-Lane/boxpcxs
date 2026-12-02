#pragma once

#include "../scarlett_compute_translation.h"
#include "../scarlett_descriptor_bridge.h"

#include "resource_access.h"

namespace pc_compat::scarlett_compute {

struct TableAliasTokenCoverage {
    bool complete;
    bool cacheable;
};

// Completeness describes writer coverage. An SRV that resolves late can
// change the resource used for alias synchronization without adding a writer.
[[nodiscard]] inline constexpr TableAliasTokenCoverage ClassifyTableAliasToken(
    const ScarlettDescriptorBridge::CpuMirrorToken& token) noexcept
{
    using Bridge = ScarlettDescriptorBridge;
    if (token.magic == Bridge::kCpuMirrorTokenMagic) {
        switch (token.kindAndGen & 0xFu) {
        case Bridge::kCpuMirrorKindSrv:
        case Bridge::kCpuMirrorKindUav:
        case Bridge::kCpuMirrorKindCbv:
            return {true, true};
        case Bridge::kCpuMirrorKindLazySrv:
        case Bridge::kCpuMirrorKindLazyUav:
        case Bridge::kCpuMirrorKindDeferredUmaTex:
            return {true, false};
        }
    }
    return {false, false};
}

struct ComputeResourceAccess {
    bool mayWriteUav = false;
    bool opaqueUavAccess = false;
    bool mayWriteBufferUav = false;
    bool opaqueBufferUavAccess = false;
    bool mayWriteTextureUav = false;
    bool opaqueTextureUavAccess = false;
    bool mayAccessUav = false;
    bool opaqueUavOrdering = false;

    [[nodiscard]] bool HasUnknownWrites(bool unscanned, bool unresolved) const noexcept
    {
        return opaqueUavAccess || (mayWriteUav && (unresolved || unscanned));
    }

    [[nodiscard]] bool HasUnknownBufferWrites(bool unscanned, bool unresolved) const noexcept
    {
        return opaqueBufferUavAccess || (mayWriteBufferUav && (unresolved || unscanned));
    }

    [[nodiscard]] bool HasUnknownTextureWrites(bool unscanned, bool unresolved) const noexcept
    {
        return opaqueTextureUavAccess || (mayWriteTextureUav && (unresolved || unscanned));
    }

    [[nodiscard]] bool NeedsGlobalBarrier(bool indirect, bool unscanned,
                                          bool unresolved) const noexcept
    {
        // UAV ordering also covers reads before a later write.
        return HasUnknownWrites(unscanned, unresolved) || opaqueUavOrdering ||
            (mayAccessUav && (indirect || unscanned || unresolved));
    }
};

[[nodiscard]] inline ComputeResourceAccess ClassifyComputeResourceAccess(
    const translated_shader_cache::TranslatedComputePlan& plan,
    const ComputePsv0Counts& psv) noexcept
{
    using namespace translated_resource_access;
    using namespace translated_shader_cache;
    const bool rootUav = HasRootUav(plan);
    const auto stage = ClassifyStageUavAccess(plan.cs, psv, plan.featureMask,
        plan.memory.Required(), rootUav);
    const bool mayAccessUav = stage.writes.Any() || psv.uavCount != 0u || rootUav;
    // Pure read-only compute shaders never require global UAV ordering barriers even
    // when lowered through SM6.6 descriptor-heap indexing.
    const bool opaqueOrdering = mayAccessUav && (
        psv.hasDirectHeapOp ||
        ((plan.featureMask | plan.cs.featureMask) & kFeatDirectHeap) != 0u ||
        (psv.uavCount != 0u && (plan.cs.HasRootIndexedViews() ||
            ((plan.featureMask | plan.cs.featureMask) & kFeatRootIndexedViews) != 0u)));
    return {stage.writes.Any(), stage.opaque && stage.writes.Any(),
        stage.writes.buffer, stage.opaque && stage.writes.buffer,
        stage.writes.texture, stage.opaque && stage.writes.texture,
        mayAccessUav, opaqueOrdering};
}

} // namespace pc_compat::scarlett_compute
