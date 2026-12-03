#pragma once

#include <cstddef>
#include <cstdint>

// GDKX 261000 gen9 D3D12XBOX_PAGE_MAPPING_{RANGE,BATCH,FLAGS}.
namespace pc_compat::page_mapping {
inline constexpr uint32_t kIncrementing = 0u;
inline constexpr uint32_t kConstant = 1u;
inline constexpr uint32_t kNull = 2u;
inline constexpr uint32_t kSkip = 3u;
inline constexpr uint32_t kNoHazard = 1u;
inline constexpr uint32_t k2MiB = 2u;
inline constexpr uint32_t kValidFlags = kNoHazard | k2MiB;
inline constexpr uint64_t PageBytes(uint32_t flags) noexcept {
    return (flags & k2MiB) ? 2097152ull : 65536ull;
}
inline constexpr bool IsMap(uint32_t op) noexcept {
    return op == kIncrementing || op == kConstant;
}
struct ScarlettVmMappingOp {
    uint32_t op;
    uint32_t srcPageIndex;
    uint32_t numPages;
};
struct ScarlettVmRange {
    uint64_t dstGpuVa;
    uint32_t numOps;
    uint32_t reserved; // SDK implicit x64 padding
    const ScarlettVmMappingOp* pOps;
};
static_assert(sizeof(ScarlettVmMappingOp) == 12 && alignof(ScarlettVmMappingOp) == 4);
static_assert(offsetof(ScarlettVmMappingOp, srcPageIndex) == 4);
static_assert(offsetof(ScarlettVmMappingOp, numPages) == 8);
static_assert(sizeof(ScarlettVmRange) == 24 && alignof(ScarlettVmRange) == 8);
static_assert(offsetof(ScarlettVmRange, numOps) == 8);
static_assert(offsetof(ScarlettVmRange, pOps) == 16);
// Called while XMem owns mappingLock. The receiver may only append/coalesce
// ranges, must not call back into XMem, and must not throw across the DLL ABI.
using ChangedRangeFn = void (*)(void* context, uint64_t begin, uint64_t end, bool isMap) noexcept;
#ifdef _WIN32
using UpdateGpuPageMappingsFn = int (__stdcall *)(uint32_t, const void*, uint64_t,
    uint32_t, uint32_t, uint64_t*, uint64_t*, ChangedRangeFn, void*);
#endif
} // namespace pc_compat::page_mapping
