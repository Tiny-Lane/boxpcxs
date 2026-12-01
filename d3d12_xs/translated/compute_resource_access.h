#pragma once

#include "../scarlett_compute_translation.h"

#include "resource_access.h"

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
    using namespace translated_resource_access;
    const bool opaque = !psv.parsed || HasOpaqueAccess(plan) || HasOpaqueStageAccess(plan.cs);
    return {opaque || psv.uavCount != 0u || HasRootUav(plan) || HasTableAccess(plan.cs), opaque};
}

} // namespace pc_compat::scarlett_compute
