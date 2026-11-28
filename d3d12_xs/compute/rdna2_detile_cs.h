#pragma once

#include "../uma_upload/uma_upload_layout.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace pc_compat {

// GPU Compute Shader RDNA2 1D/2D/Array/Cube/3D texture detiler (4KB_S/D/R, 64KB_S/D/R,
// 256B_S/D/R, 4KB_3D/64KB_3D/256B_3D, including mip-tails, 2D texture arrays/cubemaps,
// 3D volume textures, 1B/2B/4B/8B/16B elements, and B4G4R4A4->RGBA8 expansion).
//
// Pipeline:
//   1. CPU performs a single linear guarded copy of raw swizzled UMA bytes into a
//      pooled mapped UPLOAD buffer (zero CPU bit-interleaving scatter loop).
//   2. Compute Shader (cs_5_0, Root Constants + Root SRV + Root UAV, zero descriptor
//      heap changes) detiles in parallel into a pooled DEFAULT UAV buffer aligned to
//      D3D12 256-byte row pitch / 512-byte placement footprints.
//   3. CopyTextureRegion copies VRAM-to-VRAM into the target ID3D12Resource texture.
//
// Dynamically loads System32 d3dcompiler_47.dll and d3d12.dll (zero static link
// dependency on d3dcompiler.lib or d3d12.lib).
class Rdna2DetileCs final {
public:
    static constexpr UINT64 kDefaultMinGpuDetileBytes = 2ull * 1024ull;
    static constexpr UINT64 kMaxSingleDetileBytes = 256ull * 1024ull * 1024ull;

    enum class DetileRejectReason : uint8_t {
        Supported = 0u,
        NotReady = 1u,
        ListType = 2u,
        VolumeOrLinear = 3u,
        FormatOrDesc = 4u,
        BelowThreshold = 5u,
        ExceedsMaxBytes = 6u,
        SubresourceRange = 7u,
        UnreadableOrError = 8u,
    };

    struct Stats {
        UINT64 uploads = 0;
        UINT64 dispatches = 0;
        UINT64 srcBytesCopied = 0;
        UINT64 dstBytesDetiled = 0;
        UINT64 uavPoolHits = 0;
        UINT64 uavPoolMisses = 0;
        UINT64 uploadPoolHits = 0;
        UINT64 uploadPoolMisses = 0;
        UINT64 barrierCalls = 0;
        UINT64 barrierTransitions = 0;
        UINT64 batchCalls = 0;
        UINT64 psoSetCalls = 0;
        UINT64 psoCacheHits = 0;
        UINT64 psoCompilations = 0;
        UINT64 bakedInputsUsed = 0;
        UINT64 bakedInputBytes = 0;
    };

    // Immutable staging snapshot of swizzled title UMA bytes baked at enqueue time
    // (BAKE_INPUTS guard) so async GPU detile never reads live mutable title memory.
    struct BakedUploadInput {
        Microsoft::WRL::ComPtr<ID3D12Resource> uploadResource;
        D3D12_GPU_VIRTUAL_ADDRESS gpuBase = 0ull;
        UINT64 totalPackedBytes = 0ull;
        UINT64 totalRawSrcBytes = 0ull;
        UINT firstSubresource = 0u;
        UINT subresourceCount = 0u;
        std::vector<UINT64> subresourceOffsets;
        std::vector<UINT64> subresourceRawBytes;
        std::shared_ptr<void> chunkKeepAlive;

        bool IsValid() const noexcept
        {
            return uploadResource != nullptr &&
                   gpuBase != 0ull &&
                   totalPackedBytes > 0ull &&
                   subresourceCount > 0u &&
                   subresourceOffsets.size() == subresourceCount &&
                   subresourceRawBytes.size() == subresourceCount;
        }
    };

    struct DetileUploadRequest {
        ID3D12Resource* destTexture = nullptr;
        const D3D12_RESOURCE_DESC* scarlettDesc = nullptr;
        const void* cpuSrc = nullptr;
        D3D12_RESOURCE_STATES currentState = D3D12_RESOURCE_STATE_COMMON;
        UINT firstSubresource = 0u;
        UINT subresourceCount = UINT_MAX;
        bool skipRangeValidation = false;
        const ScarlettTextureLayout* precomputedLayout = nullptr;
        UINT64 minBytesThreshold = kDefaultMinGpuDetileBytes;
        const D3D12_RESOURCE_DESC* precomputedNativeDesc = nullptr;
        DetileRejectReason* outRejectReason = nullptr;
        const BakedUploadInput* bakedInput = nullptr;
    };

    // Checks PC_COMPAT_D3D12_GPU_DETILE (default enabled; set to "0" to force CPU detile).
    static bool IsEnvEnabled() noexcept;

    // Checks PC_COMPAT_ASYNC_DETILE_BAKE_INPUTS (default enabled; set to "0" to disable).
    static bool IsBakeInputsEnvEnabled() noexcept;

    // Checks PC_COMPAT_D3D12_GPU_DETILE_MIN_BYTES (default kDefaultMinGpuDetileBytes = 2 KiB).
    static UINT64 DefaultMinGpuDetileBytes() noexcept;

    static std::shared_ptr<Rdna2DetileCs> Create(ID3D12Device* device) noexcept;
    static std::shared_ptr<Rdna2DetileCs> CreateAsync(ID3D12Device* device) noexcept;

    // Diagnostic process-wide compilation counters (for testing zero duplicate compilation).
    static UINT64 DiagnosticPsoCompileCount() noexcept;
    static UINT64 DiagnosticBytecodeCompileCount() noexcept;

    Rdna2DetileCs() noexcept = default;
    ~Rdna2DetileCs() noexcept;

    Rdna2DetileCs(const Rdna2DetileCs&) = delete;
    Rdna2DetileCs& operator=(const Rdna2DetileCs&) = delete;

    HRESULT Initialize(ID3D12Device* device) noexcept;
    bool IsReady() const noexcept;
    bool IsUsingWave32Pipeline() const noexcept;

    // Non-blocking async PSO pre-warming on a background worker thread.
    // Compiles DXBC bytecode, serializes root signature, and builds the D3D12
    // compute PSO off the calling thread. Multiple Rdna2DetileCs instances on the
    // same ID3D12Device* reuse the warmed-up PSO with zero duplicate compilation.
    // ShutdownWarmup() (also invoked automatically in ~Rdna2DetileCs) joins the
    // background worker deterministically with zero dangling threads or COM leaks.
    HRESULT StartAsyncWarmup(ID3D12Device* device) noexcept;
    bool IsWarmupComplete() const noexcept;
    HRESULT WaitForWarmup() noexcept;
    void ShutdownWarmup() noexcept;

    static DetileRejectReason CanDetileWithReason(
        ID3D12GraphicsCommandList& list,
        ID3D12Resource& destTexture,
        const D3D12_RESOURCE_DESC& scarlettDesc,
        const ScarlettTextureLayout& layout,
        UINT firstSubresource = 0u,
        UINT subresourceCount = UINT_MAX,
        UINT64 minBytesThreshold = kDefaultMinGpuDetileBytes,
        const D3D12_RESOURCE_DESC* precomputedNativeDesc = nullptr,
        UINT64* outTotalSwizzledBytes = nullptr) noexcept;

    static bool CanDetile(
        ID3D12GraphicsCommandList& list,
        ID3D12Resource& destTexture,
        const D3D12_RESOURCE_DESC& scarlettDesc,
        const ScarlettTextureLayout& layout,
        UINT firstSubresource = 0u,
        UINT subresourceCount = UINT_MAX,
        UINT64 minBytesThreshold = kDefaultMinGpuDetileBytes) noexcept;

    HRESULT RecordTextureDetileUpload(
        ID3D12GraphicsCommandList& list,
        ID3D12Resource& destTexture,
        const D3D12_RESOURCE_DESC& scarlettDesc,
        const void* cpuSrc,
        D3D12_RESOURCE_STATES currentState,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& retainedResources,
        UINT firstSubresource = 0u,
        UINT subresourceCount = UINT_MAX,
        bool skipRangeValidation = false,
        const ScarlettTextureLayout* precomputedLayout = nullptr,
        UINT64 minBytesThreshold = kDefaultMinGpuDetileBytes,
        const D3D12_RESOURCE_DESC* precomputedNativeDesc = nullptr,
        DetileRejectReason* outRejectReason = nullptr) noexcept;

    HRESULT RecordTextureDetileUploadBatch(
        ID3D12GraphicsCommandList& list,
        const DetileUploadRequest* requests,
        size_t requestCount,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& retainedResources,
        HRESULT* outResults = nullptr) noexcept;

    // Snapshots volatile title CPU bytes into compact immutable UPLOAD staging memory
    // immediately at enqueue time (BAKE_INPUTS) so async GPU detile never reads mutable
    // streaming memory after returning.
    HRESULT BakeUploadInput(
        D3D12_COMMAND_LIST_TYPE targetListType,
        ID3D12Resource& destTexture,
        const D3D12_RESOURCE_DESC& scarlettDesc,
        const void* cpuSrc,
        D3D12_RESOURCE_STATES currentState,
        BakedUploadInput& outBaked,
        UINT firstSubresource = 0u,
        UINT subresourceCount = UINT_MAX,
        bool skipRangeValidation = false,
        const ScarlettTextureLayout* precomputedLayout = nullptr,
        UINT64 minBytesThreshold = kDefaultMinGpuDetileBytes,
        const D3D12_RESOURCE_DESC* precomputedNativeDesc = nullptr,
        DetileRejectReason* outRejectReason = nullptr) noexcept;

    HRESULT BakeUploadInputBatch(
        D3D12_COMMAND_LIST_TYPE targetListType,
        const DetileUploadRequest* requests,
        size_t requestCount,
        std::vector<BakedUploadInput>& outBaked,
        HRESULT* outResults = nullptr) noexcept;

    Stats SnapshotStats() const noexcept;

private:
    friend class Rdna2DetilePsoWarmup;

    struct SharedDevicePsoEntry;

    static constexpr UINT64 kUploadChunkBytes = 16ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxPooledUploadBytes = 16ull * 1024ull * 1024ull;
    static constexpr size_t kMaxRetiredUploadChunks = 4u;
    static constexpr UINT64 kUavChunkBytes = 16ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxPooledUavSliceBytes = 16ull * 1024ull * 1024ull;
    static constexpr size_t kMaxRetiredUavChunks = 4u;
    static constexpr size_t kMaxPooledUavBuffers = 8u;
    static constexpr UINT64 kMaxPooledUavTotalBytes = 64ull * 1024ull * 1024ull;

    struct MappedUploadChunk {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::byte* data = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS gpuBase = 0ull;
        UINT64 capacityBytes = 0ull;

        MappedUploadChunk() noexcept = default;
        ~MappedUploadChunk() noexcept;
        MappedUploadChunk(const MappedUploadChunk&) = delete;
        MappedUploadChunk& operator=(const MappedUploadChunk&) = delete;
    };

    struct UploadSlice {
        std::shared_ptr<MappedUploadChunk> chunk;
        std::byte* data = nullptr;
        UINT64 offset = 0ull;
        D3D12_GPU_VIRTUAL_ADDRESS gpuBase = 0ull;
        bool dedicated = false;
    };

    struct UavSlice {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        UINT64 offset = 0ull;
        D3D12_GPU_VIRTUAL_ADDRESS gpuBase = 0ull;
    };

    struct PooledUavEntry {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        UINT64 sizeBytes = 0ull;
    };

    HRESULT CreateMappedUploadChunk(UINT64 bytes, std::shared_ptr<MappedUploadChunk>& outChunk) noexcept;
    HRESULT CreateDefaultUavBuffer(UINT64 bytes, Microsoft::WRL::ComPtr<ID3D12Resource>& outBuf) noexcept;
    HRESULT AcquireUploadSlice(UINT64 bytes, UploadSlice& outSlice) noexcept;
    HRESULT AcquireUavSlice(UINT64 bytes, UavSlice& outSlice) noexcept;
    HRESULT AcquireUavOutputBuffer(UINT64 bytes, Microsoft::WRL::ComPtr<ID3D12Resource>& outBuf) noexcept;
    HRESULT EnsureReadyForRecording() noexcept;
    ID3D12PipelineState* ResolveDispatchPipelineState(bool needsExtended) noexcept;
    void JoinWarmupThread() noexcept;
    HRESULT RecordTextureDetileUploadInternal(
        ID3D12GraphicsCommandList& list,
        ID3D12Resource& destTexture,
        const D3D12_RESOURCE_DESC& scarlettDesc,
        const void* cpuSrc,
        D3D12_RESOURCE_STATES currentState,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& retainedResources,
        UINT firstSubresource,
        UINT subresourceCount,
        bool skipRangeValidation,
        const ScarlettTextureLayout* precomputedLayout,
        UINT64 minBytesThreshold,
        const D3D12_RESOURCE_DESC* precomputedNativeDesc,
        DetileRejectReason* outRejectReason,
        const BakedUploadInput* bakedInput) noexcept;

    std::mutex warmupThreadMutex_;
    std::thread warmupThread_;

    std::mutex initMutex_;
    std::condition_variable initCv_;
    std::atomic<bool> ready_{false};
    std::atomic<bool> usingWave32_{false};
    std::atomic<bool> warmupStarted_{false};
    std::atomic<bool> warmupComplete_{false};
    bool warmupDone_ = false;
    HRESULT warmupStatus_ = E_PENDING;
    ID3D12Device* warmupDevice_ = nullptr;
    std::shared_ptr<SharedDevicePsoEntry> sharedPsoEntry_;
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipelineState_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> extendedPipelineState_;

    std::mutex uploadPoolMutex_;
    std::shared_ptr<MappedUploadChunk> uploadChunk_;
    UINT64 uploadChunkUsed_ = 0ull;
    std::vector<std::shared_ptr<MappedUploadChunk>> retiredUploadChunks_;

    std::mutex uavPoolMutex_;
    UavSlice uavChunk_{};
    UINT64 uavChunkUsed_ = 0ull;
    std::vector<UavSlice> retiredUavChunks_;
    std::vector<PooledUavEntry> uavPool_;
    UINT64 uavPoolTotalBytes_ = 0ull;

    std::atomic<UINT64> uploads_{0u};
    std::atomic<UINT64> dispatches_{0u};
    std::atomic<UINT64> srcBytesCopied_{0u};
    std::atomic<UINT64> dstBytesDetiled_{0u};
    std::atomic<UINT64> uavPoolHits_{0u};
    std::atomic<UINT64> uavPoolMisses_{0u};
    std::atomic<UINT64> uploadPoolHits_{0u};
    std::atomic<UINT64> uploadPoolMisses_{0u};
    std::atomic<UINT64> barrierCalls_{0u};
    std::atomic<UINT64> barrierTransitions_{0u};
    std::atomic<UINT64> batchCalls_{0u};
    std::atomic<UINT64> psoSetCalls_{0u};
    std::atomic<UINT64> psoCacheHits_{0u};
    std::atomic<UINT64> psoCompilations_{0u};
    std::atomic<UINT64> bakedInputsUsed_{0u};
    std::atomic<UINT64> bakedInputBytes_{0u};
};

// Lightweight RAII async pre-warmer for Rdna2DetileCs shader bytecode and PSO.
// Start early (e.g. immediately after ID3D12Device creation) so the first
// Rdna2DetileCs::Create(device) or RecordTextureDetileUploadBatch() reuses the
// pre-compiled PSO without stalling the first 3D frame.
class Rdna2DetilePsoWarmup final {
public:
    Rdna2DetilePsoWarmup() noexcept = default;
    ~Rdna2DetilePsoWarmup() noexcept;

    Rdna2DetilePsoWarmup(const Rdna2DetilePsoWarmup&) = delete;
    Rdna2DetilePsoWarmup& operator=(const Rdna2DetilePsoWarmup&) = delete;

    HRESULT Start(ID3D12Device* device) noexcept;
    bool IsComplete() const noexcept;
    HRESULT Wait() noexcept;
    void Shutdown() noexcept;

private:
    std::mutex threadMutex_;
    std::thread worker_;
    std::mutex stateMutex_;
    std::condition_variable stateCv_;
    std::atomic<bool> started_{false};
    std::atomic<bool> complete_{false};
    bool done_ = false;
    HRESULT status_ = E_PENDING;
    ID3D12Device* targetDevice_ = nullptr;
    std::shared_ptr<Rdna2DetileCs::SharedDevicePsoEntry> entry_;
};

// Self-contained asynchronous GPU texture detile uploader owning a dedicated
// D3D12_COMMAND_LIST_TYPE_COMPUTE (with optional DIRECT fallback) command queue,
// command allocator/list ring, isolated upload/UAV staging pools (via its own
// Rdna2DetileCs reusing the device's warmed-up PSO), and an ID3D12Fence.
//
// Contract:
//   - SubmitBatch() records and submits a batch of RDNA2 texture detile uploads
//     on the async queue and returns S_OK with the signaled fence value when at
//     least one job succeeded (or a failure HRESULT with *outFenceValue = 0 if
//     all jobs were rejected, in which case completionCallback is NOT invoked).
//   - Staging buffers, intermediate UAV buffers, and destination textures are
//     kept alive until their fence completes and PollCompleted()/WaitForFence()
//     reclaims the ring slot.
//   - Completion callbacks run in ascending fence order outside internal locks.
//   - Shutdown() (also called by ~Rdna2AsyncTextureUploader) drains all in-flight
//     GPU work, delivers remaining callbacks, and releases all COM/Win32 objects.
class Rdna2AsyncTextureUploader final {
public:
    static constexpr size_t kDefaultRingSize = 8u;
    static constexpr size_t kMinRingSize = 2u;
    static constexpr size_t kMaxRingSize = 16u;
    static constexpr size_t kDefaultMaxCoalescedJobs = 64u;
    static constexpr UINT64 kDefaultMaxCoalescedBytes = 16ull * 1024ull * 1024ull;

    struct Options {
        D3D12_COMMAND_LIST_TYPE preferredQueueType = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        bool allowDirectFallback = true;
        size_t ringSize = kDefaultRingSize;
        D3D12_COMMAND_QUEUE_PRIORITY queuePriority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        UINT32 coalesceWindowUs = 0u;
        size_t maxCoalescedJobs = kDefaultMaxCoalescedJobs;
        UINT64 maxCoalescedBytes = kDefaultMaxCoalescedBytes;
    };

    struct TextureUploadJob {
        ID3D12Resource* destTexture = nullptr;
        const D3D12_RESOURCE_DESC* scarlettDesc = nullptr;
        const void* cpuSrc = nullptr;
        D3D12_RESOURCE_STATES currentState = D3D12_RESOURCE_STATE_COMMON;
        UINT firstSubresource = 0u;
        UINT subresourceCount = UINT_MAX;
        bool skipRangeValidation = false;
        const ScarlettTextureLayout* precomputedLayout = nullptr;
        UINT64 minBytesThreshold = Rdna2DetileCs::kDefaultMinGpuDetileBytes;
        const D3D12_RESOURCE_DESC* precomputedNativeDesc = nullptr;
        uint64_t userTag = 0ull;
        const Rdna2DetileCs::BakedUploadInput* bakedInput = nullptr;
    };

    struct BatchCompletion {
        UINT64 fenceValue = 0ull;
        HRESULT batchResult = S_OK;
        std::vector<HRESULT> jobResults;
        std::vector<Rdna2DetileCs::DetileRejectReason> rejectReasons;
        std::vector<uint64_t> userTags;
        size_t succeededJobs = 0u;
    };

    using CompletionCallback = std::function<void(const BatchCompletion&)>;

    struct Stats {
        UINT64 batchesSubmitted = 0u;
        UINT64 batchesCompleted = 0u;
        UINT64 jobsSubmitted = 0u;
        UINT64 jobsSucceeded = 0u;
        UINT64 jobsRejected = 0u;
        UINT64 ringStalls = 0u;
        UINT64 lastSubmittedFence = 0u;
        UINT64 lastCompletedFence = 0u;
        D3D12_COMMAND_LIST_TYPE activeQueueType = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        UINT64 executeCalls = 0u;
        UINT64 coalescedBatches = 0u;
        UINT64 bakedJobs = 0u;
        UINT64 bakedBytes = 0u;
        bool unpacedLoadingMode = false;
    };

    static std::shared_ptr<Rdna2AsyncTextureUploader> Create(
        ID3D12Device* device,
        const Options& options = {}) noexcept;

    Rdna2AsyncTextureUploader() noexcept = default;
    ~Rdna2AsyncTextureUploader() noexcept;

    Rdna2AsyncTextureUploader(const Rdna2AsyncTextureUploader&) = delete;
    Rdna2AsyncTextureUploader& operator=(const Rdna2AsyncTextureUploader&) = delete;

    HRESULT Initialize(ID3D12Device* device, const Options& options = {}) noexcept;
    bool IsReady() const noexcept;

    D3D12_COMMAND_LIST_TYPE QueueType() const noexcept;
    ID3D12CommandQueue* GetCommandQueue() const noexcept;
    ID3D12Fence* GetFence() const noexcept;
    UINT64 GetCompletedFenceValue() const noexcept;
    UINT64 GetLastSubmittedFenceValue() const noexcept;

    HRESULT SubmitBatch(
        std::span<const TextureUploadJob> jobs,
        CompletionCallback completionCallback = {},
        UINT64* outFenceValue = nullptr,
        std::vector<HRESULT>* outJobResults = nullptr) noexcept;

    // Deferred burst queueing: deep-copies descriptors and retains destTexture COM refs so
    // multiple small texture batches coalesce into a single COMPUTE command list submission
    // when FlushQueued() is called (or automatically once maxCoalescedJobs/Bytes is reached).
    HRESULT EnqueueBatch(
        std::span<const TextureUploadJob> jobs,
        CompletionCallback completionCallback = {},
        size_t* outEnqueuedJobs = nullptr) noexcept;
    HRESULT FlushQueued(UINT64* outFenceValue = nullptr) noexcept;
    size_t PendingQueuedBatchCount() const noexcept;

    size_t PollCompleted() noexcept;
    HRESULT WaitForFence(UINT64 fenceValue, DWORD timeoutMs = INFINITE) noexcept;
    // Zero-CPU-stall GPU-side fence wait on a consumer Direct or Compute queue.
    HRESULT QueueGpuWait(
        ID3D12CommandQueue* consumerQueue,
        UINT64 targetFenceValue = 0ull) noexcept;
    void SetUnpacedLoadingMode(bool unpaced) noexcept;
    bool IsUnpacedLoadingMode() const noexcept;
    void Shutdown() noexcept;

    Stats SnapshotStats() const noexcept;
    Rdna2DetileCs::Stats SnapshotDetilerStats() const noexcept;

private:
    struct CompletedCallbackItem {
        CompletionCallback callback;
        BatchCompletion completion;
    };

    struct RingSlot {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> retainedResources;
        std::vector<CompletedCallbackItem> completedCallbacks;
        size_t logicalBatchCount = 0u;
        UINT64 fenceValue = 0ull;
        bool inFlight = false;
    };

    struct PendingSubmit {
        std::span<const TextureUploadJob> jobs;
        CompletionCallback completionCallback;
        UINT64 estimatedBytes = 0ull;
        HRESULT result = E_FAIL;
        UINT64 fenceValue = 0ull;
        std::vector<HRESULT> jobResults;
        bool claimed = false;
        bool done = false;
        bool hasBakedInputs = false;
        std::vector<Rdna2DetileCs::BakedUploadInput> bakedInputs;
        std::vector<HRESULT> bakeResults;
        std::vector<Rdna2DetileCs::DetileRejectReason> bakeRejectReasons;
    };

    struct DeferredOwnedJob {
        Microsoft::WRL::ComPtr<ID3D12Resource> destTexture;
        D3D12_RESOURCE_DESC scarlettDesc{};
        bool hasLayout = false;
        ScarlettTextureLayout layout{};
        bool hasNativeDesc = false;
        D3D12_RESOURCE_DESC nativeDesc{};
        const void* cpuSrc = nullptr;
        D3D12_RESOURCE_STATES currentState = D3D12_RESOURCE_STATE_COMMON;
        UINT firstSubresource = 0u;
        UINT subresourceCount = UINT_MAX;
        bool skipRangeValidation = false;
        UINT64 minBytesThreshold = Rdna2DetileCs::kDefaultMinGpuDetileBytes;
        uint64_t userTag = 0ull;
        bool hasBakedInput = false;
        bool bakeFailed = false;
        HRESULT bakeFailureHr = S_OK;
        Rdna2DetileCs::DetileRejectReason bakeRejectReason =
            Rdna2DetileCs::DetileRejectReason::Supported;
        Rdna2DetileCs::BakedUploadInput bakedInput{};
    };

    struct DeferredBatch {
        std::vector<DeferredOwnedJob> jobs;
        CompletionCallback completionCallback;
        UINT64 estimatedBytes = 0ull;
    };

    void CollectCompletedLocked(
        UINT64 completedFence,
        bool deviceRemoved,
        std::vector<CompletedCallbackItem>& outCallbacks) noexcept;
    static void DispatchCompletedCallbacks(std::vector<CompletedCallbackItem>& callbacks) noexcept;
    void ExecuteCoalescedWave(
        std::vector<PendingSubmit*>& waveSubmits,
        std::vector<DeferredBatch>& waveDeferred,
        UINT64* outWaveFence,
        std::vector<CompletedCallbackItem>& outCompletedCallbacks) noexcept;

    mutable std::mutex mutex_;
    std::atomic<bool> ready_{false};
    std::atomic<bool> shutdownRequested_{false};
    D3D12_COMMAND_LIST_TYPE queueType_ = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    UINT32 coalesceWindowUs_ = 0u;
    size_t maxCoalescedJobs_ = kDefaultMaxCoalescedJobs;
    UINT64 maxCoalescedBytes_ = kDefaultMaxCoalescedBytes;

    mutable std::mutex burstMutex_;
    std::condition_variable burstCv_;
    bool leaderActive_ = false;
    std::deque<PendingSubmit*> pendingSubmits_;
    std::deque<DeferredBatch> deferredBatches_;
    size_t deferredJobCount_ = 0u;
    UINT64 deferredByteCount_ = 0ull;

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    std::atomic<HANDLE> fenceEvent_{nullptr};
    std::shared_ptr<Rdna2DetileCs> detiler_;
    std::vector<RingSlot> ring_;
    size_t nextSlotCursor_ = 0u;
    UINT64 nextFenceValue_ = 1ull;

    std::atomic<UINT64> batchesSubmitted_{0u};
    std::atomic<UINT64> batchesCompleted_{0u};
    std::atomic<UINT64> jobsSubmitted_{0u};
    std::atomic<UINT64> jobsSucceeded_{0u};
    std::atomic<UINT64> jobsRejected_{0u};
    std::atomic<UINT64> ringStalls_{0u};
    std::atomic<UINT64> lastSubmittedFence_{0u};
    std::atomic<UINT64> lastCompletedFence_{0u};
    std::atomic<UINT64> executeCalls_{0u};
    std::atomic<UINT64> coalescedBatches_{0u};
    std::atomic<UINT64> bakedJobs_{0u};
    std::atomic<UINT64> bakedBytes_{0u};
    std::atomic<bool> unpacedLoadingMode_{false};
};

} // namespace pc_compat
