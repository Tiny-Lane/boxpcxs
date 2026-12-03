#include "scarlett_memory_domains.h"
#include "scarlett_mapped_identity.h"

#include "../../page_audit_ring.h"
#include "../../common/title_hooks_abi.h"
#include "../../xmem/xmem_region_metadata.h"

#include <algorithm>
#include <atomic>
#include <limits>

namespace pc_compat {
namespace {

constexpr uint64_t kUnbounded = (std::numeric_limits<uint64_t>::max)();
constexpr uint64_t kDirectGpuUploadMaxBytes = 4ull * 1024ull * 1024ull;
constexpr uint64_t kDirectGpuUploadHeadroomPercent = 25ull;

#ifdef PAGE_GRAPHICS_NOACCESS
static_assert(kPageGraphicsNoAccess == PAGE_GRAPHICS_NOACCESS,
              "kPageGraphicsNoAccess must match WinNT PAGE_GRAPHICS_NOACCESS");
#endif
#ifdef PAGE_GRAPHICS_READONLY
static_assert(kPageGraphicsReadOnly == PAGE_GRAPHICS_READONLY,
              "kPageGraphicsReadOnly must match WinNT PAGE_GRAPHICS_READONLY");
#endif
#ifdef PAGE_GRAPHICS_READWRITE
static_assert(kPageGraphicsReadWrite == PAGE_GRAPHICS_READWRITE,
              "kPageGraphicsReadWrite must match WinNT PAGE_GRAPHICS_READWRITE");
#endif
#ifdef PAGE_GRAPHICS_EXECUTE
static_assert(kPageGraphicsExecute == PAGE_GRAPHICS_EXECUTE,
              "kPageGraphicsExecute must match WinNT PAGE_GRAPHICS_EXECUTE");
#endif
#ifdef PAGE_GRAPHICS_EXECUTE_READ
static_assert(kPageGraphicsExecuteRead == PAGE_GRAPHICS_EXECUTE_READ,
              "kPageGraphicsExecuteRead must match WinNT PAGE_GRAPHICS_EXECUTE_READ");
#endif
#ifdef PAGE_GRAPHICS_EXECUTE_READWRITE
static_assert(kPageGraphicsExecuteReadWrite == PAGE_GRAPHICS_EXECUTE_READWRITE,
              "kPageGraphicsExecuteReadWrite must match WinNT PAGE_GRAPHICS_EXECUTE_READWRITE");
#endif
#ifdef PAGE_GRAPHICS_COHERENT
static_assert(kPageGraphicsCoherent == PAGE_GRAPHICS_COHERENT,
              "kPageGraphicsCoherent must match WinNT PAGE_GRAPHICS_COHERENT");
#endif
#ifdef PAGE_GRAPHICS_NOCACHE
static_assert(kPageGraphicsNoCache == PAGE_GRAPHICS_NOCACHE,
              "kPageGraphicsNoCache must match WinNT PAGE_GRAPHICS_NOCACHE");
#endif
static_assert(kXMemRegionFlagHasWriteWatch == XMEM_COMPAT_REGION_FLAG_HAS_WRITE_WATCH,
              "kXMemRegionFlagHasWriteWatch must match xmem_region_metadata.h");
static_assert(kXMemRegionFlagAddress32Bit == XMEM_COMPAT_REGION_FLAG_ADDRESS_32BIT,
              "kXMemRegionFlagAddress32Bit must match xmem_region_metadata.h");
static_assert(kXMemRegionFlagDemandCommit == XMEM_COMPAT_REGION_FLAG_DEMAND_COMMIT,
              "kXMemRegionFlagDemandCommit must match xmem_region_metadata.h");
static_assert(kXMemRegionFlagGpuOptimal == XMEM_COMPAT_REGION_FLAG_GPU_OPTIMAL,
              "kXMemRegionFlagGpuOptimal must match xmem_region_metadata.h");
static_assert(kXMemRegionFlagPendingUnmap == XMEM_COMPAT_REGION_FLAG_PENDING_UNMAP,
              "kXMemRegionFlagPendingUnmap must match xmem_region_metadata.h");
static_assert(kXMemRegionFlagCommitted == XMEM_COMPAT_REGION_FLAG_COMMITTED,
              "kXMemRegionFlagCommitted must match xmem_region_metadata.h");
static_assert(ConvertXMemCompatMappingCategory(XMEM_COMPAT_MAPPING_UNKNOWN) ==
                  ScarlettPhysicalMappingCategory::Unknown);
static_assert(ConvertXMemCompatMappingCategory(XMEM_COMPAT_MAPPING_PRIVATE_VIRTUAL) ==
                  ScarlettPhysicalMappingCategory::PrivateCommitted);
static_assert(ConvertXMemCompatMappingCategory(XMEM_COMPAT_MAPPING_XMEM_ALLOC_HEAP) ==
                  ScarlettPhysicalMappingCategory::PrivateCommitted);
static_assert(ConvertXMemCompatMappingCategory(XMEM_COMPAT_MAPPING_XMEM_ALLOC_VIRTUAL) ==
                  ScarlettPhysicalMappingCategory::PrivateCommitted);
static_assert(ConvertXMemCompatMappingCategory(XMEM_COMPAT_MAPPING_EXTERNAL_PLACEHOLDER_DIRECT) ==
                  ScarlettPhysicalMappingCategory::StaticGraphicsSection);
static_assert(ConvertXMemCompatMappingCategory(XMEM_COMPAT_MAPPING_MANAGED_POOL_DIRECT) ==
                  ScarlettPhysicalMappingCategory::DynamicPhysicalPool);
static_assert(ConvertXMemCompatMappingCategory(XMEM_COMPAT_MAPPING_MANAGED_POOL_ALIAS) ==
                  ScarlettPhysicalMappingCategory::AliasedPhysicalSection);
static_assert(ConvertXMemCompatMappingCategory(XMEM_COMPAT_MAPPING_PLACEHOLDER_UNMAPPED) ==
                  ScarlettPhysicalMappingCategory::ReservedOrUnmapped);
static_assert(ConvertXMemCompatMappingCategory(XMEM_COMPAT_MAPPING_PRIVATE_RESERVED) ==
                  ScarlettPhysicalMappingCategory::ReservedOrUnmapped);

constexpr uint32_t kAllPageGraphicsBits =
    kPageGraphicsNoAccess |
    kPageGraphicsReadOnly |
    kPageGraphicsReadWrite |
    kPageGraphicsExecute |
    kPageGraphicsExecuteRead |
    kPageGraphicsExecuteReadWrite |
    kPageGraphicsCoherent |
    kPageGraphicsNoCache;

ScarlettXMemBandwidthHint DecodeBandwidthHintFromFlags(uint64_t flags) noexcept {
    switch (flags & kXMemFlagBandwidthMask) {
    case kXMemFlagStandardBandwidthRequired:
        return ScarlettXMemBandwidthHint::StandardRequired;
    case kXMemFlagStandardBandwidthPreferred:
        return ScarlettXMemBandwidthHint::StandardPreferred;
    case kXMemFlagGpuOptimalBandwidthRequired:
        return ScarlettXMemBandwidthHint::GpuOptimalRequired;
    case kXMemFlagGpuOptimalBandwidthPreferred:
        return ScarlettXMemBandwidthHint::GpuOptimalPreferred;
    default:
        return ScarlettXMemBandwidthHint::Unspecified;
    }
}

constexpr uint64_t Percent(uint64_t bytes, uint64_t percent) noexcept {
    return (bytes / 100) * percent + (bytes % 100) * percent / 100;
}

D3D12_HEAP_PROPERTIES Heap(D3D12_HEAP_TYPE type, uint32_t nodeIndex) noexcept {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    heap.CreationNodeMask = nodeIndex < 32 ? 1u << nodeIndex : 0u;
    heap.VisibleNodeMask = heap.CreationNodeMask;
    return heap;
}

D3D12_HEAP_PROPERTIES CustomHeap(D3D12_CPU_PAGE_PROPERTY cpuPageProperty,
                                 D3D12_MEMORY_POOL memoryPool,
                                 uint32_t nodeIndex) noexcept {
    D3D12_HEAP_PROPERTIES heap = Heap(D3D12_HEAP_TYPE_CUSTOM, nodeIndex);
    heap.CPUPageProperty = cpuPageProperty;
    heap.MemoryPoolPreference = memoryPool;
    return heap;
}

void InterpretRequestedHeapProperties(const ScarlettResourcePlacementRequest& request,
                                      bool& outRequestedUpload,
                                      bool& outRequestedReadback) noexcept {
    outRequestedUpload = false;
    outRequestedReadback = false;
    if (!request.requestedHeapProperties.has_value() ||
        request.dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        request.flags != D3D12_RESOURCE_FLAG_NONE) {
        return;
    }
    const auto& hp = *request.requestedHeapProperties;
    switch (hp.Type) {
    case D3D12_HEAP_TYPE_UPLOAD:
        outRequestedUpload = true;
        break;
    case D3D12_HEAP_TYPE_READBACK:
        outRequestedReadback = true;
        break;
    case D3D12_HEAP_TYPE_CUSTOM:
        if (hp.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE) {
            outRequestedUpload = true;
        }
        break;
    case D3D12_HEAP_TYPE_DEFAULT:
    default:
        break;
    }
}

MemoryUse ClassifyScarlettResourceUseEffective(const ScarlettResourcePlacementRequest& request,
                                               bool effectiveCpuWriteFrequent,
                                               bool effectiveCpuReadback) noexcept {
    if ((request.flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) {
        return MemoryUse::DepthStencil;
    }
    if ((request.flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0) {
        return MemoryUse::RenderTarget;
    }
    const bool gpuWritten =
        request.gpuWrite || ((request.flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0);
    if (request.dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        return gpuWritten ? MemoryUse::ComputeOutput : MemoryUse::SrvTexture;
    }
    if (effectiveCpuReadback) {
        return effectiveCpuWriteFrequent ? MemoryUse::Bidirectional : MemoryUse::GpuToCpu;
    }
    if (gpuWritten) {
        return MemoryUse::ComputeOutput;
    }
    if (effectiveCpuWriteFrequent) {
        return MemoryUse::CpuToGpu;
    }
    return MemoryUse::GpuResource;
}

bool ShouldDeferScarlettResourceLanding(const ScarlettResourcePlacementRequest& request) noexcept {
    if (!IsLazyGpuLandingEnabled() || !request.hasTitleAddress) {
        return false;
    }
    if (request.cpuReadback || request.gpuWrite) {
        return false;
    }
    constexpr D3D12_RESOURCE_FLAGS kGpuWriteFlags =
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return (request.flags & kGpuWriteFlags) == 0;
}

uint64_t ComputeDynamicDirectGpuUploadLimit(uint64_t availableLocalUploadHeadroomBytes) noexcept {
    if (availableLocalUploadHeadroomBytes == 0) {
        return 0;
    }
    return Percent(availableLocalUploadHeadroomBytes, kDirectGpuUploadHeadroomPercent);
}

bool TrySelectInPlaceZeroCopy(const ScarlettResourcePlacementRequest& request,
                              const ScarlettPlacementEnvironment& env,
                              const ScarlettXMemSemantics& xmemSem,
                              bool effectiveGpuWrite,
                              bool effectiveCpuReadback,
                              bool preferL1ForGpuOptimalBandwidth,
                              bool allowSyntheticUavFlag,
                              ScarlettInPlaceBackingKind& outKind,
                              bool& outIsWriteCombined) noexcept {
    outKind = ScarlettInPlaceBackingKind::None;
    outIsWriteCombined = false;
    if (!env.inPlacePolicyEnabled || !request.hasTitleAddress ||
        request.dimension != D3D12_RESOURCE_DIMENSION_BUFFER || effectiveGpuWrite) {
        return false;
    }
    if (request.byteSize < kScarlettInPlaceMinBytes ||
        request.byteSize > kScarlettInPlaceMaxBytes) {
        return false;
    }
    if (xmemSem.gpuNoAccessKnown || xmemSem.inPlaceMappingForbidden || xmemSem.hasPendingUnmap ||
        (xmemSem.isDemandCommit && !xmemSem.isCommittedKnown)) {
        return false;
    }
    // Discrete-GPU GPU-optimal-bandwidth allocations stay in L1/DEFAULT unless
    // local VRAM is exhausted and non-local memory has room.
    if (preferL1ForGpuOptimalBandwidth &&
        !(request.localVramBudgetExhausted && !request.nonLocalUnderPressure)) {
        return false;
    }

    ScarlettInPlaceBackingKind candidateKind = ScarlettInPlaceBackingKind::None;
    bool candidateWriteCombined = env.inPlaceAddressWriteCombined;
    switch (xmemSem.mappingCategory) {
    case ScarlettPhysicalMappingCategory::StaticGraphicsSection:
        if (!env.staticGraphicsInPlaceEnabled ||
            !(env.inPlaceFileMappingSupported || env.inPlaceAddressSupported || env.inPlaceForceOn)) {
            return false;
        }
        candidateKind = ScarlettInPlaceBackingKind::StaticGraphicsSection;
        candidateWriteCombined = env.inPlaceFileMappingSupported
            ? env.inPlaceFileMappingWriteCombined
            : env.inPlaceAddressWriteCombined;
        break;
    case ScarlettPhysicalMappingCategory::PrivateCommitted:
        if (!(env.inPlaceAddressSupported || env.inPlaceForceOn)) {
            return false;
        }
        candidateKind = ScarlettInPlaceBackingKind::PrivateAddress;
        candidateWriteCombined = env.inPlaceAddressWriteCombined;
        break;
    case ScarlettPhysicalMappingCategory::Unknown:
        if (env.inPlaceAddressSupported || env.inPlaceForceOn) {
            candidateKind = ScarlettInPlaceBackingKind::PrivateAddress;
            candidateWriteCombined = env.inPlaceAddressWriteCombined;
        } else if (env.staticGraphicsInPlaceEnabled && env.inPlaceFileMappingSupported) {
            candidateKind = ScarlettInPlaceBackingKind::StaticGraphicsSection;
            candidateWriteCombined = env.inPlaceFileMappingWriteCombined;
        } else {
            return false;
        }
        break;
    case ScarlettPhysicalMappingCategory::DynamicPhysicalPool:
    case ScarlettPhysicalMappingCategory::AliasedPhysicalSection:
    case ScarlettPhysicalMappingCategory::ReservedOrUnmapped:
    default:
        return false;
    }

    // Safe boundary for PAGE_GRAPHICS_READWRITE and synthetic-UAV buffers:
    // require BOTH hardware L0 UAV support on the selected path AND explicit
    // caller/policy opt-in before placing GPU-writable candidates in L0 in-place.
    if (allowSyntheticUavFlag || xmemSem.gpuWriteAllowedKnown) {
        const bool hasPerPathUavInfo =
            env.inPlaceAddressUavSupported || env.inPlaceFileMappingUavSupported;
        bool pathUavSupported = false;
        if (candidateKind == ScarlettInPlaceBackingKind::StaticGraphicsSection &&
            env.inPlaceFileMappingSupported) {
            pathUavSupported = hasPerPathUavInfo
                ? env.inPlaceFileMappingUavSupported
                : env.inPlaceUavSupported;
        } else {
            pathUavSupported = hasPerPathUavInfo
                ? env.inPlaceAddressUavSupported
                : env.inPlaceUavSupported;
        }
        if (!(env.inPlaceUavOptIn && pathUavSupported)) {
            return false;
        }
    }

    if (effectiveCpuReadback && candidateWriteCombined) {
        return false;
    }

    const uint64_t spillThreshold = (request.largeBufferSpillBytes > 0ull)
        ? request.largeBufferSpillBytes
        : kScarlettDefaultLargeBufferSpillBytes;
    const bool baseBenefits =
        request.isLongLivedPool ||
        request.byteSize >= spillThreshold ||
        request.localVramUnderPressure ||
        request.nonLocalUnderPressure;
    const bool xmemBenefits =
        !preferL1ForGpuOptimalBandwidth &&
        xmemSem.gpuReadOnlyKnown &&
        (xmemSem.isStandardBandwidth ||
         xmemSem.mappingCategory == ScarlettPhysicalMappingCategory::StaticGraphicsSection);
    if (!baseBenefits && !xmemBenefits) {
        return false;
    }

    outKind = candidateKind;
    outIsWriteCombined = candidateWriteCombined;
    return true;
}

bool CanUseDirectGpuUploadHeap(const ScarlettResourcePlacementRequest& request,
                               const ScarlettPlacementEnvironment& env,
                               bool effectiveGpuWrite,
                               bool effectiveCpuReadback,
                               bool effectiveCpuWriteFrequent) noexcept {
    if (env.architecture.uma || !env.architecture.gpuUploadHeapSupported ||
        !env.gpuUploadPolicyEnabled) {
        return false;
    }
    if (request.dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        return false;
    }
    if (effectiveGpuWrite || effectiveCpuReadback || request.byteSize == 0ull) {
        return false;
    }
    if (request.uploadPathOnly) {
        if (!env.hasLiveBudget) {
            return true;
        }
        if (request.localVramUnderPressure || !request.availableLocalUploadHeadroomBytes.has_value()) {
            return false;
        }
        const uint64_t headroom = *request.availableLocalUploadHeadroomBytes;
        const uint64_t maxSingle = env.maxSingleDirectUploadBytes;
        return request.byteSize <= headroom && request.byteSize <= maxSingle;
    }
    if (!effectiveCpuWriteFrequent || request.hasTitleAddress || request.localVramUnderPressure) {
        return false;
    }
    uint64_t limit = 0;
    if (request.availableLocalUploadHeadroomBytes.has_value()) {
        const uint64_t headroom = *request.availableLocalUploadHeadroomBytes;
        limit = ComputeDynamicDirectGpuUploadLimit(headroom);
        if (limit == 0 || request.byteSize > headroom) {
            return false;
        }
        if (env.maxSingleDirectUploadBytes != 0ull) {
            limit = (std::min)(limit, env.maxSingleDirectUploadBytes);
        }
        if (request.maxDirectGpuUploadBytes != 0) {
            limit = (std::min)(limit, request.maxDirectGpuUploadBytes);
        }
    } else {
        limit = request.maxDirectGpuUploadBytes ? request.maxDirectGpuUploadBytes
                                                : kDirectGpuUploadMaxBytes;
    }
    return request.byteSize <= limit;
}

} // namespace

ScarlettXMemRegionMetadata QueryScarlettXMemRegionMetadata(UINT64 address, UINT64 bytes) noexcept
{
    ScarlettXMemRegionMetadata rejected{};
    rejected.mappingCategory = ScarlettPhysicalMappingCategory::ReservedOrUnmapped;
    if (!address || !bytes || bytes > UINT64_MAX - address) return rejected;
    const auto module = GetModuleHandleW(L"xmem.dll");
    const auto query = module ? reinterpret_cast<PfnXMemCompatQueryRegionMetadata>(
        GetProcAddress(module, "XMemCompatQueryRegionMetadata")) : nullptr;
    if (!query) return {};
    const auto api = mapped_identity::Resolve();
    if (!api.mappingGen) return rejected;
    const UINT64 generation = api.mappingGen();
    XMEM_COMPAT_REGION_METADATA first{};
    if (!query(address, &first)) {
        // Untracked Win32 private allocations still have a separate full-span
        // committed/private validation at the import site.
        if (api.mappingGen() != generation) return rejected;
        ScarlettXMemRegionMetadata unknown{};
        unknown.mappingGeneration = generation;
        return unknown;
    }
    const auto category = ConvertXMemCompatMappingCategory(first.mappingCategory);
    // Placement hints and import eligibility are separate contracts. Direct
    // managed physical mappings have authoritative flags/protection even though
    // they cannot be imported as a long-lived static heap.
    const bool mappedSection =
        category == ScarlettPhysicalMappingCategory::StaticGraphicsSection ||
        category == ScarlettPhysicalMappingCategory::DynamicPhysicalPool;
    if (category != ScarlettPhysicalMappingCategory::PrivateCommitted && !mappedSection) {
        rejected.mappingCategory = category;
        return rejected;
    }
    if (first.mappingCategory == XMEM_COMPAT_MAPPING_XMEM_ALLOC_HEAP) return rejected;
    const UINT64 end = address + bytes;
    // For private allocations require one complete allocation. For static
    // mapped views, OpenStaticGraphicsView additionally validates every
    // physical span and acquires its independent lease under the XMem lock.
    if (category == ScarlettPhysicalMappingCategory::PrivateCommitted &&
        (address < first.regionBase || address - first.regionBase >= first.regionSize ||
         bytes > first.regionSize - (address - first.regionBase))) return rejected;
    for (UINT64 cursor = address; cursor < end;) {
        XMEM_COMPAT_REGION_METADATA current{};
        if (!query(cursor, &current) ||
            current.mappingCategory != first.mappingCategory ||
            current.memoryType != first.memoryType ||
            current.originalProtect != first.originalProtect ||
            current.originalAllocType != first.originalAllocType ||
            current.xmemFlags != first.xmemFlags ||
            current.physicalFlags != first.physicalFlags ||
            current.flags != first.flags ||
            !(current.flags & XMEM_COMPAT_REGION_FLAG_COMMITTED) ||
            (current.flags & XMEM_COMPAT_REGION_FLAG_PENDING_UNMAP) ||
            (category == ScarlettPhysicalMappingCategory::PrivateCommitted &&
             current.regionBase != first.regionBase)) return rejected;
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<const void*>(cursor), &mbi, sizeof(mbi)) ||
            mbi.State != MEM_COMMIT ||
            (category == ScarlettPhysicalMappingCategory::PrivateCommitted && mbi.Type != MEM_PRIVATE) ||
            (mappedSection && mbi.Type != MEM_MAPPED))
            return rejected;
        const UINT64 base = reinterpret_cast<UINT64>(mbi.BaseAddress);
        if (base > cursor || mbi.RegionSize > UINT64_MAX - base ||
            base + mbi.RegionSize <= cursor) return rejected;
        // VirtualQuery may describe a larger host span than the XMem metadata.
        // Never advance across a metadata boundary without querying the next region.
        if (current.regionBase > cursor ||
            cursor - current.regionBase >= current.regionSize ||
            current.regionSize > UINT64_MAX - current.regionBase) return rejected;
        UINT64 next = (std::min)((std::min)(end, base + mbi.RegionSize),
                                  current.regionBase + current.regionSize);
        if (mappedSection) {
            // Physical allocation flags, demand commitment and pending unmap
            // can change inside a placeholder reservation or OS region.
            constexpr UINT64 pageBytes = 64ull * 1024ull;
            const UINT64 pageRemaining = pageBytes - (cursor & (pageBytes - 1ull));
            next = (std::min)(next, cursor + (std::min)(end - cursor, pageRemaining));
            // OS commitment alone is not a live XMem allocation: a freed PFN
            // can retain its mapped view until the next unmap. Use the same
            // canonical physical range validation as GPU writeback and Arena.
            UINT64 identity = 0;
            if (!api.query || api.query(cursor, cursor, static_cast<SIZE_T>(next - cursor), &identity) != 1 ||
                identity == 0) return rejected;
        }
        cursor = next;
    }
    if (api.mappingGen() != generation) return rejected;
    ScarlettXMemRegionMetadata result{};
    result.hasXMemFlags = first.xmemFlags != 0;
    result.xmemFlags = first.xmemFlags;
    result.hasPhysicalFlags = first.physicalFlags != 0;
    result.physicalFlags = first.physicalFlags;
    result.hasOriginalProtect = first.originalProtect != 0;
    result.originalProtect = first.originalProtect;
    result.hasMemoryType = first.memoryType != XMEM_COMPAT_MEMORY_TYPE_NONE;
    result.memoryType = static_cast<ScarlettXAllocMemoryType>(first.memoryType);
    result.regionFlags = first.flags;
    result.mappingCategory = category;
    result.mappingGeneration = generation;
    return result;
}

ScarlettXMemSemantics DecodeScarlettXMemSemantics(
    const ScarlettXMemRegionMetadata& metadata) noexcept {
    ScarlettXMemSemantics sem{};
    sem.mappingCategory = metadata.mappingCategory;
    sem.hasPendingUnmap = (metadata.regionFlags & kXMemRegionFlagPendingUnmap) != 0u;
    sem.isDemandCommit = (metadata.regionFlags & kXMemRegionFlagDemandCommit) != 0u;
    sem.isCommittedKnown = (metadata.regionFlags & kXMemRegionFlagCommitted) != 0u;
    sem.inPlaceMappingEligible =
        metadata.mappingCategory == ScarlettPhysicalMappingCategory::PrivateCommitted ||
        metadata.mappingCategory == ScarlettPhysicalMappingCategory::StaticGraphicsSection;
    sem.inPlaceMappingForbidden =
        metadata.mappingCategory == ScarlettPhysicalMappingCategory::DynamicPhysicalPool ||
        metadata.mappingCategory == ScarlettPhysicalMappingCategory::AliasedPhysicalSection ||
        metadata.mappingCategory == ScarlettPhysicalMappingCategory::ReservedOrUnmapped;
    if (sem.hasPendingUnmap || (sem.isDemandCommit && !sem.isCommittedKnown)) {
        sem.inPlaceMappingEligible = false;
        sem.inPlaceMappingForbidden = true;
    }

    const bool hasVirtFlags = metadata.hasXMemFlags || metadata.xmemFlags != 0ull;
    const bool hasPhysFlags = metadata.hasPhysicalFlags || metadata.physicalFlags != 0ull;
    if (hasVirtFlags || hasPhysFlags ||
        (metadata.regionFlags & (kXMemRegionFlagGpuOptimal | kXMemRegionFlagAddress32Bit)) != 0u) {
        const ScarlettXMemBandwidthHint virtBw =
            hasVirtFlags ? DecodeBandwidthHintFromFlags(metadata.xmemFlags)
                         : ScarlettXMemBandwidthHint::Unspecified;
        const ScarlettXMemBandwidthHint physBw =
            hasPhysFlags ? DecodeBandwidthHintFromFlags(metadata.physicalFlags)
                         : ScarlettXMemBandwidthHint::Unspecified;
        if (virtBw == ScarlettXMemBandwidthHint::GpuOptimalRequired ||
            physBw == ScarlettXMemBandwidthHint::GpuOptimalRequired) {
            sem.bandwidthHint = ScarlettXMemBandwidthHint::GpuOptimalRequired;
            sem.isGpuOptimalBandwidth = true;
        } else if (virtBw == ScarlettXMemBandwidthHint::GpuOptimalPreferred ||
                   physBw == ScarlettXMemBandwidthHint::GpuOptimalPreferred) {
            sem.bandwidthHint = ScarlettXMemBandwidthHint::GpuOptimalPreferred;
            sem.isGpuOptimalBandwidth = true;
        } else if ((metadata.regionFlags & kXMemRegionFlagGpuOptimal) != 0u) {
            sem.bandwidthHint = ScarlettXMemBandwidthHint::GpuOptimalPreferred;
            sem.isGpuOptimalBandwidth = true;
        } else if (virtBw != ScarlettXMemBandwidthHint::Unspecified) {
            sem.bandwidthHint = virtBw;
            sem.isStandardBandwidth = true;
        } else if (physBw != ScarlettXMemBandwidthHint::Unspecified) {
            sem.bandwidthHint = physBw;
            sem.isStandardBandwidth = true;
        }
        sem.isGraphics32BitAddress =
            (hasVirtFlags && (metadata.xmemFlags & kXMemFlagGraphics32BitAddress) == kXMemFlagGraphics32BitAddress) ||
            (hasPhysFlags && (metadata.physicalFlags & kXMemFlagGraphics32BitAddress) == kXMemFlagGraphics32BitAddress) ||
            ((metadata.regionFlags & kXMemRegionFlagAddress32Bit) != 0u);
        sem.isMappable =
            (hasVirtFlags && (metadata.xmemFlags & kXMemFlagMappable) != 0ull) ||
            (hasPhysFlags && (metadata.physicalFlags & kXMemFlagMappable) != 0ull);
    }

    // Plain Win32 PAGE_READWRITE (without PAGE_WRITECOMBINE/PAGE_NOCACHE and without
    // any PAGE_GRAPHICS_* bits) must not block XALLOC_MEMTYPE_*_WRITECOMBINE / *_UNCACHED
    // from classifying CPU caching semantics.
    bool protectLockedCpuCache = false;
    if (metadata.hasOriginalProtect) {
        const uint32_t prot = metadata.originalProtect;
        const uint32_t baseProt = prot & 0xFFu;
        const bool hasCpuBase = (baseProt != 0u && baseProt != PAGE_NOACCESS);
        const bool hasWriteCombine = (prot & PAGE_WRITECOMBINE) != 0u;
        const bool hasNoCache = (prot & PAGE_NOCACHE) != 0u;
        const bool hasExplicitCpuCacheModifier = hasWriteCombine || hasNoCache;
        const bool hasGraphicsProtectBits = (prot & kAllPageGraphicsBits) != 0u;

        if (hasWriteCombine) {
            sem.cpuWriteCombine = true;
        }
        if (hasNoCache) {
            sem.cpuUncached = true;
        }
        if (!hasExplicitCpuCacheModifier && hasCpuBase) {
            sem.cpuCacheable = true;
        }
        if (hasExplicitCpuCacheModifier || (hasGraphicsProtectBits && hasCpuBase)) {
            protectLockedCpuCache = true;
        }

        if (baseProt == PAGE_READONLY || baseProt == PAGE_EXECUTE_READ) {
            sem.cpuReadOnly = true;
        }

        const bool hasGpuWriteBits =
            (prot & (kPageGraphicsReadWrite | kPageGraphicsExecuteReadWrite)) != 0u;
        const bool hasGpuRoBits =
            (prot & (kPageGraphicsReadOnly | kPageGraphicsExecuteRead)) != 0u;
        const bool hasGpuNoAccessBit = (prot & kPageGraphicsNoAccess) != 0u;
        if (hasGpuWriteBits) {
            sem.gpuWriteAllowedKnown = true;
        } else if (hasGpuRoBits) {
            sem.gpuReadOnlyKnown = true;
        } else if (hasGpuNoAccessBit) {
            sem.gpuNoAccessKnown = true;
        }

        if ((prot & (kPageGraphicsCoherent | kPageGraphicsNoCache)) != 0u) {
            sem.gpuCoherentOrUncached = true;
        }
    }

    if (metadata.hasMemoryType) {
        const bool protectGaveGpuAccess =
            sem.gpuWriteAllowedKnown || sem.gpuReadOnlyKnown || sem.gpuNoAccessKnown;
        switch (metadata.memoryType) {
        case ScarlettXAllocMemoryType::HeapCacheable:
        case ScarlettXAllocMemoryType::PhysicalCacheable:
            if (!protectLockedCpuCache && !sem.cpuWriteCombine && !sem.cpuUncached) {
                sem.cpuCacheable = true;
            }
            break;
        case ScarlettXAllocMemoryType::PhysicalWriteCombine:
            if (!protectLockedCpuCache) {
                sem.cpuWriteCombine = true;
                sem.cpuUncached = false;
                sem.cpuCacheable = false;
            }
            break;
        case ScarlettXAllocMemoryType::PhysicalUncached:
            if (!protectLockedCpuCache) {
                sem.cpuUncached = true;
                sem.cpuWriteCombine = false;
                sem.cpuCacheable = false;
            }
            break;
        case ScarlettXAllocMemoryType::GraphicsWriteCombine:
            if (!protectLockedCpuCache) {
                sem.cpuWriteCombine = true;
                sem.cpuUncached = false;
                sem.cpuCacheable = false;
            }
            if (!protectGaveGpuAccess) {
                sem.gpuWriteAllowedKnown = true;
            }
            break;
        case ScarlettXAllocMemoryType::GraphicsWriteCombineGpuReadOnly:
        case ScarlettXAllocMemoryType::GraphicsCommandBufferWriteCombine:
        case ScarlettXAllocMemoryType::GraphicsExecutableWriteCombine:
            if (!protectLockedCpuCache) {
                sem.cpuWriteCombine = true;
                sem.cpuUncached = false;
                sem.cpuCacheable = false;
            }
            if (!protectGaveGpuAccess) {
                sem.gpuReadOnlyKnown = true;
            }
            break;
        case ScarlettXAllocMemoryType::GraphicsCacheable:
            if (!protectLockedCpuCache && !sem.cpuWriteCombine && !sem.cpuUncached) {
                sem.cpuCacheable = true;
            }
            if (!protectGaveGpuAccess) {
                sem.gpuWriteAllowedKnown = true;
            }
            break;
        case ScarlettXAllocMemoryType::GraphicsCacheableNonCoherentGpuReadOnly:
        case ScarlettXAllocMemoryType::GraphicsCommandBufferCacheable:
            if (!protectLockedCpuCache && !sem.cpuWriteCombine && !sem.cpuUncached) {
                sem.cpuCacheable = true;
            }
            if (!protectGaveGpuAccess) {
                sem.gpuReadOnlyKnown = true;
            }
            break;
        case ScarlettXAllocMemoryType::GraphicsGpuUncached:
            sem.gpuCoherentOrUncached = true;
            if (!protectGaveGpuAccess) {
                sem.gpuWriteAllowedKnown = true;
            }
            break;
        case ScarlettXAllocMemoryType::GraphicsShaderCacheableNonCoherent:
            if (!protectGaveGpuAccess) {
                sem.gpuWriteAllowedKnown = true;
            }
            break;
        case ScarlettXAllocMemoryType::Unknown:
        default:
            break;
        }
    }

    return sem;
}

MemoryArchitecture QueryMemoryArchitecture(ID3D12Device* device, uint32_t nodeIndex) noexcept {
    MemoryArchitecture arch{};
    arch.nodeIndex = nodeIndex;
    if (!device) {
        return arch;
    }
    D3D12_FEATURE_DATA_ARCHITECTURE1 data{};
    data.NodeIndex = nodeIndex;
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1,
                                              &data, sizeof(data)))) {
        arch.uma = data.UMA != FALSE;
        arch.cacheCoherentUma = arch.uma && data.CacheCoherentUMA != FALSE;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS16 opt16{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16,
                                              &opt16, sizeof(opt16)))) {
        arch.gpuUploadHeapSupported = opt16.GPUUploadHeapSupported != FALSE;
    }
    return arch;
}

bool IsLazyGpuLandingEnabled() noexcept {
    static const bool s_enabled = []() noexcept -> bool {
        char val[16]{};
        const DWORD len = GetEnvironmentVariableA(
            "PC_COMPAT_UMA_LAND_LAZY", val, static_cast<DWORD>(sizeof(val)));
        if (len == 1u && val[0] == '0') {
            return false;
        }
        return true;
    }();
    return s_enabled;
}

bool IsScarlettResourceGpuWriteDomain(const ScarlettResourcePlacementRequest& request) noexcept {
    const ScarlettXMemSemantics xmemSem = DecodeScarlettXMemSemantics(request.xmem);
    bool requestedUpload = false;
    bool requestedReadback = false;
    InterpretRequestedHeapProperties(request, requestedUpload, requestedReadback);
    const bool isBuffer = (request.dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    const bool isRtOrDs =
        (request.flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                          D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
    const bool effectiveGpuWrite =
        request.gpuWrite || isRtOrDs ||
        ((request.flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0);
    const bool effectiveCpuReadback = request.cpuReadback || requestedReadback;
    const bool xmemImpliesCpuUpload =
        isBuffer && !effectiveGpuWrite && !effectiveCpuReadback && !xmemSem.cpuReadOnly &&
        xmemSem.cpuWriteCombine && (xmemSem.gpuReadOnlyKnown || xmemSem.isStandardBandwidth);
    const bool effectiveCpuWriteFrequent =
        request.cpuWriteFrequent || requestedUpload || xmemImpliesCpuUpload;
    const MemoryUse use = ClassifyScarlettResourceUseEffective(
        request, effectiveCpuWriteFrequent, effectiveCpuReadback);
    return use == MemoryUse::ComputeOutput ||
           use == MemoryUse::RenderTarget ||
           use == MemoryUse::DepthStencil;
}

ScarlettPlacementDecision DecideScarlettResourcePlacement(
    const ScarlettResourcePlacementRequest& request,
    const ScarlettPlacementEnvironment& env) noexcept {
    ScarlettPlacementDecision decision{};
    decision.recommendedStagingCapBytes = env.recommendedStagingCapBytes;
    decision.xmemSemantics = DecodeScarlettXMemSemantics(request.xmem);

    const uint32_t node = env.architecture.nodeIndex;
    const bool isBuffer = (request.dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    const bool isRtOrDs =
        (request.flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                          D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
    const bool explicitTitleUav =
        (request.flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    const bool effectiveGpuWrite = request.gpuWrite || isRtOrDs || explicitTitleUav;

    bool requestedUpload = false;
    bool requestedReadback = false;
    InterpretRequestedHeapProperties(request, requestedUpload, requestedReadback);

    const bool effectiveCpuReadback = request.cpuReadback || requestedReadback;
    const bool xmemImpliesCpuUpload =
        isBuffer && !effectiveGpuWrite && !effectiveCpuReadback &&
        !decision.xmemSemantics.cpuReadOnly && decision.xmemSemantics.cpuWriteCombine &&
        (decision.xmemSemantics.gpuReadOnlyKnown || decision.xmemSemantics.isStandardBandwidth);
    const bool effectiveCpuWriteFrequent =
        request.cpuWriteFrequent || requestedUpload || xmemImpliesCpuUpload;

    decision.preferL1ForGpuOptimalBandwidth =
        !env.architecture.uma && decision.xmemSemantics.isGpuOptimalBandwidth;
    decision.allowSyntheticUavFlag =
        !(requestedUpload || requestedReadback || request.uploadPathOnly) &&
        ((request.flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0) &&
        (effectiveGpuWrite || !decision.xmemSemantics.gpuReadOnlyKnown);
    decision.use = ClassifyScarlettResourceUseEffective(
        request, effectiveCpuWriteFrequent, effectiveCpuReadback);

    // Explicit upload-path selection (used by dynamic buffer upload policy).
    if (request.uploadPathOnly) {
        decision.isDefaultHeap = false;
        decision.placement.domain = MemoryDomain::SharedUmaBridge;
        if (request.byteSize == 0ull) {
            decision.strategy = ScarlettBackingStrategy::SystemUploadHeap;
            decision.placement.primaryPool = MemoryPool::SharedTransfer;
            decision.placement.primary = Heap(D3D12_HEAP_TYPE_UPLOAD, node);
            decision.initialState = D3D12_RESOURCE_STATE_GENERIC_READ;
            decision.allowCpuReadback = true;
            decision.requiresStagingCopy = false;
            return decision;
        }
        ScarlettInPlaceBackingKind inPlaceKind = ScarlettInPlaceBackingKind::None;
        bool inPlaceWriteCombined = false;
        if (TrySelectInPlaceZeroCopy(request, env, decision.xmemSemantics, effectiveGpuWrite,
                                     effectiveCpuReadback, decision.preferL1ForGpuOptimalBandwidth,
                                     decision.allowSyntheticUavFlag, inPlaceKind,
                                     inPlaceWriteCombined)) {
            decision.strategy = ScarlettBackingStrategy::InPlaceZeroCopyL0;
            decision.inPlaceKind = inPlaceKind;
            decision.placement.primaryPool = MemoryPool::SharedLocal;
            decision.placement.primary = CustomHeap(
                inPlaceWriteCombined ? D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE
                                     : D3D12_CPU_PAGE_PROPERTY_WRITE_BACK,
                D3D12_MEMORY_POOL_L0, node);
            decision.initialState = D3D12_RESOURCE_STATE_COMMON;
            decision.allowCpuReadback = !inPlaceWriteCombined;
            decision.requiresStagingCopy = false;
            return decision;
        }
        if (CanUseDirectGpuUploadHeap(request, env, effectiveGpuWrite,
                                      effectiveCpuReadback, effectiveCpuWriteFrequent)) {
            decision.strategy = ScarlettBackingStrategy::DiscreteGpuUploadBar;
            decision.placement.primaryPool = MemoryPool::SharedLocal;
            decision.placement.primary = Heap(D3D12_HEAP_TYPE_GPU_UPLOAD, node);
            decision.initialState = D3D12_RESOURCE_STATE_COMMON;
            decision.allowCpuReadback = false;
            decision.requiresStagingCopy = false;
            return decision;
        }
        if (env.architecture.uma && env.architecture.cacheCoherentUma) {
            decision.strategy = ScarlettBackingStrategy::UmaWriteBackL0;
            decision.placement.primaryPool = MemoryPool::SharedLocal;
            decision.placement.primary =
                CustomHeap(D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_MEMORY_POOL_L0, node);
            decision.initialState = D3D12_RESOURCE_STATE_COMMON;
            decision.allowCpuReadback = true;
            decision.requiresStagingCopy = false;
            return decision;
        }
        decision.strategy = ScarlettBackingStrategy::SystemUploadHeap;
        decision.placement.primaryPool = MemoryPool::SharedTransfer;
        decision.placement.primary = Heap(D3D12_HEAP_TYPE_UPLOAD, node);
        decision.initialState = D3D12_RESOURCE_STATE_GENERIC_READ;
        decision.allowCpuReadback = true;
        decision.requiresStagingCopy = request.hasTitleAddress;
        return decision;
    }

    // Explicit readback heap request (e.g., CreateCommittedResource on READBACK).
    if (requestedReadback) {
        decision.strategy = ScarlettBackingStrategy::SystemReadbackHeap;
        decision.isDefaultHeap = false;
        decision.placement.domain = MemoryDomain::SharedUmaBridge;
        decision.placement.primaryPool = MemoryPool::SharedTransfer;
        decision.placement.primary = Heap(D3D12_HEAP_TYPE_READBACK, node);
        decision.initialState = D3D12_RESOURCE_STATE_COPY_DEST;
        decision.allowCpuReadback = true;
        decision.requiresStagingCopy = false;
        decision.placement.deferGpuLanding = false;
        return decision;
    }

    // 1. In-place zero-copy L0 heap when CPU-backed, eligible, and safe.
    ScarlettInPlaceBackingKind inPlaceKind = ScarlettInPlaceBackingKind::None;
    bool inPlaceWriteCombined = false;
    if (TrySelectInPlaceZeroCopy(request, env, decision.xmemSemantics, effectiveGpuWrite,
                                 effectiveCpuReadback, decision.preferL1ForGpuOptimalBandwidth,
                                 decision.allowSyntheticUavFlag, inPlaceKind,
                                 inPlaceWriteCombined)) {
        decision.strategy = ScarlettBackingStrategy::InPlaceZeroCopyL0;
        decision.inPlaceKind = inPlaceKind;
        decision.isDefaultHeap = false;
        decision.placement.domain = MemoryDomain::SharedUmaBridge;
        decision.placement.primaryPool = MemoryPool::SharedLocal;
        decision.placement.primary = CustomHeap(
            inPlaceWriteCombined ? D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE
                                 : D3D12_CPU_PAGE_PROPERTY_WRITE_BACK,
            D3D12_MEMORY_POOL_L0, node);
        decision.initialState = D3D12_RESOURCE_STATE_COMMON;
        decision.allowCpuReadback = !inPlaceWriteCombined;
        decision.requiresStagingCopy = false;
        decision.placement.deferGpuLanding = false;
        return decision;
    }

    // 2. Direct CPU-to-GPU fast paths (ReBAR L1 GPU_UPLOAD on discrete, L0 on UMA).
    if (decision.use == MemoryUse::CpuToGpu) {
        if (CanUseDirectGpuUploadHeap(request, env, effectiveGpuWrite,
                                      effectiveCpuReadback, effectiveCpuWriteFrequent)) {
            decision.strategy = ScarlettBackingStrategy::DiscreteGpuUploadBar;
            decision.isDefaultHeap = false;
            decision.placement.domain = MemoryDomain::SharedUmaBridge;
            decision.placement.primaryPool = MemoryPool::SharedLocal;
            decision.placement.primary = Heap(D3D12_HEAP_TYPE_GPU_UPLOAD, node);
            decision.initialState = D3D12_RESOURCE_STATE_COMMON;
            decision.allowCpuReadback = false;
            decision.requiresStagingCopy = false;
            decision.placement.deferGpuLanding = false;
            return decision;
        }
        if (env.architecture.uma && isBuffer && !effectiveGpuWrite) {
            const bool preferUmaWriteBack =
                env.architecture.cacheCoherentUma &&
                (requestedUpload || decision.xmemSemantics.cpuCacheable || env.hasLiveBudget);
            if (preferUmaWriteBack) {
                decision.strategy = ScarlettBackingStrategy::UmaWriteBackL0;
                decision.isDefaultHeap = false;
                decision.placement.domain = MemoryDomain::SharedUmaBridge;
                decision.placement.primaryPool = MemoryPool::SharedLocal;
                decision.placement.primary =
                    CustomHeap(D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_MEMORY_POOL_L0, node);
                decision.initialState = D3D12_RESOURCE_STATE_COMMON;
                decision.allowCpuReadback = true;
                decision.requiresStagingCopy = false;
                decision.placement.deferGpuLanding = false;
                return decision;
            }
            if (!request.hasTitleAddress && !effectiveCpuReadback) {
                decision.strategy = ScarlettBackingStrategy::UmaWriteCombineL0;
                decision.isDefaultHeap = false;
                decision.placement.domain = MemoryDomain::SharedUmaBridge;
                decision.placement.primaryPool = MemoryPool::SharedLocal;
                decision.placement.primary =
                    CustomHeap(D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE, D3D12_MEMORY_POOL_L0, node);
                decision.initialState = D3D12_RESOURCE_STATE_COMMON;
                decision.allowCpuReadback = false;
                decision.requiresStagingCopy = false;
                decision.placement.deferGpuLanding = false;
                return decision;
            }
        }
        if (requestedUpload && !request.hasTitleAddress &&
            (!decision.preferL1ForGpuOptimalBandwidth ||
             (request.localVramBudgetExhausted && !request.nonLocalUnderPressure))) {
            decision.strategy = ScarlettBackingStrategy::SystemUploadHeap;
            decision.isDefaultHeap = false;
            decision.placement.domain = MemoryDomain::SharedUmaBridge;
            decision.placement.primaryPool = MemoryPool::SharedTransfer;
            decision.placement.primary = Heap(D3D12_HEAP_TYPE_UPLOAD, node);
            decision.initialState = D3D12_RESOURCE_STATE_GENERIC_READ;
            decision.allowCpuReadback = false;
            decision.requiresStagingCopy = false;
            decision.placement.deferGpuLanding = false;
            return decision;
        }
    }

    // 3. Standard GPU-backed placement (DEFAULT L1, with optional discrete L0 spill).
    decision.strategy = ScarlettBackingStrategy::DefaultL1;
    decision.isDefaultHeap = true;
    decision.initialState = D3D12_RESOURCE_STATE_COMMON;
    decision.placement.primary = Heap(D3D12_HEAP_TYPE_DEFAULT, node);

    switch (decision.use) {
    case MemoryUse::SrvTexture:
        decision.placement.domain = MemoryDomain::GpuPrivate;
        decision.placement.primaryPool = MemoryPool::SrvTexture;
        break;
    case MemoryUse::CpuToGpu:
    case MemoryUse::GpuToCpu:
    case MemoryUse::Bidirectional:
        decision.placement.domain = MemoryDomain::SharedUmaBridge;
        decision.placement.primaryPool = MemoryPool::SharedLocal;
        if (decision.use != MemoryUse::GpuToCpu) {
            decision.placement.upload = Heap(D3D12_HEAP_TYPE_UPLOAD, node);
            decision.placement.trackCpuDirtyPages = true;
            decision.requiresStagingCopy = true;
        }
        if (decision.use != MemoryUse::CpuToGpu) {
            decision.placement.readback = Heap(D3D12_HEAP_TYPE_READBACK, node);
        }
        break;
    default:
        decision.placement.domain = MemoryDomain::GpuPrivate;
        decision.placement.primaryPool = MemoryPool::GpuPrivate;
        break;
    }

    if (!env.architecture.uma && env.hasLiveBudget) {
        const uint64_t spillThreshold = (request.largeBufferSpillBytes > 0ull)
            ? request.largeBufferSpillBytes
            : kScarlettDefaultLargeBufferSpillBytes;
        if (isRtOrDs || decision.preferL1ForGpuOptimalBandwidth) {
            if (request.localVramBudgetExhausted && !request.nonLocalUnderPressure) {
                decision.strategy = ScarlettBackingStrategy::SharedNonLocalL0;
                decision.placement.primaryPool = MemoryPool::SharedLocal;
                decision.placement.primary = CustomHeap(
                    D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE, D3D12_MEMORY_POOL_L0, node);
            } else if (request.localVramUnderPressure) {
                decision.shouldReclaimL1 = true;
            }
        } else {
            const bool prefersNonLocalSize =
                isBuffer && effectiveCpuWriteFrequent && request.byteSize >= spillThreshold;
            const bool shouldSpillL0 =
                (request.localVramBudgetExhausted || request.localVramUnderPressure ||
                 prefersNonLocalSize) &&
                (!request.nonLocalUnderPressure || request.localVramBudgetExhausted);
            if (shouldSpillL0) {
                decision.strategy = ScarlettBackingStrategy::SharedNonLocalL0;
                decision.placement.primaryPool = MemoryPool::SharedLocal;
                decision.placement.primary = CustomHeap(
                    D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE, D3D12_MEMORY_POOL_L0, node);
            }
        }
    }

    decision.placement.deferGpuLanding = ShouldDeferScarlettResourceLanding(request);
    return decision;
}

namespace {

constexpr uint64_t kStreamingPageBytes = 64ull * 1024ull;
constexpr uint64_t kStreamingPageMask = ~(kStreamingPageBytes - 1ull);
constexpr uint64_t kStreamingPageCpuBit = 1ull << 62u;
constexpr uint64_t kStreamingPageGpuBit = 1ull << 63u;
constexpr uint64_t kStreamingPfnMask = 0x1FFFFFull;
constexpr size_t kMaxStreamingTableScanBytes = 64u * 1024u * 1024u;
constexpr uint64_t kMinStreamingRegionBytes = 64ull * 1024ull * 1024ull;
constexpr uint64_t kMaxStreamingRegionBytes = 64ull * 1024ull * 1024ull * 1024ull;

struct StreamingPagePoolBounds {
    uint64_t poolABase = 0ull;
    uint64_t poolASize = 0ull;
    uint64_t poolBBase = 0ull;
    uint64_t poolBSize = 0ull;
};

std::atomic<bool> g_cachedBoundsValid{false};
std::atomic<uint64_t> g_cachedPoolABase{0ull};
std::atomic<uint64_t> g_cachedPoolASize{0ull};
std::atomic<uint64_t> g_cachedPoolBBase{0ull};
std::atomic<uint64_t> g_cachedPoolBSize{0ull};

std::atomic<const XMemAuditRing*> g_xmemAuditRing{nullptr};
std::atomic<const uint64_t*> g_cachedTablePtr{nullptr};
std::atomic<size_t> g_cachedTableEntries{0u};
SRWLOCK g_streamingTableLock = SRWLOCK_INIT;

bool IsReadableStreamingProtect(DWORD protect) noexcept {
    if ((protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0u) {
        return false;
    }
    switch (protect & 0xFFu) {
    case PAGE_READONLY:
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
}

__declspec(noinline) bool ReadStreamingU64Seh(const uint64_t* entryPtr, uint64_t& outValue) noexcept {
    outValue = 0ull;
    if (!entryPtr || reinterpret_cast<uintptr_t>(entryPtr) < 0x10000u) {
        return false;
    }
    __try {
        outValue = *entryPtr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outValue = 0ull;
        return false;
    }
}

__declspec(noinline) bool ReadAuditRingBoundsSeh(
    const XMemAuditRing* ring,
    uint64_t& outABase,
    uint64_t& outASize,
    uint64_t& outBBase,
    uint64_t& outBSize) noexcept {
    outABase = 0ull;
    outASize = 0ull;
    outBBase = 0ull;
    outBSize = 0ull;
    if (!ring || reinterpret_cast<uintptr_t>(ring) < 0x10000u) {
        return false;
    }
    __try {
        if (ring->magic != kXMemAuditMagic || ring->version != kPageAuditVersion) {
            return false;
        }
        outABase = ring->poolABase;
        outASize = ring->poolASize;
        outBBase = ring->poolBBase;
        outBSize = ring->poolBSize;
        return (outABase != 0ull && outASize != 0ull) || (outBBase != 0ull && outBSize != 0ull);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outABase = 0ull;
        outASize = 0ull;
        outBBase = 0ull;
        outBSize = 0ull;
        return false;
    }
}

struct StreamingPageGlobals {
    const uint64_t* tablePointer = nullptr;
    const uint64_t* cpuBase = nullptr;
    const uint64_t* gpuBase = nullptr;
    const uint64_t* regionBytes = nullptr;
};

const StreamingPageGlobals& GetStreamingPageGlobals() noexcept {
    static const auto globals = []() noexcept {
        StreamingPageGlobals result{};
        const auto* hooks = BoxPcXsLoadTitleHooksFromEnv();
        if (!hooks || hooks->structSize < sizeof(BoxPcXsTitleHooksV1) ||
            !hooks->queryStreamingPageGlobals ||
            !hooks->queryStreamingPageGlobals(
                &result.tablePointer, &result.cpuBase, &result.gpuBase, &result.regionBytes)) {
            return StreamingPageGlobals{};
        }
        return result;
    }();
    return globals;
}

bool TryReadGameStreamingRegionBounds(StreamingPagePoolBounds& outBounds) noexcept {
    const auto& globals = GetStreamingPageGlobals();
    uint64_t cpuBase = 0ull;
    uint64_t regionBytes = 0ull;
    uint64_t gpuBase = 0ull;
    if (!ReadStreamingU64Seh(globals.cpuBase, cpuBase) ||
        !ReadStreamingU64Seh(globals.regionBytes, regionBytes) ||
        !ReadStreamingU64Seh(globals.gpuBase, gpuBase)) {
        return false;
    }
    if (regionBytes < kMinStreamingRegionBytes ||
        regionBytes > kMaxStreamingRegionBytes ||
        (regionBytes & (kStreamingPageBytes - 1ull)) != 0ull) {
        return false;
    }
    const bool cpuValid =
        cpuBase >= 0x10000ull &&
        (cpuBase & (kStreamingPageBytes - 1ull)) == 0ull &&
        regionBytes <= kUnbounded - cpuBase;
    const bool gpuValid =
        gpuBase >= 0x10000ull &&
        (gpuBase & (kStreamingPageBytes - 1ull)) == 0ull &&
        regionBytes <= kUnbounded - gpuBase;
    if (!cpuValid && !gpuValid) {
        return false;
    }
    outBounds.poolABase = cpuValid ? cpuBase : 0ull;
    outBounds.poolASize = cpuValid ? regionBytes : 0ull;
    outBounds.poolBBase = gpuValid ? gpuBase : 0ull;
    outBounds.poolBSize = gpuValid ? regionBytes : 0ull;
    return true;
}

const XMemAuditRing* ResolveXMemAuditRing() noexcept {
    if (const auto* cached = g_xmemAuditRing.load(std::memory_order_acquire)) {
        return cached;
    }
    HMODULE hXmem = GetModuleHandleW(L"xmem.dll");
    if (!hXmem) {
        return nullptr;
    }
    const auto* ring = reinterpret_cast<const XMemAuditRing*>(
        GetProcAddress(hXmem, "g_xmemPageAuditRing"));
    if (!ring) {
        return nullptr;
    }
    uint64_t aBase = 0ull, aSize = 0ull, bBase = 0ull, bSize = 0ull;
    (void)ReadAuditRingBoundsSeh(ring, aBase, aSize, bBase, bSize);
    // Validate magic even before pools are allocated.
    uint64_t hdrWord = 0ull;
    if (!ReadStreamingU64Seh(reinterpret_cast<const uint64_t*>(ring), hdrWord)) {
        return nullptr;
    }
    const uint32_t magic = static_cast<uint32_t>(hdrWord & 0xFFFFFFFFull);
    const uint32_t version = static_cast<uint32_t>(hdrWord >> 32u);
    if (magic != kXMemAuditMagic || version != kPageAuditVersion) {
        return nullptr;
    }
    g_xmemAuditRing.store(ring, std::memory_order_release);
    return ring;
}

size_t MeasureReadableTableEntries(const uint64_t* tablePtr, size_t maxBytes) noexcept {
    if (!tablePtr || reinterpret_cast<uintptr_t>(tablePtr) < 0x10000u ||
        (reinterpret_cast<uintptr_t>(tablePtr) & (sizeof(uint64_t) - 1u)) != 0u) {
        return 0u;
    }
    const uintptr_t start = reinterpret_cast<uintptr_t>(tablePtr);
    const size_t cap = (std::min)(maxBytes, kMaxStreamingTableScanBytes);
    uintptr_t cursor = start;
    size_t totalBytes = 0u;
    while (totalBytes < cap) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(cursor), &mbi, sizeof(mbi)) == 0u) {
            break;
        }
        if (mbi.State != MEM_COMMIT || !IsReadableStreamingProtect(mbi.Protect)) {
            break;
        }
        const uintptr_t regionBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        if (mbi.RegionSize == 0u || regionBase > cursor ||
            mbi.RegionSize > (std::numeric_limits<uintptr_t>::max)() - regionBase) {
            break;
        }
        const uintptr_t regionEnd = regionBase + mbi.RegionSize;
        if (regionEnd <= cursor) {
            break;
        }
        const size_t avail = static_cast<size_t>(regionEnd - cursor);
        const size_t step = (std::min)(avail, cap - totalBytes);
        totalBytes += step;
        cursor += step;
    }
    return totalBytes / sizeof(uint64_t);
}

bool ResolveLiveStreamingTable(
    size_t requiredIndex,
    size_t expectedPoolPages,
    const uint64_t*& outTable,
    size_t& outEntryCount) noexcept {
    outTable = nullptr;
    outEntryCount = 0u;

    uint64_t rawPtr = 0ull;
    if (!ReadStreamingU64Seh(GetStreamingPageGlobals().tablePointer, rawPtr) ||
        rawPtr < 0x10000u || (rawPtr & (sizeof(uint64_t) - 1u)) != 0u) {
        return false;
    }
    const auto* tablePtr = reinterpret_cast<const uint64_t*>(rawPtr);
    const uint64_t* cachedPtr = g_cachedTablePtr.load(std::memory_order_acquire);
    size_t cachedEntries = g_cachedTableEntries.load(std::memory_order_acquire);
    if (cachedPtr == tablePtr && requiredIndex < cachedEntries) {
        outTable = tablePtr;
        outEntryCount = cachedEntries;
        return true;
    }

    AcquireSRWLockExclusive(&g_streamingTableLock);
    cachedPtr = g_cachedTablePtr.load(std::memory_order_relaxed);
    cachedEntries = g_cachedTableEntries.load(std::memory_order_relaxed);
    if (cachedPtr != tablePtr || requiredIndex >= cachedEntries) {
        const size_t wantEntries = (std::max)(requiredIndex + 1u, expectedPoolPages);
        const size_t wantBytes = (std::max)(
            wantEntries * sizeof(uint64_t),
            size_t{4u * 1024u * 1024u});
        cachedEntries = MeasureReadableTableEntries(tablePtr, wantBytes);
        g_cachedTableEntries.store(cachedEntries, std::memory_order_release);
        g_cachedTablePtr.store(tablePtr, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_streamingTableLock);

    if (requiredIndex >= cachedEntries) {
        return false;
    }
    outTable = tablePtr;
    outEntryCount = cachedEntries;
    return true;
}

StreamingPageKind ClassifyEntryBits(uint64_t entry) noexcept {
    const bool cpu = (entry & kStreamingPageCpuBit) != 0ull;
    const bool gpu = (entry & kStreamingPageGpuBit) != 0ull;
    if (gpu && cpu) {
        return StreamingPageKind::DualMappedKind0;
    }
    if (gpu) {
        return StreamingPageKind::GpuOnly;
    }
    if (cpu) {
        return StreamingPageKind::CpuOnly;
    }
    return StreamingPageKind::Unmapped;
}

bool QueryStreamingPagePoolBounds(StreamingPagePoolBounds& outBounds) noexcept {
    outBounds = {};
    if (g_cachedBoundsValid.load(std::memory_order_acquire)) {
        outBounds.poolABase = g_cachedPoolABase.load(std::memory_order_relaxed);
        outBounds.poolASize = g_cachedPoolASize.load(std::memory_order_relaxed);
        outBounds.poolBBase = g_cachedPoolBBase.load(std::memory_order_relaxed);
        outBounds.poolBSize = g_cachedPoolBSize.load(std::memory_order_relaxed);
        return true;
    }
    if (TryReadGameStreamingRegionBounds(outBounds)) {
        if (outBounds.poolABase != 0ull && outBounds.poolBBase != 0ull) {
            g_cachedPoolABase.store(outBounds.poolABase, std::memory_order_relaxed);
            g_cachedPoolASize.store(outBounds.poolASize, std::memory_order_relaxed);
            g_cachedPoolBBase.store(outBounds.poolBBase, std::memory_order_relaxed);
            g_cachedPoolBSize.store(outBounds.poolBSize, std::memory_order_relaxed);
            g_cachedBoundsValid.store(true, std::memory_order_release);
        }
        return true;
    }
    const XMemAuditRing* ring = ResolveXMemAuditRing();
    if (!ring) {
        return false;
    }
    return ReadAuditRingBoundsSeh(
        ring, outBounds.poolABase, outBounds.poolASize, outBounds.poolBBase, outBounds.poolBSize);
}

} // namespace

bool IsAddressInStreamingPagePool(uint64_t va, uint64_t bytes) noexcept {
    if (va < 0x10000ull || bytes == 0ull) {
        return false;
    }
    StreamingPagePoolBounds bounds{};
    if (!QueryStreamingPagePoolBounds(bounds)) {
        return false;
    }
    const uint64_t end = (bytes <= kUnbounded - va) ? (va + bytes) : kUnbounded;
    auto overlaps = [&](uint64_t base, uint64_t size) noexcept -> bool {
        if (base == 0ull || size == 0ull || size > kUnbounded - base) {
            return false;
        }
        return va < (base + size) && end > base;
    };
    return overlaps(bounds.poolABase, bounds.poolASize) ||
           overlaps(bounds.poolBBase, bounds.poolBSize);
}

bool ResolveStreamingPoolPeerPages(
    uint64_t titleOrCpuVa,
    uint64_t& outPoolAPage,
    uint64_t& outPoolBPage) noexcept {
    outPoolAPage = 0ull;
    outPoolBPage = 0ull;
    if (titleOrCpuVa < 0x10000ull) {
        return false;
    }
    StreamingPagePoolBounds bounds{};
    if (!QueryStreamingPagePoolBounds(bounds)) {
        return false;
    }
    uint64_t offset = 0ull;
    bool matched = false;
    if (bounds.poolABase != 0ull && bounds.poolASize != 0ull &&
        titleOrCpuVa >= bounds.poolABase && (titleOrCpuVa - bounds.poolABase) < bounds.poolASize) {
        offset = (titleOrCpuVa - bounds.poolABase) & kStreamingPageMask;
        matched = true;
    } else if (bounds.poolBBase != 0ull && bounds.poolBSize != 0ull &&
               titleOrCpuVa >= bounds.poolBBase && (titleOrCpuVa - bounds.poolBBase) < bounds.poolBSize) {
        offset = (titleOrCpuVa - bounds.poolBBase) & kStreamingPageMask;
        matched = true;
    }
    if (!matched) {
        return false;
    }
    if (bounds.poolABase != 0ull && offset < bounds.poolASize) {
        outPoolAPage = bounds.poolABase + offset;
    }
    if (bounds.poolBBase != 0ull && offset < bounds.poolBSize) {
        outPoolBPage = bounds.poolBBase + offset;
    }
    return outPoolAPage != 0ull || outPoolBPage != 0ull;
}

uint64_t CanonicalizeStreamingPageAddress(uint64_t titleOrCpuVa) noexcept {
    if (titleOrCpuVa < 0x10000ull) {
        return 0ull;
    }
    uint64_t poolAPage = 0ull;
    uint64_t poolBPage = 0ull;
    if (ResolveStreamingPoolPeerPages(titleOrCpuVa, poolAPage, poolBPage)) {
        return (poolAPage != 0ull) ? poolAPage : poolBPage;
    }
    return titleOrCpuVa & kStreamingPageMask;
}

StreamingPageQueryResult QueryStreamingPageInfo(uint64_t titleOrCpuVa) noexcept {
    StreamingPageQueryResult res{};
    if (titleOrCpuVa < 0x10000ull) {
        return res;
    }
    StreamingPagePoolBounds bounds{};
    if (!QueryStreamingPagePoolBounds(bounds)) {
        return res;
    }
    uint64_t offset = 0ull;
    uint64_t poolSize = 0ull;
    if (bounds.poolABase != 0ull && bounds.poolASize != 0ull &&
        titleOrCpuVa >= bounds.poolABase && (titleOrCpuVa - bounds.poolABase) < bounds.poolASize) {
        offset = titleOrCpuVa - bounds.poolABase;
        poolSize = bounds.poolASize;
        res.inPoolA = true;
    } else if (bounds.poolBBase != 0ull && bounds.poolBSize != 0ull &&
               titleOrCpuVa >= bounds.poolBBase && (titleOrCpuVa - bounds.poolBBase) < bounds.poolBSize) {
        offset = titleOrCpuVa - bounds.poolBBase;
        poolSize = bounds.poolBSize;
        res.inPoolB = true;
    } else {
        return res;
    }

    const uint64_t pageIndex64 = offset >> 16u;
    const uint64_t maxPoolPages = poolSize >> 16u;
    if (pageIndex64 >= maxPoolPages || pageIndex64 > static_cast<uint64_t>((std::numeric_limits<uint32_t>::max)())) {
        return res;
    }
    const size_t pageIndex = static_cast<size_t>(pageIndex64);

    const uint64_t* tablePtr = nullptr;
    size_t tableEntries = 0u;
    if (!ResolveLiveStreamingTable(
            pageIndex, static_cast<size_t>(maxPoolPages), tablePtr, tableEntries) ||
        !tablePtr) {
        return res;
    }

    uint64_t rawEntry = 0ull;
    if (!ReadStreamingU64Seh(tablePtr + pageIndex, rawEntry)) {
        return res;
    }

    // The title streaming page-state table maintains
    // bit 62 (CPU mapped) and bit 63 (GPU mapped) per individual 64 KiB page.
    res.pageIndex = static_cast<uint32_t>(pageIndex);
    res.rawEntry = rawEntry;
    res.pfnSlot = static_cast<uint32_t>((rawEntry >> 20u) & kStreamingPfnMask);
    res.kind = ClassifyEntryBits(rawEntry);
    return res;
}

} // namespace pc_compat
