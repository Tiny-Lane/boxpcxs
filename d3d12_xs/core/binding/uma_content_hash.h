#pragma once

#include <windows.h>
#include <cstddef>
#include <cstdint>

namespace pc_compat::d3d12_internal::binding_detail {

// Hash the full readable title range, not only its edges.
bool ComputeFastFullContentHash64(
    UINT64 titleVa, size_t bytes, UINT64& outHash, uint64_t* outCpuVa = nullptr) noexcept;

} // namespace pc_compat::d3d12_internal::binding_detail
