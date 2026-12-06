#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <d3d12.h>
#include <wrl/client.h>

#include <cstddef>
#include <span>
#include <memory>
#include <vector>

#include "scarlett_readback_ranges.h"

struct XMemCompatPhysicalLayoutLease;

namespace pc_compat {

class ScarlettResource;

struct ReadbackSectionRangeEpoch {
    UINT32 sectionSlotId = 0u;
    UINT32 firstChunk = 0u;
    UINT32 chunkCount = 0u;
    UINT32 reserved = 0u;
    UINT64 expectedEpochSum = 0ull;
    UINT64 mappingGen = 0ull;
};

struct ReadbackPageSnapshot {
    UINT64 cpuVa = 0;
    UINT64 physicalPfn = 0; // zero: not managed by xmem physical allocator
};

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
    // The caller has matched this lease to the exact native registration.
    // Verify the observed PFNs against its original mappings before keeping
    // them as the cross-queue conflict keys for completion.
    [[nodiscard]] bool CaptureSelectivePhysicalLayout(
        std::shared_ptr<XMemCompatPhysicalLayoutLease> layout) noexcept;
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

namespace d3d12_internal {
struct ScarlettCommandList;
std::span<const PlacedBufferReadback> RecordedPlacedBufferReadbacks(
    const ScarlettCommandList* list) noexcept;
} // namespace d3d12_internal

} // namespace pc_compat
