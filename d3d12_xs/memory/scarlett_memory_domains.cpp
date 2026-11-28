#include "scarlett_memory_domains.h"

#include "../../page_audit_ring.h"
#include "../../common/title_hooks_abi.h"

#include <algorithm>
#include <cstdio>
#include <limits>
#include <utility>

namespace pc_compat {
namespace {

constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr uint64_t kGiB = 1024ull * kMiB;
constexpr uint64_t kUnbounded = (std::numeric_limits<uint64_t>::max)();

constexpr uint64_t Sub(uint64_t lhs, uint64_t rhs) noexcept {
    return lhs >= rhs ? lhs - rhs : 0;
}

constexpr uint64_t Add(uint64_t lhs, uint64_t rhs) noexcept {
    return rhs <= kUnbounded - lhs ? lhs + rhs : kUnbounded;
}

constexpr uint64_t Percent(uint64_t bytes, uint64_t percent) noexcept {
    return (bytes / 100) * percent + (bytes % 100) * percent / 100;
}

constexpr auto Index(auto value) noexcept {
    return static_cast<size_t>(value);
}

struct SegmentUsage {
    uint64_t local;
    uint64_t nonLocal;
    uint64_t ram;
};

SegmentUsage UsageBySegment(const auto& live, bool uma) noexcept {
    const uint64_t transfer = live[Index(MemoryPool::SharedTransfer)];
    uint64_t local = Add(Add(live[Index(MemoryPool::GpuPrivate)],
                             live[Index(MemoryPool::SharedLocal)]),
                         live[Index(MemoryPool::SrvTexture)]);
    if (uma) {
        local = Add(local, transfer);
    }
    return {local, uma ? 0 : transfer,
            Add(live[Index(MemoryPool::CpuPrivate)], uma ? local : transfer)};
}

D3D12_HEAP_PROPERTIES Heap(D3D12_HEAP_TYPE type, uint32_t nodeIndex) noexcept {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    heap.CreationNodeMask = nodeIndex < 32 ? 1u << nodeIndex : 0u;
    heap.VisibleNodeMask = heap.CreationNodeMask;
    return heap;
}

MemoryPressure SegmentPressure(uint64_t used, uint64_t budget) noexcept {
    if (used == 0) {
        return MemoryPressure::None;
    }
    if (used >= budget) {
        return MemoryPressure::Emergency;
    }
    if (used >= Percent(budget, 95)) {
        return MemoryPressure::Hard;
    }
    return used >= Percent(budget, 85) ? MemoryPressure::Soft : MemoryPressure::None;
}

} // namespace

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

MemoryPlacement PlanScarlettMemory(MemoryUse use, MemoryArchitecture architecture,
                                  bool supportsUmaDirectUpload) noexcept {
    const uint32_t node = architecture.nodeIndex;
    MemoryPlacement plan{};
    switch (use) {
    case MemoryUse::CpuStaging:
    case MemoryUse::CpuMetadata:
    case MemoryUse::CpuDescriptorShadow:
    case MemoryUse::CpuScratch:
        plan.domain = MemoryDomain::CpuPrivate;
        plan.primaryPool = MemoryPool::CpuPrivate;
        return plan;
    case MemoryUse::SrvTexture:
        plan.primaryPool = MemoryPool::SrvTexture;
        break;
    case MemoryUse::UploadRing:
    case MemoryUse::ReadbackRing:
        plan.domain = MemoryDomain::SharedUmaBridge;
        plan.primaryPool = MemoryPool::SharedTransfer;
        plan.primary = Heap(use == MemoryUse::UploadRing ? D3D12_HEAP_TYPE_UPLOAD
                                                       : D3D12_HEAP_TYPE_READBACK, node);
        return plan;
    case MemoryUse::CpuToGpu:
    case MemoryUse::GpuToCpu:
    case MemoryUse::Bidirectional:
        plan.domain = MemoryDomain::SharedUmaBridge;
        plan.primaryPool = MemoryPool::SharedLocal;
        if (architecture.uma && supportsUmaDirectUpload && use == MemoryUse::CpuToGpu) {
            auto direct = Heap(D3D12_HEAP_TYPE_CUSTOM, node);
            direct.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
            direct.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
            plan.primary = direct;
            return plan;
        }
        if (!architecture.uma && architecture.gpuUploadHeapSupported &&
            supportsUmaDirectUpload && use == MemoryUse::CpuToGpu) {
            plan.primary = Heap(D3D12_HEAP_TYPE_GPU_UPLOAD, node);
            return plan;
        }
        if (use != MemoryUse::GpuToCpu) {
            plan.upload = Heap(D3D12_HEAP_TYPE_UPLOAD, node);
            plan.trackCpuDirtyPages = true;
        }
        if (use != MemoryUse::CpuToGpu) {
            plan.readback = Heap(D3D12_HEAP_TYPE_READBACK, node);
        }
        break;
    default:
        break;
    }
    plan.primary = Heap(D3D12_HEAP_TYPE_DEFAULT, node);
    return plan;
}

MemoryUse ClassifyScarlettResourceUse(const ScarlettResourcePlacementRequest& request) noexcept {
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
    if (request.cpuReadback) {
        return request.cpuWriteFrequent ? MemoryUse::Bidirectional : MemoryUse::GpuToCpu;
    }
    if (gpuWritten) {
        return MemoryUse::ComputeOutput;
    }
    if (request.cpuWriteFrequent) {
        return MemoryUse::CpuToGpu;
    }
    return MemoryUse::GpuResource;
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

bool IsScarlettResourceGpuWriteDomain(const ScarlettResourcePlacementRequest& request) noexcept {
    const MemoryUse use = ClassifyScarlettResourceUse(request);
    return use == MemoryUse::ComputeOutput ||
           use == MemoryUse::RenderTarget ||
           use == MemoryUse::DepthStencil;
}

uint64_t ComputeDynamicDirectGpuUploadLimit(uint64_t availableLocalUploadHeadroomBytes) noexcept {
    if (availableLocalUploadHeadroomBytes == 0) {
        return 0;
    }
    return Percent(availableLocalUploadHeadroomBytes, kDirectGpuUploadHeadroomPercent);
}

bool CanUseDirectGpuUploadHeap(const ScarlettResourcePlacementRequest& request,
                               const MemoryArchitecture& architecture,
                               bool gpuUploadPolicyEnabled) noexcept {
    if (architecture.uma || !architecture.gpuUploadHeapSupported || !gpuUploadPolicyEnabled) {
        return false;
    }
    if (request.dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        return false;
    }
    if ((request.flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                          D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) != 0) {
        return false;
    }
    if (request.gpuWrite || request.cpuReadback || !request.cpuWriteFrequent ||
        request.hasTitleAddress || request.localVramUnderPressure) {
        return false;
    }
    if (request.byteSize == 0) {
        return false;
    }
    uint64_t limit = 0;
    if (request.availableLocalUploadHeadroomBytes.has_value()) {
        const uint64_t headroom = *request.availableLocalUploadHeadroomBytes;
        limit = ComputeDynamicDirectGpuUploadLimit(headroom);
        if (limit == 0 || request.byteSize > headroom) {
            return false;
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

MemoryPlacement PlanScarlettResourceMemory(const ScarlettResourcePlacementRequest& request,
                                           const MemoryArchitecture& architecture,
                                           bool gpuUploadPolicyEnabled) noexcept {
    const MemoryUse use = ClassifyScarlettResourceUse(request);
    const bool allowDirectGpuUpload =
        CanUseDirectGpuUploadHeap(request, architecture, gpuUploadPolicyEnabled);
    const bool allowDirectUmaUpload =
        architecture.uma &&
        use == MemoryUse::CpuToGpu &&
        request.dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
        !request.hasTitleAddress &&
        !request.gpuWrite &&
        !request.cpuReadback &&
        (request.flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                          D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) == 0;
    MemoryPlacement plan = PlanScarlettMemory(use, architecture, allowDirectGpuUpload || allowDirectUmaUpload);
    plan.deferGpuLanding = ShouldDeferScarlettResourceLanding(request);
    return plan;
}

bool QueryScarlettAdapterMemory(void* adapter3, uint32_t nodeIndex, DXGI_MEMORY_SEGMENT_GROUP group,
                               VideoMemorySample& sample) noexcept {
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (adapter3 && SUCCEEDED(static_cast<IDXGIAdapter3*>(adapter3)->QueryVideoMemoryInfo(
                                    nodeIndex, group, &info))) {
        sample = {info.Budget, info.CurrentUsage};
        return true;
    }
    return false;
}

ScarlettMemoryDomains::ScarlettMemoryDomains(Adapter adapter) : adapter_(adapter) {
    Refresh();
}

void ScarlettMemoryDomains::Refresh() {
    std::lock_guard guard(mutex_);
    ScarlettMemorySample sample{};
    VideoMemorySample segment{};
    if (adapter_.query) {
        if (adapter_.query(adapter_.context, adapter_.architecture.nodeIndex,
                           DXGI_MEMORY_SEGMENT_GROUP_LOCAL, segment)) {
            sample.local = segment;
        }
        if (adapter_.query(adapter_.context, adapter_.architecture.nodeIndex,
                           DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, segment)) {
            sample.nonLocal = segment;
        }
    }
    MEMORYSTATUSEX ram{};
    ram.dwLength = sizeof(ram);
    if (GlobalMemoryStatusEx(&ram)) {
        sample.totalRamBytes = ram.ullTotalPhys;
        sample.availableRamBytes = ram.ullAvailPhys;
        sample.ramLoadPercent = ram.dwMemoryLoad;
    }
    UpdateSampleLocked(sample);
}

void ScarlettMemoryDomains::UpdateSample(ScarlettMemorySample sample) {
    std::lock_guard guard(mutex_);
    UpdateSampleLocked(sample);
}

void ScarlettMemoryDomains::UpdateSampleLocked(ScarlettMemorySample sample) {
    const auto segments = UsageBySegment(ReadPoolBytes(), adapter_.architecture.uma);
    sample_ = sample;
    // WDDM usage includes residents tracked by this controller. Retain only
    // the estimated remainder so later reservations count their bytes once.
    externalLocalBytes_ = sample.local ? Sub(sample.local->usageBytes, segments.local) : 0;
    externalNonLocalBytes_ = sample.nonLocal ? Sub(sample.nonLocal->usageBytes, segments.nonLocal) : 0;
    ramBytesAtSample_ = segments.ram;
}

MemoryPlacement ScarlettMemoryDomains::Plan(MemoryUse use, bool supportsUmaDirectUpload) const noexcept {
    return PlanScarlettMemory(use, adapter_.architecture, supportsUmaDirectUpload);
}

std::optional<ScarlettMemoryDomains::Reservation> ScarlettMemoryDomains::TryReserve(
    MemoryUse use, uint64_t primaryBytes, uint64_t transferBytes, bool supportsUmaDirectUpload) {
    const auto plan = Plan(use, supportsUmaDirectUpload);
    if (primaryBytes == 0 || (transferBytes && !plan.upload && !plan.readback) ||
        transferBytes > kUnbounded - primaryBytes) {
        return std::nullopt;
    }
    std::lock_guard guard(mutex_);
    auto live = ReadPoolBytes();
    const auto primary = Index(plan.primaryPool);
    const auto transfer = Index(MemoryPool::SharedTransfer);
    if (primaryBytes > kUnbounded - live[primary] || transferBytes > kUnbounded - live[transfer]) {
        return std::nullopt;
    }
    live[primary] += primaryBytes;
    live[transfer] += transferBytes;
    const auto projected = ComputeBudget(live);
    auto& domain = domains_[Index(plan.domain)];
    const uint64_t domainLive = domain.live.load(std::memory_order_relaxed);
    const uint64_t charged = primaryBytes + transferBytes;
    if (live[primary] > projected.limits[primary].hardBytes ||
        (transferBytes && live[transfer] > projected.limits[transfer].hardBytes) ||
        charged > kUnbounded - domainLive) {
        return std::nullopt;
    }
    pools_[primary].Set(live[primary]);
    if (transferBytes) {
        pools_[transfer].Set(live[transfer]);
    }
    domain.Set(domainLive + charged);
    return Reservation(*this, plan, primaryBytes, transferBytes);
}

void ScarlettMemoryDomains::Release(MemoryPlacement placement, uint64_t primaryBytes,
                                    uint64_t transferBytes) noexcept {
    std::lock_guard guard(mutex_);
    auto& primary = pools_[Index(placement.primaryPool)];
    auto& transfer = pools_[Index(MemoryPool::SharedTransfer)];
    auto& domain = domains_[Index(placement.domain)];
    primary.live.fetch_sub(primaryBytes, std::memory_order_relaxed);
    if (transferBytes) {
        transfer.live.fetch_sub(transferBytes, std::memory_order_relaxed);
    }
    domain.live.fetch_sub(primaryBytes + transferBytes, std::memory_order_relaxed);
}

MemoryUsage ScarlettMemoryDomains::Counters::Read() const noexcept {
    const auto bytes = live.load(std::memory_order_relaxed);
    return {bytes, (std::max)(bytes, peak.load(std::memory_order_relaxed))};
}

void ScarlettMemoryDomains::Counters::Set(uint64_t bytes) noexcept {
    peak.store((std::max)(bytes, peak.load(std::memory_order_relaxed)), std::memory_order_relaxed);
    live.store(bytes, std::memory_order_relaxed);
}

MemoryUsage ScarlettMemoryDomains::ReadDomainUsage(MemoryDomain domain) const noexcept {
    return domains_[Index(domain)].Read();
}

uint64_t ScarlettMemoryDomains::AvailableLocalUploadHeadroomBytes() const noexcept {
    if (adapter_.architecture.uma) {
        return 0;
    }
    std::lock_guard guard(mutex_);
    const auto live = ReadPoolBytes();
    const auto snapshot = ComputeBudget(live);
    const auto sharedIdx = Index(MemoryPool::SharedLocal);
    const uint64_t hard = snapshot.limits[sharedIdx].hardBytes;
    const uint64_t used = live[sharedIdx];
    const uint64_t rawHeadroom = Sub(hard, used);
    const uint64_t reserve = (std::min)(256 * kMiB, Percent(hard, 10));
    return Sub(rawHeadroom, reserve);
}

ScarlettMemoryDomains::PoolBytes ScarlettMemoryDomains::ReadPoolBytes() const noexcept {
    PoolBytes live{};
    for (size_t i = 0; i < live.size(); ++i) {
        live[i] = pools_[i].live.load(std::memory_order_relaxed);
    }
    return live;
}

ScarlettMemorySnapshot ScarlettMemoryDomains::ComputeBudget(const PoolBytes& live) const noexcept {
    const bool uma = adapter_.architecture.uma;
    const auto segments = UsageBySegment(live, uma);
    const uint64_t totalRam = sample_.totalRamBytes;
    const uint64_t ramReserve = (std::clamp)(Percent(totalRam, 8), 256 * kMiB, 2 * kGiB);
    const uint64_t ramCap = totalRam
        ? Sub(Add(ramBytesAtSample_, sample_.availableRamBytes), ramReserve)
        : kUnbounded;
    const uint64_t dedicated = adapter_.dedicatedBytes;
    uint64_t localCap = uma ? Percent(totalRam ? totalRam : adapter_.sharedBytes, 65)
                           : Percent(dedicated, dedicated <= 10 * kGiB ? 82 : 92);
    if (localCap == 0 && sample_.local) {
        localCap = sample_.local->budgetBytes;
    }
    if (sample_.local) {
        localCap = (std::min)(localCap, Percent(sample_.local->budgetBytes, 93));
    }
    const uint64_t localAvailable = Sub(localCap, externalLocalBytes_);
    uint64_t transferLimit = 0;
    if (!uma) {
        const uint64_t nonLocalCap = sample_.nonLocal
            ? Percent(sample_.nonLocal->budgetBytes, 90)
            : Percent(adapter_.sharedBytes ? adapter_.sharedBytes : totalRam, 60);
        transferLimit = Sub(nonLocalCap, externalNonLocalBytes_);
    }
    const uint64_t cpuPoolCap = (std::min)(totalRam ? Percent(totalRam, 12) : 512 * kMiB, 2 * kGiB);
    const uint64_t ramForGpu = uma ? Sub(ramCap, Sub(segments.ram, segments.local)) : kUnbounded;
    const uint64_t gpuCap = (std::min)(localAvailable, ramForGpu);

    ScarlettMemorySnapshot result{};
    result.source = sample_;
    auto limit = [&](MemoryPool pool, uint64_t hard) {
        const auto i = Index(pool);
        const uint64_t soft = Percent(hard, 85);
        result.limits[i] = {soft, hard};
        if (live[i] != 0 && live[i] >= soft) {
            result.pressure = (std::max)(result.pressure,
                live[i] >= hard ? MemoryPressure::Hard : MemoryPressure::Soft);
        }
    };
    auto localRoom = [&](MemoryPool pool) {
        return Sub(gpuCap, Sub(segments.local, live[Index(pool)]));
    };
    limit(MemoryPool::GpuPrivate, localRoom(MemoryPool::GpuPrivate));
    limit(MemoryPool::SharedLocal,
          (std::min)(localRoom(MemoryPool::SharedLocal), Percent(localAvailable, uma ? 65 : 55)));
    limit(MemoryPool::SrvTexture,
          (std::min)(localRoom(MemoryPool::SrvTexture), Percent(localAvailable, uma ? 35 : 65)));
    limit(MemoryPool::CpuPrivate, (std::min)(cpuPoolCap,
          Sub(ramCap, Sub(segments.ram, live[Index(MemoryPool::CpuPrivate)]))));
    limit(MemoryPool::SharedTransfer, uma ? localRoom(MemoryPool::SharedTransfer)
          : (std::min)(transferLimit,
                       Sub(ramCap, Sub(segments.ram, live[Index(MemoryPool::SharedTransfer)]))));

    if (sample_.local) {
        result.pressure = (std::max)(result.pressure, SegmentPressure(
            Add(externalLocalBytes_, segments.local), sample_.local->budgetBytes));
    }
    if (!uma && sample_.nonLocal) {
        result.pressure = (std::max)(result.pressure, SegmentPressure(
            Add(externalNonLocalBytes_, segments.nonLocal), sample_.nonLocal->budgetBytes));
    }
    if (totalRam) {
        const uint64_t remaining = Sub(Add(sample_.availableRamBytes, ramBytesAtSample_), segments.ram);
        if (sample_.ramLoadPercent >= 97 || remaining <= Percent(ramReserve, 25)) {
            result.pressure = MemoryPressure::Emergency;
        } else if (sample_.ramLoadPercent >= 93 || remaining <= ramReserve) {
            result.pressure = (std::max)(result.pressure, MemoryPressure::Hard);
        } else if (sample_.ramLoadPercent >= 85 || remaining <= Add(ramReserve, ramReserve)) {
            result.pressure = (std::max)(result.pressure, MemoryPressure::Soft);
        }
    }
    return result;
}

ScarlettMemorySnapshot ScarlettMemoryDomains::Snapshot() const {
    std::lock_guard guard(mutex_);
    auto result = ComputeBudget(ReadPoolBytes());
    for (size_t i = 0; i < pools_.size(); ++i) {
        result.pools[i] = pools_[i].Read();
    }
    for (size_t i = 0; i < domains_.size(); ++i) {
        result.domains[i] = domains_[i].Read();
    }
    return result;
}

ScarlettMemoryDomains::Reservation::Reservation(ScarlettMemoryDomains& owner, MemoryPlacement placement,
                                                uint64_t primaryBytes, uint64_t transferBytes) noexcept
    : owner_(&owner), placement_(placement), primaryBytes_(primaryBytes), transferBytes_(transferBytes) {}

ScarlettMemoryDomains::Reservation::Reservation(Reservation&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)), placement_(other.placement_),
      primaryBytes_(other.primaryBytes_), transferBytes_(other.transferBytes_) {}

ScarlettMemoryDomains::Reservation& ScarlettMemoryDomains::Reservation::operator=(Reservation&& other) noexcept {
    if (this != &other) {
        Release();
        owner_ = std::exchange(other.owner_, nullptr);
        placement_ = other.placement_;
        primaryBytes_ = other.primaryBytes_;
        transferBytes_ = other.transferBytes_;
    }
    return *this;
}

ScarlettMemoryDomains::Reservation::~Reservation() {
    Release();
}

void ScarlettMemoryDomains::Reservation::Release() noexcept {
    if (auto* owner = std::exchange(owner_, nullptr)) {
        owner->Release(placement_, primaryBytes_, transferBytes_);
    }
}

std::string FormatScarlettMemoryTelemetry(const ScarlettMemorySnapshot& snapshot) {
    constexpr const char* pressure[] = {"none", "soft", "hard", "emergency"};
    constexpr const char* labels[] = {"gpuFixed", "cpu", "sharedL1", "transfer", "srv"};
    constexpr const char* domainLabels[] = {"gpuTotal", "cpuTotal", "sharedTotal"};
    std::string result = "memMiB pressure=";
    result += pressure[Index(snapshot.pressure)];
    char field[128]{};
    auto appendSegment = [&](const char* name, const std::optional<VideoMemorySample>& sample) {
        if (sample) {
            std::snprintf(field, sizeof(field), " %s=%llu/%llu", name, sample->usageBytes / kMiB,
                          sample->budgetBytes / kMiB);
            result += field;
        }
    };
    appendSegment("local", snapshot.source.local);
    appendSegment("nonLocal", snapshot.source.nonLocal);
    for (size_t i = 0; i < snapshot.domains.size(); ++i) {
        const auto& usage = snapshot.domains[i];
        std::snprintf(field, sizeof(field), " %s=%llu/%llu", domainLabels[i],
                      usage.liveBytes / kMiB, usage.peakBytes / kMiB);
        result += field;
    }
    for (size_t i = 0; i < snapshot.pools.size(); ++i) {
        const auto& usage = snapshot.pools[i];
        const auto& bounds = snapshot.limits[i];
        std::snprintf(field, sizeof(field), " %s=%llu/%llu/%llu/%llu", labels[i],
                      usage.liveBytes / kMiB, usage.peakBytes / kMiB,
                      bounds.softBytes / kMiB, bounds.hardBytes / kMiB);
        result += field;
    }
    std::snprintf(field, sizeof(field), " ramAvail=%llu", snapshot.source.availableRamBytes / kMiB);
    result += field;
    return result;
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

struct StreamingTestOverride {
    std::atomic<const uint64_t*> table{nullptr};
    std::atomic<size_t> entryCount{0u};
    std::atomic<uint64_t> poolABase{0ull};
    std::atomic<uint64_t> poolASize{0ull};
    std::atomic<uint64_t> poolBBase{0ull};
    std::atomic<uint64_t> poolBSize{0ull};
};

StreamingTestOverride g_streamingOverride{};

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

    if (const uint64_t* overrideTbl = g_streamingOverride.table.load(std::memory_order_acquire)) {
        outTable = overrideTbl;
        outEntryCount = g_streamingOverride.entryCount.load(std::memory_order_acquire);
        return requiredIndex < outEntryCount;
    }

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

} // namespace

bool QueryStreamingPagePoolBounds(StreamingPagePoolBounds& outBounds) noexcept {
    outBounds = {};
    if (g_streamingOverride.table.load(std::memory_order_acquire) != nullptr) {
        outBounds.poolABase = g_streamingOverride.poolABase.load(std::memory_order_acquire);
        outBounds.poolASize = g_streamingOverride.poolASize.load(std::memory_order_acquire);
        outBounds.poolBBase = g_streamingOverride.poolBBase.load(std::memory_order_acquire);
        outBounds.poolBSize = g_streamingOverride.poolBSize.load(std::memory_order_acquire);
        return (outBounds.poolABase != 0ull && outBounds.poolASize != 0ull) ||
               (outBounds.poolBBase != 0ull && outBounds.poolBSize != 0ull);
    }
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

StreamingPageKind QueryStreamingPageKind(uint64_t titleOrCpuVa) noexcept {
    return QueryStreamingPageInfo(titleOrCpuVa).kind;
}

StreamingPageKind QueryStreamingPageRangeKind(uint64_t va, uint64_t bytes) noexcept {
    if (va < 0x10000ull || bytes == 0ull || bytes > kUnbounded - va) {
        return StreamingPageKind::Unknown;
    }
    const uint64_t firstPage = va & kStreamingPageMask;
    const uint64_t lastPage = (va + bytes - 1ull) & kStreamingPageMask;
    const StreamingPageKind firstKind = QueryStreamingPageKind(firstPage);
    if (firstKind == StreamingPageKind::Unknown) {
        return StreamingPageKind::Unknown;
    }
    for (uint64_t cursor = firstPage; cursor < lastPage; ) {
        if (cursor > kUnbounded - kStreamingPageBytes) {
            break;
        }
        cursor += kStreamingPageBytes;
        if (QueryStreamingPageKind(cursor) != firstKind) {
            return StreamingPageKind::Unknown;
        }
    }
    return firstKind;
}

void SetStreamingPageTableOverrideForTesting(
    const uint64_t* table,
    size_t entryCount,
    uint64_t poolABase,
    uint64_t poolASize,
    uint64_t poolBBase,
    uint64_t poolBSize) noexcept {
    g_streamingOverride.poolABase.store(poolABase, std::memory_order_relaxed);
    g_streamingOverride.poolASize.store(poolASize, std::memory_order_relaxed);
    g_streamingOverride.poolBBase.store(poolBBase, std::memory_order_relaxed);
    g_streamingOverride.poolBSize.store(poolBSize, std::memory_order_relaxed);
    g_streamingOverride.entryCount.store(entryCount, std::memory_order_relaxed);
    g_streamingOverride.table.store(table, std::memory_order_release);
}

} // namespace pc_compat
