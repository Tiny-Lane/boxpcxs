#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "../scarlett_translated_shader_cache.h"
#include "scarlett_texture_readback.h"

#include <d3d12.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pc_compat {

class ScarlettAddressRangeTable;
class ScarlettResourceAddressRegistry;
class ScarlettWriteWatchJournal;
namespace scarlett_compute {
class ComputeCommandRecording;
}

// Authoritative classification of how a kFeatSlotMemory dispatch uses raw
// 40-bit title addresses. Separates ray-tracing structure builders from
// ordinary compute/graphics shaders that merely read BVHs or write ordinary
// UAVs, preventing oversized 4 MiB speculative windows on non-builders.
enum class SlotMemoryDispatchKind : uint8_t {
    ReadOnlyTraversal = 0u, // Reads structures only; 1-page (64 KiB) arena window.
    OrdinaryUavWriter = 1u, // Non-builder shader with UAVs; opens title buffers, bounded small arena window.
    StructureBuilder  = 2u, // Spilled-user-data / BVH builder; builder windows, packed BLAS, shifted constants.
};

struct SlotMemoryDispatchClassInput {
    bool isKnownBvhConstructor = false;
    bool usesDispatchThreadsX = false;
    bool usesRootAddressUserData = false;
    bool usesViewAddressUserData = false;
    bool usesDescriptorTables = false;
    bool hasNativeRootDescriptors = false;
    bool hasRawRootUav = false;
    bool hasAnyWrittenAddress = false;
};

[[nodiscard]] inline constexpr SlotMemoryDispatchKind ClassifySlotMemoryDispatch(
    const SlotMemoryDispatchClassInput& in) noexcept
{
    // Structure builders are XboxBvhBuilder.dll spilled-user-data compute
    // programs (kUserDispatchThreadsX, kUserRootAddressLo/Hi without table/view
    // descriptors, known BVH4 constructors, or pure no-table/no-native-root
    // kernels). Ordinary shaders with descriptor tables or view-address UAVs
    // must never be misclassified as builders.
    const bool isBuilder =
        in.isKnownBvhConstructor ||
        in.usesDispatchThreadsX ||
        (in.usesRootAddressUserData && !in.usesViewAddressUserData && !in.usesDescriptorTables) ||
        (in.hasRawRootUav && !in.usesViewAddressUserData && !in.usesDescriptorTables) ||
        (!in.usesDescriptorTables && !in.usesViewAddressUserData && !in.hasNativeRootDescriptors);
    if (isBuilder) {
        return SlotMemoryDispatchKind::StructureBuilder;
    }
    return in.hasAnyWrittenAddress
        ? SlotMemoryDispatchKind::OrdinaryUavWriter
        : SlotMemoryDispatchKind::ReadOnlyTraversal;
}

// Concrete flat-memory page directory backing (kFeatSlotMemory).
//
// Shader ABI contract (verified against scarlett_translated_shader_cache.h):
//   - t254 (space 1, Root SRV): 2^21 entries x 8 bytes = 16 MiB page directory
//     covering 128 GiB of 40-bit title VA space in 64 KiB pages. Entry
//     kMemoryPageDirectoryPages - 1 (0x1FFFFF) is the clamp sentinel and must
//     remain {0, 0}.
//   - u253 (space 1, Root UAV): 4096 dwords = 16 KiB fault ring buffer
//     (dword 0 sink, dwords 1..4095 missing page numbers).
//   - kUserMemoryBase (user-data 0x100): base slot in the bound shader-visible
//     CBV_SRV_UAV descriptor heap for a contiguous run of raw buffer UAVs
//     (slot 0 = null raw UAV, slots 1..N = numbered backing copies).
//
// The Ninja build includes this implementation. Production readiness also
// requires heap-run registration, title VA lifetime and remap notifications,
// and binding t254/u253 and kUserMemoryBase on graphics and compute lists.
// Keep the runtime wiring unmarked until submission orders the directory and
// arena uploads, backing UAV access, fault readback, and fence retirement.
class ScarlettTranslatedPageDirectory final {
public:
    static constexpr uint32_t kPageBytes = translated_shader_cache::kMemoryPageBytes;
    static constexpr uint32_t kPageShift = 16u;
    static constexpr uint32_t kDirectoryPages = translated_shader_cache::kMemoryPageDirectoryPages;
    static constexpr uint32_t kClampSentinelPage = kDirectoryPages - 1u;
    static constexpr uint64_t kDirectoryBytes = translated_shader_cache::kMemoryPageDirectoryBytes;
    static constexpr uint32_t kDirectoryChunkBytes = 65536u;
    static constexpr uint32_t kDirectoryChunkCount =
        static_cast<uint32_t>(kDirectoryBytes / kDirectoryChunkBytes);
    static constexpr uint32_t kDirectoryChunkWords = kDirectoryChunkCount / 64u;
    static constexpr uint32_t kMaxCopies = translated_shader_cache::kMemoryMaxCopies;
    static constexpr uint32_t kFaultDwords = translated_shader_cache::kMemoryFaultBufferDwords;
    static constexpr uint64_t kFaultBytes = translated_shader_cache::kMemoryFaultBufferBytes;
    static constexpr uint32_t kMergePieceBytes = 4096u;
    static constexpr uint64_t kDefaultArenaBytes = 16ull * 1024ull * 1024ull;
    static constexpr uint32_t kDefaultMaxArenaPages = 12288u; // 768 MiB, lazily allocated
    static constexpr uint64_t kDefaultOrdinaryUavWindowBytes = kPageBytes;
    static constexpr uint64_t kMaxOrdinaryUavWindowBytes = 4ull * 1024ull * 1024ull;
    static constexpr uint64_t kMaxBuilderWrittenWindowBytes = 64ull * 1024ull * 1024ull;

    static_assert((uint32_t{1} << kPageShift) == kPageBytes);
    static_assert((kDirectoryBytes % kDirectoryChunkBytes) == 0ull);
    static_assert((kDirectoryChunkCount % 64u) == 0u);
    static_assert((kPageBytes % kMergePieceBytes) == 0u);

    using ProbeReadableFn = bool (*)(void* ctx, uint64_t titleVa, size_t bytes) noexcept;
    using ReadTitleBytesFn = bool (*)(void* ctx, uint64_t titleVa, void* dst, size_t bytes) noexcept;
    using SubmissionDrainFn = void (*)(void* ctx) noexcept;

    // Register before directory use. Replace or clear only when arena callers are
    // quiescent, and keep ctx alive through all calls. The hook runs unlocked.
    static void SetSubmissionDrainCallback(SubmissionDrainFn fn, void* ctx) noexcept;

    struct Config {
        uint64_t arenaBytes = kDefaultArenaBytes;
        uint32_t maxArenaPages = kDefaultMaxArenaPages;
        uint32_t maxCopies = kMaxCopies;
        uint64_t minTitleAddress = 0x100000000ull; // 4 GiB Xbox title VA floor
        uint32_t maxFaultPagesPerFrame = 1024u;
        uint32_t maxFaultPagesTotal = kDefaultMaxArenaPages;
        uint64_t defaultViewWindowBytes = 256ull * 1024ull;
        uint64_t defaultWrittenWindowBytes = 4ull * 1024ull * 1024ull;
        uint64_t ordinaryUavWindowBytes = kDefaultOrdinaryUavWindowBytes;
        bool requireAddressRangeTable = false;
        bool useSharedWriteWatchJournal = true;
        ProbeReadableFn probeReadable = nullptr;
        ReadTitleBytesFn readTitleBytes = nullptr;
        void* memoryHookContext = nullptr;
    };

    // Contiguous raw-UAV descriptor run owned inside a shader-visible view heap.
    // Reuses ScarlettDescriptorBridge's DynamicTablePool/DynamicTableLease ABI.
    struct HeapRunAllocation {
        ID3D12DescriptorHeap* visibleHeap = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE cpuStart{};
        uint32_t descriptorIncrement = 0u;
        uint32_t baseSlot = 0u;
        uint32_t slotCount = 0u;
        Microsoft::WRL::ComPtr<IUnknown> leaseKeepAlive;
    };

    struct BvhBuildOutput {
        uint64_t titleAddress = 0ull;
        uint32_t headerBytes = 0u;
    };

    struct BvhBuildCompletionTicket {
        Microsoft::WRL::ComPtr<IUnknown> keepAlive;
        uint64_t address = 0ull;
    };

    // One object per recording (or sealed prefix). The queue retains it as
    // an ordinary COM keep-alive until GPU completion. The page token is
    // shared with readback records, so both paths enforce the same lifetime.
    class RecordingReferences final : public Microsoft::WRL::RuntimeClass<
        Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
    public:
        std::unordered_map<uint64_t, std::shared_ptr<const void>> pages;
        // Address -> header-confirmed at recording (submission rechecks every candidate).
        std::unordered_map<uint64_t, bool> packedSourceCandidates;
        // 4 KiB-aligned upload/instance buffer keys already scanned for TLAS BLAS pointers.
        std::unordered_set<uint64_t> scannedUploadPages;
        bool hasBvhSizeQuery = false;
        std::vector<ID3D12DescriptorHeap*> heaps;
        struct PreparedWindow {
            uint64_t endPage = 0ull;
            bool writableOpened = false;
            bool firstMapped = true;
            bool hasRefusedHole = false;
        };
        // Successful, fully prepared windows (pinned arena pages and/or native
        // title buffer pages). Recording never uploads arena contents;
        // PrepareSubmissionUpload revalidates every pinned page before execution.
        // Ordered by firstPage so sub-ranges inside a prepared window hit in O(log N).
        // Invalidated on frame, mapping replacement/removal, or XMem generation changes.
        std::map<uint64_t, PreparedWindow> preparedArenaWindows;
        // Exact written title addresses already confirmed open in a native title buffer
        // under the current frame/directoryRevision/mappingGeneration epoch.
        std::unordered_set<uint64_t> preparedNativeAddresses;
        uint64_t preparedFrame = UINT64_MAX;
        uint64_t preparedDirectoryRevision = UINT64_MAX;
        uint64_t preparedMappingGeneration = UINT64_MAX;
        uint64_t preparedPoolGeneration = UINT64_MAX;
    };

    struct DispatchPrepareRequest {
        ID3D12GraphicsCommandList* cmdList = nullptr;
        ID3D12DescriptorHeap* visibleHeap = nullptr;
        uint64_t frameIndex = 0ull;
        const uint64_t* rootAddresses = nullptr;
        size_t rootAddressCount = 0u;
        const uint64_t* writtenAddresses = nullptr;
        size_t writtenAddressCount = 0u;
        // Optional per-written-address byte extents from a descriptor or resource.
        // Ordinary UAV spans are limited to kMaxOrdinaryUavWindowBytes.
        const uint64_t* writtenAddressWindowBytes = nullptr;
        const uint32_t* rootConstants = nullptr;
        size_t rootConstantCount = 0u;
        bool isBuilder = false;
        SlotMemoryDispatchKind dispatchKind = SlotMemoryDispatchKind::ReadOnlyTraversal;
        BvhBuildOutput bvhOutput{};
        // For a recognized direct BVH build, return a ticket for the mapping
        // prepared here. Publish it through the queue only after recording
        // the build, with the ticket retained through fence completion.
        BvhBuildCompletionTicket* bvhCompletion = nullptr;
        // Lazily created; known arena slots stay pinned through replay and retirement.
        Microsoft::WRL::ComPtr<RecordingReferences>* recordingReferences = nullptr;

        [[nodiscard]] SlotMemoryDispatchKind EffectiveDispatchKind() const noexcept
        {
            if (isBuilder || dispatchKind == SlotMemoryDispatchKind::StructureBuilder) {
                return SlotMemoryDispatchKind::StructureBuilder;
            }
            if (dispatchKind == SlotMemoryDispatchKind::OrdinaryUavWriter ||
                writtenAddressCount > 0u) {
                return SlotMemoryDispatchKind::OrdinaryUavWriter;
            }
            return SlotMemoryDispatchKind::ReadOnlyTraversal;
        }
    };

    struct Stats {
        bool initialized = false;
        bool runtimeWiringReady = false;
        bool faultBufferCpuMapped = false;
        bool gpuDirectorySynced = false;
        uint32_t copyCount = 0u;
        uint32_t activeCopyCount = 0u;
        uint32_t titleBufferCopyCount = 0u;
        uint32_t arenaCount = 0u;
        uint32_t populatedPageCount = 0u;
        uint32_t arenaPageCount = 0u;
        uint64_t arenaGpuBytes = 0ull; // active native resource capacity
        uint64_t arenaRetiredGpuBytes = 0ull; // pending submission-epoch retirement
        // CPU mirror only, excluding GPU resource and driver allocations.
        uint64_t arenaMirrorReservedBytes = 0ull;
        uint64_t arenaMirrorCommittedBytes = 0ull;
        uint32_t boundHeapCount = 0u;
        uint32_t fastHeapCacheCount = 0u;
        uint32_t fastHeapCachePeakCount = 0u;
        uint64_t fastHeapCacheDropCount = 0ull;
        uint64_t heapFastMissCount = 0ull;
        uint64_t faultsDrained = 0ull;
        uint64_t faultPagesMapped = 0ull;
        uint64_t faultArenaRefreshes = 0ull;
        uint64_t faultRetries = 0ull;
        uint32_t pendingFaultPages = 0u;
        uint32_t residentFaultArenaPages = 0u;
        uint64_t directorySyncs = 0ull;
        uint64_t directoryChunksUploaded = 0ull;
        uint64_t arenaPageUploads = 0ull;
        uint64_t uploadSnapshotDecommittedBytes = 0ull;
        uint64_t arenaDwordsMerged = 0ull;
        uint64_t arenaInitialSnapshotPages = 0ull;
        uint64_t arenaRefreshInitialPiecesRead = 0ull;
        uint64_t arenaRefreshReadCalls = 0ull;
        uint64_t arenaSubmitInitialRefreshPages = 0ull;
        uint64_t arenaRefreshPiecesRead = 0ull;
        uint64_t arenaRefreshPiecesSkipped = 0ull;
        uint64_t arenaRefreshReadFailures = 0ull;
        uint64_t arenaJournalQuerySuccesses = 0ull;
        uint64_t arenaJournalQueryFailures = 0ull;
        uint64_t arenaJournalRetrySuppressed = 0ull;
        uint64_t arenaSubmitJournalRetrySuppressed = 0ull;
        uint64_t arenaReadCallsCoalesced = 0ull;
        uint64_t arenaJournalCleanPages = 0ull;
        uint64_t arenaSubmitJournalQuerySuccesses = 0ull;
        uint64_t arenaSubmitJournalQueryFailures = 0ull;
        uint64_t arenaSubmitJournalCleanPages = 0ull;
        uint64_t arenaGuardCleanSkips = 0ull;
        uint64_t arenaGuardFastGenSkips = 0ull;
        uint64_t arenaGuardArms = 0ull;
        uint64_t arenaGuardNonStreamArms = 0ull;
        uint64_t arenaGuardPreArms = 0ull;
        uint64_t arenaGuardArmFailures = 0ull;
        uint64_t arenaRecordingWindowHits = 0ull;
        uint64_t arenaRecordingWindowPagesAvoided = 0ull;
        uint64_t arenaLockFreeWindowHits = 0ull;
        uint64_t arenaOutOfLockSamples = 0ull;
        uint64_t arenaLockWaitUs = 0ull;
        uint64_t arenaIdentityQueryUs = 0ull;
        uint64_t arenaGuardArmUs = 0ull;
        uint64_t arenaReadMergeUs = 0ull;
        uint64_t arenaEvictUs = 0ull;
        uint64_t arenaEvictPages = 0ull;
        uint64_t arenaEvictTier3 = 0ull;
        uint64_t arenaEvictTier4 = 0ull;
        uint64_t arenaEvictDrains = 0ull;
        uint64_t arenaSyncRecordUs = 0ull;
        uint64_t arenaReadRetrySuppressed = 0ull;
        uint64_t arenaSubmitRefreshPages = 0ull;
        uint64_t arenaSubmitRefreshFailures = 0ull;
        uint64_t arenaInvalidIdentitySkips = 0ull;
        uint64_t arenaSubmitRetryExhaustions = 0ull;
        uint64_t titleBuffersOpenedForWrite = 0ull; // Cumulative title-buffer opens. Arenas are already writable.
        uint64_t titleBuffersUnregistered = 0ull;
        uint64_t uploadRecorderPoolHits = 0ull;
        uint64_t uploadRecorderPoolMisses = 0ull;
        uint64_t uploadStagingPoolHits = 0ull;
        uint64_t uploadStagingPoolMisses = 0ull;
    };

    ScarlettTranslatedPageDirectory() noexcept;
    ~ScarlettTranslatedPageDirectory() noexcept;

    ScarlettTranslatedPageDirectory(const ScarlettTranslatedPageDirectory&) = delete;
    ScarlettTranslatedPageDirectory& operator=(const ScarlettTranslatedPageDirectory&) = delete;

    // Defer GPU directory and fault buffer allocations until the first active
    // slot-memory consumer (RegisterHeapRun / PrepareBvhBuildCompletion) runs.
    HRESULT ConfigureLazy(
        ID3D12Device* device,
        std::shared_ptr<ScarlettResourceAddressRegistry> resourceRegistry,
        std::shared_ptr<ScarlettAddressRangeTable> addressRanges = {},
        ScarlettWriteWatchJournal* writeWatchJournal = nullptr,
        const Config& config = {}) noexcept;

    void Shutdown() noexcept;

    void MarkRuntimeWiringReady() noexcept;
    [[nodiscard]] bool IsInitialized() const noexcept;
    [[nodiscard]] bool CanEnableSlotMemoryPsoCreation() const noexcept;

    // Lock-free hot-path probes used by command recording threads.
    [[nodiscard]] bool IsHeapRegisteredFast(ID3D12DescriptorHeap* visibleHeap) const noexcept;
    // Observes a queue-published completion marker for a live output mapping.
    // The marker reports fence completion and carries no BVH contents.
    [[nodiscard]] bool HasCompletedBvhBuild() const noexcept;
    // The caller retains the ticket through submission and publishes 1 at
    // completionAddress after the queue fence passes.
    [[nodiscard]] Microsoft::WRL::ComPtr<IUnknown> PrepareBvhBuildCompletion(
        ID3D12Resource* output, uint64_t titleAddress, uint64_t& completionAddress) noexcept;
    static void SetPrimaryInstance(std::shared_ptr<ScarlettTranslatedPageDirectory> instance) noexcept;
    [[nodiscard]] static std::shared_ptr<ScarlettTranslatedPageDirectory> GetPrimaryInstance() noexcept;
    // Tear down one diagnostics owner without unpublishing a newer session.
    static void ClearPrimaryInstanceIf(const std::shared_ptr<ScarlettTranslatedPageDirectory>& expected) noexcept;

    // Register one reserved run per heap. The caller must keep the heap alive
    // and retire all recorded uses before unregistering it or reusing its slots.
    // The stored leaseKeepAlive keeps the native heap and its reserved slot run
    // alive until UnregisterHeap or Shutdown releases the registration.
    HRESULT RegisterHeapRun(const HeapRunAllocation& run) noexcept;
    // Retires one heap registration and its fast-cache entry, releasing the
    // stored lease outside the directory mutex. Idempotent: unregistering an
    // unknown or already-retired heap is a no-op, so a heap owner release
    // path may call it unconditionally at final release. After it returns,
    // the same native heap pointer may be registered again.
    void UnregisterHeap(ID3D12DescriptorHeap* visibleHeap) noexcept;

    bool RegisterTitleBuffer(
        ID3D12Resource* nativeBuffer,
        uint64_t titleBaseAddress,
        uint64_t backingBytes,
        bool writable = false,
        uint64_t nativeOffset = 0ull) noexcept;

    // Remove a single explicit VA binding. Other aliases keep the raw UAV.
    // Previously submitted consumers retain retired raw UAVs via nativeLifetime.
    bool UnregisterTitleBufferBinding(ID3D12Resource* nativeBuffer,
                                      uint64_t titleBaseAddress) noexcept;
    // Withdraw all title bindings; defer published descriptor/backing
    // retirement while earlier submitted consumers retain nativeLifetime.
    bool UnregisterTitleBuffer(ID3D12Resource* nativeBuffer) noexcept;

    // Verify that the shader's entire byte range names this exact native
    // resource, not an arena alias or an overlapping registered buffer.
    [[nodiscard]] bool IsWritableTitleBufferRange(uint64_t titleAddress, uint64_t byteLength,
        ID3D12Resource* nativeBuffer, uint64_t nativeOffset) const noexcept;
    [[nodiscard]] bool IsReadableTitleBufferRange(uint64_t titleAddress, uint64_t byteLength,
        ID3D12Resource* nativeBuffer, uint64_t nativeOffset) const noexcept;
    [[nodiscard]] bool HasRawArenaOverlap(uint64_t titleAddress, uint64_t byteLength) const noexcept;
    // Hold the current raw-arena view stable through actual native enqueue.
    // Submission retries contention without keeping its native queue lock.
    HRESULT TryLockRawArenaCopyRanges(std::span<const ReadbackPublicationRange> windows,
        std::unique_lock<std::mutex>& guard) const noexcept;

    // Prepared under the queue submission serializer. Its buffers finish in
    // COMMON, allowing it to share a native submission with the first consumer.
    struct SubmissionUpload {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> resources;
        std::vector<Microsoft::WRL::ComPtr<IUnknown>> leaseHolders;
        std::vector<IUnknown*> keepAlive;
        // Retain until the consumer batch's fence, even with S_FALSE/no upload.
        Microsoft::WRL::ComPtr<IUnknown> nativeLifetime;
    };
    // HRESULT_FROM_WIN32(ERROR_RETRY) reports arena pressure before upload
    // state was consumed. The caller can retry the same recordings.
    HRESULT PrepareSubmissionUpload(D3D12_COMMAND_LIST_TYPE type, SubmissionUpload& upload,
        const std::unordered_set<uint64_t>* referencedArenaPages = nullptr,
        std::span<RecordingReferences* const> recordings = {},
        bool retainNativeBackings = false) noexcept;
    // Snapshot the bounded output pages before and after the consumer batch.
    // The final snapshot requires the consumer's buffer state decay.
    struct ArenaReadbackBatch {
        SubmissionUpload before;
        SubmissionUpload after;
        std::vector<PlacedBufferReadback> records;
    };
    HRESULT PrepareArenaReadback(D3D12_COMMAND_LIST_TYPE type,
        const std::unordered_set<uint64_t>& pages, ArenaReadbackBatch& batch) noexcept;
    HRESULT PublishArenaReadback(const PlacedBufferReadback& record) noexcept;
    void InvalidateSubmissionSync() noexcept;

    HRESULT RecordFaultReadbackAndClear(
        ID3D12GraphicsCommandList* cmdList,
        D3D12_RESOURCE_STATES* inoutFaultState = nullptr) noexcept;

    [[nodiscard]] translated_shader_cache::TranslatedPageDirectoryBinding BuildBindingForHeap(
        ID3D12DescriptorHeap* visibleHeap) noexcept;

    [[nodiscard]] translated_shader_cache::TranslatedPageDirectoryBinding PrepareForDispatch(
        const DispatchPrepareRequest& req) noexcept;

    [[nodiscard]] Stats SnapshotStats() const noexcept;

    [[nodiscard]] ID3D12Resource* DirectoryGpuResource() const noexcept;
    [[nodiscard]] ID3D12Resource* FaultResource() const noexcept;

private:
    friend struct PageDirectoryTestAccess;

    bool MatchesTitleBufferRange(uint64_t titleAddress, uint64_t byteLength,
        ID3D12Resource* nativeBuffer, uint64_t nativeOffset, bool write) const noexcept;

    HRESULT InstallConfig(
        ID3D12Device* device,
        std::shared_ptr<ScarlettResourceAddressRegistry> resourceRegistry,
        std::shared_ptr<ScarlettAddressRangeTable> addressRanges,
        ScarlettWriteWatchJournal* writeWatchJournal,
        const Config& config,
        bool lazy) noexcept;

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Returns the output of a known BVH4 constructor that uses the shader page
// directory to write its header. The caller must exclude indirect dispatches.
[[nodiscard]] ScarlettTranslatedPageDirectory::BvhBuildOutput FindSlotMemoryBvhBuildOutput(
    const scarlett_compute::ComputeCommandRecording& recording, UINT headerBytes) noexcept;

} // namespace pc_compat
