#pragma once

#include "translated_pipeline_library.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>

namespace pc_compat::translated_shader_cache::pso_internal {

using Clock = std::chrono::steady_clock;

enum class PsoBudgetBucket : uint8_t {
    NormalGraphics = 0u,
    ScreenPassGraphics = 1u,
    ComputeCompile = 2u,
};

struct ActiveCompileOutcome {
    bool resolvedFromCache = false;
    const TranslatedPipelineLibrary* storedLibrary = nullptr;
};

extern thread_local ActiveCompileOutcome* g_activeCompileOutcome;
extern thread_local bool g_backgroundSubmitLargeDeferred;
extern thread_local bool g_submitHeavyCompute;

[[nodiscard]] uint64_t ElapsedUs(Clock::time_point start) noexcept;
[[nodiscard]] bool ReadDefaultEnabledEnvBool(const wchar_t* name) noexcept;
[[nodiscard]] uint32_t ConfiguredHeldFrameLimitMs() noexcept;
[[nodiscard]] uint64_t RemainingHeldFrameRoomUs() noexcept;
[[nodiscard]] uint64_t RemainingBucketBudgetUs(PsoBudgetBucket bucket) noexcept;
[[nodiscard]] uint64_t BeginBucketWaitSlice(PsoBudgetBucket bucket, uint64_t maxWantUs) noexcept;
void EndBucketWaitSlice(PsoBudgetBucket bucket) noexcept;

struct ScopedBucketWaitSlice {
    PsoBudgetBucket bucket = PsoBudgetBucket::NormalGraphics;
    uint64_t grantedUs = 0ull;

    ScopedBucketWaitSlice(PsoBudgetBucket b, uint64_t maxWantUs) noexcept
        : bucket(b), grantedUs(BeginBucketWaitSlice(b, maxWantUs))
    {
    }
    ~ScopedBucketWaitSlice()
    {
        if (grantedUs > 0ull) {
            EndBucketWaitSlice(bucket);
        }
    }
    ScopedBucketWaitSlice(const ScopedBucketWaitSlice&) = delete;
    ScopedBucketWaitSlice& operator=(const ScopedBucketWaitSlice&) = delete;
};

struct HeavyComputeSubmitScope {
    bool prev = false;
    explicit HeavyComputeSubmitScope(bool enable) noexcept : prev(g_submitHeavyCompute)
    {
        g_submitHeavyCompute = enable;
    }
    ~HeavyComputeSubmitScope() { g_submitHeavyCompute = prev; }
};

void RecordLibraryQueueWaitUs(TranslatedPipelineLibrary* lib, uint64_t elapsedUs) noexcept;
void RecordLibraryPrepareUs(TranslatedPipelineLibrary* lib, uint64_t elapsedUs) noexcept;
void RecordLibraryColdCompileUs(TranslatedPipelineLibrary* lib, uint64_t elapsedUs) noexcept;
void RecordLibraryMemoryThrottleUs(TranslatedPipelineLibrary* lib, uint64_t elapsedUs) noexcept;
void RecordLibraryInFlightCoalesced(TranslatedPipelineLibrary* lib) noexcept;

} // namespace pc_compat::translated_shader_cache::pso_internal
