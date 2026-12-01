#pragma once

#include "../d3d12_xs_internal.h"
#include "../uma/uma_buffer_refresh.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>

namespace pc_compat::d3d12_internal::translated_gfx_detail {

// ---------------------------------------------------------------------------
// Shared counters, diagnostics, and skip-breakdown enums (owned by caches TU)
// ---------------------------------------------------------------------------

struct Translated3DDiagAtomics {
    std::atomic<UINT64> cPsoMock{0ull};
    std::atomic<UINT64> cPsoNoPlan{0ull};
    std::atomic<UINT64> cPsoMockNull{0ull};
    std::atomic<UINT64> cPsoMockPending{0ull};
    std::atomic<UINT64> cPsoMockDrop{0ull};
    std::atomic<UINT64> cPsoMockUnreg{0ull};
    std::atomic<UINT64> cPsoMockFail{0ull};
    std::atomic<UINT64> gNoOvPending{0ull};
    std::atomic<UINT64> gNoOvFailed{0ull};
    std::atomic<UINT64> gNoOvNoSlot{0ull};
    std::atomic<UINT64> gNoOvSlotNoLazy{0ull};
    std::atomic<UINT64> rootSrvCacheHit{0ull};
    std::atomic<UINT64> rootSrvCacheMiss{0ull};
    std::atomic<UINT64> rootSrvBiased{0ull};
};

struct TranslatedIndirectCounters {
    std::atomic<UINT64> execDraw{0ull};
    std::atomic<UINT64> execIndexed{0ull};
    std::atomic<UINT64> execDispatch{0ull};
    std::atomic<UINT64> execDispatchMesh{0ull};
    std::atomic<UINT64> batchOpens{0ull};
    std::atomic<UINT64> batchAppends{0ull};
    std::atomic<UINT64> computeBatchOpens{0ull};
    std::atomic<UINT64> computeBatchAppends{0ull};
    std::atomic<UINT64> computeBatchClosed{0ull};
    std::atomic<UINT64> computeBatchEpochChanged{0ull};
    std::atomic<UINT64> computeBatchLayoutChanged{0ull};
    std::atomic<UINT64> computeBatchOtherBlocked{0ull};
    std::atomic<UINT64> computeBatchClosedForWrite{0ull};
    std::atomic<UINT64> singleClamps{0ull};
    std::atomic<UINT64> singleFastClamps{0ull};
    std::atomic<UINT64> skipped{0ull};
};

struct TranslatedIndirectSkipBreakdownAtomics {
    std::atomic<UINT64> closedOrNull{0ull};
    std::atomic<UINT64> noSigMeta{0ull};
    std::atomic<UINT64> rootArgsOrStride{0ull};
    std::atomic<UINT64> badKindOrPayload{0ull};
    std::atomic<UINT64> sizeLimit{0ull};
    std::atomic<UINT64> noNativeSig{0ull};
    std::atomic<UINT64> argResolve{0ull};
    std::atomic<UINT64> countResolve{0ull};
    std::atomic<UINT64> computeNoPso{0ull};
    std::atomic<UINT64> gfxNoPso{0ull};
    std::atomic<UINT64> gfxNoOverlay{0ull};
    std::atomic<UINT64> gfxPolicyOrRoot{0ull};
    std::atomic<UINT64> gfxPending{0ull};
    std::atomic<UINT64> gfxHeap{0ull};
    std::atomic<UINT64> gfxState{0ull};
    std::atomic<UINT64> clampFail{0ull};
    std::atomic<UINT64> execFail{0ull};
    std::atomic<UINT64> execFailCompute{0ull};
    std::atomic<UINT64> execFailGfxDraw{0ull};
    std::atomic<UINT64> execFailGfxIndexed{0ull};
    std::atomic<UINT64> execFailGfxMesh{0ull};
    std::atomic<UINT64> execFailGfxTableOom{0ull};
};

enum class IndirectSkipBucket : size_t {
    ClosedOrNull,
    NoSigMeta,
    RootArgsOrStride,
    BadKindOrPayload,
    SizeLimit,
    NoNativeSig,
    ArgResolve,
    CountResolve,
    ComputeNoPso,
    GfxNoPso,
    GfxNoOverlay,
    GfxPolicyOrRoot,
    GfxPending,
    GfxHeap,
    GfxState,
    ClampFail,
    ExecFail,
};

enum class SkipBucket : size_t {
    Recording,
    PendingCustom,
    Constant,
    Heaps,
    ProviderNoPlan,
    ProviderRtv,
    ProviderDsv,
    ProviderStride,
    ProviderOther,
    Topology,
    IaStage,
    Strides,
    Lifetime,
};

enum class TraceKind : size_t {
    Recording, Publisher, Heaps, Strides, Lifetime, Bridge, Count
};

extern pc_compat::translated_gfx::TranslatedDrawCounters g_translatedGfxCounters;
extern std::atomic<UINT64> g_translatedGfxNoOverlay;
extern std::atomic<UINT64> g_gfxTableResolveOom;
extern std::atomic<UINT64> g_gfxTableResolveInv;
extern Translated3DDiagAtomics g_translated3DDiag;
extern TranslatedIndirectCounters g_translatedIndirectCounters;
extern TranslatedIndirectSkipBreakdownAtomics g_translatedIndirectSkipBreakdown;

// ---------------------------------------------------------------------------
// Shared draw-resolution state, per-thread scratch, and demanded PSO result
// ---------------------------------------------------------------------------

struct TranslatedResolvers {
    struct CachedTable {
        UINT64 titleHandle = 0ull;
        UINT tableCount = 0u;
        pc_compat::translated_gfx::ResolvedGraphicsTable resolved{};
        bool hasTokenDigest = false;
        bool isDirectVisible = false;
        bool readOnlyCrossListSafe = false;
        bool fromSharedCache = false;
        uint64_t tokenDigestLo = 0ull;
        uint64_t tokenDigestHi = 0ull;
        size_t leaseIndex = SIZE_MAX;
        const void* leasePtr = nullptr;
        bool umaBuffersRefreshed = false;
        UINT64 aliasTwinCreateSeq = 0ull;
        UINT boundAliasTwinCount = 0u;
        std::array<ID3D12Resource*, 8u> boundAliasTwins{};
        UINT writtenAliasSourceCount = 0u;
        std::array<ID3D12Resource*, 8u> writtenAliasSources{};
        uint64_t bridgeEpoch = 0ull;
        uint64_t heapGen = 0ull;
        uint64_t halfViewSig = 0ull;
    };
    struct SyncedUavShadow {
        pc_compat::ScarlettDescriptorBridge::UavShadowEntry entry{};
        D3D12_RESOURCE_STATES sourceState = D3D12_RESOURCE_STATE_COMMON;
        D3D12_RESOURCE_STATES bufferShadowUseState = D3D12_RESOURCE_STATE_COMMON;
        UINT64 bufferCopyBytes = 0ull;
    };
    ScarlettCommandList& list;
    const TranslatedGraphicsReadyState& ready;
    std::shared_ptr<const scarlett_compute::RootSignatureCatalog::Entry> titleRootEntry;
    const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& plan;
    std::array<CachedTable, 16u> cachedTables{};
    UINT cachedTableCount = 0u;
    std::array<ID3D12Resource*, 16u> umaUavResources{};
    UINT umaUavCount = 0u;
    std::array<ID3D12Resource*, 16u> aliasTwinWrittenSources{};
    UINT aliasTwinWrittenSourceCount = 0u;
    bool titleRootResolved = false;
    bool recordedUmaUploads = false;
    UINT64 lastTitleHandle = 0;
    UINT64 lastTitleVa = 0;
    const D3D12_RESOURCE_BARRIER* activePostBarriers = nullptr;
    UINT activePostBarrierCount = 0u;
    std::array<SyncedUavShadow, 32u> uavShadowSynced{};
    UINT uavShadowSyncCount = 0u;
    UINT lastBoundedRootViewByteBias = 0u;
    HRESULT lastTableResolveHr = S_OK;
    ID3D12DescriptorHeap* boundViewHeap = nullptr;
};

struct BuiltinProviderScratch {
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vbViews{};
    std::shared_ptr<const pc_compat::translated_shader_cache::StrideBuffer> zeroStrideHold;
    const ScarlettCommandList* zeroStrideList = nullptr;
    UINT64 zeroStrideGen = 0ull;
    ID3D12Device* zeroStrideDev = nullptr;
    const ScarlettCommandList* liveStrideList = nullptr;
    UINT64 liveStrideGen = 0ull;
    const pc_compat::ScarlettDescriptorBridge* liveStrideBridge = nullptr;
    ID3D12DescriptorHeap* liveStrideHeap = nullptr;
    ID3D12Resource* liveStrideRes = nullptr;
    const ScarlettCommandList* nullRtvList = nullptr;
    UINT64 nullRtvGen = 0ull;
    ID3D12Device* nullRtvDev = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE nullRtvHandle{};
};

struct AttachmentMetaCacheEntry {
    const ScarlettCommandList* list = nullptr;
    UINT64 generation = 0ull;
    const ID3D12Resource* resource = nullptr;
    D3D12_RESOURCE_DESC desc{};
    bool isUploadOrReadback = false;
};

struct DemandedGraphicsPipeline {
    ID3D12PipelineState* pipeline = nullptr;
    ID3D12RootSignature* root = nullptr;
    const pc_compat::translated_shader_cache::TranslatedGraphicsPlan* plan = nullptr;
    bool rectListExpandedByGs = false;
    HRESULT failure = S_FALSE;
};

// ---------------------------------------------------------------------------
// Cross-draw / cross-list caches and deferred output barrier tracker
// ---------------------------------------------------------------------------

struct TranslatedTableLeaseListCache {
    struct Entry {
        const ScarlettCommandList* list = nullptr;
        UINT64 generation = 0ull;
        UINT64 cpuCopyEpoch = 0ull;
        UINT64 titleHandle = 0ull;
        UINT tableCount = 0u;
        uint64_t digestLo = 0ull;
        uint64_t digestHi = 0ull;
        size_t leaseIndex = SIZE_MAX;
        const void* leasePtr = nullptr;
        bool isDirectVisible = false;
        bool umaBuffersRefreshed = false;
        pc_compat::translated_gfx::ResolvedGraphicsTable resolved{};
        UINT64 aliasTwinCreateSeq = 0ull;
        UINT boundAliasTwinCount = 0u;
        std::array<ID3D12Resource*, 8u> boundAliasTwins{};
        UINT writtenAliasSourceCount = 0u;
        std::array<ID3D12Resource*, 8u> writtenAliasSources{};
        uint64_t bridgeEpoch = 0ull;
        uint64_t heapGen = 0ull;
        uint64_t halfViewSig = 0ull;
    };

    static constexpr size_t kSetCount = 256u;
    static constexpr size_t kWays = 4u;
    static_assert((kSetCount & (kSetCount - 1u)) == 0u);
    static_assert((kWays & (kWays - 1u)) == 0u);

    std::array<std::array<Entry, kWays>, kSetCount> sets{};
    std::array<uint8_t, kSetCount> nextWay{};

    static size_t SetIndex(const ScarlettCommandList* list, UINT64 gen, UINT64 handle, UINT count,
                           uint64_t halfViewSig) noexcept;
    Entry* Find(const ScarlettCommandList* list, UINT64 gen, UINT64 copyEpoch,
                UINT64 handle, UINT count, uint64_t bridgeEpoch, uint64_t heapGen,
                uint64_t halfViewSig = 0ull) noexcept;
    void Insert(const ScarlettCommandList* list,
                UINT64 gen,
                UINT64 copyEpoch,
                UINT64 handle,
                UINT count,
                uint64_t digestLo,
                uint64_t digestHi,
                size_t leaseIndex,
                const void* leasePtr,
                bool isDirectVisible,
                bool umaBuffersRefreshed,
                const pc_compat::translated_gfx::ResolvedGraphicsTable& resolved,
                UINT64 aliasTwinCreateSeq = 0ull,
                UINT boundAliasTwinCount = 0u,
                const std::array<ID3D12Resource*, 8u>& boundAliasTwins = {},
                UINT writtenAliasSourceCount = 0u,
                const std::array<ID3D12Resource*, 8u>& writtenAliasSources = {},
                uint64_t bridgeEpoch = 0ull,
                uint64_t heapGen = 0ull,
                uint64_t halfViewSig = 0ull) noexcept;
};

struct TranslatedGfxBindFilterCache {
    const ScarlettCommandList* list = nullptr;
    UINT64 generation = 0ull;
    ID3D12GraphicsCommandList* desktop = nullptr;
    ID3D12RootSignature* lastTranslatedRoot = nullptr;
    bool streakActive = false;

    // Cached descriptor heap scan.
    UINT cachedHeapCount = 0u;
    std::array<ID3D12DescriptorHeap*, 2u> cachedHeaps{};
    ID3D12DescriptorHeap* cachedViewHeap = nullptr;
    ID3D12DescriptorHeap* cachedSamplerHeap = nullptr;

    // Cached stride buffer validation metadata.
    const ID3D12Resource* cachedStrideRes = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS cachedStrideVa = 0ull;
    UINT64 cachedStrideBytes = 0ull;
    bool cachedStrideValid = false;

    // Cached OM/RS state emitted during the active translated draw streak.
    bool omValid = false;
    UINT omRtvCount = 0u;
    std::array<SIZE_T, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> omRtvPtrs{};
    std::array<const ID3D12Resource*, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> omRtvResources{};
    std::array<DXGI_FORMAT, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> omRtvFormats{};
    std::array<UINT, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> omRtvMips{};
    std::array<UINT, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> omRtvPlanes{};
    SIZE_T omDsvPtr = 0u;
    const ID3D12Resource* omDsvResource = nullptr;
    DXGI_FORMAT omDsvFormat = DXGI_FORMAT_UNKNOWN;
    UINT omDsvMip = 0u;
    UINT omDsvPlane = 0u;
    D3D12_DSV_FLAGS omDsvFlags = D3D12_DSV_FLAG_NONE;

    bool vpValid = false;
    UINT vpCount = 0u;
    std::array<D3D12_VIEWPORT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> vps{};
    bool hasViewportBind = false;

    bool scValid = false;
    UINT scCount = 0u;
    std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scs{};
    bool hasScissorBind = false;

    bool stencilValid = false;
    UINT stencilRef = 0u;

    bool blendValid = false;
    std::array<FLOAT, 4u> blendFactor{};

    bool depthBoundsValid = false;
    FLOAT depthBoundsMin = 0.0f;
    FLOAT depthBoundsMax = 1.0f;

    void ResetOmRsState() noexcept;
    void EnsureList(const ScarlettCommandList& cmdList) noexcept;
    void InvalidateStreak(const ScarlettCommandList* cmdList) noexcept;
    void InvalidateOm(const ScarlettCommandList* cmdList) noexcept;
    void Invalidate(const ScarlettCommandList* cmdList) noexcept;
    void MarkStreakCommitted(const ScarlettCommandList& cmdList, ID3D12RootSignature* targetRoot) noexcept;
};

// Thread-safe sharded tracker for deferred RT/DS resource states across consecutive
// translated draws on a desktop command list. Keyed by ID3D12GraphicsCommandList* so
// cross-thread Close() or FlushTranslatedOutputBarriersForDesktopList() always flushes.
class TranslatedOutputBarrierTracker final {
public:
    static constexpr size_t kMaxTrackedAttachments = D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1u;
    static constexpr size_t kShardCount = 16u;
    static constexpr size_t kEpochBucketsPerShard = 64u;
    static_assert((kShardCount & (kShardCount - 1u)) == 0u);
    static_assert((kEpochBucketsPerShard & (kEpochBucketsPerShard - 1u)) == 0u);

    struct AttachmentState {
        ID3D12Resource* resource = nullptr;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    };

    struct ListEntry {
        std::array<AttachmentState, kMaxTrackedAttachments> items{};
        UINT count = 0u;
    };

    static TranslatedOutputBarrierTracker& Instance() noexcept;

    // Updates tracked states for desktopList to desired[0..desiredCount-1], filling
    // outBarriers with the minimal delta transitions (returning removed attachments
    // to COMMON and transitioning new/changed attachments to their target states).
    UINT UpdateAndComputeDeltaBarriers(
        ID3D12GraphicsCommandList* desktopList,
        const AttachmentState* desired,
        UINT desiredCount,
        std::array<D3D12_RESOURCE_BARRIER, kMaxTrackedAttachments * 2u>& outBarriers) noexcept;

    void Flush(ID3D12GraphicsCommandList* desktopList) noexcept;
    UINT64 ShardEpoch(const ID3D12GraphicsCommandList* desktopList) const noexcept;
    D3D12_RESOURCE_STATES LookupState(
        ID3D12GraphicsCommandList* desktopList,
        const ID3D12Resource* resource) noexcept;

private:
    static uint64_t HashListPtr(const ID3D12GraphicsCommandList* list) noexcept;
    static size_t ShardIndex(const ID3D12GraphicsCommandList* list) noexcept;
    static size_t BucketIndex(const ID3D12GraphicsCommandList* list) noexcept;

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
    struct alignas(64) Shard {
        SRWLOCK lock = SRWLOCK_INIT;
        std::array<std::atomic<UINT64>, kEpochBucketsPerShard> flushEpochs{};
        std::unordered_map<ID3D12GraphicsCommandList*, ListEntry> lists;
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    std::array<Shard, kShardCount> shards_{};
    std::atomic<UINT32> activeListCount_{0u};
};

class SharedReadOnlyTableLeaseCache final {
public:
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    using Lease = Bridge::DynamicTableLease;

    static constexpr size_t kShardCount = 16u;
    static constexpr size_t kMaxEntriesPerShard = 8u;
    static constexpr UINT kMaxCachedTableCount = 512u;
    static constexpr UINT kMaxTotalCachedSlots = 16384u;
    static constexpr UINT64 kMaxFrameAge = 2ull;
    static_assert((kShardCount & (kShardCount - 1u)) == 0u);

    static SharedReadOnlyTableLeaseCache& Instance() noexcept;

    bool Lookup(const Bridge* bridgePtr,
                UINT64 titleHandle,
                UINT tableCount,
                uint64_t digestLo,
                uint64_t digestHi,
                uint64_t bridgeEpoch,
                uint64_t heapGen,
                UINT64 curFrame,
                pc_compat::translated_gfx::ResolvedGraphicsTable& outResolved,
                ComPtr<Lease>& outLease,
                uint64_t halfViewSig = 0ull) noexcept;

    void Insert(const std::shared_ptr<const Bridge>& bridge,
                UINT64 titleHandle,
                UINT tableCount,
                uint64_t digestLo,
                uint64_t digestHi,
                uint64_t bridgeEpoch,
                uint64_t heapGen,
                UINT64 curFrame,
                const pc_compat::translated_gfx::ResolvedGraphicsTable& resolved,
                Lease* lease,
                uint64_t halfViewSig = 0ull) noexcept;

    void EvictForBridge(const Bridge* bridgePtr) noexcept;

private:
    struct Entry {
        std::weak_ptr<const Bridge> bridgeWeak;
        const Bridge* bridgePtr = nullptr;
        UINT64 titleHandle = 0ull;
        UINT tableCount = 0u;
        uint64_t digestLo = 0ull;
        uint64_t digestHi = 0ull;
        uint64_t bridgeEpoch = 0ull;
        uint64_t heapGen = 0ull;
        uint64_t halfViewSig = 0ull;
        pc_compat::translated_gfx::ResolvedGraphicsTable resolved{};
        ComPtr<Lease> lease;
        UINT64 lastUsedFrame = 0ull;
        uint64_t lruSeq = 0ull;
    };

    static size_t ShardIndex(const Bridge* bridgePtr, UINT64 handle, UINT count,
                             uint64_t halfViewSig) noexcept;

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
    struct alignas(64) Shard {
        SRWLOCK lock = SRWLOCK_INIT;
        uint64_t seq = 0ull;
        size_t count = 0u;
        std::array<Entry, kMaxEntriesPerShard> entries{};
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    std::array<Shard, kShardCount> shards_{};
    std::atomic<UINT> totalSlots_{0u};
};

// ---------------------------------------------------------------------------
// Functions provided by translated_gfx_caches.cpp
// ---------------------------------------------------------------------------

void RecordUnregComputePso(
    const void* titlePso,
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry* entry) noexcept;
void RecordGfxNoOverlayDiag(
    const pipeline_binding::GraphicsPipelineRegistry::Binding& binding,
    const void* titlePso, bool indirect, UINT operation) noexcept;
void RecordIndirectSkip(IndirectSkipBucket bucket) noexcept;
void RecordPreSkip(SkipBucket bucket) noexcept;
SkipBucket ClassifyProviderSkipBucket(const char* reason) noexcept;
void RecordTranslatedRtvMismatch(
    UINT slot,
    DXGI_FORMAT boundFmt,
    DXGI_FORMAT planFmt,
    UINT boundCount,
    UINT planCount,
    bool hasRes,
    bool hasHandle,
    DXGI_FORMAT dsvBoundFmt,
    DXGI_FORMAT dsvPlanFmt,
    const std::array<uint8_t, 32>& psoSha) noexcept;
bool TraceTranslatedGfxDrawsEnabled() noexcept;
void TraceResult(const ScarlettCommandList& list, const TranslatedGraphicsCommand& command,
                 TraceKind kind, const char* reason, UINT64 a = 0, UINT64 b = 0) noexcept;
void RecordTranslatedFrameDrawCounters(const ScarlettCommandList& list, bool isMesh) noexcept;

ID3D12Device* ResolveDesktopDevice(const ScarlettCommandList& list, ComPtr<ID3D12Device>& hold) noexcept;
void NotifyUmaGpuBufferCopyForIndirectClamp(const void* listKey, ID3D12Resource* dstBuffer) noexcept;
UmaBufferRefreshContext MakeTranslatedBufRefreshCtx(
    ScarlettCommandList& list,
    ComPtr<ID3D12Device>& devHold,
    bool* recordedGpuCopy) noexcept;
UINT64 MakeIndirectClampBatchEpoch(const ScarlettCommandList& list) noexcept;
UINT64 CurrentTranslatedFrameIndex(const ScarlettCommandList& list) noexcept;
bool DeferredOutputBarriersEnabled() noexcept;
bool RetainResource(ScarlettCommandList& list, ID3D12Resource* resource) noexcept;

TranslatedTableLeaseListCache& GetTranslatedTableLeaseListCache() noexcept;
TranslatedGfxBindFilterCache& GetTranslatedGfxBindFilterCache() noexcept;
BuiltinProviderScratch& GetBuiltinProviderScratch() noexcept;
const AttachmentMetaCacheEntry& QueryAttachmentMetaCached(
    const ScarlettCommandList& list, ID3D12Resource* res) noexcept;
bool LookupBoundedRootViewCached(
    const ScarlettCommandList& curList,
    const ID3D12DescriptorHeap* heap,
    const ID3D12Resource* resource,
    UINT64 offset,
    UINT64 bytes,
    bool isUav,
    bool allowUnalignedBias,
    D3D12_GPU_DESCRIPTOR_HANDLE& outHandle,
    UINT& outByteBias) noexcept;
void StoreBoundedRootViewCached(
    const ScarlettCommandList& curList,
    const ID3D12DescriptorHeap* heap,
    const ID3D12Resource* resource,
    UINT64 offset,
    UINT64 bytes,
    bool isUav,
    bool allowUnalignedBias,
    D3D12_GPU_DESCRIPTOR_HANDLE handle,
    size_t leaseIndex,
    const void* leasePtr,
    UINT byteBias) noexcept;

const scarlett_compute::RootSignatureCatalog::Entry* ResolveTitleRootEntryLazy(
    TranslatedResolvers& state) noexcept;
bool HashCpuMirrorTableTokens(
    UINT64 titleHandle,
    UINT tableCount,
    uint64_t& outLo,
    uint64_t& outHi,
    bool& outAllTokensMirrored,
    bool& outReadOnlyCrossListSafe,
    UINT* outPopulatedEnd = nullptr,
    bool* outScanCompletedNoCbv = nullptr,
    bool* outHasCbvToken = nullptr) noexcept;
void CommitResolvedTableLeasesToCache(
    const ScarlettCommandList& list,
    const TranslatedResolvers& resolvers) noexcept;
void SyncTranslatedTableUmaTextures(
    ScarlettCommandList& list,
    UINT64 titleHandle,
    UINT tableCount,
    bool& outRecordedUpload) noexcept;
void ResolveBoundDescriptorHeapsCached(
    const ScarlettCommandList& list,
    ID3D12DescriptorHeap*& outViewHeap,
    ID3D12DescriptorHeap*& outSamplerHeap) noexcept;
bool ValidateStrideBufferCached(
    const ScarlettCommandList& list,
    ID3D12Resource* strideBuffer,
    D3D12_GPU_VIRTUAL_ADDRESS& outVa,
    UINT64& outBytes) noexcept;

// ---------------------------------------------------------------------------
// Functions provided by d3d12_xs_cmdlist_translated_gfx.cpp (shared with indirect)
// ---------------------------------------------------------------------------

bool FinishUavShadowPostSyncForDraw(
    ID3D12GraphicsCommandList* desktop,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    bool recorded,
    TranslatedResolvers& resolvers) noexcept;
bool ResolveTableEx(
    void* context,
    const pc_compat::translated_gfx::GraphicsTableResolveRequest& request,
    pc_compat::translated_gfx::ResolvedGraphicsTable& out) noexcept;
bool ResolveRootIndexedTable(
    void* context,
    const pc_compat::translated_gfx::RootIndexedTableRequest& req,
    pc_compat::translated_gfx::ResolvedRootIndexedTable& out) noexcept;
pc_compat::translated_shader_cache::TranslatedPageDirectoryBinding PrepareGraphicsPageDirectory(
    ScarlettCommandList& list, ID3D12DescriptorHeap* heap,
    const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& plan) noexcept;
bool ResolveRootVa(
    void* context, UINT64 titleVa, D3D12_ROOT_PARAMETER_TYPE type,
    scarlett_compute::ResolvedRootGpuVa& out) noexcept;
bool MakeBoundedRootView(
    void* context, ID3D12DescriptorHeap* heap,
    D3D12_ROOT_PARAMETER_TYPE type,
    const scarlett_compute::ResolvedRootGpuVa& root,
    bool allowUnalignedBias,
    D3D12_GPU_DESCRIPTOR_HANDLE& out) noexcept;
void RefreshGraphicsBindlessHeapBuffers(void* context, ID3D12DescriptorHeap* viewHeap) noexcept;
bool ResolveGraphicsTableViewTitleVa(
    void* context, uint8_t tableSlot, uint32_t dwordOffset, uint64_t& outTitleVa) noexcept;
bool StageTranslatedIndexBuffer(
    ScarlettCommandList& list,
    D3D12_INDEX_BUFFER_VIEW& outIbView,
    ID3D12Resource** outNativeIbResource = nullptr) noexcept;
bool StageTranslatedVertexBuffers(
    ScarlettCommandList& list,
    const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& plan,
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT>& outViews,
    UINT& outFirstSlot,
    UINT& outCount) noexcept;
void AppendNativeIndexBufferReadBarrier(
    ScarlettCommandList& list,
    ID3D12Resource* ibResource,
    D3D12_RESOURCE_BARRIER* postBarriers,
    UINT& postBarrierCount,
    UINT postBarrierCapacity) noexcept;
UINT BindTranslatedOutputAndRasterState(
    ScarlettCommandList& list,
    const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& plan,
    std::array<D3D12_RESOURCE_BARRIER, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 2u>& postBarriers) noexcept;
void EmitMergedPostDrawBarriers(
    ID3D12GraphicsCommandList* desktop,
    bool recorded,
    const TranslatedResolvers& resolvers,
    const D3D12_RESOURCE_BARRIER* postBarriers,
    UINT postBarrierCount) noexcept;
DemandedGraphicsPipeline ResolveDemandedGraphicsPipeline(
    const ScarlettCommandList& list,
    const pipeline_binding::GraphicsPipelineRegistry::Binding& binding,
    bool indirectDemand = false) noexcept;
const char* PrepareTranslatedGraphicsHeaps(
    ScarlettCommandList& list, ID3D12DescriptorHeap*& viewHeap,
    ID3D12DescriptorHeap*& samplerHeap, ID3D12DescriptorHeap*& fallbackSamplerHeap) noexcept;
bool RetainTranslatedGraphicsBindings(
    ScarlettCommandList& list, const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& plan,
    ID3D12Resource* strideBuffer, ID3D12DescriptorHeap* viewHeap,
    ID3D12DescriptorHeap* samplerHeap, ID3D12DescriptorHeap* fallbackSamplerHeap) noexcept;
bool PrepareTranslatedGraphicsState(
    const ScarlettCommandList& list,
    const TranslatedGraphicsCommand& command,
    const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& selectedPlan,
    ID3D12DescriptorHeap* boundViewHeap,
    TranslatedGraphicsReadyState& outReady,
    const char** outReason) noexcept;
void MarkCrossFormatAliasSourcesAfterGfxDraw(
    const ScarlettCommandList& list,
    const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& plan,
    const TranslatedResolvers& resolvers) noexcept;

} // namespace pc_compat::d3d12_internal::translated_gfx_detail
