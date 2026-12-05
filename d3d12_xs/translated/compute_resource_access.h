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
    const uint32_t features = plan.featureMask | plan.cs.featureMask;
    const bool slotMemory = plan.memory.Required() || (features & kFeatSlotMemory) != 0u;
    constexpr uint32_t kSlotMemoryReadProof = kFeatSlotMemory | kFeatSlotMemoryReadOnly;
    const bool slotMemoryReadOnly = (plan.cs.featureMask & kSlotMemoryReadProof) == kSlotMemoryReadProof;
    const auto stage = ClassifyStageUavAccess(plan.cs, psv, plan.featureMask,
        slotMemory, rootUav, slotMemoryReadOnly);
    const bool stageHasPrecise = HasPreciseDirectHeapClass(plan.cs.featureMask);
    const bool planHasPrecise =
        !stageHasPrecise && plan.cs.featureMask == 0u && HasPreciseDirectHeapClass(plan.featureMask);
    const bool preciseDirectHeap = stageHasPrecise || planHasPrecise;
    const uint32_t directFeatures = stageHasPrecise ? plan.cs.featureMask : features;
    const bool directHeapUav = preciseDirectHeap
        ? UsesDirectResourceHeapUav(directFeatures)
        : (psv.hasDirectHeapOp || (features & kFeatDirectHeap) != 0u);
    const bool missingReflection = !psv.parsed || psv.dxilOpsInvalid;
    const bool rootIndexedUav = (psv.uavCount != 0u || preciseDirectHeap) &&
        (plan.cs.HasRootIndexedViews() || (features & kFeatRootIndexedViews) != 0u);
    const bool mayAccessUav = stage.writes.Any() || psv.uavCount != 0u || rootUav || directHeapUav;
    // SlotMemory reads still use GPU-writable views and can write internal
    // fault feedback. Keep ordering conservative even with a title read proof.
    const bool opaqueOrdering = slotMemory || missingReflection ||
        (mayAccessUav && (directHeapUav || rootIndexedUav || stage.opaque));
    const bool opaqueBufWrite = stage.opaqueBuffer && stage.writes.buffer;
    const bool opaqueTexWrite = stage.opaqueTexture && stage.writes.texture;
    return {stage.writes.Any(), opaqueBufWrite || opaqueTexWrite,
        stage.writes.buffer, opaqueBufWrite,
        stage.writes.texture, opaqueTexWrite,
        mayAccessUav, opaqueOrdering};
}

} // namespace pc_compat::scarlett_compute
