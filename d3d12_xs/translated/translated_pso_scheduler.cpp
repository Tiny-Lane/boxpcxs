#include "translated_pipeline_library.h"
#include "translated_pso_internal.h"
#include "translated_root_signature_cache.h"
#include "../../common/runtime_context.h"
#include "../../common/compute_warm_manifest.h"
#include "../scarlett_sync_diagnostics.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat::translated_shader_cache {
namespace {

using Microsoft::WRL::ComPtr;
using Clock = pso_internal::Clock;
using pc_compat::runtime_context::IsTestProcess;

constexpr auto kSaveInterval = std::chrono::seconds(20);
constexpr auto kCommitPressurePoll = std::chrono::milliseconds(250);
constexpr uint32_t kLargePrewarmRecordBytes = 128u * 1024u;
constexpr std::wstring_view kLazyComputeJobPrefix = L"lazy_compute_job_";

std::atomic<uint64_t> g_nextLazyComputeJobId{1u};
std::atomic<uint64_t> g_computeQueued{0u};
std::atomic<uint64_t> g_computeOutstanding{0u};
std::atomic<uint64_t> g_computeReady{0u};
std::atomic<uint64_t> g_computeFailed{0u};
std::atomic<uint64_t> g_computeCancelled{0u};
std::atomic<uint64_t> g_computePrefetched{0u};
std::atomic<uint64_t> g_computeAdopted{0u};

struct PipelineNameHash {
    using is_transparent = void;
    size_t operator()(std::wstring_view name) const noexcept
    {
        return std::hash<std::wstring_view>{}(name);
    }
};

enum class SlowThrottleOverride : uint8_t {
    Auto = 0u,
    ForceOff = 1u,
    ForceOn = 2u,
};

SlowThrottleOverride ReadSlowThrottleOverride() noexcept
{
    auto read = []() noexcept -> SlowThrottleOverride {
        wchar_t buf[16]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_SLOW_PSO_THROTTLE", buf, static_cast<DWORD>(std::size(buf)));
        if (len == 1u && buf[0] == L'0') {
            return SlowThrottleOverride::ForceOff;
        }
        if (len == 1u && buf[0] == L'1') {
            return SlowThrottleOverride::ForceOn;
        }
        return SlowThrottleOverride::Auto;
    };
    if (IsTestProcess()) {
        return read();
    }
    static const SlowThrottleOverride cached = read();
    return cached;
}

bool QueryHostMemoryLimited() noexcept
{
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (!GlobalMemoryStatusEx(&memory)) {
        return false;
    }
    constexpr uint64_t kLimitedRamBytes = 16ull * 1024ull * 1024ull * 1024ull;
    return memory.ullTotalPhys <= kLimitedRamBytes;
}

struct WorkerAllocation {
    unsigned coldWorkers = 2u;
    unsigned screenWorkers = 0u;
    unsigned cacheLoadWorkers = 0u;
    bool limitedHostRam = false;
};

WorkerAllocation ComputeWorkerAllocation(
    unsigned explicitCount,
    const std::shared_ptr<TranslatedPipelineLibrary>& library) noexcept
{
    WorkerAllocation alloc{};
    alloc.limitedHostRam = QueryHostMemoryLimited();
    const unsigned hw = (std::max)(std::thread::hardware_concurrency(), 2u);
    const bool warmLib = library && SUCCEEDED(library->Status()) && library->IsWarmLibrary();

    if (explicitCount > 0u) {
        alloc.coldWorkers = (std::clamp)(explicitCount, 1u, 64u);
        alloc.screenWorkers = 0u;
        alloc.cacheLoadWorkers = (alloc.coldWorkers >= 2u)
            ? (std::clamp)(alloc.coldWorkers / 2u, 1u, 8u)
            : 0u;
        return alloc;
    }

    unsigned envWorkers = 0u;
    {
        wchar_t envBuf[16]{};
        const DWORD envLen = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_ASYNC_PSO_WORKERS", envBuf, static_cast<DWORD>(std::size(envBuf)));
        if (envLen > 0u && envLen < std::size(envBuf)) {
            wchar_t* endPtr = nullptr;
            const unsigned long parsed = std::wcstoul(envBuf, &endPtr, 10);
            if (endPtr && *endPtr == L'\0' && parsed > 0ul) {
                envWorkers = static_cast<unsigned>((std::clamp)(parsed, 1ul, 64ul));
            }
        }
    }

    // Dynamic worker allocation based on logical cores, RAM class, and task type
    // (modeled on VIctory-NVIDIA pipeline/make.rs::worker_count_for + SCREEN_WORKERS).
    if (envWorkers > 0u) {
        alloc.coldWorkers = envWorkers;
    } else if (alloc.limitedHostRam) {
        alloc.coldWorkers = (std::clamp)((hw * 3u) / 4u, 2u, 8u);
    } else {
        alloc.coldWorkers = (std::clamp)((hw * 3u) / 4u, 2u, 24u);
    }

    alloc.screenWorkers = (hw > 4u) ? 2u : 1u;
    if (warmLib) {
        alloc.cacheLoadWorkers = alloc.limitedHostRam
            ? (std::clamp)(hw / 3u, 2u, 6u)
            : (std::clamp)(hw / 2u, 2u, 12u);
    } else {
        alloc.cacheLoadWorkers = (std::clamp)(hw / 4u, 2u, 6u);
    }
    return alloc;
}

bool BoostingEnabled() noexcept
{
    if (IsTestProcess()) {
        return pso_internal::ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_PSO_WORKER_BOOST");
    }
    static const bool enabled =
        pso_internal::ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_PSO_WORKER_BOOST");
    return enabled;
}

bool EarlyComputePrefetchEnabled() noexcept
{
    if (IsTestProcess()) {
        return pso_internal::ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_PREFETCH_COMPUTE");
    }
    static const bool enabled =
        pso_internal::ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_PREFETCH_COMPUTE");
    return enabled;
}

bool SetThreadPriorityById(DWORD threadId, int priority) noexcept
{
    if (threadId == 0u || threadId == GetCurrentThreadId()) {
        return false;
    }
    HANDLE h = OpenThread(THREAD_SET_LIMITED_INFORMATION, FALSE, threadId);
    if (!h) {
        return false;
    }
    const BOOL ok = SetThreadPriority(h, priority);
    CloseHandle(h);
    return ok != FALSE;
}

int BasePriorityForJob(bool isScreenWorker, bool isPhase1, PsoCompilePriority priority) noexcept
{
    if (isScreenWorker) {
        return THREAD_PRIORITY_BELOW_NORMAL;
    }
    if (isPhase1) {
        return (priority == PsoCompilePriority::BackgroundPrewarm)
            ? THREAD_PRIORITY_BELOW_NORMAL
            : THREAD_PRIORITY_NORMAL;
    }
    return (priority == PsoCompilePriority::BackgroundPrewarm)
        ? THREAD_PRIORITY_LOWEST
        : THREAD_PRIORITY_BELOW_NORMAL;
}

} // namespace

// ---------------------------------------------------------------------------
// AsyncPsoCompiler
// ---------------------------------------------------------------------------

struct AsyncPsoCompiler::Impl {
    struct Job;
    using Queue = std::list<std::shared_ptr<Job>>;

    enum class WorkerRole : uint8_t {
        CacheLoad = 0u,
        ColdCompile = 1u,
        ScreenCritical = 2u,
    };

    enum class QueueId : uint8_t {
        None = 0u,
        // Phase 1: Cache-Load / Prepare queues (never throttled by memory or slow limits).
        CacheBackground = 1u,
        CacheNormal = 2u,
        CacheNormalWait = 3u,
        CacheHigh = 4u,
        CacheHighWait = 5u,
        // Phase 2: Real Cold-Compile queues (subject to memory pressure & cold slow caps).
        ColdBackgroundSlow = 6u,
        ColdBackground = 7u,
        ColdNormal = 8u,
        ColdNormalWait = 9u,
        ColdHigh = 10u,
        ColdHighWait = 11u,
    };

    struct Job {
        std::wstring key;
        PrepareAndLoadFn prepareAndLoad;
        CompileFn compile;
        std::vector<CompletionFn> completions;
        Queue::iterator position;
        QueueId queueId = QueueId::None;
        bool inPhase1 = false;
        bool isScreenPass = false;
        bool heavyOrSlow = false;
        PsoCompilePriority priority = PsoCompilePriority::Normal;
        uint32_t activeWaiters = 0u;
        Clock::time_point enqueuedAt{};
        std::atomic<DWORD> executingThreadId{0u};
        std::atomic<int> executingBasePriority{THREAD_PRIORITY_BELOW_NORMAL};
        std::mutex doneMutex;
        std::condition_variable doneCv;
        bool finished = false;
        HRESULT resultHr = E_FAIL;
        Pipeline resultPso;
    };

    static constexpr uint64_t kStoppingBit = uint64_t{1} << 63u;
    static constexpr uint64_t kCountMask = kStoppingBit - 1ull;

    std::shared_ptr<TranslatedPipelineLibrary> library;
    WorkerAllocation alloc{};
    std::mutex mutex;
    std::condition_variable workChanged;
    std::condition_variable lifecycleChanged;

    // Phase 1 queues (Cache-Load / Prepare).
    Queue cacheHighWaitQueue;
    Queue cacheHighQueue;
    Queue cacheNormalWaitQueue;
    Queue cacheNormalQueue;
    Queue cacheBackgroundQueue;

    // Phase 2 queues (Real Cold Compile).
    Queue coldHighWaitQueue;
    Queue coldHighQueue;
    Queue coldNormalWaitQueue;
    Queue coldNormalQueue;
    Queue coldBackgroundQueue;
    Queue coldBackgroundSlowQueue;

    size_t activeColdWorkers = 0u;
    size_t activeColdHeavyWorkers = 0u;
    size_t activeColdBackgroundWorkers = 0u;
    size_t maxColdHeavyBackground = 1u;
    size_t maxColdHeavyForeground = 1u;

    Clock::time_point nextMemoryPoll = Clock::time_point::min();
    bool commitPressure = false;
    bool moderateMemoryPressure = false;
    bool allowCriticalDuringCommitPressure = true;

    std::unordered_map<std::wstring, std::shared_ptr<Job>, PipelineNameHash, std::equal_to<>> jobs;
    std::vector<std::thread> workers;
    std::thread saver;
    bool stopping = false;
    std::atomic<uint64_t> submissionState{0ull};
    std::atomic<uint64_t> priorityBoostCount{0ull};
    std::atomic<uint64_t> memoryDeferRetryCount{0ull};
    std::once_flag stopOnce;
    HRESULT shutdownResult = S_FALSE;

    Impl(std::shared_ptr<TranslatedPipelineLibrary> cache, unsigned workerCount)
        : library(std::move(cache)),
          alloc(ComputeWorkerAllocation(workerCount, library))
    {
        maxColdHeavyBackground = (std::max)(size_t{1u}, static_cast<size_t>(alloc.coldWorkers / 4u));
        maxColdHeavyForeground = (std::max)(size_t{1u}, static_cast<size_t>(alloc.coldWorkers / 2u));

        const size_t totalThreads =
            static_cast<size_t>(alloc.cacheLoadWorkers) +
            static_cast<size_t>(alloc.coldWorkers) +
            static_cast<size_t>(alloc.screenWorkers);
        workers.reserve(totalThreads);
        try {
            for (unsigned i = 0u; i < alloc.cacheLoadWorkers; ++i) {
                workers.emplace_back([this] { RunWorker(WorkerRole::CacheLoad); });
            }
            for (unsigned i = 0u; i < alloc.screenWorkers; ++i) {
                workers.emplace_back([this] { RunWorker(WorkerRole::ScreenCritical); });
            }
            for (unsigned i = 0u; i < alloc.coldWorkers; ++i) {
                workers.emplace_back([this] { RunWorker(WorkerRole::ColdCompile); });
            }
            if (library && SUCCEEDED(library->Status())) {
                saver = std::thread([this] { RunSaver(); });
            }
        } catch (...) {
            Shutdown();
            throw;
        }
    }

    bool TryEnterSubmission() noexcept
    {
        uint64_t cur = submissionState.load(std::memory_order_acquire);
        for (;;) {
            if ((cur & kStoppingBit) != 0ull) {
                return false;
            }
            if (submissionState.compare_exchange_weak(
                    cur, cur + 1ull, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return true;
            }
        }
    }

    struct SubmissionGuard {
        Impl& owner;
        ~SubmissionGuard()
        {
            const uint64_t prev = owner.submissionState.fetch_sub(1ull, std::memory_order_acq_rel);
            if ((prev & kStoppingBit) != 0ull && (prev & kCountMask) == 1ull) {
                const std::lock_guard lock(owner.mutex);
                owner.lifecycleChanged.notify_all();
            }
        }
    };

    static void Complete(const CompletionFn& callback, HRESULT hr, Pipeline pso) noexcept
    {
        if (callback) {
            try {
                callback(hr, std::move(pso));
            } catch (...) {
            }
        }
    }

    [[nodiscard]] bool ShouldThrottleSlowLocked() const noexcept
    {
        switch (ReadSlowThrottleOverride()) {
        case SlowThrottleOverride::ForceOff:
            return false;
        case SlowThrottleOverride::ForceOn:
            return true;
        case SlowThrottleOverride::Auto:
        default:
            // Warm cache serving lifts historical slow PSO throttling
            // (VIctory-NVIDIA pipeline/make.rs::serving()).
            return !(library && library->IsWarmCacheServing());
        }
    }

    void RefreshMemoryPressureLocked(Clock::time_point now) noexcept
    {
        if (now < nextMemoryPoll) {
            return;
        }
        nextMemoryPoll = now + kCommitPressurePoll;
        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof(memory);
        if (!GlobalMemoryStatusEx(&memory)) {
            return;
        }
        constexpr uint64_t MiB = 1024ull * 1024ull;
        const uint64_t critReserve = (std::clamp)(
            uint64_t{memory.ullTotalPageFile} / 20u, 512u * MiB, 2048u * MiB);
        commitPressure = memory.ullAvailPageFile < (commitPressure ? critReserve * 2u : critReserve);
        allowCriticalDuringCommitPressure = memory.ullAvailPageFile >= (512u * MiB);

        const uint64_t modCommit = 4096u * MiB;
        const uint64_t modPhys = 2560u * MiB;
        moderateMemoryPressure =
            memory.ullAvailPageFile < (moderateMemoryPressure ? (modCommit + 1024u * MiB) : modCommit) ||
            memory.ullAvailPhys < (moderateMemoryPressure ? (modPhys + 512u * MiB) : modPhys);
    }

    Queue& QueueForId(QueueId id) noexcept
    {
        switch (id) {
        case QueueId::CacheHighWait:     return cacheHighWaitQueue;
        case QueueId::CacheHigh:         return cacheHighQueue;
        case QueueId::CacheNormalWait:   return cacheNormalWaitQueue;
        case QueueId::CacheNormal:       return cacheNormalQueue;
        case QueueId::CacheBackground:   return cacheBackgroundQueue;
        case QueueId::ColdHighWait:      return coldHighWaitQueue;
        case QueueId::ColdHigh:          return coldHighQueue;
        case QueueId::ColdNormalWait:    return coldNormalWaitQueue;
        case QueueId::ColdNormal:        return coldNormalQueue;
        case QueueId::ColdBackgroundSlow:return coldBackgroundSlowQueue;
        case QueueId::ColdBackground:
        default:                         return coldBackgroundQueue;
        }
    }

    [[nodiscard]] QueueId TargetQueueIdForJobLocked(const Job& job) const noexcept
    {
        if (job.inPhase1) {
            if (job.priority == PsoCompilePriority::High || job.isScreenPass) {
                return job.activeWaiters > 0u ? QueueId::CacheHighWait : QueueId::CacheHigh;
            }
            if (job.priority == PsoCompilePriority::Normal) {
                return job.activeWaiters > 0u ? QueueId::CacheNormalWait : QueueId::CacheNormal;
            }
            return QueueId::CacheBackground;
        }
        if (job.priority == PsoCompilePriority::High || job.isScreenPass) {
            return job.activeWaiters > 0u ? QueueId::ColdHighWait : QueueId::ColdHigh;
        }
        if (job.priority == PsoCompilePriority::Normal) {
            return job.activeWaiters > 0u ? QueueId::ColdNormalWait : QueueId::ColdNormal;
        }
        if (job.heavyOrSlow && ShouldThrottleSlowLocked()) {
            return QueueId::ColdBackgroundSlow;
        }
        return QueueId::ColdBackground;
    }

    void EnqueueJobLocked(const std::shared_ptr<Job>& job, QueueId targetId, bool toFront)
    {
        auto& q = QueueForId(targetId);
        if (toFront) {
            q.push_front(job);
            job->position = q.begin();
        } else {
            q.push_back(job);
            job->position = std::prev(q.end());
        }
        job->queueId = targetId;
        job->enqueuedAt = Clock::now();
    }

    bool MoveQueuedJobLocked(Job& job, QueueId targetId, bool toFront) noexcept
    {
        if (job.queueId == QueueId::None || job.queueId == targetId) {
            return false;
        }
        auto& from = QueueForId(job.queueId);
        auto& to = QueueForId(targetId);
        auto it = job.position;
        if (toFront) {
            to.splice(to.begin(), from, it);
        } else {
            to.splice(to.end(), from, it);
        }
        job.queueId = targetId;
        return true;
    }

    void BoostJobWorkerIfRunning(const Job& job, bool up) noexcept
    {
        if (!BoostingEnabled()) {
            return;
        }
        const DWORD tid = job.executingThreadId.load(std::memory_order_acquire);
        if (tid == 0u) {
            return;
        }
        const int targetPrio = up
            ? THREAD_PRIORITY_NORMAL
            : job.executingBasePriority.load(std::memory_order_relaxed);
        if (SetThreadPriorityById(tid, targetPrio) && up) {
            priorityBoostCount.fetch_add(1ull, std::memory_order_relaxed);
        }
    }

    [[nodiscard]] bool HasHighCacheWorkLocked() const noexcept
    {
        return !cacheHighWaitQueue.empty() || !cacheHighQueue.empty();
    }

    [[nodiscard]] bool HasAnyCacheWorkLocked() const noexcept
    {
        return HasHighCacheWorkLocked() || !cacheNormalWaitQueue.empty() ||
               !cacheNormalQueue.empty() || !cacheBackgroundQueue.empty();
    }

    [[nodiscard]] bool HasHighColdWorkLocked() const noexcept
    {
        return !coldHighWaitQueue.empty() || !coldHighQueue.empty();
    }

    [[nodiscard]] bool HasNormalColdWorkLocked() const noexcept
    {
        return !coldNormalWaitQueue.empty() || !coldNormalQueue.empty();
    }

    [[nodiscard]] bool HasBgColdWorkLocked() const noexcept
    {
        return !coldBackgroundQueue.empty() || !coldBackgroundSlowQueue.empty();
    }

    [[nodiscard]] static Queue::iterator FindEligibleColdLocked(Queue& q, bool allowHeavy) noexcept
    {
        if (q.empty()) {
            return q.end();
        }
        if (allowHeavy) {
            return q.begin();
        }
        for (auto it = q.begin(); it != q.end(); ++it) {
            if (!(*it)->heavyOrSlow) {
                return it;
            }
        }
        return q.end();
    }

    [[nodiscard]] bool CanStartHeavyColdLocked(bool isForeground) const noexcept
    {
        if (!ShouldThrottleSlowLocked() || alloc.coldWorkers <= 1u) {
            return true;
        }
        if (isForeground) {
            const size_t cap = commitPressure ? 1u : maxColdHeavyForeground;
            return activeColdHeavyWorkers < cap;
        }
        return activeColdHeavyWorkers < maxColdHeavyBackground;
    }

    [[nodiscard]] size_t EffectiveColdConcurrencyCapLocked() const noexcept
    {
        if (commitPressure) {
            return allowCriticalDuringCommitPressure ? size_t{1u} : size_t{0u};
        }
        if (moderateMemoryPressure && alloc.coldWorkers > 2u) {
            return (std::max)(size_t{2u}, static_cast<size_t>(alloc.coldWorkers / 2u));
        }
        return static_cast<size_t>(alloc.coldWorkers);
    }

    std::shared_ptr<Job> TryPopForRoleLocked(
        WorkerRole role,
        bool& outIsPhase1,
        bool& outCountedCold,
        bool& outCountedColdBg,
        bool& outCountedHeavy,
        bool& outBlockedByMemory) noexcept
    {
        outIsPhase1 = false;
        outCountedCold = false;
        outCountedColdBg = false;
        outCountedHeavy = false;
        outBlockedByMemory = false;

        auto popFront = [](Queue& q) noexcept -> std::shared_ptr<Job> {
            if (q.empty()) {
                return nullptr;
            }
            auto j = std::move(q.front());
            q.pop_front();
            j->queueId = QueueId::None;
            return j;
        };

        // 1. Dedicated Cache-Load / Prepare workers: NEVER blocked by memory
        //    pressure or slow-compile throttling!
        if (role == WorkerRole::CacheLoad) {
            std::shared_ptr<Job> j = popFront(cacheHighWaitQueue);
            if (!j) j = popFront(cacheHighQueue);
            if (!j) j = popFront(cacheNormalWaitQueue);
            if (!j) j = popFront(cacheNormalQueue);
            if (!j && !stopping) j = popFront(cacheBackgroundQueue);
            if (j) {
                outIsPhase1 = true;
            }
            return j;
        }

        // 2. Dedicated Screen-Pass / Critical-Demand workers: HighWait/High in
        //    both Phase 1 (cache) and Phase 2 (cold), never blocked by slow caps.
        if (role == WorkerRole::ScreenCritical) {
            if (auto j = popFront(cacheHighWaitQueue)) { outIsPhase1 = true; return j; }
            if (auto j = popFront(cacheHighQueue))     { outIsPhase1 = true; return j; }
            if (HasHighColdWorkLocked()) {
                if (commitPressure && (!allowCriticalDuringCommitPressure || activeColdWorkers >= 1u)) {
                    outBlockedByMemory = true;
                    return nullptr;
                }
                std::shared_ptr<Job> j = popFront(coldHighWaitQueue);
                if (!j) j = popFront(coldHighQueue);
                if (j) {
                    ++activeColdWorkers;
                    outCountedCold = true;
                    if (j->heavyOrSlow) {
                        ++activeColdHeavyWorkers;
                        outCountedHeavy = true;
                    }
                    return j;
                }
            }
            return nullptr;
        }

        // 3. General Cold-Compile workers.
        //    In single-worker mode (cacheLoadWorkers == 0), also service Phase 1 first.
        if (alloc.cacheLoadWorkers == 0u) {
            if (auto j = popFront(cacheHighWaitQueue))     { outIsPhase1 = true; return j; }
            if (auto j = popFront(cacheHighQueue))         { outIsPhase1 = true; return j; }
            if (auto j = popFront(cacheNormalWaitQueue))   { outIsPhase1 = true; return j; }
            if (auto j = popFront(cacheNormalQueue))       { outIsPhase1 = true; return j; }
            if (!stopping) {
                if (auto j = popFront(cacheBackgroundQueue)) { outIsPhase1 = true; return j; }
            }
        }

        const size_t coldCap = EffectiveColdConcurrencyCapLocked();
        const bool anyColdWork = HasHighColdWorkLocked() || HasNormalColdWorkLocked() ||
                                 (!stopping && HasBgColdWorkLocked());
        if (!anyColdWork) {
            return nullptr;
        }
        if (activeColdWorkers >= coldCap) {
            if (commitPressure || moderateMemoryPressure) {
                outBlockedByMemory = true;
            }
            return nullptr;
        }

        const bool allowHeavyFg = CanStartHeavyColdLocked(true);
        auto popCold = [&](Queue& q, bool allowHeavy) noexcept -> std::shared_ptr<Job> {
            auto it = FindEligibleColdLocked(q, allowHeavy);
            if (it == q.end()) {
                return nullptr;
            }
            auto j = std::move(*it);
            q.erase(it);
            j->queueId = QueueId::None;
            return j;
        };

        if (auto j = popCold(coldHighWaitQueue, allowHeavyFg)) {
            ++activeColdWorkers;
            outCountedCold = true;
            if (j->heavyOrSlow) { ++activeColdHeavyWorkers; outCountedHeavy = true; }
            return j;
        }
        if (auto j = popCold(coldHighQueue, allowHeavyFg)) {
            ++activeColdWorkers;
            outCountedCold = true;
            if (j->heavyOrSlow) { ++activeColdHeavyWorkers; outCountedHeavy = true; }
            return j;
        }
        if (!commitPressure) {
            if (auto j = popCold(coldNormalWaitQueue, allowHeavyFg)) {
                ++activeColdWorkers;
                outCountedCold = true;
                if (j->heavyOrSlow) { ++activeColdHeavyWorkers; outCountedHeavy = true; }
                return j;
            }
            if (auto j = popCold(coldNormalQueue, allowHeavyFg)) {
                ++activeColdWorkers;
                outCountedCold = true;
                if (j->heavyOrSlow) { ++activeColdHeavyWorkers; outCountedHeavy = true; }
                return j;
            }
        } else if (HasNormalColdWorkLocked()) {
            outBlockedByMemory = true;
            return nullptr;
        }

        // Background cold compiles pause cleanly under commitPressure.
        if (!stopping && HasBgColdWorkLocked()) {
            if (commitPressure) {
                outBlockedByMemory = true;
                return nullptr;
            }
            const bool foregroundBusy = HasHighColdWorkLocked() || HasNormalColdWorkLocked();
            const size_t bgCap = foregroundBusy
                ? (std::max)(size_t{1u}, coldCap / 4u)
                : coldCap;
            if (activeColdBackgroundWorkers < bgCap) {
                const bool allowHeavyBg = CanStartHeavyColdLocked(false);
                std::shared_ptr<Job> j = popCold(coldBackgroundQueue, allowHeavyBg);
                if (!j && allowHeavyBg) {
                    j = popCold(coldBackgroundSlowQueue, true);
                }
                if (j) {
                    ++activeColdWorkers;
                    ++activeColdBackgroundWorkers;
                    outCountedCold = true;
                    outCountedColdBg = true;
                    if (j->heavyOrSlow) { ++activeColdHeavyWorkers; outCountedHeavy = true; }
                    return j;
                }
            }
        }
        return nullptr;
    }

    HRESULT ExecuteColdCompile(const std::wstring& key, const CompileFn& compile, Pipeline& pso) noexcept
    {
        const auto start = Clock::now();
        HRESULT hr = E_FAIL;
        pso_internal::ActiveCompileOutcome outcome{};
        pso_internal::ActiveCompileOutcome* const prevOutcome = pso_internal::g_activeCompileOutcome;
        pso_internal::g_activeCompileOutcome = &outcome;
        struct OutcomeResetGuard {
            pso_internal::ActiveCompileOutcome* prev = nullptr;
            ~OutcomeResetGuard() { pso_internal::g_activeCompileOutcome = prev; }
        } outcomeGuard{prevOutcome};
        try {
            hr = compile(pso);
        } catch (const std::bad_alloc&) {
            hr = E_OUTOFMEMORY;
        } catch (...) {
            hr = E_FAIL;
        }
        if (SUCCEEDED(hr) && !pso) {
            hr = E_FAIL;
        }
        if (FAILED(hr)) {
            pso.Reset();
            if (hr == E_OUTOFMEMORY) {
                memoryDeferRetryCount.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        if (library && hr != E_ABORT && !outcome.resolvedFromCache) {
            library->RecordCompileMiss(pso_internal::ElapsedUs(start));
            if (pso && outcome.storedLibrary != library.get()) {
                (void)library->StorePipeline(key.c_str(), pso.Get());
            }
        }
        return hr;
    }

    void FinishJob(const std::shared_ptr<Job>& job, HRESULT hr, Pipeline pso) noexcept
    {
        std::vector<CompletionFn> pendingCompletions;
        {
            const std::lock_guard lock(mutex);
            jobs.erase(job->key);
            pendingCompletions.swap(job->completions);
        }
        for (const auto& completion : pendingCompletions) {
            Complete(completion, hr, pso);
        }
        {
            const std::lock_guard doneLock(job->doneMutex);
            job->resultHr = hr;
            job->resultPso = std::move(pso);
            job->finished = true;
        }
        job->doneCv.notify_all();
    }

    void RunWorker(WorkerRole role)
    {
        const DWORD selfTid = GetCurrentThreadId();
        for (;;) {
            std::shared_ptr<Job> job;
            bool isPhase1 = false;
            bool countedCold = false;
            bool countedColdBg = false;
            bool countedHeavy = false;
            uint64_t queueWaitUs = 0ull;
            {
                std::unique_lock lock(mutex);
                for (;;) {
                    const auto now = Clock::now();
                    if (role != WorkerRole::CacheLoad) {
                        RefreshMemoryPressureLocked(now);
                    }
                    bool blockedByMemory = false;
                    job = TryPopForRoleLocked(
                        role, isPhase1, countedCold, countedColdBg, countedHeavy, blockedByMemory);
                    if (job) {
                        if (job->enqueuedAt != Clock::time_point{}) {
                            queueWaitUs = pso_internal::ElapsedUs(job->enqueuedAt);
                        }
                        const int basePrio = BasePriorityForJob(
                            role == WorkerRole::ScreenCritical, isPhase1, job->priority);
                        job->executingBasePriority.store(basePrio, std::memory_order_relaxed);
                        job->executingThreadId.store(selfTid, std::memory_order_release);
                        break;
                    }
                    if (stopping) {
                        // Drain remaining foreground work before exiting.
                        const bool pendingForRole =
                            (role == WorkerRole::CacheLoad && (HasHighCacheWorkLocked() || !cacheNormalWaitQueue.empty() || !cacheNormalQueue.empty())) ||
                            (role == WorkerRole::ScreenCritical && (HasHighCacheWorkLocked() || HasHighColdWorkLocked())) ||
                            (role == WorkerRole::ColdCompile && (HasHighColdWorkLocked() || HasNormalColdWorkLocked() ||
                                (alloc.cacheLoadWorkers == 0u && (HasHighCacheWorkLocked() || !cacheNormalWaitQueue.empty() || !cacheNormalQueue.empty()))));
                        if (!pendingForRole) {
                            return;
                        }
                    }
                    if (blockedByMemory) {
                        const auto throttleBegin = Clock::now();
                        workChanged.wait_until(lock, nextMemoryPoll);
                        const uint64_t throttleUs = pso_internal::ElapsedUs(throttleBegin);
                        if (library && throttleUs > 0ull) {
                            library->RecordMemoryThrottleUs(throttleUs);
                        }
                    } else {
                        workChanged.wait(lock);
                    }
                }
            }

            if (library && queueWaitUs > 0ull) {
                library->RecordQueueWaitUs(queueWaitUs);
            }

            const int basePrio = job->executingBasePriority.load(std::memory_order_relaxed);
            const bool hasActiveWaiter = [&]() {
                const std::lock_guard lock(mutex);
                return job->activeWaiters > 0u;
            }();
            SetThreadPriority(GetCurrentThread(),
                              hasActiveWaiter ? THREAD_PRIORITY_NORMAL : basePrio);

            if (isPhase1) {
                Pipeline pso;
                CompileFn coldCompile;
                HRESULT phase1Hr = E_FAIL;
                try {
                    phase1Hr = job->prepareAndLoad(library.get(), pso, coldCompile);
                } catch (const std::bad_alloc&) {
                    phase1Hr = E_OUTOFMEMORY;
                } catch (...) {
                    phase1Hr = E_FAIL;
                }
                job->executingThreadId.store(0u, std::memory_order_release);
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

                if (phase1Hr == S_FALSE && coldCompile) {
                    // Genuine cache miss: transition seamlessly into Phase 2 Cold-Compile lane.
                    bool transitionCancelled = false;
                    {
                        const std::lock_guard lock(mutex);
                        job->prepareAndLoad = nullptr;
                        job->compile = std::move(coldCompile);
                        job->inPhase1 = false;
                        if (stopping && job->priority == PsoCompilePriority::BackgroundPrewarm) {
                            transitionCancelled = true;
                        } else {
                            const QueueId nextQ = TargetQueueIdForJobLocked(*job);
                            EnqueueJobLocked(job, nextQ, /*toFront=*/false);
                        }
                    }
                    if (transitionCancelled) {
                        FinishJob(job, HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS), nullptr);
                    } else {
                        workChanged.notify_all();
                    }
                } else {
                    if (SUCCEEDED(phase1Hr) && !pso) {
                        phase1Hr = E_FAIL;
                    }
                    if (FAILED(phase1Hr)) {
                        pso.Reset();
                    }
                    FinishJob(job, phase1Hr, std::move(pso));
                    workChanged.notify_one();
                }
                continue;
            }

            // Phase 2: Real Cold Compile execution.
            Pipeline pso;
            const HRESULT hr = ExecuteColdCompile(job->key, job->compile, pso);
            job->executingThreadId.store(0u, std::memory_order_release);
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            {
                const std::lock_guard lock(mutex);
                if (countedCold && activeColdWorkers > 0u) --activeColdWorkers;
                if (countedColdBg && activeColdBackgroundWorkers > 0u) --activeColdBackgroundWorkers;
                if (countedHeavy && activeColdHeavyWorkers > 0u) --activeColdHeavyWorkers;
            }
            FinishJob(job, hr, std::move(pso));
            workChanged.notify_all();
        }
    }

    void RunSaver()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        constexpr auto kBusyDeferInterval = std::chrono::seconds(5);
        constexpr auto kMaxBusyDeferral = std::chrono::seconds(20);
        auto nextLibrarySave = Clock::now() + kSaveInterval;
        auto deferStart = Clock::time_point::min();
        std::unique_lock lock(mutex);
        while (!lifecycleChanged.wait_for(lock, std::chrono::seconds(2), [&] { return stopping; })) {
            const auto now = Clock::now();
            bool saveLibrary = now >= nextLibrarySave;
            const bool fgBusy = HasHighCacheWorkLocked() || HasHighColdWorkLocked() ||
                                HasNormalColdWorkLocked();
            if (saveLibrary && fgBusy &&
                (deferStart == Clock::time_point::min() || now - deferStart < kMaxBusyDeferral)) {
                if (deferStart == Clock::time_point::min()) deferStart = now;
                nextLibrarySave = now + kBusyDeferInterval;
                saveLibrary = false;
            }
            if (saveLibrary) {
                deferStart = Clock::time_point::min();
                nextLibrarySave = now + kSaveInterval;
            }
            lock.unlock();
            library->SaveUsageHistory();
            if (saveLibrary) {
                (void)library->SaveIfDirty();
            }
            lock.lock();
        }
    }

    HRESULT WaitOnJobBounded(
        const std::shared_ptr<Job>& waitJob,
        bool isHighPriority,
        uint32_t waitTimeoutMs,
        HRESULT& outHr,
        Pipeline& outPso) noexcept
    {
        // Boost executing worker to NORMAL priority while a recording thread waits.
        BoostJobWorkerIfRunning(*waitJob, true);
        struct WaiterCleanupGuard {
            Impl& owner;
            const std::shared_ptr<Job>& job;
            bool finished = false;
            ~WaiterCleanupGuard()
            {
                bool shouldLower = false;
                {
                    const std::lock_guard lock(owner.mutex);
                    if (job->activeWaiters > 0u) {
                        --job->activeWaiters;
                    }
                    if (job->activeWaiters == 0u) {
                        shouldLower = !finished;
                        if (!finished && job->queueId != QueueId::None) {
                            const QueueId demoted = owner.TargetQueueIdForJobLocked(*job);
                            (void)owner.MoveQueuedJobLocked(*job, demoted, /*toFront=*/true);
                        }
                    }
                }
                if (shouldLower) {
                    owner.BoostJobWorkerIfRunning(*job, false);
                }
            }
        } cleanup{*this, waitJob, false};

        const bool useSharedBudget = (ConfiguredFramePsoWaitBudgetMs() > 0u);
        const auto bucket = isHighPriority
            ? pso_internal::PsoBudgetBucket::ScreenPassGraphics
            : pso_internal::PsoBudgetBucket::NormalGraphics;
        const uint64_t totalRequestedUs = static_cast<uint64_t>(waitTimeoutMs) * 1000ull;
        const uint64_t kWaitSliceUs = isHighPriority ? 50000ull : 25000ull;
        const auto waitBegin = Clock::now();
        bool finished = false;
        while (!finished) {
            const uint64_t totalWaitedUs = pso_internal::ElapsedUs(waitBegin);
            if (totalWaitedUs >= totalRequestedUs) {
                break;
            }
            const uint64_t wantUs = (std::min)(kWaitSliceUs, totalRequestedUs - totalWaitedUs);
            if (useSharedBudget) {
                pso_internal::ScopedBucketWaitSlice slice(bucket, wantUs);
                if (slice.grantedUs == 0ull) {
                    break;
                }
                std::unique_lock doneLock(waitJob->doneMutex);
                finished = waitJob->doneCv.wait_for(
                    doneLock, std::chrono::microseconds(slice.grantedUs),
                    [&] { return waitJob->finished; });
                if (finished) {
                    outHr = waitJob->resultHr;
                    outPso = waitJob->resultPso;
                }
            } else {
                const uint64_t heldRoom = pso_internal::RemainingHeldFrameRoomUs();
                if (heldRoom == 0ull) {
                    break;
                }
                const uint64_t sliceUs = (std::min)(wantUs, heldRoom);
                std::unique_lock doneLock(waitJob->doneMutex);
                finished = waitJob->doneCv.wait_for(
                    doneLock, std::chrono::microseconds(sliceUs),
                    [&] { return waitJob->finished; });
                if (finished) {
                    outHr = waitJob->resultHr;
                    outPso = waitJob->resultPso;
                }
            }
        }
        if (!finished) {
            const std::lock_guard doneLock(waitJob->doneMutex);
            finished = waitJob->finished;
            if (finished) {
                outHr = waitJob->resultHr;
                outPso = waitJob->resultPso;
            }
        }
        cleanup.finished = finished;
        return finished ? S_OK : S_FALSE;
    }

    HRESULT SubmitTwoPhaseInternal(
        std::wstring key,
        PrepareAndLoadFn prepareAndLoad,
        CompletionFn completion,
        PsoCompilePriority priority,
        bool isScreenPass,
        bool isHeavyOrSlow,
        uint32_t waitTimeoutMs)
    {
        if (key.empty() || key.find(L'\0') != std::wstring::npos || !prepareAndLoad) {
            return E_INVALIDARG;
        }
        if (!TryEnterSubmission()) {
            return HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS);
        }
        const SubmissionGuard guard{*this};
        const bool wantWait = (waitTimeoutMs > 0u && priority != PsoCompilePriority::BackgroundPrewarm);
        const bool isHigh = (priority == PsoCompilePriority::High) || isScreenPass;

        struct OnceCompletion {
            std::once_flag once;
            CompletionFn fn;
            explicit OnceCompletion(CompletionFn f) : fn(std::move(f)) {}
            void Invoke(HRESULT hr, Pipeline built) noexcept
            {
                std::call_once(once, [&] {
                    if (fn) {
                        Complete(fn, hr, std::move(built));
                        fn = nullptr;
                    }
                });
            }
        };
        std::shared_ptr<OnceCompletion> once = wantWait
            ? std::make_shared<OnceCompletion>(std::move(completion))
            : nullptr;

        std::shared_ptr<Job> job;
        bool notifyAll = false;
        {
            const std::lock_guard lock(mutex);
            if (stopping) {
                return HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS);
            }
            const auto existing = jobs.find(key);
            if (existing != jobs.end()) {
                if (library) {
                    library->RecordInFlightCoalesced();
                }
                job = existing->second;
                if (once) {
                    job->completions.push_back(
                        [once](HRESULT hr, Pipeline built) { once->Invoke(hr, std::move(built)); });
                } else if (completion) {
                    job->completions.push_back(std::move(completion));
                }
                if (priority > job->priority) {
                    job->priority = priority;
                }
                if (isScreenPass) {
                    job->isScreenPass = true;
                }
                if (wantWait) {
                    ++job->activeWaiters;
                }
                if (job->queueId != QueueId::None) {
                    const QueueId desired = TargetQueueIdForJobLocked(*job);
                    if (static_cast<uint8_t>(desired) > static_cast<uint8_t>(job->queueId)) {
                        notifyAll = MoveQueuedJobLocked(*job, desired, isHigh);
                    }
                }
            } else {
                job = std::make_shared<Job>();
                job->key = std::move(key);
                job->prepareAndLoad = std::move(prepareAndLoad);
                job->inPhase1 = true;
                job->priority = priority;
                job->isScreenPass = isScreenPass;
                job->heavyOrSlow = isHeavyOrSlow;
                job->activeWaiters = wantWait ? 1u : 0u;
                if (once) {
                    job->completions.push_back(
                        [once](HRESULT hr, Pipeline built) { once->Invoke(hr, std::move(built)); });
                } else if (completion) {
                    job->completions.push_back(std::move(completion));
                }
                const auto entry = jobs.emplace(job->key, job).first;
                try {
                    const QueueId qId = TargetQueueIdForJobLocked(*job);
                    EnqueueJobLocked(job, qId, /*toFront=*/false);
                } catch (...) {
                    jobs.erase(entry);
                    throw;
                }
                notifyAll = true;
            }
        }
        if (notifyAll) {
            workChanged.notify_all();
        }
        if (wantWait) {
            HRESULT waitHr = E_FAIL;
            Pipeline waitPso;
            const HRESULT wr = WaitOnJobBounded(job, isHigh, waitTimeoutMs, waitHr, waitPso);
            if (wr == S_OK) {
                once->Invoke(waitHr, std::move(waitPso));
                return S_OK;
            }
        }
        return S_FALSE;
    }

    HRESULT SubmitInternal(
        std::wstring key,
        const LoadFn& load,
        CompileFn compile,
        CompletionFn completion,
        bool sync,
        PsoCompilePriority priority,
        uint32_t waitTimeoutMs,
        bool deferBehindSmall = false)
    {
        if (key.empty() || key.find(L'\0') != std::wstring::npos || !compile) {
            return E_INVALIDARG;
        }
        if (!TryEnterSubmission()) {
            return HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS);
        }
        const SubmissionGuard guard{*this};
        Pipeline pso;
        if (library && SUCCEEDED(library->Status()) && load &&
            SUCCEEDED(load(*library, key.c_str(), pso)) && pso) {
            Complete(completion, S_OK, std::move(pso));
            return S_OK;
        }
        pso.Reset();

        if (sync) {
            std::shared_ptr<Job> waitJob;
            std::shared_ptr<Job> inlineJob;
            bool notifyPromoted = false;
            {
                const std::lock_guard lock(mutex);
                if (stopping) {
                    return HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS);
                }
                const auto existing = jobs.find(key);
                if (existing != jobs.end()) {
                    waitJob = existing->second;
                    waitJob->priority = PsoCompilePriority::High;
                    ++waitJob->activeWaiters;
                    if (waitJob->queueId != QueueId::None) {
                        const QueueId target = TargetQueueIdForJobLocked(*waitJob);
                        notifyPromoted = MoveQueuedJobLocked(*waitJob, target, /*toFront=*/true);
                    }
                } else {
                    inlineJob = std::make_shared<Job>();
                    inlineJob->key = std::move(key);
                    inlineJob->queueId = QueueId::None;
                    inlineJob->priority = PsoCompilePriority::High;
                    jobs.emplace(inlineJob->key, inlineJob);
                }
            }
            if (notifyPromoted) {
                workChanged.notify_all();
            }
            if (waitJob) {
                if (library) {
                    library->RecordInFlightCoalesced();
                }
                BoostJobWorkerIfRunning(*waitJob, true);
                HRESULT waitHr = E_FAIL;
                Pipeline waitPso;
                {
                    std::unique_lock doneLock(waitJob->doneMutex);
                    waitJob->doneCv.wait(doneLock, [&] { return waitJob->finished; });
                    waitHr = waitJob->resultHr;
                    waitPso = waitJob->resultPso;
                }
                Complete(completion, waitHr, std::move(waitPso));
                return S_OK;
            }
            const HRESULT hr = ExecuteColdCompile(inlineJob->key, compile, pso);
            FinishJob(inlineJob, hr, pso);
            Complete(completion, hr, std::move(pso));
            return S_OK;
        }

        const bool wantWait = (waitTimeoutMs > 0u && priority != PsoCompilePriority::BackgroundPrewarm);
        const bool isHigh = (priority == PsoCompilePriority::High);
        const bool isHeavy = pso_internal::g_submitHeavyCompute ||
                             (deferBehindSmall && pso_internal::g_backgroundSubmitLargeDeferred);

        struct OnceCompletion {
            std::once_flag once;
            CompletionFn fn;
            explicit OnceCompletion(CompletionFn f) : fn(std::move(f)) {}
            void Invoke(HRESULT hr, Pipeline built) noexcept
            {
                std::call_once(once, [&] {
                    if (fn) {
                        Complete(fn, hr, std::move(built));
                        fn = nullptr;
                    }
                });
            }
        };
        std::shared_ptr<OnceCompletion> once = wantWait
            ? std::make_shared<OnceCompletion>(std::move(completion))
            : nullptr;

        std::shared_ptr<Job> job;
        bool notifyAll = false;
        {
            const std::lock_guard lock(mutex);
            if (stopping) {
                return HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS);
            }
            const auto existing = jobs.find(key);
            if (existing != jobs.end()) {
                if (library) {
                    library->RecordInFlightCoalesced();
                }
                job = existing->second;
                if (once) {
                    job->completions.push_back(
                        [once](HRESULT hr, Pipeline built) { once->Invoke(hr, std::move(built)); });
                } else if (completion) {
                    job->completions.push_back(std::move(completion));
                }
                if (priority > job->priority) {
                    job->priority = priority;
                }
                if (isHigh) {
                    job->isScreenPass = true;
                }
                if (wantWait) {
                    ++job->activeWaiters;
                }
                if (job->queueId != QueueId::None) {
                    const QueueId desired = TargetQueueIdForJobLocked(*job);
                    if (static_cast<uint8_t>(desired) > static_cast<uint8_t>(job->queueId)) {
                        notifyAll = MoveQueuedJobLocked(*job, desired, isHigh);
                    }
                }
            } else {
                job = std::make_shared<Job>();
                job->key = std::move(key);
                job->compile = std::move(compile);
                job->inPhase1 = false;
                job->priority = priority;
                job->isScreenPass = isHigh;
                job->heavyOrSlow = isHeavy;
                job->activeWaiters = wantWait ? 1u : 0u;
                if (once) {
                    job->completions.push_back(
                        [once](HRESULT hr, Pipeline built) { once->Invoke(hr, std::move(built)); });
                } else if (completion) {
                    job->completions.push_back(std::move(completion));
                }
                const auto entry = jobs.emplace(job->key, job).first;
                try {
                    const QueueId qId = TargetQueueIdForJobLocked(*job);
                    EnqueueJobLocked(job, qId, /*toFront=*/false);
                } catch (...) {
                    jobs.erase(entry);
                    throw;
                }
                notifyAll = true;
            }
        }
        if (notifyAll) {
            workChanged.notify_all();
        }
        if (wantWait) {
            HRESULT waitHr = E_FAIL;
            Pipeline waitPso;
            const HRESULT wr = WaitOnJobBounded(job, isHigh, waitTimeoutMs, waitHr, waitPso);
            if (wr == S_OK) {
                once->Invoke(waitHr, std::move(waitPso));
                return S_OK;
            }
        }
        return S_FALSE;
    }

    bool PriorityPromoteAtLeast(const std::wstring& key, PsoCompilePriority minPriority) noexcept
    {
        std::shared_ptr<Job> runningJob;
        bool moved = false;
        {
            const std::lock_guard lock(mutex);
            const auto it = jobs.find(key);
            if (it == jobs.end() || !it->second) {
                return false;
            }
            auto& job = *it->second;
            if (minPriority > job.priority) {
                job.priority = minPriority;
            }
            if (minPriority == PsoCompilePriority::High) {
                job.isScreenPass = true;
            }
            if (job.queueId != QueueId::None) {
                const QueueId desired = TargetQueueIdForJobLocked(job);
                if (static_cast<uint8_t>(desired) > static_cast<uint8_t>(job.queueId)) {
                    moved = MoveQueuedJobLocked(job, desired, minPriority == PsoCompilePriority::High);
                }
            } else if (minPriority == PsoCompilePriority::High) {
                runningJob = it->second;
            }
        }
        if (moved) {
            workChanged.notify_all();
        }
        if (runningJob) {
            BoostJobWorkerIfRunning(*runningJob, true);
        }
        return moved || runningJob != nullptr;
    }

    void BoostExecutingWorker(const std::wstring& key, bool boostUp) noexcept
    {
        std::shared_ptr<Job> target;
        {
            const std::lock_guard lock(mutex);
            const auto it = jobs.find(key);
            if (it != jobs.end()) {
                target = it->second;
            }
        }
        if (target) {
            BoostJobWorkerIfRunning(*target, boostUp);
        }
    }

    PsoWorkerPoolTelemetry SnapshotTelemetry() noexcept
    {
        PsoWorkerPoolTelemetry t{};
        t.cacheLoadWorkers = alloc.cacheLoadWorkers;
        t.coldCompileWorkers = alloc.coldWorkers;
        t.screenWorkers = alloc.screenWorkers;
        t.limitedHostRam = alloc.limitedHostRam;
        t.priorityBoostCount = priorityBoostCount.load(std::memory_order_relaxed);
        t.memoryDeferRetryCount = memoryDeferRetryCount.load(std::memory_order_relaxed);
        {
            const std::lock_guard lock(mutex);
            t.cacheQueueDepth = static_cast<uint32_t>(
                cacheHighWaitQueue.size() + cacheHighQueue.size() +
                cacheNormalWaitQueue.size() + cacheNormalQueue.size() +
                cacheBackgroundQueue.size());
            t.coldQueueDepth = static_cast<uint32_t>(
                coldNormalWaitQueue.size() + coldNormalQueue.size() +
                coldBackgroundQueue.size() + coldBackgroundSlowQueue.size());
            t.screenQueueDepth = static_cast<uint32_t>(
                cacheHighWaitQueue.size() + cacheHighQueue.size() +
                coldHighWaitQueue.size() + coldHighQueue.size());
            t.commitPressure = commitPressure;
            t.moderateMemoryPressure = moderateMemoryPressure;
            t.slowThrottleActive = ShouldThrottleSlowLocked();
        }
        return t;
    }

    HRESULT Shutdown() noexcept
    {
        std::call_once(stopOnce, [&] {
            submissionState.fetch_or(kStoppingBit, std::memory_order_acq_rel);
            std::vector<std::shared_ptr<Job>> cancelledBg;
            {
                std::unique_lock lock(mutex);
                lifecycleChanged.wait(lock, [&] {
                    return (submissionState.load(std::memory_order_acquire) & kCountMask) == 0ull;
                });
                stopping = true;
                auto drainBg = [&](Queue& q) {
                    while (!q.empty()) {
                        auto j = std::move(q.front());
                        q.pop_front();
                        j->queueId = QueueId::None;
                        jobs.erase(j->key);
                        cancelledBg.push_back(std::move(j));
                    }
                };
                drainBg(cacheBackgroundQueue);
                drainBg(coldBackgroundQueue);
                drainBg(coldBackgroundSlowQueue);
            }
            workChanged.notify_all();
            lifecycleChanged.notify_all();

            for (auto& bg : cancelledBg) {
                std::vector<CompletionFn> comps;
                comps.swap(bg->completions);
                for (const auto& c : comps) {
                    Complete(c, HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS), nullptr);
                }
                {
                    const std::lock_guard doneLock(bg->doneMutex);
                    bg->resultHr = HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS);
                    bg->finished = true;
                }
                bg->doneCv.notify_all();
            }

            for (auto& worker : workers) {
                if (worker.joinable()) {
                    worker.join();
                }
            }
            workers.clear();
            if (saver.joinable()) {
                saver.join();
            }
            shutdownResult = library ? library->SaveIfDirty(true) : S_FALSE;
        });
        return shutdownResult;
    }
};

AsyncPsoCompiler::AsyncPsoCompiler(std::shared_ptr<TranslatedPipelineLibrary> library,
                                   unsigned workerCount)
    : impl_(std::make_unique<Impl>(std::move(library), workerCount))
{
}

AsyncPsoCompiler::~AsyncPsoCompiler()
{
    (void)Shutdown();
}

HRESULT AsyncPsoCompiler::Submit(std::wstring key, const LoadFn& load, CompileFn compile,
                                 CompletionFn completion, bool sync, bool highPriority,
                                 uint32_t waitTimeoutMs) noexcept
try
{
    const auto priority = highPriority ? PsoCompilePriority::High : PsoCompilePriority::Normal;
    return impl_->SubmitInternal(
        std::move(key), load, std::move(compile), std::move(completion), sync, priority, waitTimeoutMs);
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

HRESULT AsyncPsoCompiler::SubmitBackground(std::wstring key, const LoadFn& load, CompileFn compile,
                                           CompletionFn completion, bool deferBehindSmall) noexcept
try
{
    return impl_->SubmitInternal(
        std::move(key), load, std::move(compile), std::move(completion),
        /*sync=*/false, PsoCompilePriority::BackgroundPrewarm, 0u, deferBehindSmall);
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

HRESULT AsyncPsoCompiler::SubmitWithPriority(std::wstring key, const LoadFn& load, CompileFn compile,
                                             CompletionFn completion, PsoCompilePriority priority,
                                             uint32_t waitTimeoutMs) noexcept
try
{
    return impl_->SubmitInternal(
        std::move(key), load, std::move(compile), std::move(completion),
        /*sync=*/false, priority, waitTimeoutMs);
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

HRESULT AsyncPsoCompiler::SubmitTwoPhase(std::wstring key, PrepareAndLoadFn prepareAndLoad,
                                         CompletionFn completion, PsoCompilePriority priority,
                                         bool isScreenPass, bool isHeavyOrSlow,
                                         uint32_t waitTimeoutMs) noexcept
try
{
    return impl_->SubmitTwoPhaseInternal(
        std::move(key), std::move(prepareAndLoad), std::move(completion),
        priority, isScreenPass, isHeavyOrSlow, waitTimeoutMs);
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

bool AsyncPsoCompiler::PriorityPromote(const std::wstring& key, bool highPriority) noexcept
{
    return impl_->PriorityPromoteAtLeast(
        key, highPriority ? PsoCompilePriority::High : PsoCompilePriority::Normal);
}

bool AsyncPsoCompiler::PriorityPromoteAtLeast(
    const std::wstring& key, PsoCompilePriority minPriority) noexcept
{
    return impl_->PriorityPromoteAtLeast(key, minPriority);
}

void AsyncPsoCompiler::BoostExecutingWorker(const std::wstring& key, bool boostUp) noexcept
{
    impl_->BoostExecutingWorker(key, boostUp);
}

PsoWorkerPoolTelemetry AsyncPsoCompiler::WorkerPoolTelemetry() const noexcept
{
    return impl_->SnapshotTelemetry();
}

bool AsyncPsoCompiler::IsSlowThrottleActive() const noexcept
{
    const std::lock_guard lock(impl_->mutex);
    return impl_->ShouldThrottleSlowLocked();
}

HRESULT AsyncPsoCompiler::Shutdown() noexcept
{
    return impl_->Shutdown();
}

// ---------------------------------------------------------------------------
// Unified single-entry Compute PSO builder (runtime + host + precompile_shaders)
// ---------------------------------------------------------------------------

HRESULT BuildComputePsoUnified(
    ID3D12Device* device,
    const PackCache& pack,
    const PackIndexEntry& entry,
    TranslatedPipelineLibrary* library,
    const UnifiedComputeBuildOptions& options,
    UnifiedComputeBuildResult& outResult) noexcept
try
{
    outResult = {};
    if (!device || !pack.IsLoaded() || entry.stage != static_cast<uint32_t>(Stage::Compute)) {
        return E_INVALIDARG;
    }

    const auto prepBegin = Clock::now();
    ComPtr<ID3D12RootSignature> root;
    std::shared_ptr<const TranslatedComputePlan> plan;
    std::vector<uint8_t> dxil;
    const HRESULT prepHr = pack.PrepareComputeFromEntry(device, entry, root, plan, dxil);
    outResult.prepareUs = pso_internal::ElapsedUs(prepBegin);
    if (library) {
        library->RecordPrepareUs(outResult.prepareUs);
    }
    if (FAILED(prepHr) || !root || !plan || dxil.empty()) {
        return FAILED(prepHr) ? prepHr : E_FAIL;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root.Get();
    desc.CS = {dxil.data(), dxil.size()};
    const uint64_t fp = TranslatedPipelineLibrary::FingerprintComputeDesc(desc);

    const bool hasStaticSamplers = (plan->featureMask & kFeatStaticSamplers) != 0u;
    const bool libAllowsSs = library ? library->StaticSamplerDiskCacheAllowed() : true;
    const bool allowDeterministicSs =
        options.allowStaticSamplerDiskCache && libAllowsSs && plan->allStaticSamplersPrimed;
    outResult.cacheKey = BuildUnifiedComputePsoCacheKey(
        plan->hostPipelineIdentity, hasStaticSamplers, root.Get(), allowDeterministicSs);

    if (library && SUCCEEDED(library->Status()) && !options.driverWarmOnly) {
        const auto loadBegin = Clock::now();
        ComPtr<ID3D12PipelineState> cachedPso;
        bool fromDedup = false;
        const HRESULT loadHr = library->TryLoadCompute(
            outResult.cacheKey.c_str(), desc, IID_PPV_ARGS(cachedPso.GetAddressOf()), &fromDedup);
        outResult.cacheLoadUs = pso_internal::ElapsedUs(loadBegin);
        if (SUCCEEDED(loadHr) && cachedPso) {
            outResult.pipeline = std::move(cachedPso);
            outResult.rootSignature = std::move(root);
            outResult.plan = std::move(plan);
            outResult.loadedFromCache = true;
            outResult.loadedFromDedup = fromDedup;
            return S_OK;
        }
    }

    if (options.inspectOnly) {
        outResult.rootSignature = std::move(root);
        outResult.plan = std::move(plan);
        outResult.missingInInspect = true;
        return S_FALSE;
    }

    const auto compileBegin = Clock::now();
    ComPtr<ID3D12PipelineState> built;
    const HRESULT createHr = device->CreateComputePipelineState(
        &desc, IID_PPV_ARGS(built.GetAddressOf()));
    outResult.coldCompileUs = pso_internal::ElapsedUs(compileBegin);
    if (FAILED(createHr) || !built) {
        return FAILED(createHr) ? createHr : E_FAIL;
    }
    outResult.compiledCold = true;
    if (library) {
        library->RecordColdCompileUs(outResult.coldCompileUs);
        if (options.recordSlowHistory && outResult.coldCompileUs >= 500000ull) {
            library->NoteSlowCompute(entry.sourceSha256);
        }
        if (!options.driverWarmOnly) {
            const HRESULT storeHr = library->StorePipelineWithFingerprint(
                outResult.cacheKey.c_str(), built.Get(), fp);
            outResult.storedToLibrary = SUCCEEDED(storeHr) && storeHr != S_FALSE;
        }
    }
    outResult.pipeline = std::move(built);
    outResult.rootSignature = std::move(root);
    outResult.plan = std::move(plan);
    return S_OK;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

// ---------------------------------------------------------------------------
// LazyComputePsoHandle
// ---------------------------------------------------------------------------

struct LazyComputePsoHandle::Impl {
    std::mutex entryMutex;
    std::condition_variable readyCv;
    LazyComputeDescriptor desc;
    ID3D12Device* deviceIdentity = nullptr;
    const std::weak_ptr<TranslatedPipelineLibrary> usageLibrary;
    const std::array<uint8_t, 32> sourceSha;
    std::atomic<bool> usageRecorded{false};
    std::atomic<bool> materialized{false};
    std::atomic<bool> inFlight{false};
    std::atomic<bool> claimed{false};
    bool permanentlyFailed = false;
    HRESULT lastHr = S_FALSE;
    std::wstring inFlightKey;
    PsoCompilePriority requestedPriority = PsoCompilePriority::BackgroundPrewarm;
    const uint64_t jobId = g_nextLazyComputeJobId.fetch_add(1u, std::memory_order_relaxed);
    std::shared_ptr<const MaterializedComputePso> result;

    explicit Impl(LazyComputeDescriptor d)
        : desc(std::move(d)),
          deviceIdentity(desc.device.Get()),
          usageLibrary(desc.library),
          sourceSha(desc.entry ? desc.entry->sourceSha256 : std::array<uint8_t, 32>{})
    {
    }

    bool PublishResult(std::shared_ptr<const MaterializedComputePso> built, HRESULT hr) noexcept
    {
        bool changed = false;
        {
            const std::lock_guard lock(entryMutex);
            const bool wasInFlight = inFlight.exchange(false, std::memory_order_acq_rel);
            inFlightKey.clear();
            if (!materialized.load(std::memory_order_relaxed) && !permanentlyFailed) {
                if (SUCCEEDED(hr) && built && built->pipeline && built->rootSignature && built->plan) {
                    lastHr = S_OK;
                    result = std::move(built);
                    materialized.store(true, std::memory_order_release);
                    desc = {};
                    g_computeReady.fetch_add(1u, std::memory_order_relaxed);
                    changed = true;
                } else {
                    lastHr = FAILED(hr) ? hr : E_FAIL;
                    permanentlyFailed = true;
                    desc = {};
                    g_computeFailed.fetch_add(1u, std::memory_order_relaxed);
                    changed = true;
                }
            }
            if (wasInFlight) {
                g_computeOutstanding.fetch_sub(1u, std::memory_order_release);
            }
        }
        sync_diag::Note(sync_diag::PsoPublish, jobId, static_cast<uint32_t>(hr), changed);
        readyCv.notify_all();
        return changed;
    }

    void CancelInFlight() noexcept
    {
        {
            const std::lock_guard lock(entryMutex);
            if (inFlight.exchange(false, std::memory_order_acq_rel)) {
                g_computeCancelled.fetch_add(1u, std::memory_order_relaxed);
                g_computeOutstanding.fetch_sub(1u, std::memory_order_release);
            }
            inFlightKey.clear();
        }
        readyCv.notify_all();
    }

    std::shared_ptr<const MaterializedComputePso> WaitForInFlight(
        bool syncOnMiss,
        const std::shared_ptr<AsyncPsoCompiler>& compilerKeep,
        const std::wstring& keyCopy,
        bool* outJustMaterialized,
        HRESULT* outHr) noexcept
    {
        bool stillInFlight = false;
        constexpr auto bucket = pso_internal::PsoBudgetBucket::ComputeCompile;
        constexpr uint64_t kDemandTimeoutUs = uint64_t{kCriticalPsoDemandTimeoutMs} * 1000ull;
        const uint64_t totalCapUs = syncOnMiss ? kDemandTimeoutUs : 0ull;
        if (compilerKeep && !keyCopy.empty()) {
            if (totalCapUs > 0ull) {
                (void)compilerKeep->PriorityPromote(keyCopy, /*highPriority=*/true);
            } else {
                (void)compilerKeep->PriorityPromoteAtLeast(keyCopy, PsoCompilePriority::Normal);
            }
        }
        struct BoostScope {
            AsyncPsoCompiler* compiler = nullptr;
            const std::wstring* key = nullptr;
            ~BoostScope()
            {
                if (compiler && key && !key->empty()) {
                    compiler->BoostExecutingWorker(*key, false);
                }
            }
        } boostScope{
            (totalCapUs > 0ull && compilerKeep) ? compilerKeep.get() : nullptr,
            &keyCopy
        };
        if (boostScope.compiler && !keyCopy.empty()) {
            boostScope.compiler->BoostExecutingWorker(keyCopy, true);
        }

        constexpr uint64_t kWaitSliceUs = uint64_t{kPsoDemandPollMs} * 1000ull;
        const auto waitBegin = Clock::now();
        if (totalCapUs && inFlight.load(std::memory_order_acquire)) {
            sync_diag::Note(sync_diag::PsoDemand, jobId, totalCapUs);
        }
        for (;;) {
            const uint64_t totalWaitedUs = pso_internal::ElapsedUs(waitBegin);
            if (totalWaitedUs >= totalCapUs) {
                break;
            }
            if (materialized.load(std::memory_order_acquire) ||
                !inFlight.load(std::memory_order_acquire)) {
                break;
            }
            const uint64_t wantUs = (std::min)(kWaitSliceUs, totalCapUs - totalWaitedUs);
            pso_internal::ScopedBucketWaitSlice slice(bucket, wantUs);
            if (slice.grantedUs == 0ull) {
                break;
            }
            std::unique_lock<std::mutex> lock(entryMutex);
            const bool done = readyCv.wait_for(
                lock, std::chrono::microseconds(slice.grantedUs), [&] {
                    return materialized.load(std::memory_order_relaxed) ||
                           permanentlyFailed ||
                           !inFlight.load(std::memory_order_relaxed);
                });
            if (done) {
                break;
            }
        }

        std::shared_ptr<const MaterializedComputePso> ready;
        bool isFailed = false;
        HRESULT failHr = S_FALSE;
        {
            const std::lock_guard lock(entryMutex);
            if (materialized.load(std::memory_order_relaxed)) {
                if (outJustMaterialized && !claimed.exchange(true, std::memory_order_acq_rel)) {
                    *outJustMaterialized = true;
                }
                ready = result;
            } else if (permanentlyFailed) {
                isFailed = true;
                failHr = lastHr;
            } else {
                stillInFlight = inFlight.load(std::memory_order_relaxed);
            }
        }
        if (ready) {
            if (outHr) *outHr = S_OK;
            return ready;
        }
        if (isFailed) {
            if (outHr) *outHr = failHr;
            return nullptr;
        }
        if (outHr) {
            *outHr = stillInFlight ? E_PENDING : S_FALSE;
        }
        return nullptr;
    }
};

LazyComputePsoHandle::LazyComputePsoHandle(LazyComputeDescriptor desc)
    : impl_(std::make_unique<Impl>(std::move(desc)))
{
}

LazyComputePsoHandle::~LazyComputePsoHandle()
{
    impl_->CancelInFlight();
}

ComputePrewarmProgress SnapshotComputePrewarmProgress() noexcept
{
    return {
        g_computeQueued.load(std::memory_order_acquire),
        g_computeOutstanding.load(std::memory_order_acquire),
        g_computeReady.load(std::memory_order_acquire),
        g_computeFailed.load(std::memory_order_acquire),
        g_computeCancelled.load(std::memory_order_acquire),
        g_computePrefetched.load(std::memory_order_acquire),
        g_computeAdopted.load(std::memory_order_acquire)
    };
}

ID3D12Device* LazyComputePsoHandle::Device() const noexcept
{
    return impl_->deviceIdentity;
}

HRESULT LazyComputePsoHandle::EnqueueBackgroundPrewarm() noexcept
{
    return EnqueueCompile(PsoCompilePriority::BackgroundPrewarm);
}

HRESULT LazyComputePsoHandle::EnqueueCompile(PsoCompilePriority priority) noexcept
try
{
    if (impl_->materialized.load(std::memory_order_acquire)) {
        return S_OK;
    }
    std::weak_ptr<LazyComputePsoHandle> weakSelf = weak_from_this();
    if (weakSelf.expired()) {
        return E_INVALIDARG;
    }
    ComPtr<ID3D12Device> deviceKeep;
    const PackIndexEntry* entry = nullptr;
    const PackCache* packPtr = nullptr;
    std::shared_ptr<TranslatedPipelineLibrary> lib;
    std::shared_ptr<AsyncPsoCompiler> compilerKeep;
    std::wstring jobKey;
    {
        const std::lock_guard lock(impl_->entryMutex);
        if (impl_->materialized.load(std::memory_order_relaxed)) {
            return S_OK;
        }
        if (impl_->permanentlyFailed) {
            return impl_->lastHr;
        }
        if (impl_->inFlight.load(std::memory_order_relaxed)) {
            impl_->requestedPriority = (std::max)(impl_->requestedPriority, priority);
            return S_FALSE;
        }
        packPtr = impl_->desc.pack ? impl_->desc.pack : &PackCache::DefaultInstance();
        deviceKeep = impl_->desc.device;
        entry = impl_->desc.entry;
        lib = impl_->desc.library;
        compilerKeep = impl_->desc.compiler;
        if (!deviceKeep || !entry || !compilerKeep || !packPtr->IsLoaded()) {
            return E_INVALIDARG;
        }
        jobKey = std::wstring(kLazyComputeJobPrefix) + std::to_wstring(impl_->jobId);
        impl_->inFlightKey = jobKey;
        impl_->requestedPriority = priority;
        g_computeOutstanding.fetch_add(1u, std::memory_order_release);
        g_computeQueued.fetch_add(1u, std::memory_order_release);
        impl_->inFlight.store(true, std::memory_order_release);
    }

    struct InFlightRollback {
        LazyComputePsoHandle::Impl* impl = nullptr;
        bool armed = true;
        ~InFlightRollback()
        {
            if (armed && impl) {
                impl->CancelInFlight();
            }
        }
    } rollback{impl_.get(), true};

    struct WorkerBuildState {
        ComPtr<ID3D12RootSignature> root;
        std::shared_ptr<const TranslatedComputePlan> plan;
        bool fromCache = false;
        bool fromDedup = false;
        uint64_t nativeCompileUs = 0u;
    };
    auto buildState = std::make_shared<WorkerBuildState>();
    const auto jobId = impl_->jobId;
    if (sync_diag::ActiveRing()) {
        UINT64 sha[4]{};
        std::memcpy(sha, entry->sourceSha256.data(), sizeof(sha));
        sync_diag::Note(sync_diag::PsoEnqueue, jobId, entry->featureMask, entry->recordSize,
                        sha[0], sha[1], sha[2], sha[3]);
    }

    // Mark historical slow / large / BVH compute entries ONLY for Phase 2
    // cold-compile throttling (Phase 1 cache loads are never throttled, and
    // warm-serving libraries lift the Phase 2 slow limit automatically).
    const bool isSlowOrHeavyCold =
        (entry->recordSize > kLargePrewarmRecordBytes) ||
        ((entry->featureMask & kFeatBvhEmptyBranch) != 0u) ||
        (lib && lib->IsSlowCompute(entry->sourceSha256));

    // Phase 1 runs on high-concurrency Cache-Load workers (Prepare + TryLoadCompute).
    // Only genuine cache misses return S_FALSE with a Phase 2 cold-compile closure.
    auto prepareAndLoad =
        [weakSelf, deviceKeep, entry, packPtr, lib, buildState, jobId](
            TranslatedPipelineLibrary* activeLib,
            ComPtr<ID3D12PipelineState>& outPso,
            AsyncPsoCompiler::CompileFn& outColdCompile) -> HRESULT {
        auto strong = weakSelf.lock();
        if (!strong) {
            return E_ABORT;
        }
        TranslatedPipelineLibrary* effectiveLib = activeLib ? activeLib : lib.get();

        sync_diag::Note(sync_diag::PsoPrepare, jobId);
        const auto prepStart = Clock::now();
        ComPtr<ID3D12RootSignature> root;
        std::shared_ptr<const TranslatedComputePlan> plan;
        std::vector<uint8_t> dxil;
        const HRESULT prepHr = packPtr->PrepareComputeFromEntry(
            deviceKeep.Get(), *entry, root, plan, dxil);
        if (effectiveLib) {
            effectiveLib->RecordPrepareUs(pso_internal::ElapsedUs(prepStart));
        }
        if (FAILED(prepHr) || !root || !plan || dxil.empty()) {
            return FAILED(prepHr) ? prepHr : E_FAIL;
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = root.Get();
        d.CS = {dxil.data(), dxil.size()};
        const uint64_t fp = TranslatedPipelineLibrary::FingerprintComputeDesc(d);
        const bool hasStaticSamplers = (plan->featureMask & kFeatStaticSamplers) != 0u;
        const bool allowDeterministicSs = effectiveLib
            ? effectiveLib->CanUseDeterministicStaticSamplerKey(
                hasStaticSamplers, plan->allStaticSamplersPrimed)
            : false;
        const std::wstring libKey = BuildUnifiedComputePsoCacheKey(
            plan->hostPipelineIdentity, hasStaticSamplers, root.Get(), allowDeterministicSs);

        if (effectiveLib && SUCCEEDED(effectiveLib->Status())) {
            bool dedup = false;
            if (SUCCEEDED(effectiveLib->TryLoadCompute(
                    libKey.c_str(), d, IID_PPV_ARGS(outPso.GetAddressOf()), &dedup)) &&
                outPso) {
                buildState->root = std::move(root);
                buildState->plan = std::move(plan);
                buildState->fromCache = true;
                buildState->fromDedup = dedup;
                sync_diag::Note(sync_diag::PsoCacheHit, jobId, dedup);
                return S_OK;
            }
        }

        // Genuine cache miss -> hand off prepared inputs to Phase 2 Cold-Compile lane.
        struct PreparedColdInputs {
            ComPtr<ID3D12RootSignature> root;
            std::shared_ptr<const TranslatedComputePlan> plan;
            std::vector<uint8_t> dxil;
            std::wstring libKey;
            uint64_t fp = 0ull;
        };
        auto cold = std::make_shared<PreparedColdInputs>();
        cold->root = std::move(root);
        cold->plan = std::move(plan);
        cold->dxil = std::move(dxil);
        cold->libKey = libKey;
        cold->fp = fp;

        outColdCompile =
            [weakSelf, deviceKeep, entry, lib, buildState, cold, jobId](
                ComPtr<ID3D12PipelineState>& coldOutPso) -> HRESULT {
            auto strongInner = weakSelf.lock();
            if (!strongInner) {
                return E_ABORT;
            }
            D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
            cd.pRootSignature = cold->root.Get();
            cd.CS = {cold->dxil.data(), cold->dxil.size()};
            // Recheck cache in case another identical PSO compiled meanwhile.
            if (lib && SUCCEEDED(lib->Status())) {
                bool dedup = false;
                if (SUCCEEDED(lib->TryLoadCompute(
                        cold->libKey.c_str(), cd, IID_PPV_ARGS(coldOutPso.GetAddressOf()), &dedup)) &&
                    coldOutPso) {
                    buildState->root = cold->root;
                    buildState->plan = cold->plan;
                    buildState->fromCache = true;
                    buildState->fromDedup = dedup;
                    if (pso_internal::g_activeCompileOutcome) {
                        pso_internal::g_activeCompileOutcome->resolvedFromCache = true;
                    }
                    sync_diag::Note(sync_diag::PsoCacheHit, jobId, dedup);
                    return S_OK;
                }
            }
            const bool diskEligible = lib &&
                CanUseDiskLibraryForPsoCacheKey(cold->libKey, lib->StaticSamplerDiskCacheAllowed());
            sync_diag::Note(sync_diag::PsoCompileBegin, jobId, cold->dxil.size(), diskEligible);
            const auto compileStart = Clock::now();
            const HRESULT hr = deviceKeep->CreateComputePipelineState(
                &cd, IID_PPV_ARGS(coldOutPso.GetAddressOf()));
            const uint64_t compileUs = pso_internal::ElapsedUs(compileStart);
            buildState->nativeCompileUs = compileUs;
            sync_diag::Note(sync_diag::PsoCompileEnd, jobId, static_cast<uint32_t>(hr), compileUs);
            if (lib && compileUs >= 500000ull) {
                lib->NoteSlowCompute(entry->sourceSha256);
            }
            if (SUCCEEDED(hr) && coldOutPso) {
                if (lib) {
                    (void)lib->StorePipelineWithFingerprint(
                        cold->libKey.c_str(), coldOutPso.Get(), cold->fp);
                    if (pso_internal::g_activeCompileOutcome) {
                        pso_internal::g_activeCompileOutcome->storedLibrary = lib.get();
                    }
                }
                buildState->root = cold->root;
                buildState->plan = cold->plan;
            }
            return hr;
        };
        return S_FALSE;
    };

    auto complete =
        [weakSelf, packPtr, lib, buildState, priority](HRESULT hr, ComPtr<ID3D12PipelineState> built) {
            auto strong = weakSelf.lock();
            if (!strong) {
                return;
            }
            // Memory pressure / OOM or shutdown cancels in-flight so a future
            // demand can retry once memory recovers (never permanently poisons).
            if (hr == HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS) ||
                hr == E_ABORT || hr == E_OUTOFMEMORY) {
                strong->impl_->CancelInFlight();
                return;
            }
            if (SUCCEEDED(hr) && built) {
                if (!buildState->root || !buildState->plan) {
                    if (strong->impl_->PublishResult(nullptr, E_FAIL)) {
                        packPtr->NoteExternalComputePsoResult(false, false);
                    }
                    return;
                }
                std::shared_ptr<MaterializedComputePso> mat;
                try {
                    mat = std::make_shared<MaterializedComputePso>();
                } catch (...) {
                    strong->impl_->CancelInFlight();
                    return;
                }
                mat->pipeline = std::move(built);
                mat->rootSignature = std::move(buildState->root);
                mat->plan = std::move(buildState->plan);
                mat->loadedFromCache = buildState->fromCache;
                mat->loadedFromDedup = buildState->fromDedup;
                mat->nativeCompileUs = buildState->nativeCompileUs;
                if (strong->impl_->PublishResult(std::move(mat), S_OK)) {
                    packPtr->NoteExternalComputePsoResult(true, buildState->fromCache);
                    packPtr->NoteLazyMaterialized(buildState->fromCache, buildState->fromDedup);
                    if (lib) {
                        lib->NoteLazyMaterialized(buildState->fromCache, buildState->fromDedup);
                        if (priority == PsoCompilePriority::BackgroundPrewarm) {
                            lib->NotePrewarmCompleted();
                        }
                    }
                }
            } else {
                if (strong->impl_->PublishResult(nullptr, FAILED(hr) ? hr : E_FAIL)) {
                    packPtr->NoteExternalComputePsoResult(false, false);
                }
            }
        };

    std::wstring submitKey(jobKey);
    const HRESULT subHr = compilerKeep->SubmitTwoPhase(
        std::move(submitKey),
        std::move(prepareAndLoad),
        std::move(complete),
        priority,
        /*isScreenPass=*/(priority == PsoCompilePriority::High),
        /*isHeavyOrSlow=*/isSlowOrHeavyCold,
        /*waitTimeoutMs=*/0u);
    if (FAILED(subHr)) {
        return subHr;
    }
    rollback.armed = false;

    PsoCompilePriority requested;
    {
        const std::lock_guard lock(impl_->entryMutex);
        requested = impl_->requestedPriority;
    }
    if (requested > priority) {
        if (requested == PsoCompilePriority::High) {
            (void)compilerKeep->PriorityPromote(jobKey, true);
        } else {
            (void)compilerKeep->PriorityPromoteAtLeast(jobKey, requested);
        }
    }
    if (lib && priority == PsoCompilePriority::BackgroundPrewarm) {
        lib->NotePrewarmSubmitted();
    }
    return subHr;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

void LazyComputePsoHandle::PromotePrewarmOnBind(PsoCompilePriority priority) noexcept
try
{
    if (impl_->materialized.load(std::memory_order_acquire)) {
        return;
    }
    (void)EnqueueCompile(priority);
    std::shared_ptr<AsyncPsoCompiler> compiler;
    std::wstring key;
    {
        const std::lock_guard lock(impl_->entryMutex);
        if (!impl_->inFlight.load(std::memory_order_relaxed)) {
            return;
        }
        compiler = impl_->desc.compiler;
        key = impl_->inFlightKey;
    }
    if (compiler && !key.empty()) {
        (void)compiler->PriorityPromoteAtLeast(key, priority);
    }
}
catch (...) {
}

std::shared_ptr<const MaterializedComputePso> LazyComputePsoHandle::Resolve(
    bool syncOnMiss,
    bool* outJustMaterialized,
    HRESULT* outHr) noexcept
try
{
    if (outJustMaterialized) *outJustMaterialized = false;
    if (outHr) *outHr = S_OK;
    if (syncOnMiss && !impl_->usageRecorded.exchange(true, std::memory_order_relaxed)) {
        if (auto lib = impl_->usageLibrary.lock()) {
            lib->NoteWarmCompute(impl_->sourceSha, !impl_->materialized.load(std::memory_order_acquire));
        }
    }
    if (impl_->materialized.load(std::memory_order_acquire)) {
        const std::lock_guard lock(impl_->entryMutex);
        if (outJustMaterialized && !impl_->claimed.exchange(true, std::memory_order_acq_rel)) {
            *outJustMaterialized = true;
        }
        return impl_->result;
    }

    // Inline warm-cache fast path: if a demanded compute PSO has not even
    // entered a worker yet and the warm PipelineLibrary is serving, try
    // loading directly from .psolib (<1 ms) so essential GPU dispatches never
    // drop with E_PENDING while waiting behind background queues.
    if (syncOnMiss && !impl_->inFlight.load(std::memory_order_acquire)) {
        ComPtr<ID3D12Device> deviceKeep;
        const PackIndexEntry* entry = nullptr;
        const PackCache* packPtr = nullptr;
        std::shared_ptr<TranslatedPipelineLibrary> lib;
        bool claimedInline = false;
        {
            const std::lock_guard lock(impl_->entryMutex);
            if (impl_->materialized.load(std::memory_order_relaxed)) {
                if (outJustMaterialized && !impl_->claimed.exchange(true, std::memory_order_acq_rel)) {
                    *outJustMaterialized = true;
                }
                return impl_->result;
            }
            if (!impl_->permanentlyFailed && !impl_->inFlight.load(std::memory_order_relaxed) &&
                impl_->desc.library && impl_->desc.library->IsWarmCacheServing()) {
                packPtr = impl_->desc.pack ? impl_->desc.pack : &PackCache::DefaultInstance();
                deviceKeep = impl_->desc.device;
                entry = impl_->desc.entry;
                lib = impl_->desc.library;
                if (deviceKeep && entry && packPtr->IsLoaded()) {
                    impl_->inFlight.store(true, std::memory_order_release);
                    g_computeOutstanding.fetch_add(1u, std::memory_order_release);
                    g_computeQueued.fetch_add(1u, std::memory_order_release);
                    claimedInline = true;
                }
            }
        }
        if (claimedInline) {
            UnifiedComputeBuildOptions opt{};
            opt.inspectOnly = true; // TryLoad only; fall through to async compiler on miss.
            opt.allowStaticSamplerDiskCache = lib->StaticSamplerDiskCacheAllowed();
            UnifiedComputeBuildResult res{};
            const HRESULT fastHr = BuildComputePsoUnified(
                deviceKeep.Get(), *packPtr, *entry, lib.get(), opt, res);
            if (fastHr == S_OK && res.pipeline && res.rootSignature && res.plan) {
                auto mat = std::make_shared<MaterializedComputePso>();
                mat->pipeline = std::move(res.pipeline);
                mat->rootSignature = std::move(res.rootSignature);
                mat->plan = std::move(res.plan);
                mat->loadedFromCache = true;
                mat->loadedFromDedup = res.loadedFromDedup;
                if (impl_->PublishResult(mat, S_OK)) {
                    packPtr->NoteExternalComputePsoResult(true, true);
                    packPtr->NoteLazyMaterialized(true, res.loadedFromDedup);
                    lib->NoteLazyMaterialized(true, res.loadedFromDedup);
                }
                if (outJustMaterialized && !impl_->claimed.exchange(true, std::memory_order_acq_rel)) {
                    *outJustMaterialized = true;
                }
                if (outHr) *outHr = S_OK;
                return mat;
            }
            // Genuine cache miss: release inline claim and fall through to EnqueueCompile(High).
            impl_->CancelInFlight();
        }
    }

    const auto priority = syncOnMiss ? PsoCompilePriority::High : PsoCompilePriority::Normal;
    const HRESULT hr = EnqueueCompile(priority);
    if (FAILED(hr)) {
        if (outHr) *outHr = hr;
        return nullptr;
    }

    std::shared_ptr<AsyncPsoCompiler> compiler;
    std::wstring key;
    {
        const std::lock_guard lock(impl_->entryMutex);
        compiler = impl_->desc.compiler;
        key = impl_->inFlightKey;
    }
    return impl_->WaitForInFlight(syncOnMiss, compiler, key, outJustMaterialized, outHr);
}
catch (const std::bad_alloc&) {
    if (outHr) *outHr = E_OUTOFMEMORY;
    return nullptr;
}
catch (...) {
    if (outHr) *outHr = E_FAIL;
    return nullptr;
}

// ---------------------------------------------------------------------------
// Unified Host Compute Prewarm (optional host container; optional .psolib)
// ---------------------------------------------------------------------------

HRESULT RunHostComputePrewarm(
    ID3D12Device* device,
    const PackCache& pack,
    const std::filesystem::path& manifest,
    std::shared_ptr<TranslatedPipelineLibrary> library) noexcept
try
{
    if (!device || !pack.IsLoaded() || !manifest.is_absolute()) return E_INVALIDARG;
    ScopedDeviceTranslationCacheCleanup cacheCleanup(device);

    // Optionally open the shared .psolib when requested via environment variable
    // while keeping isolated driver-cache warming (library == nullptr) default.
    if (!library) {
        wchar_t usePsolib[8]{};
        const DWORD useLen = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_HOST_PREWARM_PSOLIB", usePsolib, static_cast<DWORD>(std::size(usePsolib)));
        if (useLen == 1u && usePsolib[0] == L'1') {
            wchar_t cacheDirBuf[32768]{};
            const DWORD dirLen = GetEnvironmentVariableW(
                L"PC_COMPAT_D3D12_PSO_CACHE_DIR", cacheDirBuf, static_cast<DWORD>(std::size(cacheDirBuf)));
            std::filesystem::path cacheDir = (dirLen > 0u && dirLen < std::size(cacheDirBuf))
                ? std::filesystem::path(cacheDirBuf)
                : std::filesystem::path(detail::ResolveDefaultPackPath()).parent_path();
            if (!cacheDir.empty()) {
                auto opened = std::make_shared<TranslatedPipelineLibrary>(device, cacheDir);
                if (SUCCEEDED(opened->Status())) {
                    library = std::move(opened);
                }
            }
        }
    }

    std::ifstream input(manifest, std::ios::binary);
    if (!input) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    struct Target {
        std::string sha;
        const PackIndexEntry* entry = nullptr;
        std::shared_ptr<LazyComputePsoHandle> handle;
        bool done = false;
    };
    std::vector<Target> targets;
    std::vector<pc_compat::compute_warm::TargetIdentity> identities;
    if (!pc_compat::compute_warm::ParseManifest(input, identities)) return E_INVALIDARG;
    targets.reserve(identities.size());
    for (auto& identity : identities) {
        const auto* entry = pack.FindIndexEntry(Stage::Compute, identity.sha);
        if (!entry) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        targets.push_back({std::move(identity.hex), entry});
    }
    input.close();

    auto resultPath = manifest;
    resultPath += L".result";
    std::ofstream result(resultPath, std::ios::binary | std::ios::trunc);
    if (!result) return E_FAIL;
    result << "HOST_BEGIN pid=" << GetCurrentProcessId() << " targets=" << targets.size() << '\n' << std::flush;

    auto compiler = std::make_shared<AsyncPsoCompiler>(library, 0u);
    size_t remaining = targets.size();
    HRESULT firstFailure = S_OK;
    const auto start = Clock::now();
    for (auto& target : targets) {
        LazyComputeDescriptor desc{target.entry, ComPtr<ID3D12Device>(device), &pack, library, compiler};
        target.handle = std::make_shared<LazyComputePsoHandle>(std::move(desc));
        target.handle->PromotePrewarmOnBind();
    }
    while (remaining != 0u) {
        for (auto& target : targets) {
            if (target.done) continue;
            HRESULT hr = S_FALSE;
            auto built = target.handle->Resolve(false, nullptr, &hr);
            if (built) {
                result << "RESULT " << target.sha
                    << (built->loadedFromCache ? " cached " : " warmed ")
                    << static_cast<double>(built->nativeCompileUs) / 1000.0 << '\n' << std::flush;
            } else if (FAILED(hr) && hr != E_PENDING) {
                if (SUCCEEDED(firstFailure)) firstFailure = hr;
                result << "RESULT " << target.sha << " failed 0\n" << std::flush;
            } else {
                continue;
            }
            target.done = true;
            --remaining;
        }
        if (!result) return E_FAIL;
        if (remaining) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const HRESULT stopHr = compiler->Shutdown();
    if (FAILED(stopHr) && SUCCEEDED(firstFailure)) firstFailure = stopHr;
    targets.clear();
    compiler.reset();
    library.reset();
    result << "HOST_END elapsed_ms=" << pso_internal::ElapsedUs(start) / 1000u
        << " hr=" << static_cast<uint32_t>(firstFailure) << '\n' << std::flush;
    return result ? firstFailure : E_FAIL;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
catch (...) { return E_FAIL; }

// ---------------------------------------------------------------------------
// LazyComputePsoRegistry (with history-driven prefetch & O(1) adopt)
// ---------------------------------------------------------------------------

struct LazyComputePsoRegistry::Impl {
    struct DeviceEntryKey {
        ID3D12Device* device = nullptr;
        const PackIndexEntry* entry = nullptr;
        bool operator==(const DeviceEntryKey& other) const noexcept = default;
    };

    struct DeviceEntryKeyHash {
        size_t operator()(const DeviceEntryKey& k) const noexcept
        {
            uint64_t h = 14695981039346656037ull;
            const uintptr_t d = reinterpret_cast<uintptr_t>(k.device);
            const uintptr_t e = reinterpret_cast<uintptr_t>(k.entry);
            h = detail::Fnv1a64Update(h, &d, sizeof(d));
            h = detail::Fnv1a64Update(h, &e, sizeof(e));
            return static_cast<size_t>(h);
        }
    };

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
    struct alignas(64) Shard {
        mutable std::mutex mutex;
        std::unordered_map<const void*, std::shared_ptr<LazyComputePsoHandle>> handles;
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif
    std::array<Shard, 64> shards;
    std::mutex dedupMutex;
    std::unordered_map<DeviceEntryKey, std::weak_ptr<LazyComputePsoHandle>, DeviceEntryKeyHash> handlesByEntry;
    // Strong retention of proactively prefetched handles until device teardown
    // so title RegisterLazy calls adopt already-materialized PSOs in O(1).
    std::unordered_map<ID3D12Device*, std::vector<std::shared_ptr<LazyComputePsoHandle>>> prefetchedByDevice;
    std::mutex prefetchThreadMutex;
    std::unordered_map<ID3D12Device*, std::jthread> prefetchFeeders;
    std::atomic<size_t> pendingCount{0u};

    static size_t ShardIndex(const void* key) noexcept
    {
        uintptr_t v = reinterpret_cast<uintptr_t>(key);
        v ^= v >> 16u;
        v *= 0x9e3779b97f4a7c15ull;
        v ^= v >> 32u;
        return static_cast<size_t>(v) & 63u;
    }
};

LazyComputePsoRegistry::LazyComputePsoRegistry()
    : impl_(std::make_unique<Impl>())
{
}

LazyComputePsoRegistry::~LazyComputePsoRegistry()
{
    StopKnownComputePrewarm(nullptr);
}

LazyComputePsoRegistry& LazyComputePsoRegistry::Global() noexcept
{
    static LazyComputePsoRegistry s_global;
    return s_global;
}

void LazyComputePsoRegistry::StartKnownComputePrewarm(
    ID3D12Device* device,
    const PackCache& pack,
    const std::shared_ptr<TranslatedPipelineLibrary>& library,
    const std::shared_ptr<AsyncPsoCompiler>& compiler,
    uint32_t rejectFeatureMask) noexcept
try
{
    if (!device || !pack.IsLoaded() || !library || !compiler ||
        !PrewarmComputePsoEnabled() || !EarlyComputePrefetchEnabled()) {
        return;
    }
    const std::lock_guard threadLock(impl_->prefetchThreadMutex);
    auto& slot = impl_->prefetchFeeders[device];
    if (slot.joinable()) {
        return;
    }
    ComPtr<ID3D12Device> deviceKeep(device);
    slot = std::jthread(
        [this, deviceKeep, &pack, library, compiler, rejectFeatureMask](std::stop_token stop) {
        try {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            const auto shas = library->SnapshotWarmComputeShas();
            if (shas.empty()) {
                return;
            }
            const uint32_t effectiveReject = rejectFeatureMask | ~kKnownPcshFeatures;
            for (const auto& sha : shas) {
                if (stop.stop_requested()) {
                    return;
                }
                const PackIndexEntry* entry = pack.FindIndexEntry(Stage::Compute, sha);
                if (!entry || (entry->featureMask & effectiveReject) != 0u) {
                    continue;
                }
                const Impl::DeviceEntryKey entryKey{deviceKeep.Get(), entry};
                std::shared_ptr<LazyComputePsoHandle> handle;
                bool created = false;
                {
                    const std::lock_guard dedupLock(impl_->dedupMutex);
                    const auto it = impl_->handlesByEntry.find(entryKey);
                    if (it != impl_->handlesByEntry.end()) {
                        handle = it->second.lock();
                    }
                    if (!handle) {
                        LazyComputeDescriptor desc{entry, deviceKeep, &pack, library, compiler};
                        handle = std::make_shared<LazyComputePsoHandle>(std::move(desc));
                        impl_->handlesByEntry.insert_or_assign(entryKey, handle);
                        impl_->prefetchedByDevice[deviceKeep.Get()].push_back(handle);
                        created = true;
                    }
                }
                if (created && handle) {
                    g_computePrefetched.fetch_add(1u, std::memory_order_relaxed);
                    // Submit to fast Cache-Load lane at Normal priority so historical
                    // compute PSOs materialize during logos/menu well before 3D entry.
                    handle->PromotePrewarmOnBind(PsoCompilePriority::Normal);
                }
            }
        } catch (...) {
        }
    });
}
catch (...) {
}

void LazyComputePsoRegistry::StopKnownComputePrewarm(ID3D12Device* device) noexcept
{
    std::vector<std::jthread> toJoin;
    {
        const std::lock_guard lock(impl_->prefetchThreadMutex);
        if (device) {
            const auto it = impl_->prefetchFeeders.find(device);
            if (it != impl_->prefetchFeeders.end()) {
                toJoin.push_back(std::move(it->second));
                impl_->prefetchFeeders.erase(it);
            }
        } else {
            for (auto& [dev, th] : impl_->prefetchFeeders) {
                (void)dev;
                toJoin.push_back(std::move(th));
            }
            impl_->prefetchFeeders.clear();
        }
    }
    for (auto& th : toJoin) {
        if (th.joinable()) {
            th.request_stop();
            th.join();
        }
    }
}

bool LazyComputePsoRegistry::RegisterLazy(const void* titlePsoKey, LazyComputeDescriptor desc) noexcept
try
{
    if (!titlePsoKey || !desc.entry || !desc.device || !desc.compiler) {
        return false;
    }
    const PackCache& pack = desc.pack ? *desc.pack : PackCache::DefaultInstance();
    auto lib = desc.library;
    const bool warm = lib && lib->IsWarmCompute(desc.entry->sourceSha256);
    const Impl::DeviceEntryKey entryKey{desc.device.Get(), desc.entry};
    std::shared_ptr<LazyComputePsoHandle> handle;
    bool createdNewHandle = false;
    {
        const std::lock_guard dedupLock(impl_->dedupMutex);
        const auto it = impl_->handlesByEntry.find(entryKey);
        if (it != impl_->handlesByEntry.end()) {
            handle = it->second.lock();
        }
        if (!handle) {
            handle = std::make_shared<LazyComputePsoHandle>(std::move(desc));
            impl_->handlesByEntry.insert_or_assign(entryKey, handle);
            createdNewHandle = true;
        } else {
            g_computeAdopted.fetch_add(1u, std::memory_order_relaxed);
        }
    }
    auto& shard = impl_->shards[Impl::ShardIndex(titlePsoKey)];
    bool insertedNew = false;
    {
        const std::lock_guard lock(shard.mutex);
        const auto [it, inserted] = shard.handles.insert_or_assign(titlePsoKey, handle);
        (void)it;
        insertedNew = inserted;
    }
    if (insertedNew) {
        impl_->pendingCount.fetch_add(1u, std::memory_order_relaxed);
    }
    pack.NoteLazyRegistered();
    if (lib) {
        lib->NoteLazyRegistered();
    }
    if (createdNewHandle && PrewarmComputePsoEnabled()) {
        if (warm) {
            handle->PromotePrewarmOnBind(PsoCompilePriority::High);
        } else {
            (void)handle->EnqueueBackgroundPrewarm();
        }
    }
    return true;
}
catch (...) {
    return false;
}

void LazyComputePsoRegistry::PromotePrewarmOnBind(const void* titlePsoKey) noexcept
{
    if (!titlePsoKey || !PrewarmComputePsoEnabled()) return;
    std::shared_ptr<LazyComputePsoHandle> handle;
    {
        auto& shard = impl_->shards[Impl::ShardIndex(titlePsoKey)];
        const std::lock_guard lock(shard.mutex);
        const auto it = shard.handles.find(titlePsoKey);
        if (it != shard.handles.end()) handle = it->second;
    }
    if (handle) handle->PromotePrewarmOnBind();
}

std::shared_ptr<const MaterializedComputePso> LazyComputePsoRegistry::ResolveOnBind(
    const void* titlePsoKey,
    bool syncOnMiss,
    bool* outJustMaterialized,
    HRESULT* outHr,
    bool unregisterOnResolve) noexcept
{
    if (outJustMaterialized) *outJustMaterialized = false;
    if (outHr) *outHr = S_FALSE;
    if (!titlePsoKey) return nullptr;

    std::shared_ptr<LazyComputePsoHandle> handle;
    {
        auto& shard = impl_->shards[Impl::ShardIndex(titlePsoKey)];
        const std::lock_guard lock(shard.mutex);
        const auto it = shard.handles.find(titlePsoKey);
        if (it == shard.handles.end()) {
            return nullptr;
        }
        handle = it->second;
    }
    if (!handle) return nullptr;
    bool justMat = false;
    auto resolved = handle->Resolve(syncOnMiss, &justMat, outHr);
    if (outJustMaterialized) *outJustMaterialized = justMat;
    if (resolved && unregisterOnResolve) {
        Unregister(titlePsoKey);
    }
    return resolved;
}

void LazyComputePsoRegistry::Unregister(const void* titlePsoKey) noexcept
{
    if (!titlePsoKey) return;
    auto& shard = impl_->shards[Impl::ShardIndex(titlePsoKey)];
    bool erased = false;
    {
        const std::lock_guard lock(shard.mutex);
        erased = shard.handles.erase(titlePsoKey) > 0u;
    }
    if (erased) {
        impl_->pendingCount.fetch_sub(1u, std::memory_order_relaxed);
    }
}

void LazyComputePsoRegistry::ClearForDevice(ID3D12Device* device) noexcept
{
    if (!device) return;
    StopKnownComputePrewarm(device);
    {
        const std::lock_guard dedupLock(impl_->dedupMutex);
        impl_->prefetchedByDevice.erase(device);
        for (auto it = impl_->handlesByEntry.begin(); it != impl_->handlesByEntry.end();) {
            if (it->first.device == device || it->second.expired()) {
                it = impl_->handlesByEntry.erase(it);
            } else {
                ++it;
            }
        }
    }
    size_t removed = 0u;
    for (auto& shard : impl_->shards) {
        const std::lock_guard lock(shard.mutex);
        for (auto it = shard.handles.begin(); it != shard.handles.end();) {
            if (!it->second || it->second->Device() == device) {
                it = shard.handles.erase(it);
                ++removed;
            } else {
                ++it;
            }
        }
    }
    if (removed > 0u) {
        impl_->pendingCount.fetch_sub(removed, std::memory_order_relaxed);
    }
}

void LazyComputePsoRegistry::Clear() noexcept
{
    StopKnownComputePrewarm(nullptr);
    {
        const std::lock_guard dedupLock(impl_->dedupMutex);
        impl_->prefetchedByDevice.clear();
        impl_->handlesByEntry.clear();
    }
    for (auto& shard : impl_->shards) {
        const std::lock_guard lock(shard.mutex);
        shard.handles.clear();
    }
    impl_->pendingCount.store(0u, std::memory_order_relaxed);
}

size_t LazyComputePsoRegistry::PendingCount() const noexcept
{
    return impl_->pendingCount.load(std::memory_order_relaxed);
}

} // namespace pc_compat::translated_shader_cache
