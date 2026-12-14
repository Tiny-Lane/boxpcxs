#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <d3d12.h>
#include <wrl/client.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <memory>
#include <string>
#include <vector>

#include "scarlett_readback_ranges.h"
#include "../../xmem/xmem_region_metadata.h"

namespace pc_compat {

class ScarlettResource;

using ReadbackSectionRangeEpoch = XMemCompatSectionRangeEpoch;
using ReadbackPageSnapshot = XMemCompatPageIdentityEntry;

struct PlacedBufferPublishInfo {
    UINT64 copiedBytes = 0ull;
    UINT64 minChangedRawVa = 0ull;
    UINT64 maxChangedRawEnd = 0ull;
};

// An unconditional reset precedes native execution. Writing one in the
// title list uses the same hardware predication as its buffer copy.
struct PredicatedBufferCopyResult {
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;
    Microsoft::WRL::ComPtr<ID3D12Resource> constants;
    UINT64 readbackOffset = 0ull;
    UINT64 constantsOffset = 0ull;

    void RecordReset(ID3D12GraphicsCommandList& list) const noexcept;
    void RecordExecuted(ID3D12GraphicsCommandList& list) const noexcept;
    [[nodiscard]] HRESULT PublicationStatus() const noexcept;
};

// A GPU copy into a CPU-backed title buffer, published after queue completion.
// The recorded resources also survive command-list replay until Reset.
struct PlacedBufferReadback {
    Microsoft::WRL::ComPtr<ID3D12Resource> source;
    Microsoft::WRL::ComPtr<ID3D12Resource> destination;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;
    Microsoft::WRL::ComPtr<ID3D12Resource> scratch;
    Microsoft::WRL::ComPtr<ID3D12Resource> titleBuffer;
    void* titleBacking = nullptr;
    UINT64 destinationOffset = 0;
    UINT titlePitch = 0;
    UINT rowBytes = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT hostFootprint{};
    D3D12_BOX sourceBox{};
    // Optional GPU pre-dispatch snapshot in the same staging buffer.
    // Exact registration readbacks publish changed bytes, including sub-DWORD tails.
    UINT64 compareBeforeOffset = UINT64_MAX;
    // Raw slot-memory arenas have no ScarlettResource proxy. A lease keeps
    // the arena slot assigned until the queued GPU snapshots retire.
    UINT64 rawArenaBackingBytes = 0ull;
    UINT64 rawArenaMappingRevision = 0ull;
    std::shared_ptr<const void> rawArenaLease;
    // Optional GpuWrittenResourceTracker write epoch captured when this
    // readback was queued so older completions never claim newer GPU writes.
    UINT64 destinationWriteEpoch = 0ull;
    // Urgent synchronous publication (e.g. BVH postbuild compacted-size query):
    // wait for CPU landing before returning from ExecuteCommandLists.
    bool urgentSyncPublish = false;
    // Selective compute-UAV readback whose pre-dispatch baseline was captured
    // in-list and whose post-execution snapshot is appended at submission.
    bool deferAfterCopyToSubmit = false;
    // Notify UMA buffer refresh caches when changed dwords land into title RAM
    // so sibling placed copies / windows observe GPU-written bytes.
    bool notifyUmaDirtyOnPublish = false;
    // Bounded Compute writes use a native byte range and a separate logical
    // destination range in one exact title registration.
    UINT64 selectiveRegistrationToken = 0ull;
    UINT64 selectiveNativeOffset = 0ull;
    std::shared_ptr<const PredicatedBufferCopyResult> predicatedCopy;
    // Private shader fault records have no guest destination. The after-list
    // copies the first failing PC/VGPR, then clears the UAV for list replay.
    UINT64 registerFaultResetOffset = UINT64_MAX;
    UINT64 registerFaultShader = 0;
    bool IsRegisterFault() const noexcept { return registerFaultResetOffset!=UINT64_MAX; }

    [[nodiscard]] UINT64 SelectiveNativeOffset() const noexcept
    {
        return selectiveRegistrationToken ? selectiveNativeOffset : destinationOffset;
    }
    [[nodiscard]] bool SameSelectiveIdentity(const PlacedBufferReadback& rhs) const noexcept;
    [[nodiscard]] bool MatchesSelectiveRecording(
        ID3D12Resource* native, UINT64 token, UINT64 mappingGeneration) const noexcept
    {
        return deferAfterCopyToSubmit && source.Get() == native &&
            selectiveRegistrationToken == token && capturedMappingGen_ == mappingGeneration;
    }

    [[nodiscard]] bool CaptureMappingGeneration() noexcept;
    // Fast lock-free/zero-syscall revalidation of a cached section-epoch or non-pool
    // MEM_PRIVATE template across unrelated global XMem mappingGen bumps.
    [[nodiscard]] bool RevalidateTemplateForCurrentGeneration(UINT64 expectedMappingGen) noexcept;
    [[nodiscard]] bool IsAllPrivateMem() const noexcept { return capturedAllPrivateMem_; }
    // The caller has matched this lease to the exact native registration.
    // Verify the observed PFNs against its original mappings before keeping
    // them as the cross-queue conflict keys for completion.
    [[nodiscard]] bool CaptureSelectivePhysicalLayout(
        std::shared_ptr<XMemCompatPhysicalLayoutLease> layout) noexcept;
    // True only when this recording actually captured a selective physical
    // layout lease. Submission must not infer this from the current backing
    // state, which can differ from what the recording captured.
    [[nodiscard]] bool HasSelectivePhysicalLayout() const noexcept
    {
        return selectivePhysicalLayout_ != nullptr;
    }
    // Fast single-page capture for raw arena readbacks using an already-verified
    // CPU alias and physical PFN (still checks page readability and stability).
    [[nodiscard]] bool CaptureRawArenaPage(
        UINT64 pageStart,
        UINT64 verifiedCpuVa,
        UINT64 verifiedPfn,
        UINT64 expectedMappingGen) noexcept;
    // Raw arena records cover exactly one title page. Match its captured
    // physical backing to the arena's current CPU baseline before publication.
    [[nodiscard]] bool ValidateRawArenaPhysicalPage(UINT64 pfn, UINT64 revision) const noexcept;
    UINT64 DestinationSpan() const noexcept;
    UINT64 HostSpan() const noexcept;
    // Include title/CPU addresses and physical byte identities for cross-queue hazards.
    void AppendPublicationRanges(std::vector<ReadbackPublicationRange>& out) const;
    using WriteObserver = void (*)(void*, UINT64, const std::byte*, size_t) noexcept;
    HRESULT Publish(
        WriteObserver observer = nullptr,
        void* context = nullptr,
        PlacedBufferPublishInfo* outInfo = nullptr,
        const std::byte* preMappedReadbackBase = nullptr) const noexcept;

private:
    // Shared by recording and completion. Current-VA writes revalidate the
    // aliases, and leased writes retain the PFNs as conflict keys.
    std::shared_ptr<const std::vector<ReadbackPageSnapshot>> resolvedCpuPages_;
    std::shared_ptr<XMemCompatPhysicalLayoutLease> selectivePhysicalLayout_;
    UINT64 capturedMappingGen_ = 0ull;
    ReadbackSectionRangeEpoch capturedSectionEpoch_{};
    bool hasCapturedSectionEpoch_ = false;
    bool capturedAllPrivateMem_ = false;
};

struct PlacedBufferReadbackStats {
    UINT64 queued = 0ull;
    UINT64 published = 0ull;
    UINT64 publishedBytes = 0ull;
    UINT64 droppedRemap = 0ull;
    UINT64 failed = 0ull;
    UINT64 rejectedTooLarge = 0ull;
};

struct PlacedBufferReadbackProfTicks {
    UINT64 mapTicks = 0ull;
    UINT64 diffTicks = 0ull;
    UINT64 verifyTicks = 0ull;
    UINT64 verifyDisarmTicks = 0ull;
    UINT64 verifyIdentityTicks = 0ull;
    UINT64 verifyVqTicks = 0ull;
    UINT64 writeTicks = 0ull;
    UINT64 capRevalOk = 0ull;
    UINT64 capRevalFail = 0ull;
    UINT64 capFp0Hits = 0ull;
    UINT64 capFp0ProbeFails = 0ull;
    UINT64 capFp1Ok = 0ull;
    UINT64 capFp1Priv = 0ull;
    UINT64 capFp1Alias = 0ull;
    UINT64 capSlowOk = 0ull;
    UINT64 capFp1IdTicks = 0ull;
    UINT64 capFp1VqTicks = 0ull;
    UINT64 capFp1SecEpTicks = 0ull;
    UINT64 capSlowTicks = 0ull;
};

void NotePlacedBufferReadbackQueued() noexcept;
void NotePlacedBufferReadbackRejectedTooLarge() noexcept;
PlacedBufferReadbackStats SnapshotPlacedBufferReadbackStats() noexcept;
PlacedBufferReadbackProfTicks SnapshotPlacedBufferReadbackProfTicks() noexcept;

// S_FALSE selects the existing native copy path. A successful prepare records
// no commands. The title must keep address-backed allocations live through
// queue completion, as required for the original copy.
HRESULT PreparePlacedBufferReadback(
    ID3D12Device& device,
    ScarlettResource& titleBuffer,
    ID3D12Resource& nativeDestination,
    ID3D12Resource& nativeSource,
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& destination,
    UINT dstX, UINT dstY, UINT dstZ,
    UINT sourceSubresource, const D3D12_BOX* sourceBox,
    PlacedBufferReadback& out) noexcept;

void RecordPlacedBufferReadback(
    ID3D12GraphicsCommandList& list,
    const PlacedBufferReadback& readback,
    const D3D12_TEXTURE_COPY_LOCATION& destination,
    UINT dstX, UINT dstY, UINT sourceSubresource) noexcept;

struct MappedTextureReadbackStats {
    UINT64 enrolledTotal = 0ull;
    UINT64 liveCount = 0ull;
    UINT64 liveBytes = 0ull;
    UINT64 mapHits = 0ull;
    UINT64 nonZeroMapReads = 0ull;
    UINT64 copiesRecorded = 0ull;
    UINT64 copiedBytes = 0ull;
    UINT64 skippedWriteOnly = 0ull;
    UINT64 skippedOffset = 0ull;
    UINT64 skippedSubresource = 0ull;
    UINT64 skippedNotTitleTarget = 0ull;
    UINT64 skippedTooLarge = 0ull;
    UINT64 skippedCap = 0ull;
    UINT64 skippedFormat = 0ull;
    UINT64 retiredCount = 0ull;
    float lastTinyF32[4]{};
};

// Generic D3D12 Map()-triggered async readback hub for small GPU-written DEFAULT
// textures (e.g. exposure targets / small byte grids mapped directly on UMA).
// Map() returns a persistently mapped zero-initialized READBACK buffer without
// stalling; submissions that write an enrolled texture append a non-stalling
// COMMON -> COPY_SOURCE -> CopyTextureRegion -> COMMON copy list behind the batch.
class MappedTextureReadbackHub final {
public:
    static constexpr UINT64 kMaxSingleTextureReadbackBytes = 1024ull * 1024ull;
    static constexpr UINT64 kMaxTotalTextureReadbackBytes = 8ull * 1024ull * 1024ull;

    static MappedTextureReadbackHub& Instance() noexcept;

    [[nodiscard]] static bool HasEnrolledTextures() noexcept
    {
        return sLiveCount_.load(std::memory_order_relaxed) != 0u;
    }

    static void NoteUnknownTextureUavWrite() noexcept
    {
        if (HasEnrolledTextures()) {
            sUnknownUavWriteEpoch_.fetch_add(1ull, std::memory_order_release);
        }
    }

    [[nodiscard]] static UINT64 UnknownTextureUavWriteEpoch() noexcept
    {
        return sUnknownUavWriteEpoch_.load(std::memory_order_acquire);
    }

    static void NoteCandidateWrite(
        std::vector<ID3D12Resource*>& listWrites,
        ID3D12Resource* native) noexcept
    {
        if (!native || !HasEnrolledTextures()) {
            return;
        }
        Instance().NoteCandidateWriteSlow(listWrites, native);
    }

    [[nodiscard]] bool IsEnrolledFast(const ID3D12Resource* native) const noexcept;

    void* AcquireMappedPtr(
        ID3D12Resource* nativeTexture,
        const D3D12_RESOURCE_DESC& scarlettDesc,
        UINT subresource,
        const D3D12_RANGE* readRange,
        bool hasReadRange) noexcept;

    void Forget(ID3D12Resource* nativeTexture) noexcept;

    struct SourceStateResolver {
        const void* context = nullptr;
        // False means the source cannot be copied at this submission boundary.
        bool (*resolve)(const void*, ID3D12Resource*, D3D12_RESOURCE_STATES&) noexcept = nullptr;
    };

    [[nodiscard]] bool HasPendingWorkForSubmit(
        ID3D12Device* device,
        std::span<ID3D12Resource* const> batchWrittenTextures,
        bool includeInitialOrEpochWrites,
        SourceStateResolver sourceStates) const noexcept;

    HRESULT RecordPendingCopies(
        ID3D12GraphicsCommandList& list,
        ID3D12Device* device,
        D3D12_COMMAND_LIST_TYPE listType,
        std::span<ID3D12Resource* const> batchWrittenTextures,
        bool includeInitialOrEpochWrites,
        SourceStateResolver sourceStates,
        Microsoft::WRL::ComPtr<IUnknown>& outKeepAlive,
        UINT* outRecordedCount = nullptr) noexcept;

    // Commit only after the native batch containing the snapshot has been enqueued.
    void NoteSubmittedCopies(
        ID3D12Device* device,
        std::span<ID3D12Resource* const> batchWrittenTextures,
        IUnknown* recordedCopies) noexcept;

    [[nodiscard]] MappedTextureReadbackStats SnapshotStats() const noexcept;

private:
    MappedTextureReadbackHub() noexcept = default;
    ~MappedTextureReadbackHub() = default;
    MappedTextureReadbackHub(const MappedTextureReadbackHub&) = delete;
    MappedTextureReadbackHub& operator=(const MappedTextureReadbackHub&) = delete;

    void NoteCandidateWriteSlow(
        std::vector<ID3D12Resource*>& listWrites,
        ID3D12Resource* native) const noexcept;

    struct Impl;
    static Impl& State() noexcept;
    inline static std::atomic<UINT32> sLiveCount_{0u};
    inline static std::atomic<UINT64> sUnknownUavWriteEpoch_{0ull};
};

void InstallMappedTextureReadbackHooks() noexcept;
void AppendMappedTextureReadbackLayoutDiag(std::string& out) noexcept;

namespace d3d12_internal {
struct ScarlettCommandList;
std::span<const PlacedBufferReadback> RecordedPlacedBufferReadbacks(
    const ScarlettCommandList* list) noexcept;
} // namespace d3d12_internal

} // namespace pc_compat
