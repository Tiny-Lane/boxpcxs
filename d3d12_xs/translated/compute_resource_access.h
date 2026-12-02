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

// PSV0 describes declared resources, not arbitrary SM 6.6 heap accesses or
// the emulated GPU address space. Never manufacture a successful reflection
// result from PCSH binding metadata.
struct ComputeResourceAccess {
    bool mayWriteUav = false;
    bool opaqueUavAccess = false;

    [[nodiscard]] bool HasUnknownWrites(bool unscannedViewTable,
                                        bool unresolvedUav) const noexcept
    {
        return opaqueUavAccess || (mayWriteUav && (unresolvedUav || unscannedViewTable));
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
    using namespace translated_resource_access;
    const bool opaque = HasOpaqueAccess(plan) || HasOpaqueStageAccess(plan.cs, psv) ||
        (psv.uavCount != 0u && (plan.featureMask & translated_shader_cache::kFeatRootIndexedViews) != 0u);
    return {opaque || psv.uavCount != 0u || HasRootUav(plan), opaque};
}

} // namespace pc_compat::scarlett_compute
