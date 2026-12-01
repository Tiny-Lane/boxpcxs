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

namespace pc_compat::translated_shader_cache {

// Version 5 replaces the volatile per-boot DXGI adapter LUID with a
// deterministic 64-bit identity derived from stable PCI hardware IDs and the
// UMD driver version so .psolib caches survive Windows reboots.
// Legacy v4 LUID-keyed caches are rejected rather than migrated.
inline constexpr uint32_t kStablePipelineCacheVersion = 5u;

struct StablePipelineAdapterIdentity {
    uint32_t vendorId = 0u;
    uint32_t deviceId = 0u;
    uint32_t subSysId = 0u;
    uint32_t revision = 0u;
    uint64_t driverVersion = 0u;
    bool hasHardwareIds = false;
};

// Queries reboot-stable PCI hardware IDs (VendorId, DeviceId, SubSysId,
// Revision) and the UMD driver version for the adapter identified by the
// current-boot LUID. Loads dxgi.dll dynamically so d3d12_xs.dll keeps zero
// static DXGI imports.
[[nodiscard]] inline StablePipelineAdapterIdentity QueryStablePipelineAdapterIdentity(
    const LUID& luid) noexcept
{
    using Microsoft::WRL::ComPtr;
    using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
    StablePipelineAdapterIdentity identity{};
    HMODULE module = GetModuleHandleW(L"dxgi.dll");
    const bool loadedHere = (module == nullptr);
    if (loadedHere) {
        module = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (!module) {
        return identity;
    }
    {
        const auto create = reinterpret_cast<CreateFactoryFn>(
            GetProcAddress(module, "CreateDXGIFactory1"));
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter1> adapter;
        if (create &&
            SUCCEEDED(create(IID_PPV_ARGS(factory.GetAddressOf()))) && factory &&
            SUCCEEDED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(adapter.GetAddressOf()))) &&
            adapter) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                identity.vendorId = desc.VendorId;
                identity.deviceId = desc.DeviceId;
                identity.subSysId = desc.SubSysId;
                identity.revision = desc.Revision;
                identity.hasHardwareIds = true;
            }
            LARGE_INTEGER version{};
            if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &version))) {
                identity.driverVersion = static_cast<uint64_t>(version.QuadPart);
            }
        }
    }
    if (loadedHere) {
        FreeLibrary(module);
    }
    return identity;
}

// Computes a deterministic 64-bit FNV-1a hash over stable PCI hardware IDs and
// the effective UMD driver version. Unlike volatile per-boot AdapterLuid, this
// stays identical across Windows reboots while still separating GPUs and driver
// updates into distinct cache files.
[[nodiscard]] inline uint64_t ComputeStablePipelineAdapterHash(
    const StablePipelineAdapterIdentity& identity,
    uint64_t effectiveDriverVersion) noexcept
{
    static constexpr char kDomain[] = "PCPL-ADAPTER-V5";
    uint64_t hash = 14695981039346656037ull;
    hash = detail::Fnv1a64Update(hash, kDomain, sizeof(kDomain) - 1u);
    hash = detail::Fnv1a64Update(hash, &identity.vendorId, sizeof(identity.vendorId));
    hash = detail::Fnv1a64Update(hash, &identity.deviceId, sizeof(identity.deviceId));
    hash = detail::Fnv1a64Update(hash, &identity.subSysId, sizeof(identity.subSysId));
    hash = detail::Fnv1a64Update(hash, &identity.revision, sizeof(identity.revision));
    hash = detail::Fnv1a64Update(hash, &effectiveDriverVersion, sizeof(effectiveDriverVersion));
    return hash;
}

// Populates the 64-byte on-disk PCPL v5 header with the stable adapter hash
// (stored in adapterLow/adapterHigh) and exact PCI hardware IDs (reserved[0..3])
// instead of the volatile DXGI LUID.
[[nodiscard]] inline PipelineCacheHeader MakeStablePipelineCacheHeader(
    const StablePipelineAdapterIdentity& identity,
    uint64_t effectiveDriverVersion,
    uint32_t flags = 0u) noexcept
{
    const uint64_t stableHash = ComputeStablePipelineAdapterHash(identity, effectiveDriverVersion);
    PipelineCacheHeader header{};
    header.magic = kPipelineCacheMagic;
    header.version = kStablePipelineCacheVersion;
    header.adapterLow = static_cast<uint32_t>(stableHash & 0xFFFFFFFFull);
    header.adapterHigh = static_cast<int32_t>(static_cast<uint32_t>(stableHash >> 32u));
    header.driverVersion = effectiveDriverVersion;
    header.flags = flags;
    header.reserved[0] = identity.vendorId;
    header.reserved[1] = identity.deviceId;
    header.reserved[2] = identity.subSysId;
    header.reserved[3] = identity.revision;
    header.reserved[4] = 0u;
    return header;
}

[[nodiscard]] inline uint64_t ExtractStableAdapterHash(const PipelineCacheHeader& header) noexcept
{
    return (static_cast<uint64_t>(static_cast<uint32_t>(header.adapterHigh)) << 32u) |
           static_cast<uint64_t>(header.adapterLow);
}

// Validates a v5 stable-identity .psolib header and payload checksum.
// Rejects legacy v4 LUID-keyed headers without fallback.
[[nodiscard]] inline bool ValidateStablePipelineCache(
    const PipelineCacheHeader& saved,
    const PipelineCacheHeader& expected,
    const std::byte* payload,
    size_t bytes) noexcept
{
    return bytes != 0u &&
           saved.magic == kPipelineCacheMagic &&
           saved.version == kStablePipelineCacheVersion &&
           expected.version == kStablePipelineCacheVersion &&
           saved.adapterLow == expected.adapterLow &&
           saved.adapterHigh == expected.adapterHigh &&
           saved.driverVersion == expected.driverVersion &&
           saved.flags == expected.flags &&
           saved.reserved == expected.reserved &&
           saved.payloadBytes == bytes &&
           saved.checksum == PipelineCacheChecksum(payload, bytes);
}

// Keeps the "pipeline_library_*.psolib" wildcard contract expected by tooling
// while keying the 16-hex identifier on the reboot-stable adapter hash.
[[nodiscard]] inline std::wstring FormatStablePipelineLibraryFileName(
    uint64_t stableAdapterHash)
{
    wchar_t name[64]{};
    swprintf_s(name, L"pipeline_library_%016llx.psolib",
               static_cast<unsigned long long>(stableAdapterHash));
    return std::wstring(name);
}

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
    uint64_t compileMissCount = 0;
    uint64_t saveCount = 0;
    uint64_t blobBytes = 0;
    uint64_t totalLoadUs = 0;
    uint64_t totalCompileUs = 0;
    uint64_t lazyRegisteredCount = 0;
    uint64_t lazyMaterializedCount = 0;
    uint64_t lazyCacheHitCount = 0;
    uint64_t lazyDedupHitCount = 0;
    uint64_t activeDedupEntries = 0;
    uint64_t inFlightCoalescedCount = 0;
    uint64_t prewarmSubmittedCount = 0;
    uint64_t prewarmCompletedCount = 0;
    bool warmOnDisk = false;
    bool warmCacheServing = false;
    uint32_t libraryShardCount = 1u;
    PsoStageTimingStats queueWait{};
    PsoStageTimingStats prepare{};
    PsoStageTimingStats cacheLoad{};
    PsoStageTimingStats coldCompile{};
    PsoStageTimingStats memoryThrottle{};
};

struct PsoWorkerPoolTelemetry {
    uint32_t cacheLoadWorkers = 0u;
    uint32_t coldCompileWorkers = 0u;
    uint32_t screenWorkers = 0u;
    uint32_t cacheQueueDepth = 0u;
    uint32_t coldQueueDepth = 0u;
    uint32_t screenQueueDepth = 0u;
    bool limitedHostRam = false;
    bool commitPressure = false;
    bool moderateMemoryPressure = false;
    bool slowThrottleActive = false;
    uint64_t priorityBoostCount = 0ull;
    uint64_t memoryDeferRetryCount = 0ull;
};

class TranslatedPipelineLibrary {
public:
    // Zero driverVersion queries the selected adapter; D3D12 also validates native blobs.
    // Keep one writer per adapter/cache directory. Readers can retain old snapshots.
    // Pass openExisting = false to start from a clean empty library (e.g. --force rebuild).
    TranslatedPipelineLibrary(ID3D12Device* device, const std::filesystem::path& cacheDirectory,
                              uint64_t driverVersion = 0, uint32_t flags = 0,
                              bool openExisting = true);
    ~TranslatedPipelineLibrary();
    TranslatedPipelineLibrary(const TranslatedPipelineLibrary&) = delete;
    TranslatedPipelineLibrary& operator=(const TranslatedPipelineLibrary&) = delete;

    [[nodiscard]] HRESULT Status() const noexcept;
    [[nodiscard]] const std::filesystem::path& Path() const noexcept;
    [[nodiscard]] PipelineLibraryTelemetry Telemetry() const noexcept;
    [[nodiscard]] bool StaticSamplerDiskCacheAllowed() const noexcept;
    [[nodiscard]] bool IsWarmLibrary() const noexcept;
    [[nodiscard]] bool IsWarmCacheServing() const noexcept;
    [[nodiscard]] uint32_t LibraryShardCount() const noexcept;
    [[nodiscard]] bool CanUseDeterministicStaticSamplerKey(
        bool hasStaticSamplers, bool allStaticSamplersPrimed) const noexcept;

    // Names must be stable across process runs and identify the full PSO,
    // including shader bytes, root-signature layout and fixed-function state.
    // TryLoad* first checks a 128-way sharded in-memory dedup table (verified by
    // descriptor fingerprint) before touching ID3D12PipelineLibrary1 on disk.
    HRESULT TryLoadCompute(const wchar_t* name, const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc,
                           REFIID iid, void** out, bool* outFromDedup = nullptr) noexcept;
    HRESULT TryLoadGraphics(const wchar_t* name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
                            REFIID iid, void** out, bool* outFromDedup = nullptr) noexcept;
    HRESULT TryLoadPipeline(const wchar_t* name, const D3D12_PIPELINE_STATE_STREAM_DESC& desc,
                            REFIID iid, void** out, bool* outFromDedup = nullptr) noexcept;
    HRESULT StorePipeline(const wchar_t* name, ID3D12PipelineState* pso) noexcept;
    HRESULT StorePipelineWithFingerprint(const wchar_t* name, ID3D12PipelineState* pso,
                                         uint64_t descFingerprint) noexcept;

    [[nodiscard]] static uint64_t FingerprintComputeDesc(
        const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc) noexcept;
    [[nodiscard]] static uint64_t FingerprintGraphicsDesc(
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept;
    [[nodiscard]] static uint64_t FingerprintStreamDesc(
        const D3D12_PIPELINE_STATE_STREAM_DESC& desc) noexcept;

    void NoteLazyRegistered() noexcept;
    void NoteLazyMaterialized(bool cacheHit, bool dedupHit = false) noexcept;
    void NotePrewarmSubmitted() noexcept;
    void NotePrewarmCompleted() noexcept;
    void RecordQueueWaitUs(uint64_t elapsedUs) noexcept;
    void RecordPrepareUs(uint64_t elapsedUs) noexcept;
    void RecordColdCompileUs(uint64_t elapsedUs) noexcept;
    void RecordMemoryThrottleUs(uint64_t elapsedUs) noexcept;

    [[nodiscard]] bool IsWarmCompute(const std::array<uint8_t, 32>& sha) const noexcept;
    [[nodiscard]] std::vector<std::array<uint8_t, 32>> SnapshotWarmComputeShas() const;
    void NoteWarmCompute(const std::array<uint8_t, 32>& sha, bool persistNow = false) noexcept;
    [[nodiscard]] bool IsSlowCompute(const std::array<uint8_t, 32>& sha) const noexcept;
    void NoteSlowCompute(const std::array<uint8_t, 32>& sha) noexcept;
    void SaveUsageHistory() noexcept;

    // S_OK published a snapshot, S_FALSE had no work or was rate limited.
    // Pass forceRewrite = true to publish the serialized snapshot even when no
    // new pipelines were added in this session (e.g. --force-save).
    HRESULT SaveIfDirty(bool force = false, bool forceRewrite = false) noexcept;

private:
    friend class AsyncPsoCompiler;
    void RecordCompileMiss(uint64_t elapsedUs) noexcept;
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
[[nodiscard]] bool PrewarmComputePsoEnabled() noexcept;
void NotifyPresentFrameEnd() noexcept;
void ResetFramePsoWaitBudget() noexcept;
[[nodiscard]] uint64_t RemainingFramePsoWaitBudgetUs(bool screenPassPriority = false) noexcept;
void ConsumeFramePsoWaitBudgetUs(uint64_t elapsedUs, bool screenPassPriority = false) noexcept;
// Scope a graphics demand wait in the same wall-clock ledger as compiler waits.
class GraphicsPsoWaitSlice {
public:
    GraphicsPsoWaitSlice(bool screenPassPriority, uint64_t maxUs) noexcept;
    ~GraphicsPsoWaitSlice();
    GraphicsPsoWaitSlice(const GraphicsPsoWaitSlice&) = delete;
    GraphicsPsoWaitSlice& operator=(const GraphicsPsoWaitSlice&) = delete;
    [[nodiscard]] uint64_t GrantedUs() const noexcept { return grantedUs_; }
private:
    bool screenPassPriority_;
    uint64_t grantedUs_;
};

// Three-tier scheduling priority for AsyncPsoCompiler workers:
// High (screen passes & urgent sync waits) > Normal (on-demand draws/dispatches)
// > BackgroundPrewarm (boot/UI background pre-warming).
enum class PsoCompilePriority : uint8_t {
    BackgroundPrewarm = 0u,
    Normal = 1u,
    High = 2u,
};

class AsyncPsoCompiler {
public:
    using Pipeline = Microsoft::WRL::ComPtr<ID3D12PipelineState>;
    using LoadFn = std::function<HRESULT(TranslatedPipelineLibrary&, const wchar_t*, Pipeline&)>;
    using CompileFn = std::function<HRESULT(Pipeline&)>;
    using CompletionFn = std::function<void(HRESULT, Pipeline)>;
    // Two-phase callback: runs Prepare + PipelineLibrary cache load on the
    // fast cache-load lane (unblocked by cold-compile throttling or memory
    // pressure). Returns:
    //   S_OK    -> cache hit (outPso populated; job completes immediately)
    //   S_FALSE -> cache miss (outColdCompile populated; transitions to cold lane)
    //   FAILED  -> preparation error (completes immediately with failure)
    using PrepareAndLoadFn = std::function<HRESULT(
        TranslatedPipelineLibrary*, Pipeline& outPso, CompileFn& outColdCompile)>;

    // Pass zero for the hardware-based default. The compiler retains the library.
    explicit AsyncPsoCompiler(std::shared_ptr<TranslatedPipelineLibrary> library,
                              unsigned workerCount = 0);
    ~AsyncPsoCompiler();
    AsyncPsoCompiler(const AsyncPsoCompiler&) = delete;
    AsyncPsoCompiler& operator=(const AsyncPsoCompiler&) = delete;

    // Lookup runs inline and may borrow the PSO description. Compile must own
    // all input needed later, including stream pointees and COM references.
    // S_OK delivers completion inline, S_FALSE queues or joins a background job.
    // A failed return rejects the submission without invoking completion.
    // Completion receives the creation HRESULT and an owning PSO reference.
    // The same key can coalesce async submissions. High-priority jobs run before
    // queued normal jobs, and actively waiting submissions run FIFO ahead of
    // non-waiting work in the same tier. Sync misses compile inline.
    // When sync is false and waitTimeoutMs > 0, waits up to waitTimeoutMs on the
    // job completion event before returning S_FALSE; if the job finishes within
    // the wait window, completion is guaranteed to have run before returning S_OK.
    HRESULT Submit(std::wstring key, const LoadFn& load, CompileFn compile,
                    CompletionFn completion, bool sync = false, bool highPriority = false,
                    uint32_t waitTimeoutMs = 0u) noexcept;
    HRESULT SubmitBackground(std::wstring key, const LoadFn& load, CompileFn compile,
                             CompletionFn completion, bool deferBehindSmall = false) noexcept;
    HRESULT SubmitWithPriority(std::wstring key, const LoadFn& load, CompileFn compile,
                               CompletionFn completion, PsoCompilePriority priority,
                               uint32_t waitTimeoutMs = 0u) noexcept;
    // Decoupled two-phase submission: Phase 1 (prepare + cache load) executes
    // on the dedicated cache-load lane; only genuine cache misses enter the
    // memory/slow-throttled cold-compile lane.
    HRESULT SubmitTwoPhase(std::wstring key, PrepareAndLoadFn prepareAndLoad,
                           CompletionFn completion, PsoCompilePriority priority,
                           bool isScreenPass = false, bool isHeavyOrSlow = false,
                           uint32_t waitTimeoutMs = 0u) noexcept;
    [[nodiscard]] bool PriorityPromote(const std::wstring& key, bool highPriority) noexcept;
    [[nodiscard]] bool PriorityPromoteAtLeast(
        const std::wstring& key, PsoCompilePriority minPriority) noexcept;
    void BoostExecutingWorker(const std::wstring& key, bool boostUp) noexcept;
    [[nodiscard]] PsoWorkerPoolTelemetry WorkerPoolTelemetry() const noexcept;
    [[nodiscard]] bool IsSlowThrottleActive() const noexcept;

    // Drains accepted work and forces a save. Call from outside callbacks.
    // Complete all racing Submit calls before destroying the compiler.
    HRESULT Shutdown() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Process-wide telemetry registration for periodic cmdlist_telemetry snapshots.
void RegisterPrimaryPsoTelemetry(
    const std::shared_ptr<TranslatedPipelineLibrary>& library,
    const std::shared_ptr<AsyncPsoCompiler>& compiler) noexcept;
[[nodiscard]] bool SnapshotPrimaryPsoTelemetry(
    PipelineLibraryTelemetry& outLib,
    PsoWorkerPoolTelemetry& outPool) noexcept;

// Lightweight snapshot stored when a Scarlett compute PSO is created/deserialized.
// Registration performs no DXIL disk I/O or native PSO creation on the caller;
// all preparation runs on the required compiler, during prewarm or demand.
struct LazyComputeDescriptor {
    const PackIndexEntry* entry = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    const PackCache* pack = nullptr; // Defaults to &PackCache::DefaultInstance() when null.
    std::shared_ptr<TranslatedPipelineLibrary> library;
    std::shared_ptr<AsyncPsoCompiler> compiler;
};

// Counts unique compile attempts, not title PSO aliases. Outstanding covers
// queued and executing jobs, including known-history foreground prewarm.
struct ComputePrewarmProgress {
    uint64_t queued = 0, outstanding = 0, ready = 0, failed = 0, cancelled = 0;
    uint64_t prefetched = 0, adopted = 0;
};
[[nodiscard]] ComputePrewarmProgress SnapshotComputePrewarmProgress() noexcept;

struct MaterializedComputePso {
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature;
    std::shared_ptr<const TranslatedComputePlan> plan;
    bool loadedFromCache = false;
    bool loadedFromDedup = false;
    uint64_t nativeCompileUs = 0u;
};

// Unified single-entry compute PSO materializer shared by runtime, host prewarm,
// and offline precompile_shaders so cache keys, static-sampler rules, timing
// stats, and library store paths never diverge.
struct UnifiedComputeBuildOptions {
    bool inspectOnly = false;
    bool driverWarmOnly = false;
    bool allowStaticSamplerDiskCache = true;
    bool recordSlowHistory = true;
};

struct UnifiedComputeBuildResult {
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature;
    std::shared_ptr<const TranslatedComputePlan> plan;
    std::wstring cacheKey;
    bool loadedFromCache = false;
    bool loadedFromDedup = false;
    bool compiledCold = false;
    bool missingInInspect = false;
    bool storedToLibrary = false;
    uint64_t prepareUs = 0ull;
    uint64_t cacheLoadUs = 0ull;
    uint64_t coldCompileUs = 0ull;
};

HRESULT BuildComputePsoUnified(
    ID3D12Device* device,
    const PackCache& pack,
    const PackIndexEntry& entry,
    TranslatedPipelineLibrary* library,
    const UnifiedComputeBuildOptions& options,
    UnifiedComputeBuildResult& outResult) noexcept;

// Explicit prewarm-only process: use the same device, root synthesis and
// compiler as gameplay, without returning a device to the title. The caller
// must terminate the dedicated prewarm process after releasing the device.
HRESULT RunHostComputePrewarm(ID3D12Device* device, const PackCache& pack,
                              const std::filesystem::path& manifest,
                              std::shared_ptr<TranslatedPipelineLibrary> library = nullptr) noexcept;

// Per-PSO lazy compute materializer with atomic fast path and per-entry mutex
// (never holds a global lock during driver PSO compilation).
class LazyComputePsoHandle : public std::enable_shared_from_this<LazyComputePsoHandle> {
public:
    explicit LazyComputePsoHandle(LazyComputeDescriptor desc);
    ~LazyComputePsoHandle();
    LazyComputePsoHandle(const LazyComputePsoHandle&) = delete;
    LazyComputePsoHandle& operator=(const LazyComputePsoHandle&) = delete;

    [[nodiscard]] ID3D12Device* Device() const noexcept;

    // Enqueues low-priority background pre-compilation on the attached AsyncPsoCompiler
    // without blocking the caller or performing disk I/O on the calling thread.
    // Returns S_OK if already materialized, S_FALSE if queued/in-flight/skipped.
    HRESULT EnqueueBackgroundPrewarm() noexcept;
    // Promote an actually bound or historically demanded PSO without waiting.
    void PromotePrewarmOnBind(PsoCompilePriority priority = PsoCompilePriority::Normal) noexcept;

    // Resolves the native compute PSO on first bind/dispatch using the same
    // worker preparation, disk lookup and creation as background prewarm.
    // Demanded compute shares the frame budget, keeps compilation queued,
    // and reports E_PENDING if the required producer is not ready.
    [[nodiscard]] std::shared_ptr<const MaterializedComputePso> Resolve(
        bool syncOnMiss = true,
        bool* outJustMaterialized = nullptr,
        HRESULT* outHr = nullptr) noexcept;

private:
    HRESULT EnqueueCompile(PsoCompilePriority priority) noexcept;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// 64-way sharded registry mapping title compute PSO pointers to lazy materializer handles.
class LazyComputePsoRegistry {
public:
    LazyComputePsoRegistry();
    ~LazyComputePsoRegistry();
    LazyComputePsoRegistry(const LazyComputePsoRegistry&) = delete;
    LazyComputePsoRegistry& operator=(const LazyComputePsoRegistry&) = delete;

    [[nodiscard]] static LazyComputePsoRegistry& Global() noexcept;

    bool RegisterLazy(const void* titlePsoKey, LazyComputeDescriptor desc) noexcept;
    // Proactively materializes historical warm_compute_psos.txt entries on
    // device startup before the title registers them; subsequent RegisterLazy
    // calls adopt the already-ready handles in O(1).
    void StartKnownComputePrewarm(
        ID3D12Device* device,
        const PackCache& pack,
        const std::shared_ptr<TranslatedPipelineLibrary>& library,
        const std::shared_ptr<AsyncPsoCompiler>& compiler,
        uint32_t rejectFeatureMask = kDefaultRejectFeatureMask) noexcept;
    void StopKnownComputePrewarm(ID3D12Device* device = nullptr) noexcept;
    void PromotePrewarmOnBind(const void* titlePsoKey) noexcept;
    [[nodiscard]] std::shared_ptr<const MaterializedComputePso> ResolveOnBind(
        const void* titlePsoKey,
        bool syncOnMiss = true,
        bool* outJustMaterialized = nullptr,
        HRESULT* outHr = nullptr,
        bool unregisterOnResolve = true) noexcept;
    void Unregister(const void* titlePsoKey) noexcept;
    void ClearForDevice(ID3D12Device* device) noexcept;
    void Clear() noexcept;
    [[nodiscard]] size_t PendingCount() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pc_compat::translated_shader_cache
