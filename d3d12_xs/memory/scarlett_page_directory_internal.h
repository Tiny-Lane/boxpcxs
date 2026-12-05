#pragma once

#include "scarlett_translated_page_directory.h"
#include "scarlett_arena_refresh_mask.h"
#include "scarlett_fault_backlog.h"
#include "scarlett_mapped_identity.h"
#include "scarlett_memory_domains.h"
#include "scarlett_resource_pool_core.h"
#include "scarlett_write_watch_journal.h"

#include "../scarlett_resource_format_policy.h"
#include "../scarlett_resource_registry.h"
#include "../scarlett_sync_diagnostics.h"
#include "../uma_upload/uma_upload_memory.h"

#include <windows.h>
#include <wrl/implements.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cstring>
#include <emmintrin.h>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pc_compat {

namespace page_dir_detail {

class BvhBuildCompletion final :
    public Microsoft::WRL::RuntimeClass<
        Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
public:
    alignas(8) volatile LONG64 completed = 0;
};

// COM lease carrier retaining snapshotted arena page lifetime leases until the
// upload command list completes on the GPU and its keep-alive list retires.
class PageLeaseHolder final :
    public Microsoft::WRL::RuntimeClass<
        Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
public:
    explicit PageLeaseHolder(std::vector<std::shared_ptr<const void>> pageLeases) noexcept
        : leases(std::move(pageLeases)) {}
    std::vector<std::shared_ptr<const void>> leases;
};

// A batch retains the current epoch once, regardless of the number of
// native buffers reachable through its raw page-directory UAVs. On removal
// the old epoch owns the resource and links its successor: even an older
// in-flight batch protects buffers retired by later epochs. New batches do
// not pin older retired buffers. Successors are preallocated at registration.
class NativeCopySubmissionEpoch final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
public:
    explicit NativeCopySubmissionEpoch(std::shared_ptr<const uint8_t> token) noexcept
        : marker(std::move(token)) {}
    std::shared_ptr<const uint8_t> marker;
    Microsoft::WRL::ComPtr<NativeCopySubmissionEpoch> next;
    Microsoft::WRL::ComPtr<ID3D12Resource> retiredResource;
};

inline uint64_t QpcNow() noexcept
{
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return static_cast<uint64_t>(li.QuadPart);
}

inline uint64_t QpcDeltaUs(uint64_t start, uint64_t end) noexcept
{
    if (end <= start) {
        return 0ull;
    }
    static const uint64_t s_freq = []() noexcept -> uint64_t {
        LARGE_INTEGER freq{};
        return (::QueryPerformanceFrequency(&freq) && freq.QuadPart > 0)
            ? static_cast<uint64_t>(freq.QuadPart)
            : 10000000ull;
    }();
    const uint64_t diff = end - start;
    const uint64_t secs = diff / s_freq;
    const uint64_t rem = diff % s_freq;
    return secs * 1000000ull + (rem * 1000000ull) / s_freq;
}

// Initial-publication state. BVH eviction pinning is independent of it.
enum class ArenaPageOwnership : uint8_t {
    PendingInitialSnapshot = 0u, // Initial full CPU snapshot never uploaded to GPU yet.
    DeferredIncomplete     = 1u, // Initial read failed for a non-required submission; directory hidden.
    Active                 = 2u, // Published on GPU; future CPU writes merge as DWORD deltas.
};

// Per-page WriteWatch applicability classification so non-WriteWatch memory
// (MEM_IMAGE, MEM_MAPPED, or plain MEM_PRIVATE) avoids repeated futile probes.
enum class ArenaJournalSupport : uint8_t {
    Unknown       = 0u,
    Supported     = 1u,
    NotApplicable = 2u,
};

// Large immutable upload snapshots keep their virtual address stable while
// releasing already-staged CPU pages. Small payloads retain ordinary allocation.
inline constexpr uint64_t kUploadStageChunkBytes = 8ull * 1024ull * 1024ull;
struct RawByteBuffer {
    struct Deleter {
        bool virtualAllocation = false;
        void operator()(uint8_t* ptr) const noexcept
        {
            if (virtualAllocation) (void)::VirtualFree(ptr, 0u, MEM_RELEASE);
            else delete[] ptr;
        }
    };
    std::unique_ptr<uint8_t[], Deleter> storage{nullptr, Deleter{}};
    size_t byteCount = 0u;
    size_t releasedPrefix = 0u;

    void Allocate(size_t bytes)
    {
        storage.reset();
        byteCount = releasedPrefix = 0u;
        if (bytes >= kUploadStageChunkBytes) {
            auto* ptr = static_cast<uint8_t*>(::VirtualAlloc(
                nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            if (!ptr) throw std::bad_alloc();
            storage = decltype(storage)(ptr, Deleter{true});
        } else if (bytes != 0u) {
            storage = decltype(storage)(new uint8_t[bytes], Deleter{false});
        }
        byteCount = bytes;
    }

    // The staging recorder consumes payload offsets monotonically. Keep a
    // partially consumed host page until the next copy, and never decommit
    // bytes that a later staging chunk will still need.
    [[nodiscard]] size_t ReleaseConsumedPrefix(size_t end) noexcept
    {
        if (!storage || !storage.get_deleter().virtualAllocation || end > byteCount)
            return 0u;
        static const size_t page = []() noexcept {
            SYSTEM_INFO info{};
            ::GetSystemInfo(&info);
            return static_cast<size_t>(info.dwPageSize);
        }();
        const size_t alignedEnd = end - end % page;
        if (alignedEnd <= releasedPrefix) return 0u;
        const size_t bytes = alignedEnd - releasedPrefix;
        if (!::VirtualFree(storage.get() + releasedPrefix, bytes, MEM_DECOMMIT))
            return 0u;
        releasedPrefix = alignedEnd;
        return bytes;
    }

    [[nodiscard]] uint8_t* data() noexcept { return storage.get(); }
    [[nodiscard]] const uint8_t* data() const noexcept { return storage.get(); }
    [[nodiscard]] size_t size() const noexcept { return byteCount; }
    [[nodiscard]] bool empty() const noexcept { return byteCount == 0u; }
};

// Sparse CPU shadow of the 2^21-entry (16 MiB) GPU page directory.
// Each 64 KiB chunk (8192 entries) is allocated on first non-zero write so idle
// or low-footprint titles avoid committing the full 16 MiB host array upfront.
struct SparseDirectoryShadow {
    using Entry = translated_shader_cache::PageDirectoryEntry;
    static constexpr uint32_t kChunkBytes = ScarlettTranslatedPageDirectory::kDirectoryChunkBytes;
    static constexpr uint32_t kChunkCount = ScarlettTranslatedPageDirectory::kDirectoryChunkCount;
    static constexpr uint32_t kEntriesPerChunk =
        static_cast<uint32_t>(kChunkBytes / sizeof(Entry));
    static_assert((kChunkBytes % sizeof(Entry)) == 0u);
    static_assert(uint64_t{kChunkCount} * uint64_t{kEntriesPerChunk} ==
                  uint64_t{ScarlettTranslatedPageDirectory::kDirectoryPages});

    explicit operator bool() const noexcept { return active_; }

    void Activate() noexcept
    {
        Reset();
        active_ = true;
    }

    void Reset() noexcept
    {
        for (auto& chunk : chunks_) {
            chunk.reset();
        }
        active_ = false;
    }

    const Entry& operator[](uint64_t pageIndex) const noexcept
    {
        static constexpr Entry kZero{};
        if (!active_) {
            return kZero;
        }
        const uint64_t chunkIdx = pageIndex / kEntriesPerChunk;
        if (chunkIdx >= kChunkCount) {
            return kZero;
        }
        const auto& chunk = chunks_[static_cast<size_t>(chunkIdx)];
        if (!chunk) {
            return kZero;
        }
        return chunk[static_cast<size_t>(pageIndex % kEntriesPerChunk)];
    }

    bool Write(uint64_t pageIndex, const Entry& value) noexcept
    {
        if (!active_) {
            return false;
        }
        const uint64_t chunkIdx = pageIndex / kEntriesPerChunk;
        if (chunkIdx >= kChunkCount) {
            return false;
        }
        auto& chunk = chunks_[static_cast<size_t>(chunkIdx)];
        if (!chunk) {
            if (value.copyIndexAndFlags == 0u && value.byteOffsetInCopy == 0u) {
                return true;
            }
            chunk.reset(new (std::nothrow) Entry[kEntriesPerChunk]{});
            if (!chunk) {
                return false;
            }
        }
        chunk[static_cast<size_t>(pageIndex % kEntriesPerChunk)] = value;
        return true;
    }

    const uint8_t* ChunkBytes(uint32_t chunkIdx) const noexcept
    {
        if (!active_ || chunkIdx >= kChunkCount) {
            return nullptr;
        }
        const auto& chunk = chunks_[chunkIdx];
        return chunk ? reinterpret_cast<const uint8_t*>(chunk.get()) : nullptr;
    }

private:
    std::array<std::unique_ptr<Entry[]>, kChunkCount> chunks_{};
    bool active_ = false;
};

struct RoGuardArmResult {
    bool armed = false;
    bool nonStreaming = false;
    bool isXmemMapped = false;
    bool attempted = false;
    bool backedOff = false;
    bool faultCooldown = false;
    uint64_t primaryPage = 0ull;
    uint64_t peerPage = 0ull;
    uint64_t aliasSetHash = 0ull;
    uint64_t epoch = 0ull;
    uint64_t allocationBase = 0ull;
    uint64_t physicalId = 0ull;
    uint64_t sectionMapEpoch = 0ull;
    uint64_t mappingGen = 0ull;
    uint32_t pfnSlot = ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
    uint32_t aliasCount = 0u;
    uint64_t armUs = 0ull;
};

// Out-of-lock initial page capture result (probe, identity, optional RO-guard
// pre-arm, 64 KiB read, post-read identity verification).
struct InitialArenaPageCapture {
    bool valid = false;
    bool probeFailed = false;
    uint64_t initialEpoch = 0ull;
    uint64_t initialStripeEpoch = 0ull;
    mapped_identity::PageIdentity preIdentity{};
    mapped_identity::PageIdentity postIdentity{};
    RoGuardArmResult preArm{};
    uint64_t identityUs = 0ull;
    uint64_t readUs = 0ull;
    std::array<uint8_t, ScarlettTranslatedPageDirectory::kPageBytes> bytes{};
};

// Immutable snapshot of one held arena page taken under the directory mutex
// so all OS syscalls (xmem identity, WriteWatch, VirtualProtect, SEH memcpy)
// execute outside the global mutex without holding locks across I/O.
struct PageSampleJob {
    uint64_t page = 0ull;
    uint64_t pageStart = 0ull;
    uint64_t frameIndex = 0ull;
    uint64_t expectedCommitSeq = 0ull;
    uint64_t expectedMappingRevision = 0ull;
    uint64_t physicalPfn = 0ull;
    uint64_t lastMappingGen = 0ull;
    uint64_t lastWriteWatchEpoch = 0ull;
    uint64_t lastJournalStripeEpoch = 0ull;
    uint64_t journalRetryAfterMs = 0ull;
    uint64_t lastLookedFrame = UINT64_MAX;
    uint64_t failedReadFrame = UINT64_MAX;
    uint64_t failedReadStripeEpoch = 0ull;
    uint64_t retryReadAfterMs = 0ull;
    uint64_t readOnlyGuardPrimaryPage = 0ull;
    uint64_t readOnlyGuardPeerPage = 0ull;
    uint64_t readOnlyGuardAliasSetHash = 0ull;
    uint64_t readOnlyGuardEpoch = 0ull;
    uint64_t readOnlyGuardRetryAfterMs = 0ull;
    uint64_t readOnlyGuardAllocationBase = 0ull;
    uint64_t readOnlyGuardPhysicalId = 0ull;
    uint64_t readOnlyGuardSectionMapEpoch = 0ull;
    uint64_t journalNonApplicableAllocBase = 0ull;
    uint32_t readOnlyGuardPfnSlot = ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
    uint32_t readOnlyGuardAliasCount = 0u;
    unsigned int diagnosticStage = 0u;
    int8_t identityKind = 0;
    uint8_t readOnlyGuardArmFailures = 0u;
    uint8_t journalFailCount = 0u;
    ArenaJournalSupport journalSupport = ArenaJournalSupport::Unknown;
    bool watchJournalAdvance = false;
    bool readOnlyGuardTracked = false;
    bool readOnlyGuardIsXmemMapped = false;
    bool neverUploaded = true;
    bool initialUploadDeferred = false;
    bool submissionInitialRefresh = false;
    bool required = true;
    std::shared_ptr<const void> lifetimeLease;
};

enum class PageSampleStatus : uint8_t {
    SkippedCleanRoGuard = 0u,
    SkippedLookedOrBackoff = 1u,
    InvalidIdentity = 2u,
    Sampled = 3u,
};

struct PageSampleOutcome {
    PageSampleStatus status = PageSampleStatus::SkippedLookedOrBackoff;
    uint64_t page = 0ull;
    uint64_t frameIndex = 0ull;
    uint64_t expectedCommitSeq = 0ull;
    uint64_t expectedMappingRevision = 0ull;
    uint64_t expectedPfn = 0ull;
    unsigned int diagnosticStage = 0u;
    bool postIdentityMismatch = false;
    bool submissionInitialRefresh = false;
    bool required = true;

    mapped_identity::PageIdentity preIdentity{};
    mapped_identity::PageIdentity postIdentity{};
    bool pfnChanged = false;
    bool roGuardInvalidated = false;
    bool roGuardFastGenSkip = false;
    bool xmemGenAdvanced = false;
    uint64_t newMappingGen = 0ull;

    bool sampledFromJournal = false;
    bool journalRetrySuppressed = false;
    bool journalQuerySuccess = false;
    bool journalQueryFailure = false;
    bool journalClassifiedNotApplicable = false;
    bool journalClean = false;
    bool readRetrySuppressed = false;
    uint64_t observedEpoch = 0ull;
    uint64_t stripeEpoch = 0ull;
    uint64_t journalNonApplicableAllocBase = 0ull;

    RoGuardArmResult roGuardArm{};

    bool allRead = true;
    uint32_t validPieceMask = 0u; // bit i = 4 KiB piece i read into sampledBytes
    uint32_t piecesRead = 0u;
    uint32_t initialPiecesRead = 0u;
    uint32_t piecesSkipped = 0u;
    uint32_t readCalls = 0u;
    uint32_t readCallsCoalesced = 0u;
    uint32_t readFailures = 0u;
    uint64_t identityUs = 0ull;
    uint64_t guardArmUs = 0ull;
    uint64_t readUs = 0ull;
    std::shared_ptr<const void> lifetimeLease;
    size_t scratchSlot = SIZE_MAX;
};

// Snapshot of pending GPU directory + arena delta copies extracted under a
// short mutex hold so D3D12 allocator, command list, staging buffer creation,
// memcpy, and CopyBufferRegion recording run completely outside the mutex.
struct PendingUploadSnapshot {
    struct DirectoryChunkRun {
        uint64_t byteOffset = 0ull;
        uint64_t uploadOffset = 0ull;
        uint64_t byteCount = 0ull;
    };
    struct ArenaCopySpan {
        uint32_t arenaIndex = 0u;
        uint64_t destination = 0ull;
        uint64_t stagingOffset = 0ull;
        uint64_t byteCount = 0ull;
    };
    struct TouchedArena {
        uint32_t arenaIndex = 0u;
        Microsoft::WRL::ComPtr<ID3D12Resource> gpuBuffer;
        D3D12_RESOURCE_STATES beforeState = D3D12_RESOURCE_STATE_COMMON;
    };

    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12Resource> directoryGpuBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource> faultBuffer;
    D3D12_RESOURCE_DESC directoryDesc{};

    std::vector<DirectoryChunkRun> directoryRuns;
    RawByteBuffer directoryPayload;

    std::vector<ArenaCopySpan> arenaSpans;
    std::vector<TouchedArena> touchedArenas;
    RawByteBuffer arenaPayload;
    std::vector<std::shared_ptr<const void>> pageLeases;
    uint64_t uploadedArenaPages = 0ull;

    [[nodiscard]] bool HasWork() const noexcept
    {
        return !directoryRuns.empty() || !arenaSpans.empty();
    }
};

} // namespace page_dir_detail

struct ScarlettTranslatedPageDirectory::Impl {
    enum class CopyKind : uint8_t {
        TitleBuffer = 0u,
        Arena = 1u,
        Invalidated = 2u,
    };

    struct BvhOutputCompletion {
        Microsoft::WRL::ComPtr<page_dir_detail::BvhBuildCompletion> marker;
        bool published = false;
    };

    // A native backing can serve several explicit title ranges. The raw UAV
    // descriptor covers the native resource; each VA binding supplies its offset.
    struct TitleBufferBinding {
        uint64_t base = 0ull;
        uint64_t span = 0ull;
        uint64_t nativeOffset = 0ull;
        bool writable = false;

        [[nodiscard]] bool Covers(uint64_t va, uint64_t offset, uint64_t bytes) const noexcept
        {
            if (va < base || offset < nativeOffset) return false;
            const uint64_t delta = va - base;
            return delta == offset - nativeOffset && delta < span && bytes <= span - delta;
        }
    };

    struct CopyEntry {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::vector<TitleBufferBinding> titleBindings;
        Microsoft::WRL::ComPtr<page_dir_detail::NativeCopySubmissionEpoch> retirementSuccessor;
        std::weak_ptr<const uint8_t> retiredDescriptorMarker;
        uint64_t byteSize = 0ull;
        CopyKind kind = CopyKind::TitleBuffer;
        bool openForAddressWrites = false;
        BvhOutputCompletion bvhCompletion;
        uint32_t arenaIndex = UINT32_MAX;
        std::vector<uint64_t> mappedPages;
    };

    struct MirrorPage {
        uint32_t owners = 0u;
        uint64_t indexedPfn = 0ull;
    };

    struct Arena {
        Microsoft::WRL::ComPtr<ID3D12Resource> gpuBuffer;
        std::vector<MirrorPage> mirrorPages;
        uint8_t* cpuMirror = nullptr;
        uint64_t mirrorReservedBytes = 0ull;
        uint64_t mirrorCommittedBytes = 0ull;
        uint32_t copyIndex = 0u;
        D3D12_RESOURCE_STATES currentState = D3D12_RESOURCE_STATE_COMMON;
        ID3D12GraphicsCommandList* lastStateCmdList = nullptr;
        uint64_t lastStateFrame = UINT64_MAX;
        // Capacity is retained for a dormant arena index; GPU/CPU storage is not.
        uint64_t capacityBytes = 0ull;
        uint32_t usedGpuSlots = 0u; // mapped pages plus out-of-lock reservations
        uint64_t idleSinceFrame = UINT64_MAX;
    };

    struct FreeArenaSlot {
        uint32_t arenaIndex = 0u;
        uint32_t offsetInArena = 0u;
    };

    struct HeldArenaPage {
        static constexpr uint32_t kDirtyWordBits = 64u;
        static constexpr uint32_t kDwordsPerPage = kPageBytes / sizeof(uint32_t);
        std::array<uint64_t, kDwordsPerPage / kDirtyWordBits> dirtyDwords{};
        uint32_t copyIndex = 0u;
        uint32_t arenaIndex = 0u;
        uint32_t offsetInArena = 0u;
        // CPU baseline storage is independent of the writable GPU slot.
        FreeArenaSlot mirrorSlot{UINT32_MAX, 0u};
        uint64_t lastWriteWatchEpoch = 0ull;
        uint64_t lastJournalStripeEpoch = 0ull;
        bool watchJournalAdvance = false;
        uint64_t journalRetryAfterMs = 0ull;
        uint64_t lastLookedFrame = UINT64_MAX;
        uint64_t failedReadFrame = UINT64_MAX;
        uint64_t failedReadStripeEpoch = 0ull;
        uint64_t retryReadAfterMs = 0ull;
        uint64_t lastTouchedFrame = 0ull;
        uint64_t physicalPfn = 0ull;
        uint64_t mappingRevision = 0ull;
        uint64_t lastMappingGen = 0ull;
        uint64_t sampleCommitSeq = 0ull;
        uint64_t readOnlyGuardPrimaryPage = 0ull;
        uint64_t readOnlyGuardPeerPage = 0ull;
        uint64_t readOnlyGuardAliasSetHash = 0ull;
        uint64_t readOnlyGuardEpoch = 0ull;
        uint64_t readOnlyGuardAllocationBase = 0ull;
        uint64_t readOnlyGuardPhysicalId = 0ull;
        uint64_t readOnlyGuardSectionMapEpoch = 0ull;
        uint64_t journalNonApplicableAllocBase = 0ull;
        uint32_t readOnlyGuardPfnSlot = ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
        uint32_t readOnlyGuardAliasCount = 0u;
        int8_t identityKind = 0;
        uint8_t readOnlyGuardArmFailures = 0u;
        uint8_t journalFailCount = 0u;
        page_dir_detail::ArenaJournalSupport journalSupport =
            page_dir_detail::ArenaJournalSupport::Unknown;
        uint64_t readOnlyGuardRetryAfterMs = 0ull;
        uint64_t lastSubmitSeq = 0ull;
        size_t sweepIndex = 0u;
        size_t dirtyIndex = SIZE_MAX;
        page_dir_detail::ArenaPageOwnership ownership =
            page_dir_detail::ArenaPageOwnership::PendingInitialSnapshot;
        bool readOnlyGuardTracked = false;
        bool readOnlyGuardIsXmemMapped = false;
        bool faultMapped = false;
        bool bvhOutputPinned = false;
        std::shared_ptr<const void> lifetimeLease;

        void ClearRoGuardState() noexcept
        {
            readOnlyGuardTracked = false;
            readOnlyGuardIsXmemMapped = false;
            readOnlyGuardAllocationBase = 0ull;
            readOnlyGuardPhysicalId = 0ull;
            readOnlyGuardSectionMapEpoch = 0ull;
            readOnlyGuardAliasSetHash = 0ull;
            readOnlyGuardAliasCount = 0u;
        }

        [[nodiscard]] bool IsDirtyForGpuUpload() const noexcept { return dirtyIndex != SIZE_MAX; }
        [[nodiscard]] bool IsNeverUploaded() const noexcept
        {
            return ownership == page_dir_detail::ArenaPageOwnership::PendingInitialSnapshot ||
                   ownership == page_dir_detail::ArenaPageOwnership::DeferredIncomplete;
        }
        [[nodiscard]] bool IsInitialDeferred() const noexcept
        {
            return ownership == page_dir_detail::ArenaPageOwnership::DeferredIncomplete;
        }
        [[nodiscard]] bool IsBvhOutputPinned() const noexcept
        {
            return bvhOutputPinned;
        }
        void MarkUploadedActive() noexcept
        {
            ownership = page_dir_detail::ArenaPageOwnership::Active;
        }
        void MarkPendingInitialSnapshot() noexcept
        {
            ownership = page_dir_detail::ArenaPageOwnership::PendingInitialSnapshot;
        }
    };

    struct HeapBindingState {
        ID3D12DescriptorHeap* visibleHeap = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE cpuStart{};
        uint32_t descriptorIncrement = 0u;
        uint32_t baseSlot = 0u;
        uint32_t slotCount = 0u;
        uint32_t publishedCopyCount = 0u;
        Microsoft::WRL::ComPtr<IUnknown> leaseKeepAlive;
    };

    struct FastHeapCacheEntry {
        std::atomic<ID3D12DescriptorHeap*> heap{nullptr};
        std::atomic<uint32_t> baseSlot{0u};
        std::atomic<uint32_t> slotCount{0u};
        std::atomic<uint32_t> publishedCopyCount{0u};
    };
    static constexpr size_t kFastHeapCacheSlots = 16u;

    // RAII guard allowing safe release of mutex for out-of-lock memory sampling
    // and D3D12 resource creation while blocking Shutdown() until completion.
    class ScopedUnlockedOp final {
    public:
        ScopedUnlockedOp(Impl& impl, std::unique_lock<std::mutex>& lock) noexcept
            : impl_(impl), lock_(lock)
        {
            if (lock_.owns_lock() && impl_.initialized && !impl_.shuttingDown) {
                ++impl_.inFlightUnlockedOps;
                active_ = true;
                lock_.unlock();
            }
        }
        ~ScopedUnlockedOp() noexcept
        {
            if (active_) {
                const uint64_t waitStart = page_dir_detail::QpcNow();
                lock_.lock();
                impl_.arenaLockWaitUs += page_dir_detail::QpcDeltaUs(waitStart, page_dir_detail::QpcNow());
                --impl_.inFlightUnlockedOps;
                if (impl_.shuttingDown && impl_.inFlightUnlockedOps == 0u) {
                    impl_.shutdownCv.notify_all();
                }
            }
        }
        ScopedUnlockedOp(const ScopedUnlockedOp&) = delete;
        ScopedUnlockedOp& operator=(const ScopedUnlockedOp&) = delete;
        [[nodiscard]] bool Active() const noexcept { return active_; }

    private:
        Impl& impl_;
        std::unique_lock<std::mutex>& lock_;
        bool active_ = false;
    };

    // --- Address Mapping (scarlett_translated_page_directory.cpp) ---
    void UpdateFastHeapCacheLocked(const HeapBindingState& state) noexcept;
    void RemoveFastHeapCacheLocked(ID3D12DescriptorHeap* visibleHeap) noexcept;
    void ClearFastHeapCacheLocked() noexcept;
    void MarkDirectoryChunkDirtyLocked(uint64_t pageIndex) noexcept;
    void WriteDirectoryEntryLocked(
        uint64_t pageIndex, uint32_t copyIndex1Based, uint32_t byteOffsetInCopy, bool readOnly) noexcept;
    void ClearDirectoryEntryLocked(uint64_t pageIndex) noexcept;
    void WriteNullRawUavLocked(const HeapBindingState& heap, uint32_t relativeSlot) const noexcept;
    void WriteCopyRawUavLocked(
        const HeapBindingState& heap, uint32_t copyIndex1Based, const CopyEntry& copy) const noexcept;
    void SyncHeapDescriptorsLocked(HeapBindingState& heap) const noexcept;
    bool RegisterTitleBufferCopyLocked(
        ID3D12Resource* nativeBuffer,
        uint64_t titleBaseAddress,
        uint64_t effectiveSpanBytes,
        uint64_t resourceWidthBytes,
        uint64_t nativeOffset,
        uint32_t& outCopyIndex,
        size_t& outBindingIndex,
        bool& outFresh);
    bool PopulateTitleBufferPagesLocked(uint32_t copyIndex, size_t bindingIndex);
    void OpenTitleBindingForWritesLocked(uint32_t copyIndex, size_t bindingIndex) noexcept;
    bool InvalidateTitleBufferCopyLocked(ID3D12Resource* nativeBuffer) noexcept;
    void ReapNativeDescriptorRetirementsLocked() noexcept;
    bool OpenMappedTitleBufferForWritesLocked(uint64_t titleAddress, uint32_t copyIndex) noexcept;
    BvhBuildCompletionTicket GetBvhBuildCompletionLocked(BvhOutputCompletion& completion) noexcept;
    bool ObserveBvhBuildCompletionLocked(BvhOutputCompletion& completion) noexcept;
    void ForgetBvhBuildCompletionLocked(BvhOutputCompletion& completion) noexcept;
    BvhBuildCompletionTicket GetSlotMemoryBvhBuildCompletionLocked(
        const BvhBuildOutput& output, ID3D12DescriptorHeap* heap, uint64_t mappedEndPage = 0ull) noexcept;
    bool TryMapTitleBufferPageLocked(uint64_t pageIndex);
    bool OpenTitleBufferAtAddressLocked(uint64_t titleAddress);
    void OpenTitleBuffersInWrittenSpanLocked(uint64_t firstPage, uint64_t endPage) noexcept;
    [[nodiscard]] bool IsNativeTitlePageLocked(uint64_t page) const noexcept;
    [[nodiscard]] translated_shader_cache::TranslatedPageDirectoryBinding BuildBindingForHeapLocked(
        ID3D12DescriptorHeap* visibleHeap) noexcept;
    [[nodiscard]] translated_shader_cache::TranslatedPageDirectoryBinding TryBuildFastHeapBindingLockFree(
        ID3D12DescriptorHeap* visibleHeap) const noexcept;

    // --- Memory Probing & Packed Source Parsing (lock-free / immutable config) ---
    [[nodiscard]] bool ProbeTitlePageReadableUnlocked(uint64_t pageStart) const noexcept;
    [[nodiscard]] bool ReadTitleBytesUnlocked(uint64_t titleVa, void* dst, size_t bytes) const noexcept;
    [[nodiscard]] mapped_identity::PackedBvhHeader ProbePackedSourceUnlocked(uint64_t address) const noexcept;
    [[nodiscard]] page_dir_detail::RoGuardArmResult TryArmReadOnlyGuardUnlocked(
        ScarlettReadOnlyPageGuard& readOnlyPageGuard,
        uint64_t pageStart,
        uint64_t alias,
        uint32_t* remainingRoArmBudget) const noexcept;

    // --- Arena Residency, Eviction & Out-of-Lock Sampling (scarlett_arena_residency.cpp) ---
    static void PinArenaPageLocked(uint64_t page, HeldArenaPage& held, RecordingReferences* refs);
    static bool CanAutomaticallyReclaimArenaPage(const HeldArenaPage& page) noexcept;
    static uint32_t MergeChangedDwords(
        const uint8_t* titlePiece, uint8_t* mirrorPiece, uint32_t pieceOffset, HeldArenaPage& held) noexcept;
    bool EnsureArenaSlotAvailable(std::unique_lock<std::mutex>& lock);
    [[nodiscard]] uint8_t* ArenaMirrorDataLocked(FreeArenaSlot slot) noexcept;
    [[nodiscard]] MirrorPage& ArenaMirrorPageLocked(FreeArenaSlot slot) noexcept;
    void UnindexArenaMirrorLocked(FreeArenaSlot slot) noexcept;
    bool AcquireArenaMirrorLocked(const uint8_t* bytes, uint64_t directPfn,
                                  FreeArenaSlot& out) noexcept;
    bool ReleaseArenaMirrorLocked(FreeArenaSlot slot) noexcept;
    bool EnsureWritableArenaMirrorLocked(HeldArenaPage& held) noexcept;
    void ShareArenaMirrorLocked(HeldArenaPage& held, uint64_t directPfn) noexcept;
    bool MapPageWithLock(
        std::unique_lock<std::mutex>& lock,
        uint64_t pageIndex,
        bool allowArenaFallback,
        bool* arenaCapacityBlocked = nullptr,
        uint32_t* remainingRoArmBudget = nullptr,
        RecordingReferences* refs = nullptr);
    bool ReclaimArenaPageLocked(uint64_t pageIndex) noexcept;
    void SweepArenaPages(std::unique_lock<std::mutex>& lock) noexcept;
    void TrimEmptyArenasLocked(uint64_t frame) noexcept;
    uint32_t TryEvictColdArenaPagesLocked(uint32_t targetCount, uint64_t minAgeFrames = 0ull) noexcept;
    [[nodiscard]] bool IsHeldRoGuardFastCleanLocked(
        uint64_t page,
        HeldArenaPage& held,
        ScarlettReadOnlyPageGuard& guard,
        uint64_t curXmemGen) const noexcept;
    void MarkArenaPageDirtyLocked(uint64_t page, HeldArenaPage& held) noexcept;
    using SampleScratchPool =
        std::vector<std::array<uint8_t, ScarlettTranslatedPageDirectory::kPageBytes>>;
    struct SampleBatchResult {
        HRESULT hr = S_OK;
        uint32_t refreshedPages = 0u;
        bool allComplete = true;
    };
    [[nodiscard]] page_dir_detail::PageSampleJob BuildPageSampleJobLocked(
        uint64_t page,
        HeldArenaPage& held,
        uint64_t frameIndex,
        bool submissionInitialRefresh,
        bool required,
        unsigned int diagnosticStage = 0u) const;
    void SamplePageOutsideLock(
        const page_dir_detail::PageSampleJob& job,
        ScarlettWriteWatchJournal* journal,
        std::vector<ScarlettWriteWatchJournal::DirtyRange>& wwScratch,
        SampleScratchPool& scratchPool,
        uint32_t* remainingRoArmBudget,
        page_dir_detail::PageSampleOutcome& out) const noexcept;
    bool CommitPageSampleLocked(
        const page_dir_detail::PageSampleOutcome& outcome,
        const SampleScratchPool& scratchPool,
        bool& outRefreshed,
        bool& outComplete,
        bool& outNeedsRetry) noexcept;
    SampleBatchResult ExecuteArenaSampleBatch(
        std::unique_lock<std::mutex>& lock,
        std::vector<page_dir_detail::PageSampleJob> workList,
        uint64_t frameIndex,
        bool submissionMode,
        uint32_t* remainingRoArmBudget);
    uint32_t RefreshArenaPagesBatch(
        std::unique_lock<std::mutex>& lock,
        std::span<const uint64_t> pages,
        uint64_t frameIndex,
        bool submissionInitialRefresh,
        bool* allPagesRead = nullptr,
        uint32_t* remainingRoArmBudget = nullptr);
    // Reports first-page admission. Additional pages are lookahead, and
    // recorded arena references are revalidated before GPU submission.
    bool MapAndRefreshWindow(
        std::unique_lock<std::mutex>& lock,
        uint64_t firstPage,
        uint64_t endPage,
        uint64_t frameIndex,
        RecordingReferences* refs,
        uint32_t* remainingRoArmBudget = nullptr,
        bool boundedWrittenSpan = false,
        bool openedForWrite = false);
    HRESULT MapPackedSource(
        std::unique_lock<std::mutex>& lock,
        uint64_t address,
        uint64_t bytes,
        RecordingReferences* refs,
        bool retryRefused = false,
        uint32_t* remainingRoArmBudget = nullptr,
        uint64_t headerQword = 0ull,
        bool submissionForceWhole = false);
    void ScanUploadBufferForBlasPointers(
        std::unique_lock<std::mutex>& lock,
        uint64_t address,
        uint64_t frameIndex,
        RecordingReferences* refs,
        uint32_t* remainingRoArmBudget);
    [[nodiscard]] bool HasMappedFaultEntriesLocked() const noexcept;
    uint32_t DrainFaultPagesLocked(std::vector<uint64_t>& outPages, uint32_t maxPages);
    void ServiceFaultPagesLocked(
        std::unique_lock<std::mutex>& lock, uint64_t frameIndex, uint32_t& roArmBudget);
    [[nodiscard]] translated_shader_cache::TranslatedPageDirectoryBinding TryFastLockFreeDispatchPrepare(
        const DispatchPrepareRequest& req, RecordingReferences* refs) const noexcept;
    [[nodiscard]] translated_shader_cache::TranslatedPageDirectoryBinding PrepareForDispatchImpl(
        const DispatchPrepareRequest& req);

    // --- Upload & Readback Pipeline (scarlett_arena_transfer.cpp) ---
    bool SnapshotPendingUploadsLocked(
        ID3D12GraphicsCommandList* cmdList,
        bool listStartedCommon,
        bool finishInCommon,
        page_dir_detail::PendingUploadSnapshot& out);
    HRESULT RecordUploadSnapshotToCommandList(
        page_dir_detail::PendingUploadSnapshot& snapshot,
        ID3D12GraphicsCommandList* cmdList,
        D3D12_COMMAND_LIST_TYPE listType,
        bool finishInCommon,
        D3D12_RESOURCE_STATES* inoutDirectoryState,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& outRetainedResources,
        std::vector<Microsoft::WRL::ComPtr<IUnknown>>* outLeaseHolders = nullptr) noexcept;
    HRESULT RecordSyncLocked(
        ID3D12GraphicsCommandList* cmdList,
        D3D12_COMMAND_LIST_TYPE listType,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* transferKeepAlive,
        D3D12_RESOURCE_STATES* inoutDirectoryState,
        bool finishInCommon = false);
    HRESULT PrepareSubmissionUploadImpl(
        D3D12_COMMAND_LIST_TYPE type,
        SubmissionUpload& upload,
        const std::unordered_set<uint64_t>* referencedArenaPages,
        std::span<RecordingReferences* const> recordings,
        bool retainNativeBackings);
    HRESULT PrepareArenaReadbackImpl(
        D3D12_COMMAND_LIST_TYPE type,
        const std::unordered_set<uint64_t>& pages,
        ArenaReadbackBatch& batch);
    HRESULT PublishArenaReadbackImpl(const PlacedBufferReadback& record) noexcept;
    HRESULT MaterializeLocked() noexcept;

    // --- Synchronization & Core State ---
    mutable std::mutex mutex;
    std::condition_variable shutdownCv;
    std::condition_variable arenaGrowthCv;
    uint32_t inFlightUnlockedOps = 0u;
    uint32_t pendingArenaAllocations = 0u;
    bool shuttingDown = false;

    Microsoft::WRL::ComPtr<ID3D12Device> device;
    std::shared_ptr<ScarlettResourceAddressRegistry> resourceRegistry;
    std::shared_ptr<ScarlettAddressRangeTable> addressRanges;
    ScarlettWriteWatchJournal* writeWatchJournal = nullptr;
    Config config{};
    uint64_t minTitlePage = 0x10000ull;

    // --- Address Mapping State ---
    Microsoft::WRL::ComPtr<ID3D12Resource> directoryGpuBuffer;
    page_dir_detail::SparseDirectoryShadow directoryShadow;
    D3D12_GPU_VIRTUAL_ADDRESS directoryGpuVa = 0ull;
    uint64_t accountedDirectoryL1Bytes = 0ull;

    Microsoft::WRL::ComPtr<ID3D12Resource> faultBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource> faultReadbackBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource> faultZeroUploadBuffer;
    uint32_t* mappedFaultBuffer = nullptr;
    bool faultBufferCpuMapped = false;
    D3D12_GPU_VIRTUAL_ADDRESS faultGpuVa = 0ull;

    std::array<uint64_t, kDirectoryChunkWords> dirtyDirectoryChunks{};
    uint64_t recordingWindowRevision = 0ull;
    std::atomic<uint64_t> recordingWindowRevisionAtomic{0ull};
    bool gpuDirectorySynced = false;
    bool initialized = false;
    bool configuredLazy = false;
    bool materializeFailed = false;
    HRESULT materializeError = S_OK;
    std::atomic<bool> runtimeWiringReady{false};
    std::atomic<bool> hasDirtyGpuWorkAtomic{false};
    std::atomic<bool> submissionSyncFailed{false};
    std::atomic<uint32_t> populatedPageCountAtomic{0u};
    std::atomic<uint32_t> copyCountAtomic{0u};
    std::atomic<uint64_t> directoryGpuVaAtomic{0ull};
    std::atomic<uint64_t> faultGpuVaAtomic{0ull};
    std::atomic<ID3D12Resource*> directoryGpuResourceAtomic{nullptr};
    std::atomic<ID3D12Resource*> faultResourceAtomic{nullptr};
    std::atomic<uint32_t*> mappedFaultBufferAtomic{nullptr};
    std::atomic<uint32_t> frameFaultPagesServicedAtomic{0u};
    std::atomic<uint64_t> currentFrameAtomic{UINT64_MAX};
    std::atomic<uint32_t> pendingBvhOutputs{0u};
    std::atomic<uint32_t> completedBvhOutputs{0u};
    std::array<FastHeapCacheEntry, kFastHeapCacheSlots> fastHeapCache{};

    // Directory-wide current-frame prepared window cache shared across command lists
    // under a reader-writer SRWLOCK (never acquires Impl::mutex on the fast path).
    // Holds weak page leases only so SweepArenaPages eviction (use_count() == 1) is
    // never blocked; gated by (frame, dirRev, mapGen, poolGen) + FaultLogRing/WW epoch.
    struct FramePreparedWindowEntry {
        uint64_t endPage = 0ull;
        uint64_t roFaultLogSeq = 0ull;
        uint64_t canonFirst64k = 0ull;
        uint64_t canonLast64k = 0ull;
        uint64_t altFirst64k = 0ull;
        uint64_t altLast64k = 0ull;
        uint64_t wwStripeEpochSum = 0ull;
        uint32_t wwStripeMask = 0u;
        bool writableOpened = false;
        bool firstMapped = true;
        bool hasRefusedHole = false;
        bool hasRoGuardedPages = false;
        bool hasNonRoArenaPages = false;
        std::vector<std::pair<uint64_t, std::weak_ptr<const void>>> arenaPageLeases;
    };
    static constexpr size_t kMaxFramePreparedWindows = 4096u;
    mutable SRWLOCK framePreparedLock = SRWLOCK_INIT;
    uint64_t framePreparedFrame = UINT64_MAX;
    uint64_t framePreparedDirRev = UINT64_MAX;
    uint64_t framePreparedMapGen = UINT64_MAX;
    uint64_t framePreparedPoolGen = UINT64_MAX;
    std::map<uint64_t, FramePreparedWindowEntry> framePreparedWindows;
    std::unordered_set<uint64_t> framePreparedNativeAddresses;

    // --- Residency & Copy Tables ---
    std::vector<CopyEntry> copies;
    std::unordered_map<const ID3D12Resource*, uint32_t> copyIndexByNative;
    Microsoft::WRL::ComPtr<page_dir_detail::NativeCopySubmissionEpoch> nativeSubmissionEpoch;
    // FIFO order follows the epoch chain. Reserve the maximum slot count at
    // initialization so final VA removal cannot fail from a new allocation.
    std::vector<uint32_t> pendingNativeDescriptorSlots;
    std::vector<Arena> arenas;
    std::vector<FreeArenaSlot> freeArenaSlots;
    std::vector<FreeArenaSlot> freeMirrorSlots;
    // Index only live, exact CPU baselines of explicit physical pages.
    // No entries or committed memory survive the final mirror owner.
    std::unordered_map<uint64_t, FreeArenaSlot> mirrorByPfn;
    std::unordered_map<uint64_t, HeldArenaPage> heldArenaPages;
    std::unordered_map<uint64_t, BvhOutputCompletion> arenaBvhCompletions;
    struct TrackedPackedSource {
        uint64_t headerQword = 0ull;
        uint64_t byteLength = 0ull;
        uint64_t lastFrame = 0ull;
    };
    static constexpr uint64_t kPackedReuploadGapFrames = 8ull;
    std::unordered_map<uint64_t, TrackedPackedSource> trackedPackedSources;
    std::vector<uint64_t> arenaPageOrder;
    size_t arenaSweepCursor = 0u;
    std::vector<uint64_t> dirtyArenaPages;
    std::unordered_set<uint64_t> refusedPages;
    uint64_t refusedPagesMapGen = 0ull;
    std::unordered_map<ID3D12DescriptorHeap*, HeapBindingState> heaps;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> internalUploadRetain;

    // Pooled command allocators/lists and staging buffers for upload & readback
    // prologues/epilogues, gated by ResourcePoolLeaseToken + keepAlive retirement.
    pool_core::CommandRecorderPool transferRecorderPool{32u};
    pool_core::PooledBufferRecycler uploadStagingPool{
        pool_core::PooledBufferRecycler::Config{
            D3D12_HEAP_TYPE_UPLOAD,
            D3D12_RESOURCE_STATE_GENERIC_READ,
            D3D12_RESOURCE_FLAG_NONE,
            true,
            pool_core::PoolBudgetPolicy{
                32u,
                32ull * 1024ull * 1024ull,
                8ull * 1024ull * 1024ull,
                64ull * 1024ull,
                4u,
                pool_core::PoolBudgetKind::Staging,
            },
        }};
    pool_core::PooledBufferRecycler readbackSlabPool{
        pool_core::PooledBufferRecycler::Config{
            D3D12_HEAP_TYPE_READBACK,
            D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_FLAG_NONE,
            false,
            pool_core::PoolBudgetPolicy{
                8u,
                8ull * 1024ull * 1024ull,
                8ull * 1024ull * 1024ull,
                64ull * 1024ull,
                4u,
                pool_core::PoolBudgetKind::Staging,
            },
        }};

    uint32_t populatedPageCount = 0u;
    uint32_t activeCopyCount = 0u;
    uint32_t titleBufferCopyCount = 0u;
    uint32_t faultPagesMappedTotal = 0u;
    uint32_t frameFaultPagesServiced = 0u;
    ScarlettFaultBacklog faultBacklog;
    uint64_t currentFrame = UINT64_MAX;
    uint64_t nextEvictionDrainMs = 0ull;
    bool evictionDrainInProgress = false;
    uint64_t submitSequence = 0ull;

    // --- Telemetry ---
    uint64_t faultsDrained = 0ull;
    uint64_t faultPagesMapped = 0ull;
    uint64_t faultArenaRefreshes = 0ull;
    uint64_t faultRetries = 0ull;
    uint64_t directorySyncs = 0ull;
    uint64_t directoryChunksUploaded = 0ull;
    uint64_t arenaPageUploads = 0ull;
    std::atomic<uint64_t> uploadSnapshotDecommittedBytes{0ull};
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
    mutable std::atomic<uint64_t> arenaRecordingWindowHits{0ull};
    mutable std::atomic<uint64_t> arenaRecordingWindowPagesAvoided{0ull};
    mutable std::atomic<uint64_t> arenaLockFreeWindowHits{0ull};
    mutable std::atomic<uint64_t> arenaOutOfLockSamples{0ull};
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
    uint64_t titleBuffersOpenedForWrite = 0ull;
    uint64_t titleBuffersUnregistered = 0ull;
};

} // namespace pc_compat

