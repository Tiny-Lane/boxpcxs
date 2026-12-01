#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d12.h>

#include <cstddef>
#include <cstdint>
#include <optional>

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

// Keep host commit for title allocations and already submitted work.
inline constexpr uint64_t kHostCommitReserveBytes = 512ull * 1024ull * 1024ull;
inline constexpr uint64_t kHostCommitGrowthReserveBytes = 2ull * kHostCommitReserveBytes;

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

[[nodiscard]] bool IsLazyGpuLandingEnabled() noexcept;

[[nodiscard]] bool IsScarlettResourceGpuWriteDomain(const ScarlettResourcePlacementRequest& request) noexcept;

MemoryPlacement PlanScarlettResourceMemory(const ScarlettResourcePlacementRequest& request,
                                           const MemoryArchitecture& architecture,
                                           bool gpuUploadPolicyEnabled) noexcept;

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
