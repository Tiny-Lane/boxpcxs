#pragma once

#include "uma_sync_shared.h"

#include <condition_variable>
#include <deque>
#include <functional>
#include <thread>

namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal {

bool ResolveReadableUmaMipRange(UINT64 titleAddr, SIZE_T bytes, UINT64& outCpuAddr) noexcept;

bool ProbeUmaMipAcrossAllSlices(
    const pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry& umaSource,
    const pc_compat::ScarlettTextureLayout& texLayout,
    UINT level,
    bool isLargeMip0,
    bool allowZeroTail,
    bool requireExistingSyntheticBase,
    UINT64& ioSyntheticBase,
    UINT64& outAllSlicesBytes,
    bool& outHasNonZero,
    bool& outSawZeroTailRejection) noexcept;

bool IsAsyncDetileEnvEnabled() noexcept;
UINT64 DefaultAsyncDetileMinBytes() noexcept;
bool IsAheadPreUploadEnvEnabled() noexcept;
bool IsTextureHashBehindEnvEnabled() noexcept;
bool IsSubresourceDedupEnvEnabled() noexcept;
bool IsLoadUnpacedEnvEnabled() noexcept;

// Telemetry for guarded per-subresource unchanged-upload skipping.
struct SubresourceDedupStats {
    UINT64 plansEvaluated = 0ull;
    UINT64 subresourcesChecked = 0ull;
    UINT64 subresourcesSkipped = 0ull;
    UINT64 subresourcesUploaded = 0ull;
    UINT64 bytesSkipped = 0ull;
    UINT64 wholeTexturesSkipped = 0ull;
    UINT64 partialTexturesTrimmed = 0ull;
    UINT64 queueWaitCrossLinks = 0ull;
    UINT64 guardAbortsMidFlight = 0ull;
    UINT64 invalidations = 0ull;
    UINT64 trackedTextures = 0ull;
};

SubresourceDedupStats SnapshotSubresourceDedupStats() noexcept;
void InvalidateSubresourceDedupTexture(ID3D12Resource* tex) noexcept;
void InvalidateSubresourceDedupBatch(std::span<ID3D12Resource* const> textures) noexcept;

// Background full texture hashing state (TEXTURE_HASH_BEHIND):
// Strictly full byte-by-byte 128-bit hashing on background worker threads
// (NEVER sparse/sampled hashing). Main/recording threads only inspect atomic
// ready/generation state so hashing never stalls command list recording.
enum class BackgroundTexHashState : uint8_t {
    Unseen = 0u,
    Pending = 1u,
    Clean = 2u,
    Dirty = 3u,
    Unreadable = 4u,
};

struct BackgroundTexHashSpan {
    UINT64 cpuAddr = 0ull;
    UINT64 byteCount = 0ull;
};

struct BackgroundTexHashSnapshot {
    BackgroundTexHashState state = BackgroundTexHashState::Unseen;
    UINT64 generation = 0ull;
    UINT64 verifiedEpoch = 0ull;
    UINT64 dsEpoch = 0ull;
    UINT64 baseAddr = 0ull;
    UINT64 totalBytes = 0ull;
    uint64_t digestLo = 0ull;
    uint64_t digestHi = 0ull;
    bool hasCommittedDigest = false;
};

struct BackgroundTexHashStats {
    UINT64 jobsEnqueued = 0ull;
    UINT64 jobsCompleted = 0ull;
    UINT64 cleanHits = 0ull;
    UINT64 dirtyDetections = 0ull;
    UINT64 unreadableSkips = 0ull;
    UINT64 totalHashedBytes = 0ull;
    UINT64 atomicFastHits = 0ull;
    UINT64 dedupSkippedUploads = 0ull;
};

class UmaTextureBackgroundHasher final {
public:
    static constexpr size_t kShards = 64u;
    static constexpr size_t kMaxEntriesPerShard = 1024u;
    static constexpr size_t kAtomicCacheSlots = 4096u;
    static constexpr size_t kMaxQueuedJobs = 512u;

    static UmaTextureBackgroundHasher& Instance() noexcept;

    // Lock-free O(1) atomic read for main/recording threads (zero mutex, zero hashing).
    bool QueryAtomic(
        ID3D12Resource* tex,
        UINT64 baseAddr,
        UINT64 totalBytes,
        BackgroundTexHashSnapshot& outSnap) const noexcept;

    bool QueryFull(
        ID3D12Resource* tex,
        BackgroundTexHashSnapshot& outSnap) const noexcept;

    // Non-blocking enqueue of a FULL byte-by-byte 128-bit hash job onto the background
    // worker thread. Returns false if disabled, invalid, deduplicated, or queue full.
    bool EnqueueFullHashCheck(
        ID3D12Resource* tex,
        UINT64 baseAddr,
        UINT64 totalBytes,
        std::span<const BackgroundTexHashSpan> spans,
        UINT64 curEpoch,
        UINT64 curDsEpoch,
        bool commitAsBaseline = false) noexcept;

    // Commits a full 128-bit digest already computed on a background upload worker.
    UINT64 CommitFullDigest(
        ID3D12Resource* tex,
        UINT64 baseAddr,
        UINT64 totalBytes,
        uint64_t digestLo,
        uint64_t digestHi,
        UINT64 curEpoch,
        UINT64 curDsEpoch) noexcept;

    void NoteDedupSkippedUpload() noexcept;
    void Invalidate(ID3D12Resource* tex) noexcept;
    void InvalidateBatch(std::span<ID3D12Resource* const> textures) noexcept;
    void DrainAndClear() noexcept;
    void Shutdown() noexcept;
    BackgroundTexHashStats SnapshotStats() const noexcept;

private:
    UmaTextureBackgroundHasher() noexcept = default;
    ~UmaTextureBackgroundHasher() noexcept;
    UmaTextureBackgroundHasher(const UmaTextureBackgroundHasher&) = delete;
    UmaTextureBackgroundHasher& operator=(const UmaTextureBackgroundHasher&) = delete;

    struct HashEntry {
        BackgroundTexHashState state = BackgroundTexHashState::Unseen;
        UINT64 generation = 0ull;
        UINT64 verifiedEpoch = 0ull;
        UINT64 dsEpoch = 0ull;
        UINT64 queuedEpoch = 0ull;
        UINT64 baseAddr = 0ull;
        UINT64 totalBytes = 0ull;
        uint64_t committedLo = 0ull;
        uint64_t committedHi = 0ull;
        uint64_t latestLo = 0ull;
        uint64_t latestHi = 0ull;
        bool hasCommittedDigest = false;
    };

    struct HashShard {
        mutable std::mutex mutex;
        std::unordered_map<ID3D12Resource*, HashEntry> map;
        uint64_t cacheLinePad[4]{};
    };

    struct AtomicCacheSlot {
        std::atomic<UINT64> seq{0ull};
        std::atomic<uintptr_t> texKey{0u};
        std::atomic<UINT64> packedStateGen{0ull};
        std::atomic<UINT64> verifiedEpoch{0ull};
        std::atomic<UINT64> dsEpoch{0ull};
        std::atomic<UINT64> baseAddr{0ull};
        std::atomic<UINT64> totalBytes{0ull};
        std::atomic<UINT64> digestLo{0ull};
        std::atomic<UINT64> digestHi{0ull};
        uint64_t cacheLinePad[7]{};
    };

    struct QueuedHashJob {
        Microsoft::WRL::ComPtr<ID3D12Resource> tex;
        UINT64 baseAddr = 0ull;
        UINT64 totalBytes = 0ull;
        UINT64 epoch = 0ull;
        UINT64 dsEpoch = 0ull;
        bool commitAsBaseline = false;
        std::vector<BackgroundTexHashSpan> spans;
    };

    void EnsureWorkerStartedLocked() noexcept;
    void WorkerLoop() noexcept;
    void PublishAtomicSlot(ID3D12Resource* tex, const HashEntry& entry) noexcept;
    void InvalidateAtomicSlot(ID3D12Resource* tex) noexcept;

    std::array<HashShard, kShards> shards_{};
    std::array<AtomicCacheSlot, kAtomicCacheSlots> atomicCache_{};

    std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::deque<QueuedHashJob> pendingJobs_;
    std::thread worker_;
    bool workerStarted_ = false;
    std::atomic<bool> shutdownRequested_{false};
    std::atomic<UINT64> nextGeneration_{1ull};

    mutable std::atomic<UINT64> jobsEnqueued_{0ull};
    mutable std::atomic<UINT64> jobsCompleted_{0ull};
    mutable std::atomic<UINT64> cleanHits_{0ull};
    mutable std::atomic<UINT64> dirtyDetections_{0ull};
    mutable std::atomic<UINT64> unreadableSkips_{0ull};
    mutable std::atomic<UINT64> totalHashedBytes_{0ull};
    mutable std::atomic<UINT64> atomicFastHits_{0ull};
    mutable std::atomic<UINT64> dedupSkippedUploads_{0ull};
};

// Loading/transition unpaced upload controller (LOAD_UNPACED):
// Lifts per-frame upload byte throttling during loading screens, transitions, and
// high-DirectStorage streaming bursts, then smoothly ramps pacing back in during
// steady-state 3D rendering (always respecting VRAM pressure safety caps).
struct LoadUnpacedState {
    bool unpacedActive = false;
    UINT32 budgetMultiplierPermille = 1000u; // 1000 = 1.0x steady-state, up to 4000 = 4.0x loading
    UINT64 recentDStorageBytes = 0ull;
    UINT64 recentDStorageRanges = 0ull;
    UINT64 recent3dDraws = 0ull;
};

LoadUnpacedState QueryLoadUnpacedState(
    const ActivePassSharedState* shared = nullptr,
    bool isWarmupFrame = false) noexcept;

pc_compat::Rdna2DetileCs* GetOrInitGpuDetiler(
    UmaUpgradeState* state,
    ID3D12GraphicsCommandList* desktopList) noexcept;

void PollAsyncAndAheadCompletions(UmaUpgradeState* state, bool forcePoll = false) noexcept;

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

    struct SubresourceDigestResult {
        UINT subresource = 0u;
        UINT64 spanBytes = 0ull;
        uint64_t digestLo = 0ull;
        uint64_t digestHi = 0ull;
    };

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
        std::vector<HRESULT> jobResults;
    };

    using CompletionCallback = std::function<void(const BatchCompletion&)>;

    static std::shared_ptr<UmaTextureAheadUploader> Create(
        ID3D12Device* device) noexcept;

    UmaTextureAheadUploader() noexcept = default;
    ~UmaTextureAheadUploader() noexcept;

    UmaTextureAheadUploader(const UmaTextureAheadUploader&) = delete;
    UmaTextureAheadUploader& operator=(const UmaTextureAheadUploader&) = delete;

    HRESULT Initialize(ID3D12Device* device) noexcept;

    bool IsReady() const noexcept { return ready_.load(std::memory_order_acquire); }
    ID3D12CommandQueue* GetCopyQueue() const noexcept { return queue_.Get(); }
    ID3D12Fence* GetCopyFence() const noexcept { return fence_.Get(); }
    UINT64 GetCompletedFenceValue() const noexcept;
    UINT64 GetUploaderSerial() const noexcept { return uploaderSerial_.load(std::memory_order_acquire); }
    UINT64 GetLastSubmittedFenceValue() const noexcept;

    // Zero-CPU-stall GPU-side fence wait on a consumer Direct or Compute queue.
    HRESULT QueueGpuWait(
        ID3D12CommandQueue* consumerQueue,
        UINT64 targetFenceValue = 0ull) noexcept;

    // Direct Copy-Queue batch submission used by linear / non-CS-detilable batch items.
    HRESULT SubmitCopyBatch(
        std::span<const CopyJob> jobs,
        CompletionCallback completionCallback,
        UINT64* outFenceValue,
        std::vector<HRESULT>* outJobResults) noexcept;

    size_t PollCompleted() noexcept;
    UINT64 TrimIdleStaging() noexcept;
    void InvalidateTargeted(std::span<ID3D12Resource* const> textures) noexcept;
    void Shutdown() noexcept;

private:
    struct MappedUploadChunk {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::byte* data = nullptr;
        UINT64 capacityBytes = 0ull;
        bool trackedInBudget = false;

        MappedUploadChunk() noexcept = default;
        ~MappedUploadChunk() noexcept;
        MappedUploadChunk(const MappedUploadChunk&) = delete;
        MappedUploadChunk& operator=(const MappedUploadChunk&) = delete;
    };

    struct CompletedItem {
        UINT64 fenceValue = 0ull;
        CompletionCallback callback;
        BatchCompletion completion;
    };

    struct RingSlot {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> retainedResources;
        std::vector<std::shared_ptr<MappedUploadChunk>> retainedChunks;
        CompletionCallback callback;
        std::vector<HRESULT> jobResults;
        UINT64 fenceValue = 0ull;
        bool inFlight = false;
        bool recording = false;
    };

    HRESULT AcquireStagingSlice(
        UINT64 bytes,
        std::shared_ptr<MappedUploadChunk>& outChunk,
        std::byte*& outData,
        UINT64& outOffset) noexcept;

    HRESULT DetileAndRecordSingleCopyJob(
        ID3D12GraphicsCommandList& copyList,
        const CopyJob& job,
        std::vector<std::shared_ptr<MappedUploadChunk>>& retainedChunks) noexcept;

    void CollectCompletedLocked(
        UINT64 completedFence,
        bool deviceRemoved,
        std::vector<CompletedItem>& outCallbacks) noexcept;
    static void DispatchCallbacks(std::vector<CompletedItem>& items) noexcept;

    mutable std::mutex ringMutex_;
    std::condition_variable ringCv_;
    std::atomic<bool> ready_{false};

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    HANDLE ringWaitEvent_ = nullptr;
    std::array<RingSlot, kRingSize> ring_{};
    size_t nextSlotCursor_ = 0u;
    UINT64 nextFenceValue_ = 1ull;
    std::atomic<UINT64> lastSubmittedFence_{0ull};
    std::atomic<UINT64> lastCompletedFence_{0ull};
    std::atomic<UINT64> uploaderSerial_{0ull};

    std::mutex stagingMutex_;
    std::shared_ptr<MappedUploadChunk> activeStagingChunk_;
    UINT64 activeStagingOffset_ = 0ull;
    std::vector<std::shared_ptr<MappedUploadChunk>> idleStagingChunks_;
};

// Translated-path async upload bridge connecting ScarlettUmaUploader::UploadTextureNow
// directly to Rdna2AsyncTextureUploader (GPU Compute detile) and UmaTextureAheadUploader
// (async DMA Copy queue), with automatic registration at DLL init and GPU-side fence waits.
void EnsureTranslatedAsyncUploadBridgeRegistered() noexcept;
void PollTranslatedAsyncUploads() noexcept;
UINT64 TrimIdleTranslatedAsyncStaging() noexcept;
void ShutdownTranslatedAsyncUploadBridge() noexcept;

} // namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal
