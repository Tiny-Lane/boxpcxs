#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d12.h>

#include "scarlett_memory_domains.h"
#include "../scarlett_gpu_shared_memory.h"
#include "scarlett_physical_budget.h"

#include <cstdint>

namespace pc_compat {

static_assert(kScarlettInPlaceMinBytes == ScarlettInPlaceHeap::kAlignmentBytes,
              "kScarlettInPlaceMinBytes must match ScarlettInPlaceHeap::kAlignmentBytes");
static_assert(kScarlettDefaultLargeBufferSpillBytes == 16ull * 1024ull * 1024ull,
              "kScarlettDefaultLargeBufferSpillBytes must be 16 MiB");

struct GpuUploadHeadroomState {
    bool hardwareSupported = false;
    bool hasBudget = false;
    bool localVramUnderPressure = false;
    bool isUma = false;
    bool isCacheCoherentUma = false;
    bool inPlaceAddressSupported = false;
    bool inPlaceFileMappingSupported = false;
    bool inPlaceAddressWriteCombined = false;
    bool inPlaceFileMappingWriteCombined = false;
    bool inPlaceAddressUavSupported = false;
    bool inPlaceFileMappingUavSupported = false;
    bool inPlacePlacedBufferUavSupported = false;
    uint64_t availableLocalUploadHeadroomBytes = 0;
    uint64_t maxSingleDirectUploadBytes = 0;
    uint64_t maxBarStagingBudgetBytes = 0;
    uint64_t maxBarCopyBytes = 0;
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

// Query local headroom for BAR/GPU_UPLOAD and pressure and caps for staging/in-place placement.
inline GpuUploadHeadroomState QueryDynamicGpuUploadHeadroom(
    ID3D12Device* device) noexcept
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

    return state;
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
    return env;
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

    // No budget observation exists: placement requests keep exactly the
    // caller-provided pressure/budget fields.
    return DecideScarlettResourcePlacement(request, env);
}

// Unified device placement entry point wrapping DecideScarlettResourcePlacement.
inline ScarlettPlacementDecision EvaluateScarlettResourcePlacement(
    ID3D12Device* device,
    const ScarlettResourcePlacementRequest& request,
    bool staticGraphicsInPlaceEnabled = false,
    bool inPlaceUavOptIn = false,
    const MemoryArchitecture* knownArchitecture = nullptr) noexcept
{
    const auto headroom = QueryDynamicGpuUploadHeadroom(device);
    return EvaluateScarlettResourcePlacementFromHeadroom(
        headroom, request, QueryScarlettInPlaceHeapMode(),
        staticGraphicsInPlaceEnabled, inPlaceUavOptIn, knownArchitecture);
}

} // namespace pc_compat
