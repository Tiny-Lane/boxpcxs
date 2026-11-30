#pragma once

#include <winerror.h>

namespace pc_compat::d3d12_internal {
struct ScarlettCommandList;

// Resolve a PSO for actual dispatch, not speculative binding/prewarm.
[[nodiscard]] HRESULT ResolveDemandedComputePipeline(
    ScarlettCommandList& list, bool* attemptedLazyResolve = nullptr) noexcept;
} // namespace pc_compat::d3d12_internal
