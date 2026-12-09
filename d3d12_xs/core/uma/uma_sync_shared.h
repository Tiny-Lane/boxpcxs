#pragma once

#include <d3d12.h>

#include <atomic>
#include <cstdint>
#if defined(_M_X64) || defined(__x86_64__)
#include <intrin.h>
#endif

namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal {

inline bool HasAvx2Runtime() noexcept
{
#if defined(_M_X64) || defined(__x86_64__)
    static std::atomic<int> s_hasAvx2{-1};
    const int cached = s_hasAvx2.load(std::memory_order_relaxed);
    if (cached >= 0) {
        return cached != 0;
    }
    bool detected = false;
    int cpuInfo[4]{};
    __cpuid(cpuInfo, 0);
    if (cpuInfo[0] >= 7) {
        __cpuid(cpuInfo, 1);
        const bool hasOsxsave = (cpuInfo[2] & (1 << 27)) != 0;
        const bool hasAvx = (cpuInfo[2] & (1 << 28)) != 0;
        if (hasOsxsave && hasAvx) {
            const unsigned long long xcr0 = _xgetbv(0u);
            if ((xcr0 & 0x6ull) == 0x6ull) {
                __cpuidex(cpuInfo, 7, 0);
                detected = (cpuInfo[1] & (1 << 5)) != 0;
            }
        }
    }
    s_hasAvx2.store(detected ? 1 : 0, std::memory_order_relaxed);
    return detected;
#else
    return false;
#endif
}

inline uint64_t SplitMix64(uint64_t x) noexcept
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30u)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27u)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31u);
}

struct UmaDetileTelemetry {
    std::atomic<UINT64> gpuHits{0ull};
    std::atomic<UINT64> cpuFallbackSmall{0ull};
    std::atomic<UINT64> cpuFallbackOther{0ull};
};

struct UmaMaterialTelemetry {
    std::atomic<UINT64> lazyMaterialized{0ull};
    std::atomic<UINT64> asyncDetileSubmitted{0ull};
    std::atomic<UINT64> asyncDetileCompleted{0ull};
    std::atomic<UINT64> asyncCopySubmitted{0ull};
    std::atomic<UINT64> asyncCopyCompleted{0ull};
    std::atomic<UINT64> smoothColdTrims{0ull};
    std::atomic<UINT64> smoothColdTrimEvictedBytes{0ull};
    std::atomic<UINT64> smoothStagingTrimBytes{0ull};
    std::atomic<UINT64> smoothRetiredDrainedBytes{0ull};
    std::atomic<UINT64> writeWatchSkipped{0ull};
    std::atomic<UINT64> writeWatchDirty{0ull};
};

UmaDetileTelemetry& GlobalUmaDetileTelemetry() noexcept;
UmaMaterialTelemetry& GlobalUmaMaterialTelemetry() noexcept;

UINT64 QueryXMemMappingGeneration() noexcept;
} // namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal
