#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d12.h>

#include "../scarlett_gpu_shared_memory.h"
#include "../scarlett_vram_budget.h"

#include <cstdint>

namespace pc_compat {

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

// Checks environment toggle and adapter OPTIONS16.GPUUploadHeapSupported on discrete GPUs.
inline bool SupportsDiscreteGpuUploadHeap(ID3D12Device* device) noexcept
{
    static const bool enabled = []() noexcept {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"PC_COMPAT_GPU_UPLOAD_HEAP", value, 2u) != 1u ||
               value[0] != L'0';
    }();
    if (!enabled || !device) {
        return false;
    }

    struct CachedSupport {
        LUID adapter{};
        bool known = false;
        bool supported = false;
    };
    static thread_local CachedSupport cached{};
    const auto adapter = device->GetAdapterLuid();
    if (cached.known && cached.adapter.LowPart == adapter.LowPart &&
        cached.adapter.HighPart == adapter.HighPart) {
        return cached.supported;
    }

    D3D12_FEATURE_DATA_ARCHITECTURE1 arch{};
    D3D12_FEATURE_DATA_D3D12_OPTIONS16 options{};
    const bool supported = SUCCEEDED(device->CheckFeatureSupport(
                               D3D12_FEATURE_ARCHITECTURE1, &arch, sizeof(arch))) &&
                           !arch.UMA &&
                           SUCCEEDED(device->CheckFeatureSupport(
                               D3D12_FEATURE_D3D12_OPTIONS16, &options, sizeof(options))) &&
                           options.GPUUploadHeapSupported;
    cached = {adapter, true, supported};
    return supported;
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

// Hardware-probed check for in-place file-mapping heaps (OpenExistingHeapFromFileMapping).
inline bool SupportsInPlaceFileMappingHeap(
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
    if (mode == ScarlettInPlaceHeapMode::Auto && !caps.supportsOpenFromFileMapping) {
        return false;
    }
    if (requireCpuReadbackSafe && caps.fileMappingHeapIsWriteCombined) {
        return false;
    }
    return mode == ScarlettInPlaceHeapMode::ForceOn || caps.supportsOpenFromFileMapping;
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
    if (device && QueryScarlettInPlaceHeapMode() != ScarlettInPlaceHeapMode::Disabled) {
        const auto inPlaceCaps = ProbeScarlettInPlaceHeapCapabilities(device);
        state.inPlaceAddressSupported = inPlaceCaps.SupportsAddressZeroCopy();
        state.inPlaceFileMappingSupported = inPlaceCaps.supportsOpenFromFileMapping;
        state.inPlaceAddressWriteCombined = inPlaceCaps.addressHeapIsWriteCombined;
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

// Size-aware check for dynamic CPU-write, GPU-read buffers driven by remaining local VRAM.
inline bool UseGpuUploadForDynamicBuffer(
    ID3D12Device* device,
    uint64_t allocationBytes,
    const ScarlettVramBudget* budget = nullptr) noexcept
{
    if (allocationBytes == 0ull) {
        return false;
    }
    const auto state = QueryDynamicGpuUploadHeadroom(device, budget);
    if (!state.hardwareSupported) {
        return false;
    }
    if (!state.hasBudget) {
        return true;
    }
    return !state.localVramUnderPressure &&
           allocationBytes <= state.availableLocalUploadHeadroomBytes &&
           allocationBytes <= state.maxSingleDirectUploadBytes;
}

// Dynamic per-copy BAR vs system staging selector driven by live DXGI headroom.
// Strictly refuses BAR (write-combined) whenever CPU readback is needed.
inline bool ShouldUseBarForCopySize(
    ID3D12Device* device,
    uint64_t copyBytes,
    bool cpuReadbackNeeded = false,
    const ScarlettVramBudget* budget = nullptr,
    uint64_t barSlabBytes = 8ull * 1024ull * 1024ull) noexcept
{
    if (copyBytes == 0ull || cpuReadbackNeeded) {
        return false;
    }
    const auto state = QueryDynamicGpuUploadHeadroom(device, budget, barSlabBytes);
    if (!state.hardwareSupported) {
        return false;
    }
    if (!state.hasBudget) {
        return copyBytes <= 64ull * 1024ull;
    }
    return !state.localVramUnderPressure &&
           state.maxBarStagingBudgetBytes >= barSlabBytes &&
           copyBytes <= state.maxBarCopyBytes &&
           copyBytes <= state.availableLocalUploadHeadroomBytes;
}

// Chooses between zero-copy in-place heap, discrete ReBAR GPU_UPLOAD,
// CacheCoherentUMA write-back L0, and system UPLOAD heap using live DXGI
// LOCAL + NON_LOCAL remaining budgets. Never routes CPU-readback workloads
// into write-combined memory.
inline ScarlettBufferUploadDecision SelectDynamicBufferUploadPath(
    ID3D12Device* device,
    uint64_t allocationBytes,
    bool hasExistingCpuBacking,
    bool cpuReadbackNeeded,
    bool isLongLivedPool,
    const ScarlettVramBudget* budget = nullptr,
    uint64_t barSlabBytes = 8ull * 1024ull * 1024ull) noexcept
{
    ScarlettBufferUploadDecision decision{};
    decision.headroom = QueryDynamicGpuUploadHeadroom(device, budget, barSlabBytes);
    decision.recommendedStagingCapBytes = decision.headroom.hasBudget
        ? decision.headroom.dynamicSystemStagingCapBytes
        : ScarlettVramBudget::kDiscreteTightStagingCapBytes;

    if (allocationBytes == 0ull || !device) {
        return decision;
    }

    // 1. Prefer zero-copy in-place heap for CPU-backed physical/constant/skinning
    //    pools (>= 64 KiB) to eliminate RAM <-> dxgiNonLocal duplication.
    const bool inPlaceEligibleSize =
        allocationBytes >= ScarlettInPlaceHeap::kAlignmentBytes &&
        allocationBytes <= (512ull * 1024ull * 1024ull);
    const bool inPlaceSafeForCpuRead =
        !cpuReadbackNeeded || !decision.headroom.inPlaceAddressWriteCombined;
    const uint64_t spillThreshold = (decision.headroom.dynamicLargeBufferSpillBytes > 0ull)
        ? decision.headroom.dynamicLargeBufferSpillBytes
        : ScarlettVramBudget::kLargeBufferThresholdBytes;
    const bool benefitsFromZeroCopy =
        isLongLivedPool ||
        allocationBytes >= spillThreshold ||
        decision.headroom.localVramUnderPressure ||
        decision.headroom.nonLocalUnderPressure;

    if (hasExistingCpuBacking && inPlaceEligibleSize && inPlaceSafeForCpuRead &&
        benefitsFromZeroCopy &&
        (decision.headroom.inPlaceAddressSupported ||
         decision.headroom.inPlaceFileMappingSupported ||
         QueryScarlettInPlaceHeapMode() == ScarlettInPlaceHeapMode::ForceOn)) {
        decision.path = ScarlettUploadPath::InPlaceZeroCopyHeap;
        decision.allowCpuReadback = !decision.headroom.inPlaceAddressWriteCombined;
        decision.requiresStagingCopy = false;
        return decision;
    }

    // 2. Discrete ReBAR GPU_UPLOAD heap: strictly write-only from CPU (never WC readback)
    //    and dynamically gated by remaining DXGI local upload headroom.
    if (!cpuReadbackNeeded && decision.headroom.hardwareSupported) {
        const bool fitsLocal = !decision.headroom.hasBudget ||
            (!decision.headroom.localVramUnderPressure &&
             allocationBytes <= decision.headroom.availableLocalUploadHeadroomBytes &&
             allocationBytes <= decision.headroom.maxSingleDirectUploadBytes);
        if (fitsLocal) {
            decision.path = ScarlettUploadPath::DiscreteGpuUploadBar;
            decision.allowCpuReadback = false;
            decision.requiresStagingCopy = false;
            return decision;
        }
    }

    // 3. CacheCoherentUMA write-back L0 heap avoids redundant staging copies on iGPUs.
    if (decision.headroom.isUma && decision.headroom.isCacheCoherentUma) {
        decision.path = ScarlettUploadPath::UmaWriteBackL0;
        decision.allowCpuReadback = true;
        decision.requiresStagingCopy = false;
        return decision;
    }

    // 4. Safe system UPLOAD fallback governed by dynamic non-local staging caps.
    decision.path = ScarlettUploadPath::SystemUploadHeap;
    decision.allowCpuReadback = true;
    decision.requiresStagingCopy = hasExistingCpuBacking;
    return decision;
}

} // namespace pc_compat
