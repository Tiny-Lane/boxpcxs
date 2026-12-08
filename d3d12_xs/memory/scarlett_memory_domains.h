#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d12.h>

#include <cstddef>
#include <cstdint>
#include <optional>

namespace pc_compat {

// Both upload heap types stay in GENERIC_READ, which already permits COPY_SOURCE.
[[nodiscard]] constexpr bool IsUploadHeapType(D3D12_HEAP_TYPE type) noexcept
{
    return type == D3D12_HEAP_TYPE_UPLOAD || type == D3D12_HEAP_TYPE_GPU_UPLOAD;
}

[[nodiscard]] constexpr bool IsFixedStateHeapType(D3D12_HEAP_TYPE type) noexcept
{
    return IsUploadHeapType(type) || type == D3D12_HEAP_TYPE_READBACK;
}

enum class MemoryDomain : uint8_t { GpuPrivate, CpuPrivate, SharedUmaBridge, Count };

enum class MemoryUse : uint8_t {
    RenderTarget, DepthStencil, GpuResource, SrvTexture, BvhOrScratch, ComputeOutput,
    CpuStaging, CpuMetadata, CpuDescriptorShadow, CpuScratch,
    CpuToGpu, GpuToCpu, Bidirectional, UploadRing, ReadbackRing
};

enum class MemoryPool : uint8_t {
    GpuPrivate, CpuPrivate, SharedLocal, SharedTransfer, SrvTexture, Count
};

enum class MemoryPressure : uint8_t { None, Soft, Hard, Emergency };

// Keep host commit for title allocations and already submitted work.
inline constexpr uint64_t kHostCommitReserveBytes = 512ull * 1024ull * 1024ull;
inline constexpr uint64_t kHostCommitGrowthReserveBytes = 2ull * kHostCommitReserveBytes;

// Shared placement thresholds matching Scarlett 64 KiB page and budget defaults.
inline constexpr uint64_t kScarlettInPlaceMinBytes = 64ull * 1024ull;
inline constexpr uint64_t kScarlettInPlaceMaxBytes = 512ull * 1024ull * 1024ull;
inline constexpr uint64_t kScarlettDefaultLargeBufferSpillBytes = 16ull * 1024ull * 1024ull;

// Official GDKX 261000 XMemFlags bit constants (xbox/include/xmem.h).
// Bandwidth flags share bit 7 (0x80), so always compare after masking with
// kXMemFlagBandwidthMask instead of testing individual bits.
inline constexpr uint64_t kXMemFlagCpu = 0x00000001ull;
inline constexpr uint64_t kXMemFlagGraphics = 0x00000003ull;
inline constexpr uint64_t kXMemFlagGraphics32BitAddress = 0x00000007ull;
inline constexpr uint64_t kXMemFlagTool = 0x00000010ull;
inline constexpr uint64_t kXMemFlagMappable = 0x00000020ull;
inline constexpr uint64_t kXMemFlag2MbAlign = 0x00000040ull;
inline constexpr uint64_t kXMemFlagBandwidthMask = 0x00000380ull;
inline constexpr uint64_t kXMemFlagStandardBandwidthRequired = 0x00000080ull;
inline constexpr uint64_t kXMemFlagStandardBandwidthPreferred = 0x00000180ull;
inline constexpr uint64_t kXMemFlagGpuOptimalBandwidthRequired = 0x00000280ull;
inline constexpr uint64_t kXMemFlagGpuOptimalBandwidthPreferred = 0x00000380ull;

// Official GDKX 261000 / WinNT graphics page protection bits
// (winnt.h PAGE_GRAPHICS_* and xbox/include/xmem.h PAGE_GRAPHICS_NOCACHE).
inline constexpr uint32_t kPageGraphicsNoAccess = 0x00000800u;
inline constexpr uint32_t kPageGraphicsReadOnly = 0x00001000u;
inline constexpr uint32_t kPageGraphicsReadWrite = 0x00002000u;
inline constexpr uint32_t kPageGraphicsExecute = 0x00004000u;
inline constexpr uint32_t kPageGraphicsExecuteRead = 0x00008000u;
inline constexpr uint32_t kPageGraphicsExecuteReadWrite = 0x00010000u;
inline constexpr uint32_t kPageGraphicsCoherent = 0x00020000u;
inline constexpr uint32_t kPageGraphicsNoCache = 0x00040000u;

// Matching bitmask constants for XMEM_COMPAT_REGION_METADATA::flags (xmem/xmem_region_metadata.h).
inline constexpr uint32_t kXMemRegionFlagHasWriteWatch = 0x0001u;
inline constexpr uint32_t kXMemRegionFlagAddress32Bit = 0x0002u;
inline constexpr uint32_t kXMemRegionFlagDemandCommit = 0x0004u;
inline constexpr uint32_t kXMemRegionFlagGpuOptimal = 0x0008u;
inline constexpr uint32_t kXMemRegionFlagPendingUnmap = 0x0010u;
inline constexpr uint32_t kXMemRegionFlagCommitted = 0x0020u;

// Official GDKX 261000 XALLOC_MEMTYPE_* values (xbox/include/xmem.h:427-440).
enum class ScarlettXAllocMemoryType : uint8_t {
    HeapCacheable = 0x0,
    GraphicsWriteCombine = 0x1,
    GraphicsWriteCombineGpuReadOnly = 0x2,
    GraphicsCacheable = 0x3,
    GraphicsCacheableNonCoherentGpuReadOnly = 0x4,
    GraphicsCommandBufferWriteCombine = 0x5,
    GraphicsCommandBufferCacheable = 0x6,
    PhysicalCacheable = 0x7,
    PhysicalWriteCombine = 0x8,
    PhysicalUncached = 0x9,
    GraphicsGpuUncached = 0xA,
    GraphicsShaderCacheableNonCoherent = 0xB,
    GraphicsExecutableWriteCombine = 0xC,
    Unknown = 0xFF
};

enum class ScarlettXMemBandwidthHint : uint8_t {
    Unspecified = 0,
    StandardRequired = 1,
    StandardPreferred = 2,
    GpuOptimalRequired = 3,
    GpuOptimalPreferred = 4
};

// Classification of the host backing behind a title virtual address.
enum class ScarlettPhysicalMappingCategory : uint8_t {
    Unknown = 0,
    PrivateCommitted = 1,
    StaticGraphicsSection = 2,
    DynamicPhysicalPool = 3,
    AliasedPhysicalSection = 4,
    ReservedOrUnmapped = 5
};

// Maps XMemCompatMappingCategory (uint8_t from xmem/xmem_region_metadata.h) into
// ScarlettPhysicalMappingCategory without requiring a direct xmem header dependency.
[[nodiscard]] inline constexpr ScarlettPhysicalMappingCategory
ConvertXMemCompatMappingCategory(uint8_t compatCategory) noexcept {
    switch (compatCategory) {
    case 1u: // XMEM_COMPAT_MAPPING_PRIVATE_VIRTUAL
    case 2u: // XMEM_COMPAT_MAPPING_XMEM_ALLOC_HEAP
    case 3u: // XMEM_COMPAT_MAPPING_XMEM_ALLOC_VIRTUAL
        return ScarlettPhysicalMappingCategory::PrivateCommitted;
    case 4u: // XMEM_COMPAT_MAPPING_EXTERNAL_PLACEHOLDER_DIRECT
        return ScarlettPhysicalMappingCategory::StaticGraphicsSection;
    case 5u: // XMEM_COMPAT_MAPPING_MANAGED_POOL_DIRECT
        return ScarlettPhysicalMappingCategory::DynamicPhysicalPool;
    case 6u: // XMEM_COMPAT_MAPPING_MANAGED_POOL_ALIAS
        return ScarlettPhysicalMappingCategory::AliasedPhysicalSection;
    case 7u: // XMEM_COMPAT_MAPPING_PLACEHOLDER_UNMAPPED
    case 8u: // XMEM_COMPAT_MAPPING_PRIVATE_RESERVED
        return ScarlettPhysicalMappingCategory::ReservedOrUnmapped;
    case 0u: // XMEM_COMPAT_MAPPING_UNKNOWN
    default:
        return ScarlettPhysicalMappingCategory::Unknown;
    }
}

// GDKX 261000 XMemVirtualAlloc signature for GPU-owned physical-PFN alias-pool reservations:
// MEM_RESERVE (0x2000) | MEM_64K_PAGES (0x00400000) | MEM_LARGE_PAGES (0x20000000) = 0x20402000,
// XMemFlags = kXMemFlagGraphics (0x03) | kXMemFlagMappable (0x20) = 0x23,
// Protect = PAGE_READWRITE (0x04) | PAGE_WRITECOMBINE (0x0400) | kPageGraphicsReadWrite (0x2000) = 0x2404.
inline constexpr uint32_t kXMemAliasPoolAllocType = 0x20402000u;
inline constexpr uint64_t kXMemAliasPoolFlags = 0x23ull;
inline constexpr uint32_t kXMemAliasPoolProtect = 0x2404u;

[[nodiscard]] inline constexpr bool IsGpuOwnedAliasPoolSignature(
    uint32_t originalAllocType, uint64_t xmemFlags, uint32_t originalProtect) noexcept {
    return originalAllocType == kXMemAliasPoolAllocType &&
           xmemFlags == kXMemAliasPoolFlags &&
           originalProtect == kXMemAliasPoolProtect;
}

// Optional GDKX 261000 XMem region metadata supplied when known.
// Leave default-initialized when metadata is unavailable to preserve legacy behavior.
struct ScarlettXMemRegionMetadata {
    bool hasXMemFlags = false;
    uint64_t xmemFlags = 0ull;
    bool hasPhysicalFlags = false;
    uint64_t physicalFlags = 0ull;
    bool hasOriginalProtect = false;
    uint32_t originalProtect = 0u;
    bool hasOriginalAllocType = false;
    uint32_t originalAllocType = 0u;
    bool hasMemoryType = false;
    ScarlettXAllocMemoryType memoryType = ScarlettXAllocMemoryType::Unknown;
    uint32_t regionFlags = 0u;
    uint64_t regionBase = 0ull;
    uint64_t regionSize = 0ull;
    ScarlettPhysicalMappingCategory mappingCategory = ScarlettPhysicalMappingCategory::Unknown;
    // Only populated by a live full-span query. Compare before publishing an imported heap.
    std::optional<uint64_t> mappingGeneration;

    [[nodiscard]] constexpr bool IsGpuOwnedAliasPoolReservation() const noexcept {
        return hasOriginalAllocType && hasXMemFlags && hasOriginalProtect &&
               IsGpuOwnedAliasPoolSignature(originalAllocType, xmemFlags, originalProtect) &&
               regionBase != 0ull && regionSize != 0ull;
    }
};

struct ScarlettXMemReservationInfo {
    uint64_t regionBase = 0ull;
    uint64_t regionSize = 0ull;
    uint32_t originalAllocType = 0u;
    uint64_t xmemFlags = 0ull;
    uint32_t originalProtect = 0u;
    ScarlettPhysicalMappingCategory mappingCategory = ScarlettPhysicalMappingCategory::Unknown;
    bool isGpuOwnedAliasPool = false;
};

// Snapshot the metadata for the entire candidate span, not just its first page.
[[nodiscard]] ScarlettXMemRegionMetadata QueryScarlettXMemRegionMetadata(UINT64 address, UINT64 bytes) noexcept;

// Lightweight single-address XMem reservation metadata query (works for unmapped
// placeholders and spans without a known texture byte layout).
[[nodiscard]] bool QueryScarlettXMemReservationInfo(
    UINT64 address, ScarlettXMemReservationInfo& outInfo) noexcept;

struct ScarlettXMemSemantics {
    ScarlettXMemBandwidthHint bandwidthHint = ScarlettXMemBandwidthHint::Unspecified;
    bool isGpuOptimalBandwidth = false;
    bool isStandardBandwidth = false;
    bool isGraphics32BitAddress = false;
    bool isMappable = false;
    bool gpuReadOnlyKnown = false;
    bool gpuWriteAllowedKnown = false;
    bool gpuNoAccessKnown = false;
    bool cpuWriteCombine = false;
    bool cpuUncached = false;
    bool cpuCacheable = false;
    bool cpuReadOnly = false;
    bool gpuCoherentOrUncached = false;
    bool isGpuOwnedAliasPool = false;
    ScarlettPhysicalMappingCategory mappingCategory = ScarlettPhysicalMappingCategory::Unknown;
    bool inPlaceMappingEligible = false;
    bool inPlaceMappingForbidden = false;
    bool hasPendingUnmap = false;
    bool isDemandCommit = false;
    bool isCommittedKnown = false;
};

[[nodiscard]] ScarlettXMemSemantics DecodeScarlettXMemSemantics(
    const ScarlettXMemRegionMetadata& metadata) noexcept;

enum class ScarlettBackingStrategy : uint8_t {
    DefaultL1 = 0,
    DiscreteGpuUploadBar = 1,
    InPlaceZeroCopyL0 = 2,
    UmaWriteBackL0 = 3,
    UmaWriteCombineL0 = 4,
    SharedNonLocalL0 = 5,
    SystemUploadHeap = 6,
    SystemReadbackHeap = 7,
    CpuPrivateOnly = 8
};

enum class ScarlettInPlaceBackingKind : uint8_t {
    None = 0,
    PrivateAddress = 1,
    StaticGraphicsSection = 2
};

struct MemoryArchitecture {
    bool uma = false;
    bool cacheCoherentUma = false;
    uint32_t nodeIndex = 0;
    bool gpuUploadHeapSupported = false;
};

MemoryArchitecture QueryMemoryArchitecture(ID3D12Device* device, uint32_t nodeIndex = 0) noexcept;

struct ScarlettResourcePlacementRequest {
    D3D12_RESOURCE_DIMENSION dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
    uint64_t byteSize = 0;
    bool hasTitleAddress = false;
    bool cpuWriteFrequent = false;
    bool cpuReadback = false;
    bool gpuWrite = false;
    bool localVramUnderPressure = false;
    // Optional hard override (0 = dynamic from availableLocalUploadHeadroomBytes, or
    // kDirectGpuUploadMaxBytes fallback when no live headroom sample is supplied).
    uint64_t maxDirectGpuUploadBytes = 0;
    // Remaining local VRAM upload headroom (after safety reserve) from DXGI / ScarlettVramBudget.
    std::optional<uint64_t> availableLocalUploadHeadroomBytes;
    // Optional title-requested heap properties (e.g., CreateCommittedResource).
    std::optional<D3D12_HEAP_PROPERTIES> requestedHeapProperties;
    // Hint that the resource is a long-lived pool or streaming buffer.
    bool isLongLivedPool = false;
    // True when non-local (L0) system memory is under DXGI budget pressure.
    bool nonLocalUnderPressure = false;
    // True when local VRAM budget cannot fit this allocation even after target reclaim.
    bool localVramBudgetExhausted = false;
    // True for buffer upload-path selection (returns an upload-capable strategy rather than DEFAULT).
    bool uploadPathOnly = false;
    // Optional dynamic large-buffer spill threshold from live budget (0 = kScarlettDefaultLargeBufferSpillBytes).
    uint64_t largeBufferSpillBytes = 0;
    // Optional GDKX 261000 XMem flags, protection, memory type, and physical mapping category.
    ScarlettXMemRegionMetadata xmem{};
};

struct ScarlettPlacementEnvironment {
    MemoryArchitecture architecture{};
    bool gpuUploadPolicyEnabled = false;
    bool inPlacePolicyEnabled = false;
    bool inPlaceForceOn = false;
    bool inPlaceAddressSupported = false;
    bool inPlaceFileMappingSupported = false;
    bool inPlaceAddressWriteCombined = false;
    bool inPlaceFileMappingWriteCombined = false;
    // Hardware capability for L0 placed-buffer UAVs (aggregate and per-API path).
    bool inPlaceUavSupported = false;
    bool inPlaceAddressUavSupported = false;
    bool inPlaceFileMappingUavSupported = false;
    // Explicit caller/policy opt-in required before routing UAV/PAGE_GRAPHICS_READWRITE into L0 in-place.
    bool inPlaceUavOptIn = false;
    bool staticGraphicsInPlaceEnabled = false;
    bool hasLiveBudget = false;
    uint64_t maxSingleDirectUploadBytes = 0;
    uint64_t recommendedStagingCapBytes = 0;
};

struct MemoryPlacement {
    MemoryDomain domain = MemoryDomain::GpuPrivate;
    MemoryPool primaryPool = MemoryPool::GpuPrivate;
    std::optional<D3D12_HEAP_PROPERTIES> primary;
    std::optional<D3D12_HEAP_PROPERTIES> upload;
    std::optional<D3D12_HEAP_PROPERTIES> readback;
    bool trackCpuDirtyPages = false;
    bool deferGpuLanding = false;
};

struct ScarlettPlacementDecision {
    MemoryPlacement placement{};
    MemoryUse use = MemoryUse::GpuResource;
    ScarlettBackingStrategy strategy = ScarlettBackingStrategy::DefaultL1;
    ScarlettInPlaceBackingKind inPlaceKind = ScarlettInPlaceBackingKind::None;
    D3D12_RESOURCE_STATES initialState = D3D12_RESOURCE_STATE_COMMON;
    ScarlettXMemSemantics xmemSemantics{};
    bool isDefaultHeap = true;
    bool preferL1ForGpuOptimalBandwidth = false;
    // False only when GDKX metadata or upload/readback/DS semantics explicitly forbid
    // synthesizing ALLOW_UNORDERED_ACCESS without a title UAV flag.
    bool allowSyntheticUavFlag = true;
    bool allowCpuReadback = true;
    bool requiresStagingCopy = false;
    bool shouldReclaimL1 = false;
    uint64_t recommendedStagingCapBytes = 0;
};

[[nodiscard]] bool IsLazyGpuLandingEnabled() noexcept;

[[nodiscard]] bool IsScarlettResourceGpuWriteDomain(const ScarlettResourcePlacementRequest& request) noexcept;

[[nodiscard]] ScarlettPlacementDecision DecideScarlettResourcePlacement(
    const ScarlettResourcePlacementRequest& request,
    const ScarlettPlacementEnvironment& env) noexcept;

// Title streaming page classification resolved via registered title hooks:
// bit 62 = CPU mapped (Pool A), bit 63 = GPU mapped (Pool B), 64 KiB per page.
enum class StreamingPageKind : uint8_t {
    Unknown = 0,
    Unmapped = 1,        // bit 62 = 0, bit 63 = 0
    CpuOnly = 2,         // bit 62 = 1, bit 63 = 0
    GpuOnly = 3,         // bit 62 = 0, bit 63 = 1
    DualMappedKind0 = 4, // bit 62 = 1, bit 63 = 1
};

struct StreamingPageQueryResult {
    StreamingPageKind kind = StreamingPageKind::Unknown;
    uint64_t rawEntry = 0ull;
    uint32_t pageIndex = 0u;
    uint32_t pfnSlot = 0x1FFFFFu;
    bool inPoolA = false;
    bool inPoolB = false;
};

// Lock-free fast check whether [va, va + bytes) overlaps Pool A or Pool B placeholder pools.
[[nodiscard]] bool IsAddressInStreamingPagePool(uint64_t va, uint64_t bytes = 1ull) noexcept;

// Resolves 64 KiB aligned Pool A and Pool B peer page addresses for a VA inside either pool.
// Returns false if va is outside Pool A / Pool B.
[[nodiscard]] bool ResolveStreamingPoolPeerPages(
    uint64_t titleOrCpuVa,
    uint64_t& outPoolAPage,
    uint64_t& outPoolBPage) noexcept;

// Canonicalizes a VA into a 64 KiB page key (mapping Pool B addresses to their Pool A peer
// when Pool A is known, otherwise aligning va down to 64 KiB).
[[nodiscard]] uint64_t CanonicalizeStreamingPageAddress(uint64_t titleOrCpuVa) noexcept;

// SEH-guarded, bounds-checked read-only query of the title streaming page table.
// Title-specific globals are resolved via the registered title adapter, not
// the host executable's base. Returns Unknown outside the title/pool context.
[[nodiscard]] StreamingPageQueryResult QueryStreamingPageInfo(uint64_t titleOrCpuVa) noexcept;

} // namespace pc_compat
