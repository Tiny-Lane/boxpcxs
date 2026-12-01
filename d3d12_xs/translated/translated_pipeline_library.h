#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "../scarlett_translated_shader_cache.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace pc_compat::translated_shader_cache {

// Per-demand ceiling in addition to the shared frame wait budget.
inline constexpr uint32_t kCriticalPsoDemandTimeoutMs = 5000u;
inline constexpr uint32_t kPsoDemandPollMs = 50u;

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
    uint64_t warmGfxPairsLoaded = 0;
    uint64_t warmGfxPairsRecorded = 0;
};

class TranslatedPipelineLibrary {
public:
    // Zero driverVersion queries the selected adapter; D3D12 also validates native blobs.
    // Keep one writer per adapter/cache directory. Readers can retain old snapshots.
    TranslatedPipelineLibrary(ID3D12Device* device, const std::filesystem::path& cacheDirectory,
                              uint64_t driverVersion = 0, uint32_t flags = 0);
    ~TranslatedPipelineLibrary();
    TranslatedPipelineLibrary(const TranslatedPipelineLibrary&) = delete;
    TranslatedPipelineLibrary& operator=(const TranslatedPipelineLibrary&) = delete;

    [[nodiscard]] HRESULT Status() const noexcept;
    [[nodiscard]] const std::filesystem::path& Path() const noexcept;
    [[nodiscard]] PipelineLibraryTelemetry Telemetry() const noexcept;
    [[nodiscard]] uint32_t AdapterVendorId() const noexcept;
    [[nodiscard]] bool StaticSamplerDiskCacheAllowed() const noexcept;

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
    void ClearActiveDedupCache() noexcept;
    void NotePrewarmSubmitted() noexcept;
    void NotePrewarmCompleted() noexcept;

    [[nodiscard]] static std::string FormatWarmGraphicsPairKey(
        const std::array<uint8_t, 32>& primarySha256,
        const std::array<uint8_t, 32>* psSha256,
        bool isMesh) noexcept;
    void NoteWarmGraphicsPair(const std::array<uint8_t, 32>& primarySha256,
                              const std::array<uint8_t, 32>* psSha256,
                              bool isMesh) noexcept;

    [[nodiscard]] bool IsWarmCompute(const std::array<uint8_t, 32>& sha) const noexcept;
    void NoteWarmCompute(const std::array<uint8_t, 32>& sha, bool persistNow = false) noexcept;
    [[nodiscard]] bool IsSlowCompute(const std::array<uint8_t, 32>& sha) const noexcept;
    void NoteSlowCompute(const std::array<uint8_t, 32>& sha) noexcept;
    void SaveUsageHistory() noexcept;

    // S_OK published a snapshot, S_FALSE had no work or was rate limited.
    HRESULT SaveIfDirty(bool force = false) noexcept;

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
    [[nodiscard]] bool PriorityPromote(const std::wstring& key, bool highPriority) noexcept;
    [[nodiscard]] bool PriorityPromoteAtLeast(
        const std::wstring& key, PsoCompilePriority minPriority) noexcept;

    static void NotifyPresentFrameEnd() noexcept;
    static void ResetFramePsoWaitBudget() noexcept;

    // Drains accepted work and forces a save. Call from outside callbacks.
    // Complete all racing Submit calls before destroying the compiler.
    HRESULT Shutdown() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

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

// Explicit prewarm-only process: use the same device, root synthesis and
// compiler as gameplay, without returning a device to the title. The caller
// must terminate the dedicated prewarm process after releasing the device.
HRESULT RunHostComputePrewarm(ID3D12Device* device, const PackCache& pack,
                              const std::filesystem::path& manifest) noexcept;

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
