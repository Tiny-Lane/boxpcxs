#include "translated_pipeline_library.h"
#include "translated_pso_internal.h"
#include "translated_root_signature_cache.h"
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
#include <unordered_set>
#include <utility>
#include <vector>

namespace pc_compat::translated_shader_cache {

// ---------------------------------------------------------------------------
// Frame PSO Wait Budgets & Primary Telemetry Registry (scheduler ownership)
// ---------------------------------------------------------------------------

namespace pso_internal {

thread_local ActiveCompileOutcome* g_activeCompileOutcome = nullptr;

namespace {

std::atomic<uint32_t> g_activeColdPsoCompiles{0u};
std::atomic<uint64_t> g_coldPsoCompileActivityEpoch{0ull};

struct ScopedActiveColdPsoCompile final {
    ScopedActiveColdPsoCompile() noexcept
    {
        g_activeColdPsoCompiles.fetch_add(1u, std::memory_order_acq_rel);
        g_coldPsoCompileActivityEpoch.fetch_add(1ull, std::memory_order_release);
    }
    ~ScopedActiveColdPsoCompile() noexcept
    {
        g_coldPsoCompileActivityEpoch.fetch_add(1ull, std::memory_order_release);
        g_activeColdPsoCompiles.fetch_sub(1u, std::memory_order_acq_rel);
    }
    ScopedActiveColdPsoCompile(const ScopedActiveColdPsoCompile&) = delete;
    ScopedActiveColdPsoCompile& operator=(const ScopedActiveColdPsoCompile&) = delete;
};

using pc_compat::translated_detail::ShouldBypassTranslatedEnvCache;

constexpr uint32_t kDefaultFramePsoWaitBudgetMs = 2000u;
constexpr uint32_t kScreenPassPsoWaitBudgetMs = 2500u;
constexpr uint32_t kDefaultFrameComputePsoBudgetMs = 3000u;
constexpr uint32_t kMaxFramePsoWaitBudgetMs = 30000u;
constexpr uint32_t kDefaultHeldFrameLimitMs = 20000u;
constexpr ULONGLONG kFallbackBudgetWindowMs = 8000ull;
constexpr uint32_t kFallbackWindowMaxGrantMs = 4000u;
constexpr uint32_t kMaxFallbackRefreshesWithoutPresent = 2u;

struct BucketWallState {
    uint64_t spentUs = 0ull;
    uint32_t activeWaiters = 0u;
    Clock::time_point lastMark{};
};

std::mutex g_budgetWindowMutex;
BucketWallState g_normalGraphicsBudget{};
BucketWallState g_screenPassBudget{};
BucketWallState g_computeCompileBudget{};
uint64_t g_fallbackWindowSpentUs = 0ull;
uint32_t g_fallbackActiveWaiters = 0u;
Clock::time_point g_fallbackLastMark{};
ULONGLONG g_framePsoWaitLastResetMs = 0ull;
bool g_fallbackWindowActive = false;
uint32_t g_fallbackRefreshesSincePresent = 0u;
bool g_hasPresentMark = false;
Clock::time_point g_lastPresentTime{};

uint32_t ReadClampedEnvMs(const wchar_t* name, uint32_t defaultMs) noexcept
{
    wchar_t buf[32]{};
    const DWORD len = GetEnvironmentVariableW(
        name, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0u || len >= std::size(buf)) {
        return defaultMs;
    }
    wchar_t* end = nullptr;
    const unsigned long parsed = std::wcstoul(buf, &end, 10);
    if (end == buf) {
        return defaultMs;
    }
    return static_cast<uint32_t>((std::min)(
        parsed, static_cast<unsigned long>(kMaxFramePsoWaitBudgetMs)));
}

uint32_t ReadFramePsoWaitBudgetEnvMs() noexcept
{
    return ReadClampedEnvMs(L"PC_COMPAT_D3D12_PSO_WAIT_BUDGET_MS", kDefaultFramePsoWaitBudgetMs);
}

uint32_t ReadScreenPassPsoWaitBudgetEnvMs() noexcept
{
    return ReadClampedEnvMs(L"PC_COMPAT_D3D12_SCREEN_PSO_WAIT_BUDGET_MS", kScreenPassPsoWaitBudgetMs);
}

uint32_t ConfiguredScreenPassPsoWaitBudgetMs() noexcept
{
    if (ShouldBypassTranslatedEnvCache()) {
        return ReadScreenPassPsoWaitBudgetEnvMs();
    }
    static const uint32_t cached = ReadScreenPassPsoWaitBudgetEnvMs();
    return cached;
}

uint64_t EffectiveFramePsoWaitCapUs(bool screenPassPriority) noexcept
{
    const uint32_t baseMs = ConfiguredFramePsoWaitBudgetMs();
    if (baseMs == 0u) {
        return 0ull;
    }
    const uint32_t capMs = screenPassPriority
        ? (std::max)(baseMs, ConfiguredScreenPassPsoWaitBudgetMs())
        : baseMs;
    return static_cast<uint64_t>(capMs) * 1000ull;
}

uint64_t EffectiveFrameComputeCompileCapUs() noexcept
{
    const uint32_t capMs = ConfiguredFrameComputePsoBudgetMs();
    return static_cast<uint64_t>(capMs) * 1000ull;
}

BucketWallState& BucketStateLocked(PsoBudgetBucket bucket) noexcept
{
    switch (bucket) {
    case PsoBudgetBucket::ScreenPassGraphics:
        return g_screenPassBudget;
    case PsoBudgetBucket::ComputeCompile:
        return g_computeCompileBudget;
    case PsoBudgetBucket::NormalGraphics:
    default:
        return g_normalGraphicsBudget;
    }
}

uint64_t EffectiveBucketCapUs(PsoBudgetBucket bucket) noexcept
{
    switch (bucket) {
    case PsoBudgetBucket::ScreenPassGraphics:
        return EffectiveFramePsoWaitCapUs(true);
    case PsoBudgetBucket::ComputeCompile:
        return EffectiveFrameComputeCompileCapUs();
    case PsoBudgetBucket::NormalGraphics:
    default:
        return EffectiveFramePsoWaitCapUs(false);
    }
}

void AdvanceBucketLocked(BucketWallState& state, Clock::time_point now) noexcept
{
    if (state.activeWaiters > 0u) {
        if (now > state.lastMark) {
            state.spentUs += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(now - state.lastMark).count());
        }
        state.lastMark = now;
    }
}

void AdvanceFallbackLocked(Clock::time_point now) noexcept
{
    if (g_fallbackWindowActive && g_fallbackActiveWaiters > 0u) {
        if (now > g_fallbackLastMark) {
            g_fallbackWindowSpentUs += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(now - g_fallbackLastMark).count());
        }
        g_fallbackLastMark = now;
    }
}

void RefreshFallbackPsoWaitBudgetWindowLocked(ULONGLONG nowMs, Clock::time_point now) noexcept
{
    if (g_framePsoWaitLastResetMs == 0ull) {
        g_framePsoWaitLastResetMs = nowMs;
        return;
    }
    if (nowMs >= g_framePsoWaitLastResetMs &&
        (nowMs - g_framePsoWaitLastResetMs) >= kFallbackBudgetWindowMs) {
        if (g_fallbackRefreshesSincePresent >= kMaxFallbackRefreshesWithoutPresent) {
            return;
        }
        ++g_fallbackRefreshesSincePresent;
        g_fallbackWindowActive = true;
        g_normalGraphicsBudget.spentUs = 0ull;
        g_normalGraphicsBudget.lastMark = now;
        g_screenPassBudget.spentUs = 0ull;
        g_screenPassBudget.lastMark = now;
        g_computeCompileBudget.spentUs = 0ull;
        g_computeCompileBudget.lastMark = now;
        g_fallbackWindowSpentUs = 0ull;
        g_fallbackLastMark = now;
        g_framePsoWaitLastResetMs = nowMs;
    }
}

uint64_t RemainingHeldFrameRoomUsLocked(Clock::time_point now) noexcept
{
    const uint32_t limitMs = ConfiguredHeldFrameLimitMs();
    if (limitMs == 0u || !g_hasPresentMark) {
        return UINT64_MAX;
    }
    const uint64_t limitUs = static_cast<uint64_t>(limitMs) * 1000ull;
    const uint64_t heldUs = (now > g_lastPresentTime)
        ? static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(now - g_lastPresentTime).count())
        : 0ull;
    return (heldUs < limitUs) ? (limitUs - heldUs) : 0ull;
}

uint64_t ComputeRemainingBucketUsLocked(PsoBudgetBucket bucket, Clock::time_point now) noexcept
{
    const uint64_t capUs = EffectiveBucketCapUs(bucket);
    if (capUs == 0ull) {
        return 0ull;
    }
    auto& state = BucketStateLocked(bucket);
    AdvanceBucketLocked(state, now);
    AdvanceFallbackLocked(now);
    const uint64_t fallbackCapUs = static_cast<uint64_t>(kFallbackWindowMaxGrantMs) * 1000ull;
    const uint64_t effectiveCapUs = g_fallbackWindowActive ? (std::min)(capUs, fallbackCapUs) : capUs;
    uint64_t remUs = (state.spentUs < effectiveCapUs) ? (effectiveCapUs - state.spentUs) : 0ull;
    if (g_fallbackWindowActive && remUs > 0ull) {
        const uint64_t fbRem =
            (g_fallbackWindowSpentUs < fallbackCapUs) ? (fallbackCapUs - g_fallbackWindowSpentUs) : 0ull;
        remUs = (std::min)(remUs, fbRem);
    }
    const uint64_t heldRoomUs = RemainingHeldFrameRoomUsLocked(now);
    if (heldRoomUs < remUs) {
        remUs = heldRoomUs;
    }
    return remUs;
}

void ConsumeBucketBudgetDirectUs(PsoBudgetBucket bucket, uint64_t elapsedUs) noexcept
{
    if (elapsedUs == 0ull) {
        return;
    }
    const std::lock_guard lock(g_budgetWindowMutex);
    const auto now = Clock::now();
    auto& state = BucketStateLocked(bucket);
    if (state.activeWaiters > 0u) {
        AdvanceBucketLocked(state, now);
    } else {
        state.spentUs += elapsedUs;
    }
    if (g_fallbackWindowActive) {
        if (g_fallbackActiveWaiters > 0u) {
            AdvanceFallbackLocked(now);
        } else {
            g_fallbackWindowSpentUs += elapsedUs;
        }
    }
}

} // namespace

uint32_t ConfiguredHeldFrameLimitMs() noexcept
{
    if (ShouldBypassTranslatedEnvCache()) {
        return ReadClampedEnvMs(L"PC_COMPAT_D3D12_HELD_FRAME_MS", kDefaultHeldFrameLimitMs);
    }
    static const uint32_t cached =
        ReadClampedEnvMs(L"PC_COMPAT_D3D12_HELD_FRAME_MS", kDefaultHeldFrameLimitMs);
    return cached;
}

uint64_t RemainingHeldFrameRoomUs() noexcept
{
    const std::lock_guard lock(g_budgetWindowMutex);
    return RemainingHeldFrameRoomUsLocked(Clock::now());
}

uint64_t RemainingBucketBudgetUs(PsoBudgetBucket bucket) noexcept
{
    const std::lock_guard lock(g_budgetWindowMutex);
    const auto now = Clock::now();
    RefreshFallbackPsoWaitBudgetWindowLocked(GetTickCount64(), now);
    return ComputeRemainingBucketUsLocked(bucket, now);
}

uint64_t BeginBucketWaitSlice(PsoBudgetBucket bucket, uint64_t maxWantUs) noexcept
{
    if (maxWantUs == 0ull) {
        return 0ull;
    }
    const std::lock_guard lock(g_budgetWindowMutex);
    const auto now = Clock::now();
    RefreshFallbackPsoWaitBudgetWindowLocked(GetTickCount64(), now);
    const uint64_t remUs = ComputeRemainingBucketUsLocked(bucket, now);
    if (remUs == 0ull) {
        return 0ull;
    }
    auto& state = BucketStateLocked(bucket);
    if (state.activeWaiters == 0u) {
        state.lastMark = now;
    }
    ++state.activeWaiters;
    if (g_fallbackActiveWaiters == 0u) {
        g_fallbackLastMark = now;
    }
    ++g_fallbackActiveWaiters;
    return (std::min)(remUs, maxWantUs);
}

void EndBucketWaitSlice(PsoBudgetBucket bucket) noexcept
{
    const std::lock_guard lock(g_budgetWindowMutex);
    const auto now = Clock::now();
    auto& state = BucketStateLocked(bucket);
    AdvanceBucketLocked(state, now);
    AdvanceFallbackLocked(now);
    if (state.activeWaiters > 0u) {
        --state.activeWaiters;
    }
    if (g_fallbackActiveWaiters > 0u) {
        --g_fallbackActiveWaiters;
    }
}

} // namespace pso_internal

namespace {

using Microsoft::WRL::ComPtr;
using Clock = pso_internal::Clock;
using pso_internal::PipelineNameHash;
using pc_compat::translated_detail::ShouldBypassTranslatedEnvCache;

constexpr auto kCommitPressurePoll = std::chrono::milliseconds(250);
constexpr uint32_t kLargePrewarmRecordBytes = 128u * 1024u;

struct PrimaryTelemetryRegistry {
    std::mutex mutex;
    std::weak_ptr<TranslatedPipelineLibrary> library;
    std::weak_ptr<AsyncPsoCompiler> compiler;
};

PrimaryTelemetryRegistry& GlobalPrimaryTelemetryRegistry() noexcept
{
    static PrimaryTelemetryRegistry reg;
    return reg;
}

std::atomic<uint64_t> g_nextLazyComputeJobId{1u};
std::atomic<uint64_t> g_computeQueued{0u};
std::atomic<uint64_t> g_computeOutstanding{0u};
std::atomic<uint64_t> g_computeReady{0u};
std::atomic<uint64_t> g_computeFailed{0u};
std::atomic<uint64_t> g_computeCancelled{0u};
std::atomic<uint64_t> g_computePrefetched{0u};
std::atomic<uint64_t> g_computeAdopted{0u};
std::atomic<uint64_t> g_computeCached{0u};
std::atomic<uint64_t> g_computeCompiled{0u};

enum class ComputeOutcomeKind { Cached, Compiled, Cancelled, Failed };

// Classification-only outcome accounting. Outstanding decrements stay at call
// sites so each site's guard (wasInFlight / exchange result / unconditional)
// and increment/decrement ordering are preserved exactly.
void RecordComputeOutcome(ComputeOutcomeKind kind) noexcept
{
    switch (kind) {
    case ComputeOutcomeKind::Cached:
        g_computeReady.fetch_add(1u, std::memory_order_relaxed);
        g_computeCached.fetch_add(1u, std::memory_order_relaxed);
        break;
    case ComputeOutcomeKind::Compiled:
        g_computeReady.fetch_add(1u, std::memory_order_relaxed);
        g_computeCompiled.fetch_add(1u, std::memory_order_relaxed);
        break;
    case ComputeOutcomeKind::Cancelled:
        g_computeCancelled.fetch_add(1u, std::memory_order_relaxed);
        break;
    case ComputeOutcomeKind::Failed:
        g_computeFailed.fetch_add(1u, std::memory_order_relaxed);
        break;
    }
}

bool IsSlowOrHeavyColdCompute(
    const PackIndexEntry& entry,
    const TranslatedPipelineLibrary* library) noexcept
{
    return (entry.recordSize > kLargePrewarmRecordBytes) ||
        ((entry.featureMask & kFeatBvhEmptyBranch) != 0u) ||
        (library && library->IsSlowCompute(entry.sourceSha256));
}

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
    if (ShouldBypassTranslatedEnvCache()) {
        return read();
    }
    static const SlowThrottleOverride cached = read();
    return cached;
}

struct WorkerAllocation {
    unsigned coldWorkers = 2u;
    unsigned holdColdWorkers = 2u;
    unsigned screenWorkers = 0u;
    unsigned cacheLoadWorkers = 0u;
    bool limitedHostRam = false;
};

unsigned ComputeHoldColdWorkerCap(unsigned hw, unsigned steadyCold) noexcept
{
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    unsigned memCap = 8u;
    if (GlobalMemoryStatusEx(&memory) && memory.ullTotalPhys > 0ull) {
        const uint64_t ramGiB = memory.ullTotalPhys >> 30u;
        if (ramGiB <= 16ull) {
            memCap = 4u;
        } else if (ramGiB <= 24ull) {
            memCap = 6u;
        } else if (ramGiB <= 32ull) {
            memCap = 8u;
        } else {
            memCap = 12u;
        }
    }
    const unsigned cpuTarget = (std::clamp)((hw * 3u) / 4u, 2u, 12u);
    return (std::max)(steadyCold, (std::min)(cpuTarget, memCap));
}

WorkerAllocation ComputeWorkerAllocation(
    unsigned explicitCount,
    const std::shared_ptr<TranslatedPipelineLibrary>& library) noexcept
{
    WorkerAllocation alloc{};
    alloc.limitedHostRam = pso_internal::IsHostRamLimited();
    const unsigned hw = (std::max)(std::thread::hardware_concurrency(), 2u);
    const bool warmLib = library && SUCCEEDED(library->Status()) && library->IsWarmLibrary();

    if (explicitCount > 0u) {
        alloc.coldWorkers = (std::clamp)(explicitCount, 1u, 64u);
        alloc.holdColdWorkers = alloc.coldWorkers;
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

    // Dynamic worker allocation bounded so background PSO compile/CacheLoad threads
    // never starve gameplay or main command-recording threads on multi-core hosts.
    if (envWorkers > 0u) {
        alloc.coldWorkers = envWorkers;
        alloc.holdColdWorkers = envWorkers;
    } else if (alloc.limitedHostRam) {
        alloc.coldWorkers = (std::clamp)(hw / 4u, 2u, 4u);
        alloc.holdColdWorkers = ComputeHoldColdWorkerCap(hw, alloc.coldWorkers);
    } else {
        alloc.coldWorkers = (std::clamp)(hw / 4u, 2u, 6u);
        alloc.holdColdWorkers = ComputeHoldColdWorkerCap(hw, alloc.coldWorkers);
    }

    alloc.screenWorkers = (hw > 4u) ? 2u : 1u;
    if (warmLib) {
        alloc.cacheLoadWorkers = (std::clamp)(hw / 6u, 2u, 4u);
    } else {
        alloc.cacheLoadWorkers = (std::clamp)(hw / 8u, 1u, 3u);
    }
    return alloc;
}

bool BoostingEnabled() noexcept
{
    if (ShouldBypassTranslatedEnvCache()) {
        return pso_internal::ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_PSO_WORKER_BOOST");
    }
    static const bool enabled =
        pso_internal::ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_PSO_WORKER_BOOST");
    return enabled;
}

bool EarlyComputePrefetchEnabled() noexcept
{
    if (ShouldBypassTranslatedEnvCache()) {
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

int BasePriorityForJob(
    bool isScreenWorker,
    bool isPhase1,
    PsoCompilePriority priority,
    bool menuPrewarmBoost = false) noexcept
{
    if (isScreenWorker) {
        return THREAD_PRIORITY_BELOW_NORMAL;
    }
    if (isPhase1) {
        return (priority == PsoCompilePriority::BackgroundPrewarm)
            ? THREAD_PRIORITY_BELOW_NORMAL
            : THREAD_PRIORITY_NORMAL;
    }
    if (priority == PsoCompilePriority::BackgroundPrewarm) {
        return menuPrewarmBoost ? THREAD_PRIORITY_BELOW_NORMAL : THREAD_PRIORITY_LOWEST;
    }
    return THREAD_PRIORITY_BELOW_NORMAL;
}

} // namespace

void RegisterPrimaryPsoTelemetry(
    const std::shared_ptr<TranslatedPipelineLibrary>& library,
    const std::shared_ptr<AsyncPsoCompiler>& compiler) noexcept
{
    auto& reg = GlobalPrimaryTelemetryRegistry();
    const std::lock_guard lock(reg.mutex);
    reg.library = library;
    reg.compiler = compiler;
}

void ClearPrimaryPsoTelemetryIf(
    const std::shared_ptr<TranslatedPipelineLibrary>& library,
    const std::shared_ptr<AsyncPsoCompiler>& compiler) noexcept
{
    if (!library || !compiler) {
        return;
    }
    auto& reg = GlobalPrimaryTelemetryRegistry();
    const std::lock_guard lock(reg.mutex);
    // Compare the published pair without taking strong refs or disturbing a newer owner.
    if (reg.library.owner_before(library) || library.owner_before(reg.library) ||
        reg.compiler.owner_before(compiler) || compiler.owner_before(reg.compiler)) {
        return;
    }
    reg.library.reset();
    reg.compiler.reset();
}

bool SnapshotPrimaryPsoTelemetry(
    PipelineLibraryTelemetry& outLib,
    PsoWorkerPoolTelemetry& outPool) noexcept
{
    outLib = {};
    outPool = {};
    std::shared_ptr<TranslatedPipelineLibrary> lib;
    std::shared_ptr<AsyncPsoCompiler> comp;
    {
        auto& reg = GlobalPrimaryTelemetryRegistry();
        const std::lock_guard lock(reg.mutex);
        lib = reg.library.lock();
        comp = reg.compiler.lock();
    }
    if (!lib && !comp) {
        return false;
    }
    if (lib) {
        outLib = lib->Telemetry();
    }
    if (comp) {
        outPool = comp->WorkerPoolTelemetry();
    }
    return true;
}

uint32_t ConfiguredFramePsoWaitBudgetMs() noexcept
{
    if (ShouldBypassTranslatedEnvCache()) {
        return pso_internal::ReadFramePsoWaitBudgetEnvMs();
    }
    static const uint32_t cached = pso_internal::ReadFramePsoWaitBudgetEnvMs();
    return cached;
}

uint32_t ConfiguredFrameComputePsoBudgetMs() noexcept
{
    if (ShouldBypassTranslatedEnvCache()) {
        return pso_internal::ReadClampedEnvMs(
            L"PC_COMPAT_D3D12_COMPUTE_PSO_BUDGET_MS", pso_internal::kDefaultFrameComputePsoBudgetMs);
    }
    static const uint32_t cached = pso_internal::ReadClampedEnvMs(
        L"PC_COMPAT_D3D12_COMPUTE_PSO_BUDGET_MS", pso_internal::kDefaultFrameComputePsoBudgetMs);
    return cached;
}

bool PrewarmComputePsoEnabled() noexcept
{
    if (ShouldBypassTranslatedEnvCache()) {
        return pso_internal::ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_PREWARM_COMPUTE");
    }
    static const bool cached =
        pso_internal::ReadDefaultEnabledEnvBool(L"PC_COMPAT_D3D12_PREWARM_COMPUTE");
    return cached;
}

namespace pso_internal {

struct ComputeIdleEvictHub final {
    using RegistryTrimFn = void (*)(
        void* ctx,
        std::vector<std::shared_ptr<LazyComputePsoHandle>>& outDropped) noexcept;

    static ComputeIdleEvictHub& Instance() noexcept
    {
        static auto* s_inst = new ComputeIdleEvictHub();
        return *s_inst;
    }

    void RegisterRegistry(void* implPtr, RegistryTrimFn fn) noexcept
    {
        if (!implPtr || !fn) return;
        try {
            const std::lock_guard lock(mutex_);
            registries_[implPtr] = fn;
        } catch (...) {
        }
    }

    void UnregisterRegistry(void* implPtr) noexcept
    {
        if (!implPtr) return;
        const std::lock_guard lock(mutex_);
        registries_.erase(implPtr);
    }

    // Zero-reload duplicate-ref hygiene: releases prefetchedByDevice refs once
    // RegisterLazy adopts the handle into shard.handles and prunes expired
    // handlesByEntry weak_ptrs, without wall-clock evicting live prewarmed CS PSOs.
    void TrimAdoptedPrefetched() noexcept
    {
        std::vector<std::shared_ptr<LazyComputePsoHandle>> droppedPrefetched;
        {
            const std::lock_guard lock(mutex_);
            for (const auto& [regPtr, trimFn] : registries_) {
                trimFn(regPtr, droppedPrefetched);
            }
        }
        droppedPrefetched.clear();
    }

private:
    std::mutex mutex_;
    std::unordered_map<void*, RegistryTrimFn> registries_;
};

} // namespace pso_internal

void NotifyPresentFrameEnd() noexcept
{
    const ULONGLONG nowMs = GetTickCount64();
    {
        const std::lock_guard lock(pso_internal::g_budgetWindowMutex);
        const auto now = Clock::now();
        pso_internal::g_normalGraphicsBudget.spentUs = 0ull;
        pso_internal::g_normalGraphicsBudget.lastMark = now;
        pso_internal::g_screenPassBudget.spentUs = 0ull;
        pso_internal::g_screenPassBudget.lastMark = now;
        pso_internal::g_computeCompileBudget.spentUs = 0ull;
        pso_internal::g_computeCompileBudget.lastMark = now;
        pso_internal::g_fallbackWindowSpentUs = 0ull;
        pso_internal::g_fallbackLastMark = now;
        pso_internal::g_fallbackWindowActive = false;
        pso_internal::g_fallbackRefreshesSincePresent = 0u;
        pso_internal::g_framePsoWaitLastResetMs = nowMs;
        pso_internal::g_hasPresentMark = true;
        pso_internal::g_lastPresentTime = now;
    }
    // Periodically (~5s) drop duplicate prefetched compute refs already adopted
    // into shard handles, then trim idle TranslatedPipelineLibrary state
    // (graphics LRU + dedup prune + dormant .psolib release) outside g_budgetWindowMutex.
    static std::atomic<ULONGLONG> s_lastIdleTrimCheckMs{0ull};
    constexpr ULONGLONG kIdleTrimCheckIntervalMs = 5000ull;
    ULONGLONG prevMs = s_lastIdleTrimCheckMs.load(std::memory_order_relaxed);
    if ((prevMs == 0ull || (nowMs > prevMs && (nowMs - prevMs) >= kIdleTrimCheckIntervalMs)) &&
        s_lastIdleTrimCheckMs.compare_exchange_strong(
            prevMs, nowMs, std::memory_order_acq_rel, std::memory_order_relaxed)) {
        pso_internal::ComputeIdleEvictHub::Instance().TrimAdoptedPrefetched();
        std::shared_ptr<TranslatedPipelineLibrary> lib;
        {
            auto& reg = GlobalPrimaryTelemetryRegistry();
            const std::lock_guard lock(reg.mutex);
            lib = reg.library.lock();
        }
        if (lib) {
            lib->TrimIdleState(false);
        }
    }
}

uint64_t RemainingFramePsoWaitBudgetUs(bool screenPassPriority) noexcept
{
    return pso_internal::RemainingBucketBudgetUs(
        screenPassPriority ? pso_internal::PsoBudgetBucket::ScreenPassGraphics
                           : pso_internal::PsoBudgetBucket::NormalGraphics);
}

void ConsumeFramePsoWaitBudgetUs(uint64_t elapsedUs, bool screenPassPriority) noexcept
{
    pso_internal::ConsumeBucketBudgetDirectUs(
        screenPassPriority ? pso_internal::PsoBudgetBucket::ScreenPassGraphics
                           : pso_internal::PsoBudgetBucket::NormalGraphics,
        elapsedUs);
}

namespace {

struct PrepareLoadOutcome {
    enum class Kind { Hit, Miss, InspectMiss, Failed };
    Kind kind = Kind::Miss;
    HRESULT hr = S_FALSE;
    PsoBuildPhaseCallbacks::Pipeline pso;
    bool fromDedup = false;
};

// Shared Phase 1 (prepare, timed) + Phase 2 (tryLoad) orchestration used by the
// synchronous executor, the sync submit branch, and the async phase1 runner.
// Compile, publish, key resolution, and queue transitions stay with callers.
// catchPhaseExceptions preserves the async runner's outer-catch contract.
PrepareLoadOutcome RunPrepareAndTryLoad(
    TranslatedPipelineLibrary* library,
    const PsoBuildPhaseCallbacks& phases,
    bool inspectOnly,
    bool catchPhaseExceptions)
{
    PrepareLoadOutcome outcome{};
    if (phases.prepare) {
        const auto prepStart = Clock::now();
        HRESULT prepHr = E_FAIL;
        if (catchPhaseExceptions) {
            try {
                prepHr = phases.prepare(library);
            } catch (const std::bad_alloc&) {
                prepHr = E_OUTOFMEMORY;
            } catch (...) {
                prepHr = E_FAIL;
            }
        } else {
            prepHr = phases.prepare(library);
        }
        if (library) {
            library->RecordPrepareUs(pso_internal::ElapsedUs(prepStart));
        }
        if (FAILED(prepHr)) {
            outcome.kind = PrepareLoadOutcome::Kind::Failed;
            outcome.hr = prepHr;
            return outcome;
        }
    }
    if (phases.tryLoad) {
        PsoBuildPhaseCallbacks::Pipeline pso;
        bool fromDedup = false;
        HRESULT loadHr = S_FALSE;
        if (catchPhaseExceptions) {
            try {
                loadHr = phases.tryLoad(library, pso, fromDedup);
            } catch (const std::bad_alloc&) {
                loadHr = E_OUTOFMEMORY;
            } catch (...) {
                loadHr = E_FAIL;
            }
        } else {
            loadHr = phases.tryLoad(library, pso, fromDedup);
        }
        if (SUCCEEDED(loadHr) && loadHr != S_FALSE && pso) {
            outcome.kind = PrepareLoadOutcome::Kind::Hit;
            outcome.hr = S_OK;
            outcome.pso = std::move(pso);
            outcome.fromDedup = fromDedup;
            return outcome;
        }
        if (FAILED(loadHr)) {
            outcome.kind = PrepareLoadOutcome::Kind::Failed;
            outcome.hr = loadHr;
            return outcome;
        }
    }
    if (inspectOnly) {
        outcome.kind = PrepareLoadOutcome::Kind::InspectMiss;
        outcome.hr = S_FALSE;
        return outcome;
    }
    if (!phases.compileAndStore) {
        outcome.kind = PrepareLoadOutcome::Kind::Failed;
        outcome.hr = E_INVALIDARG;
        return outcome;
    }
    outcome.kind = PrepareLoadOutcome::Kind::Miss;
    outcome.hr = S_FALSE;
    return outcome;
}

} // namespace

// ---------------------------------------------------------------------------
// Canonical 4-Phase Synchronous PSO Execution
// ---------------------------------------------------------------------------

HRESULT ExecutePsoBuildPhasesSync(
    TranslatedPipelineLibrary* library,
    const PsoBuildPhaseCallbacks& phases,
    bool inspectOnly) noexcept
try
{
    using Pipeline = PsoBuildPhaseCallbacks::Pipeline;
    if (!phases.prepare && !phases.tryLoad && !phases.compileAndStore) {
        return E_INVALIDARG;
    }
    auto invokePublish = [&](HRESULT hr, Pipeline pso, bool fromCache, bool fromDedup) noexcept {
        if (phases.publish) {
            try {
                phases.publish(hr, std::move(pso), fromCache, fromDedup);
            } catch (...) {
            }
        }
    };

    // Phases 1-2 via the shared prepare/load orchestration.
    PrepareLoadOutcome preLoad = RunPrepareAndTryLoad(library, phases, inspectOnly, true);
    Pipeline pso;
    switch (preLoad.kind) {
    case PrepareLoadOutcome::Kind::Hit:
        invokePublish(S_OK, std::move(preLoad.pso), /*fromCache=*/true, preLoad.fromDedup);
        return S_OK;
    case PrepareLoadOutcome::Kind::Failed:
        invokePublish(preLoad.hr, nullptr, false, false);
        return preLoad.hr;
    case PrepareLoadOutcome::Kind::InspectMiss:
        invokePublish(S_FALSE, nullptr, false, false);
        return S_FALSE;
    case PrepareLoadOutcome::Kind::Miss:
        break;
    }

    // Phase 3: CompileAndStore.
    pso_internal::ActiveCompileOutcome outcome{};
    pso_internal::ActiveCompileOutcome* const prevOutcome = pso_internal::g_activeCompileOutcome;
    pso_internal::g_activeCompileOutcome = &outcome;
    struct OutcomeResetGuard {
        pso_internal::ActiveCompileOutcome* prev = nullptr;
        ~OutcomeResetGuard() { pso_internal::g_activeCompileOutcome = prev; }
    } outcomeGuard{prevOutcome};

    const auto compileStart = Clock::now();
    HRESULT hr = E_FAIL;
    {
        const pso_internal::ScopedActiveColdPsoCompile activeGuard;
        try {
            hr = phases.compileAndStore(library, pso);
        } catch (const std::bad_alloc&) {
            hr = E_OUTOFMEMORY;
        } catch (...) {
            hr = E_FAIL;
        }
    }
    const uint64_t compileUs = pso_internal::ElapsedUs(compileStart);
    if (SUCCEEDED(hr) && !pso) {
        hr = E_FAIL;
    }
    if (FAILED(hr)) {
        pso.Reset();
    }
    if (library && !IsRetryablePsoCompileFailure(hr) && !outcome.resolvedFromCache) {
        library->RecordColdCompileUs(compileUs);
    }

    // Phase 4: Publish.
    invokePublish(hr, std::move(pso), outcome.resolvedFromCache, outcome.resolvedFromDedup);
    return hr;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

// ---------------------------------------------------------------------------
// AsyncPsoCompiler
// ---------------------------------------------------------------------------

struct AsyncPsoCompiler::Impl {
    struct Job;
    using Queue = std::list<std::shared_ptr<Job>>;
    using ColdCompileFn = std::function<HRESULT(Pipeline&)>;
    using PhasedCompletionFn = std::function<void(HRESULT, Pipeline, bool, bool)>;
    using Phase1RunnerFn = std::function<HRESULT(
        TranslatedPipelineLibrary*, Pipeline&, bool&, bool&, ColdCompileFn&, std::wstring&)>;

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
        // Original submission key, retained after a resolved-key rewrite so
        // promotion by submission key can still find this job.
        std::wstring submitKey;
        std::vector<std::array<uint8_t, 32>> shaderKeys;
        Phase1RunnerFn phase1;
        ColdCompileFn compile;
        std::vector<PhasedCompletionFn> completions;
        Queue::iterator position;
        QueueId queueId = QueueId::None;
        bool inPhase1 = false;
        bool inspectOnly = false;
        bool isScreenPass = false;
        bool heavyOrSlow = false;
        bool urgentDemand = false;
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
        bool resultFromCache = false;
        bool resultFromDedup = false;
    };

    struct OnceCompletion {
        std::once_flag once;
        PhasedCompletionFn fn;
        explicit OnceCompletion(PhasedCompletionFn f) : fn(std::move(f)) {}
        void Invoke(HRESULT hr, Pipeline built, bool fromCache, bool fromDedup) noexcept
        {
            std::call_once(once, [&] {
                if (fn) {
                    CompletePhased(fn, hr, std::move(built), fromCache, fromDedup);
                    fn = nullptr;
                }
            });
        }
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
    struct ShaderKeyHash {
        size_t operator()(const std::array<uint8_t, 32>& key) const noexcept
        {
            uint64_t h = 14695981039346656037ull;
            for (const uint8_t byte : key) {
                h ^= byte;
                h *= 1099511628211ull;
            }
            return static_cast<size_t>(h);
        }
    };
    // Shader digests of cold jobs currently executing, by digest -> worker count
    // of jobs using it. Guarded by mutex; inserted at cold pop, erased at finish.
    std::unordered_map<std::array<uint8_t, 32>, size_t, ShaderKeyHash> executingShaderKeys;
    std::vector<std::thread> workers;
    unsigned spawnedCacheWorkers = 0u;
    unsigned idleCacheWorkers = 0u;
    unsigned spawnedScreenWorkers = 0u;
    unsigned idleScreenWorkers = 0u;
    unsigned spawnedColdWorkers = 0u;
    unsigned spawnedHoldColdWorkers = 0u;
    unsigned idleColdWorkers = 0u;
    std::atomic<bool> menuPrewarmBoost{false};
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

        // Reserve thread slots without eagerly spawning idle OS worker threads at
        // device creation; workers and the periodic saver spawn on demand as jobs enqueue.
        const size_t totalThreads =
            static_cast<size_t>(alloc.cacheLoadWorkers) +
            static_cast<size_t>(alloc.holdColdWorkers) +
            static_cast<size_t>(alloc.screenWorkers);
        workers.reserve(totalThreads);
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

    static void CompletePhased(
        const PhasedCompletionFn& callback,
        HRESULT hr,
        Pipeline pso,
        bool fromCache,
        bool fromDedup) noexcept
    {
        if (callback) {
            try {
                callback(hr, std::move(pso), fromCache, fromDedup);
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
            // Warm cache serving lifts historical slow PSO throttling once the
            // pack cache is actively serving pipelines.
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
        const bool hasUrgentWait = (job.activeWaiters > 0u) || job.urgentDemand;
        if (job.inPhase1) {
            if (job.priority == PsoCompilePriority::High || job.isScreenPass || job.urgentDemand) {
                return hasUrgentWait ? QueueId::CacheHighWait : QueueId::CacheHigh;
            }
            if (job.priority == PsoCompilePriority::Normal) {
                return job.activeWaiters > 0u ? QueueId::CacheNormalWait : QueueId::CacheNormal;
            }
            return QueueId::CacheBackground;
        }
        if (job.priority == PsoCompilePriority::High || job.isScreenPass || job.urgentDemand) {
            return hasUrgentWait ? QueueId::ColdHighWait : QueueId::ColdHigh;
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
        if (job.queueId == QueueId::None) {
            return false;
        }
        auto& from = QueueForId(job.queueId);
        if (job.queueId == targetId) {
            if (!toFront || job.position == from.begin()) {
                return false;
            }
            from.splice(from.begin(), from, job.position);
            return true;
        }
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

    [[nodiscard]] size_t TotalCacheQueueDepthLocked() const noexcept
    {
        return cacheHighWaitQueue.size() + cacheHighQueue.size() +
            cacheNormalWaitQueue.size() + cacheNormalQueue.size() +
            cacheBackgroundQueue.size();
    }

    [[nodiscard]] size_t TotalColdQueueDepthLocked() const noexcept
    {
        return coldHighWaitQueue.size() + coldHighQueue.size() +
            coldNormalWaitQueue.size() + coldNormalQueue.size() +
            coldBackgroundQueue.size() + coldBackgroundSlowQueue.size();
    }

    [[nodiscard]] size_t TotalScreenQueueDepthLocked() const noexcept
    {
        return cacheHighWaitQueue.size() + cacheHighQueue.size() +
            coldHighWaitQueue.size() + coldHighQueue.size();
    }

    void EnsureWorkersForRoleLocked(WorkerRole role, size_t pendingCount)
    {
        if (stopping || pendingCount == 0u) {
            return;
        }
        if (role == WorkerRole::ColdCompile) {
            const bool boosted = menuPrewarmBoost.load(std::memory_order_acquire);
            const unsigned totalColdCap = boosted ? alloc.holdColdWorkers : alloc.coldWorkers;
            const unsigned totalSpawned = spawnedColdWorkers + spawnedHoldColdWorkers;
            if (totalSpawned >= totalColdCap || pendingCount <= static_cast<size_t>(idleColdWorkers)) {
                return;
            }
            const size_t deficit = pendingCount - static_cast<size_t>(idleColdWorkers);
            const size_t room = static_cast<size_t>(totalColdCap - totalSpawned);
            const size_t toSpawn = (std::min)(deficit, room);
            for (size_t i = 0u; i < toSpawn; ++i) {
                const bool holdOnly = (spawnedColdWorkers >= alloc.coldWorkers);
                try {
                    workers.emplace_back([this, holdOnly] { RunWorker(WorkerRole::ColdCompile, holdOnly); });
                    if (holdOnly) {
                        ++spawnedHoldColdWorkers;
                    } else {
                        ++spawnedColdWorkers;
                    }
                } catch (...) {
                    if (spawnedColdWorkers + spawnedHoldColdWorkers == 0u) {
                        throw;
                    }
                    break;
                }
            }
            return;
        }
        unsigned cap = 0u;
        unsigned* spawned = nullptr;
        unsigned* idle = nullptr;
        switch (role) {
        case WorkerRole::CacheLoad:
            cap = alloc.cacheLoadWorkers;
            spawned = &spawnedCacheWorkers;
            idle = &idleCacheWorkers;
            break;
        case WorkerRole::ScreenCritical:
        default:
            cap = alloc.screenWorkers;
            spawned = &spawnedScreenWorkers;
            idle = &idleScreenWorkers;
            break;
        }
        if (*spawned >= cap || pendingCount <= static_cast<size_t>(*idle)) {
            return;
        }
        const size_t deficit = pendingCount - static_cast<size_t>(*idle);
        const size_t room = static_cast<size_t>(cap - *spawned);
        const size_t toSpawn = (std::min)(deficit, room);
        for (size_t i = 0u; i < toSpawn; ++i) {
            try {
                workers.emplace_back([this, role] { RunWorker(role, false); });
                ++(*spawned);
            } catch (...) {
                // Keep going if at least one worker is already alive for this role.
                if (*spawned == 0u) {
                    throw;
                }
                break;
            }
        }
    }

    void EnsureWorkersForQueuedTargetLocked(QueueId targetId)
    {
        if (stopping || targetId == QueueId::None) {
            return;
        }
        const bool isPhase1Queue =
            targetId == QueueId::CacheHighWait ||
            targetId == QueueId::CacheHigh ||
            targetId == QueueId::CacheNormalWait ||
            targetId == QueueId::CacheNormal ||
            targetId == QueueId::CacheBackground;
        const bool isHighQueue =
            targetId == QueueId::CacheHighWait ||
            targetId == QueueId::CacheHigh ||
            targetId == QueueId::ColdHighWait ||
            targetId == QueueId::ColdHigh;
        if (isPhase1Queue) {
            if (alloc.cacheLoadWorkers > 0u) {
                EnsureWorkersForRoleLocked(WorkerRole::CacheLoad, TotalCacheQueueDepthLocked());
            } else {
                EnsureWorkersForRoleLocked(WorkerRole::ColdCompile, TotalCacheQueueDepthLocked());
            }
        } else {
            EnsureWorkersForRoleLocked(WorkerRole::ColdCompile, TotalColdQueueDepthLocked());
        }
        if (isHighQueue && alloc.screenWorkers > 0u) {
            try {
                EnsureWorkersForRoleLocked(WorkerRole::ScreenCritical, TotalScreenQueueDepthLocked());
            } catch (...) {
                // ScreenCritical is an accelerator lane; CacheLoad/ColdCompile still drains High queues.
            }
        }
    }

    void EnsureSaverStartedLocked() noexcept
    {
        if (stopping || saver.joinable() || !library || FAILED(library->Status())) {
            return;
        }
        try {
            saver = std::thread([this] { RunSaver(); });
        } catch (...) {
        }
    }

    [[nodiscard]] Queue::iterator FindEligibleColdLocked(
        Queue& q, bool allowHeavy, bool deferInFlightShaderDuplicates) noexcept
    {
        if (q.empty()) {
            return q.end();
        }
        constexpr size_t kMaxDeferScan = 256u;
        size_t scanned = 0u;
        for (auto it = q.begin(); it != q.end() && scanned < kMaxDeferScan; ++it, ++scanned) {
            const Job& candidate = **it;
            if (!allowHeavy && candidate.heavyOrSlow) {
                continue;
            }
            if (deferInFlightShaderDuplicates &&
                candidate.priority != PsoCompilePriority::High &&
                !candidate.isScreenPass && !candidate.urgentDemand) {
                bool shared = false;
                for (const auto& shaderKey : candidate.shaderKeys) {
                    if (executingShaderKeys.find(shaderKey) != executingShaderKeys.end()) {
                        shared = true;
                        break;
                    }
                }
                if (shared) {
                    continue;
                }
            }
            return it;
        }
        return q.end();
    }

    void NoteColdJobStartedLocked(const std::shared_ptr<Job>& job) noexcept
    {
        if (!job) {
            return;
        }
        for (const auto& shaderKey : job->shaderKeys) {
            ++executingShaderKeys[shaderKey];
        }
    }

    [[nodiscard]] bool CanStartHeavyColdLocked(bool isForeground) const noexcept
    {
        const bool boosted = menuPrewarmBoost.load(std::memory_order_acquire);
        const unsigned activeColdCap = boosted ? alloc.holdColdWorkers : alloc.coldWorkers;
        if (!ShouldThrottleSlowLocked() || activeColdCap <= 1u) {
            return true;
        }
        if (isForeground) {
            const size_t cap = commitPressure
                ? size_t{1u}
                : (boosted ? (std::max)(maxColdHeavyForeground, static_cast<size_t>(activeColdCap / 2u))
                           : maxColdHeavyForeground);
            return activeColdHeavyWorkers < cap;
        }
        const size_t bgHeavyCap = commitPressure
            ? size_t{1u}
            : (boosted ? (std::max)(size_t{1u}, static_cast<size_t>(activeColdCap / 2u))
                       : maxColdHeavyBackground);
        return activeColdHeavyWorkers < bgHeavyCap;
    }

    [[nodiscard]] size_t EffectiveColdConcurrencyCapLocked() const noexcept
    {
        const unsigned activeColdCap = menuPrewarmBoost.load(std::memory_order_acquire)
            ? alloc.holdColdWorkers
            : alloc.coldWorkers;
        if (commitPressure) {
            return allowCriticalDuringCommitPressure ? size_t{1u} : size_t{0u};
        }
        if (moderateMemoryPressure && activeColdCap > 2u) {
            return (std::max)(size_t{2u}, static_cast<size_t>(activeColdCap / 2u));
        }
        return static_cast<size_t>(activeColdCap);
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
                    NoteColdJobStartedLocked(j);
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
        auto popCold = [&](Queue& q, bool allowHeavy, bool deferInFlightShaderDuplicates) noexcept -> std::shared_ptr<Job> {
            auto it = FindEligibleColdLocked(q, allowHeavy, deferInFlightShaderDuplicates);
            if (it == q.end()) {
                return nullptr;
            }
            auto j = std::move(*it);
            q.erase(it);
            j->queueId = QueueId::None;
            NoteColdJobStartedLocked(j);
            return j;
        };

        // Jobs in coldHighWaitQueue are actively awaited or urgently demanded
        // by a draw/dispatch/indirect command; never let background/normal slow
        // throttling bypass them in favor of background prewarm.
        if (auto j = popFront(coldHighWaitQueue)) {
            NoteColdJobStartedLocked(j);
            ++activeColdWorkers;
            outCountedCold = true;
            if (j->heavyOrSlow) { ++activeColdHeavyWorkers; outCountedHeavy = true; }
            return j;
        }
        if (auto j = popCold(coldHighQueue, allowHeavyFg, false)) {
            ++activeColdWorkers;
            outCountedCold = true;
            if (j->heavyOrSlow) { ++activeColdHeavyWorkers; outCountedHeavy = true; }
            return j;
        }
        if (!commitPressure) {
            if (auto j = popCold(coldNormalWaitQueue, allowHeavyFg, true)) {
                ++activeColdWorkers;
                outCountedCold = true;
                if (j->heavyOrSlow) { ++activeColdHeavyWorkers; outCountedHeavy = true; }
                return j;
            }
            if (auto j = popCold(coldNormalQueue, allowHeavyFg, true)) {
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
                std::shared_ptr<Job> j = popCold(coldBackgroundQueue, allowHeavyBg, true);
                if (!j && allowHeavyBg) {
                    j = popCold(coldBackgroundSlowQueue, true, true);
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

    HRESULT ExecuteColdCompile(
        const std::wstring& key,
        const ColdCompileFn& compile,
        Pipeline& pso,
        bool& outFromCache,
        bool& outFromDedup) noexcept
    {
        outFromCache = false;
        outFromDedup = false;
        const auto start = Clock::now();
        HRESULT hr = E_FAIL;
        pso_internal::ActiveCompileOutcome outcome{};
        pso_internal::ActiveCompileOutcome* const prevOutcome = pso_internal::g_activeCompileOutcome;
        pso_internal::g_activeCompileOutcome = &outcome;
        struct OutcomeResetGuard {
            pso_internal::ActiveCompileOutcome* prev = nullptr;
            ~OutcomeResetGuard() { pso_internal::g_activeCompileOutcome = prev; }
        } outcomeGuard{prevOutcome};
        {
            const pso_internal::ScopedActiveColdPsoCompile activeGuard;
            try {
                hr = compile(pso);
            } catch (const std::bad_alloc&) {
                hr = E_OUTOFMEMORY;
            } catch (...) {
                hr = E_FAIL;
            }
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
        outFromCache = outcome.resolvedFromCache;
        outFromDedup = outcome.resolvedFromDedup;
        if (library && !IsRetryablePsoCompileFailure(hr) && !outcome.resolvedFromCache) {
            library->RecordColdCompileUs(pso_internal::ElapsedUs(start));
            if (pso && outcome.storedLibrary != library.get()) {
                (void)library->StorePipeline(key.c_str(), pso.Get());
            }
        }
        return hr;
    }

    void FinishJob(
        const std::shared_ptr<Job>& job,
        HRESULT hr,
        Pipeline pso,
        bool fromCache,
        bool fromDedup) noexcept
    {
        std::vector<PhasedCompletionFn> pendingCompletions;
        bool releasedShaderKeys = false;
        {
            const std::lock_guard lock(mutex);
            const auto it = jobs.find(job->key);
            if (it != jobs.end() && it->second == job) {
                jobs.erase(it);
            }
            for (const auto& shaderKey : job->shaderKeys) {
                const auto kit = executingShaderKeys.find(shaderKey);
                if (kit != executingShaderKeys.end() && --kit->second == 0u) {
                    executingShaderKeys.erase(kit);
                    releasedShaderKeys = true;
                }
            }
            pendingCompletions.swap(job->completions);
        }
        if (releasedShaderKeys) {
            workChanged.notify_all();
        }
        for (const auto& completion : pendingCompletions) {
            CompletePhased(completion, hr, pso, fromCache, fromDedup);
        }
        {
            const std::lock_guard doneLock(job->doneMutex);
            job->resultHr = hr;
            job->resultPso = std::move(pso);
            job->resultFromCache = fromCache;
            job->resultFromDedup = fromDedup;
            job->finished = true;
        }
        job->doneCv.notify_all();
    }

    void RunWorker(WorkerRole role, bool isHoldOnlyWorker)
    {
        // Make host CPU samples attributable to the scheduler lane that owns the thread.
        using SetDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);
        static const auto setDescription = reinterpret_cast<SetDescription>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"));
        if (setDescription) {
            PCWSTR description = isHoldOnlyWorker
                ? L"BoxPCXS PSO Menu Prewarm"
                : L"BoxPCXS PSO Cold Compile";
            if (role == WorkerRole::CacheLoad) {
                description = L"BoxPCXS PSO Cache Load";
            } else if (role == WorkerRole::ScreenCritical) {
                description = L"BoxPCXS PSO Screen Critical";
            }
            (void)setDescription(GetCurrentThread(), description);
        }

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
                    if (isHoldOnlyWorker && !menuPrewarmBoost.load(std::memory_order_acquire)) {
                        if (spawnedHoldColdWorkers > 0u) {
                            --spawnedHoldColdWorkers;
                        }
                        return;
                    }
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
                            role == WorkerRole::ScreenCritical, isPhase1, job->priority,
                            menuPrewarmBoost.load(std::memory_order_acquire));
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
                            if (isHoldOnlyWorker && spawnedHoldColdWorkers > 0u) {
                                --spawnedHoldColdWorkers;
                            }
                            return;
                        }
                    }
                    unsigned& roleIdle = (role == WorkerRole::CacheLoad) ? idleCacheWorkers
                        : ((role == WorkerRole::ScreenCritical) ? idleScreenWorkers : idleColdWorkers);
                    struct IdleGuard {
                        unsigned& count;
                        explicit IdleGuard(unsigned& c) noexcept : count(c) { ++count; }
                        ~IdleGuard() noexcept { --count; }
                    } idleGuard{roleIdle};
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
                return job->activeWaiters > 0u || job->urgentDemand;
            }();
            SetThreadPriority(GetCurrentThread(),
                              hasActiveWaiter ? THREAD_PRIORITY_NORMAL : basePrio);

            if (isPhase1) {
                Pipeline pso;
                bool fromCache = false;
                bool fromDedup = false;
                ColdCompileFn coldCompile;
                std::wstring resolvedColdKey;
                HRESULT phase1Hr = E_FAIL;
                try {
                    phase1Hr = job->phase1(
                        library.get(), pso, fromCache, fromDedup, coldCompile, resolvedColdKey);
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
                    bool transitionSpawnFailed = false;
                    bool coalescedToExisting = false;
                    bool notifyPromotedExisting = false;
                    std::shared_ptr<Job> promotedRunningExisting;
                    {
                        const std::lock_guard lock(mutex);
                        job->phase1 = nullptr;
                        job->compile = std::move(coldCompile);
                        job->inPhase1 = false;
                        if (stopping && job->priority == PsoCompilePriority::BackgroundPrewarm) {
                            transitionCancelled = true;
                        } else {
                            if (!resolvedColdKey.empty() &&
                                resolvedColdKey.find(L'\0') == std::wstring::npos &&
                                resolvedColdKey != job->key) {
                                const auto existingIt = jobs.find(resolvedColdKey);
                                if (existingIt != jobs.end() && existingIt->second &&
                                    existingIt->second != job) {
                                    // Coalesce onto the already in-flight canonical job instead of
                                    // running a duplicate native PSO compile.
                                    auto existing = existingIt->second;
                                    const auto selfIt = jobs.find(job->key);
                                    if (selfIt != jobs.end() && selfIt->second == job) {
                                        jobs.erase(selfIt);
                                    }
                                    job->compile = nullptr;
                                    if (job->priority > existing->priority) {
                                        existing->priority = job->priority;
                                    }
                                    if (job->isScreenPass) {
                                        existing->isScreenPass = true;
                                    }
                                    if (job->urgentDemand || job->activeWaiters > 0u) {
                                        existing->urgentDemand = true;
                                    }
                                    const bool promoteUrgent =
                                        existing->urgentDemand || existing->priority == PsoCompilePriority::High;
                                    if (existing->queueId != QueueId::None) {
                                        const QueueId desired = TargetQueueIdForJobLocked(*existing);
                                        if (static_cast<uint8_t>(desired) > static_cast<uint8_t>(existing->queueId) ||
                                            (promoteUrgent &&
                                             static_cast<uint8_t>(desired) >= static_cast<uint8_t>(existing->queueId))) {
                                            notifyPromotedExisting =
                                                MoveQueuedJobLocked(*existing, desired, promoteUrgent);
                                            try {
                                                EnsureWorkersForQueuedTargetLocked(desired);
                                            } catch (...) {
                                            }
                                        }
                                    } else if (job->urgentDemand || job->priority == PsoCompilePriority::High) {
                                        promotedRunningExisting = existing;
                                    }
                                    existing->completions.push_back(
                                        [this, coalescedJob = job](
                                            HRESULT hr, Pipeline built, bool hitCache, bool hitDedup) {
                                            FinishJob(coalescedJob, hr, std::move(built), hitCache, hitDedup);
                                        });
                                    coalescedToExisting = true;
                                    if (library) {
                                        library->RecordInFlightCoalesced();
                                    }
                                } else {
                                    // Rekey in place using node extraction so subsequent foreground
                                    // demands for resolvedColdKey coalesce and promote this job.
                                    std::wstring newMapKey = resolvedColdKey;
                                    auto node = jobs.extract(job->key);
                                    job->key = std::move(resolvedColdKey);
                                    if (node) {
                                        node.key() = std::move(newMapKey);
                                        jobs.insert(std::move(node));
                                    } else {
                                        jobs.emplace(job->key, job);
                                    }
                                }
                            }
                            if (!coalescedToExisting) {
                                const QueueId nextQ = TargetQueueIdForJobLocked(*job);
                                EnqueueJobLocked(job, nextQ, /*toFront=*/job->urgentDemand);
                                EnsureSaverStartedLocked();
                                try {
                                    EnsureWorkersForQueuedTargetLocked(nextQ);
                                } catch (...) {
                                    const bool highServedByScreen =
                                        (nextQ == QueueId::ColdHighWait || nextQ == QueueId::ColdHigh) &&
                                        spawnedScreenWorkers > 0u;
                                    if (spawnedColdWorkers == 0u && !highServedByScreen) {
                                        QueueForId(nextQ).erase(job->position);
                                        job->queueId = QueueId::None;
                                        transitionSpawnFailed = true;
                                    }
                                }
                            }
                        }
                    }
                    if (transitionCancelled) {
                        FinishJob(job, HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS), nullptr, false, false);
                    } else if (transitionSpawnFailed) {
                        FinishJob(job, E_OUTOFMEMORY, nullptr, false, false);
                    } else if (!coalescedToExisting) {
                        workChanged.notify_all();
                    } else {
                        if (notifyPromotedExisting) {
                            workChanged.notify_all();
                        }
                        if (promotedRunningExisting) {
                            BoostJobWorkerIfRunning(*promotedRunningExisting, true);
                        }
                    }
                } else if (phase1Hr == S_FALSE && !coldCompile && job->inspectOnly) {
                    FinishJob(job, S_FALSE, nullptr, false, false);
                    workChanged.notify_one();
                } else {
                    if (SUCCEEDED(phase1Hr) && !pso) {
                        phase1Hr = E_FAIL;
                    }
                    if (FAILED(phase1Hr)) {
                        pso.Reset();
                        fromCache = false;
                        fromDedup = false;
                    }
                    FinishJob(job, phase1Hr, std::move(pso), fromCache, fromDedup);
                    workChanged.notify_one();
                }
                continue;
            }

            // Phase 2: Real Cold Compile execution.
            Pipeline pso;
            bool fromCache = false;
            bool fromDedup = false;
            const HRESULT hr = ExecuteColdCompile(job->key, job->compile, pso, fromCache, fromDedup);
            job->executingThreadId.store(0u, std::memory_order_release);
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            {
                const std::lock_guard lock(mutex);
                if (countedCold && activeColdWorkers > 0u) --activeColdWorkers;
                if (countedColdBg && activeColdBackgroundWorkers > 0u) --activeColdBackgroundWorkers;
                if (countedHeavy && activeColdHeavyWorkers > 0u) --activeColdHeavyWorkers;
            }
            FinishJob(job, hr, std::move(pso), fromCache, fromDedup);
            workChanged.notify_all();
        }
    }

    void RunSaver()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        constexpr auto kBusyDeferInterval = std::chrono::seconds(5);
        constexpr auto kMaxBusyDeferral = std::chrono::seconds(20);
        auto nextLibrarySave = Clock::now() + pso_internal::kDefaultLibrarySaveInterval;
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
                nextLibrarySave = now + pso_internal::kDefaultLibrarySaveInterval;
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
        Pipeline& outPso,
        bool& outFromCache,
        bool& outFromDedup) noexcept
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
                    if (job->activeWaiters == 0u && !job->urgentDemand) {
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
                    outFromCache = waitJob->resultFromCache;
                    outFromDedup = waitJob->resultFromDedup;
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
                    outFromCache = waitJob->resultFromCache;
                    outFromDedup = waitJob->resultFromDedup;
                }
            }
        }
        if (!finished) {
            const std::lock_guard doneLock(waitJob->doneMutex);
            finished = waitJob->finished;
            if (finished) {
                outHr = waitJob->resultHr;
                outPso = waitJob->resultPso;
                outFromCache = waitJob->resultFromCache;
                outFromDedup = waitJob->resultFromDedup;
            }
        }
        cleanup.finished = finished;
        return finished ? S_OK : S_FALSE;
    }

    // Shared async enqueue / in-flight coalescing / bounded-wait path for SubmitPhased.
    HRESULT EnqueueOrCoalesceAsyncJob(
        std::wstring key,
        Phase1RunnerFn phase1,
        PhasedCompletionFn completion,
        const PsoBuildExecutionOptions& options)
    {
        const bool wantWait =
            (options.waitTimeoutMs > 0u && options.priority != PsoCompilePriority::BackgroundPrewarm);
        const bool isUrgent = options.isUrgentDemand;
        const bool isHigh = (options.priority == PsoCompilePriority::High) || options.isScreenPass || isUrgent;
        std::shared_ptr<OnceCompletion> once = wantWait
            ? std::make_shared<OnceCompletion>(std::move(completion))
            : nullptr;

        std::shared_ptr<Job> job;
        std::shared_ptr<Job> boostRunningJob;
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
                        [once](HRESULT hr, Pipeline built, bool fromCache, bool fromDedup) {
                            once->Invoke(hr, std::move(built), fromCache, fromDedup);
                        });
                } else if (completion) {
                    job->completions.push_back(std::move(completion));
                }
                if (options.priority > job->priority) {
                    job->priority = options.priority;
                }
                if (isHigh) {
                    job->isScreenPass = true;
                }
                if (isUrgent) {
                    job->urgentDemand = true;
                }
                if (wantWait) {
                    ++job->activeWaiters;
                }
                if (job->queueId != QueueId::None) {
                    const QueueId desired = TargetQueueIdForJobLocked(*job);
                    if (static_cast<uint8_t>(desired) > static_cast<uint8_t>(job->queueId) ||
                        ((isHigh || isUrgent) &&
                         static_cast<uint8_t>(desired) >= static_cast<uint8_t>(job->queueId))) {
                        notifyAll = MoveQueuedJobLocked(*job, desired, isHigh || isUrgent);
                        try {
                            EnsureWorkersForQueuedTargetLocked(desired);
                        } catch (...) {
                        }
                    }
                } else if (!wantWait && (isUrgent || isHigh)) {
                    boostRunningJob = job;
                }
            } else {
                job = std::make_shared<Job>();
                job->key = std::move(key);
                job->submitKey = job->key;
                job->phase1 = std::move(phase1);
                job->inPhase1 = true;
                job->inspectOnly = options.inspectOnly;
                job->priority = options.priority;
                job->isScreenPass = isHigh;
                job->heavyOrSlow = options.isHeavyOrSlow;
                job->shaderKeys = options.shaderKeys;
                job->urgentDemand = isUrgent;
                job->activeWaiters = wantWait ? 1u : 0u;
                if (once) {
                    job->completions.push_back(
                        [once](HRESULT hr, Pipeline built, bool fromCache, bool fromDedup) {
                            once->Invoke(hr, std::move(built), fromCache, fromDedup);
                        });
                } else if (completion) {
                    job->completions.push_back(std::move(completion));
                }
                const auto entry = jobs.emplace(job->key, job).first;
                try {
                    const QueueId qId = TargetQueueIdForJobLocked(*job);
                    EnqueueJobLocked(job, qId, /*toFront=*/isUrgent);
                    EnsureWorkersForQueuedTargetLocked(qId);
                } catch (...) {
                    if (job->queueId != QueueId::None) {
                        QueueForId(job->queueId).erase(job->position);
                        job->queueId = QueueId::None;
                    }
                    jobs.erase(entry);
                    throw;
                }
                notifyAll = true;
            }
        }
        if (notifyAll) {
            workChanged.notify_all();
        }
        if (boostRunningJob) {
            BoostJobWorkerIfRunning(*boostRunningJob, true);
        }
        if (wantWait) {
            HRESULT waitHr = E_FAIL;
            Pipeline waitPso;
            bool waitFromCache = false;
            bool waitFromDedup = false;
            const HRESULT wr = WaitOnJobBounded(
                job, isHigh, options.waitTimeoutMs, waitHr, waitPso, waitFromCache, waitFromDedup);
            if (wr == S_OK) {
                once->Invoke(waitHr, std::move(waitPso), waitFromCache, waitFromDedup);
                return S_OK;
            }
        }
        return S_FALSE;
    }

    // Shared sync coalescing / inline-reservation helper for SubmitPhased(sync=true).
    HRESULT TryCoalesceOrReserveSyncJob(
        std::wstring& key,
        std::shared_ptr<Job>& outWaitJob,
        std::shared_ptr<Job>& outInlineJob)
    {
        bool notifyPromoted = false;
        {
            const std::lock_guard lock(mutex);
            if (stopping) {
                return HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS);
            }
            const auto existing = jobs.find(key);
            if (existing != jobs.end()) {
                outWaitJob = existing->second;
                outWaitJob->priority = PsoCompilePriority::High;
                outWaitJob->isScreenPass = true;
                ++outWaitJob->activeWaiters;
                if (outWaitJob->queueId != QueueId::None) {
                    const QueueId target = TargetQueueIdForJobLocked(*outWaitJob);
                    notifyPromoted = MoveQueuedJobLocked(*outWaitJob, target, /*toFront=*/true);
                    try {
                        EnsureWorkersForQueuedTargetLocked(target);
                    } catch (...) {
                    }
                }
            } else {
                outInlineJob = std::make_shared<Job>();
                outInlineJob->key = std::move(key);
                outInlineJob->submitKey = outInlineJob->key;
                outInlineJob->queueId = QueueId::None;
                outInlineJob->priority = PsoCompilePriority::High;
                outInlineJob->isScreenPass = true;
                jobs.emplace(outInlineJob->key, outInlineJob);
            }
        }
        if (notifyPromoted) {
            workChanged.notify_all();
        }
        return S_OK;
    }

    void WaitOnSyncCoalescedJob(
        const std::shared_ptr<Job>& waitJob,
        const PhasedCompletionFn& completion) noexcept
    {
        if (library) {
            library->RecordInFlightCoalesced();
        }
        BoostJobWorkerIfRunning(*waitJob, true);
        struct SyncWaiterCleanupGuard {
            Impl& owner;
            const std::shared_ptr<Job>& job;
            ~SyncWaiterCleanupGuard()
            {
                bool shouldLower = false;
                {
                    const std::lock_guard lock(owner.mutex);
                    if (job->activeWaiters > 0u) {
                        --job->activeWaiters;
                    }
                    shouldLower = (job->activeWaiters == 0u);
                }
                if (shouldLower) {
                    owner.BoostJobWorkerIfRunning(*job, false);
                }
            }
        } waiterCleanup{*this, waitJob};
        HRESULT waitHr = E_FAIL;
        Pipeline waitPso;
        bool waitFromCache = false;
        bool waitFromDedup = false;
        {
            std::unique_lock doneLock(waitJob->doneMutex);
            waitJob->doneCv.wait(doneLock, [&] { return waitJob->finished; });
            waitHr = waitJob->resultHr;
            waitPso = waitJob->resultPso;
            waitFromCache = waitJob->resultFromCache;
            waitFromDedup = waitJob->resultFromDedup;
        }
        CompletePhased(completion, waitHr, std::move(waitPso), waitFromCache, waitFromDedup);
    }

    HRESULT SubmitPhasedInternal(
        std::wstring key,
        PsoBuildPhaseCallbacks phases,
        const PsoBuildExecutionOptions& options)
    {
        if (key.empty() || key.find(L'\0') != std::wstring::npos ||
            (!phases.prepare && !phases.tryLoad && !phases.compileAndStore) ||
            (!options.inspectOnly && !phases.compileAndStore && !phases.tryLoad)) {
            return E_INVALIDARG;
        }
        if (!TryEnterSubmission()) {
            return HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS);
        }
        const SubmissionGuard guard{*this};

        if (options.sync) {
            std::shared_ptr<Job> waitJob;
            std::shared_ptr<Job> inlineJob;
            const HRESULT resHr = TryCoalesceOrReserveSyncJob(key, waitJob, inlineJob);
            if (FAILED(resHr)) {
                return resHr;
            }
            if (waitJob) {
                WaitOnSyncCoalescedJob(waitJob, phases.publish);
                return S_OK;
            }
            struct InlineJobCleanupGuard {
                Impl& owner;
                std::shared_ptr<Job>& job;
                bool finished = false;
                ~InlineJobCleanupGuard()
                {
                    if (!finished && job) {
                        owner.FinishJob(job, E_FAIL, nullptr, false, false);
                    }
                }
            } inlineGuard{*this, inlineJob, false};

            auto finishInline = [&](HRESULT hr, Pipeline built, bool fromCache, bool fromDedup) {
                inlineGuard.finished = true;
                FinishJob(inlineJob, hr, built, fromCache, fromDedup);
                CompletePhased(phases.publish, hr, std::move(built), fromCache, fromDedup);
            };

            // Phases 1-2 via the shared prepare/load orchestration.
            PrepareLoadOutcome preLoad = RunPrepareAndTryLoad(library.get(), phases, options.inspectOnly, true);
            Pipeline pso;
            bool fromDedup = false;
            switch (preLoad.kind) {
            case PrepareLoadOutcome::Kind::Hit:
                finishInline(S_OK, std::move(preLoad.pso), /*fromCache=*/true, preLoad.fromDedup);
                return S_OK;
            case PrepareLoadOutcome::Kind::Failed:
                finishInline(preLoad.hr, nullptr, false, false);
                return S_OK;
            case PrepareLoadOutcome::Kind::InspectMiss:
                finishInline(S_FALSE, nullptr, false, false);
                return S_OK;
            case PrepareLoadOutcome::Kind::Miss:
                break;
            }

            // Phase 3: CompileAndStore -> Phase 4: Publish.
            bool fromCache = false;
            const HRESULT hr = ExecuteColdCompile(
                inlineJob->key,
                [&](Pipeline& outPso) -> HRESULT {
                    return phases.compileAndStore(library.get(), outPso);
                },
                pso,
                fromCache,
                fromDedup);
            if (SUCCEEDED(hr) && !fromCache) {
                const std::lock_guard lock(mutex);
                EnsureSaverStartedLocked();
            }
            finishInline(hr, std::move(pso), fromCache, fromDedup);
            return S_OK;
        }

        // Async 4-phase path: CacheLoad lane runs Phase 1 (Prepare) + Phase 2 (TryLoad);
        // genuine misses transition to ColdCompile lane for Phase 2 recheck + Phase 3 (CompileAndStore).
        auto sharedPhases = std::make_shared<PsoBuildPhaseCallbacks>(std::move(phases));
        PhasedCompletionFn publishFn = std::move(sharedPhases->publish);
        const bool inspectOnly = options.inspectOnly;
        Phase1RunnerFn phase1Runner =
            [sharedPhases, inspectOnly](
                TranslatedPipelineLibrary* activeLib,
                Pipeline& outPso,
                bool& outFromCache,
                bool& outFromDedup,
                ColdCompileFn& outColdCompile,
                std::wstring& outResolvedColdKey) -> HRESULT {
            outFromCache = false;
            outFromDedup = false;
            outResolvedColdKey.clear();
            PrepareLoadOutcome preLoad = RunPrepareAndTryLoad(activeLib, *sharedPhases, inspectOnly, false);
            switch (preLoad.kind) {
            case PrepareLoadOutcome::Kind::Hit:
                outPso = std::move(preLoad.pso);
                outFromCache = true;
                outFromDedup = preLoad.fromDedup;
                return S_OK;
            case PrepareLoadOutcome::Kind::Failed:
                return preLoad.hr;
            case PrepareLoadOutcome::Kind::InspectMiss:
                return S_FALSE;
            case PrepareLoadOutcome::Kind::Miss:
                break;
            }
            if (sharedPhases->resolveColdKey) {
                outResolvedColdKey = sharedPhases->resolveColdKey();
            }
            outColdCompile =
                [sharedPhases, activeLib](Pipeline& coldOutPso) -> HRESULT {
                // Recheck cache in case another identical PSO compiled while queued.
                if (sharedPhases->tryLoad) {
                    bool recheckDedup = false;
                    const HRESULT recheckHr =
                        sharedPhases->tryLoad(activeLib, coldOutPso, recheckDedup);
                    if (SUCCEEDED(recheckHr) && recheckHr != S_FALSE && coldOutPso) {
                        if (pso_internal::g_activeCompileOutcome) {
                            pso_internal::g_activeCompileOutcome->resolvedFromCache = true;
                            pso_internal::g_activeCompileOutcome->resolvedFromDedup = recheckDedup;
                        }
                        return S_OK;
                    }
                    if (FAILED(recheckHr)) {
                        return recheckHr;
                    }
                    coldOutPso.Reset();
                }
                return sharedPhases->compileAndStore(activeLib, coldOutPso);
            };
            return S_FALSE;
        };

        return EnqueueOrCoalesceAsyncJob(
            std::move(key), std::move(phase1Runner), std::move(publishFn), options);
    }

    bool PriorityPromoteAtLeast(const std::wstring& key, PsoCompilePriority minPriority) noexcept
    {
        std::shared_ptr<Job> runningJob;
        bool moved = false;
        {
            const std::lock_guard lock(mutex);
            auto it = jobs.find(key);
            if (it == jobs.end()) {
                for (auto scan = jobs.begin(); scan != jobs.end(); ++scan) {
                    if (scan->second && scan->second->submitKey == key) {
                        it = scan;
                        break;
                    }
                }
            }
            if (it == jobs.end() || !it->second) {
                return false;
            }
            auto& job = *it->second;
            if (minPriority > job.priority) {
                job.priority = minPriority;
            }
            const bool urgent = (minPriority == PsoCompilePriority::High);
            if (urgent) {
                job.isScreenPass = true;
                job.urgentDemand = true;
            }
            if (job.queueId != QueueId::None) {
                const QueueId desired = TargetQueueIdForJobLocked(job);
                if (static_cast<uint8_t>(desired) > static_cast<uint8_t>(job.queueId) ||
                    (urgent && static_cast<uint8_t>(desired) >= static_cast<uint8_t>(job.queueId))) {
                    moved = MoveQueuedJobLocked(job, desired, urgent);
                    try {
                        EnsureWorkersForQueuedTargetLocked(desired);
                    } catch (...) {
                    }
                }
            } else if (urgent) {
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
            auto it = jobs.find(key);
            if (it == jobs.end()) {
                for (auto scan = jobs.begin(); scan != jobs.end(); ++scan) {
                    if (scan->second && scan->second->submitKey == key) {
                        it = scan;
                        break;
                    }
                }
            }
            if (it != jobs.end()) {
                target = it->second;
            }
        }
        if (target) {
            BoostJobWorkerIfRunning(*target, boostUp);
        }
    }

    void SetMenuPrewarmBoost(bool active) noexcept
    {
        const bool prev = menuPrewarmBoost.exchange(active, std::memory_order_acq_rel);
        if (prev == active) {
            return;
        }
        {
            const std::lock_guard lock(mutex);
            if (active && !stopping) {
                try {
                    const size_t coldPending = TotalColdQueueDepthLocked();
                    if (coldPending > 0u) {
                        EnsureWorkersForRoleLocked(WorkerRole::ColdCompile, coldPending);
                    }
                } catch (...) {
                }
            }
        }
        workChanged.notify_all();
    }

    [[nodiscard]] bool IsMenuPrewarmBoostActive() const noexcept
    {
        return menuPrewarmBoost.load(std::memory_order_acquire);
    }

    PsoWorkerPoolTelemetry SnapshotTelemetry() noexcept
    {
        PsoWorkerPoolTelemetry t{};
        t.cacheLoadWorkers = alloc.cacheLoadWorkers;
        t.coldCompileWorkers = menuPrewarmBoost.load(std::memory_order_acquire)
            ? alloc.holdColdWorkers
            : alloc.coldWorkers;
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
                coldHighWaitQueue.size() + coldHighQueue.size() +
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
                // If any foreground Phase 1 job is still executing and may miss into
                // Phase 2 cold compile before exit, ensure at least one ColdCompile
                // worker exists before releasing mutex and joining workers.
                if (!jobs.empty() && spawnedColdWorkers == 0u && alloc.coldWorkers > 0u) {
                    try {
                        workers.emplace_back([this] { RunWorker(WorkerRole::ColdCompile, false); });
                        ++spawnedColdWorkers;
                    } catch (...) {
                    }
                }
            }
            workChanged.notify_all();
            lifecycleChanged.notify_all();

            for (auto& bg : cancelledBg) {
                std::vector<PhasedCompletionFn> comps;
                comps.swap(bg->completions);
                for (const auto& c : comps) {
                    CompletePhased(
                        c, HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS), nullptr, false, false);
                }
                {
                    const std::lock_guard doneLock(bg->doneMutex);
                    bg->resultHr = HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS);
                    bg->resultFromCache = false;
                    bg->resultFromDedup = false;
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

HRESULT AsyncPsoCompiler::SubmitPhased(std::wstring key, PsoBuildPhaseCallbacks phases,
                                       const PsoBuildExecutionOptions& options) noexcept
try
{
    return impl_->SubmitPhasedInternal(std::move(key), std::move(phases), options);
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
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

void AsyncPsoCompiler::SetMenuPrewarmBoost(bool active) noexcept
{
    impl_->SetMenuPrewarmBoost(active);
}

bool AsyncPsoCompiler::IsMenuPrewarmBoostActive() const noexcept
{
    return impl_->IsMenuPrewarmBoostActive();
}

PsoWorkerPoolTelemetry AsyncPsoCompiler::WorkerPoolTelemetry() const noexcept
{
    return impl_->SnapshotTelemetry();
}

HRESULT AsyncPsoCompiler::Shutdown() noexcept
{
    return impl_->Shutdown();
}

// ---------------------------------------------------------------------------
// Canonical 4-Phase Compute PSO Helpers & Unified Single-Entry Builder
// ---------------------------------------------------------------------------

HRESULT PrepareComputePso(
    ID3D12Device* device,
    const PackCache& pack,
    const PackIndexEntry& entry,
    const TranslatedPipelineLibrary* library,
    bool allowStaticSamplerDiskCache,
    PreparedComputePso& outPrepared,
    uint64_t* outPrepareUs) noexcept
try
{
    outPrepared = {};
    if (outPrepareUs) {
        *outPrepareUs = 0ull;
    }
    if (!device || !pack.IsLoaded() || entry.stage != static_cast<uint32_t>(Stage::Compute)) {
        return E_INVALIDARG;
    }
    const auto prepBegin = Clock::now();
    ComPtr<ID3D12RootSignature> root;
    std::shared_ptr<const TranslatedComputePlan> plan;
    std::vector<uint8_t> dxil;
    const HRESULT prepHr = pack.PrepareComputeFromEntry(device, entry, root, plan, dxil);
    if (outPrepareUs) {
        *outPrepareUs = pso_internal::ElapsedUs(prepBegin);
    }
    if (FAILED(prepHr) || !root || !plan || dxil.empty()) {
        return FAILED(prepHr) ? prepHr : E_FAIL;
    }
    outPrepared.rootSignature = std::move(root);
    outPrepared.plan = std::move(plan);
    outPrepared.dxil = std::move(dxil);
    outPrepared.sourceSha256 = entry.sourceSha256;

    const D3D12_COMPUTE_PIPELINE_STATE_DESC desc = outPrepared.MakeDesc();
    outPrepared.descFingerprint = TranslatedPipelineLibrary::FingerprintComputeDesc(desc);
    const bool hasStaticSamplers = (outPrepared.plan->featureMask & kFeatStaticSamplers) != 0u;
    const bool allowDeterministicSs = allowStaticSamplerDiskCache &&
        (library
            ? library->CanUseDeterministicStaticSamplerKey(
                hasStaticSamplers, outPrepared.plan->allStaticSamplersPrimed)
            : outPrepared.plan->allStaticSamplersPrimed);
    outPrepared.cacheKey = BuildUnifiedComputePsoCacheKey(
        outPrepared.plan->hostPipelineIdentity,
        hasStaticSamplers,
        outPrepared.rootSignature.Get(),
        allowDeterministicSs,
        outPrepared.plan->staticSamplerOrderDigest);
    return S_OK;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

HRESULT TryLoadPreparedComputePso(
    TranslatedPipelineLibrary* library,
    const PreparedComputePso& prepared,
    ComPtr<ID3D12PipelineState>& outPso,
    bool& outFromDedup,
    uint64_t* outLoadUs) noexcept
try
{
    outPso.Reset();
    outFromDedup = false;
    if (outLoadUs) {
        *outLoadUs = 0ull;
    }
    if (!library || FAILED(library->Status()) || prepared.cacheKey.empty() ||
        !prepared.rootSignature || prepared.dxil.empty()) {
        return S_FALSE;
    }
    const auto loadBegin = Clock::now();
    const D3D12_COMPUTE_PIPELINE_STATE_DESC desc = prepared.MakeDesc();
    const HRESULT hr = library->TryLoadComputeWithFingerprint(
        prepared.cacheKey.c_str(), desc, prepared.descFingerprint,
        IID_PPV_ARGS(outPso.GetAddressOf()), &outFromDedup);
    if (outLoadUs) {
        *outLoadUs = pso_internal::ElapsedUs(loadBegin);
    }
    if (SUCCEEDED(hr) && outPso) {
        return S_OK;
    }
    outPso.Reset();
    outFromDedup = false;
    return S_FALSE;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

HRESULT CompileAndStorePreparedComputePso(
    ID3D12Device* device,
    TranslatedPipelineLibrary* library,
    const PreparedComputePso& prepared,
    bool storeToLibrary,
    bool recordSlowHistory,
    ComPtr<ID3D12PipelineState>& outPso,
    uint64_t* outCompileUs,
    bool* outStoredToLibrary) noexcept
try
{
    outPso.Reset();
    if (outCompileUs) {
        *outCompileUs = 0ull;
    }
    if (outStoredToLibrary) {
        *outStoredToLibrary = false;
    }
    if (!device || !prepared.rootSignature || prepared.dxil.empty()) {
        return E_INVALIDARG;
    }
    const D3D12_COMPUTE_PIPELINE_STATE_DESC desc = prepared.MakeDesc();
    const auto compileBegin = Clock::now();
    const HRESULT hr = device->CreateComputePipelineState(
        &desc, IID_PPV_ARGS(outPso.GetAddressOf()));
    const uint64_t compileUs = pso_internal::ElapsedUs(compileBegin);
    if (outCompileUs) {
        *outCompileUs = compileUs;
    }
    if (library && recordSlowHistory && compileUs >= pso_internal::kSlowComputeCompileThresholdUs) {
        library->NoteSlowCompute(prepared.sourceSha256);
    }
    if (FAILED(hr) || !outPso) {
        outPso.Reset();
        return FAILED(hr) ? hr : E_FAIL;
    }
    if (library && storeToLibrary && !prepared.cacheKey.empty()) {
        const HRESULT storeHr = library->StorePipelineWithFingerprint(
            prepared.cacheKey.c_str(), outPso.Get(), prepared.descFingerprint);
        if (outStoredToLibrary) {
            *outStoredToLibrary = SUCCEEDED(storeHr) && storeHr != S_FALSE;
        }
        if (pso_internal::g_activeCompileOutcome) {
            pso_internal::g_activeCompileOutcome->storedLibrary = library;
        }
    }
    return S_OK;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

namespace {

// Storage disposition for the CompileAndStore phase. The two policies are
// deliberately not unified: StorePipelineWithFingerprint registers the
// fingerprint dedup entry before its disk-eligibility check, so
// storeToLibrary=true and storeToLibrary=false differ in dedup visibility,
// not only in .psolib persistence.
enum class ComputePsoStorePolicy : uint8_t {
    // Always storeToLibrary=true: record the dedup entry, then attempt the
    // store (the library itself still refuses disk persistence for
    // disk-ineligible keys). Used by the sync unified builder and the lazy
    // handle, whose compiled PSO must stay dedup-visible to later TryLoad.
    AlwaysRecordDedupAndAttemptStore,
    // storeToLibrary=<diskEligible>: a disk-ineligible key gets neither a
    // dedup entry nor a .psolib store. Used only by the blob-warm feeder,
    // which drops the transient COM PSO and DXIL at publish and must not
    // retain dedup references for keys it keeps off disk. This preserves
    // the feeder's previous wiring verbatim; changing it would silently
    // alter dedup registration and must be recorded separately.
    OnlyWhenDiskEligible,
};

struct ComputePsoPhaseHooks {
    // Returns a strong token held for the whole phase invocation, or an
    // empty token to abort that phase (lazy-handle weak-self guard).
    std::function<std::shared_ptr<void>()> acquireAlive;
    std::function<void()> onPrepare;
    std::function<void()> onPrepared;
    std::function<void(bool /*fromDedup*/)> onCacheHit;
    std::function<void(bool /*diskEligible*/)> onCompileBegin;
    std::function<void(HRESULT /*hr*/, uint64_t /*compileUs*/)> onCompileEnd;
};

struct ComputePsoPhaseOptions {
    TranslatedPipelineLibrary* fallbackLibrary = nullptr;
    bool allowStaticSamplerDiskCache = true;
    bool recordSlowHistory = true;
    uint64_t* outPrepareUs = nullptr;
    uint64_t* outLoadUs = nullptr;
    uint64_t* outCompileUs = nullptr;
    bool* outStoredToLibrary = nullptr;
    bool resolveColdKeyFromPrepared = false;
};

// Single wiring for the compute Prepare -> TryLoad -> CompileAndStore ->
// Publish phases. The publish hook owns the disposition of the built PSO
// and of prepared (retain root/plan, move them out, or drop them); this
// factory never touches prepared at publish time.
PsoBuildPhaseCallbacks MakeComputePsoPhases(
    ComPtr<ID3D12Device> device,
    const PackCache* pack,
    const PackIndexEntry* entry,
    std::shared_ptr<PreparedComputePso> prepared,
    ComputePsoStorePolicy storePolicy,
    const ComputePsoPhaseOptions& options,
    ComputePsoPhaseHooks hooks,
    std::function<void(HRESULT, ComPtr<ID3D12PipelineState>, bool, bool)> publishHook)
{
    PsoBuildPhaseCallbacks phases{};
    phases.prepare = [device, pack, entry, prepared, options, hooks](
                         TranslatedPipelineLibrary* activeLib) -> HRESULT {
        std::shared_ptr<void> alive;
        if (hooks.acquireAlive) {
            alive = hooks.acquireAlive();
            if (!alive) {
                return E_ABORT;
            }
        }
        if (hooks.onPrepare) {
            hooks.onPrepare();
        }
        const HRESULT hr = PrepareComputePso(
            device.Get(), *pack, *entry, activeLib ? activeLib : options.fallbackLibrary,
            options.allowStaticSamplerDiskCache, *prepared, options.outPrepareUs);
        if (SUCCEEDED(hr) && hooks.onPrepared) {
            hooks.onPrepared();
        }
        return hr;
    };
    phases.tryLoad = [prepared, options, hooks](TranslatedPipelineLibrary* activeLib,
                                                  ComPtr<ID3D12PipelineState>& outPso,
                                                  bool& outFromDedup) -> HRESULT {
        std::shared_ptr<void> alive;
        if (hooks.acquireAlive) {
            alive = hooks.acquireAlive();
            if (!alive) {
                return E_ABORT;
            }
        }
        const HRESULT hr = TryLoadPreparedComputePso(
            activeLib ? activeLib : options.fallbackLibrary, *prepared, outPso, outFromDedup,
            options.outLoadUs);
        if (hr == S_OK && outPso && hooks.onCacheHit) {
            hooks.onCacheHit(outFromDedup);
        }
        return hr;
    };
    phases.compileAndStore = [device, prepared, storePolicy, options, hooks](
                                 TranslatedPipelineLibrary* activeLib,
                                 ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
        std::shared_ptr<void> alive;
        if (hooks.acquireAlive) {
            alive = hooks.acquireAlive();
            if (!alive) {
                return E_ABORT;
            }
        }
        TranslatedPipelineLibrary* effectiveLib =
            activeLib ? activeLib : options.fallbackLibrary;
        const bool diskEligible = effectiveLib &&
            CanUseDiskLibraryForPsoCacheKey(
                prepared->cacheKey, effectiveLib->StaticSamplerDiskCacheAllowed());
        const bool storeToLibrary =
            storePolicy == ComputePsoStorePolicy::AlwaysRecordDedupAndAttemptStore
                ? true
                : diskEligible;
        if (hooks.onCompileBegin) {
            hooks.onCompileBegin(diskEligible);
        }
        const HRESULT hr = CompileAndStorePreparedComputePso(
            device.Get(), effectiveLib, *prepared, storeToLibrary,
            options.recordSlowHistory, outPso, options.outCompileUs,
            options.outStoredToLibrary);
        if (hooks.onCompileEnd) {
            hooks.onCompileEnd(hr, options.outCompileUs ? *options.outCompileUs : 0ull);
        }
        return hr;
    };
    phases.publish = [hooks, publishHook = std::move(publishHook)](
                         HRESULT hr, ComPtr<ID3D12PipelineState> built,
                         bool loadedFromCache, bool loadedFromDedup) {
        std::shared_ptr<void> alive;
        if (hooks.acquireAlive) {
            alive = hooks.acquireAlive();
            if (!alive) {
                return;
            }
        }
        if (publishHook) {
            publishHook(hr, std::move(built), loadedFromCache, loadedFromDedup);
        }
    };
    if (options.resolveColdKeyFromPrepared) {
        phases.resolveColdKey = [prepared]() -> std::wstring {
            return prepared->cacheKey;
        };
    }
    return phases;
}

} // namespace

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

    auto prepared = std::make_shared<PreparedComputePso>();
    const bool inspectOnly = options.inspectOnly;
    ComputePsoPhaseOptions phaseOptions{};
    phaseOptions.fallbackLibrary = library;
    phaseOptions.allowStaticSamplerDiskCache = options.allowStaticSamplerDiskCache;
    phaseOptions.recordSlowHistory = options.recordSlowHistory;
    phaseOptions.outPrepareUs = &outResult.prepareUs;
    phaseOptions.outLoadUs = &outResult.cacheLoadUs;
    phaseOptions.outCompileUs = &outResult.coldCompileUs;
    bool storedToLibrary = false;
    phaseOptions.outStoredToLibrary = &storedToLibrary;
    ComputePsoPhaseHooks hooks{};
    PsoBuildPhaseCallbacks phases = MakeComputePsoPhases(
        ComPtr<ID3D12Device>(device), &pack, &entry, prepared,
        ComputePsoStorePolicy::AlwaysRecordDedupAndAttemptStore, phaseOptions, hooks,
        [prepared, &outResult, inspectOnly, &storedToLibrary](HRESULT hr,
                                            ComPtr<ID3D12PipelineState> built,
                                            bool loadedFromCache,
                                            bool loadedFromDedup) {
            if (hr == S_FALSE && inspectOnly) {
                outResult.rootSignature = std::move(prepared->rootSignature);
                outResult.plan = std::move(prepared->plan);
                outResult.outcome = UnifiedComputeBuildOutcome::MissingInspect;
                return;
            }
            if (SUCCEEDED(hr) && built) {
                outResult.pipeline = std::move(built);
                outResult.rootSignature = std::move(prepared->rootSignature);
                outResult.plan = std::move(prepared->plan);
                outResult.outcome = loadedFromCache
                    ? UnifiedComputeBuildOutcome::Cached
                    : (storedToLibrary
                        ? UnifiedComputeBuildOutcome::CompiledStored
                        : UnifiedComputeBuildOutcome::AlreadyStored);
                outResult.loadedFromDedup = loadedFromDedup;
            }
        });
    return ExecutePsoBuildPhasesSync(library, phases, options.inspectOnly);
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

    // Caller must hold entryMutex. Returns the materialized result and reports
    // first claim through outJustMaterialized, or nullptr when not materialized.
    std::shared_ptr<const MaterializedComputePso> ClaimMaterializedLocked(bool* outJustMaterialized) noexcept
    {
        if (!materialized.load(std::memory_order_relaxed) || !result) {
            return nullptr;
        }
        const bool firstClaim = !claimed.exchange(true, std::memory_order_acq_rel);
        if (outJustMaterialized && firstClaim) {
            *outJustMaterialized = true;
        }
        return result;
    }

    bool PublishResult(std::shared_ptr<const MaterializedComputePso> built, HRESULT hr) noexcept
    {
        bool changed = false;
        LazyComputeDescriptor droppedDesc{};
        {
            const std::lock_guard lock(entryMutex);
            const bool wasInFlight = inFlight.exchange(false, std::memory_order_acq_rel);
            inFlightKey.clear();
            if (!materialized.load(std::memory_order_relaxed) && !permanentlyFailed) {
                if (SUCCEEDED(hr) && built && built->pipeline && built->rootSignature && built->plan) {
                    const bool fromCache = built->loadedFromCache;
                    lastHr = S_OK;
                    result = std::move(built);
                    materialized.store(true, std::memory_order_release);
                    droppedDesc = std::move(desc);
                    RecordComputeOutcome(fromCache ? ComputeOutcomeKind::Cached : ComputeOutcomeKind::Compiled);
                    changed = true;
                } else {
                    lastHr = FAILED(hr) ? hr : E_FAIL;
                    permanentlyFailed = true;
                    droppedDesc = std::move(desc);
                    RecordComputeOutcome(ComputeOutcomeKind::Failed);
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

    void CancelInFlight(HRESULT cancelHr = S_FALSE) noexcept
    {
        {
            const std::lock_guard lock(entryMutex);
            if (inFlight.exchange(false, std::memory_order_acq_rel)) {
                RecordComputeOutcome(ComputeOutcomeKind::Cancelled);
                g_computeOutstanding.fetch_sub(1u, std::memory_order_release);
            }
            if (FAILED(cancelHr) && !materialized.load(std::memory_order_relaxed) && !permanentlyFailed) {
                lastHr = cancelHr;
            }
            inFlightKey.clear();
        }
        readyCv.notify_all();
    }

    // Canonical Phase 4 publish helper shared by async SubmitPhased completion
    // and the inline warm-cache fast path in Resolve().
    std::shared_ptr<const MaterializedComputePso> PublishComputeOutcome(
        HRESULT hr,
        ComPtr<ID3D12PipelineState> built,
        ComPtr<ID3D12RootSignature> root,
        std::shared_ptr<const TranslatedComputePlan> plan,
        bool loadedFromCache,
        bool loadedFromDedup,
        uint64_t nativeCompileUs,
        const PackCache* packPtr) noexcept
    {
        // Memory pressure / OOM or shutdown cancels in-flight so a future
        // demand can retry once memory recovers (never permanently poisons).
        if (IsRetryablePsoCompileFailure(hr)) {
            CancelInFlight(hr);
            return nullptr;
        }
        if (SUCCEEDED(hr) && built) {
            if (!root || !plan) {
                if (PublishResult(nullptr, E_FAIL) && packPtr) {
                    packPtr->NoteExternalComputePsoResult(false, false);
                }
                return nullptr;
            }
            std::shared_ptr<MaterializedComputePso> mat;
            try {
                mat = std::make_shared<MaterializedComputePso>();
            } catch (...) {
                CancelInFlight();
                return nullptr;
            }
            mat->pipeline = std::move(built);
            mat->rootSignature = std::move(root);
            mat->plan = std::move(plan);
            mat->loadedFromCache = loadedFromCache;
            mat->loadedFromDedup = loadedFromDedup;
            mat->nativeCompileUs = nativeCompileUs;
            if (PublishResult(mat, S_OK)) {
                if (packPtr) {
                    packPtr->NoteExternalComputePsoResult(true, loadedFromCache);
                    packPtr->NoteLazyMaterialized(loadedFromCache, loadedFromDedup);
                }
            }
            return mat;
        }
        if (PublishResult(nullptr, FAILED(hr) ? hr : E_FAIL) && packPtr) {
            packPtr->NoteExternalComputePsoResult(false, false);
        }
        return nullptr;
    }

    std::shared_ptr<const MaterializedComputePso> WaitForInFlight(
        bool syncOnMiss,
        const std::shared_ptr<AsyncPsoCompiler>& compilerKeep,
        const std::wstring& keyCopy,
        bool* outJustMaterialized,
        HRESULT* outHr) noexcept
    {
        bool stillInFlight = false;
        constexpr uint64_t kDemandTimeoutUs = uint64_t{kCriticalPsoDemandTimeoutMs} * 1000ull;
        const uint64_t totalCapUs = syncOnMiss ? kDemandTimeoutUs : 0ull;
        if (compilerKeep && !keyCopy.empty()) {
            if (totalCapUs > 0ull) {
                (void)compilerKeep->PriorityPromoteAtLeast(keyCopy, PsoCompilePriority::High);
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
        // Urgent compute demand (syncOnMiss) bypasses the shared per-frame compute
        // budget bucket so producer dispatches wait up to the single 5000ms wall-clock
        // demand deadline instead of dropping early with E_PENDING.
        for (;;) {
            const uint64_t totalWaitedUs = pso_internal::ElapsedUs(waitBegin);
            if (totalWaitedUs >= totalCapUs) {
                break;
            }
            if (materialized.load(std::memory_order_acquire) ||
                !inFlight.load(std::memory_order_acquire)) {
                break;
            }
            const uint64_t waitSliceUs = (std::min)(kWaitSliceUs, totalCapUs - totalWaitedUs);
            std::unique_lock<std::mutex> lock(entryMutex);
            const bool done = readyCv.wait_for(
                lock, std::chrono::microseconds(waitSliceUs), [&] {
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
            ready = ClaimMaterializedLocked(outJustMaterialized);
            if (!ready && permanentlyFailed) {
                isFailed = true;
                failHr = lastHr;
            } else if (!ready) {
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
            if (stillInFlight) {
                *outHr = syncOnMiss ? HRESULT_FROM_WIN32(ERROR_TIMEOUT) : E_PENDING;
            } else {
                *outHr = S_FALSE;
            }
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
        g_computeAdopted.load(std::memory_order_acquire),
        g_computeCached.load(std::memory_order_acquire),
        g_computeCompiled.load(std::memory_order_acquire)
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
        jobKey = std::wstring(kLazyComputeJobKeyPrefix) + std::to_wstring(impl_->jobId);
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

    auto prepared = std::make_shared<PreparedComputePso>();
    auto nativeCompileUs = std::make_shared<uint64_t>(0ull);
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
    const bool isSlowOrHeavyCold = IsSlowOrHeavyColdCompute(*entry, lib.get());

    // Canonical 4-phase compute build submitted to the decoupled scheduler:
    //   Prepare -> TryLoad (CacheLoad lane) -> [TryLoad recheck + CompileAndStore (ColdCompile lane)] -> Publish.
    ComputePsoPhaseOptions phaseOptions{};
    phaseOptions.fallbackLibrary = lib.get();
    phaseOptions.outCompileUs = nativeCompileUs.get();
    phaseOptions.resolveColdKeyFromPrepared = true;
    ComputePsoPhaseHooks hooks{};
    hooks.acquireAlive = [weakSelf]() -> std::shared_ptr<void> {
        return weakSelf.lock();
    };
    hooks.onPrepare = [jobId]() {
        sync_diag::Note(sync_diag::PsoPrepare, jobId);
    };
    hooks.onCacheHit = [jobId](bool fromDedup) {
        sync_diag::Note(sync_diag::PsoCacheHit, jobId, fromDedup);
    };
    hooks.onCompileBegin = [jobId, prepared](bool diskEligible) {
        sync_diag::Note(sync_diag::PsoCompileBegin, jobId, prepared->dxil.size(), diskEligible);
    };
    hooks.onCompileEnd = [jobId](HRESULT hr, uint64_t compileUs) {
        sync_diag::Note(sync_diag::PsoCompileEnd, jobId, static_cast<uint32_t>(hr), compileUs);
    };
    PsoBuildPhaseCallbacks phases = MakeComputePsoPhases(
        deviceKeep, packPtr, entry, prepared,
        ComputePsoStorePolicy::AlwaysRecordDedupAndAttemptStore, phaseOptions, hooks,
        [weakSelf, packPtr, lib, prepared, nativeCompileUs, priority](
            HRESULT hr,
            ComPtr<ID3D12PipelineState> built,
            bool loadedFromCache,
            bool loadedFromDedup) {
            auto strong = weakSelf.lock();
            if (!strong) {
                return;
            }
            (void)strong->impl_->PublishComputeOutcome(
                hr, std::move(built), prepared->rootSignature, prepared->plan,
                loadedFromCache, loadedFromDedup, *nativeCompileUs,
                packPtr);
        });

    PsoBuildExecutionOptions execOpts{};
    execOpts.priority = priority;
    execOpts.isScreenPass = (priority == PsoCompilePriority::High);
    execOpts.isHeavyOrSlow = isSlowOrHeavyCold;
    execOpts.isUrgentDemand = (priority == PsoCompilePriority::High);
    execOpts.shaderKeys = {entry->sourceSha256};
    std::wstring submitKey(jobKey);
    const HRESULT subHr = compilerKeep->SubmitPhased(
        std::move(submitKey), std::move(phases), execOpts);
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
            (void)compilerKeep->PriorityPromoteAtLeast(jobKey, PsoCompilePriority::High);
        } else {
            (void)compilerKeep->PriorityPromoteAtLeast(jobKey, requested);
        }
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
        std::shared_ptr<const MaterializedComputePso> ready;
        {
            const std::lock_guard lock(impl_->entryMutex);
            ready = impl_->ClaimMaterializedLocked(outJustMaterialized);
        }
        if (ready) {
            return ready;
        }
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
        std::shared_ptr<const MaterializedComputePso> alreadyReady;
        {
            const std::lock_guard lock(impl_->entryMutex);
            alreadyReady = impl_->ClaimMaterializedLocked(outJustMaterialized);
            if (!alreadyReady && !impl_->permanentlyFailed && !impl_->inFlight.load(std::memory_order_relaxed) &&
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
        if (alreadyReady) {
            return alreadyReady;
        }
        if (claimedInline) {
            UnifiedComputeBuildOptions opt{};
            opt.inspectOnly = true; // TryLoad only; fall through to async compiler on miss.
            opt.allowStaticSamplerDiskCache = lib->StaticSamplerDiskCacheAllowed();
            UnifiedComputeBuildResult res{};
            const HRESULT fastHr = BuildComputePsoUnified(
                deviceKeep.Get(), *packPtr, *entry, lib.get(), opt, res);
            if (fastHr == S_OK && res.pipeline && res.rootSignature && res.plan) {
                const bool firstClaim = !impl_->claimed.exchange(true, std::memory_order_acq_rel);
                auto mat = impl_->PublishComputeOutcome(
                    S_OK, std::move(res.pipeline), std::move(res.rootSignature), std::move(res.plan),
                    /*loadedFromCache=*/true, res.loadedFromDedup, /*nativeCompileUs=*/0ull,
                    packPtr);
                if (mat) {
                    if (outJustMaterialized && firstClaim) {
                        *outJustMaterialized = true;
                    }
                    if (outHr) *outHr = S_OK;
                    return mat;
                }
                if (outHr) *outHr = E_OUTOFMEMORY;
                return nullptr;
            }
            // Genuine cache miss: release inline claim and fall through to EnqueueCompile(High).
            impl_->CancelInFlight();
        }
    }

    const auto priority = syncOnMiss ? PsoCompilePriority::High : PsoCompilePriority::Normal;
    const int maxAttempts = syncOnMiss ? 2 : 1;
    HRESULT finalHr = S_FALSE;
    for (int attempt = 0; attempt < maxAttempts; ++attempt) {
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
        HRESULT waitHr = S_FALSE;
        auto ready = impl_->WaitForInFlight(syncOnMiss, compiler, key, outJustMaterialized, &waitHr);
        if (ready || !syncOnMiss || waitHr != S_FALSE) {
            if (outHr) *outHr = ready ? S_OK : waitHr;
            return ready;
        }
        // A retryable cancellation (for example E_OUTOFMEMORY on an earlier
        // background attempt) landed between EnqueueCompile and WaitForInFlight.
        // Re-enqueue once while neither materialized nor permanently failed.
        finalHr = waitHr;
    }
    {
        const std::lock_guard lock(impl_->entryMutex);
        if (FAILED(impl_->lastHr)) {
            finalHr = impl_->lastHr;
        }
    }
    if (outHr) *outHr = finalHr;
    return nullptr;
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
            uint64_t h = detail::kFnv1a64OffsetBasis;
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
    // Strong retention of proactively prefetched handles until adopted by title
    // RegisterLazy (once adopted into shard.handles, duplicate refs are dropped
    // periodically without wall-clock evicting live prewarmed compute PSOs).
    std::unordered_map<ID3D12Device*, std::vector<std::shared_ptr<LazyComputePsoHandle>>> prefetchedByDevice;
    std::unordered_set<const LazyComputePsoHandle*> adoptedPrefetched;
    std::mutex prefetchThreadMutex;
    std::unordered_map<ID3D12Device*, std::jthread> prefetchFeeders;

    static void TrimPrefetchedHook(
        void* ctx,
        std::vector<std::shared_ptr<LazyComputePsoHandle>>& outDropped) noexcept
    {
        auto* const self = static_cast<Impl*>(ctx);
        if (!self) {
            return;
        }
        const std::lock_guard dedupLock(self->dedupMutex);
        for (auto devIt = self->prefetchedByDevice.begin(); devIt != self->prefetchedByDevice.end(); ) {
            auto& vec = devIt->second;
            size_t writeIdx = 0u;
            for (size_t i = 0u; i < vec.size(); ++i) {
                auto& h = vec[i];
                const bool adopted = h &&
                    self->adoptedPrefetched.erase(h.get()) > 0u;
                if (!h || adopted) {
                    if (h) {
                        try {
                            outDropped.push_back(std::move(h));
                        } catch (...) {
                            if (writeIdx != i) {
                                vec[writeIdx] = std::move(h);
                            }
                            ++writeIdx;
                        }
                    }
                } else {
                    if (writeIdx != i) {
                        vec[writeIdx] = std::move(h);
                    }
                    ++writeIdx;
                }
            }
            vec.resize(writeIdx);
            if (vec.empty()) {
                devIt = self->prefetchedByDevice.erase(devIt);
            } else {
                ++devIt;
            }
        }
        for (auto it = self->handlesByEntry.begin(); it != self->handlesByEntry.end(); ) {
            if (it->second.expired()) {
                it = self->handlesByEntry.erase(it);
            } else {
                ++it;
            }
        }
    }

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
    pso_internal::ComputeIdleEvictHub::Instance().RegisterRegistry(
        impl_.get(), &Impl::TrimPrefetchedHook);
}

LazyComputePsoRegistry::~LazyComputePsoRegistry()
{
    pso_internal::ComputeIdleEvictHub::Instance().UnregisterRegistry(impl_.get());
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
    uint32_t rejectFeatureMask,
    std::function<void()> onFeederComplete,
    bool allowAllPackBlobWarm) noexcept
try
{
    auto notifyDoneNow = [&]() noexcept {
        if (onFeederComplete) {
            try {
                onFeederComplete();
            } catch (...) {
            }
        }
    };
    if (!device || !pack.IsLoaded() || !library || !compiler ||
        !PrewarmComputePsoEnabled() || !EarlyComputePrefetchEnabled()) {
        notifyDoneNow();
        return;
    }
    const std::lock_guard threadLock(impl_->prefetchThreadMutex);
    auto& slot = impl_->prefetchFeeders[device];
    if (slot.joinable()) {
        notifyDoneNow();
        return;
    }
    ComPtr<ID3D12Device> deviceKeep(device);
    slot = std::jthread(
        [this, deviceKeep, &pack, library, compiler, rejectFeatureMask,
         onFeederComplete = std::move(onFeederComplete), allowAllPackBlobWarm](std::stop_token stop) {
        struct FeederDoneGuard {
            std::function<void()> fn;
            ~FeederDoneGuard()
            {
                if (fn) {
                    try {
                        fn();
                    } catch (...) {
                    }
                }
            }
        } doneGuard{std::move(onFeederComplete)};
        try {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            const uint32_t effectiveReject = rejectFeatureMask | ~kKnownPcshFeatures;
            std::unordered_set<const PackIndexEntry*> visitedEntries;

            // Tier 1: Historical warm_compute_psos.txt handles (Normal priority,
            // kept adopted-ready for O(1) first-bind adoption).
            const auto shas = library->SnapshotWarmComputeShas();
            visitedEntries.reserve(shas.size());
            for (const auto& sha : shas) {
                if (stop.stop_requested()) {
                    return;
                }
                const PackIndexEntry* entry = pack.FindIndexEntry(Stage::Compute, sha);
                if (!entry || (entry->featureMask & effectiveReject) != 0u) {
                    continue;
                }
                visitedEntries.insert(entry);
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

            // Tier 2 (Blob-Warm only): When enabled during startup menu prewarm,
            // sweep remaining eligible Stage::Compute entries in the standalone .pcshp
            // pack, populate .psolib + driver cache, and release transient COM PSOs
            // immediately so un-adopted cold compute handles never bloat private commit.
            if (allowAllPackBlobWarm) {
                constexpr uint64_t kMaxBlobPrewarmInFlight = 128u;
                const size_t totalEntries = pack.EntryCount();
                for (size_t i = 0u; i < totalEntries; ++i) {
                    if (stop.stop_requested()) {
                        return;
                    }
                    const PackIndexEntry& entry = pack.EntryAt(i);
                    if (entry.stage != static_cast<uint32_t>(Stage::Compute) ||
                        (entry.featureMask & effectiveReject) != 0u) {
                        continue;
                    }
                    if (visitedEntries.find(&entry) != visitedEntries.end()) {
                        continue;
                    }
                    {
                        const std::lock_guard dedupLock(impl_->dedupMutex);
                        const auto it = impl_->handlesByEntry.find(Impl::DeviceEntryKey{deviceKeep.Get(), &entry});
                        if (it != impl_->handlesByEntry.end() && !it->second.expired()) {
                            continue;
                        }
                    }
                    while (!stop.stop_requested() &&
                           g_computeOutstanding.load(std::memory_order_acquire) >= kMaxBlobPrewarmInFlight) {
                        Sleep(2u);
                    }
                    if (stop.stop_requested()) {
                        return;
                    }

                    const uint64_t jobId = g_nextLazyComputeJobId.fetch_add(1u, std::memory_order_relaxed);
                    std::wstring prewarmKey = L"cs_blob_prewarm_";
                    prewarmKey.append(std::to_wstring(jobId));
                    auto prepared = std::make_shared<PreparedComputePso>();
                    const PackIndexEntry* entryPtr = &entry;
                    const bool isSlowOrHeavyCold =
                        IsSlowOrHeavyColdCompute(entry, library.get());

                    g_computeOutstanding.fetch_add(1u, std::memory_order_release);
                    g_computeQueued.fetch_add(1u, std::memory_order_release);

                    ComputePsoPhaseOptions phaseOptions{};
                    phaseOptions.fallbackLibrary = library.get();
                    phaseOptions.resolveColdKeyFromPrepared = true;
                    PsoBuildPhaseCallbacks phases = MakeComputePsoPhases(
                        deviceKeep, &pack, entryPtr, prepared,
                        ComputePsoStorePolicy::OnlyWhenDiskEligible, phaseOptions, {},
                        [library, prepared](HRESULT hr, ComPtr<ID3D12PipelineState> built,
                                            bool loadedFromCache, bool) {
                            // Drop temporary COM PSO & DXIL immediately after .psolib store.
                            built.Reset();
                            *prepared = {};
                            g_computeOutstanding.fetch_sub(1u, std::memory_order_release);
                            if (SUCCEEDED(hr)) {
                                RecordComputeOutcome(loadedFromCache
                                    ? ComputeOutcomeKind::Cached
                                    : ComputeOutcomeKind::Compiled);
                            } else if (IsRetryablePsoCompileFailure(hr)) {
                                RecordComputeOutcome(ComputeOutcomeKind::Cancelled);
                            } else {
                                RecordComputeOutcome(ComputeOutcomeKind::Failed);
                            }
                        });

                    PsoBuildExecutionOptions execOpts{};
                    execOpts.priority = PsoCompilePriority::BackgroundPrewarm;
                    execOpts.isScreenPass = false;
                    execOpts.isHeavyOrSlow = isSlowOrHeavyCold;
                    execOpts.waitTimeoutMs = 0u;
                    execOpts.shaderKeys = {entry.sourceSha256};
                    const HRESULT submitHr = compiler->SubmitPhased(
                        std::move(prewarmKey), std::move(phases), execOpts);
                    if (FAILED(submitHr)) {
                        g_computeOutstanding.fetch_sub(1u, std::memory_order_release);
                        if (IsRetryablePsoCompileFailure(submitHr)) {
                            RecordComputeOutcome(ComputeOutcomeKind::Cancelled);
                        } else {
                            RecordComputeOutcome(ComputeOutcomeKind::Failed);
                        }
                    }
                }
            }
        } catch (...) {
        }
    });
}
catch (...) {
    if (onFeederComplete) {
        try {
            onFeederComplete();
        } catch (...) {
        }
    }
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
            impl_->adoptedPrefetched.insert(handle.get());
            g_computeAdopted.fetch_add(1u, std::memory_order_relaxed);
        }
    }
    auto& shard = impl_->shards[Impl::ShardIndex(titlePsoKey)];
    {
        const std::lock_guard lock(shard.mutex);
        shard.handles.insert_or_assign(titlePsoKey, handle);
    }
    pack.NoteLazyRegistered();
    if (createdNewHandle && PrewarmComputePsoEnabled()) {
        if (warm) {
            // Keep historical compute prewarm at Normal priority (matching
            // StartKnownComputePrewarm) so boot/loading shaders do not flood
            // the High/ScreenCritical queue ahead of demanded draws/indirects.
            handle->PromotePrewarmOnBind(PsoCompilePriority::Normal);
        } else if (!(lib && lib->IsWarmLibrary())) {
            // On a warm .psolib, leave non-warm compute PSOs strictly lazy-on-bind
            // so ~1.6k un-adopted cold compute PSOs do not bloat Private Commit & VRAM.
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
    HRESULT* outHr) noexcept
{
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
    // The title entry stays registered until the caller attaches the overlay.
    return handle->Resolve(/*syncOnMiss=*/true, /*outJustMaterialized=*/nullptr, outHr);
}

void LazyComputePsoRegistry::Unregister(const void* titlePsoKey) noexcept
{
    if (!titlePsoKey) return;
    auto& shard = impl_->shards[Impl::ShardIndex(titlePsoKey)];
    {
        const std::lock_guard lock(shard.mutex);
        shard.handles.erase(titlePsoKey);
    }
}

void LazyComputePsoRegistry::ClearForDevice(ID3D12Device* device) noexcept
{
    if (!device) return;
    StopKnownComputePrewarm(device);
    {
        const std::lock_guard dedupLock(impl_->dedupMutex);
        const auto prefIt = impl_->prefetchedByDevice.find(device);
        if (prefIt != impl_->prefetchedByDevice.end()) {
            for (const auto& h : prefIt->second) {
                if (h) {
                    impl_->adoptedPrefetched.erase(h.get());
                }
            }
            impl_->prefetchedByDevice.erase(prefIt);
        }
        for (auto it = impl_->handlesByEntry.begin(); it != impl_->handlesByEntry.end();) {
            if (it->first.device == device || it->second.expired()) {
                it = impl_->handlesByEntry.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& shard : impl_->shards) {
        const std::lock_guard lock(shard.mutex);
        for (auto it = shard.handles.begin(); it != shard.handles.end();) {
            if (!it->second || it->second->Device() == device) {
                it = shard.handles.erase(it);
            } else {
                ++it;
            }
        }
    }
}

void LazyComputePsoRegistry::Clear() noexcept
{
    StopKnownComputePrewarm(nullptr);
    {
        const std::lock_guard dedupLock(impl_->dedupMutex);
        impl_->prefetchedByDevice.clear();
        impl_->adoptedPrefetched.clear();
        impl_->handlesByEntry.clear();
    }
    for (auto& shard : impl_->shards) {
        const std::lock_guard lock(shard.mutex);
        shard.handles.clear();
    }
}

uint32_t ActiveColdPsoCompileCount() noexcept
{
    return pso_internal::g_activeColdPsoCompiles.load(std::memory_order_acquire);
}

uint64_t ColdPsoCompileActivityEpoch() noexcept
{
    return pso_internal::g_coldPsoCompileActivityEpoch.load(std::memory_order_acquire);
}

} // namespace pc_compat::translated_shader_cache
