#pragma once

#include "translated_pipeline_library.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <string_view>

namespace pc_compat::translated_shader_cache::pso_internal {

using Clock = std::chrono::steady_clock;

inline constexpr auto kDefaultLibrarySaveInterval = std::chrono::seconds(20);
inline constexpr uint64_t kSlowComputeCompileThresholdUs = 500000ull;

struct PipelineNameHash {
    using is_transparent = void;
    size_t operator()(std::wstring_view name) const noexcept
    {
        return std::hash<std::wstring_view>{}(name);
    }
};

enum class PsoBudgetBucket : uint8_t {
    NormalGraphics = 0u,
    ScreenPassGraphics = 1u,
    ComputeCompile = 2u,
};

// Thread-local channel allowing Phase 3 compile callbacks (and legacy callers)
// to report cache-recheck hits and library-store ownership back to the runner.
struct ActiveCompileOutcome {
    bool resolvedFromCache = false;
    bool resolvedFromDedup = false;
    const TranslatedPipelineLibrary* storedLibrary = nullptr;
};

extern thread_local ActiveCompileOutcome* g_activeCompileOutcome;

[[nodiscard]] uint64_t ElapsedUs(Clock::time_point start) noexcept;
[[nodiscard]] bool ReadDefaultEnabledEnvBool(const wchar_t* name) noexcept;
[[nodiscard]] bool IsHostRamLimited() noexcept;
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

} // namespace pc_compat::translated_shader_cache::pso_internal
