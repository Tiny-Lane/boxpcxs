#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d12.h>

#include "scarlett_memory_domains.h"
#include "../scarlett_gpu_shared_memory.h"
#include "scarlett_physical_budget.h"

#include <algorithm>
#include <cstdint>

namespace pc_compat {

static_assert(kScarlettInPlaceMinBytes == ScarlettInPlaceHeap::kAlignmentBytes,
              "kScarlettInPlaceMinBytes must match ScarlettInPlaceHeap::kAlignmentBytes");

// This is a soft limit on tracked optional GPU_UPLOAD allocations. Parallel
// creators can observe the same remaining bytes; the native driver still
// decides each allocation and callers retain their regular fallback path.
inline constexpr uint64_t kScarlettTrackedBarSoftLimitBytes = 256ull * 1024ull * 1024ull;

inline uint64_t AvailableTrackedBarUploadBytes(const PhysicalMemoryAccount* account) noexcept
{
    const uint64_t liveBytes = account ? account->LiveTrackedBarUploadBytes() : 0ull;
    return kScarlettTrackedBarSoftLimitBytes - (std::min)(liveBytes, kScarlettTrackedBarSoftLimitBytes);
}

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
inline bool SupportsDiscreteGpuUploadHeap(const MemoryArchitecture& architecture) noexcept
{
    return !architecture.uma && architecture.gpuUploadHeapSupported && IsDiscreteGpuUploadHeapPolicyEnabled();
}

// The placement policy consumes the actual adapter capabilities and physical
// account directly. A BAR slot cap cannot grant L0 in-place capability.
inline ScarlettPlacementEnvironment QueryScarlettPlacementEnvironment(
    ID3D12Device* device,
    ScarlettInPlaceHeapMode inPlaceMode,
    const PhysicalMemoryAccount* account = nullptr,
    const MemoryArchitecture* knownArchitecture = nullptr) noexcept
{
    ScarlettPlacementEnvironment env{};
    env.architecture = knownArchitecture ? *knownArchitecture : QueryCachedMemoryArchitecture(device);
    env.gpuUploadPolicyEnabled = SupportsDiscreteGpuUploadHeap(env.architecture);
    if (env.gpuUploadPolicyEnabled) {
        env.maxSingleDirectUploadBytes = (std::min)(
            kScarlettDirectGpuUploadMaxBytes, AvailableTrackedBarUploadBytes(account));
    }
    env.inPlacePolicyEnabled = (inPlaceMode != ScarlettInPlaceHeapMode::Disabled);
    env.inPlaceForceOn = (inPlaceMode == ScarlettInPlaceHeapMode::ForceOn);
    if (device && env.inPlacePolicyEnabled) {
        const auto inPlaceCaps = ProbeScarlettInPlaceHeapCapabilities(device);
        env.inPlaceAddressSupported = inPlaceCaps.SupportsAddressZeroCopy();
        env.inPlaceFileMappingSupported = inPlaceCaps.supportsOpenFromFileMapping;
        env.inPlaceAddressWriteCombined = inPlaceCaps.addressHeapIsWriteCombined;
        env.inPlaceFileMappingWriteCombined = inPlaceCaps.fileMappingHeapIsWriteCombined;
        env.inPlaceAddressUavSupported = inPlaceCaps.SupportsAddressPlacedBufferUav();
        env.inPlaceFileMappingUavSupported = inPlaceCaps.SupportsFileMappingPlacedBufferUav();
        env.inPlaceUavSupported = inPlaceCaps.supportsPlacedBufferUav ||
                                  env.inPlaceAddressUavSupported || env.inPlaceFileMappingUavSupported;
    }
    return env;
}

// Unified device placement entry point wrapping DecideScarlettResourcePlacement.
inline ScarlettPlacementDecision EvaluateScarlettResourcePlacement(
    ID3D12Device* device,
    const ScarlettResourcePlacementRequest& request,
    ScarlettInPlaceHeapMode inPlaceMode,
    const PhysicalMemoryAccount* account,
    bool staticGraphicsInPlaceEnabled = false,
    const MemoryArchitecture* knownArchitecture = nullptr) noexcept
{
    auto env = QueryScarlettPlacementEnvironment(device, inPlaceMode, account, knownArchitecture);
    env.staticGraphicsInPlaceEnabled = staticGraphicsInPlaceEnabled;
    return DecideScarlettResourcePlacement(request, env);
}

} // namespace pc_compat
