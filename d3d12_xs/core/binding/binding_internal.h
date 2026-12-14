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

// Keep the same physical UAV that passed the descriptor checks until
// graphics has recorded its hazards, even for unleased direct handles.
struct NativeUavBinding {
    ComPtr<ID3D12Resource> resource;
    D3D12_UNORDERED_ACCESS_VIEW_DESC desc;
};

bool MatchesNativeViews(
    std::span<const translated_shader_cache::NativeView> views, UINT slot, UINT count,
    const ScarlettDescriptorBridge& bridge, const ScarlettDescriptorBridge::DynamicTableLease* lease,
    UINT64 handle, ID3D12DescriptorHeap* visible, std::span<uint32_t> viewMask,
    std::vector<NativeUavBinding>* uavs = nullptr) noexcept;

inline binding_common::BindingCacheVersion CaptureBindingCacheVersion(
    const ScarlettCommandList& list) noexcept
{
    return {descriptor_bridge_detail::HeapGeneration(),
        list.descriptors ? list.descriptors->DirectMirrorCacheEpoch() : 0ull,
        list.resourceRegistry ? list.resourceRegistry->MutationEpoch() : 0ull,
        list.cpuCopyMutationEpoch, list.recordingGeneration};
}

// reuseOnly=true permits reusing an existing lease only: no materialization,
// staging, or new allocation, and a miss returns DXGI_ERROR_NOT_FOUND.
HRESULT ResolveTranslatedTable(
    const ScarlettDescriptorBridge& bridge, UINT64 titleHandle, UINT requestedCount,
    UINT minimumCount, bool requireFullSpan, bool cbvSnapshot,
    std::span<const uint32_t> halfSlots, std::span<const UINT> fallbackCounts,
    D3D12_GPU_DESCRIPTOR_HANDLE& gpu, ID3D12DescriptorHeap*& heap, UINT& index,
    D3D12_DESCRIPTOR_HEAP_TYPE& type,
    ComPtr<ScarlettDescriptorBridge::DynamicTableLease>& lease, UINT& resolvedCount,
    uint8_t rawUavDwordMask = 0u,
    std::span<const ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens = {},
    bool reuseOnly = false,
    const ScarlettDescriptorBridge::TableMutationStamp* initialSnapshotStamp = nullptr) noexcept;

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

HRESULT RefreshComputeTableUmaBuffersSmart(
    const UmaBufferRefreshContext& context,
    const ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    const TableResourceAccessSummary* accessSummary = nullptr,
    const ScarlettDescriptorBridge::DynamicTableLease* accessLease = nullptr) noexcept;

bool RefreshBufferShadowSource(
    const UmaBufferRefreshContext& context, const ScarlettDescriptorBridge::UavShadowEntry& shadow,
    UINT64 copyBytes, bool slotMemoryUsed, bool protectUntrackedWrites) noexcept;

UINT SyncBoundAliasTwins(ScarlettCommandList& list, ID3D12GraphicsCommandList* desktop,
    ID3D12Resource* const* twins, UINT count,
    std::span<ID3D12Resource* const> excluded = {},
    void (*retain)(void*, IUnknown*) noexcept = nullptr) noexcept;

bool ResolveTableViewTitleVaFromHandle(
    const ScarlettCommandList* list, UINT64 titleHandle, UINT32 dwordOffset,
    UINT64& outTitleVa, bool* outUav = nullptr, UINT64* outSpanBytes = nullptr) noexcept;

// Resolves a table slot to its RTAS title VA for compute and graphics table
// binding. Pending RAW tokens are materialized first; only an SRV whose
// descriptor is a raytracing acceleration structure with a nonzero Location
// yields a title VA.
inline bool ResolveTableTlasTitleVaFromHandle(
    const ScarlettCommandList* list, UINT64 titleHandle, UINT32 dwordOffset,
    UINT64& outTitleVa) noexcept
{
    outTitleVa = 0ull;
    if (!list) {
        return false;
    }
    if (ResolveTableViewTitleVaFromHandle(list, titleHandle, dwordOffset, outTitleVa) &&
        outTitleVa != 0ull) {
        return true;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    const Bridge* const descriptors = list->descriptors.get();
    if (!descriptors) {
        return false;
    }
    const UINT64 descIdx = static_cast<UINT64>(dwordOffset / 8u);
    Bridge::CpuMirrorToken tok{};
    if (!CopyTitleTableBytes(
            &tok,
            reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle)) +
                static_cast<SIZE_T>(descIdx) * sizeof(Bridge::CpuMirrorToken),
            sizeof(tok)) ||
        tok.magic != Bridge::kCpuMirrorTokenMagic) {
        return false;
    }
    Bridge::CpuMirrorToken effectiveTok = tok;
    if (Bridge::IsPendingRawToken(tok)) {
        Bridge::PendingRawMaterializeResult matRes{};
        if (descriptors->ResolvePendingRawTokenForExternal(tok, effectiveTok, &matRes) && matRes.ok) {
            if (!matRes.isUav && !matRes.useDefaultDesc &&
                matRes.srvDesc.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE &&
                matRes.srvDesc.RaytracingAccelerationStructure.Location != 0ull) {
                outTitleVa = matRes.srvDesc.RaytracingAccelerationStructure.Location;
                return true;
            }
            if (matRes.isNull) {
                return false;
            }
        }
    }
    const uint8_t kind = static_cast<uint8_t>(effectiveTok.kindAndGen & 0xFu);
    if (kind == Bridge::kCpuMirrorKindUav || kind == Bridge::kCpuMirrorKindLazyUav ||
        kind == Bridge::kCpuMirrorKindCbv) {
        return false;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    ComPtr<ID3D12Resource> resource;
    descriptors->InspectCpuMirrorSrv(effectiveTok, srvDesc, resource);
    if (srvDesc.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE &&
        srvDesc.RaytracingAccelerationStructure.Location != 0ull) {
        outTitleVa = srvDesc.RaytracingAccelerationStructure.Location;
        return true;
    }
    return false;
}

// Resolves the real bounded byte window for an ordinary UAV written title VA
// from descriptor span, resource registry backing, or registered address ranges.
UINT64 ResolveWrittenAddressWindowBytes(
    const ScarlettCommandList* list, UINT64 titleVa, UINT64 viewSpanBytes = 0ull) noexcept;

struct ComputeRootVaResolveContext {
    pc_compat::ScarlettResourceAddressRegistry* registry = nullptr;
    ID3D12Device* desktopDevice = nullptr;
    ID3D12GraphicsCommandList* desktopList = nullptr;
    pc_compat::scarlett_compute::UmaRootBufferPool* umaPool = nullptr;
    std::shared_ptr<const void> ownerToken;
    UINT64 registryId = 0ull;
    UINT64 registryEpoch = 0ull;
    struct NativeRootMicroEntry {
        UINT64 titleVa = 0ull;
        D3D12_ROOT_PARAMETER_TYPE paramType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        UINT64 baseAddress = 0ull;
        UINT64 backingBytes = 0ull;
        UINT64 offset = 0ull;
        UINT64 nativeBaseOffset = 0ull;
        UINT64 remainingBytes = 0ull;
        UINT64 token = 0ull;
        D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull;
        D3D12_RESOURCE_DESC desc{};
        ComPtr<ID3D12Resource> resource;
        bool isProjectedBuffer = false;
    };
    std::array<NativeRootMicroEntry, 4> nativeMicroCache{};
    UINT nativeMicroCount = 0u;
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

} // namespace binding_detail

} // namespace pc_compat::d3d12_internal
