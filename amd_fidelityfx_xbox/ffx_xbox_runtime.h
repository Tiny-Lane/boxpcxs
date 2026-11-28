#pragma once

#include "ffx_xbox_abi.h"

namespace pc_compat::ffx_xbox {

ffxReturnCode_t ShimFfxCreateContext(
    ffxContext* context,
    ffxCreateContextDescHeader* desc,
    const ffxAllocationCallbacks* memCb) noexcept;

ffxReturnCode_t ShimFfxDestroyContext(
    ffxContext* context,
    const ffxAllocationCallbacks* memCb) noexcept;

ffxReturnCode_t ShimFfxConfigure(
    ffxContext* context,
    const ffxConfigureDescHeader* desc) noexcept;

ffxReturnCode_t ShimFfxQuery(
    ffxContext* context,
    ffxQueryDescHeader* desc) noexcept;

ffxReturnCode_t ShimFfxDispatch(
    ffxContext* context,
    const ffxDispatchDescHeader* desc) noexcept;

void LogShimTelemetrySummary(const char* reason) noexcept;

} // namespace pc_compat::ffx_xbox

