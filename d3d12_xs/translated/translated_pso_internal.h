#pragma once

#include "translated_pipeline_library.h"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <fstream>
#include <functional>
#include <mutex>
#include <string_view>

namespace pc_compat::translated_shader_cache::pso_internal {

using Clock = std::chrono::steady_clock;

inline constexpr auto kDefaultLibrarySaveInterval = std::chrono::seconds(20);

// SMT siblings share a physical core. Explicit runner budgets can only
// reduce the shared pool, including on asymmetric SMT machines.
constexpr unsigned NativeWorkerBudget(unsigned cores, unsigned requested, bool limited) noexcept
{
    const auto cap = (std::clamp)(cores / 2u, 1u, limited ? 4u : 8u);
    return requested ? (std::min)(requested, cap) : cap;
}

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
};

// Thread-local channel allowing Phase 3 compile callbacks (and legacy callers)
// to report cache-recheck hits and library-store ownership back to the runner.
struct ActiveCompileOutcome {
    bool resolvedFromCache = false;
    bool resolvedFromDedup = false;
    const TranslatedPipelineLibrary* storedLibrary = nullptr;
    // Borrowed from the executing job until its synchronous callback returns.
    const std::atomic<PsoCompilePriority>* priority = nullptr;
    // Native jobs resolve stages before entering the driver library, even
    // on a warm hit. The timestamps belong to this callback, not its waiters.
    Clock::time_point pipelineStart{};
    bool retriedOom = false;
};

inline thread_local ActiveCompileOutcome* g_activeCompileOutcome = nullptr;

// Only the resolved descriptor can be replayed. Stage preparation consumes
// compressed source and may already have published code to other jobs.
template<class Create, class Reclaim>
HRESULT CreateAsyncPipeline(Create&& create, Reclaim&& reclaim)
{
    const HRESULT hr = create();
    if (hr != E_OUTOFMEMORY || !reclaim()) return hr;
    if (auto* outcome = g_activeCompileOutcome) outcome->retriedOom = true;
    return create();
}

[[nodiscard]] uint64_t ElapsedUs(Clock::time_point start) noexcept;
[[nodiscard]] bool IsHostRamLimited() noexcept;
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
