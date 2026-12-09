#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <utility>

namespace pc_compat::physical_budget {

static constexpr UINT64 kKiB = 1024ull;
static constexpr UINT64 kMiB = 1024ull * 1024ull;
static constexpr UINT64 kGiB = 1024ull * 1024ull * 1024ull;

// Purpose category of a physical GPU or host-shared memory allocation.
enum class PhysicalMemoryPool : uint8_t {
    Streamed = 0u,    // Title streamed textures (placed tex heaps, incl. kept mip caches)
    Textures = 1u,    // Title texture objects (RT/DS, standalone textures, format-alias twins)
    Copies = 2u,      // Host copies of title memory (shadow/mirrored UMA buffers)
    FedHeap = 3u,     // Title fed graphics heap / in-place shared heaps
    Geometry = 4u,    // Sparse geometry buffer chunks
    RayTracing = 5u,  // HWRT BLAS/TLAS, scratch, positions pool, instances
    Bind = 6u,        // Binding scratch, constants, page directory, indirect args
    Upscaler = 7u,    // Upscaler / frame generation / sharpen resources
    Upload = 8u,      // CPU-filled upload & staging arenas
    ReadBack = 9u,    // GPU-to-CPU read-back buffers
    Diagnostics = 10u,// Timing, capture, diagnostics
    AliasPool = 11u,  // Shared Physical-PFN Alias Pool heaps
    Count = 12u,
};

static constexpr size_t kPhysicalPoolCount = static_cast<size_t>(PhysicalMemoryPool::Count);

// Memory domain where the physical backing resides.
enum class PhysicalMemoryPlace : uint8_t {
    Card = 0u,  // GPU-local / L1 (DEFAULT, GPU_UPLOAD, CUSTOM + MEMORY_POOL_L1)
    Pc = 1u,    // Host-shared / L0 (UPLOAD, READBACK, CUSTOM + MEMORY_POOL_L0)
    Count = 2u,
};

static constexpr size_t kPhysicalPlaceCount = static_cast<size_t>(PhysicalMemoryPlace::Count);

// Fine-grained native heap backing kind (A06 / H04b) separating CPU-visible BAR
// GPU_UPLOAD allocations from GPU-only L1 (DEFAULT / CUSTOM L1) and host L0 heaps
// without altering WDDM Card vs Pc segment placement.
enum class PhysicalHeapBackingKind : uint8_t {
    DefaultL1 = 0u,
    CustomL1 = 1u,
    GpuUploadBar = 2u,
    UploadL0 = 3u,
    ReadbackL0 = 4u,
    CustomL0 = 5u,
    Count = 6u,
};

// Distinct temporal read windows inside one Present maintenance envelope (A06).
// Criteria within the same mutation-free phase may share one PhaseReadView;
// observations across trim/poll/drain mutation boundaries MUST NOT be merged.
enum class MaintenanceReadPhase : uint8_t {
    PrePresentSweep = 0u,       // P0: queue_exec_present root-pool check before maintenance
    AsyncUploadPoll = 1u,       // P1: pre/post PollTranslatedAsyncUploads staging reads
    StreamingRecheck = 2u,      // P2: owner-scoped burst-drain gate for streaming rechecks
    PreKeptTrim = 3u,           // P3: pre-TrimKeptTexturesToBudget owner kept + heap-free read
    PostKeptPreStaging = 4u,    // P4: post-kept-trim / pre-staging-trim figures + cold plan
    RetiredAndStagingTrim = 5u, // P5: retired grace drain + staging pool trims
    PostStagingInternalL1 = 6u, // P6: post-staging-trim Bind/Card check (after BAR/detile frees)
    PostMaintenanceReclaim = 7u,// Tail: TriggerReclaimIfNeeded after smooth maintenance
    Count = 8u,
};

static constexpr size_t kMaintenanceReadPhaseCount =
    static_cast<size_t>(MaintenanceReadPhase::Count);

// 4-class unified VRAM policy, ordered from first-to-reclaim to never-refused.
enum class ResourceBudgetClass : uint8_t {
    // Reclaimed first: unreferenced kept mip/texture caches + empty sub-allocator
    // heaps (always keeping 1 spare).
    Cache = 0u,
    // Placed in L1 while used + placedSince + bytes <= 80% * budget, else L0.
    // Pools: Copies, Bind.
    Placeable = 1u,
    // Bounded by title streaming: ZERO forced eviction of live resources.
    // Pools: Streamed, Geometry.
    TitleDemand = 2u,
    // NEVER refused.
    // Pools: Textures, AliasPool, RayTracing, FedHeap, Upload, ReadBack, Upscaler, Diagnostics.
    Required = 3u,
    Count = 4u,
};

static constexpr size_t kResourceBudgetClassCount =
    static_cast<size_t>(ResourceBudgetClass::Count);

// Per-consumer backing ownership category (R08) attached alongside pool leases so
// physical ownership across title backing, tiled families, shadow/root/staging/recycler
// pools, alias pool, sparse geometry, streamed textures, HWRT, and upscaler can be
// measured directly without guessing from overlapping legacy counters.
enum class PhysicalBackingConsumer : uint8_t {
    Unspecified = 0u,
    TitleBacking = 1u,
    WritableFamily = 2u,
    AliasPool = 3u,
    ShadowPool = 4u,
    RootPool = 5u,
    SparseGeometry = 6u,
    StreamedTexture = 7u,
    HwRt = 8u,
    Staging = 9u,
    Recycler = 10u,
    Upscaler = 11u,
    Count = 12u,
};

static constexpr size_t kPhysicalConsumerCount =
    static_cast<size_t>(PhysicalBackingConsumer::Count);

constexpr const char* PhysicalBackingConsumerName(PhysicalBackingConsumer consumer) noexcept
{
    switch (consumer) {
    case PhysicalBackingConsumer::TitleBacking: return "title";
    case PhysicalBackingConsumer::WritableFamily: return "wbf";
    case PhysicalBackingConsumer::AliasPool: return "alias";
    case PhysicalBackingConsumer::ShadowPool: return "shadow";
    case PhysicalBackingConsumer::RootPool: return "root";
    case PhysicalBackingConsumer::SparseGeometry: return "sparse";
    case PhysicalBackingConsumer::StreamedTexture: return "tex";
    case PhysicalBackingConsumer::HwRt: return "hwrt";
    case PhysicalBackingConsumer::Staging: return "stg";
    case PhysicalBackingConsumer::Recycler: return "recyc";
    case PhysicalBackingConsumer::Upscaler: return "upscale";
    case PhysicalBackingConsumer::Unspecified:
    default: return "unspec";
    }
}

// Tiered WDDM residency priority mapping (P08): protects Required allocations
// (RT/DS, AliasPool, HWRT TLAS/BLAS, Upscaler) ahead of TitleDemand, Placeable,
// and reclaimable Cache heaps when local VRAM nears budget.
constexpr D3D12_RESIDENCY_PRIORITY ResidencyPriorityForClass(ResourceBudgetClass cls) noexcept
{
    switch (cls) {
    case ResourceBudgetClass::Required:
        return D3D12_RESIDENCY_PRIORITY_HIGH;
    case ResourceBudgetClass::TitleDemand:
        return D3D12_RESIDENCY_PRIORITY_NORMAL;
    case ResourceBudgetClass::Placeable:
        return D3D12_RESIDENCY_PRIORITY_LOW;
    case ResourceBudgetClass::Cache:
    default:
        return D3D12_RESIDENCY_PRIORITY_MINIMUM;
    }
}

constexpr UINT64 SatAddU64(UINT64 a, UINT64 b) noexcept
{
    return (a > (UINT64_MAX - b)) ? UINT64_MAX : (a + b);
}

constexpr UINT64 SatSubU64(UINT64 a, UINT64 b) noexcept
{
    return (a > b) ? (a - b) : 0ull;
}

constexpr UINT64 ClampU64(UINT64 v, UINT64 lo, UINT64 hi) noexcept
{
    if (lo > hi) {
        return hi;
    }
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

namespace detail {

constexpr UINT64 AlignUp64KiB(UINT64 bytes) noexcept
{
    constexpr UINT64 kStep = 64ull * kKiB;
    if (bytes == 0ull) {
        return 0ull;
    }
    if (bytes > UINT64_MAX - (kStep - 1ull)) {
        return UINT64_MAX & ~(kStep - 1ull);
    }
    return (bytes + (kStep - 1ull)) & ~(kStep - 1ull);
}

} // namespace detail

// D3D12 defines the size of ordinary buffers as Width rounded to 64 KiB.
// Query the native description instead for textures and nonstandard alignment.
[[nodiscard]] inline UINT64 GetCommittedAllocationBytes(
    ID3D12Device* device, const D3D12_RESOURCE_DESC& nativeDesc) noexcept
{
    if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
        (nativeDesc.Flags & D3D12_RESOURCE_FLAG_USE_TIGHT_ALIGNMENT) == 0 &&
        (nativeDesc.Alignment == 0ull ||
         nativeDesc.Alignment == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)) {
        return detail::AlignUp64KiB(nativeDesc.Width);
    }
    return device ? device->GetResourceAllocationInfo(0u, 1u, &nativeDesc).SizeInBytes : UINT64_MAX;
}

inline PhysicalHeapBackingKind ClassifyHeapBackingKind(const D3D12_HEAP_PROPERTIES& props) noexcept
{
    switch (props.Type) {
    case D3D12_HEAP_TYPE_DEFAULT:
        return PhysicalHeapBackingKind::DefaultL1;
    case D3D12_HEAP_TYPE_GPU_UPLOAD:
        return PhysicalHeapBackingKind::GpuUploadBar;
    case D3D12_HEAP_TYPE_UPLOAD:
        return PhysicalHeapBackingKind::UploadL0;
    case D3D12_HEAP_TYPE_READBACK:
        return PhysicalHeapBackingKind::ReadbackL0;
    case D3D12_HEAP_TYPE_CUSTOM:
        return (props.MemoryPoolPreference == D3D12_MEMORY_POOL_L1)
            ? PhysicalHeapBackingKind::CustomL1
            : PhysicalHeapBackingKind::CustomL0;
    default:
        return PhysicalHeapBackingKind::CustomL0;
    }
}

inline PhysicalMemoryPlace ClassifyHeapPlace(const D3D12_HEAP_PROPERTIES& props) noexcept
{
    if (props.Type == D3D12_HEAP_TYPE_DEFAULT ||
        props.Type == D3D12_HEAP_TYPE_GPU_UPLOAD) {
        return PhysicalMemoryPlace::Card;
    }
    if (props.Type == D3D12_HEAP_TYPE_CUSTOM &&
        props.MemoryPoolPreference == D3D12_MEMORY_POOL_L1) {
        return PhysicalMemoryPlace::Card;
    }
    return PhysicalMemoryPlace::Pc;
}

constexpr ResourceBudgetClass ClassifyPoolBudgetClass(PhysicalMemoryPool pool) noexcept
{
    switch (pool) {
    case PhysicalMemoryPool::Streamed:
    case PhysicalMemoryPool::Geometry:
        return ResourceBudgetClass::TitleDemand;
    case PhysicalMemoryPool::Copies:
    case PhysicalMemoryPool::Bind:
        return ResourceBudgetClass::Placeable;
    case PhysicalMemoryPool::Textures:
    case PhysicalMemoryPool::AliasPool:
    case PhysicalMemoryPool::RayTracing:
    case PhysicalMemoryPool::FedHeap:
    case PhysicalMemoryPool::Upload:
    case PhysicalMemoryPool::ReadBack:
    case PhysicalMemoryPool::Upscaler:
    case PhysicalMemoryPool::Diagnostics:
    default:
        return ResourceBudgetClass::Required;
    }
}

constexpr D3D12_RESIDENCY_PRIORITY ResidencyPriorityForPool(PhysicalMemoryPool pool) noexcept
{
    return ResidencyPriorityForClass(ClassifyPoolBudgetClass(pool));
}

// Priority is independent of the accounting class: all committed title textures
// still count as Required. Leave textures without GPU-write flags at OS defaults.
constexpr std::optional<D3D12_RESIDENCY_PRIORITY> ResidencyPriorityForCommittedTitleTexture(
    D3D12_RESOURCE_FLAGS flags) noexcept
{
    if ((flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0) {
        return D3D12_RESIDENCY_PRIORITY_HIGH;
    }
    if ((flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
        // D3D12 permits intermediate priority values. Rank compute-only targets
        // above ordinary textures but below graphics render/depth targets.
        return static_cast<D3D12_RESIDENCY_PRIORITY>(0x90000000u);
    }
    return std::nullopt;
}

constexpr const char* PhysicalMemoryPoolName(PhysicalMemoryPool pool) noexcept
{
    switch (pool) {
    case PhysicalMemoryPool::Streamed: return "streamed";
    case PhysicalMemoryPool::Textures: return "textures";
    case PhysicalMemoryPool::Copies: return "copies";
    case PhysicalMemoryPool::FedHeap: return "fed_heap";
    case PhysicalMemoryPool::Geometry: return "geometry";
    case PhysicalMemoryPool::RayTracing: return "ray_tracing";
    case PhysicalMemoryPool::Bind: return "bind";
    case PhysicalMemoryPool::Upscaler: return "upscaler";
    case PhysicalMemoryPool::Upload: return "upload";
    case PhysicalMemoryPool::ReadBack: return "read_back";
    case PhysicalMemoryPool::Diagnostics: return "diagnostics";
    case PhysicalMemoryPool::AliasPool: return "alias_pool";
    default: return "unknown";
    }
}

constexpr const char* ResourceBudgetClassName(ResourceBudgetClass cls) noexcept
{
    switch (cls) {
    case ResourceBudgetClass::Cache: return "cache";
    case ResourceBudgetClass::Placeable: return "placeable";
    case ResourceBudgetClass::TitleDemand: return "demand";
    case ResourceBudgetClass::Required: return "required";
    default: return "unknown";
    }
}

// Live resources in TitleDemand, Placeable, and Required are NEVER forcefully evicted.
// Only Class::Cache (unreferenced kept mip/texture caches + excess empty sub-heaps)
// may be reclaimed under memory pressure.
constexpr bool IsLiveResourceEvictionAllowed(ResourceBudgetClass cls) noexcept
{
    return cls == ResourceBudgetClass::Cache;
}

// Empty sub-allocator heaps are released when another spare empty heap already exists.
constexpr bool ShouldReleaseEmptySubHeap(size_t emptyHeapCount) noexcept
{
    return emptyHeapCount > 1u;
}

struct ResourceClassBreakdown {
    UINT64 cacheBytes = 0ull;
    UINT64 placeableBytes = 0ull;
    UINT64 titleDemandBytes = 0ull;
    UINT64 requiredBytes = 0ull;
    UINT64 unattributedCardBytes = 0ull;
};

// Two-sided signed comparison between DXGI segment usage and internal physical
// lease totals (A06), separating unattributed driver/cross-owner bytes, WDDM
// demotion or residency lag, and BAR GPU_UPLOAD vs GPU-only Bind/Card bytes.
struct DriverVsInternalDelta {
    UINT64 trackedCardBytes = 0ull;
    UINT64 trackedPcBytes = 0ull;
    UINT64 unattributedDriverCardBytes = 0ull;
    UINT64 demotedOrLagCardBytes = 0ull;
    UINT64 unattributedDriverNonLocalBytes = 0ull;
    UINT64 residentLagNonLocalBytes = 0ull;
    UINT64 pooledBarUploadCardBytes = 0ull;
    UINT64 taggedBarUploadCardBytes = 0ull;
    UINT64 taggedBarBindCardBytes = 0ull;
    UINT64 nonBarBindCardBytes = 0ull;
};

struct PhysicalAccountMetrics {
    UINT64 snapshotCalls = 0ull;
    UINT64 narrowReadCalls = 0ull;
    UINT64 liveTaggedEntities = 0ull;
    UINT64 peakTaggedEntities = 0ull;
    UINT64 lastPhysicalStorageId = 0ull;
    UINT64 peakCardTrackedBytes = 0ull;
    UINT64 peakPcTrackedBytes = 0ull;
    UINT64 peakLogicalSrvTextureBytes = 0ull;
    UINT64 peakKeptCacheBytes = 0ull;
    UINT64 peakStreamedHeapTotalBytes = 0ull;
    UINT64 peakStreamedHeapFreeBytes = 0ull;
    UINT64 barUploadTaggedBytes = 0ull;
    UINT64 peakBarUploadTaggedBytes = 0ull;
};

struct PhysicalMemorySnapshot {
    std::array<std::array<UINT64, kPhysicalPlaceCount>, kPhysicalPoolCount> poolBytes{};
    std::array<std::array<UINT64, kPhysicalPlaceCount>, kPhysicalConsumerCount> consumerBytes{};
    // Includes reusable spans in the placed texture parent heaps on Card.
    std::array<UINT64, kPhysicalPlaceCount> subHeapFreeBytes{};
    // Tagged heap capacity and allocator occupancy follow native lifetime.
    UINT64 streamedHeapTotalBytes = 0ull;
    UINT64 streamedHeapTakenBytes = 0ull;
    UINT64 streamedHeapFreeBytes = 0ull;
    // Unique hosted SRV cache bytes. These can drop before the native lease ends.
    UINT64 logicalSrvTextureBytes = 0ull;
    UINT64 keptCacheBytes = 0ull;
    UINT64 untaggedObjects = 0ull;
    UINT64 barUploadTaggedBytes = 0ull;
    UINT64 barBindTaggedBytes = 0ull;
    UINT64 liveTaggedEntities = 0ull;

    [[nodiscard]] UINT64 PoolBytes(
        PhysicalMemoryPool pool,
        PhysicalMemoryPlace place) const noexcept
    {
        const size_t p = static_cast<size_t>(pool);
        const size_t pl = static_cast<size_t>(place);
        if (p >= kPhysicalPoolCount || pl >= kPhysicalPlaceCount) {
            return 0ull;
        }
        return poolBytes[p][pl];
    }

    [[nodiscard]] UINT64 StreamedAllocationBytes(PhysicalMemoryPlace place) const noexcept
    {
        const UINT64 occupied = PoolBytes(PhysicalMemoryPool::Streamed, place);
        return place == PhysicalMemoryPlace::Card
            ? SatAddU64(occupied, streamedHeapFreeBytes)
            : occupied;
    }

    [[nodiscard]] UINT64 ConsumerBytes(
        PhysicalBackingConsumer consumer,
        PhysicalMemoryPlace place) const noexcept
    {
        const size_t c = static_cast<size_t>(consumer);
        const size_t pl = static_cast<size_t>(place);
        if (c >= kPhysicalConsumerCount || pl >= kPhysicalPlaceCount) {
            return 0ull;
        }
        return consumerBytes[c][pl];
    }

    // Tracked allocations at `place`, including all unused parent heap capacity.
    [[nodiscard]] UINT64 TotalBytes(PhysicalMemoryPlace place) const noexcept
    {
        const size_t pl = static_cast<size_t>(place);
        if (pl >= kPhysicalPlaceCount) {
            return 0ull;
        }
        UINT64 total = subHeapFreeBytes[pl];
        for (size_t p = 0u; p < kPhysicalPoolCount; ++p) {
            total = SatAddU64(total, poolBytes[p][pl]);
        }
        return total;
    }

    // Computes the 4-class accounting breakdown for Card-resident memory.
    [[nodiscard]] ResourceClassBreakdown ComputeCardClassBreakdown(
        UINT64 dxgiLocalUsedBytes) const noexcept
    {
        std::array<UINT64, kResourceBudgetClassCount> by{};
        for (size_t p = 0u; p < kPhysicalPoolCount; ++p) {
            const auto pool = static_cast<PhysicalMemoryPool>(p);
            const auto cls = static_cast<size_t>(ClassifyPoolBudgetClass(pool));
            by[cls] = SatAddU64(by[cls], poolBytes[p][static_cast<size_t>(PhysicalMemoryPlace::Card)]);
        }
        // Kept mip/texture caches live inside Pool::Streamed (TitleDemand) while held,
        // and are reclassified into Class::Cache together with sub-heap free space.
        const UINT64 streamedCard =
            poolBytes[static_cast<size_t>(PhysicalMemoryPool::Streamed)]
                     [static_cast<size_t>(PhysicalMemoryPlace::Card)];
        const UINT64 kept = (std::min)(keptCacheBytes, streamedCard);
        by[static_cast<size_t>(ResourceBudgetClass::TitleDemand)] =
            SatSubU64(by[static_cast<size_t>(ResourceBudgetClass::TitleDemand)], kept);
        by[static_cast<size_t>(ResourceBudgetClass::Cache)] = SatAddU64(
            by[static_cast<size_t>(ResourceBudgetClass::Cache)],
            SatAddU64(kept, subHeapFreeBytes[static_cast<size_t>(PhysicalMemoryPlace::Card)]));

        const UINT64 named = SatAddU64(
            SatAddU64(by[0u], by[1u]),
            SatAddU64(by[2u], by[3u]));
        const UINT64 unattributed = SatSubU64(dxgiLocalUsedBytes, named);
        by[static_cast<size_t>(ResourceBudgetClass::Required)] =
            SatAddU64(by[static_cast<size_t>(ResourceBudgetClass::Required)], unattributed);

        ResourceClassBreakdown out{};
        out.cacheBytes = by[static_cast<size_t>(ResourceBudgetClass::Cache)];
        out.placeableBytes = by[static_cast<size_t>(ResourceBudgetClass::Placeable)];
        out.titleDemandBytes = by[static_cast<size_t>(ResourceBudgetClass::TitleDemand)];
        out.requiredBytes = by[static_cast<size_t>(ResourceBudgetClass::Required)];
        out.unattributedCardBytes = unattributed;
        return out;
    }

    [[nodiscard]] DriverVsInternalDelta ComputeDriverVsInternalDelta(
        UINT64 dxgiLocalUsedBytes,
        UINT64 dxgiNonLocalUsedBytes,
        UINT64 pooledBarUploadCardBytes = 0ull) const noexcept
    {
        const UINT64 cardTracked = TotalBytes(PhysicalMemoryPlace::Card);
        const UINT64 pcTracked = TotalBytes(PhysicalMemoryPlace::Pc);
        const UINT64 bindCard = PoolBytes(PhysicalMemoryPool::Bind, PhysicalMemoryPlace::Card);
        const UINT64 bindBarCard = SatAddU64(pooledBarUploadCardBytes, barBindTaggedBytes);
        DriverVsInternalDelta out{};
        out.trackedCardBytes = cardTracked;
        out.trackedPcBytes = pcTracked;
        out.unattributedDriverCardBytes = SatSubU64(dxgiLocalUsedBytes, cardTracked);
        out.demotedOrLagCardBytes = SatSubU64(cardTracked, dxgiLocalUsedBytes);
        out.unattributedDriverNonLocalBytes = SatSubU64(dxgiNonLocalUsedBytes, pcTracked);
        out.residentLagNonLocalBytes = SatSubU64(pcTracked, dxgiNonLocalUsedBytes);
        out.pooledBarUploadCardBytes = pooledBarUploadCardBytes;
        out.taggedBarUploadCardBytes = barUploadTaggedBytes;
        out.taggedBarBindCardBytes = barBindTaggedBytes;
        out.nonBarBindCardBytes = SatSubU64(bindCard, (std::min)(bindCard, bindBarCard));
        return out;
    }
};

// Unified card memory figures and derived single-target budget policy.
struct CardBudgetFigures {
    static constexpr UINT64 kMarginMinBytes = 256ull * kMiB;
    static constexpr UINT64 kReserveMinBytes = 256ull * kMiB;
    static constexpr UINT64 kReserveMaxBytes = 1024ull * kMiB;
    static constexpr UINT64 kKeptCacheMinBytes = 128ull * kMiB;
    static constexpr UINT64 kKeptCacheMaxBytes = 512ull * kMiB;
    static constexpr UINT64 kAliasShareUnderBytes = 10ull * kGiB;

    bool valid = false;
    bool hasTargetOverride = false;
    UINT64 budgetBytes = 0ull;         // Effective budget: min(system, override) when override > 0
    UINT64 systemBudgetBytes = 0ull;   // System DXGI local budget (or adapter dedicated fallback)
    UINT64 usedBytes = 0ull;           // System DXGI local usage (or tracked card fallback)
    UINT64 nonLocalBudgetBytes = 0ull; // DXGI non-local budget (0 on UMA)
    UINT64 nonLocalUsedBytes = 0ull;   // DXGI non-local usage (0 on UMA)
    UINT64 targetOverrideBytes = 0ull; // Optional env/API target override (0 = derived formula)

    // Unified target = budget - max(budget / 16, 256 MiB), env/API overrideable.
    [[nodiscard]] UINT64 TargetBytes() const noexcept
    {
        if (!valid || budgetBytes == 0ull) {
            return 0ull;
        }
        if (hasTargetOverride && targetOverrideBytes > 0ull) {
            return (std::min)(targetOverrideBytes, budgetBytes);
        }
        const UINT64 margin = (std::max)(budgetBytes / 16ull, kMarginMinBytes);
        return SatSubU64(budgetBytes, margin);
    }

    // Free space reserve kept ahead of streaming heaps: clamp(budget / 16, 256..1024 MiB).
    [[nodiscard]] UINT64 ReserveBytes() const noexcept
    {
        if (!valid || budgetBytes == 0ull) {
            return 0ull;
        }
        return ClampU64(budgetBytes / 16ull, kReserveMinBytes, kReserveMaxBytes);
    }

    // Class::Cache unreferenced kept mip/texture cap: clamp(target / 24, 128..512 MiB)
    // unless overridden by explicitOverrideBytes (> 0).
    [[nodiscard]] UINT64 KeptCacheLimitBytes(UINT64 explicitOverrideBytes = 0ull) const noexcept
    {
        if (!valid || budgetBytes == 0ull) {
            return 0ull;
        }
        if (explicitOverrideBytes > 0ull) {
            return explicitOverrideBytes;
        }
        const UINT64 target = TargetBytes();
        return ClampU64(target / 24ull, kKeptCacheMinBytes, kKeptCacheMaxBytes);
    }

    // Class::Cache pressure reclaim ask: sat_sub(used + reserve, target).
    [[nodiscard]] UINT64 CacheReclaimAskBytes() const noexcept
    {
        if (!valid) {
            return 0ull;
        }
        return SatSubU64(SatAddU64(usedBytes, ReserveBytes()), TargetBytes());
    }

    // Class::Placeable (Copies, Bind) L1 placement limit: 80% of budget.
    [[nodiscard]] UINT64 PlaceableL1LimitBytes() const noexcept
    {
        if (!valid) {
            return 0ull;
        }
        return (budgetBytes / 10ull) * 8ull;
    }

    [[nodiscard]] bool IsOverTarget() const noexcept
    {
        return valid && usedBytes > TargetBytes();
    }

    [[nodiscard]] bool IsVramTight() const noexcept
    {
        return valid && SatAddU64(usedBytes, ReserveBytes()) >= TargetBytes();
    }
};

// Actionable Class::Cache trim decision for kept mip/texture caches and empty sub-heaps.
struct CacheTrimDecision {
    UINT64 keptCapBytes = 0ull;       // clamp(target / 24, 128..512 MiB) or override
    UINT64 totalDropBytes = 0ull;     // kept bytes to drop (strictly unreferenced kept cache)
    UINT64 targetKeptBytes = 0ull;    // desired kept bytes after trimming
    bool shouldTrimKept = false;
    bool shouldReleaseEmptySubHeaps = false;
};

struct BudgetEventCounters {
    UINT64 looks = 0ull;
    UINT64 looksOverTarget = 0ull;
    UINT64 looksOverBudget = 0ull;
    UINT64 overTargetMs = 0ull;
    UINT64 overBudgetMs = 0ull;
    UINT64 keptDroppedCount = 0ull;
    UINT64 keptDroppedBytes = 0ull;
    UINT64 residencyPriorityApplied = 0ull;
    UINT64 residencyPriorityFailed = 0ull;
    UINT64 streamGrowthRejections = 0ull;
};

// Lock-free atomic physical memory account (instance-scoped via shared_ptr
// for test isolation and safe COM tag teardown).
class PhysicalMemoryAccount final {
public:
    PhysicalMemoryAccount() noexcept = default;
    ~PhysicalMemoryAccount() noexcept = default;

    PhysicalMemoryAccount(const PhysicalMemoryAccount&) = delete;
    PhysicalMemoryAccount& operator=(const PhysicalMemoryAccount&) = delete;

    void AddPoolBytes(
        PhysicalMemoryPool pool,
        PhysicalMemoryPlace place,
        UINT64 bytes) noexcept
    {
        const size_t p = static_cast<size_t>(pool);
        const size_t pl = static_cast<size_t>(place);
        if (bytes == 0ull || p >= kPhysicalPoolCount || pl >= kPhysicalPlaceCount) {
            return;
        }
        AtomicSatAdd(poolBytes_[p][pl], bytes);
    }

    void SubPoolBytes(
        PhysicalMemoryPool pool,
        PhysicalMemoryPlace place,
        UINT64 bytes) noexcept
    {
        const size_t p = static_cast<size_t>(pool);
        const size_t pl = static_cast<size_t>(place);
        if (bytes == 0ull || p >= kPhysicalPoolCount || pl >= kPhysicalPlaceCount) {
            return;
        }
        AtomicSatSub(poolBytes_[p][pl], bytes);
    }

    [[nodiscard]] UINT64 PoolBytes(
        PhysicalMemoryPool pool,
        PhysicalMemoryPlace place) const noexcept
    {
        narrowReadCalls_.fetch_add(1ull, std::memory_order_relaxed);
        return PeekPoolBytes(pool, place);
    }

    // Non-perturbing observer read for A06 instrumentation.
    [[nodiscard]] UINT64 PeekPoolBytes(
        PhysicalMemoryPool pool,
        PhysicalMemoryPlace place) const noexcept
    {
        const size_t p = static_cast<size_t>(pool);
        const size_t pl = static_cast<size_t>(place);
        if (p >= kPhysicalPoolCount || pl >= kPhysicalPlaceCount) {
            return 0ull;
        }
        return poolBytes_[p][pl].load(std::memory_order_acquire);
    }

    // Non-perturbing observer read of owner streamed parent-heap free slack.
    [[nodiscard]] UINT64 PeekStreamedHeapFreeBytes() const noexcept
    {
        const UINT64 total = streamedHeapTotal_.load(std::memory_order_relaxed);
        const UINT64 taken = (std::min)(total, streamedHeapTaken_.load(std::memory_order_relaxed));
        return total - taken;
    }

    void AddConsumerBytes(
        PhysicalBackingConsumer consumer,
        PhysicalMemoryPlace place,
        UINT64 bytes) noexcept
    {
        const size_t c = static_cast<size_t>(consumer);
        const size_t pl = static_cast<size_t>(place);
        if (bytes == 0ull || consumer == PhysicalBackingConsumer::Unspecified ||
            c >= kPhysicalConsumerCount || pl >= kPhysicalPlaceCount) {
            return;
        }
        AtomicSatAdd(consumerBytes_[c][pl], bytes);
    }

    void SubConsumerBytes(
        PhysicalBackingConsumer consumer,
        PhysicalMemoryPlace place,
        UINT64 bytes) noexcept
    {
        const size_t c = static_cast<size_t>(consumer);
        const size_t pl = static_cast<size_t>(place);
        if (bytes == 0ull || consumer == PhysicalBackingConsumer::Unspecified ||
            c >= kPhysicalConsumerCount || pl >= kPhysicalPlaceCount) {
            return;
        }
        AtomicSatSub(consumerBytes_[c][pl], bytes);
    }

    [[nodiscard]] UINT64 ConsumerBytes(
        PhysicalBackingConsumer consumer,
        PhysicalMemoryPlace place) const noexcept
    {
        narrowReadCalls_.fetch_add(1ull, std::memory_order_relaxed);
        const size_t c = static_cast<size_t>(consumer);
        const size_t pl = static_cast<size_t>(place);
        if (c >= kPhysicalConsumerCount || pl >= kPhysicalPlaceCount) {
            return 0ull;
        }
        return consumerBytes_[c][pl].load(std::memory_order_acquire);
    }

    void RecordSubHeapPieceAlloc(
        PhysicalMemoryPool pool,
        PhysicalMemoryPlace place,
        UINT64 bytes) noexcept
    {
        const size_t pl = static_cast<size_t>(place);
        if (bytes == 0ull || pl >= kPhysicalPlaceCount) {
            return;
        }
        AddPoolBytes(pool, place, bytes);
        AtomicSatAdd(subHeapUsed_[pl], bytes);
    }

    void RecordSubHeapPieceFree(
        PhysicalMemoryPool pool,
        PhysicalMemoryPlace place,
        UINT64 bytes) noexcept
    {
        const size_t pl = static_cast<size_t>(place);
        if (bytes == 0ull || pl >= kPhysicalPlaceCount) {
            return;
        }
        SubPoolBytes(pool, place, bytes);
        AtomicSatSub(subHeapUsed_[pl], bytes);
    }

    // TagStreamedSubHeap credits the parent ID3D12Heap through its COM lifetime.
    // The allocator reserves and releases spans on the same account. Snapshot splits
    // that capacity into occupied spans and free space using one sampled occupancy.
    // RecordStreamedHeapAlloc/Free stay private on mainline (lease tag and
    // PhysicalMemoryAccountTestAccess only); the A06 peak update lives in the
    // private definitions below.
    void ReserveStreamedHeapSpan(UINT64 bytes) noexcept
    {
        if (bytes != 0ull) {
            AtomicSatAdd(streamedHeapTaken_, bytes);
        }
    }

    void ReleaseStreamedHeapSpan(UINT64 bytes) noexcept
    {
        if (bytes != 0ull) {
            AtomicSatSub(streamedHeapTaken_, bytes);
        }
    }

    void AddLogicalSrvTextureBytes(UINT64 bytes) noexcept
    {
        if (bytes == 0ull) {
            return;
        }
        const UINT64 cur = AtomicSatAddFetch(logicalSrvTextureBytes_, bytes);
        AtomicMaxU64(peakLogicalSrvTextureBytes_, cur);
    }

    void SubLogicalSrvTextureBytes(UINT64 bytes) noexcept
    {
        AtomicSatSub(logicalSrvTextureBytes_, bytes);
    }

    [[nodiscard]] UINT64 LogicalSrvTextureBytes() const noexcept
    {
        narrowReadCalls_.fetch_add(1ull, std::memory_order_relaxed);
        return logicalSrvTextureBytes_.load(std::memory_order_acquire);
    }

    void SetKeptCacheBytes(UINT64 bytes) noexcept
    {
        keptCacheBytes_.store(bytes, std::memory_order_release);
        AtomicMaxU64(peakKeptCacheBytes_, bytes);
    }

    [[nodiscard]] UINT64 KeptCacheBytes() const noexcept
    {
        narrowReadCalls_.fetch_add(1ull, std::memory_order_relaxed);
        return keptCacheBytes_.load(std::memory_order_acquire);
    }

    [[nodiscard]] UINT64 StreamedHeapTotalBytes() const noexcept
    {
        narrowReadCalls_.fetch_add(1ull, std::memory_order_relaxed);
        return streamedHeapTotal_.load(std::memory_order_acquire);
    }

    [[nodiscard]] UINT64 StreamedAllocationBytes(PhysicalMemoryPlace place) const noexcept
    {
        const UINT64 committed = PoolBytes(PhysicalMemoryPool::Streamed, place);
        return place == PhysicalMemoryPlace::Card
            ? SatAddU64(committed, StreamedHeapTotalBytes())
            : committed;
    }

    // RecordUntaggedObject stays private on mainline (lease tag only).
    [[nodiscard]] UINT64 AllocatePhysicalTagId() noexcept
    {
        return nextPhysicalStorageId_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    }

    void NoteTaggedEntityCredit(
        PhysicalMemoryPool pool,
        PhysicalHeapBackingKind backingKind,
        UINT64 bytes) noexcept
    {
        const UINT64 live = liveTaggedEntities_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
        AtomicMaxU64(peakTaggedEntities_, live);
        if (backingKind == PhysicalHeapBackingKind::GpuUploadBar && bytes > 0ull) {
            const UINT64 curBar = AtomicSatAddFetch(barUploadTaggedBytes_, bytes);
            AtomicMaxU64(peakBarUploadTaggedBytes_, curBar);
            if (pool == PhysicalMemoryPool::Bind) {
                AtomicSatAdd(barBindTaggedBytes_, bytes);
            }
        }
    }

    void NoteTaggedEntityDebit(
        PhysicalMemoryPool pool,
        PhysicalHeapBackingKind backingKind,
        UINT64 bytes) noexcept
    {
        AtomicSatSub(liveTaggedEntities_, 1ull);
        if (backingKind == PhysicalHeapBackingKind::GpuUploadBar && bytes > 0ull) {
            AtomicSatSub(barUploadTaggedBytes_, bytes);
            if (pool == PhysicalMemoryPool::Bind) {
                AtomicSatSub(barBindTaggedBytes_, bytes);
            }
        }
    }

    [[nodiscard]] PhysicalAccountMetrics SnapshotAccountMetrics(bool resetCallCounters = false) const noexcept
    {
        const auto readOrSwap = [resetCallCounters](std::atomic<UINT64>& c) noexcept -> UINT64 {
            return resetCallCounters ? c.exchange(0ull, std::memory_order_relaxed)
                                     : c.load(std::memory_order_relaxed);
        };
        PhysicalAccountMetrics out{};
        out.snapshotCalls = readOrSwap(snapshotCalls_);
        out.narrowReadCalls = readOrSwap(narrowReadCalls_);
        out.liveTaggedEntities = liveTaggedEntities_.load(std::memory_order_relaxed);
        out.peakTaggedEntities = peakTaggedEntities_.load(std::memory_order_relaxed);
        out.lastPhysicalStorageId = nextPhysicalStorageId_.load(std::memory_order_relaxed);
        out.peakCardTrackedBytes = peakCardTrackedBytes_.load(std::memory_order_relaxed);
        out.peakPcTrackedBytes = peakPcTrackedBytes_.load(std::memory_order_relaxed);
        out.peakLogicalSrvTextureBytes = peakLogicalSrvTextureBytes_.load(std::memory_order_relaxed);
        out.peakKeptCacheBytes = peakKeptCacheBytes_.load(std::memory_order_relaxed);
        out.peakStreamedHeapTotalBytes = peakStreamedHeapTotalBytes_.load(std::memory_order_relaxed);
        out.peakStreamedHeapFreeBytes = peakStreamedHeapFreeBytes_.load(std::memory_order_relaxed);
        out.barUploadTaggedBytes = barUploadTaggedBytes_.load(std::memory_order_relaxed);
        out.peakBarUploadTaggedBytes = peakBarUploadTaggedBytes_.load(std::memory_order_relaxed);
        return out;
    }

    [[nodiscard]] PhysicalMemorySnapshot Snapshot(bool countCall = true) const noexcept
    {
        if (countCall) {
            snapshotCalls_.fetch_add(1ull, std::memory_order_relaxed);
        }
        PhysicalMemorySnapshot out{};
        for (size_t p = 0u; p < kPhysicalPoolCount; ++p) {
            for (size_t pl = 0u; pl < kPhysicalPlaceCount; ++pl) {
                out.poolBytes[p][pl] = poolBytes_[p][pl].load(std::memory_order_relaxed);
            }
        }
        for (size_t c = 0u; c < kPhysicalConsumerCount; ++c) {
            for (size_t pl = 0u; pl < kPhysicalPlaceCount; ++pl) {
                out.consumerBytes[c][pl] = consumerBytes_[c][pl].load(std::memory_order_relaxed);
            }
        }
        for (size_t pl = 0u; pl < kPhysicalPlaceCount; ++pl) {
            const UINT64 subHeapTotal = subHeapTotal_[pl].load(std::memory_order_relaxed);
            const UINT64 subHeapUsed = subHeapUsed_[pl].load(std::memory_order_relaxed);
            out.subHeapFreeBytes[pl] = SatSubU64(subHeapTotal, subHeapUsed);
        }
        out.streamedHeapTotalBytes = streamedHeapTotal_.load(std::memory_order_relaxed);
        const UINT64 taken = streamedHeapTaken_.load(std::memory_order_relaxed);
        // Best-effort sampling during concurrent heap creation/destruction.
        out.streamedHeapTakenBytes = (std::min)(out.streamedHeapTotalBytes, taken);
        out.streamedHeapFreeBytes = out.streamedHeapTotalBytes - out.streamedHeapTakenBytes;

        // Committed textures already contribute via their native leases. Add the
        // placed parent capacity exactly once, split between Streamed and free.
        constexpr size_t card = static_cast<size_t>(PhysicalMemoryPlace::Card);
        constexpr size_t streamed = static_cast<size_t>(PhysicalMemoryPool::Streamed);
        out.poolBytes[streamed][card] = SatAddU64(
            out.poolBytes[streamed][card], out.streamedHeapTakenBytes);
        out.subHeapFreeBytes[card] = SatAddU64(
            out.subHeapFreeBytes[card], out.streamedHeapFreeBytes);
        out.logicalSrvTextureBytes = logicalSrvTextureBytes_.load(std::memory_order_relaxed);
        out.keptCacheBytes = keptCacheBytes_.load(std::memory_order_relaxed);
        out.untaggedObjects = untaggedObjects_.load(std::memory_order_relaxed);
        out.barUploadTaggedBytes = barUploadTaggedBytes_.load(std::memory_order_relaxed);
        out.barBindTaggedBytes = barBindTaggedBytes_.load(std::memory_order_relaxed);
        out.liveTaggedEntities = liveTaggedEntities_.load(std::memory_order_relaxed);
        AtomicMaxU64(peakCardTrackedBytes_, out.TotalBytes(PhysicalMemoryPlace::Card));
        AtomicMaxU64(peakPcTrackedBytes_, out.TotalBytes(PhysicalMemoryPlace::Pc));
        AtomicMaxU64(peakLogicalSrvTextureBytes_, out.logicalSrvTextureBytes);
        AtomicMaxU64(peakKeptCacheBytes_, out.keptCacheBytes);
        AtomicMaxU64(peakStreamedHeapTotalBytes_, out.streamedHeapTotalBytes);
        AtomicMaxU64(peakStreamedHeapFreeBytes_, out.streamedHeapFreeBytes);
        return out;
    }

private:
    friend class PhysicalAllocationLeaseTag;
    friend struct PhysicalMemoryAccountTestAccess;

    // General sub-allocated heaps (e.g. buffer piece heaps, sparse chunk heaps).
    void RecordSubHeapAlloc(PhysicalMemoryPlace place, UINT64 bytes) noexcept
    {
        const size_t pl = static_cast<size_t>(place);
        if (bytes == 0ull || pl >= kPhysicalPlaceCount) {
            return;
        }
        AtomicSatAdd(subHeapTotal_[pl], bytes);
    }

    void RecordSubHeapFree(PhysicalMemoryPlace place, UINT64 bytes) noexcept
    {
        const size_t pl = static_cast<size_t>(place);
        if (bytes == 0ull || pl >= kPhysicalPlaceCount) {
            return;
        }
        AtomicSatSub(subHeapTotal_[pl], bytes);
    }

    void RecordStreamedHeapAlloc(UINT64 bytes) noexcept
    {
        if (bytes == 0ull) {
            return;
        }
        const UINT64 cur = AtomicSatAddFetch(streamedHeapTotal_, bytes);
        AtomicMaxU64(peakStreamedHeapTotalBytes_, cur);
    }

    void RecordStreamedHeapFree(UINT64 bytes) noexcept
    {
        if (bytes == 0ull) {
            return;
        }
        AtomicSatSub(streamedHeapTotal_, bytes);
    }

    void RecordUntaggedObject() noexcept
    {
        untaggedObjects_.fetch_add(1ull, std::memory_order_relaxed);
    }

    static UINT64 AtomicSatAddFetch(std::atomic<UINT64>& c, UINT64 delta) noexcept
    {
        UINT64 cur = c.load(std::memory_order_relaxed);
        for (;;) {
            const UINT64 next = SatAddU64(cur, delta);
            if (c.compare_exchange_weak(
                    cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return next;
            }
        }
    }

    static void AtomicMaxU64(std::atomic<UINT64>& c, UINT64 candidate) noexcept
    {
        UINT64 cur = c.load(std::memory_order_relaxed);
        while (candidate > cur &&
               !c.compare_exchange_weak(
                   cur, candidate, std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
    }

    static void AtomicSatAdd(std::atomic<UINT64>& c, UINT64 delta) noexcept
    {
        UINT64 cur = c.load(std::memory_order_relaxed);
        for (;;) {
            const UINT64 next = SatAddU64(cur, delta);
            if (c.compare_exchange_weak(
                    cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    static void AtomicSatSub(std::atomic<UINT64>& c, UINT64 delta) noexcept
    {
        UINT64 cur = c.load(std::memory_order_relaxed);
        for (;;) {
            const UINT64 next = SatSubU64(cur, delta);
            if (c.compare_exchange_weak(
                    cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    std::array<std::array<std::atomic<UINT64>, kPhysicalPlaceCount>, kPhysicalPoolCount>
        poolBytes_{};
    std::array<std::array<std::atomic<UINT64>, kPhysicalPlaceCount>, kPhysicalConsumerCount>
        consumerBytes_{};
    std::array<std::atomic<UINT64>, kPhysicalPlaceCount> subHeapTotal_{};
    std::array<std::atomic<UINT64>, kPhysicalPlaceCount> subHeapUsed_{};
    std::atomic<UINT64> streamedHeapTotal_{0ull};
    std::atomic<UINT64> streamedHeapTaken_{0ull};
    std::atomic<UINT64> logicalSrvTextureBytes_{0ull};
    std::atomic<UINT64> keptCacheBytes_{0ull};
    std::atomic<UINT64> untaggedObjects_{0ull};
    mutable std::atomic<UINT64> snapshotCalls_{0ull};
    mutable std::atomic<UINT64> narrowReadCalls_{0ull};
    std::atomic<UINT64> nextPhysicalStorageId_{0ull};
    std::atomic<UINT64> liveTaggedEntities_{0ull};
    mutable std::atomic<UINT64> peakTaggedEntities_{0ull};
    std::atomic<UINT64> barUploadTaggedBytes_{0ull};
    std::atomic<UINT64> barBindTaggedBytes_{0ull};
    mutable std::atomic<UINT64> peakBarUploadTaggedBytes_{0ull};
    mutable std::atomic<UINT64> peakCardTrackedBytes_{0ull};
    mutable std::atomic<UINT64> peakPcTrackedBytes_{0ull};
    mutable std::atomic<UINT64> peakLogicalSrvTextureBytes_{0ull};
    mutable std::atomic<UINT64> peakKeptCacheBytes_{0ull};
    mutable std::atomic<UINT64> peakStreamedHeapTotalBytes_{0ull};
    mutable std::atomic<UINT64> peakStreamedHeapFreeBytes_{0ull};
};

// Test-only access to the streamed-heap accounting entries that have no
// production readers outside the COM lease tag in this header.
struct PhysicalMemoryAccountTestAccess {
    static void RecordStreamedHeapAlloc(PhysicalMemoryAccount& account, UINT64 bytes) noexcept
    {
        account.RecordStreamedHeapAlloc(bytes);
    }

    static void RecordStreamedHeapFree(PhysicalMemoryAccount& account, UINT64 bytes) noexcept
    {
        account.RecordStreamedHeapFree(bytes);
    }
};

// Minimal lock-free COM private-data lease tag attached to committed ID3D12Resources
// and ID3D12Heaps via SetPrivateDataInterface.
// Bytes are credited immediately on attach and subtracted automatically when D3D12
// destroys the underlying native object -- no release path needs to know about it.
class PhysicalAllocationLeaseTag final : public IUnknown {
public:
    static constexpr GUID kLeaseTagGuid = {
        0x2b7e41c9u, 0xd305u, 0x4a86u,
        {0xb1u, 0xf2u, 0x6cu, 0x0eu, 0x93u, 0xa5u, 0xd7u, 0x1bu}};

    enum class TagKind : uint8_t {
        PoolObject = 0u,
        GeneralSubHeap = 1u,
        StreamedSubHeap = 2u,
    };

    struct LeaseTagInfo {
        UINT64 physicalStorageId = 0ull;
        UINT64 bytes = 0ull;
        TagKind kind = TagKind::PoolObject;
        PhysicalMemoryPool pool = PhysicalMemoryPool::Count;
        PhysicalMemoryPlace place = PhysicalMemoryPlace::Card;
        PhysicalBackingConsumer consumer = PhysicalBackingConsumer::Unspecified;
        PhysicalHeapBackingKind backingKind = PhysicalHeapBackingKind::DefaultL1;
        const PhysicalMemoryAccount* account = nullptr;
    };

    [[nodiscard]] static bool TryGetLeaseTagInfo(
        ID3D12Object* object,
        LeaseTagInfo& outInfo) noexcept
    {
        outInfo = {};
        if (!object) {
            return false;
        }
        IUnknown* existing = nullptr;
        UINT size = sizeof(existing);
        if (FAILED(object->GetPrivateData(kLeaseTagGuid, &size, &existing)) ||
            !existing || size != sizeof(existing)) {
            if (existing) {
                existing->Release();
            }
            return false;
        }
        const auto* tag = static_cast<const PhysicalAllocationLeaseTag*>(existing);
        outInfo.physicalStorageId = tag->physicalStorageId_;
        outInfo.bytes = tag->bytes_;
        outInfo.kind = tag->kind_;
        outInfo.pool = tag->pool_;
        outInfo.place = tag->place_;
        outInfo.consumer = tag->consumer_;
        outInfo.backingKind = tag->backingKind_;
        outInfo.account = tag->account_.get();
        existing->Release();
        return true;
    }

    [[nodiscard]] static bool HasLeaseTag(ID3D12Object* object) noexcept
    {
        if (!object) {
            return false;
        }
        IUnknown* existing = nullptr;
        UINT size = sizeof(existing);
        if (FAILED(object->GetPrivateData(kLeaseTagGuid, &size, &existing)) || !existing) {
            return false;
        }
        existing->Release();
        return true;
    }

    static HRESULT TagCommittedResource(
        const std::shared_ptr<PhysicalMemoryAccount>& account,
        ID3D12Device* device,
        ID3D12Resource* resource,
        const D3D12_HEAP_PROPERTIES& heapProps,
        PhysicalMemoryPool pool,
        UINT64 knownBytes = 0ull,
        PhysicalBackingConsumer consumer = PhysicalBackingConsumer::Unspecified) noexcept
    {
        if (!account || !resource) {
            return E_INVALIDARG;
        }
        UINT64 bytes = knownBytes;
        if (bytes == 0ull) {
            bytes = GetCommittedAllocationBytes(device, resource->GetDesc());
            if (bytes == UINT64_MAX) {
                return E_INVALIDARG;
            }
        }
        if (bytes == 0ull) {
            return S_OK;
        }
        return AttachTag(
            account, resource, TagKind::PoolObject, pool, ClassifyHeapPlace(heapProps),
            consumer, ClassifyHeapBackingKind(heapProps), bytes);
    }

    static HRESULT TagCommittedResource(
        const std::shared_ptr<PhysicalMemoryAccount>& account,
        ID3D12Device* device,
        ID3D12Resource* resource,
        PhysicalMemoryPool pool,
        UINT64 knownBytes = 0ull,
        PhysicalBackingConsumer consumer = PhysicalBackingConsumer::Unspecified) noexcept
    {
        if (!account || !resource) {
            return E_INVALIDARG;
        }
        D3D12_HEAP_PROPERTIES props{};
        const HRESULT hr = resource->GetHeapProperties(&props, nullptr);
        if (FAILED(hr)) {
            return hr;
        }
        return TagCommittedResource(account, device, resource, props, pool, knownBytes, consumer);
    }

    static HRESULT TagWholeHeap(
        const std::shared_ptr<PhysicalMemoryAccount>& account,
        ID3D12Heap* heap,
        PhysicalMemoryPool pool,
        PhysicalBackingConsumer consumer = PhysicalBackingConsumer::Unspecified) noexcept
    {
        if (!account || !heap) {
            return E_INVALIDARG;
        }
        const D3D12_HEAP_DESC desc = heap->GetDesc();
        if (desc.SizeInBytes == 0ull) {
            return S_OK;
        }
        return AttachTag(
            account, heap, TagKind::PoolObject, pool,
            ClassifyHeapPlace(desc.Properties), consumer,
            ClassifyHeapBackingKind(desc.Properties), desc.SizeInBytes);
    }

    static HRESULT TagSubHeap(
        const std::shared_ptr<PhysicalMemoryAccount>& account,
        ID3D12Heap* heap,
        PhysicalMemoryPlace place,
        UINT64 knownBytes = 0ull,
        PhysicalBackingConsumer consumer = PhysicalBackingConsumer::Unspecified) noexcept
    {
        if (!account || !heap) {
            return E_INVALIDARG;
        }
        PhysicalHeapBackingKind backingKind = (place == PhysicalMemoryPlace::Card)
            ? PhysicalHeapBackingKind::DefaultL1
            : PhysicalHeapBackingKind::CustomL0;
        UINT64 bytes = knownBytes;
        if (bytes == 0ull) {
            const D3D12_HEAP_DESC desc = heap->GetDesc();
            bytes = desc.SizeInBytes;
            backingKind = ClassifyHeapBackingKind(desc.Properties);
        }
        if (bytes == 0ull) {
            return S_OK;
        }
        return AttachTag(
            account, heap, TagKind::GeneralSubHeap, PhysicalMemoryPool::Count, place,
            consumer, backingKind, bytes);
    }

    static HRESULT TagStreamedSubHeap(
        const std::shared_ptr<PhysicalMemoryAccount>& account,
        ID3D12Heap* heap,
        UINT64 knownBytes = 0ull,
        PhysicalBackingConsumer consumer = PhysicalBackingConsumer::StreamedTexture) noexcept
    {
        if (!account || !heap) {
            return E_INVALIDARG;
        }
        const UINT64 bytes = (knownBytes > 0ull) ? knownBytes : heap->GetDesc().SizeInBytes;
        if (bytes == 0ull) {
            return S_OK;
        }
        return AttachTag(
            account, heap, TagKind::StreamedSubHeap,
            PhysicalMemoryPool::Streamed, PhysicalMemoryPlace::Card, consumer,
            PhysicalHeapBackingKind::DefaultL1, bytes);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override
    {
        if (!out) {
            return E_POINTER;
        }
        *out = nullptr;
        if (!IsEqualIID(iid, __uuidof(IUnknown))) {
            return E_NOINTERFACE;
        }
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG left = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (left == 0u) {
            delete this;
        }
        return left;
    }

private:
    static HRESULT AttachTag(
        const std::shared_ptr<PhysicalMemoryAccount>& account,
        ID3D12Object* object,
        TagKind kind,
        PhysicalMemoryPool pool,
        PhysicalMemoryPlace place,
        PhysicalBackingConsumer consumer,
        PhysicalHeapBackingKind backingKind,
        UINT64 bytes) noexcept
    {
        auto* rawTag = new (std::nothrow) PhysicalAllocationLeaseTag(
            account, kind, pool, place, consumer, backingKind, bytes);
        if (!rawTag) {
            return E_OUTOFMEMORY;
        }
        Microsoft::WRL::ComPtr<IUnknown> unknown;
        unknown.Attach(rawTag);

        // Credit before attaching: D3D12 may release immediately on refusal, and
        // `unknown` destructor will subtract the bytes back automatically.
        rawTag->Credit();
        const HRESULT hr = object->SetPrivateDataInterface(kLeaseTagGuid, unknown.Get());
        if (FAILED(hr)) {
            account->RecordUntaggedObject();
            return hr;
        }
        return S_OK;
    }

    PhysicalAllocationLeaseTag(
        std::shared_ptr<PhysicalMemoryAccount> account,
        TagKind kind,
        PhysicalMemoryPool pool,
        PhysicalMemoryPlace place,
        PhysicalBackingConsumer consumer,
        PhysicalHeapBackingKind backingKind,
        UINT64 bytes) noexcept
        : account_(std::move(account))
        , kind_(kind)
        , pool_(pool)
        , place_(place)
        , consumer_(consumer)
        , backingKind_(backingKind)
        , bytes_(bytes)
    {}

    ~PhysicalAllocationLeaseTag() noexcept
    {
        if (!credited_ || !account_ || bytes_ == 0ull) {
            return;
        }
        switch (kind_) {
        case TagKind::PoolObject:
            account_->SubPoolBytes(pool_, place_, bytes_);
            break;
        case TagKind::GeneralSubHeap:
            account_->RecordSubHeapFree(place_, bytes_);
            break;
        case TagKind::StreamedSubHeap:
            account_->RecordStreamedHeapFree(bytes_);
            break;
        }
        if (consumer_ != PhysicalBackingConsumer::Unspecified) {
            account_->SubConsumerBytes(consumer_, place_, bytes_);
        }
        account_->NoteTaggedEntityDebit(pool_, backingKind_, bytes_);
    }

    void Credit() noexcept
    {
        if (credited_ || !account_ || bytes_ == 0ull) {
            return;
        }
        credited_ = true;
        physicalStorageId_ = account_->AllocatePhysicalTagId();
        account_->NoteTaggedEntityCredit(pool_, backingKind_, bytes_);
        switch (kind_) {
        case TagKind::PoolObject:
            account_->AddPoolBytes(pool_, place_, bytes_);
            break;
        case TagKind::GeneralSubHeap:
            account_->RecordSubHeapAlloc(place_, bytes_);
            break;
        case TagKind::StreamedSubHeap:
            account_->RecordStreamedHeapAlloc(bytes_);
            break;
        }
        if (consumer_ != PhysicalBackingConsumer::Unspecified) {
            account_->AddConsumerBytes(consumer_, place_, bytes_);
        }
    }

    std::atomic<ULONG> refs_{1u};
    std::shared_ptr<PhysicalMemoryAccount> account_;
    TagKind kind_ = TagKind::PoolObject;
    PhysicalMemoryPool pool_ = PhysicalMemoryPool::Count;
    PhysicalMemoryPlace place_ = PhysicalMemoryPlace::Card;
    PhysicalBackingConsumer consumer_ = PhysicalBackingConsumer::Unspecified;
    PhysicalHeapBackingKind backingKind_ = PhysicalHeapBackingKind::DefaultL1;
    bool credited_ = false;
    UINT64 physicalStorageId_ = 0ull;
    UINT64 bytes_ = 0ull;
};

}  // namespace pc_compat::physical_budget
