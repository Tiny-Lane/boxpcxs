#pragma once

#include "uma_sync_shared.h"

#include <condition_variable>
#include <deque>
#include <functional>
#include <thread>

namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal {

// Per-texture atomic Copy-Queue pre-upload state machine:
//   None (0)      -> unclaimed
//   Pending (1)   -> claimed for background Copy-Queue detile + upload
//   Submitted (2) -> CopyTextureRegion submitted on D3D12_COMMAND_LIST_TYPE_COPY; copyFence valid
//   Done (3)      -> copyFence completed and resident mip span published to L2 / shared (LISTED)
enum class AheadTexState : uint8_t {
    None = 0u,
    Pending = 1u,
    Submitted = 2u,
    Done = 3u,
};

enum class AheadUrgentOutcome : uint8_t {
    Unclaimed = 0u,
    Ready = 1u,
    NeedSync = 2u,
};

struct ContiguousMipProbeResult {
    bool found = false;
    UINT mipStart = 0u;
    UINT mipCount = 0u;
    UINT64 firstMipBytes = 0ull;
    UINT64 cumulativeBytes = 0ull;
    UINT64 syntheticBase = 0ull;
    bool isLowerMipFill = false;
    std::array<UINT64, std::tuple_size_v<decltype(pc_compat::ScarlettTextureLayout::mips)>> prefixBytes{};
};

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

bool ProbeContiguousMipSpan(
    const pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry& umaSource,
    const pc_compat::ScarlettTextureLayout& texLayout,
    UINT rangeBegin,
    UINT rangeEnd,
    bool hasExisting,
    bool isLowerFill,
    bool allowZeroTail,
    ContiguousMipProbeResult& outRes,
    bool& ioSawZeroTailRejection) noexcept;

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

void NotifyFrameActivityForLoadUnpaced(
    UINT64 frameIndex,
    UINT64 draws3d,
    bool isScene3dActive) noexcept;

UINT64 ComputeEffectiveAheadUploadBudgetBytes(
    UINT64 baseBudgetBytes,
    const ActivePassSharedState* shared = nullptr,
    bool isWarmupFrame = false) noexcept;

pc_compat::Rdna2DetileCs* GetOrInitGpuDetiler(
    UmaUpgradeState* state,
    ID3D12GraphicsCommandList* desktopList) noexcept;

pc_compat::Rdna2AsyncTextureUploader* GetOrInitAsyncDetileUploader(
    UmaUpgradeState* state,
    ID3D12GraphicsCommandList* desktopList) noexcept;

UmaTextureAheadUploader* GetOrInitAheadUploader(
    UmaUpgradeState* state,
    ID3D12GraphicsCommandList* desktopList,
    const std::shared_ptr<ActivePassSharedState>& shared) noexcept;

UmaTextureAheadUploader* GetOrInitAheadUploaderFromResource(
    UmaUpgradeState* state,
    ID3D12Resource* anyDeviceResource,
    const std::shared_ptr<ActivePassSharedState>& shared) noexcept;

void PollAsyncAndAheadCompletions(UmaUpgradeState* state, bool forcePoll = false) noexcept;

// Clean-room Proactive Copy-Queue Texture Pre-Uploader:
// - Owns a dedicated D3D12_COMMAND_LIST_TYPE_COPY queue, 16-slot command allocator/list ring,
//   ID3D12Fence, pooled mapped UPLOAD staging buffers, and background upload worker threads.
// - Bounded by a configurable in-flight byte budget (default 96 MiB on >=16 GiB RAM, 48 MiB
//   otherwise, dynamically adapted via ScarlettVramBudget), batched up to 16 MiB / 64 textures
//   per Copy Queue submission.
// - Leaves destination textures in D3D12_RESOURCE_STATE_COMMON so Direct/Compute queues read
//   immediately via implicit state promotion once copyFence signals.
// - Supports zero-CPU-stall GPU fence handoff (QueueGpuWait) and clean urgent demand
//   expedition + fence synchronization so recording threads never fall back to gray textures
//   or re-upload synchronously on the 3D Direct command list.
class UmaTextureAheadUploader final {
public:
    static constexpr size_t kRingSize = 16u;
    static constexpr size_t kDefaultMaxBatchTextures = 64u;
    static constexpr UINT64 kDefaultMaxBatchBytes = 16ull * 1024ull * 1024ull;
    static constexpr size_t kDefaultWorkerCount = 2u;
    static constexpr size_t kStateShards = 64u;
    static constexpr size_t kAtomicStateSlots = 4096u;
    static constexpr size_t kMaxEntriesPerShard = 1024u;

    struct Options {
        UINT64 inFlightByteBudget = 0ull; // 0 => auto (96 MiB on >=16 GiB RAM, 48 MiB otherwise)
        UINT64 maxBatchBytes = kDefaultMaxBatchBytes;
        size_t maxBatchTextures = kDefaultMaxBatchTextures;
        size_t workerCount = kDefaultWorkerCount;
        bool startBackgroundWorkers = true;
    };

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
        bool computeFullHash = false;
        bool skipIfDigestMatches = false;
        uint64_t expectedDigestLo = 0ull;
        uint64_t expectedDigestHi = 0ull;
        uint64_t* outFullDigestLo = nullptr;
        uint64_t* outFullDigestHi = nullptr;
        UINT64* outHashedBytes = nullptr;
        std::vector<SubresourceDigestResult>* outSubresourceDigests = nullptr;
    };

    struct BatchCompletion {
        UINT64 fenceValue = 0ull;
        HRESULT batchResult = S_OK;
        std::vector<HRESULT> jobResults;
    };

    using CompletionCallback = std::function<void(const BatchCompletion&)>;

    struct UrgentWaitTicket {
        size_t reqIndex = 0u;
        ID3D12Resource* tex = nullptr;
        UINT minAllowedMip = 0u;
        bool wantCutout = false;
    };

    static std::shared_ptr<UmaTextureAheadUploader> Create(
        ID3D12Device* device,
        const std::weak_ptr<ActivePassSharedState>& sharedState,
        const Options& options = {}) noexcept;

    UmaTextureAheadUploader() noexcept = default;
    ~UmaTextureAheadUploader() noexcept;

    UmaTextureAheadUploader(const UmaTextureAheadUploader&) = delete;
    UmaTextureAheadUploader& operator=(const UmaTextureAheadUploader&) = delete;

    HRESULT Initialize(
        ID3D12Device* device,
        const std::weak_ptr<ActivePassSharedState>& sharedState,
        const Options& options = {}) noexcept;

    bool IsReady() const noexcept { return ready_.load(std::memory_order_acquire); }
    bool HasBackgroundWorkers() const noexcept { return workersActive_.load(std::memory_order_acquire); }
    ID3D12CommandQueue* GetCopyQueue() const noexcept { return queue_.Get(); }
    ID3D12Fence* GetCopyFence() const noexcept { return fence_.Get(); }
    UINT64 GetCompletedFenceValue() const noexcept;
    UINT64 GetUploaderSerial() const noexcept { return uploaderSerial_.load(std::memory_order_acquire); }
    UINT64 GetLastSubmittedFenceValue() const noexcept;
    UINT64 InFlightBytes() const noexcept { return inFlightBytes_.load(std::memory_order_acquire); }
    UINT64 EffectiveInFlightBudgetBytes() const noexcept;

    // Proactively claims (NONE -> PENDING) a newly created / first-seen COMMON UMA texture
    // when resident non-zero source bytes are available and queues it for background Copy-Queue
    // detile + DMA upload.
    bool TryEnqueueFirstSeen(
        ID3D12Resource* tex,
        const pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry& umaSource,
        UINT preferredMinMip,
        UINT64 curEvictionEpoch) noexcept;

    // Queries current ahead state for tex at curEvictionEpoch. If Completed on the GPU, publishes
    // immediately and returns AheadUrgentOutcome::Ready; if Pending or Submitted, returns NeedSync.
    AheadUrgentOutcome InspectForDraw(
        ID3D12Resource* tex,
        UINT64 curEvictionEpoch,
        UINT& outMip,
        UINT& outCount) noexcept;

    // Lock-free O(1) atomic query of ready/generation state for main/recording threads.
    bool TryQueryReadyAtomic(
        ID3D12Resource* tex,
        UINT64 curEvictionEpoch,
        AheadTexState& outState,
        UINT64& outGeneration,
        UINT& outMip,
        UINT& outCount) const noexcept;

    // Synchronizes a single PENDING/SUBMITTED texture for single-draw path: expedites onto the
    // Copy Queue if still queued, waits cleanly on copyFence, publishes to L2/shared, and outputs
    // resident (mip, count). Returns false only if source bytes were unreadable/zero.
    bool SyncUrgentSingle(
        ID3D12Resource* tex,
        UINT64 curEvictionEpoch,
        UINT& outMip,
        UINT& outCount) noexcept;

    // Batch urgent synchronization: expedites any unstarted PENDING tickets onto the Copy Queue
    // in a coalesced batch, waits once for the highest required copyFence, publishes all completed
    // textures to L2/shared, and returns true for each ticket that is now resident.
    void ResolveUrgentBatch(
        std::span<const UrgentWaitTicket> tickets,
        UINT64 curEvictionEpoch,
        std::vector<uint8_t>& outResolvedFlags,
        std::vector<PublishedMipSpan>& outSpans) noexcept;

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
    HRESULT WaitForCopyFence(UINT64 targetFenceValue, DWORD timeoutMs = 5000u) noexcept;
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

    struct AheadRecord {
        UINT64 evictionEpoch = 0ull;
        AheadTexState state = AheadTexState::None;
        bool workerClaimed = false;
        UINT64 generation = 0ull;
        UINT64 fenceValue = 0ull;
        UINT64 reservedBytes = 0ull;
        UINT mipStart = 0u;
        UINT mipCount = 0u;
        UINT usableMipCount = 0u;
        UINT64 umaBaseAddress = 0ull;
        UINT64 umaBackingBytes = 0ull;
    };

    struct AtomicAheadSlot {
        std::atomic<UINT64> seq{0ull};
        std::atomic<uintptr_t> texKey{0u};
        std::atomic<UINT64> evictionEpoch{0ull};
        std::atomic<UINT64> generation{0ull};
        std::atomic<UINT64> packedStateMipCount{0ull};
        uint64_t cacheLinePad[3]{};
    };

    struct AheadStateShard {
        mutable std::mutex mutex;
        std::condition_variable cv;
        std::unordered_map<ID3D12Resource*, AheadRecord> map;
        uint64_t cacheLinePad[4]{};
    };

    struct QueuedAheadJob {
        Microsoft::WRL::ComPtr<ID3D12Resource> tex;
        pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry umaSource{};
        UINT preferredMinMip = 0u;
        UINT64 evictionEpoch = 0ull;
        UINT64 reservedBytes = 0ull;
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

    void WorkerLoop() noexcept;
    void ProcessQueuedJobsBatch(std::vector<QueuedAheadJob>& batch) noexcept;
    void CollectCompletedLocked(
        UINT64 completedFence,
        bool deviceRemoved,
        std::vector<CompletedItem>& outCallbacks) noexcept;
    static void DispatchCallbacks(std::vector<CompletedItem>& items) noexcept;
    void PublishAtomicAheadState(ID3D12Resource* tex, const AheadRecord& rec) noexcept;
    void InvalidateAtomicAheadState(ID3D12Resource* tex) noexcept;

    mutable std::mutex ringMutex_;
    std::condition_variable ringCv_;
    std::atomic<bool> ready_{false};
    std::atomic<bool> workersActive_{false};
    std::atomic<bool> shutdownRequested_{false};
    Options options_{};
    std::weak_ptr<ActivePassSharedState> sharedWeak_;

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

    std::array<AheadStateShard, kStateShards> stateShards_{};
    std::array<AtomicAheadSlot, kAtomicStateSlots> atomicStateCache_{};
    std::atomic<UINT64> nextAheadGeneration_{1ull};
    std::atomic<UINT64> activeAheadEntries_{0ull};
    std::atomic<UINT64> inFlightBytes_{0ull};

    std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::deque<QueuedAheadJob> pendingJobs_;
    std::vector<std::thread> workers_;
};

void SubmitAsyncComputeDetileSubBatch(
    ScarlettCommandList* self,
    const std::shared_ptr<ActivePassSharedState>& shared,
    UmaUpgradeState* upgrades,
    pc_compat::Rdna2AsyncTextureUploader* asyncUploader,
    UINT64 curEvictionEpoch,
    UINT64 curFrame,
    UINT64 curFrameIndex,
    UINT64 curXmemMapGen,
    bool isWarmupFrame,
    UINT64 maxUploadBytesPerFrame,
    std::vector<BatchPendingDetileItem>& pendingAsync,
    std::vector<size_t>& outSubmittedReqIndices,
    std::vector<BatchFallbackItem>& outFallbackItems,
    UINT64& ioBatchAccountedUploadUs) noexcept;

void SubmitAsyncCopySubBatch(
    ScarlettCommandList* self,
    const std::shared_ptr<ActivePassSharedState>& shared,
    UmaUpgradeState* upgrades,
    UmaTextureAheadUploader* aheadUploader,
    UINT64 curEvictionEpoch,
    UINT64 curFrame,
    UINT64 curFrameIndex,
    UINT64 curXmemMapGen,
    bool isWarmupFrame,
    UINT64 maxUploadBytesPerFrame,
    std::vector<BatchPendingDetileItem>& pendingAsyncCopy,
    std::vector<size_t>& outSubmittedReqIndices,
    std::vector<BatchFallbackItem>& outFallbackItems,
    UINT64& ioBatchAccountedUploadUs) noexcept;

// Translated-path async upload bridge connecting ScarlettUmaUploader::UploadTextureNow
// directly to Rdna2AsyncTextureUploader (GPU Compute detile) and UmaTextureAheadUploader
// (async DMA Copy queue), with automatic registration at DLL init and GPU-side fence waits.
void EnsureTranslatedAsyncUploadBridgeRegistered() noexcept;
void PollTranslatedAsyncUploads() noexcept;
void ShutdownTranslatedAsyncUploadBridge() noexcept;

} // namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal
