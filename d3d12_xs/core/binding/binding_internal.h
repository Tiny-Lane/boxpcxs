#pragma once

#include "../d3d12_xs_internal.h"
#include "uav_shadow_copy.h"
#include "../uma/uma_buffer_refresh.h"
#include "../../uma_upload/uma_upload_memory.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>

namespace pc_compat::d3d12_internal {

namespace binding_detail {

inline binding_common::BindingCacheVersion CaptureBindingCacheVersion(
    const ScarlettCommandList& list) noexcept
{
    return {descriptor_bridge_detail::HeapGeneration(),
        list.descriptors ? list.descriptors->DirectMirrorCacheEpoch() : 0ull,
        list.resourceRegistry ? list.resourceRegistry->MutationEpoch() : 0ull,
        list.cpuCopyMutationEpoch, list.recordingGeneration};
}

HRESULT ResolveTranslatedTable(
    const ScarlettDescriptorBridge& bridge, UINT64 titleHandle, UINT requestedCount,
    UINT minimumCount, bool requireFullSpan, bool cbvSnapshot,
    std::span<const uint32_t> halfSlots, std::span<const UINT> fallbackCounts,
    D3D12_GPU_DESCRIPTOR_HANDLE& gpu, ID3D12DescriptorHeap*& heap, UINT& index,
    D3D12_DESCRIPTOR_HEAP_TYPE& type,
    ComPtr<ScarlettDescriptorBridge::DynamicTableLease>& lease, UINT& resolvedCount) noexcept;

struct BoundDescriptorHeaps {
    ID3D12DescriptorHeap* view = nullptr;
    ID3D12DescriptorHeap* sampler = nullptr;
    UINT viewCapacity = 0u;
};

BoundDescriptorHeaps ResolveBoundDescriptorHeaps(
    std::span<ID3D12DescriptorHeap* const> heaps) noexcept;

bool CopyTitleTableBytes(void* dest, const void* source, SIZE_T bytes) noexcept;

UmaBufferRefreshContext MakeBindingUmaRefreshContext(
    ScarlettCommandList& list, ID3D12Device* device, bool* recordedGpuCopy = nullptr) noexcept;

void RefreshBufferShadowSource(
    const UmaBufferRefreshContext& context, const ScarlettDescriptorBridge::UavShadowEntry& shadow,
    UINT64 copyBytes, bool slotMemoryUsed, bool protectUntrackedWrites) noexcept;

UINT SyncBoundAliasTwins(ScarlettCommandList& list, ID3D12GraphicsCommandList* desktop,
    ID3D12Resource* const* twins, UINT count,
    std::span<ID3D12Resource* const> excluded = {},
    void (*retain)(void*, IUnknown*) noexcept = nullptr) noexcept;

bool ResolveTableViewTitleVaFromHandle(
    const ScarlettCommandList* list, UINT64 titleHandle, UINT32 dwordOffset,
    UINT64& outTitleVa, bool* outUav = nullptr) noexcept;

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

} // namespace binding_detail

} // namespace pc_compat::d3d12_internal
