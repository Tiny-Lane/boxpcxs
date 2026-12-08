#pragma once

#include "../memory/scarlett_resource_pool_core.h"
#include "../uma_upload/uma_upload_layout.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace pc_compat {

// GPU RDNA2 detiler: verified additive S/D and measured GF(2) X/T modes,
// including 2D arrays/cubemaps, thin/thick 3D textures, mip-tails,
// 1/2/4/8/16-byte elements, and B4G4R4A4->RGBA8 expansion.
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

    static bool IsEnvEnabled() noexcept;
    static UINT64 DefaultMinGpuDetileBytes() noexcept;
    static std::shared_ptr<Rdna2DetileCs> Create(ID3D12Device* device) noexcept;

    Rdna2DetileCs() noexcept;
    ~Rdna2DetileCs() noexcept;

    Rdna2DetileCs(const Rdna2DetileCs&) = delete;
    Rdna2DetileCs& operator=(const Rdna2DetileCs&) = delete;

    HRESULT Initialize(ID3D12Device* device) noexcept;
    bool IsReady() const noexcept;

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

    HRESULT BakeUploadInputBatch(
        D3D12_COMMAND_LIST_TYPE targetListType,
        const DetileUploadRequest* requests,
        size_t requestCount,
        std::vector<BakedUploadInput>& outBaked,
        HRESULT* outResults = nullptr) noexcept;

    UINT64 TrimIdleChunks(bool dropActiveIfIdle = false, UINT64* outFreedUavBytes = nullptr) noexcept;
    Stats SnapshotStats() const noexcept;

private:
    friend class Rdna2DetilePsoWarmup;
    struct SharedDevicePsoEntry;

    static constexpr UINT64 kMaxPooledBatchBytes = 8ull * 1024ull * 1024ull;

    HRESULT AcquireUploadBuffer(UINT64 bytes, pool_core::PooledBufferRecycler::AcquiredBuffer& out) noexcept;
    HRESULT AcquireUavBuffer(UINT64 bytes, pool_core::PooledBufferRecycler::AcquiredBuffer& out) noexcept;
    ID3D12PipelineState* ResolveDispatchPipelineState(bool needsExtended) noexcept;

    std::mutex initMutex_;
    std::atomic<bool> ready_{false};
    std::atomic<bool> usingWave32_{false};
    std::shared_ptr<SharedDevicePsoEntry> sharedPsoEntry_;
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipelineState_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> extendedPipelineState_;

    pool_core::PooledBufferRecycler uploadRecycler_;
    pool_core::PooledBufferRecycler uavRecycler_;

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

class Rdna2DetilePsoWarmup final {
public:
    Rdna2DetilePsoWarmup() noexcept = default;
    ~Rdna2DetilePsoWarmup() noexcept;

    Rdna2DetilePsoWarmup(const Rdna2DetilePsoWarmup&) = delete;
    Rdna2DetilePsoWarmup& operator=(const Rdna2DetilePsoWarmup&) = delete;

    HRESULT Start(ID3D12Device* device) noexcept;
    HRESULT Wait() noexcept;
    void Shutdown() noexcept;

private:
    std::mutex threadMutex_;
    std::thread worker_;
    std::mutex stateMutex_;
    std::condition_variable stateCv_;
    std::atomic<bool> started_{false};
    bool done_ = false;
    HRESULT status_ = E_PENDING;
    ID3D12Device* targetDevice_ = nullptr;
    std::shared_ptr<Rdna2DetileCs::SharedDevicePsoEntry> entry_;
};

class Rdna2AsyncTextureUploader final {
public:
    static constexpr size_t kDefaultRingSize = 4u;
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
        ID3D12Device* device, const Options& options = {}) noexcept;

    Rdna2AsyncTextureUploader() noexcept = default;
    ~Rdna2AsyncTextureUploader() noexcept;

    Rdna2AsyncTextureUploader(const Rdna2AsyncTextureUploader&) = delete;
    Rdna2AsyncTextureUploader& operator=(const Rdna2AsyncTextureUploader&) = delete;

    HRESULT Initialize(ID3D12Device* device, const Options& options = {}) noexcept;
    bool IsReady() const noexcept;

    ID3D12CommandQueue* GetCommandQueue() const noexcept;
    ID3D12Fence* GetFence() const noexcept;
    UINT64 GetCompletedFenceValue() const noexcept;
    UINT64 GetLastSubmittedFenceValue() const noexcept;

    HRESULT SubmitBatch(
        std::span<const TextureUploadJob> jobs,
        CompletionCallback completionCallback = {},
        UINT64* outFenceValue = nullptr,
        std::vector<HRESULT>* outJobResults = nullptr,
        bool* outDependencyWaitFailed = nullptr) noexcept;

    size_t PollCompleted() noexcept;
    UINT64 TrimIdleStaging(bool dropActiveIfIdle = true) noexcept;
    HRESULT WaitForFence(UINT64 fenceValue, DWORD timeoutMs = INFINITE) noexcept;
    HRESULT QueueGpuWait(ID3D12CommandQueue* consumerQueue, UINT64 targetFenceValue = 0ull) noexcept;
    void SetUnpacedLoadingMode(bool unpaced) noexcept;
    void Shutdown() noexcept;

    Stats SnapshotStats() const noexcept;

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
        UINT64 fenceValue = 0ull;
        bool inFlight = false;
    };

    void CollectCompletedLocked(
        UINT64 completedFence, bool deviceRemoved,
        std::vector<CompletedCallbackItem>& outCallbacks) noexcept;
    static void DispatchCompletedCallbacks(std::vector<CompletedCallbackItem>& callbacks) noexcept;

    mutable std::mutex mutex_;
    std::mutex submitMutex_;
    std::atomic<bool> ready_{false};
    std::atomic<bool> shutdownRequested_{false};
    D3D12_COMMAND_LIST_TYPE queueType_ = D3D12_COMMAND_LIST_TYPE_COMPUTE;

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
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
    std::atomic<UINT64> lastSubmitTickMs_{0u};
    std::atomic<bool> unpacedLoadingMode_{false};
};

} // namespace pc_compat
