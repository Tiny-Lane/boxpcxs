#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d12.h>

#include "scarlett_memory_domains.h"
#include "../scarlett_gpu_shared_memory.h"
#include "../scarlett_vram_budget.h"

#include <cstdint>

namespace pc_compat {

static_assert(kScarlettInPlaceMinBytes == ScarlettInPlaceHeap::kAlignmentBytes,
              "kScarlettInPlaceMinBytes must match ScarlettInPlaceHeap::kAlignmentBytes");
static_assert(kScarlettDefaultLargeBufferSpillBytes == ScarlettVramBudget::kLargeBufferThresholdBytes,
              "kScarlettDefaultLargeBufferSpillBytes must match ScarlettVramBudget::kLargeBufferThresholdBytes");

struct GpuUploadHeadroomState {
    bool hardwareSupported = false;
    bool hasBudget = false;
    bool localVramUnderPressure = false;
    bool nonLocalUnderPressure = false;
    bool isUma = false;
    bool isCacheCoherentUma = false;
    bool inPlaceAddressSupported = false;
    bool inPlaceFileMappingSupported = false;
    bool inPlaceAddressWriteCombined = false;
    bool inPlaceFileMappingWriteCombined = false;
    bool inPlaceAddressUavSupported = false;
    bool inPlaceFileMappingUavSupported = false;
    bool inPlacePlacedBufferUavSupported = false;
    uint32_t localPressurePercent = 0;
    uint32_t nonLocalPressurePercent = 0;
    uint64_t availableLocalUploadHeadroomBytes = 0;
    uint64_t availableLocalHeadroomBytes = 0;
    uint64_t availableNonLocalHeadroomBytes = 0;
    uint64_t maxSingleDirectUploadBytes = 0;
    uint64_t maxBarStagingBudgetBytes = 0;
    uint64_t maxBarCopyBytes = 0;
    uint64_t dynamicLargeBufferSpillBytes = 0;
    uint64_t dynamicSystemStagingCapBytes = 0;
    uint64_t dynamicStagingTrimThresholdBytes = 0;
    uint64_t dynamicStagingTrimTargetBytes = 0;
    uint64_t dynamicAheadUploadBudgetBytes = 0;
};

enum class ScarlettUploadPath : uint8_t {
    SystemUploadHeap = 0,
    DiscreteGpuUploadBar = 1,
    InPlaceZeroCopyHeap = 2,
    UmaWriteBackL0 = 3
};

struct ScarlettBufferUploadDecision {
    ScarlettUploadPath path = ScarlettUploadPath::SystemUploadHeap;
    bool allowCpuReadback = true;
    bool requiresStagingCopy = false;
    uint64_t recommendedStagingCapBytes = 0;
    GpuUploadHeadroomState headroom{};
};

// Checks PC_COMPAT_GPU_UPLOAD_HEAP environment toggle (enabled unless explicitly set to "0").
inline bool IsDiscreteGpuUploadHeapPolicyEnabled() noexcept
{
    wchar_t value[4]{};
    const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_GPU_UPLOAD_HEAP", value, 4u);
    return !(len == 1u && value[0] == L'0');
}

// Cached per-adapter architecture query to avoid redundant CheckFeatureSupport calls
// on hot resource creation paths.
inline MemoryArchitecture QueryCachedMemoryArchitecture(
    ID3D12Device* device,
    uint32_t nodeIndex = 0u) noexcept
{
    if (!device) {
        MemoryArchitecture arch{};
        arch.nodeIndex = nodeIndex;
        return arch;
    }
    struct CachedArch {
        LUID adapter{};
        uint32_t nodeIndex = 0u;
        bool known = false;
        MemoryArchitecture arch{};
    };
    static thread_local CachedArch cached{};
    const auto adapter = device->GetAdapterLuid();
    if (cached.known &&
        cached.nodeIndex == nodeIndex &&
        cached.adapter.LowPart == adapter.LowPart &&
        cached.adapter.HighPart == adapter.HighPart) {
        return cached.arch;
    }
    const MemoryArchitecture arch = QueryMemoryArchitecture(device, nodeIndex);
    cached = {adapter, nodeIndex, true, arch};
    return arch;
}

// Checks environment toggle and adapter OPTIONS16.GPUUploadHeapSupported on discrete GPUs.
inline bool SupportsDiscreteGpuUploadHeap(ID3D12Device* device) noexcept
{
    if (!IsDiscreteGpuUploadHeapPolicyEnabled() || !device) {
        return false;
    }

    const MemoryArchitecture arch = QueryCachedMemoryArchitecture(device, 0u);
    return !arch.uma && arch.gpuUploadHeapSupported;
}

// Hardware-probed check for in-place zero-copy address heaps
// (OpenExistingHeapFromAddress1 / OpenExistingHeapFromAddress), respecting
// PC_COMPAT_INPLACE_HEAP=auto|1|0 and optional CPU readback safety.
inline bool SupportsInPlaceZeroCopyHeap(
    ID3D12Device* device,
    bool requireCpuReadbackSafe = false) noexcept
{
    if (!device) {
        return false;
    }
    const ScarlettInPlaceHeapMode mode = QueryScarlettInPlaceHeapMode();
    if (mode == ScarlettInPlaceHeapMode::Disabled) {
        return false;
    }
    const auto caps = ProbeScarlettInPlaceHeapCapabilities(device);
    if (mode == ScarlettInPlaceHeapMode::Auto && !caps.SupportsAddressZeroCopy()) {
        return false;
    }
    if (requireCpuReadbackSafe && caps.addressHeapIsWriteCombined) {
        return false;
    }
    return mode == ScarlettInPlaceHeapMode::ForceOn || caps.SupportsAddressZeroCopy();
}

// Queries throttled DXGI remaining local VRAM headroom for BAR / GPU_UPLOAD decisions
// and remaining non-local headroom for system staging & in-place heap decisions.
inline GpuUploadHeadroomState QueryDynamicGpuUploadHeadroom(
    ID3D12Device* device,
    const ScarlettVramBudget* budget = nullptr,
    uint64_t barSlabBytes = 8ull * 1024ull * 1024ull) noexcept
{
    GpuUploadHeadroomState state{};
    state.hardwareSupported = SupportsDiscreteGpuUploadHeap(device);
    if (device) {
        const MemoryArchitecture arch = QueryCachedMemoryArchitecture(device, 0u);
        state.isUma = arch.uma;
        state.isCacheCoherentUma = arch.uma && arch.cacheCoherentUma;
    }
    if (device && QueryScarlettInPlaceHeapMode() != ScarlettInPlaceHeapMode::Disabled) {
        const auto inPlaceCaps = ProbeScarlettInPlaceHeapCapabilities(device);
        state.inPlaceAddressSupported = inPlaceCaps.SupportsAddressZeroCopy();
        state.inPlaceFileMappingSupported = inPlaceCaps.supportsOpenFromFileMapping;
        state.inPlaceAddressWriteCombined = inPlaceCaps.addressHeapIsWriteCombined;
        state.inPlaceFileMappingWriteCombined = inPlaceCaps.fileMappingHeapIsWriteCombined;
        state.inPlaceAddressUavSupported = inPlaceCaps.SupportsAddressPlacedBufferUav();
        state.inPlaceFileMappingUavSupported = inPlaceCaps.SupportsFileMappingPlacedBufferUav();
        state.inPlacePlacedBufferUavSupported = inPlaceCaps.supportsPlacedBufferUav;
    }

    std::shared_ptr<ScarlettVramBudget> primaryHold;
    const ScarlettVramBudget* activeBudget = budget;
    if (!activeBudget) {
        primaryHold = ScarlettVramBudget::GetPrimaryInstance();
        activeBudget = primaryHold.get();
    }
    if (!activeBudget) {
        return state;
    }

    const auto dyn = activeBudget->ComputeDynamicBudgetThresholds(barSlabBytes);
    state.isUma = dyn.isUma;
    state.isCacheCoherentUma = dyn.isCacheCoherentUma;
    state.hasBudget = dyn.hasLocalBudget || dyn.hasNonLocalBudget;
    if (!state.hasBudget) {
        return state;
    }

    state.localVramUnderPressure = dyn.localUnderPressure;
    state.nonLocalUnderPressure = dyn.nonLocalUnderPressure;
    state.localPressurePercent = static_cast<uint32_t>(dyn.localPressurePercent);
    state.nonLocalPressurePercent = static_cast<uint32_t>(dyn.nonLocalPressurePercent);
    state.availableLocalHeadroomBytes = dyn.availableLocalHeadroomBytes;
    state.availableNonLocalHeadroomBytes = dyn.availableNonLocalHeadroomBytes;
    state.dynamicLargeBufferSpillBytes = dyn.largeBufferSpillBytes;
    state.dynamicSystemStagingCapBytes = dyn.tightStagingPoolCapBytes;
    state.dynamicStagingTrimThresholdBytes = dyn.stagingTrimThresholdBytes;
    state.dynamicStagingTrimTargetBytes = dyn.stagingTrimTargetBytes;
    state.dynamicAheadUploadBudgetBytes = dyn.aheadUploadBudgetBytes;

    if (state.hardwareSupported) {
        state.availableLocalUploadHeadroomBytes = dyn.availableLocalUploadHeadroomBytes;
        state.maxSingleDirectUploadBytes = dyn.directUploadMaxBytes;
        state.maxBarStagingBudgetBytes = dyn.barStagingBudgetBytes;
        state.maxBarCopyBytes = dyn.barCopyMaxBytes;
    }
    return state;
}

// Backward-compatible 1-arg check: respects hardware support and steps down
// automatically once a live ScarlettVramBudget reports exhausted local upload headroom.
inline bool UseGpuUploadForDynamicBuffer(ID3D12Device* device) noexcept
{
    const auto state = QueryDynamicGpuUploadHeadroom(device);
    if (!state.hardwareSupported) {
        return false;
    }
    if (!state.hasBudget) {
        return true;
    }
    return !state.localVramUnderPressure && state.availableLocalUploadHeadroomBytes > 0ull;
}

// Builds the pure placement environment consumed by DecideScarlettResourcePlacement
// from a queried GpuUploadHeadroomState and in-place policy mode.
inline ScarlettPlacementEnvironment BuildPlacementEnvironmentFromHeadroom(
    const GpuUploadHeadroomState& headroom,
    ScarlettInPlaceHeapMode inPlaceMode,
    bool staticGraphicsInPlaceEnabled = false,
    bool inPlaceUavOptIn = false,
    uint32_t nodeIndex = 0u) noexcept
{
    ScarlettPlacementEnvironment env{};
    env.architecture.uma = headroom.isUma;
    env.architecture.cacheCoherentUma = headroom.isUma && headroom.isCacheCoherentUma;
    env.architecture.nodeIndex = nodeIndex;
    env.architecture.gpuUploadHeapSupported = headroom.hardwareSupported;
    env.gpuUploadPolicyEnabled = headroom.hardwareSupported;
    env.inPlacePolicyEnabled = (inPlaceMode != ScarlettInPlaceHeapMode::Disabled);
    env.inPlaceForceOn = (inPlaceMode == ScarlettInPlaceHeapMode::ForceOn);
    env.inPlaceAddressSupported = headroom.inPlaceAddressSupported;
    env.inPlaceFileMappingSupported = headroom.inPlaceFileMappingSupported;
    env.inPlaceAddressWriteCombined = headroom.inPlaceAddressWriteCombined;
    env.inPlaceFileMappingWriteCombined = headroom.inPlaceFileMappingWriteCombined;
    env.inPlaceAddressUavSupported = headroom.inPlaceAddressUavSupported;
    env.inPlaceFileMappingUavSupported = headroom.inPlaceFileMappingUavSupported;
    env.inPlaceUavSupported = headroom.inPlacePlacedBufferUavSupported ||
                              headroom.inPlaceAddressUavSupported ||
                              headroom.inPlaceFileMappingUavSupported;
    // Explicit caller/policy opt-in is tracked separately from hardware capability
    // so UAV/PAGE_GRAPHICS_READWRITE buffers never enter L0 in-place by default.
    env.inPlaceUavOptIn = inPlaceUavOptIn;
    env.staticGraphicsInPlaceEnabled = staticGraphicsInPlaceEnabled;
    env.hasLiveBudget = headroom.hasBudget;
    env.maxSingleDirectUploadBytes = headroom.maxSingleDirectUploadBytes;
    env.recommendedStagingCapBytes = headroom.hasBudget
        ? headroom.dynamicSystemStagingCapBytes
        : ScarlettVramBudget::kDiscreteTightStagingCapBytes;
    return env;
}

// Pure headroom-driven buffer upload selection backed by DecideScarlettResourcePlacement.
inline ScarlettBufferUploadDecision SelectDynamicBufferUploadPathFromHeadroom(
    const GpuUploadHeadroomState& headroom,
    ScarlettInPlaceHeapMode inPlaceMode,
    uint64_t allocationBytes,
    bool hasExistingCpuBacking,
    bool cpuReadbackNeeded,
    bool isLongLivedPool,
    const ScarlettXMemRegionMetadata& xmem = {},
    bool staticGraphicsInPlaceEnabled = false,
    bool inPlaceUavOptIn = false) noexcept
{
    ScarlettBufferUploadDecision decision{};
    decision.headroom = headroom;
    const ScarlettPlacementEnvironment env = BuildPlacementEnvironmentFromHeadroom(
        headroom, inPlaceMode, staticGraphicsInPlaceEnabled, inPlaceUavOptIn, 0u);

    ScarlettResourcePlacementRequest req{};
    req.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    req.byteSize = allocationBytes;
    req.hasTitleAddress = hasExistingCpuBacking;
    req.cpuWriteFrequent = true;
    req.cpuReadback = cpuReadbackNeeded;
    req.isLongLivedPool = isLongLivedPool;
    req.localVramUnderPressure = headroom.localVramUnderPressure;
    req.nonLocalUnderPressure = headroom.nonLocalUnderPressure;
    req.largeBufferSpillBytes = headroom.dynamicLargeBufferSpillBytes;
    if (headroom.hasBudget) {
        req.availableLocalUploadHeadroomBytes = headroom.availableLocalUploadHeadroomBytes;
    }
    req.uploadPathOnly = true;
    req.xmem = xmem;

    const ScarlettPlacementDecision unified = DecideScarlettResourcePlacement(req, env);
    switch (unified.strategy) {
    case ScarlettBackingStrategy::InPlaceZeroCopyL0:
        decision.path = ScarlettUploadPath::InPlaceZeroCopyHeap;
        break;
    case ScarlettBackingStrategy::DiscreteGpuUploadBar:
        decision.path = ScarlettUploadPath::DiscreteGpuUploadBar;
        break;
    case ScarlettBackingStrategy::UmaWriteBackL0:
        decision.path = ScarlettUploadPath::UmaWriteBackL0;
        break;
    default:
        decision.path = ScarlettUploadPath::SystemUploadHeap;
        break;
    }
    decision.allowCpuReadback = unified.allowCpuReadback;
    decision.requiresStagingCopy = unified.requiresStagingCopy;
    decision.recommendedStagingCapBytes = unified.recommendedStagingCapBytes;
    return decision;
}

// Chooses between zero-copy in-place heap, discrete ReBAR GPU_UPLOAD,
// CacheCoherentUMA write-back L0, and system UPLOAD heap using live DXGI
// LOCAL + NON_LOCAL remaining budgets and optional GDKX XMem metadata.
// Never routes CPU-readback workloads into write-combined memory.
inline ScarlettBufferUploadDecision SelectDynamicBufferUploadPath(
    ID3D12Device* device,
    uint64_t allocationBytes,
    bool hasExistingCpuBacking,
    bool cpuReadbackNeeded,
    bool isLongLivedPool,
    const ScarlettVramBudget* budget = nullptr,
    uint64_t barSlabBytes = 8ull * 1024ull * 1024ull,
    const ScarlettXMemRegionMetadata& xmem = {}) noexcept
{
    const auto headroom = QueryDynamicGpuUploadHeadroom(device, budget, barSlabBytes);
    if (allocationBytes == 0ull || !device) {
        ScarlettBufferUploadDecision decision{};
        decision.headroom = headroom;
        decision.recommendedStagingCapBytes = headroom.hasBudget
            ? headroom.dynamicSystemStagingCapBytes
            : ScarlettVramBudget::kDiscreteTightStagingCapBytes;
        return decision;
    }
    return SelectDynamicBufferUploadPathFromHeadroom(
        headroom, QueryScarlettInPlaceHeapMode(), allocationBytes,
        hasExistingCpuBacking, cpuReadbackNeeded, isLongLivedPool, xmem);
}

// Pure headroom-driven placement evaluation wrapping DecideScarlettResourcePlacement,
// supporting an optional knownArchitecture override and respecting PC_COMPAT_GPU_UPLOAD_HEAP=0.
inline ScarlettPlacementDecision EvaluateScarlettResourcePlacementFromHeadroom(
    const GpuUploadHeadroomState& headroom,
    const ScarlettResourcePlacementRequest& request,
    ScarlettInPlaceHeapMode inPlaceMode = ScarlettInPlaceHeapMode::Auto,
    bool staticGraphicsInPlaceEnabled = false,
    bool inPlaceUavOptIn = false,
    const MemoryArchitecture* knownArchitecture = nullptr) noexcept
{
    const uint32_t nodeIndex = knownArchitecture ? knownArchitecture->nodeIndex : 0u;
    ScarlettPlacementEnvironment env = BuildPlacementEnvironmentFromHeadroom(
        headroom, inPlaceMode, staticGraphicsInPlaceEnabled, inPlaceUavOptIn, nodeIndex);
    if (knownArchitecture != nullptr) {
        env.architecture.uma = knownArchitecture->uma;
        env.architecture.cacheCoherentUma =
            knownArchitecture->uma && knownArchitecture->cacheCoherentUma;
        env.architecture.nodeIndex = knownArchitecture->nodeIndex;
        const bool gpuUploadAllowed =
            IsDiscreteGpuUploadHeapPolicyEnabled() &&
            !knownArchitecture->uma &&
            knownArchitecture->gpuUploadHeapSupported;
        env.architecture.gpuUploadHeapSupported = gpuUploadAllowed;
        env.gpuUploadPolicyEnabled = gpuUploadAllowed;
    }

    ScarlettResourcePlacementRequest effectiveRequest = request;
    if (headroom.hasBudget) {
        effectiveRequest.localVramUnderPressure =
            effectiveRequest.localVramUnderPressure || headroom.localVramUnderPressure;
        effectiveRequest.nonLocalUnderPressure =
            effectiveRequest.nonLocalUnderPressure || headroom.nonLocalUnderPressure;
        if (!effectiveRequest.availableLocalUploadHeadroomBytes.has_value()) {
            effectiveRequest.availableLocalUploadHeadroomBytes =
                headroom.availableLocalUploadHeadroomBytes;
        }
        if (effectiveRequest.largeBufferSpillBytes == 0ull) {
            effectiveRequest.largeBufferSpillBytes = headroom.dynamicLargeBufferSpillBytes;
        }
    }
    return DecideScarlettResourcePlacement(effectiveRequest, env);
}

// Unified device+budget placement entry point wrapping DecideScarlettResourcePlacement.
inline ScarlettPlacementDecision EvaluateScarlettResourcePlacement(
    ID3D12Device* device,
    const ScarlettResourcePlacementRequest& request,
    const ScarlettVramBudget* budget = nullptr,
    uint64_t barSlabBytes = 8ull * 1024ull * 1024ull,
    bool staticGraphicsInPlaceEnabled = false,
    bool inPlaceUavOptIn = false,
    const MemoryArchitecture* knownArchitecture = nullptr) noexcept
{
    const auto headroom = QueryDynamicGpuUploadHeadroom(device, budget, barSlabBytes);
    return EvaluateScarlettResourcePlacementFromHeadroom(
        headroom, request, QueryScarlettInPlaceHeapMode(),
        staticGraphicsInPlaceEnabled, inPlaceUavOptIn, knownArchitecture);
}

} // namespace pc_compat
