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
    UnboundedSpan     = 1u << 7u, // byteLength == 0 -> view covers full backing span
    ResolvedBacking   = 1u << 8u, // titleBaseAddr / backingBytes / nativeBaseOffset resolved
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
// materialized descriptor table or binding plan. Non-owning resource pointers
// remain alive through the owning DynamicTableLease or by locking
// TableResourceAccessSummary::backingLifetimes.
struct BufferAccessEntry {
    ID3D12Resource* nativeBuffer  = nullptr;
    ID3D12Resource* counterBuffer = nullptr;
    UINT64 bindingToken           = 0ull; // Registry binding token (projected or unprojected)
    UINT64 titleBaseAddr          = 0ull; // Title VA for backing offset 0 (or projected titleVa before resolution)
    UINT64 backingBytes           = 0ull; // Total backing byte size (0 if unresolved)
    UINT64 nativeBaseOffset       = 0ull; // Projected offset inside nativeBuffer
    UINT64 byteOffset             = 0ull; // View start byte offset within backing
    UINT64 byteLength             = 0ull; // View byte span (0 => UnboundedSpan)
    UINT64 recordOrMappingGen     = 0ull; // Record generation or registry buffer epoch at capture
    uint16_t relativeSlot         = 0u;   // Slot index relative to table base
    uint16_t flags                = 0u;   // Bitmask of ResourceAccessFlags
    uint32_t elementStride        = 0u;   // Structured/typed element byte stride (0 if raw/untyped)
};

// Immutable summary produced ONCE when building a DynamicTableLease or
// persistent DescriptorBindingPlan and cached on the lease/plan.
//
// Fail-closed soundness contract:
//   Consumers MUST fall back to exact scan whenever
//   hasDynamicOrUnresolvedSlot == true OR any recorded metadata/registry epoch
//   has advanced past the values captured here.
struct TableResourceAccessSummary {
    uint64_t summaryId                   = 0ull; // Monotonic unique non-zero ID for O(1) per-list dedup
    uint64_t mirrorTopologyVersion       = 0ull; // Snapshot of ReadMirrorMetadataVersion().topology
    uint64_t mirrorRecordsVersion        = 0ull; // Snapshot of ReadMirrorMetadataVersion().records
    uint64_t mirrorHistoryVersion        = 0ull; // Snapshot of ReadMirrorMetadataVersion().history
    uint64_t vaInvalidationEpoch         = 0ull;
    uint64_t recordEvictEpoch            = 0ull;
    uint64_t registryBufferMutationEpoch = 0ull;
    uint32_t coveredSlotCount            = 0u;   // == lease->Count()
    uint16_t bufferReadCount             = 0u;   // Count of ReadSrv entries in bufferEntries
    uint16_t bufferWriteCount            = 0u;   // Count of WriteUav entries in bufferEntries
    bool hasPendingRaw                   = false;
    bool hasDynamicOrUnresolvedSlot      = false; // true => P02 MUST fall back to exact token scan
    bool hasTextureSrvOrUav              = false;
    bool hasTitleBackedCbv               = false;

    // Buffer accesses sorted by (nativeBuffer, bindingToken, byteOffset, relativeSlot).
    std::vector<BufferAccessEntry> bufferEntries;
    // Deduped weak lifetimes (e.g., MirrorViewRecord / NativeView) that keep
    // nativeBuffer / counterBuffer alive without pinning VRAM past eviction.
    std::vector<std::weak_ptr<const void>> backingLifetimes;

    [[nodiscard]] bool HasBufferReads() const noexcept { return bufferReadCount != 0u; }
    [[nodiscard]] bool HasBufferWrites() const noexcept { return bufferWriteCount != 0u; }
    [[nodiscard]] bool IsEmptyOfBufferAccess() const noexcept { return bufferEntries.empty(); }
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
    static constexpr uint8_t kQueueDomainDirect  = 1u << 0u;
    static constexpr uint8_t kQueueDomainCompute = 1u << 1u;
    static constexpr uint8_t kQueueDomainCopy    = 1u << 2u;

    uint64_t recordingGeneration   = 0ull;
    uint8_t  queueDomainMask       = 0u;
    bool     hasCrossQueueHazard   = false; // Only build cross-queue dependency sets when true
    bool     hasDeferredGpuWrites  = false;
    bool     isReplayableRecording = false; // false => transient leases retire immediately on fence
    std::vector<ID3D12DescriptorHeap*> touchedMirroredHeaps;

    void Clear() noexcept
    {
        recordingGeneration = 0ull;
        queueDomainMask = 0u;
        hasCrossQueueHazard = false;
        hasDeferredGpuWrites = false;
        isReplayableRecording = false;
        touchedMirroredHeaps.clear();
    }
};

} // namespace pc_compat::d3d12_internal
