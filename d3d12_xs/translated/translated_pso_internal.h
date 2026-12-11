#pragma once

#include "translated_pipeline_library.h"
#include "../../common/compute_warm_manifest.h"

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

inline bool WantsHostPrewarmLibrary() noexcept
{
    wchar_t enabled[2]{};
    return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_HOST_PREWARM_PSOLIB", enabled,
        static_cast<DWORD>(std::size(enabled))) == 1u && enabled[0] == L'1';
}

// One report also bounds decoded records, queued phases and transient
// pipeline objects for the dedicated single-writer prewarm commands.
class HostPrewarmReport {
public:
    HostPrewarmReport(const std::filesystem::path& manifest, size_t targets, bool inspect = false)
        : inspect_(inspect)
    {
        auto path = manifest;
        path += L".result";
        result_.open(path, std::ios::binary | std::ios::trunc);
        result_ << "HOST_BEGIN pid=" << GetCurrentProcessId() << " targets=" << targets << '\n' << std::flush;
    }
    [[nodiscard]] bool Ready() const { return static_cast<bool>(result_); }

    void Acquire()
    {
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [&] { return inFlight_ < compute_warm::kMaxTargets; });
        ++inFlight_;
    }
    void Record(std::string_view sha, HRESULT hr, bool hasPso, bool cached, double ms)
    {
        const bool ok = SUCCEEDED(hr) && hasPso;
        const bool missing = inspect_ && hr == S_FALSE && !hasPso;
        const std::lock_guard lock(mutex_);
        if (!ok && !missing && SUCCEEDED(firstFailure_)) firstFailure_ = FAILED(hr) ? hr : E_FAIL;
        result_ << "RESULT " << sha << (missing ? " missing " : ok ? (cached ? " cached " : " warmed ") : " failed ")
            << ms << '\n' << std::flush;
        --inFlight_;
        ready_.notify_one();
    }
    HRESULT Finish(AsyncPsoCompiler& compiler, TranslatedPipelineLibrary* stagedLibrary = nullptr)
    {
        {
            std::unique_lock lock(mutex_);
            ready_.wait(lock, [&] { return inFlight_ == 0u; });
        }
        const HRESULT stopped = compiler.Shutdown();
        if (FAILED(stopped) && SUCCEEDED(firstFailure_)) firstFailure_ = stopped;
        if (stagedLibrary && SUCCEEDED(firstFailure_)) {
            const HRESULT published = stagedLibrary->PublishPrewarmSnapshot();
            if (FAILED(published)) firstFailure_ = published;
        }
        result_ << "HOST_END elapsed_ms=" << ElapsedUs(start_) / 1000u
            << " hr=" << static_cast<uint32_t>(firstFailure_) << '\n' << std::flush;
        return result_ ? firstFailure_ : E_FAIL;
    }

private:
    std::ofstream result_;
    const Clock::time_point start_ = Clock::now();
    std::mutex mutex_;
    std::condition_variable ready_;
    size_t inFlight_ = 0u;
    HRESULT firstFailure_ = S_OK;
    const bool inspect_;
};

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
