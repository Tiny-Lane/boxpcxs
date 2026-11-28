#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d12.h>
#include <dxgi1_4.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>

namespace pc_compat {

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

struct MemoryArchitecture {
    bool uma = false;
    bool cacheCoherentUma = false;
    uint32_t nodeIndex = 0;
    bool gpuUploadHeapSupported = false;
};

MemoryArchitecture QueryMemoryArchitecture(ID3D12Device* device, uint32_t nodeIndex = 0) noexcept;

inline constexpr uint64_t kDirectGpuUploadMaxBytes = 4ull * 1024ull * 1024ull;
inline constexpr uint64_t kDirectGpuUploadHeadroomPercent = 25ull;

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

// Opt in only for a CPU-produced buffer that the GPU reads. The producer writes
// into the mapped D3D12 resource itself. Existing CPU source pages use the copy path.
MemoryPlacement PlanScarlettMemory(MemoryUse use, MemoryArchitecture architecture,
                                  bool supportsUmaDirectUpload = false) noexcept;

MemoryUse ClassifyScarlettResourceUse(const ScarlettResourcePlacementRequest& request) noexcept;

[[nodiscard]] bool IsLazyGpuLandingEnabled() noexcept;

[[nodiscard]] bool ShouldDeferScarlettResourceLanding(const ScarlettResourcePlacementRequest& request) noexcept;

[[nodiscard]] bool IsScarlettResourceGpuWriteDomain(const ScarlettResourcePlacementRequest& request) noexcept;

uint64_t ComputeDynamicDirectGpuUploadLimit(uint64_t availableLocalUploadHeadroomBytes) noexcept;

bool CanUseDirectGpuUploadHeap(const ScarlettResourcePlacementRequest& request,
                               const MemoryArchitecture& architecture,
                               bool gpuUploadPolicyEnabled) noexcept;

MemoryPlacement PlanScarlettResourceMemory(const ScarlettResourcePlacementRequest& request,
                                           const MemoryArchitecture& architecture,
                                           bool gpuUploadPolicyEnabled) noexcept;

struct VideoMemorySample {
    uint64_t budgetBytes = 0;
    uint64_t usageBytes = 0;
};

using VideoMemoryQuery = bool (*)(void*, uint32_t, DXGI_MEMORY_SEGMENT_GROUP,
                                 VideoMemorySample&) noexcept;

bool QueryScarlettAdapterMemory(void* adapter3, uint32_t nodeIndex, DXGI_MEMORY_SEGMENT_GROUP group,
                               VideoMemorySample& sample) noexcept;

struct ScarlettMemorySample {
    std::optional<VideoMemorySample> local;
    std::optional<VideoMemorySample> nonLocal;
    uint64_t totalRamBytes = 0;
    uint64_t availableRamBytes = 0;
    uint32_t ramLoadPercent = 0;
};

struct MemoryUsage {
    uint64_t liveBytes = 0;
    uint64_t peakBytes = 0;
};

struct MemoryWatermark {
    uint64_t softBytes = 0;
    uint64_t hardBytes = 0;
};

struct ScarlettMemorySnapshot {
    static constexpr size_t kPoolCount = static_cast<size_t>(MemoryPool::Count);
    static constexpr size_t kDomainCount = static_cast<size_t>(MemoryDomain::Count);
    ScarlettMemorySample source;
    std::array<MemoryUsage, kDomainCount> domains{};
    std::array<MemoryUsage, kPoolCount> pools{};
    std::array<MemoryWatermark, kPoolCount> limits{};
    MemoryPressure pressure = MemoryPressure::None;
};

std::string FormatScarlettMemoryTelemetry(const ScarlettMemorySnapshot& snapshot);

class ScarlettMemoryDomains {
public:
    struct Adapter {
        MemoryArchitecture architecture;
        uint64_t dedicatedBytes = 0;
        uint64_t sharedBytes = 0;
        VideoMemoryQuery query = nullptr;
        // The callback runs under the controller lock. It must not reenter
        // the controller, and its context must outlive the controller.
        void* context = nullptr;
    };

    class Reservation {
    public:
        Reservation(Reservation&& other) noexcept;
        Reservation& operator=(Reservation&& other) noexcept;
        ~Reservation();

    private:
        friend class ScarlettMemoryDomains;
        Reservation(ScarlettMemoryDomains& owner, MemoryPlacement placement,
                    uint64_t primaryBytes, uint64_t transferBytes) noexcept;
        void Release() noexcept;

        ScarlettMemoryDomains* owner_;
        MemoryPlacement placement_;
        uint64_t primaryBytes_;
        uint64_t transferBytes_;
    };

    explicit ScarlettMemoryDomains(Adapter adapter);

    // Refresh at a frame or allocator boundary. The injected sample uses the
    // same accounting path as the DXGI and GlobalMemoryStatusEx queries.
    void Refresh();
    void UpdateSample(ScarlettMemorySample sample);

    MemoryPlacement Plan(MemoryUse use, bool supportsUmaDirectUpload = false) const noexcept;
    // Use committed footprint bytes. transferBytes is the actual total of
    // upload and readback storage, or zero when a separately charged ring is reused.
    // The controller must outlive every reservation it issues.
    std::optional<Reservation> TryReserve(MemoryUse use, uint64_t primaryBytes,
                                          uint64_t transferBytes = 0,
                                          bool supportsUmaDirectUpload = false);
    [[nodiscard]] MemoryUsage ReadDomainUsage(MemoryDomain domain) const noexcept;
    [[nodiscard]] uint64_t AvailableLocalUploadHeadroomBytes() const noexcept;
    [[nodiscard]] ScarlettMemorySnapshot Snapshot() const;

private:
    using PoolBytes = std::array<uint64_t, ScarlettMemorySnapshot::kPoolCount>;

    struct Counters {
        std::atomic<uint64_t> live{0};
        std::atomic<uint64_t> peak{0};

        MemoryUsage Read() const noexcept;
        void Set(uint64_t bytes) noexcept;
    };

    void UpdateSampleLocked(ScarlettMemorySample sample);
    void Release(MemoryPlacement placement, uint64_t primaryBytes, uint64_t transferBytes) noexcept;
    PoolBytes ReadPoolBytes() const noexcept;
    ScarlettMemorySnapshot ComputeBudget(const PoolBytes& live) const noexcept;

    const Adapter adapter_;
    mutable std::mutex mutex_;
    ScarlettMemorySample sample_{};
    uint64_t externalLocalBytes_ = 0;
    uint64_t externalNonLocalBytes_ = 0;
    uint64_t ramBytesAtSample_ = 0;
    std::array<Counters, ScarlettMemorySnapshot::kDomainCount> domains_{};
    std::array<Counters, ScarlettMemorySnapshot::kPoolCount> pools_{};
};

// GTA VI Xbox 1.0.2.1 streaming page classification from [exeBase + 0x71BFB08]:
// bit 62 = CPU mapped (Pool A), bit 63 = GPU mapped (Pool B), 64 KiB per page.
enum class StreamingPageKind : uint8_t {
    Unknown = 0,
    Unmapped = 1,        // bit 62 = 0, bit 63 = 0
    CpuOnly = 2,         // bit 62 = 1, bit 63 = 0
    GpuOnly = 3,         // bit 62 = 0, bit 63 = 1
    DualMappedKind0 = 4, // bit 62 = 1, bit 63 = 1
};

struct StreamingPagePoolBounds {
    uint64_t poolABase = 0ull;
    uint64_t poolASize = 0ull;
    uint64_t poolBBase = 0ull;
    uint64_t poolBSize = 0ull;
};

struct StreamingPageQueryResult {
    StreamingPageKind kind = StreamingPageKind::Unknown;
    uint64_t rawEntry = 0ull;
    uint32_t pageIndex = 0u;
    uint32_t pfnSlot = 0x1FFFFFu;
    bool inPoolA = false;
    bool inPoolB = false;
};

// Queries Pool A / Pool B placeholder bounds from xmem.dll's exported g_xmemPageAuditRing
// (or an active test override). Returns false if unavailable.
[[nodiscard]] bool QueryStreamingPagePoolBounds(StreamingPagePoolBounds& outBounds) noexcept;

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

// SEH-guarded, bounds-checked read-only query of the 1.0.2.1 streaming page table
// at [GetModuleHandleW(nullptr) + 0x71BFB08]. Returns Unknown outside pool/game process.
[[nodiscard]] StreamingPageQueryResult QueryStreamingPageInfo(uint64_t titleOrCpuVa) noexcept;
[[nodiscard]] StreamingPageKind QueryStreamingPageKind(uint64_t titleOrCpuVa) noexcept;
[[nodiscard]] StreamingPageKind QueryStreamingPageRangeKind(uint64_t va, uint64_t bytes) noexcept;

// Optional test override (pass table = nullptr to restore live game/xmem lookup).
void SetStreamingPageTableOverrideForTesting(
    const uint64_t* table,
    size_t entryCount,
    uint64_t poolABase,
    uint64_t poolASize,
    uint64_t poolBBase = 0ull,
    uint64_t poolBSize = 0ull) noexcept;

} // namespace pc_compat
