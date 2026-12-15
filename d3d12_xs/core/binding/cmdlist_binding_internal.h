#pragma once

// Private cross-TU contract shared by the split command-list binding modules:
// - core/binding/cmdlist_compute_opt_state.cpp
// - core/d3d12_xs_cmdlist_binding.cpp

#include "../d3d12_xs_internal.h"
#include "descriptor_table_scan.h"
#include "uav_shadow_copy.h"

#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace pc_compat::scarlett_compute {
struct ComputeResourceAccess;
}

namespace pc_compat::d3d12_internal::binding_detail {
struct PreResolvedComputeBinding;
}

namespace pc_compat::d3d12_internal::cmdlist_binding_detail {

struct ScopedActiveComputeRefreshList {
    ScopedActiveComputeRefreshList(ScarlettCommandList* list, UINT64 gen) noexcept;
    ~ScopedActiveComputeRefreshList() noexcept;
};

struct ScopedFallbackComputeUavShadowSync {
    struct SyncedEntry {
        pc_compat::ScarlettDescriptorBridge::UavShadowEntry entry{};
        bool isBufferShadow = false;
    };

    ScarlettCommandList* list = nullptr;
    const pc_compat::ScarlettDescriptorBridge* descriptors = nullptr;
    ScopedFallbackComputeUavShadowSync* prev = nullptr;
    std::vector<SyncedEntry> synced;
    bool finished = false;

    ScopedFallbackComputeUavShadowSync(
        ScarlettCommandList* inList,
        const pc_compat::ScarlettDescriptorBridge* inDescriptors) noexcept;
    ~ScopedFallbackComputeUavShadowSync() noexcept;

    void CollectAndPreSync(
        const pc_compat::ScarlettDescriptorBridge* bridge,
        UINT64 titleHandle,
        UINT tableCount) noexcept;
    void Finish(bool recordedNative) noexcept;
};

HRESULT RefreshComputeTableUmaBuffersTrampoline(
    void* context,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    const TableResourceAccessSummary* accessSummary,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* accessLease) noexcept;



struct OptTranslatedComputeExec {
    bool isIndirect = false;
    bool mutatesRootConstants = false;
    std::span<const CommandSignatureMeta::ConstantArg> guestConstantArgs{};
    UINT groupsX = 0u;
    UINT groupsY = 0u;
    UINT groupsZ = 0u;
    UINT dispatchFlags = 0u;
    ID3D12CommandSignature* cmdSig = nullptr;
    UINT maxCount = 0u;
    ID3D12Resource* argBuffer = nullptr;
    UINT64 argOffset = 0ull;
    ID3D12Resource* countBuffer = nullptr;
    UINT64 countOffset = 0ull;
};

// A partial scan can contribute known resources but cannot certify the writer set.
struct TextureViewAccess {
    ComPtr<ID3D12Resource> resource;
    UINT firstMip = 0;
    UINT mipCount = UINT_MAX;
    UINT firstSlice = 0;
    UINT sliceCount = UINT_MAX;
    UINT plane = 0;
    bool write = false;
    DXGI_FORMAT uavFormat = DXGI_FORMAT_UNKNOWN;
    // Texture3D W slices are independent of the subresource array index.
    UINT firstW = 0u;
    // An explicit title barrier owns this mip. Never restore it to COMMON.
    bool titleOwnedUav = false;
};

struct AliasTableAccess {
    std::vector<ID3D12Resource*> boundTwins;
    std::vector<ID3D12Resource*> writers;
    std::vector<ComputeBufferAliasWriter> writerBounds;
    std::vector<TextureViewAccess> textures;
    bool complete = false;
    bool cacheable = false;
};

struct AliasTableScanGap {
    const char* reason = nullptr;
    UINT slot = UINT_MAX;
    UINT tokenKindAndGen = 0u;
    D3D12_UAV_DIMENSION dimension = D3D12_UAV_DIMENSION_UNKNOWN;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT64 resource = 0ull;
    const char* publicationOrigin = nullptr;
    UINT publicationSlotState = 0u;
    bool hasPublicationSlotState = false;
    bool hasPublicationToken = false;

    void Note(const char* why, UINT relativeSlot = UINT_MAX, UINT kindAndGen = 0u,
              const D3D12_UNORDERED_ACCESS_VIEW_DESC* view = nullptr,
              const ID3D12Resource* native = nullptr) noexcept
    {
        if (reason) return;
        reason = why;
        slot = relativeSlot;
        tokenKindAndGen = kindAndGen;
        if (view) {
            dimension = view->ViewDimension;
            format = view->Format;
        }
        resource = reinterpret_cast<UINT64>(native);
    }
};

struct OptComputeListState {
    using Lease = pc_compat::ScarlettDescriptorBridge::DynamicTableLease;
    struct DirectUavShadowTable {
        UINT64 titleHandle = 0ull;
        UINT count = 0u;
    };

    const ScarlettCommandList* list = nullptr;
    const ID3D12GraphicsCommandList* desktop = nullptr;
    UINT64 recGen = 0ull;
    UINT64 bindingIdentity = 0ull;
    binding_common::BindingCacheVersion bindingVersion{};
    const ScarlettDescriptorBridge* versionBridge = nullptr;
    bool isComputeQueueList = false;

    UINT heapCount = 0u;
    ID3D12DescriptorHeap* heapKey0 = nullptr;
    ID3D12DescriptorHeap* heapKey1 = nullptr;
    ID3D12DescriptorHeap* viewHeap = nullptr;
    UINT viewHeapNumDescriptors = 0u;
    ID3D12DescriptorHeap* samplerHeap = nullptr;
    const pc_compat::ScarlettDescriptorBridge* strideBridge = nullptr;
    ID3D12Resource* liveStride = nullptr;
    ID3D12PipelineState* retainedPso = nullptr;
    ID3D12RootSignature* retainedRoot = nullptr;
    ID3D12DescriptorHeap* retainedViewHeap = nullptr;
    ID3D12DescriptorHeap* retainedSamplerHeap = nullptr;
    ID3D12Resource* retainedStride = nullptr;
    // Borrowed from the current recording. Its AS versions, raw descriptors
    // and TLAS descriptors remain pinned through queue retirement.
    ID3D12DescriptorHeap* dynamicTlasHeap = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS dynamicTlasMapVa = 0ull;
    bool dynamicTlasContainsGeometry = false;
    UINT64 dynamicTlasGeneration = 0ull;
    UINT64 dynamicTlasMapping = 0ull;
    UINT64 dynamicTlasOwnerEpoch = 0ull;

    UINT64 bindFilterEpoch = UINT64_MAX;
    ID3D12DescriptorHeap* lastFallbackViewHeap = nullptr;
    ID3D12DescriptorHeap* lastFallbackSamplerHeap = nullptr;
    ID3D12RootSignature* lastDesktopRoot = nullptr;
    ID3D12PipelineState* lastDesktopPso = nullptr;
    UINT lastUdParam = UINT_MAX;
    UINT lastUdCount = 0u;
    std::array<uint32_t, pc_compat::translated_shader_cache::kMaxUserDataDwords> lastUdDwords{};
    uint64_t lastRootVaValidMask = 0ull;
    std::array<D3D12_GPU_VIRTUAL_ADDRESS, 32u> lastRootVas{};

    // Reusable per-dispatch scratch storage to eliminate heap churn in
    // TryRecordTranslatedComputeOptimized. Any ComPtr-bearing scratch vectors
    // MUST be cleared via ClearDispatchScratchRefs() before returning.
    std::vector<ID3D12Resource*> scratchUavBarrierResources;
    std::vector<ComputeBufferAliasWriter> scratchAliasWriters;
    std::vector<ComputeBufferAliasCopy> scratchAliasCopies;
    std::vector<const Lease*> scratchUavShadowLeases;
    std::vector<DirectUavShadowTable> scratchDirectUavShadowTables;
    std::vector<ID3D12Resource*> scratchBoundAliasTwins;
    std::vector<TextureViewAccess> scratchTextureViews;
    std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry> scratchSyncedUavEntries;
    DescriptorTableScan scratchScan{};
    AliasTableAccess scratchAliasAccess{};

    void ClearDispatchScratchRefs() noexcept
    {
        scratchTextureViews.clear();
        scratchSyncedUavEntries.clear();
        scratchAliasAccess.textures.clear();
        scratchAliasCopies.clear();
    }

    void InvalidateBindFilter() noexcept;

    void ResetForGeneration(
        const ScarlettCommandList* inList,
        ID3D12GraphicsCommandList* inDesktop,
        binding_common::BindingCacheVersion version) noexcept;

};

OptComputeListState* AcquireOptComputeListState(
    const ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop) noexcept;

HRESULT PrepareComputeTextureViews(
    ScarlettCommandList& list, std::span<const TextureViewAccess> views,
    std::span<const pc_compat::ScarlettDescriptorBridge::UavShadowEntry> shadows) noexcept;

HRESULT CollectDirectTextureWrites(ScarlettCommandList& list, ID3D12DescriptorHeap* heap,
    std::vector<TextureViewAccess>& views, UINT64& epoch) noexcept;

void AppendUniqueResource(std::vector<ID3D12Resource*>& resources, ID3D12Resource* resource);

void AppendTableUavAccess(AliasTableAccess& access, ID3D12Resource* resource,
                          const D3D12_UNORDERED_ACCESS_VIEW_DESC& view, bool collectUavTextures,
                          const UavAccessEntry* storedFacts = nullptr);

void ScanTableAliasAccessInto(
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    const DescriptorTableScan* scan,
    bool scanUavs,
    bool collectSrvTextures,
    bool collectUavTextures,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    AliasTableAccess& outAccess,
    AliasTableScanGap* gap = nullptr,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease = nullptr);

// Single-flag compatibility wrapper: maps collectTextures to both collections.
void ScanTableAliasAccessInto(
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    const DescriptorTableScan* scan,
    bool scanUavs,
    bool collectTextures,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    AliasTableAccess& outAccess,
    AliasTableScanGap* gap = nullptr,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease = nullptr);

AliasTableAccess ScanTableAliasAccess(
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    const DescriptorTableScan* scan = nullptr,
    bool scanUavs = true,
    bool collectTextures = false,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens = {});

void SyncCrossFormatAliasTwinsBeforeCompute(
    ScarlettCommandList& list,
    ID3D12GraphicsCommandList* desktop,
    std::span<ID3D12Resource* const> boundTwins) noexcept;

void MarkCrossFormatAliasSourcesAfterCompute(
    std::span<ID3D12Resource* const> writers, bool unknownWrites) noexcept;

// Recording-time candidates, not proof of execution or a particular byte write.
// Opaque writes are explicitly represented by a null resource.
void TraceIndirectProducer(
    const ScarlettCommandList& list,
    const uint8_t* sha,
    ID3D12Resource* const* resources,
    UINT count,
    ID3D12Resource* const* extras,
    UINT extraCount,
    bool opaque,
    bool indirect) noexcept;

struct OptSpecialUdHelper {
    const ScarlettCommandList* self = nullptr;
    bool hasCachedViewAddr = false;
    uint8_t cachedTableSlot = 0u;
    uint32_t cachedDwordOffset = 0u;
    bool cachedViewOk = false;
    bool cachedViewUav = false;
    uint64_t cachedViewTitleVa = 0ull;
    uint64_t cachedViewSpanBytes = 0ull;

    static bool ResolveViewAddress(
        void* raw, uint8_t tableSlot, uint32_t dwordOffset, uint64_t& outTitleVa) noexcept;
    static bool ResolveRootAddress(
        void* raw, uint8_t rootSlot, uint64_t& outTitleVa) noexcept;
};

bool IsOptComputeRootVaCompat(
    const pc_compat::scarlett_compute::ResolvedRootGpuVa& r,
    D3D12_ROOT_PARAMETER_TYPE ptype) noexcept;

struct OptResolvedTableInfo {
    UINT64 titleHandle = 0ull;
    UINT requestedCount = 0u;
    UINT heapIndex = 0u;
    bool isSampler = false;
    uint64_t halfViewSig = 0ull;
    UINT resolvedCount = 0u;
    bool cbvVerified = false;
    uint8_t rawUavDwordMask = 0u;
    uint8_t preparedAccess = 0u;
    // The command-list recording retains the lease through this dispatch.
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease = nullptr;
};

using OptDirectUavShadowTable = OptComputeListState::DirectUavShadowTable;

[[nodiscard]] HRESULT CollectAndSyncOptUavShadows(
    ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop,
    const UmaBufferRefreshContext& tableRefreshCtx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    std::span<const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* const> leases,
    std::span<const OptDirectUavShadowTable> directTables,
    std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry>& synced,
    bool primaryUavsOnly = false) noexcept;

// Descriptor heap identity changes invalidate the dependent table and stride caches.
void RefreshOptComputeHeapState(
    OptComputeListState& state,
    std::span<ID3D12DescriptorHeap* const> activeDesktopHeaps) noexcept;

void ApplyOptComputePipelineBindings(
    ID3D12GraphicsCommandList* desktop,
    OptComputeListState& state,
    ID3D12DescriptorHeap* fallbackSamplerHeap,
    ID3D12RootSignature* targetRoot,
    ID3D12PipelineState* targetPso,
    UINT udParam, UINT udCount, const uint32_t* udDwords) noexcept;

void BindOptComputeRootVa(
    ID3D12GraphicsCommandList* desktop,
    OptComputeListState& state,
    UINT paramIdx, D3D12_ROOT_PARAMETER_TYPE ptype,
    D3D12_GPU_VIRTUAL_ADDRESS gpuVa) noexcept;

} // namespace pc_compat::d3d12_internal::cmdlist_binding_detail
