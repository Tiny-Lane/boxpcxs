#pragma once

// Private cross-TU contract shared by the split command-list binding modules:
// - core/binding/cmdlist_compute_opt_state.cpp
// - core/d3d12_xs_cmdlist_binding.cpp

#include "../d3d12_xs_internal.h"
#include "../uma/uma_buffer_refresh.h"
#include "uav_shadow_copy.h"
#include "../../translated/translated_ambient_pass.h"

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
struct OptComputeTableScan;
}

namespace pc_compat::d3d12_internal::translated_gfx_detail {
// Synchronizes CPU-updated UMA textures referenced by a translated descriptor table
// (shared by both graphics draws and compute dispatches).
void SyncTranslatedTableUmaTextures(
    ScarlettCommandList& list,
    UINT64 titleHandle,
    UINT tableCount,
    bool& outRecordedUpload,
    const cmdlist_binding_detail::OptComputeTableScan* scan,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens) noexcept;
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

void RefreshComputeTableUmaBuffersTrampoline(
    void* context,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount) noexcept;



struct OptTranslatedComputeExec {
    bool isIndirect = false;
    bool mutatesRootConstants = false;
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

struct OptTrackedCbvSlice {
    UINT64 titleAddr = 0ull;
    UINT bytes = 0u;
};

struct OptComputeTableScan {
    static constexpr UINT kUmaPrefixTokenCapacity = 512u;
    bool valid = false;
    bool viewsCollected = false;
    bool hasAnyToken = false;
    bool allSlotsMirrored = false;
    bool ordinarySrvOnly = false;
    bool hasCbvToken = false;
    bool hasUavToken = false;
    bool hasSrvOrLazySrvToken = false;
    bool hasLazyToken = false;
    bool hasPendingRawToken = false;
    bool hasDeferredUmaTexToken = false;
    bool hasNonTokenNonZero = false;
    bool cbvPayloadsHashed = false;
    bool cacheable = false;
    UINT scannedCount = 0u;
    UINT populatedEnd = 0u;
    UINT cbvSliceCount = 0u;
    UINT prefixTokenCount = 0u;
    UINT lastSrvOrLazySrvSlot = 0u;
    UINT lastAnySrvSlot = 0u;
    UINT lastUavSlot = 0u;
    UINT umaSrv64Count = 0u;
    UINT umaSrv128Count = 0u;
    UINT umaSrvLastSlot64 = 0u;
    UINT umaSrvLastSlot128 = 0u;
    uint64_t tokenDigestLo = 0ull;
    uint64_t tokenDigestHi = 0ull;
    uint64_t populatedDigestLo = 0ull;
    uint64_t populatedDigestHi = 0ull;
    uint64_t cbvDigestLo = 0ull;
    uint64_t cbvDigestHi = 0ull;
    bool umaHintValid = false;
    UINT umaHintScanLimit = 0u;
    UINT umaHintSrvCount = 0u;
    uint64_t umaHintDigestLo = 0ull;
    uint64_t umaHintDigestHi = 0ull;
    std::vector<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> uavTokens;
    std::vector<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> srvTokens;
    std::vector<uint16_t> umaSrvIndices;
    std::array<OptTrackedCbvSlice, 16u> cbvSlices{};

    void ResetPreservingCapacity() noexcept
    {
        valid = false;
        viewsCollected = false;
        hasAnyToken = false;
        allSlotsMirrored = false;
        ordinarySrvOnly = false;
        hasCbvToken = false;
        hasUavToken = false;
        hasSrvOrLazySrvToken = false;
        hasLazyToken = false;
        hasPendingRawToken = false;
        hasDeferredUmaTexToken = false;
        hasNonTokenNonZero = false;
        cbvPayloadsHashed = false;
        cacheable = false;
        scannedCount = 0u;
        populatedEnd = 0u;
        cbvSliceCount = 0u;
        prefixTokenCount = 0u;
        lastSrvOrLazySrvSlot = 0u;
        lastAnySrvSlot = 0u;
        lastUavSlot = 0u;
        umaSrv64Count = 0u;
        umaSrv128Count = 0u;
        umaSrvLastSlot64 = 0u;
        umaSrvLastSlot128 = 0u;
        tokenDigestLo = 0ull;
        tokenDigestHi = 0ull;
        populatedDigestLo = 0ull;
        populatedDigestHi = 0ull;
        cbvDigestLo = 0ull;
        cbvDigestHi = 0ull;
        umaHintValid = false;
        umaHintScanLimit = 0u;
        umaHintSrvCount = 0u;
        umaHintDigestLo = 0ull;
        umaHintDigestHi = 0ull;
        uavTokens.clear();
        srvTokens.clear();
        umaSrvIndices.clear();
    }
};

bool HashOptTableTokenPrefix(
    UINT64 titleHandle,
    UINT count,
    uint64_t& outLo,
    uint64_t& outHi,
    std::span<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> tokensOut = {}) noexcept;

void ScanOptComputeTableTokensInto(
    UINT64 titleHandle,
    UINT tableCount,
    bool collectComputeViews,
    std::span<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> prefixOut,
    OptComputeTableScan& outScan) noexcept;

OptComputeTableScan ScanOptComputeTableTokens(
    UINT64 titleHandle,
    UINT tableCount,
    bool collectComputeViews = true,
    std::span<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> prefixOut = {}) noexcept;

// A partial scan can contribute known resources but cannot certify the writer set.
struct TextureViewAccess {
    ComPtr<ID3D12Resource> resource;
    UINT firstMip = 0;
    UINT mipCount = UINT_MAX;
    UINT firstSlice = 0;
    UINT sliceCount = UINT_MAX;
    UINT plane = 0;
    bool write = false;
};

struct AliasTableAccess {
    std::vector<ID3D12Resource*> boundTwins;
    std::vector<ID3D12Resource*> writers;
    std::vector<TextureViewAccess> textures;
    bool complete = false;
    bool cacheable = false;
};

// Compute the narrowed slot span that RefreshTranslatedTableUmaBuffers needs to
// inspect using a prior table scan. Returns 0 when the scan proves no SRV or
// LazySrv tokens exist in the UMA refresh window.
UINT ComputeTableUmaBufferRefreshCount(
    const OptComputeTableScan* scan,
    UINT resolvedCount) noexcept;

// Builds a PreScannedTableUmaHint matching RefreshTranslatedTableUmaBuffers's exact
// scanLimit/digest contract in O(1) (exact match) or O(srvCount) (trimmed window).
bool BuildOptTableUmaHint(
    const OptComputeTableScan* scan,
    UINT refreshCount,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    PreScannedTableUmaHint& outHint) noexcept;

struct OptComputeListState {
    using Lease = pc_compat::ScarlettDescriptorBridge::DynamicTableLease;
    static constexpr size_t kTableCacheSets = 32u;
    static constexpr size_t kTableCacheWays = 4u;
    static constexpr size_t kTableCacheSlots = kTableCacheSets * kTableCacheWays;
    static constexpr size_t kMaxBindSameTables = 4u;
    static constexpr size_t kMaxBindSameCbvSlices = 8u;
    static constexpr size_t kMaxBindSameUavBarriers = 16u;

    struct TableCacheEntry {
        bool valid = false;
        bool isSampler = false;
        bool isDirectVisible = false;
        bool cbvVerified = false;
        bool hasAnyToken = false;
        bool hasUavToken = false;
        bool hasSrvOrLazySrvToken = false;
        bool hasCbvToken = false;
        bool hasLazyToken = false;
        bool hasPendingRawToken = false;
        bool hasNonTokenNonZero = false;
        bool hasUnresolvedSlot = false;
        bool uavShadowChecked = false;
        bool hasDirectUavShadows = true;
        UINT requestedCount = 0u;
        UINT resolvedCount = 0u;
        UINT populatedEnd = 0u;
        UINT64 titleHandle = 0ull;
        uint64_t tokenDigestLo = 0ull;
        uint64_t tokenDigestHi = 0ull;
        uint64_t populatedDigestLo = 0ull;
        uint64_t populatedDigestHi = 0ull;
        uint64_t cbvDigestLo = 0ull;
        uint64_t cbvDigestHi = 0ull;
        uint64_t directMirrorEpoch = 0ull;
        UINT64 registryEpoch = 0ull;
        uint64_t halfViewSig = 0ull;
        size_t leaseIndex = SIZE_MAX;
        const Lease* leasePtr = nullptr;
        ID3D12DescriptorHeap* heap = nullptr;
        UINT heapIndex = 0u;
    };

    struct BindSameTable {
        static constexpr size_t kMaxUmaSrvIndices = 64u;
        UINT64 titleHandle = 0ull;
        UINT verifyCount = 0u;
        // Narrowed SRV/LazySrv refresh window; 0 means the table has no UMA SRVs to refresh.
        UINT umaRefreshCount = 0u;
        bool hasAnySrv = false;
        bool mayAccessBufferSrv = true;
        bool mayAccessTextureSrv = true;
        bool umaHintValid = false;
        UINT umaHintSrvCount = 0u;
        uint8_t umaHintIndexCount = 0u;
        std::array<uint16_t, kMaxUmaSrvIndices> umaHintIndices{};
        uint64_t umaHintDigestLo = 0ull;
        uint64_t umaHintDigestHi = 0ull;
        uint64_t prefixDigestLo = 0ull;
        uint64_t prefixDigestHi = 0ull;
        size_t leaseIndex = SIZE_MAX;
        const Lease* leasePtr = nullptr;
        bool isDirectVisible = false;
        bool hasCbv = false;
        UINT cbvSliceCount = 0u;
        std::array<OptTrackedCbvSlice, kMaxBindSameCbvSlices> cbvSlices{};
        uint64_t cbvDigestLo = 0ull;
        uint64_t cbvDigestHi = 0ull;
    };

    struct BindSameSnap {
        bool valid = false;
        bool hasDispatchThreadsX = false;
        bool needsGlobalUavBarrier = false;
        bool hasUnknownUavWrites = false;
        UINT64 aliasTwinCreateSeq = 0ull;
        UINT64 desktopEpoch = 0ull;
        UINT64 nonConstEpoch = 0ull;
        UINT64 constEpoch = 0ull;
        UINT64 registryEpoch = 0ull;
        uint64_t directMirrorEpoch = 0ull;
        const void* titlePso = nullptr;
        const void* titleRoot = nullptr;
        const ID3D12PipelineState* psoPtr = nullptr;
        const ID3D12RootSignature* rootPtr = nullptr;
        const ID3D12DescriptorHeap* viewHeap = nullptr;
        const ID3D12DescriptorHeap* samplerHeap = nullptr;
        UINT rawThreadsX = 0u;
        UINT udParamIndex = UINT_MAX;
        UINT udCount = 0u;
        std::array<uint32_t, pc_compat::translated_shader_cache::kMaxUserDataDwords> udDwords{};
        UINT viewTableCount = 0u;
        std::array<BindSameTable, kMaxBindSameTables> viewTables{};
        UINT uavBarrierCount = 0u;
        std::array<ID3D12Resource*, kMaxBindSameUavBarriers> uavBarrierResources{};
        std::vector<ID3D12Resource*> boundAliasTwins;
    };

    struct DirectUavShadowTable {
        UINT64 titleHandle = 0ull;
        UINT count = 0u;
        TableCacheEntry* cacheEntry = nullptr;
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

    std::array<TableCacheEntry, kTableCacheSlots> tableCache{};
    std::array<UINT8, kTableCacheSets> tableSetVictim{};
    BindSameSnap bindSame{};

    // Reusable per-dispatch scratch storage to eliminate heap churn in
    // TryRecordTranslatedComputeOptimized. Any ComPtr-bearing scratch vectors
    // MUST be cleared via ClearDispatchScratchRefs() before returning.
    std::vector<ID3D12Resource*> scratchUavBarrierResources;
    std::vector<const Lease*> scratchUavShadowLeases;
    std::vector<DirectUavShadowTable> scratchDirectUavShadowTables;
    std::vector<ID3D12Resource*> scratchBoundAliasTwins;
    std::vector<TextureViewAccess> scratchTextureViews;
    std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry> scratchSyncedUavEntries;
    OptComputeTableScan scratchScan{};
    AliasTableAccess scratchAliasAccess{};

    void ClearDispatchScratchRefs() noexcept
    {
        scratchTextureViews.clear();
        scratchSyncedUavEntries.clear();
        scratchAliasAccess.textures.clear();
    }

    void InvalidateBindFilter() noexcept;

    void ResetForGeneration(
        const ScarlettCommandList* inList,
        ID3D12GraphicsCommandList* inDesktop,
        binding_common::BindingCacheVersion version) noexcept;

    void InvalidateResourcePreparation(binding_common::BindingCacheVersion version) noexcept;

    void OnRegistryOrCopyEpochChanged(binding_common::BindingCacheVersion version) noexcept;

    static size_t HashHandleSet(UINT64 titleHandle, size_t setMask) noexcept;


    TableCacheEntry* FindTableForScan(
        UINT64 titleHandle,
        UINT requestedCount,
        const OptComputeTableScan& scan,
        uint64_t directMirrorEpoch,
        ID3D12DescriptorHeap* expectedHeap,
        uint64_t halfViewSig,
        bool needsVerifiedCbv,
        bool requireFullSpan) noexcept;

    TableCacheEntry* InsertTable(const TableCacheEntry& entry) noexcept;
};

OptComputeListState* AcquireOptComputeListState(
    const ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop) noexcept;

HRESULT PrepareComputeTextureViews(
    ScarlettCommandList& list, std::span<const TextureViewAccess> views,
    std::span<const pc_compat::ScarlettDescriptorBridge::UavShadowEntry> shadows) noexcept;

void AppendUniqueResource(std::vector<ID3D12Resource*>& resources, ID3D12Resource* resource);

void ScanTableAliasAccessInto(
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    const OptComputeTableScan* scan,
    bool scanUavs,
    bool collectTextures,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    AliasTableAccess& outAccess);

AliasTableAccess ScanTableAliasAccess(
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    const OptComputeTableScan* scan = nullptr,
    bool scanUavs = true,
    bool collectTextures = false,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens = {});

void SyncCrossFormatAliasTwinsBeforeCompute(
    ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop,
    ID3D12Resource* const* boundTwinResources,
    UINT boundTwinCount,
    ID3D12Resource* const* uavResources,
    UINT uavCount) noexcept;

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

bool TryDispatchBindSameFast(
    ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop,
    OptComputeListState& state,
    const UmaBufferRefreshContext& tableRefreshCtx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry& activePso,
    const pc_compat::scarlett_compute::RootSignatureCatalog::Entry& activeRoot,
    const pc_compat::translated_shader_cache::TranslatedComputePlan& plan,
    const pc_compat::scarlett_compute::ComputeResourceAccess& access,
    UINT groupsX,
    UINT groupsY,
    UINT groupsZ,
    UINT rawThreadsX,
    UINT64 curDesktopEpoch,
    UINT64 registryEpoch,
    uint64_t curDirectMirrorEpoch,
    const binding_detail::PreResolvedComputeBinding* preResolved = nullptr) noexcept;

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
    static bool ResolveViewBias(
        void* raw, uint8_t rootSlot, uint32_t& outBiasBytes) noexcept;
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
};

struct AmbientBoundTable {
    bool bound = false;
    UINT64 titleHandle = 0ull;
    UINT heapIndex = 0u;
    UINT resolvedCount = 0u;
    bool hasPrefetchedToken = false;
    UINT prefetchedDescIndex = 0u;
    pc_compat::ScarlettDescriptorBridge::CpuMirrorToken prefetchedToken{};
};

bool RetainObjectForAmbientPassTrampoline(void* ctx, IUnknown* obj) noexcept;

bool IsBvh4Constructor(
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry& pso) noexcept;

bool TryResolveAmbientTableView(
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    ID3D12DescriptorHeap* viewHeap,
    UINT descriptorIncrement,
    UINT viewHeapSize,
    const std::array<AmbientBoundTable, 4u>& ambientTables,
    pc_compat::ScarlettTranslatedAmbientPass::TableSlotRef slotRef,
    bool expectUav,
    D3D12_RESOURCE_DESC& outResDesc,
    DXGI_FORMAT& outViewFormat,
    D3D12_GPU_DESCRIPTOR_HANDLE& outGpuHandle,
    ComPtr<ID3D12Resource>* outResource = nullptr,
    UINT* outFirstMip = nullptr) noexcept;

bool TryFindAmbientDepthFallbackView(
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    ID3D12DescriptorHeap* viewHeap,
    UINT descriptorIncrement,
    UINT viewHeapSize,
    const std::array<AmbientBoundTable, 4u>& ambientTables,
    pc_compat::ScarlettTranslatedAmbientPass::TableSlotRef preferredSlot,
    UINT64 targetWidth,
    UINT targetHeight,
    D3D12_RESOURCE_DESC& outResDesc,
    DXGI_FORMAT& outViewFormat,
    D3D12_GPU_DESCRIPTOR_HANDLE& outGpuHandle,
    ComPtr<ID3D12Resource>* outResource = nullptr,
    UINT* outFirstMip = nullptr) noexcept;

using OptDirectUavShadowTable = OptComputeListState::DirectUavShadowTable;

[[nodiscard]] bool CollectAndSyncOptUavShadows(
    ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop,
    const UmaBufferRefreshContext& tableRefreshCtx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    std::span<const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* const> leases,
    std::span<const OptDirectUavShadowTable> directTables,
    std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry>& synced) noexcept;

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
