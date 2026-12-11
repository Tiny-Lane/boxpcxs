#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include "../../uma_upload/uma_texture_transfer_plan.h"
#include "../../memory/scarlett_resource_pool_core.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <unordered_map>
#include <vector>

namespace pc_compat {
struct ScarlettTextureLayout;
namespace uma_upload { struct ConsumerResourceWaitFilter; }
}

namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal {


// Telemetry for guarded per-subresource unchanged-upload skipping.
struct SubresourceDedupStats {
    UINT64 subresourcesSkipped = 0ull;
    UINT64 subresourcesUploaded = 0ull;
    UINT64 bytesSkipped = 0ull;
    UINT64 wholeTexturesSkipped = 0ull;
    UINT64 partialTexturesTrimmed = 0ull;
    UINT64 queueWaitCrossLinks = 0ull;
    UINT64 guardAbortsMidFlight = 0ull;
    UINT64 invalidations = 0ull;
};

SubresourceDedupStats SnapshotSubresourceDedupStats() noexcept;
void InvalidateSubresourceDedupTexture(ID3D12Resource* tex) noexcept;

// Test-only one-shot failure before the native submit or shutdown Signal.
// nthSignal is 1-based after arming; 0 disarms.
void ArmCopyQueueSignalFailureForTest(UINT64 nthSignal, HRESULT failureHr) noexcept;


// Async Copy-Queue Texture Uploader:
// - Owns a dedicated D3D12_COMMAND_LIST_TYPE_COPY queue, 16-slot command allocator/list ring,
//   ID3D12Fence, and pooled mapped UPLOAD staging buffers.
// - Leaves destination textures in D3D12_RESOURCE_STATE_COMMON so Direct/Compute queues read
//   immediately via implicit state promotion once copyFence signals.
// - Supports zero-CPU-stall GPU fence handoff (QueueGpuWait) and direct Copy-Queue batch
//   submission (SubmitCopyBatch).
class UmaTextureAheadUploader final {
public:
    static constexpr size_t kRingSize = 16u;

    using SubresourceDigestResult = pc_compat::uma_upload_detail::SubresourceDigestOutput;

    struct CopyJob {
        ID3D12Resource* destTexture = nullptr;
        const D3D12_RESOURCE_DESC* scarlettDesc = nullptr;
        const D3D12_RESOURCE_DESC* nativeDesc = nullptr;
        const void* cpuSrc = nullptr;
        UINT firstSubresource = 0u;
        UINT subresourceCount = UINT_MAX;
        const pc_compat::ScarlettTextureLayout* precomputedLayout = nullptr;
        std::vector<SubresourceDigestResult>* outSubresourceDigests = nullptr;
    };

    struct BatchCompletion {
        UINT64 fenceValue = 0ull;
        HRESULT batchResult = S_OK;
        size_t succeededJobs = 0u;
    };

    using CompletionCallback = std::function<void(const BatchCompletion&)>;

    static std::shared_ptr<UmaTextureAheadUploader> Create(
        ID3D12Device* device) noexcept;

    UmaTextureAheadUploader() noexcept;
    ~UmaTextureAheadUploader() noexcept;

    UmaTextureAheadUploader(const UmaTextureAheadUploader&) = delete;
    UmaTextureAheadUploader& operator=(const UmaTextureAheadUploader&) = delete;

    HRESULT Initialize(ID3D12Device* device) noexcept;

    bool IsReady() const noexcept { return ready_.load(std::memory_order_acquire); }
    ID3D12CommandQueue* GetCopyQueue() const noexcept { return queue_.Get(); }
    ID3D12Fence* GetCopyFence() const noexcept { return fence_.Get(); }
    UINT64 GetCompletedFenceValue() const noexcept;

    // Zero-CPU-stall GPU-side fence wait on a consumer Direct or Compute queue.
    HRESULT QueueGpuWait(
        ID3D12CommandQueue* consumerQueue,
        UINT64 targetFenceValue = 0ull) noexcept;
    HRESULT QueueGpuWaitFiltered(
        ID3D12CommandQueue* consumerQueue,
        const pc_compat::uma_upload::ConsumerResourceWaitFilter* filter) noexcept;

    // Direct Copy-Queue batch submission used by linear / non-CS-detilable batch items.
    // As with SubmitBatch, a failed Signal after execution runs no callback
    // and leaves targets unavailable until the slot retires or is drained.
    HRESULT SubmitCopyBatch(
        std::span<const CopyJob> jobs,
        CompletionCallback completionCallback,
        UINT64* outFenceValue,
        std::vector<HRESULT>* outJobResults,
        bool* outDependencyWaitFailed = nullptr) noexcept;

    size_t PollCompleted() noexcept;
    UINT64 TrimIdleStaging(UINT64 nowMs) noexcept;
    // On an unconfirmed marker, keep the stopped ring alive for a retry.
    HRESULT Shutdown(DWORD timeoutMs = 5000u) noexcept;

private:
    struct MappedUploadChunk {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        Microsoft::WRL::ComPtr<pc_compat::pool_core::ResourcePoolLeaseToken> lease;
        std::byte* data = nullptr;
        UINT64 capacityBytes = 0ull;
        bool pooled = false;
        std::weak_ptr<pc_compat::PhysicalMemoryAccount> fallbackBudget;

        MappedUploadChunk() noexcept = default;
        ~MappedUploadChunk() noexcept;
        MappedUploadChunk(const MappedUploadChunk&) = delete;
        MappedUploadChunk& operator=(const MappedUploadChunk&) = delete;
    };

    struct CompletedItem {
        CompletionCallback callback;
        BatchCompletion completion;
    };

    // A collection retires at most one callback for each ring slot.
    struct CompletedCallbacks {
        std::array<CompletedItem, kRingSize> items{};
        size_t count = 0u;
    };

    struct RingSlot {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> retainedResources;
        std::vector<std::shared_ptr<MappedUploadChunk>> retainedChunks;
        CompletionCallback callback;
        size_t succeededJobs = 0u;
        UINT64 fenceValue = 0ull;
        bool inFlight = false;
        bool recording = false;
        bool allDestinationsTracked = true;
        bool signalFailed = false;
        HRESULT signalFailureHr = S_OK;
    };

    struct UnretiredUploads {
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        std::array<RingSlot, kRingSize> ring{};
    };

    HRESULT AcquireStagingSlice(
        UINT64 bytes,
        std::shared_ptr<MappedUploadChunk>& outChunk,
        std::byte*& outData,
        UINT64& outOffset) noexcept;

    HRESULT SubmitCopyBatchSingle(
        std::span<const CopyJob> jobs,
        CompletionCallback completionCallback,
        UINT64* outFenceValue,
        std::vector<HRESULT>* outJobResults,
        bool* outDependencyWaitFailed,
        size_t* outSucceededCount) noexcept;

    HRESULT DetileAndRecordSingleCopyJob(
        ID3D12GraphicsCommandList& copyList,
        const CopyJob& job,
        std::vector<std::shared_ptr<MappedUploadChunk>>& retainedChunks) noexcept;

    void CollectCompletedLocked(
        UINT64 completedFence,
        bool deviceRemoved,
        CompletedCallbacks& outCallbacks) noexcept;
    static void DispatchCallbacks(const CompletedCallbacks& callbacks) noexcept;

    mutable std::mutex ringMutex_;
    std::condition_variable ringCv_;
    std::atomic<bool> ready_{false};

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    std::array<RingSlot, kRingSize> ring_{};
    std::unique_ptr<UnretiredUploads> unretiredUploads_;
    size_t nextSlotCursor_ = 0u;
    UINT64 nextFenceValue_ = 1ull;
    UINT64 stagingIdleSinceMs_ = 0ull; // guarded by ringMutex_
    std::atomic<UINT64> lastSubmittedFence_{0ull};
    std::atomic<UINT64> lastCompletedFence_{0ull};

    pc_compat::pool_core::PooledBufferRecycler stagingPool_;
    std::mutex stagingMutex_;
    std::shared_ptr<MappedUploadChunk> activeStagingChunk_;
    UINT64 activeStagingOffset_ = 0ull;
};

// Translated-path async upload bridge connecting ScarlettUmaUploader::UploadTextureNow
// directly to Rdna2AsyncTextureUploader (GPU Compute detile) and UmaTextureAheadUploader
// (async DMA Copy queue), with automatic registration at DLL init and GPU-side fence waits.
void EnsureTranslatedAsyncUploadBridgeRegistered() noexcept;
struct TranslatedUploadPollResult {
    size_t completed = 0u;
    bool hasActiveUploaders = false;
};
TranslatedUploadPollResult PollTranslatedAsyncUploads() noexcept;
UINT64 TrimIdleTranslatedAsyncUploadStaging(UINT64 nowMs) noexcept;

} // namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal
