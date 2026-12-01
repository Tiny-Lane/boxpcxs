#pragma once

// Private cross-TU contract shared by the split command-list binding modules:
// - core/binding/cmdlist_compute_opt_state.cpp
// - core/d3d12_xs_cmdlist_binding.cpp

#include "../d3d12_xs_internal.h"
#include "../uma/uma_buffer_refresh.h"
#include "../../translated/translated_ambient_pass.h"

#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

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
    std::array<SyncedEntry, 16u> synced{};
    UINT syncedCount = 0u;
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

void NotifyComputeUmaGpuBufferCopyForIndirectClamp(
    const void* listKey, ID3D12Resource* dstBuffer) noexcept;

struct OptTranslatedComputeExec {
    bool isIndirect = false;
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
    bool valid = false;
    bool hasAnyToken = false;
    bool hasCbvToken = false;
    bool hasUavToken = false;
    bool hasSrvOrLazySrvToken = false;
    bool hasLazyToken = false;
    bool hasPendingRawToken = false;
    bool hasDeferredUmaTexToken = false;
    bool hasNonTokenNonZero = false;
    bool cbvPayloadsHashed = false;
    bool cacheable = false;
    bool uavSlotsOverflow = false;
    bool srvTokensOverflow = false;
    bool earlyStopped = false;
    UINT scannedCount = 0u;
    UINT populatedEnd = 0u;
    UINT uavSlotCount = 0u;
    UINT srvTokenCount = 0u;
    UINT cbvSliceCount = 0u;
    UINT umaSrv64Count = 0u;
    UINT umaSrv128Count = 0u;
    UINT umaSrvLastSlot64 = 0u;
    UINT umaSrvLastSlot128 = 0u;
    uint64_t tokenDigestLo = 0ull;
    uint64_t tokenDigestHi = 0ull;
    uint64_t populatedDigestLo = 0ull;
    uint64_t populatedDigestHi = 0ull;
    uint64_t nonCbvPopulatedDigestLo = 0ull;
    uint64_t nonCbvPopulatedDigestHi = 0ull;
    uint64_t prefix64Lo = 0ull;
    uint64_t prefix64Hi = 0ull;
    uint64_t umaSrv64DigestLo = 0ull;
    uint64_t umaSrv64DigestHi = 0ull;
    uint64_t umaSrv128DigestLo = 0ull;
    uint64_t umaSrv128DigestHi = 0ull;
    uint64_t cbvDigestLo = 0ull;
    uint64_t cbvDigestHi = 0ull;
    std::array<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken, 8u> uavTokens{};
    std::array<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken, 64u> srvTokens{};
    std::array<OptTrackedCbvSlice, 16u> cbvSlices{};
};

bool HashOptTableTokenPrefix(
    UINT64 titleHandle,
    UINT count,
    uint64_t& outLo,
    uint64_t& outHi) noexcept;

OptComputeTableScan ScanOptComputeTableTokens(
    UINT64 titleHandle,
    UINT tableCount,
    bool allowZeroRunEarlyStop) noexcept;

struct OptComputeListState {
    using Lease = pc_compat::ScarlettDescriptorBridge::DynamicTableLease;
    static constexpr size_t kTableCacheSets = 32u;
    static constexpr size_t kTableCacheWays = 4u;
    static constexpr size_t kTableCacheSlots = kTableCacheSets * kTableCacheWays;
    static constexpr size_t kTokenMetaSets = 64u;
    static constexpr size_t kTokenMetaWays = 2u;
    static constexpr size_t kTokenMetaSlots = kTokenMetaSets * kTokenMetaWays;
    static constexpr size_t kUmaMemoSets = 128u;
    static constexpr size_t kUmaMemoWays = 2u;
    static constexpr size_t kUmaMemoSlots = kUmaMemoSets * kUmaMemoWays;
    static constexpr size_t kUavResCacheSlots = 64u;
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
        bool uavResValid = false;
        bool uavResOverflow = false;
        bool uavShadowChecked = false;
        bool hasDirectUavShadows = true;
        UINT uavResCount = 0u;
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
        std::array<ID3D12Resource*, 8u> uavRes{};
        UINT64 aliasTwinCreateSeq = 0ull;
        bool aliasScanValid = false;
        UINT boundAliasTwinCount = 0u;
        std::array<ID3D12Resource*, 8u> boundAliasTwins{};
        UINT writtenAliasSourceCount = 0u;
        std::array<ID3D12Resource*, 8u> writtenAliasSources{};
    };

    struct TokenMetaEntry {
        bool valid = false;
        bool uavResValid = false;
        bool uavResOverflow = false;
        bool aliasScanValid = false;
        UINT populatedEnd = 0u;
        UINT uavResCount = 0u;
        UINT boundAliasTwinCount = 0u;
        UINT writtenAliasSourceCount = 0u;
        UINT64 titleHandle = 0ull;
        uint64_t nonCbvDigestLo = 0ull;
        uint64_t nonCbvDigestHi = 0ull;
        uint64_t directMirrorEpoch = 0ull;
        UINT64 aliasTwinCreateSeq = 0ull;
        std::array<ID3D12Resource*, 8u> uavRes{};
        std::array<ID3D12Resource*, 8u> boundAliasTwins{};
        std::array<ID3D12Resource*, 8u> writtenAliasSources{};
    };

    struct UavResCacheEntry {
        bool valid = false;
        uint32_t recordId = 0u;
        uint32_t kindAndGen = 0u;
        uint32_t encodedStride = 0u;
        uint64_t reserved = 0ull;
        ID3D12Resource* resource = nullptr;
    };

    struct UmaMemoEntry {
        bool valid = false;
        bool isSrvDigestKey = false;
        UINT64 titleHandle = 0ull;
        UINT scanCount = 0u;
        uint64_t digestLo = 0ull;
        uint64_t digestHi = 0ull;
        uint64_t directMirrorEpoch = 0ull;
        UINT64 registryEpoch = 0ull;
    };

    struct BindSameTable {
        UINT64 titleHandle = 0ull;
        UINT verifyCount = 0u;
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
        UINT64 desktopEpoch = 0ull;
        UINT64 nonConstEpoch = 0ull;
        UINT64 constEpoch = 0ull;
        UINT64 registryEpoch = 0ull;
        uint64_t directMirrorEpoch = 0ull;
        UINT64 aliasTwinCreateSeq = 0ull;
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
        UINT boundAliasTwinCount = 0u;
        std::array<ID3D12Resource*, 16u> boundAliasTwins{};
        UINT writtenAliasSourceCount = 0u;
        std::array<ID3D12Resource*, 16u> writtenAliasSources{};
    };

    const ScarlettCommandList* list = nullptr;
    const ID3D12GraphicsCommandList* desktop = nullptr;
    UINT64 recGen = 0ull;
    UINT64 bindingIdentity = 0ull;
    UINT64 copyEpoch = 0ull;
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
    const pc_compat::ScarlettDescriptorBridge* uavResCacheBridge = nullptr;
    uint64_t uavResCacheEpoch = 0ull;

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
    std::array<TokenMetaEntry, kTokenMetaSlots> tokenMetaCache{};
    std::array<UINT8, kTokenMetaSets> tokenMetaSetVictim{};
    std::array<UmaMemoEntry, kUmaMemoSlots> umaMemo{};
    std::array<UINT8, kUmaMemoSets> umaSetVictim{};
    std::array<UavResCacheEntry, kUavResCacheSlots> uavResCache{};
    BindSameSnap bindSame{};

    void InvalidateBindFilter() noexcept;

    void ResetForGeneration(
        const ScarlettCommandList* inList,
        ID3D12GraphicsCommandList* inDesktop,
        UINT64 inRecGen,
        UINT64 inCopyEpoch) noexcept;

    void OnCopyEpochChanged(UINT64 newCopyEpoch) noexcept;

    void EnsureUavResCacheEpoch(
        const pc_compat::ScarlettDescriptorBridge* bridge,
        uint64_t directMirrorEpoch) noexcept;

    ID3D12Resource* FindCachedUavRes(
        const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken& tok) const noexcept;

    void StoreCachedUavRes(
        const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken& tok,
        ID3D12Resource* resource) noexcept;

    static size_t HashHandleSet(UINT64 titleHandle, size_t setMask) noexcept;
    static size_t HashUmaSet(uint64_t k0, uint64_t k1) noexcept;

    const TableCacheEntry* FindTable(UINT64 titleHandle, UINT requestedCount) const noexcept;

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

    TokenMetaEntry* FindTokenMeta(
        UINT64 titleHandle,
        UINT populatedEnd,
        uint64_t nonCbvDigestLo,
        uint64_t nonCbvDigestHi,
        uint64_t directMirrorEpoch) noexcept;

    TokenMetaEntry* UpsertTokenMeta(const TokenMetaEntry& entry) noexcept;

    bool AlreadyRefreshedUmaBySrvDigest(
        UINT srvCount, uint64_t dLo, uint64_t dHi,
        uint64_t directMirrorEpoch, UINT64 registryEpoch) const noexcept;

    void RecordUmaRefreshBySrvDigest(
        UINT srvCount, uint64_t dLo, uint64_t dHi,
        uint64_t directMirrorEpoch, UINT64 registryEpoch) noexcept;

    bool AlreadyRefreshedUma(
        UINT64 titleHandle, UINT scanCount, uint64_t dLo, uint64_t dHi,
        uint64_t directMirrorEpoch, UINT64 registryEpoch) const noexcept;

    void RecordUmaRefresh(
        UINT64 titleHandle, UINT scanCount, uint64_t dLo, uint64_t dHi,
        uint64_t directMirrorEpoch, UINT64 registryEpoch) noexcept;
};

OptComputeListState* AcquireOptComputeListState(
    const ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop) noexcept;

void AppendUniqueAliasResource(
    ID3D12Resource* res,
    ID3D12Resource** outArr,
    UINT maxCount,
    UINT& ioCount) noexcept;

void ScanOptTableForAliasTwinsAndSources(
    const ScarlettCommandList* self,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    ID3D12Resource** outBoundTwins,
    UINT maxBoundTwins,
    UINT& ioBoundTwinCount,
    ID3D12Resource** outWrittenSources,
    UINT maxWrittenSources,
    UINT& ioWrittenSourceCount,
    const OptComputeTableScan* optScan = nullptr,
    ID3D12Resource* const* knownUavRes = nullptr,
    UINT knownUavCount = 0u,
    bool knownUavValid = false,
    bool* outAllSrvsResolved = nullptr) noexcept;

void CollectFallbackComputeStagedAliasResources(
    const ScarlettCommandList* self,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    ID3D12Resource** outBoundTwins,
    UINT maxBoundTwins,
    UINT& outBoundTwinCount,
    ID3D12Resource** outWrittenSources,
    UINT maxWrittenSources,
    UINT& outWrittenSourceCount) noexcept;

void SyncCrossFormatAliasTwinsBeforeCompute(
    ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop,
    ID3D12Resource* const* boundTwinResources,
    UINT boundTwinCount,
    ID3D12Resource* const* uavResources,
    UINT uavCount) noexcept;

void MarkCrossFormatAliasSourcesAfterCompute(
    ID3D12Resource* const* uavResources,
    UINT uavCount,
    ID3D12Resource* const* extraWrittenSources = nullptr,
    UINT extraWrittenCount = 0u) noexcept;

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
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry& activePso,
    const pc_compat::scarlett_compute::RootSignatureCatalog::Entry& activeRoot,
    const pc_compat::translated_shader_cache::TranslatedComputePlan& plan,
    UINT groupsX,
    UINT groupsY,
    UINT groupsZ,
    UINT rawThreadsX,
    UINT64 curDesktopEpoch,
    UINT64 registryEpoch,
    uint64_t curDirectMirrorEpoch) noexcept;

struct OptSpecialUdHelper {
    const ScarlettCommandList* self = nullptr;
    bool hasCachedViewAddr = false;
    uint8_t cachedTableSlot = 0u;
    uint32_t cachedDwordOffset = 0u;
    bool cachedViewOk = false;
    bool cachedViewUav = false;
    uint64_t cachedViewTitleVa = 0ull;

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
    ComPtr<ID3D12Resource>* outResource = nullptr) noexcept;

struct OptDirectUavShadowTable {
    UINT64 titleHandle = 0ull;
    UINT count = 0u;
    OptComputeListState::TableCacheEntry* cacheEntry = nullptr;
};

void CollectAndSyncOptUavShadows(
    ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop,
    const UmaBufferRefreshContext& tableRefreshCtx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    bool isComputeQueueList,
    const std::array<const pc_compat::ScarlettDescriptorBridge::DynamicTableLease*, 16u>& uavShadowLeases,
    UINT uavShadowLeaseCount,
    const std::array<OptDirectUavShadowTable, 16u>& directTables,
    UINT directTableCount,
    std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry>& directScratch,
    std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry>& directTmp,
    std::array<const pc_compat::ScarlettDescriptorBridge::UavShadowEntry*, 32u>& outEntries,
    UINT& outCount) noexcept;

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
