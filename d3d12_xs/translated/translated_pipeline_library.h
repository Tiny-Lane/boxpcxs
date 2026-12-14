#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "../scarlett_translated_shader_cache.h"
#include "pipeline_cache_file.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace pc_compat::scarlett_pipeline {
struct PsoLruFrame3dProvider;
} // namespace pc_compat::scarlett_pipeline

namespace pc_compat::translated_shader_cache {

// Internal temp-file helpers. Production callers are inside
// translated_pipeline_library.cpp; detail:: is the test-visible seam for
// the pipeline-library file contract test.
namespace detail {

// Parses the creator PID segment immediately after ".psolib." in temp files
// named "pipeline_library_<id>.psolib.<pid>[.<tick>[.<seq>]].tmp".
[[nodiscard]] inline bool TryParsePipelineLibraryTempPid(
    std::wstring_view fileName,
    DWORD& outPid) noexcept
{
    outPid = 0u;
    constexpr std::wstring_view kPrefix = L"pipeline_library_";
    constexpr std::wstring_view kMarker = L".psolib.";
    constexpr std::wstring_view kSuffix = L".tmp";

    auto asciiLower = [](wchar_t ch) noexcept -> wchar_t {
        return (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch - L'A' + L'a') : ch;
    };
    auto equalAsciiI = [&](std::wstring_view a, std::wstring_view b) noexcept -> bool {
        if (a.size() != b.size()) {
            return false;
        }
        for (size_t i = 0u; i < a.size(); ++i) {
            if (asciiLower(a[i]) != asciiLower(b[i])) {
                return false;
            }
        }
        return true;
    };

    if (fileName.size() <= kPrefix.size() + kMarker.size() + kSuffix.size()) {
        return false;
    }
    if (!equalAsciiI(fileName.substr(0u, kPrefix.size()), kPrefix) ||
        !equalAsciiI(fileName.substr(fileName.size() - kSuffix.size()), kSuffix)) {
        return false;
    }

    const size_t suffixStart = fileName.size() - kSuffix.size();
    size_t markerPos = std::wstring_view::npos;
    for (size_t i = kPrefix.size() + 1u; i + kMarker.size() < suffixStart; ++i) {
        if (equalAsciiI(fileName.substr(i, kMarker.size()), kMarker)) {
            markerPos = i;
            break;
        }
    }
    if (markerPos == std::wstring_view::npos) {
        return false;
    }

    const size_t pidStart = markerPos + kMarker.size();
    size_t pidEnd = pidStart;
    uint64_t parsed = 0ull;
    while (pidEnd < suffixStart && fileName[pidEnd] >= L'0' && fileName[pidEnd] <= L'9') {
        parsed = parsed * 10ull + static_cast<uint64_t>(fileName[pidEnd] - L'0');
        if (parsed > static_cast<uint64_t>(MAXDWORD)) {
            return false;
        }
        ++pidEnd;
    }
    if (pidEnd == pidStart || parsed == 0ull || fileName[pidEnd] != L'.') {
        return false;
    }

    outPid = static_cast<DWORD>(parsed);
    return true;
}

// Conservatively reports whether a Win32 PID is still alive. Returns false only
// when the OS confirms the PID no longer exists or has exited; access errors
// fail closed as alive so privileged/other-session writers are never disturbed.
[[nodiscard]] inline bool IsPipelineCacheProcessAlive(DWORD pid) noexcept
{
    if (pid == 0u || pid == GetCurrentProcessId()) {
        return true;
    }
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) {
        return GetLastError() != ERROR_INVALID_PARAMETER;
    }
    DWORD exitCode = 0u;
    const BOOL ok = GetExitCodeProcess(process, &exitCode);
    CloseHandle(process);
    return !ok || exitCode == STILL_ACTIVE;
}

// Sweeps orphaned "pipeline_library_*.psolib.<dead-pid>.*.tmp" files left
// behind by crashed runs. Never deletes files owned by live processes, reparse
// points, directories, or files that cannot be opened exclusively.
inline size_t SweepStalePipelineLibraryTempFiles(
    const std::filesystem::path& directory) noexcept
try
{
    if (directory.empty()) {
        return 0u;
    }
    const std::filesystem::path searchPattern = directory / L"pipeline_library_*.psolib.*.tmp";
    WIN32_FIND_DATAW findData{};
    HANDLE findHandle = FindFirstFileW(searchPattern.c_str(), &findData);
    if (findHandle == INVALID_HANDLE_VALUE) {
        return 0u;
    }
    std::vector<std::wstring> staleNames;
    do {
        if ((findData.dwFileAttributes &
             (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0u) {
            continue;
        }
        DWORD ownerPid = 0u;
        if (!TryParsePipelineLibraryTempPid(findData.cFileName, ownerPid)) {
            continue;
        }
        if (IsPipelineCacheProcessAlive(ownerPid)) {
            continue;
        }
        staleNames.emplace_back(findData.cFileName);
    } while (FindNextFileW(findHandle, &findData));
    FindClose(findHandle);

    size_t removedCount = 0u;
    for (const auto& fileName : staleNames) {
        const std::filesystem::path candidate = directory / fileName;
        // Require exclusive DELETE access without following reparse points so
        // an active writer or reader handle always skips cleanup safely.
        HANDLE file = CreateFileW(
            candidate.c_str(),
            DELETE | FILE_READ_ATTRIBUTES,
            0u,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
            nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            continue;
        }
        FILE_BASIC_INFO basicInfo{};
        if (GetFileInformationByHandleEx(file, FileBasicInfo, &basicInfo, sizeof(basicInfo)) &&
            (basicInfo.FileAttributes &
             (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0u) {
            // Aggregate-initialize to avoid the Win32 DeleteFile macro name.
            FILE_DISPOSITION_INFO disp{static_cast<BOOLEAN>(1)};
            if (SetFileInformationByHandle(
                    file, FileDispositionInfo, &disp, sizeof(disp))) {
                ++removedCount;
            }
        }
        CloseHandle(file);
    }
    return removedCount;
}
catch (...) {
    return 0u;
}

} // namespace detail

// Per-demand ceiling in addition to the shared frame wait budget.
inline constexpr uint32_t kCriticalPsoDemandTimeoutMs = 5000u;
inline constexpr uint32_t kPsoDemandPollMs = 50u;

struct PsoStageTimingStats {
    uint64_t count = 0ull;
    uint64_t totalUs = 0ull;
    uint64_t maxUs = 0ull;
};

struct PipelineLibraryTelemetry {
    uint64_t loadedCount = 0;
    uint64_t storedCount = 0;
    uint64_t pendingStoreFailureCount = 0;
    uint64_t compileMissCount = 0;
    uint64_t saveCount = 0;
    uint64_t blobBytes = 0;
    uint64_t lazyDedupHitCount = 0;
    uint64_t activeDedupEntries = 0;
    uint64_t inFlightCoalescedCount = 0;
    bool warmOnDisk = false;
    bool warmCacheServing = false;
    // Materialized (currently resident) shard count. Distinct from the
    // configured shard count returned by LibraryShardCount().
    uint32_t materializedLibraryShardCount = 1u;
    PsoStageTimingStats queueWait{};
    PsoStageTimingStats prepare{};
    PsoStageTimingStats cacheLoad{};
    PsoStageTimingStats coldCompile{};
    PsoStageTimingStats memoryThrottle{};
    // Persistent-disk scope was refused at open (SOFTWARE/REMOTE adapter
    // outside a test process, or a zero module content hash). The library
    // remains usable in memory; Path() stays empty in that case.
    uint64_t diskScopeDeniedCount = 0;
    // A store or load reused a name already bound to a different non-zero
    // descriptor fingerprint. Stores are rejected with E_INVALIDARG; loads
    // return S_FALSE (miss) without returning the resident PSO. Counted
    // once per rejected store attempt or conflicting load attempt.
    uint64_t fingerprintConflictCount = 0;
};

struct PsoWorkerPoolTelemetry {
    uint32_t cacheLoadWorkers = 0u;
    uint32_t coldCompileWorkers = 0u;
    uint32_t screenWorkers = 0u;
    uint32_t cacheQueueDepth = 0u;
    uint32_t coldQueueDepth = 0u;
    uint32_t screenQueueDepth = 0u;
    bool limitedHostRam = false;
    bool menuPrewarmBoostActive = false;
    bool commitPressure = false;
    bool moderateMemoryPressure = false;
    bool slowThrottleActive = false;
    uint64_t priorityBoostCount = 0ull;
    uint64_t memoryDeferRetryCount = 0ull;
};

[[nodiscard]] StablePipelineAdapterIdentity QueryStablePipelineAdapterIdentity(
    const LUID& luid) noexcept;

[[nodiscard]] uint64_t QuerySelfModuleContentHash() noexcept;

class TranslatedPipelineLibrary {
public:
    enum class DiskMode : uint8_t { Normal, ReadOnly, DeferredPublish };
    // Zero driverVersion queries the selected adapter; D3D12 also validates native blobs.
    // An empty cacheDirectory keeps the pipeline library in memory.
    // The cache directory has one writer. Other instances can read the
    // published snapshot and keep their own stores in memory.
    // Pass openExisting = false to start from a clean empty library (e.g. --force rebuild).
    // No persistent path is established for a SOFTWARE or REMOTE adapter
    // or when the module content hash is zero; such an instance serves
    // from memory only (see Telemetry().diskScopeDeniedCount). The WARP
    // test fixtures that construct this class directly are the sole
    // exception: a test process (executable name ending in "_test.exe",
    // or a BOXPCXS_TEST_FAULT_INJECTION test-variant object) may still
    // establish a disk path on a software adapter.
    TranslatedPipelineLibrary(ID3D12Device* device, const std::filesystem::path& cacheDirectory,
                              uint64_t driverVersion = 0, uint32_t flags = 0,
                              bool openExisting = true, DiskMode diskMode = DiskMode::Normal);
    ~TranslatedPipelineLibrary();
    TranslatedPipelineLibrary(const TranslatedPipelineLibrary&) = delete;
    TranslatedPipelineLibrary& operator=(const TranslatedPipelineLibrary&) = delete;

    [[nodiscard]] HRESULT Status() const noexcept;
    [[nodiscard]] const std::filesystem::path& Path() const noexcept;
    [[nodiscard]] bool CanPersistToDisk() const noexcept;
    // A forced prewarm replaces the previous snapshot only after all targets
    // and their queued library stores have succeeded.
    HRESULT PublishPrewarmSnapshot() noexcept;
    [[nodiscard]] PipelineLibraryTelemetry Telemetry() const noexcept;
    [[nodiscard]] bool StaticSamplerDiskCacheAllowed() const noexcept;
    [[nodiscard]] bool IsWarmLibrary() const noexcept;
    [[nodiscard]] bool IsWarmCacheServing() const noexcept;
    // Configured shard count for this library; telemetry reports the
    // materialized count as materializedLibraryShardCount.
    [[nodiscard]] uint32_t LibraryShardCount() const noexcept;
    [[nodiscard]] bool CanUseDeterministicStaticSamplerKey(
        bool hasStaticSamplers, bool allStaticSamplersPrimed) const noexcept;

    // Names must be stable across process runs and identify the full PSO,
    // including shader bytes, root-signature layout and fixed-function state.
    // TryLoad* first checks a 128-way sharded in-memory dedup table (verified by
    // descriptor fingerprint) before touching ID3D12PipelineLibrary1 on disk.
    // If the name is resident with a different non-zero fingerprint, the load
    // is a conflict: it increments Telemetry().fingerprintConflictCount,
    // leaves the resident entry unchanged, sets *out to nullptr, and returns
    // S_FALSE so the caller cold-compiles instead of receiving the wrong PSO.
    // A zero request fingerprint, a zero resident fingerprint, a null-PSO
    // placeholder, or an entry already evicted/pruned from the dedup table
    // is not a conflict; those cases keep the name-level disk-load semantics.
    HRESULT TryLoadCompute(const wchar_t* name, const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc,
                           REFIID iid, void** out, bool* outFromDedup = nullptr) noexcept;
    // Fingerprint-taking variants for callers that already computed the
    // descriptor fingerprint during preparation; the value must be exactly
    // Fingerprint*Desc(desc) for the same descriptor contents.
    HRESULT TryLoadComputeWithFingerprint(const wchar_t* name, const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc,
                           uint64_t descFingerprint,
                           REFIID iid, void** out, bool* outFromDedup = nullptr) noexcept;
    HRESULT TryLoadGraphics(const wchar_t* name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
                            REFIID iid, void** out, bool* outFromDedup = nullptr) noexcept;
    HRESULT TryLoadGraphicsWithFingerprint(const wchar_t* name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
                            uint64_t descFingerprint,
                            REFIID iid, void** out, bool* outFromDedup = nullptr) noexcept;
    HRESULT TryLoadPipeline(const wchar_t* name, const D3D12_PIPELINE_STATE_STREAM_DESC& desc,
                            REFIID iid, void** out, bool* outFromDedup = nullptr) noexcept;
    HRESULT TryLoadPipelineWithFingerprint(const wchar_t* name, const D3D12_PIPELINE_STATE_STREAM_DESC& desc,
                            uint64_t descFingerprint,
                            REFIID iid, void** out, bool* outFromDedup = nullptr) noexcept;
    // Store return contract: S_OK stored (or queued), S_FALSE means the
    // name is already stored with the same fingerprint or the key is
    // explicitly excluded from the disk library. A driver failure,
    // including E_INVALIDARG, is returned unchanged. Reusing a name with
    // a different non-zero fingerprint is rejected with E_INVALIDARG
    // (and counted in Telemetry().fingerprintConflictCount) because
    // ID3D12PipelineLibrary1 cannot replace an existing entry.
    HRESULT StorePipeline(const wchar_t* name, ID3D12PipelineState* pso) noexcept;
    HRESULT StorePipelineWithFingerprint(const wchar_t* name, ID3D12PipelineState* pso,
                                         uint64_t descFingerprint) noexcept;

    [[nodiscard]] static uint64_t FingerprintComputeDesc(
        const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc) noexcept;
    [[nodiscard]] static uint64_t FingerprintGraphicsDesc(
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept;
    [[nodiscard]] static uint64_t FingerprintStreamDesc(
        const D3D12_PIPELINE_STATE_STREAM_DESC& desc) noexcept;

    void RecordQueueWaitUs(uint64_t elapsedUs) noexcept;
    void RecordPrepareUs(uint64_t elapsedUs) noexcept;
    void RecordColdCompileUs(uint64_t elapsedUs) noexcept;
    void RecordMemoryThrottleUs(uint64_t elapsedUs) noexcept;

    using IdleTrimHook = std::function<void(uint64_t nowMs, bool force)>;

    void RegisterIdleTrimHook(const void* tag, IdleTrimHook hook) noexcept;
    void UnregisterIdleTrimHook(const void* tag) noexcept;

    void MaintainBackgroundSnapshot() noexcept;
    // Releases idle read-only shards, exclusively-owned dedup entries, and
    // (when clean and idle past the dormancy window, or when force == true)
    // the primary ID3D12PipelineLibrary1 + mapped .psolib snapshot. Subsequent
    // disk loads/stores transparently reopen the snapshot on demand.
    void TrimIdleState(bool force = false) noexcept;

    // S_OK published a snapshot, S_FALSE had no work or was rate limited.
    // Pass forceRewrite = true to publish the serialized snapshot even when no
    // new pipelines were added in this session (e.g. --force-save).
    HRESULT SaveIfDirty(bool force = false, bool forceRewrite = false) noexcept;

private:
    friend class AsyncPsoCompiler;
    void RecordInFlightCoalesced() noexcept;

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Per-frame bounded wait budget for cold-miss lazy PSO compilation on first bind.
// Configured via PC_COMPAT_D3D12_PSO_WAIT_BUDGET_MS (default 500 ms; 0 disables budgeted waiting).
// Screen passes receive max(configured, 2500 ms) unless waiting is disabled with 0.
// Compute demand uses PC_COMPAT_D3D12_COMPUTE_PSO_BUDGET_MS (default 3000 ms).
// Concurrent recording threads waiting in parallel share wall-clock budget accounting.
// Budgets reset on NotifyPresentFrameEnd(); fallback without PresentX is strictly bounded.
[[nodiscard]] uint32_t ConfiguredFramePsoWaitBudgetMs() noexcept;
[[nodiscard]] uint32_t ConfiguredFrameComputePsoBudgetMs() noexcept;
void NotifyPresentFrameEnd() noexcept;
[[nodiscard]] uint64_t RemainingFramePsoWaitBudgetUs(bool screenPassPriority = false) noexcept;
void ConsumeFramePsoWaitBudgetUs(uint64_t elapsedUs, bool screenPassPriority = false) noexcept;
// Three-tier scheduling priority for AsyncPsoCompiler workers:
// High (screen passes & urgent sync waits) > Normal (on-demand draws/dispatches)
// > BackgroundPrewarm (boot/UI background pre-warming).
enum class PsoCompilePriority : uint8_t {
    BackgroundPrewarm = 0u,
    Normal = 1u,
    High = 2u,
};

// Canonical 4-phase PSO build contract shared by synchronous build, async
// prewarm, lazy on-demand materialization, and offline precompilation:
//   Prepare -> TryLoad -> CompileAndStore -> Publish
enum class PsoBuildStage : uint8_t {
    Prepare = 0u,
    TryLoad = 1u,
    CompileAndStore = 2u,
    Publish = 3u,
};

struct PsoBuildPhaseCallbacks {
    using Pipeline = Microsoft::WRL::ComPtr<ID3D12PipelineState>;
    // Phase 1: Prepare shader/root/descriptor inputs and cache key.
    // Return S_OK to continue to TryLoad, or a failure HRESULT to abort.
    std::function<HRESULT(TranslatedPipelineLibrary*)> prepare;
    // Phase 2: Attempt 128-way dedup and on-disk PipelineLibrary lookup.
    // Return S_OK with outPso on hit, S_FALSE on miss, or FAILED to abort.
    std::function<HRESULT(TranslatedPipelineLibrary*, Pipeline& outPso, bool& outFromDedup)> tryLoad;
    // Phase 3: Create the native PSO on cache miss and store to the library.
    // Return S_OK with outPso, or a failure HRESULT.
    std::function<HRESULT(TranslatedPipelineLibrary*, Pipeline& outPso)> compileAndStore;
    // Phase 4: Publish the terminal outcome (hit, compiled, inspect miss, or failure).
    std::function<void(HRESULT hr, Pipeline pso, bool loadedFromCache, bool loadedFromDedup)> publish;
    // Optional Phase 1->2 handoff key resolver. When a job is submitted under
    // a synthetic prewarm key (for example gfx_prewarm_<gpr>) and misses Phase 2
    // TryLoad, returning the canonical PSO cache key lets the scheduler rekey
    // the cold compile or coalesce onto an already in-flight demand job.
    std::function<std::wstring()> resolveColdKey;
};

struct PsoBuildExecutionOptions {
    PsoCompilePriority priority = PsoCompilePriority::Normal;
    bool sync = false;
    bool inspectOnly = false;
    bool isScreenPass = false;
    bool isHeavyOrSlow = false;
    uint32_t waitTimeoutMs = 0u;
    // True when an external draw/dispatch demand is actively waiting on this job.
    bool isUrgentDemand = false;
    // Source shader digests this job's stages use (NEW-LARP2-04). Cold pops for
    // Normal/Background jobs are deferred while another worker is first-compiling
    // a job sharing any of these digests. Empty means never deferred.
    std::vector<std::array<uint8_t, 32>> shaderKeys;
};

// Transient compile failures (shutdown, abort, OOM) that must not poison a
// lazy PSO handle or inflate warm-serving cold-miss counters.
[[nodiscard]] inline bool IsRetryablePsoCompileFailure(HRESULT hr) noexcept
{
    return hr == HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS) ||
           hr == E_ABORT ||
           hr == E_OUTOFMEMORY;
}

// Executes the 4 canonical phases inline without a worker pool (used by
// offline precompile, warm-cache inspection, and direct sync materializers).
HRESULT ExecutePsoBuildPhasesSync(
    TranslatedPipelineLibrary* library,
    const PsoBuildPhaseCallbacks& phases,
    bool inspectOnly = false) noexcept;

class AsyncPsoCompiler {
public:
    using Pipeline = Microsoft::WRL::ComPtr<ID3D12PipelineState>;

    // Pass zero for the hardware-based default. The compiler retains the library.
    explicit AsyncPsoCompiler(std::shared_ptr<TranslatedPipelineLibrary> library,
                              unsigned workerCount = 0, bool dedicatedHost = false);
    ~AsyncPsoCompiler();
    AsyncPsoCompiler(const AsyncPsoCompiler&) = delete;
    AsyncPsoCompiler& operator=(const AsyncPsoCompiler&) = delete;

    // Canonical 4-phase submission (Prepare -> TryLoad -> CompileAndStore -> Publish).
    // All callbacks must own any inputs needed asynchronously, including stream
    // pointees and COM references. Returns S_OK when completed inline (sync=true)
    // or within waitTimeoutMs (publish guaranteed to have run before returning),
    // S_FALSE when queued or coalesced onto an in-flight async job, or FAILED(hr)
    // when rejected without invoking publish. Async jobs run Phase 1+2 on the
    // dedicated CacheLoad lane; genuine misses transition to the ColdCompile lane
    // for a Phase-2 cache recheck followed by Phase 3 CompileAndStore.
    HRESULT SubmitPhased(std::wstring key, PsoBuildPhaseCallbacks phases,
                         const PsoBuildExecutionOptions& options = {}) noexcept;
    [[nodiscard]] bool PriorityPromoteAtLeast(
        const std::wstring& key, PsoCompilePriority minPriority) noexcept;
    void BoostExecutingWorker(const std::wstring& key, bool boostUp) noexcept;
    void SetMenuPrewarmBoost(bool active) noexcept;
    [[nodiscard]] PsoWorkerPoolTelemetry WorkerPoolTelemetry() const noexcept;

    // Drains accepted work and forces a save. Call from outside callbacks.
    // Complete all racing SubmitPhased calls before destroying the compiler.
    HRESULT Shutdown() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Process-wide weak owner for cmdlist telemetry and periodic idle library trimming.
void RegisterPrimaryPsoTelemetry(
    const std::shared_ptr<TranslatedPipelineLibrary>& library,
    const std::shared_ptr<AsyncPsoCompiler>& compiler) noexcept;
void ClearPrimaryPsoTelemetryIf(
    const std::shared_ptr<TranslatedPipelineLibrary>& library,
    const std::shared_ptr<AsyncPsoCompiler>& compiler) noexcept;
[[nodiscard]] bool SnapshotPrimaryPsoTelemetry(
    PipelineLibraryTelemetry& outLib,
    PsoWorkerPoolTelemetry& outPool) noexcept;

// Native payload and full descriptor identity, independent of the shader producer.
struct PreparedComputePso {
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature;
    std::shared_ptr<const TranslatedComputePlan> plan;
    DxilBytecode dxil;
    std::wstring cacheKey;
    uint64_t descFingerprint = 0ull;
    std::array<uint8_t, 32> sourceSha256{};

    [[nodiscard]] D3D12_COMPUTE_PIPELINE_STATE_DESC MakeDesc() const noexcept
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = rootSignature.Get();
        desc.CS = {dxil.data(), dxil.size()};
        return desc;
    }
};

HRESULT TryLoadPreparedComputePso(
    TranslatedPipelineLibrary* library,
    const PreparedComputePso& prepared,
    Microsoft::WRL::ComPtr<ID3D12PipelineState>& outPso,
    bool& outFromDedup) noexcept;
HRESULT CompileAndStorePreparedComputePso(
    ID3D12Device* device,
    TranslatedPipelineLibrary* library,
    const PreparedComputePso& prepared,
    bool storeToLibrary,
    Microsoft::WRL::ComPtr<ID3D12PipelineState>& outPso,
    uint64_t* outCompileUs = nullptr,
    bool* outStoredToLibrary = nullptr) noexcept;

// Lightweight per-Present monotonic clock (ms) and 3D-frame counter for
// hot-path PSO LRU stamping without per-draw GetTickCount64 syscalls.
void AdvancePsoLruClockMs(uint64_t nowMs) noexcept;
[[nodiscard]] uint64_t CurrentPsoLruClockMs() noexcept;

// Runtime policy toggles for cold graphics ID3D12PipelineState LRU eviction.
[[nodiscard]] bool ColdPsoLruEvictionEnabled() noexcept;
[[nodiscard]] uint64_t ColdPsoLruIdleThresholdMs() noexcept;
[[nodiscard]] uint64_t ColdTemplateIdleThresholdFrames() noexcept;
[[nodiscard]] size_t ColdPsoLruMinResidentSlots() noexcept;

} // namespace pc_compat::translated_shader_cache
