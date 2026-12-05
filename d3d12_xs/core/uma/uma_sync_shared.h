#pragma once

#include <d3d12.h>

#include <atomic>
#include <cstdint>

namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal {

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
