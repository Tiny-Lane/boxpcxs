#pragma once

#include "../d3d12_xs_internal.h"
#include "../../uma_upload/uma_upload_memory.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>

namespace pc_compat::d3d12_internal {

void EnsureNativeIaBuffersStaged(ScarlettCommandList* self) noexcept;

namespace binding_detail {

bool ResolveTableViewTitleVaFromHandle(
    const ScarlettCommandList* list, UINT64 titleHandle, UINT32 dwordOffset,
    UINT64& outTitleVa) noexcept;

inline constexpr UINT64 kComputeUmaMaxBoundsExpandBytes = 64ull * 1024ull * 1024ull;

inline bool IsProcessShuttingDown() noexcept
{
    using RtlDllShutdownInProgressFn = BOOLEAN(WINAPI*)();
    static const RtlDllShutdownInProgressFn s_fn = []() noexcept -> RtlDllShutdownInProgressFn {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll ? reinterpret_cast<RtlDllShutdownInProgressFn>(
                           GetProcAddress(ntdll, "RtlDllShutdownInProgress"))
                     : nullptr;
    }();
    return s_fn && s_fn() != 0;
}

inline uint64_t PackComputePsv0CacheKey(const pc_compat::ComputePsv0Counts& psv0) noexcept
{
    if (!psv0.parsed) {
        return 0ull;
    }
    return 1ull |
        (static_cast<uint64_t>(psv0.cbvCount & 0xFFu) << 8u) |
        (static_cast<uint64_t>(psv0.srvCount & 0xFFu) << 16u) |
        (static_cast<uint64_t>(psv0.uavCount & 0xFFu) << 24u) |
        (static_cast<uint64_t>(psv0.samplerCount & 0xFFu) << 32u) |
        (static_cast<uint64_t>(psv0.totalResources & 0xFFFFu) << 40u);
}

struct ComputeRootVaResolveContext {
    pc_compat::ScarlettResourceAddressRegistry* registry = nullptr;
    ID3D12Device* desktopDevice = nullptr;
    ID3D12GraphicsCommandList* desktopList = nullptr;
    pc_compat::scarlett_compute::UmaRootBufferPool* umaPool = nullptr;
    std::shared_ptr<const void> ownerToken;
    UINT64 registryEpoch = 0ull;
    struct NativeSpanMicroEntry {
        UINT64 baseTitleVa = 0ull;
        UINT64 validBytes = 0ull;
        D3D12_GPU_VIRTUAL_ADDRESS baseGpuVa = 0ull;
        D3D12_RESOURCE_DESC desc{};
        ComPtr<ID3D12Resource> resource;
    };
    std::array<NativeSpanMicroEntry, 4> nativeMicroCache{};
    UINT nativeMicroCount = 0u;
};

struct ComputeRootProbeSlot {
    enum class Kind : UINT8 {
        None = 0u,
        Table = 1u,
        C32 = 2u,
        Cbv = 3u,
        Srv = 4u,
        Uav = 5u,
    };
    struct Param {
        Kind kind = Kind::None;
        UINT64 value = 0ull;
        UINT c32Count = 0u;
        std::array<UINT32, 32> c32Values{};
    };

    const ScarlettCommandList* list = nullptr;
    UINT64 recordingGeneration = 0ull;
    const void* root = nullptr;
    const void* lastUnregisteredPso = nullptr;
    UINT64 useSeq = 0ull;
    std::array<Param, 16> params{};
};

std::shared_ptr<const pc_compat::scarlett_compute::RootSignatureCatalog::Entry>
LookupCachedRootSignature(
    const pc_compat::scarlett_compute::RootSignatureCatalog* catalog,
    const void* root) noexcept;

std::shared_ptr<const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry>
LookupCachedComputePipeline(
    const pc_compat::scarlett_compute::ComputePipelineRegistry* registry,
    const void* titlePipeline) noexcept;

UINT_PTR ResolveCallerRvaCached(void* caller) noexcept;

bool TryFastLookupComputeRootUmaTls(
    const void* registryKey,
    UINT64 registryEpoch,
    ID3D12Device* device,
    const void* ownerKey,
    UINT64 titleVa,
    D3D12_ROOT_PARAMETER_TYPE paramType,
    UINT64 minRequiredBytes,
    pc_compat::scarlett_compute::ResolvedRootGpuVa& out) noexcept;

bool ResolveComputeRootUma(
    const void* registryKey,
    UINT64 registryEpoch,
    ID3D12Device* device,
    const std::shared_ptr<const void>& ownerShared,
    UINT64 titleVa,
    D3D12_ROOT_PARAMETER_TYPE paramType,
    UINT64 minRequiredBytes,
    pc_compat::scarlett_compute::ResolvedRootGpuVa& out,
    bool* outCreatedNew = nullptr,
    bool* outBoundsRecovered = nullptr) noexcept;

bool CanSatisfyComputeBufferParam(
    D3D12_ROOT_PARAMETER_TYPE paramType,
    const D3D12_RESOURCE_DESC& desc,
    UINT64 offset,
    UINT64 backingBytes) noexcept;

bool ResolveComputeRootGpuVa(
    void* context,
    UINT64 titleVa,
    D3D12_ROOT_PARAMETER_TYPE paramType,
    pc_compat::scarlett_compute::ResolvedRootGpuVa& out) noexcept;

void TraceSampledComputeSkipDiagnostic(
    UINT slot,
    const ScarlettCommandList* self,
    const pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport& report,
    void* caller) noexcept;

void TraceComputeDispatchCountersSummary(const char* trigger, UINT64 sample) noexcept;

ComputeRootProbeSlot& AcquireComputeProbeSlot(const ScarlettCommandList* self) noexcept;

void StageComputeProbeC32(
    const ScarlettCommandList* self,
    UINT rootParameterIndex,
    const UINT32* values,
    UINT count,
    UINT destOffset) noexcept;

UINT64 EstimateKnownKernelMinRootBytes(
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry* pso,
    UINT failedParamIndex,
    UINT gx,
    const ComputeRootProbeSlot& probeSlot) noexcept;

void TraceSampledPedSkinningComputeProbe(
    UINT slot,
    const ScarlettCommandList* self,
    const pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport& report,
    UINT gx,
    UINT gy,
    UINT gz,
    void* caller) noexcept;

} // namespace binding_detail

} // namespace pc_compat::d3d12_internal
