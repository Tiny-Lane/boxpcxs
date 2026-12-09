#pragma once

#include "uma_upload_detile.h"
#include "uma_upload_memory.h"
#include "uma_texture_transfer_plan.h"
#include "../memory/scarlett_resource_pool_core.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <utility>
#include <vector>

namespace pc_compat {

class ScarlettUmaUploader;
struct WritableBufferQueueFence;
struct WritableBufferOwnershipChange;

namespace uma_upload {

struct ConsumerResourceWaitFilter;

// Zero-link-dependency hooks allowing translated-path texture uploads inside
// ScarlettUmaUploader::UploadTextureNow to run one unified Texture Transfer Plan
// and dispatch to the best async backend (Rdna2AsyncTextureUploader GPU Compute detile
// or UmaTextureAheadUploader async DMA Copy queue) without forcing standalone unit
// tests to link rdna2_detile_cs.obj.
struct TranslatedAsyncUploadHooks {
    // Return codes:
    //   S_OK                    : submitted asynchronously; outBytesUploaded set.
    //   S_FALSE                 : source is all-zero (skipIfAllZero) or GPU-written; caller must not upload.
    //   DXGI_ERROR_UNSUPPORTED  : declined; fall back to synchronous upload path.
    //   ERROR_NOACCESS / other  : unreadable or error.
    HRESULT (*trySubmitAsyncTexture)(
        const ScarlettUmaUploader* owner,
        ID3D12Device* device,
        ID3D12Resource& destTexture,
        const D3D12_RESOURCE_DESC& scarlettDesc,
        const ScarlettTextureLayout& layout,
        const void* cpuSrc,
        bool skipIfAllZero,
        UINT64* outBytesUploaded,
        bool* outDependencyWaitFailed) noexcept = nullptr;

    HRESULT (*waitPendingOnQueue)(ID3D12CommandQueue* consumerQueue) noexcept = nullptr;
    HRESULT (*waitPendingFilteredOnQueue)(
        ID3D12CommandQueue* consumerQueue,
        const ConsumerResourceWaitFilter* filter) noexcept = nullptr;
    void (*pollCompleted)(const ScarlettUmaUploader* owner) noexcept = nullptr;
    void (*releaseForUploader)(const ScarlettUmaUploader* owner) noexcept = nullptr;
    void (*invalidateSubresourceDedup)(ID3D12Resource* tex) noexcept = nullptr;
};

struct TranslatedAsyncUploadHookSlot {
    std::atomic<bool> registered{false};
    SRWLOCK lock = SRWLOCK_INIT;
    TranslatedAsyncUploadHooks hooks{};

    static TranslatedAsyncUploadHookSlot& Instance() noexcept
    {
        static TranslatedAsyncUploadHookSlot slot;
        return slot;
    }
};

inline void RegisterTranslatedAsyncUploadHooks(const TranslatedAsyncUploadHooks& hooks) noexcept
{
    auto& slot = TranslatedAsyncUploadHookSlot::Instance();
    AcquireSRWLockExclusive(&slot.lock);
    slot.hooks = hooks;
    const bool any =
        hooks.trySubmitAsyncTexture != nullptr ||
        hooks.waitPendingOnQueue != nullptr ||
        hooks.waitPendingFilteredOnQueue != nullptr ||
        hooks.pollCompleted != nullptr ||
        hooks.releaseForUploader != nullptr ||
        hooks.invalidateSubresourceDedup != nullptr;
    slot.registered.store(any, std::memory_order_release);
    ReleaseSRWLockExclusive(&slot.lock);
}

inline bool SnapshotTranslatedAsyncUploadHooks(TranslatedAsyncUploadHooks& outHooks) noexcept
{
    auto& slot = TranslatedAsyncUploadHookSlot::Instance();
    if (!slot.registered.load(std::memory_order_acquire)) {
        outHooks = {};
        return false;
    }
    AcquireSRWLockShared(&slot.lock);
    outHooks = slot.hooks;
    const bool active = slot.registered.load(std::memory_order_relaxed);
    ReleaseSRWLockShared(&slot.lock);
    return active;
}

inline void NotifyTranslatedUploaderDestroyed(const ScarlettUmaUploader* owner) noexcept
{
    if (!owner) {
        return;
    }
    TranslatedAsyncUploadHooks hooks{};
    if (SnapshotTranslatedAsyncUploadHooks(hooks) && hooks.releaseForUploader) {
        hooks.releaseForUploader(owner);
    }
}

inline void NotifySubresourceDedupInvalidated(ID3D12Resource* tex) noexcept
{
    if (!tex) {
        return;
    }
    TranslatedAsyncUploadHooks hooks{};
    if (SnapshotTranslatedAsyncUploadHooks(hooks) && hooks.invalidateSubresourceDedup) {
        hooks.invalidateSubresourceDedup(tex);
    }
}

} // namespace uma_upload

// UMA CPU->GPU resource upload and RDNA2 detiling engine for Desktop D3D12.
class ScarlettUmaUploader final {
public:
    static constexpr UINT64 kMaxSingleUploadBytes = pc_compat::kMaxSingleUploadBytes;

    struct Stats {
        UINT64 buffersUploaded = 0u;
        UINT64 texturesUploaded = 0u;
        UINT64 bytesUploaded = 0u;
        UINT64 skippedAllZero = 0u;
        UINT64 skippedUnreadable = 0u;
        UINT64 failed = 0u;
    };

    static std::shared_ptr<ScarlettUmaUploader> Create(ID3D12Device* device) noexcept
    {
        if (!device) {
            return nullptr;
        }
        try {
            return std::shared_ptr<ScarlettUmaUploader>(new ScarlettUmaUploader(device));
        } catch (...) {
            return nullptr;
        }
    }

    ~ScarlettUmaUploader() noexcept
    {
        uma_upload::NotifyTranslatedUploaderDestroyed(this);
        {
            std::lock_guard<std::mutex> lock(recordedStagingMutex_);
            if (!recordedStagingChunk_.pooled) {
                pool_core::SafeUnmapIfSoleOwner(
                    recordedStagingChunk_.resource.Get(), recordedStagingChunk_.data);
            }
            pool_core::SafeReleaseComOnTeardown(recordedStagingChunk_.resource);
            pool_core::SafeReleaseComOnTeardown(recordedStagingChunk_.lease);
            recordedStagingChunk_.data = nullptr;
            recordedStagingChunk_.pooled = false;
            recordedStagingUsed_ = 0ull;
        }
        recordedStagingPool_.Clear();
        std::lock_guard<std::mutex> lock(immediateMutex_);
        pool_core::SafeUnmapIfSoleOwner(immediateStaging_.resource.Get(), immediateStaging_.data);
        pool_core::SafeReleaseComOnTeardown(immediateStaging_.resource);
        immediateStaging_.data = nullptr;
        immediateStagingCapacity_ = 0ull;
        latestAsyncSubmittedFenceValue_.store(0ull, std::memory_order_release);
        pool_core::SafeReleaseComOnTeardown(immediatePendingStaging_);
        pool_core::SafeReleaseComOnTeardown(immediatePendingDestination_);
        pool_core::SafeReleaseComOnTeardown(immediateList_);
        pool_core::SafeReleaseComOnTeardown(immediateAllocator_);
        pool_core::SafeReleaseComOnTeardown(immediateFence_);
        pool_core::SafeReleaseComOnTeardown(immediateQueue_);
        if (immediateEvent_) {
            CloseHandle(immediateEvent_);
            immediateEvent_ = nullptr;
        }
    }

    ScarlettUmaUploader(const ScarlettUmaUploader&) = delete;
    ScarlettUmaUploader& operator=(const ScarlettUmaUploader&) = delete;
    ScarlettUmaUploader(ScarlettUmaUploader&&) = delete;
    ScarlettUmaUploader& operator=(ScarlettUmaUploader&&) = delete;

    // Non-blocking command-list recording path for 1D/2D/2D-array/cube/3D textures
    // (detiles RDNA2 swizzled or linear UMA bytes into a staging UPLOAD buffer).
    HRESULT RecordTextureUpload(ID3D12GraphicsCommandList& list,
                                ID3D12Resource& destTexture,
                                const D3D12_RESOURCE_DESC& scarlettDesc,
                                const void* cpuSrc,
                                D3D12_RESOURCE_STATES currentState,
                                std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& retainedStaging,
                                UINT firstSubresource = 0u,
                                UINT subresourceCount = UINT_MAX,
                                bool skipIfAllZero = true,
                                const ScarlettTextureLayout* precomputedLayout = nullptr) noexcept;

    // Immediate synchronous buffer upload on an internal lazily-created DIRECT queue.
    HRESULT UploadBufferNow(ID3D12Resource& destBuffer,
                            const void* cpuSrc,
                            UINT64 byteCount,
                            UINT64 destOffset = 0ull,
                            D3D12_RESOURCE_STATES currentState = D3D12_RESOURCE_STATE_COMMON,
                            bool skipIfAllZero = true) noexcept;

    // Immediate synchronous texture detile + upload on an internal lazily-created DIRECT queue.
    // A readable subresource was verified to be all-zero by the caller. The
    // eligibility check must still succeed after staging and any recorder wait.
    struct VerifiedZeroTextureUpload {
        bool (*isCurrent)(const void*) noexcept;
        const void* context;
    };

    HRESULT UploadTextureNow(ID3D12Resource& destTexture,
                             const D3D12_RESOURCE_DESC& scarlettDesc,
                             const void* cpuSrc,
                             D3D12_RESOURCE_STATES currentState = D3D12_RESOURCE_STATE_COMMON,
                             bool skipIfAllZero = true,
                             const ScarlettTextureLayout* precomputedLayout = nullptr,
                             UINT firstSubresource = 0u,
                             UINT subresourceCount = UINT_MAX,
                             const VerifiedZeroTextureUpload* verifiedZero = nullptr) noexcept;

    // Static callback adapter compatible with ScarlettSrvBackingResolver.
    static HRESULT UploadTextureCallback(void* context,
                                         ID3D12Device& device,
                                         ID3D12Resource& destTexture,
                                         const D3D12_RESOURCE_DESC& scarlettDesc,
                                         const void* cpuSrc) noexcept;

    // Inserts a pure GPU-side fence wait on consumerQueue when asynchronous immediate
    // uploads are still in flight on this uploader's internal queue (zero CPU stall).
    HRESULT SyncPendingImmediateUploadsOnQueue(
        ID3D12CommandQueue* consumerQueue,
        const uma_upload::ConsumerResourceWaitFilter* filter = nullptr) noexcept;

    // Releases idle recorded-staging arenas and immediate scratch buffers once unused
    // for at least minIdleMs (5s default idle spare staging release).
    UINT64 TrimIdleStaging(UINT64 minIdleMs = 5000ull) noexcept;

    Stats SnapshotStats() const noexcept
    {
        return Stats{
            buffersUploaded_.load(std::memory_order_relaxed),
            texturesUploaded_.load(std::memory_order_relaxed),
            bytesUploaded_.load(std::memory_order_relaxed),
            skippedAllZero_.load(std::memory_order_relaxed),
            skippedUnreadable_.load(std::memory_order_relaxed),
            failed_.load(std::memory_order_relaxed),
        };
    }

private:
    static constexpr UINT64 kTextureStagingChunkBytes = 2ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxPooledStagingBytes = 2ull * 1024ull * 1024ull;

    enum class StagingUsage { Dedicated, RecordedTexture, Immediate };

    struct StagingAllocation {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        Microsoft::WRL::ComPtr<pool_core::ResourcePoolLeaseToken> lease;
        std::byte* data = nullptr;
        UINT64 offset = 0ull;
        bool dedicated = false;
        bool pooled = false;

        void FinishWrite(SIZE_T bytes) const noexcept
        {
            if (dedicated) {
                const D3D12_RANGE written{0u, bytes};
                resource->Unmap(0u, &written);
            }
        }
    };

    static pool_core::PooledBufferRecycler::Config MakeRecordedStagingPoolConfig() noexcept
    {
        pool_core::PooledBufferRecycler::Config cfg{};
        cfg.heapType = D3D12_HEAP_TYPE_UPLOAD;
        cfg.initialState = D3D12_RESOURCE_STATE_GENERIC_READ;
        cfg.resourceFlags = D3D12_RESOURCE_FLAG_NONE;
        cfg.persistentMap = true;
        cfg.policy.maxEntries = 16u;
        cfg.policy.maxTotalBytes = 16ull * kTextureStagingChunkBytes;
        cfg.policy.maxEntryBytes = kTextureStagingChunkBytes;
        cfg.policy.bucketAlignBytes = 64ull * 1024ull;
        cfg.policy.maxReuseMultiplier = 1u;
        cfg.policy.budgetKind = pool_core::PoolBudgetKind::Staging;
        return cfg;
    }

    struct PreparedTextureUpload {
        Microsoft::WRL::ComPtr<ID3D12Resource> staging;
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
        UINT firstSubresource = 0u;
        UINT subresourceCount = 0u;
        UINT totalNativeSubresources = 0u;
        UINT64 stagingBytes = 0u;
    };

    explicit ScarlettUmaUploader(ID3D12Device* device) noexcept
        : device_(device)
        , recordedStagingPool_(MakeRecordedStagingPoolConfig())
    {
    }

    void RecordFailure() noexcept
    {
        failed_.fetch_add(1u, std::memory_order_relaxed);
    }

    void RecordUnreadable() noexcept
    {
        skippedUnreadable_.fetch_add(1u, std::memory_order_relaxed);
    }

    void RecordAllZero() noexcept
    {
        skippedAllZero_.fetch_add(1u, std::memory_order_relaxed);
    }

    static bool IsUploadableDestinationHeap(ID3D12Resource& resource) noexcept
    {
        return uma_upload_detail::IsUploadableTextureDestinationHeap(
            resource, /*requireStrictDeviceHeap=*/false);
    }

    HRESULT CreateUploadStagingBuffer(UINT64 bytes, Microsoft::WRL::ComPtr<ID3D12Resource>& outStaging) noexcept;

    HRESULT CreateMappedStaging(UINT64 bytes, StagingAllocation& allocation) noexcept;
    HRESULT AcquireStaging(UINT64 bytes, StagingUsage usage, StagingAllocation& allocation) noexcept;

    HRESULT PrepareBufferStaging(ID3D12Resource& destBuffer,
                                 const void* cpuSrc,
                                 UINT64 byteCount,
                                 UINT64 destOffset,
                                 bool skipIfAllZero,
                                 StagingUsage usage,
                                 Microsoft::WRL::ComPtr<ID3D12Resource>& outStaging,
                                 UINT64& outStagingOffset) noexcept;

    HRESULT PrepareTextureStaging(ID3D12Resource& destTexture,
                                  const D3D12_RESOURCE_DESC& scarlettDesc,
                                  const void* cpuSrc,
                                  UINT firstSubresource,
                                  UINT subresourceCount,
                                  bool skipIfAllZero,
                                  StagingUsage usage,
                                  PreparedTextureUpload& outPrepared,
                                  const ScarlettTextureLayout* precomputedLayout = nullptr,
                                  bool stageVerifiedZero = false) noexcept;

    static void EmitBufferCopyCommands(ID3D12GraphicsCommandList& list,
                                       ID3D12Resource& destBuffer,
                                       ID3D12Resource& stagingBuffer,
                                       UINT64 stagingOffset,
                                       UINT64 byteCount,
                                       UINT64 destOffset,
                                       D3D12_RESOURCE_STATES currentState) noexcept;

    static HRESULT EmitTextureCopyCommands(ID3D12GraphicsCommandList& list,
                                           ID3D12Resource& destTexture,
                                           const PreparedTextureUpload& prepared,
                                           D3D12_RESOURCE_STATES currentState) noexcept;

    HRESULT EnsureImmediatePipelineLocked() noexcept;

    template <typename RecordFn>
    HRESULT ExecuteImmediateLocked(ID3D12Resource& destination,
                                    const Microsoft::WRL::ComPtr<ID3D12Resource>& staging,
                                    RecordFn&& recordFn,
                                    std::span<const WritableBufferOwnershipChange> ownership = {}) noexcept;

    Microsoft::WRL::ComPtr<ID3D12Device> device_;

    pool_core::PooledBufferRecycler recordedStagingPool_;
    std::mutex recordedStagingMutex_;
    StagingAllocation recordedStagingChunk_;
    UINT64 recordedStagingUsed_ = 0ull;

    std::mutex immediateMutex_;
    StagingAllocation immediateStaging_;
    UINT64 immediateStagingCapacity_ = 0ull;
    HRESULT immediateSubmissionError_ = S_OK;
    Microsoft::WRL::ComPtr<ID3D12Resource> immediatePendingStaging_;
    Microsoft::WRL::ComPtr<ID3D12Resource> immediatePendingDestination_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> immediateQueue_;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> immediateAllocator_;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> immediateList_;
    Microsoft::WRL::ComPtr<ID3D12Fence> immediateFence_;
    std::shared_ptr<WritableBufferQueueFence> immediateWritableBufferFence_;
    HANDLE immediateEvent_ = nullptr;
    UINT64 immediateFenceValue_ = 0ull;
    std::atomic<UINT64> latestAsyncSubmittedFenceValue_{0u};
    std::atomic<UINT64> lastRecordedStagingUseMs_{0u};
    std::atomic<UINT64> lastImmediateStagingUseMs_{0u};

    std::atomic<UINT64> buffersUploaded_{0u};
    std::atomic<UINT64> texturesUploaded_{0u};
    std::atomic<UINT64> bytesUploaded_{0u};
    std::atomic<UINT64> skippedAllZero_{0u};
    std::atomic<UINT64> skippedUnreadable_{0u};
    std::atomic<UINT64> failed_{0u};
};

} // namespace pc_compat
