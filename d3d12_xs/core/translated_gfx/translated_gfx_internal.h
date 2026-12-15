#pragma once

#include "../binding/cmdlist_binding_internal.h"
#include "../uma/uma_buffer_refresh.h"
#include "../../translated/graphics_resource_access.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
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
    std::atomic<UINT64> clampUavGlobal{0ull};
    std::atomic<UINT64> clampUavTargeted{0ull};
    std::atomic<UINT64> clampUavElided{0ull};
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
extern pc_compat::translated_gfx::TranslatedDrawCounters g_translatedIndirectGfxCounters;
extern std::atomic<UINT64> g_translatedGfxNoOverlay;
extern std::atomic<UINT64> g_gfxTableResolveOom;
extern std::atomic<UINT64> g_gfxTableResolveInv;
extern std::atomic<UINT64> g_gfxStableCrossEpochHits;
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
        uint64_t halfViewSig = 0ull;
    };
    struct SyncedUavShadow {
        pc_compat::ScarlettDescriptorBridge::UavShadowEntry entry{};
        D3D12_RESOURCE_STATES bufferShadowUseState = D3D12_RESOURCE_STATE_COMMON;
        UINT64 bufferCopyBytes = 0ull;
    };
    ScarlettCommandList& list;
    const TranslatedGraphicsReadyState& ready;
    std::shared_ptr<const scarlett_compute::RootSignatureCatalog::Entry> titleRootEntry;
    const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& plan;
    std::array<CachedTable, 16u> cachedTables{};
    UINT cachedTableCount = 0u;
    std::vector<ID3D12Resource*> umaUavResources;
    UINT umaUavCount = 0u;
    std::vector<ID3D12Resource*> aliasTwinWrittenSources;
    UINT aliasTwinWrittenSourceCount = 0u;
    std::vector<ComputeBufferAliasWriter> bufferUavWriters;
    bool nativeTextureUavsPrepared = false;
    bool incompleteTableAccess = false;
    bool titleRootResolved = false;
    bool recordedUmaUploads = false;
    UINT64 lastTitleHandle = 0;
    UINT64 lastTitleVa = 0;
    const char* rootFailure = nullptr; // Detailed native SRV failure for this draw's bridge diagnostic.
    std::vector<SyncedUavShadow> uavShadowSynced;
    UINT uavShadowSyncCount = 0u;
    HRESULT lastTableResolveHr = S_OK;
    ID3D12DescriptorHeap* boundViewHeap = nullptr;
    bool isIndirect = false;
    UINT geometryTraceOp = UINT_MAX;
    UINT geometryTraceReads = 0u;
    bool geometryTraceUnknown = false;
    bool geometryTraceLimited = false;
};

void TraceGeometryDrawCoverage(const TranslatedResolvers& state) noexcept;

struct BuiltinProviderScratch {
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vbViews{};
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
    std::shared_ptr<const pipeline_binding::GraphicsPipelineRegistry::TranslatedOverlay> overlayOwner;
};

// ---------------------------------------------------------------------------
// Cross-draw / cross-list caches and deferred output barrier tracker
// ---------------------------------------------------------------------------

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
void TraceResult(const ScarlettCommandList& list, const TranslatedGraphicsCommand& command,
                 TraceKind kind, const char* reason, UINT64 a = 0, UINT64 b = 0) noexcept;
void RecordTranslatedFrameDrawCounters(const ScarlettCommandList& list, bool isMesh) noexcept;

ID3D12Device* ResolveDesktopDevice(const ScarlettCommandList& list, ComPtr<ID3D12Device>& hold) noexcept;
UmaBufferRefreshContext MakeTranslatedBufRefreshCtx(
    ScarlettCommandList& list,
    ComPtr<ID3D12Device>& devHold,
    bool* recordedGpuCopy) noexcept;
UINT64 CurrentTranslatedFrameIndex(const ScarlettCommandList& list) noexcept;
bool RetainResource(ScarlettCommandList& list, ID3D12Resource* resource) noexcept;

BuiltinProviderScratch& GetBuiltinProviderScratch() noexcept;
const AttachmentMetaCacheEntry& QueryAttachmentMetaCached(
    const ScarlettCommandList& list, ID3D12Resource* res) noexcept;
bool AcquireBoundedRootView(
    ScarlettCommandList& list, ID3D12DescriptorHeap* heap, ID3D12Resource* resource,
    D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 bytes, bool unordered, bool allowUnalignedBias,
    D3D12_GPU_DESCRIPTOR_HANDLE& outHandle, UINT& outByteBias,
    bool* outCacheHit = nullptr, D3D12_GPU_VIRTUAL_ADDRESS cachedBaseGpuVa = 0ull) noexcept;

const scarlett_compute::RootSignatureCatalog::Entry* ResolveTitleRootEntryLazy(
    TranslatedResolvers& state) noexcept;
void SyncTranslatedTableUmaTextures(
    ScarlettCommandList& list,
    UINT64 titleHandle,
    UINT tableCount,
    bool& outRecordedUpload,
    const cmdlist_binding_detail::DescriptorTableScan* scan = nullptr,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens = {}) noexcept;
// Summary-aware overload. relativeSlotStart is the first relative slot of
// the requested range inside the lease summary (0 for full-table/prefix
// requests); titleHandle/tableCount/preScannedTokens still describe the
// token range the token fallback must read. The summary and lease
// parameters carry no defaults so the six-argument token overload above
// stays unambiguous for existing callers; relativeSlotStart defaults to
// 0 for full-range and prefix requests.
void SyncTranslatedTableUmaTextures(
    ScarlettCommandList& list,
    UINT64 titleHandle,
    UINT tableCount,
    bool& outRecordedUpload,
    const cmdlist_binding_detail::DescriptorTableScan* scan,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    const TableResourceAccessSummary* accessSummary,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease,
    UINT relativeSlotStart = 0u) noexcept;
void ResolveGraphicsDescriptorHeaps(
    const ScarlettCommandList& list,
    ID3D12DescriptorHeap*& outViewHeap,
    ID3D12DescriptorHeap*& outSamplerHeap) noexcept;
bool ValidateGraphicsStrideBuffer(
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
enum class PreparedDrawContextStatus : uint8_t {
    Ok,
    StrideInvalid,
    MeshListUnavailable,
    RetentionFailed,
};
struct RetainedDrawBindingsMark {
    size_t heapsBefore = 0u;
    size_t leasesBefore = 0u;
};
PreparedDrawContextStatus PrepareTranslatedDrawContextAndRetain(
    ScarlettCommandList& list,
    TranslatedResolvers& resolvers,
    const TranslatedGraphicsReadyState& ready,
    const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& plan,
    ID3D12PipelineState* targetPso,
    ID3D12RootSignature* targetRoot,
    ID3D12DescriptorHeap* boundViewHeap,
    ID3D12DescriptorHeap* boundSamplerHeap,
    ID3D12DescriptorHeap* fallbackSamplerHeap,
    bool rectListExpandedByGs,
    pc_compat::translated_gfx::TranslatedDrawContext& outCtx,
    RetainedDrawBindingsMark& outMark,
    ID3D12GraphicsCommandList6** outMeshList6 = nullptr) noexcept;
void CommitTranslatedGraphicsDrawSuccess(
    ScarlettCommandList& list,
    ID3D12RootSignature* targetRoot,
    bool isMesh) noexcept;
bool StageTranslatedIndexBuffer(
    ScarlettCommandList& list,
    D3D12_INDEX_BUFFER_VIEW& outIbView,
    ID3D12Resource** outNativeIbResource = nullptr) noexcept;
struct NativeGraphicsInputs {
    std::array<ID3D12Resource*, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vertices{};
    UINT count = 0;
    ID3D12Resource* index = nullptr;
    bool Prepare(ScarlettCommandList& list) const noexcept;
};
bool StageTranslatedVertexBuffers(
    NativeGraphicsInputs& inputs,
    ScarlettCommandList& list,
    const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& plan,
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT>& outViews,
    UINT& outFirstSlot,
    UINT& outCount) noexcept;
void BindTranslatedOutputAndRasterState(
    ScarlettCommandList& list, const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& plan) noexcept;
void EmitMergedPostDrawBarriers(
    ID3D12GraphicsCommandList* desktop,
    bool recorded,
    const TranslatedResolvers& resolvers) noexcept;
DemandedGraphicsPipeline ResolveDemandedGraphicsPipeline(
    const ScarlettCommandList& list,
    const pipeline_binding::GraphicsPipelineRegistry::Binding& binding,
    bool indirectDemand = false) noexcept;
const char* PrepareTranslatedGraphicsHeaps(
    ScarlettCommandList& list, const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& plan,
    ID3D12DescriptorHeap*& viewHeap,
    ID3D12DescriptorHeap*& samplerHeap, ID3D12DescriptorHeap*& fallbackSamplerHeap) noexcept;
bool PrepareTranslatedGraphicsState(
    ScarlettCommandList& list,
    const TranslatedGraphicsCommand& command,
    const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& selectedPlan,
    ID3D12DescriptorHeap* boundViewHeap,
    TranslatedGraphicsReadyState& outReady,
    const char** outReason) noexcept;
IUnknown* CaptureSelectedGraphicsBefore(ScarlettCommandList& list,
    const std::array<uint8_t, 32u>& shader, ID3D12PipelineState* pso, UINT writerOp,
    bool singleLegacyIndirect = false) noexcept;
void CaptureSelectedGraphicsAfter(ScarlettCommandList& list, IUnknown* lease) noexcept;
void CaptureExposureRtv(
    ScarlettCommandList& list,
    const std::array<uint8_t, 32u>& shader,
    ID3D12PipelineState* pso) noexcept;
void MarkCrossFormatAliasSourcesAfterGfxDraw(
    ScarlettCommandList& list,
    const pc_compat::translated_shader_cache::TranslatedGraphicsPlan& plan,
    const TranslatedResolvers& resolvers,
    const pc_compat::translated_gfx::GraphicsUavAccess& uavAccess) noexcept;

// ---------------------------------------------------------------------------
// Functions provided by translated_gfx_indirect.cpp
// ---------------------------------------------------------------------------

bool ResolveTranslatedComputeIndirectCommandSignature(
    ID3D12Device* device,
    ID3D12RootSignature* translatedRoot,
    const pc_compat::translated_shader_cache::TranslatedStagePlan& csPlan,
    const CommandSignatureMeta& sigMeta,
    ComPtr<ID3D12CommandSignature>& outCmdSig,
    bool wideSegment, UINT wideUdIndex) noexcept;
std::shared_ptr<pc_compat::ScarlettIndirectClampPass> AcquireDeviceIndirectClampPass(
    ID3D12Device* device) noexcept;
void ReleaseTranslatedIndirectCachesForDevice(ID3D12Device* device) noexcept;

} // namespace pc_compat::d3d12_internal::translated_gfx_detail
