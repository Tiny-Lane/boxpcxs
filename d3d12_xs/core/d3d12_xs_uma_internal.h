#pragma once

#include "d3d12_xs_internal.h"
#include "../compute/rdna2_detile_cs.h"
#include "../uma_upload/uma_upload_memory.h"

#include <atomic>
#include <cstdint>
#include <span>

namespace pc_compat::d3d12_internal {

void NotifyTargetedUmaTexturesInvalidated(std::span<ID3D12Resource* const> textures) noexcept;

} // namespace pc_compat::d3d12_internal

namespace pc_compat::d3d12_internal::cmdlist3d {

inline bool FastSafeReadUmaBytes(const void* src, void* dst, SIZE_T bytes) noexcept
{
    if (!src || !dst) {
        return false;
    }
    if (bytes == 0u) {
        return true;
    }
    const UINT_PTR begin = reinterpret_cast<UINT_PTR>(src);
    if (begin < 0x10000u || bytes > UINTPTR_MAX - begin) {
        return false;
    }
    return pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(
        static_cast<uint64_t>(begin),
        dst,
        static_cast<size_t>(bytes));
}

inline bool FastIsUmaRangeReadable(const void* src, SIZE_T bytes) noexcept
{
    if (!src) {
        return false;
    }
    if (bytes == 0u) {
        return true;
    }
    const UINT_PTR begin = reinterpret_cast<UINT_PTR>(src);
    if (begin < 0x10000u || bytes > UINTPTR_MAX - begin) {
        return false;
    }
    uint64_t cpuVa = 0ull;
    return pc_compat::uma_upload::FastIsUmaRangeReadableZeroExcept(
               static_cast<uint64_t>(begin),
               static_cast<size_t>(bytes),
               &cpuVa) &&
           cpuVa == static_cast<uint64_t>(begin);
}

inline uint64_t SplitMix64(uint64_t x) noexcept
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30u)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27u)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31u);
}

bool HasAnyNonZeroU64(
    const void* src, SIZE_T bytes, bool& outHasNonZero) noexcept;

void AppendUmaMaterialTelemetryFields(std::string& out) noexcept;

} // namespace pc_compat::d3d12_internal::cmdlist3d