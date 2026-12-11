#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <d3d12.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace pc_compat::d3d12_internal {

// Shared immutable resource-access contract bridging:
// - P01 (Descriptor Binding Plan / DynamicTableLease producer),
// - P02 (Incremental UMA refresh & SubmissionUmaPlan consumer),
// - P03 (QueueSubmissionPacket submission & retirement consumer).
//
// Keep this header lightweight and dependency-free (no descriptor bridge or
// UMA internal headers) so all three layers include it without cycles.

enum class ResourceAccessFlags : uint16_t {
    None              = 0u,
    ReadSrv           = 1u << 0u,
    WriteUav          = 1u << 1u,
    ReadCbv           = 1u << 2u,
    HasCounter        = 1u << 3u,
    HasShadow         = 1u << 4u,
    ProjectedBuffer   = 1u << 5u,
    GpuOwnedAliasPool = 1u << 6u,
    UnboundedSpan         = 1u << 7u, // byteLength == 0 -> view covers full backing span
    ResolvedBacking       = 1u << 8u, // titleBaseAddr / backingBytes / nativeBaseOffset resolved
    UnregisteredAtCapture = 1u << 9u, // Unprojected buffer had no UMA registration at registryBufferMutationEpoch
};

constexpr uint16_t ResourceAccessFlagBits(ResourceAccessFlags flag) noexcept
{
    return static_cast<uint16_t>(flag);
}

constexpr bool HasResourceAccessFlag(uint16_t mask, ResourceAccessFlags flag) noexcept
{
    return (mask & static_cast<uint16_t>(flag)) != 0u;
}

// Describes one buffer view (SRV read, UAV write, or CBV read) inside a
// materialized descriptor table or binding plan. The owning DynamicTableLease
// or binding plan keeps the borrowed resource pointers alive.
struct BufferAccessEntry {
    ID3D12Resource* nativeBuffer  = nullptr;
    ID3D12Resource* counterBuffer = nullptr;
    UINT64 bindingToken           = 0ull; // Registry binding token (projected or unprojected)
    UINT64 titleBaseAddr          = 0ull; // Title VA for backing offset 0 (or projected titleVa before resolution)
    UINT64 backingBytes           = 0ull; // Total backing byte size (0 if unresolved)
    UINT64 nativeBaseOffset       = 0ull; // Projected offset inside nativeBuffer
    UINT64 byteOffset             = 0ull; // View start byte offset within backing
    UINT64 byteLength             = 0ull; // View byte span (0 => UnboundedSpan)
    UINT relativeSlot             = 0u;   // Slot index relative to table base
    uint16_t flags                = 0u;   // Bitmask of ResourceAccessFlags
    uint32_t elementStride        = 0u;   // Structured/typed element byte stride (0 if raw/untyped)
};

// Unified published texture view dimension. SRV and UAV dimensions are
// mapped onto this single enum at publication so consumers never have to
// guess which original enum a stored value came from.
enum class TextureViewDimension : uint8_t {
    Unknown = 0u,
    Texture1D,
    Texture1DArray,
    Texture2D,
    Texture2DArray,
    Texture2DMS,
    Texture2DMSArray,
    Texture3D,
    TextureCube,
    TextureCubeArray,
    Buffer,
    RaytracingAccelerationStructure,
};

// One texture SRV/UAV slot inside a materialized table. The resource pointer
// is borrowed with the same lifetime rule as BufferAccessEntry::nativeBuffer:
// it stays valid while the owning DynamicTableLease retains the view or resource.
// titleAddr is the publication-time view title VA (0 when unavailable, e.g.
// view-address mapping disabled); consumers must still resolve the UMA
// backing base via the registry and must not treat 0 as a valid address.
// Entries are stored in ascending slot order.
//
// The view fields below are the publication-time facts of the actual view
// bound in this slot. mipLevelCount/arraySliceCount keep the raw D3D12
// semantics of the source view (SRV: 0 means all remaining levels/slices
// from the first index; UAV texture views always cover exactly one mip).
// For Texture3D the array fields describe the W-slice window
// (firstArraySlice == FirstWSlice, arraySliceCount == WSize for UAV and
// 0 = all depth for SRV). For TextureCubeArray firstArraySlice is the
// First2DArrayFace and arraySliceCount is NumCubes (0 = all remaining
// cubes); for TextureCube arraySliceCount is 1. planeSlice is only
// meaningful for Texture2D/Texture2DArray and is 0 for every other
// dimension. viewFormat is the raw view format (UNKNOWN means the
// default/typeless format, i.e. nativeDesc.Format). When the complete
// view facts could not be resolved at publication, viewKnown is false
// and hasCompleteTextureAccess is false; consumers must fall back to
// the exact token path instead of treating the entry as a full window.
struct TextureAccessEntry {
    UINT slot = 0u;
    ID3D12Resource* resource = nullptr;
    UINT64 titleAddr = 0ull;
    D3D12_RESOURCE_DESC nativeDesc{};
    bool isUav = false; // false: SRV read view; true: UAV (write) view
    bool viewKnown = false;
    TextureViewDimension viewDimension = TextureViewDimension::Unknown;
    DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
    UINT firstMipLevel = 0u;
    UINT mipLevelCount = 0u;
    UINT firstArraySlice = 0u;
    UINT arraySliceCount = 0u;
    UINT planeSlice = 0u;
};

// Stable ParseNativeUavViewBasic facts for one published UAV slot, captured
// once at materialization so alias scanning and deferred GPU-write recording
// need not re-parse the same view. Entries cover published bindings only
// (non-null resource) and are stored in ascending relativeSlot order.
struct UavAccessEntry {
    ID3D12Resource* resource = nullptr;
    ID3D12Resource* counterBuffer = nullptr;
    UINT relativeSlot = 0u;
    bool isBufferView = false;
    bool fetchedResourceDesc = false;
    bool rangeValid = false;
    UINT64 elemBytes = 0ull;
    UINT64 beginBytes = 0ull;
    UINT64 rawSpanBytes = 0ull;
    D3D12_RESOURCE_DESC resourceDesc{};
};

// Immutable summary produced ONCE when building a DynamicTableLease or
// persistent DescriptorBindingPlan and cached on the lease/plan.
//
// Fail-closed soundness contracts:
//   - Contract A (`IsAccessSummaryMirrorCurrent`): P02 buffer-SRV mirror
//     equivalence over immutable published lease bindings (`bufferSrvRecordGuards`,
//     `hasLazyBufferSrv`, plus P02 `BufferMutationEpoch`
//     re-peeking in `TryRefreshTableUmaBuffersFromSummaryImpl`).
//   - Contract B (`IsAccessSummaryTextureSourceCurrent`): R142 current title UMA
//     texture source validity for `SyncTranslatedTableUmaTextures` and `summaryNoTex`,
//     requiring zero dynamic/unresolved/lazy/deferred/retired lease slots, strict
//     equality across `directMirror`, `recordEvict` (never bypassed by
//     `bufferSrvRecordGuards`), `deferredTexEvict`, `vaInvalidation`, `vaTopology`,
//     `mirrorHistory`/pending-VA guards when `hasPendingRaw`, and quiescent
//     unchanged `registryTextureMutationEpoch`.
//   - General consumers fall back to exact scan when hasDynamicOrUnresolvedSlot == true.
//   - P02 can consume certified buffer views outside the unresolved slots.
//     Unresolved slots in the requested range require fresh token inspection.
//   - When registryBufferMutationEpoch has advanced, P02 re-peeks bufferEntries
//     via TryPeek*Metadata instead of falling back to a full descriptor scan.
struct BufferSrvRecordGuard {
    uint32_t recordId   = 0u;
    uint32_t kindAndGen = 0u;
};

struct PendingVaShardGuard {
    uint16_t vaShard = 0u;
    uint64_t vaEpoch = 0ull;
};

enum class UnresolvedBufferSrvReason : uint8_t {
    PendingRaw,
    MissingMirrorView,
    MissingNativeView,
    MissingSourceWindow,
};

struct UnresolvedBufferSrv {
    UINT slot = 0u;
    UnresolvedBufferSrvReason reason{};
};

struct TableResourceAccessSummary {
    uint64_t summaryId                    = 0ull; // Monotonic unique non-zero ID for O(1) per-list dedup
    uint64_t mirrorDirectVersion          = 0ull; // Snapshot of ReadMirrorMetadataVersion().mirror
    uint64_t mirrorTopologyVersion        = 0ull; // Snapshot of ReadMirrorMetadataVersion().topology
    uint64_t mirrorRecordsVersion         = 0ull; // Snapshot of ReadMirrorMetadataVersion().records
    uint64_t mirrorHistoryVersion         = 0ull; // Snapshot of ReadMirrorMetadataVersion().history
    uint64_t vaInvalidationEpoch          = 0ull;
    uint64_t recordEvictEpoch             = 0ull;
    uint64_t deferredTexEvictEpoch        = 0ull;
    uint64_t vaTopologyEpoch              = 0ull;
    uint64_t registryBufferIdentity       = 0ull;
    uint64_t registryBufferMutationEpoch  = 0ull;
    uint64_t registryTextureMutationEpoch = 0ull;
    uint32_t coveredSlotCount             = 0u;   // == lease->Count()
    uint32_t bufferReadCount              = 0u;   // Count of ReadSrv entries in bufferEntries
    uint32_t pendingRawSlotCount           = 0u;   // Count of PendingRaw slots in [0, coveredSlotCount)
    UINT64 sourceTableHandle               = 0ull; // Title GPU handle used to publish this summary
    UINT64 sourceCpuHandle                 = 0ull; // First authored mirror slot, independent of the GPU handle
    UINT64 sourceHeapGeneration            = 0ull;
    UINT sourceCpuStride                   = 0u;
    bool hasPendingRaw                    = false;
    bool hasDynamicOrUnresolvedSlot       = false; // true => general consumer falls back to exact token scan
    bool hasUnknownBufferSrvCoverage      = false; // per-slot classification could not be retained
    bool hasCompleteBufferBackingProof    = false; // At capture, every ReadSrv has an exact registered range or a negative registration proof
    bool hasLazyBufferSrv                 = false; // true => ReadSrv came from a materialized LazySrv handle
    bool hasCompleteBufferSrvGuards       = false; // true => every ReadSrv entry is guarded by bufferSrvRecordGuards
    bool hasCompletePendingVaGuards       = false; // true => every PendingRaw slot is guarded by pendingVaShardGuards
    bool hasTextureSrvOrUav               = false;
    bool hasCompleteTextureAccess         = false; // true => every texture access has a textureEntries entry and no unresolved/dynamic slot exists
    bool hasTextureSourceEpochProof       = false; // true => texture source epochs & lease flags certified quiescent at capture
    bool hasTitleBackedCbv                = false;
    // Published pointers borrow the lease's retained views and resources. A
    // re-created lease copies them from the same binding plan as the summary.
    bool requiresRetainingLease           = false;

    // Buffer accesses sorted by (nativeBuffer, bindingToken, byteOffset, relativeSlot).
    std::vector<BufferAccessEntry> bufferEntries;
    // Unresolved buffer candidates in ascending descriptor-slot order.
    std::vector<UnresolvedBufferSrv> unresolvedBufferSrvs;
    // Texture SRV/UAV accesses in ascending slot order (publication order).
    std::vector<TextureAccessEntry> textureEntries;
    // Published UAV parse facts in ascending relativeSlot order.
    std::vector<UavAccessEntry> uavEntries;
    // CpuMirrorRecordStore (recordId, kindAndGen) guards for all ReadSrv mirror records.
    std::vector<BufferSrvRecordGuard> bufferSrvRecordGuards;
    // Deduplicated per-shard VA epochs guarding all PendingRaw slots (buffer, texture, deferred-tex).
    std::vector<PendingVaShardGuard> pendingVaShardGuards;
    [[nodiscard]] bool HasBufferReads() const noexcept { return bufferReadCount != 0u; }
    [[nodiscard]] bool HasUnresolvedBufferSrvs() const noexcept
    {
        return hasUnknownBufferSrvCoverage || !unresolvedBufferSrvs.empty();
    }

    void NoteUnresolvedBufferSrv(UINT slot, UnresolvedBufferSrvReason reason) noexcept
    {
        hasDynamicOrUnresolvedSlot = true;
        if (hasUnknownBufferSrvCoverage) return;
        try {
            unresolvedBufferSrvs.push_back({slot, reason});
        } catch (...) {
            hasUnknownBufferSrvCoverage = true;
            unresolvedBufferSrvs.clear();
        }
    }
};

using TableResourceAccessSummaryPtr = std::shared_ptr<const TableResourceAccessSummary>;

inline uint64_t NextTableResourceAccessSummaryId() noexcept
{
    static std::atomic<uint64_t> s_nextSummaryId{1ull};
    const uint64_t id = s_nextSummaryId.fetch_add(1ull, std::memory_order_relaxed);
    return (id != 0ull) ? id : s_nextSummaryId.fetch_add(1ull, std::memory_order_relaxed);
}

// Compact per-recording / per-submission envelope carried into P03
// QueueSubmissionPacket (extends existing SubmissionUmaPlan rather than
// introducing a second submission plan).
struct SubmissionAccessEnvelope {
    bool     hasCrossQueueHazard   = false; // Only build cross-queue dependency sets when true
    std::vector<ID3D12DescriptorHeap*> touchedMirroredHeaps;

    void Clear() noexcept
    {
        hasCrossQueueHazard = false;
        touchedMirroredHeaps.clear();
    }
};

} // namespace pc_compat::d3d12_internal
