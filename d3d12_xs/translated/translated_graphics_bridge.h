#pragma once

#include "../scarlett_pipeline_binding.h"
#include "../scarlett_translated_shader_cache.h"
#include "translated_pipeline_library.h"
#include "translated_rectlist.h"
#include "translated_root_indexed_views.h"

namespace pc_compat::scarlett_compute {
class StagedRootConstants;
struct ResolvedRootGpuVa;
}

namespace pc_compat::translated_gfx {

using ShaderSha256 = std::array<uint8_t, 32>;
using GraphicsTargetSignature = pc_compat::scarlett_pipeline::GraphicsTargetSignature;

[[nodiscard]] inline bool SupportsIndependentStencilMasks(ID3D12Device* device) noexcept
{
    D3D12_FEATURE_DATA_D3D12_OPTIONS14 options{};
    return device && SUCCEEDED(device->CheckFeatureSupport(
        D3D12_FEATURE_D3D12_OPTIONS14, &options, sizeof(options))) &&
        options.IndependentFrontAndBackStencilRefMaskSupported != FALSE;
}

// Keep registration, demand and compiler priority on the same policy.
inline bool IsScreenPassPriorityDesc(
    bool isMesh, size_t inputElementCount, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept
{
    if (isMesh) {
        return false;
    }
    if (translated_shader_cache::detail::SanitizeGraphicsPrimitiveTopologyType(desc.PrimitiveTopologyType) !=
        D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE) {
        return false;
    }
    const bool hasDsv = (desc.DSVFormat != DXGI_FORMAT_UNKNOWN);
    const bool writesDepth =
        hasDsv &&
        desc.DepthStencilState.DepthEnable != FALSE &&
        desc.DepthStencilState.DepthWriteMask != D3D12_DEPTH_WRITE_MASK_ZERO;
    // 1. Zero-input fullscreen passes: color passes that do not write depth
    //    (deferred lighting, sky/atmosphere, fog/SSR, stencil resolves,
    //    tonemap/LUT bakes), depth-only fullscreen passes (Hi-Z / depth copies),
    //    and UAV-only fullscreen rasterizer producers (no RTV and no DSV).
    if (inputElementCount == 0u) {
        if (desc.NumRenderTargets == 0u) {
            return true;
        }
        return !writesDepth;
    }
    // 2. Depthless 2D / screen / bake / UI passes using a minimal quad or UI
    //    vertex layout (e.g. POSITION, POSITION+TEXCOORD, POSITION+COLOR).
    if (!hasDsv && desc.NumRenderTargets > 0u && inputElementCount <= 2u) {
        return true;
    }
    // 3. Position-only bounding-volume passes that do not write depth into
    //    1-2 targets (deferred local light volumes, sky domes, stencil masks).
    if (hasDsv && !writesDepth &&
        desc.NumRenderTargets >= 1u && desc.NumRenderTargets <= 2u &&
        inputElementCount == 1u) {
        return true;
    }
    return false;
}

struct StagedGraphicsTable {
    bool bound = false;
    UINT64 titleHandle = 0;
};

struct StagedGraphicsRootDescriptor {
    bool bound = false;
    D3D12_ROOT_PARAMETER_TYPE type = D3D12_ROOT_PARAMETER_TYPE_CBV;
    D3D12_GPU_VIRTUAL_ADDRESS titleVa = 0;
};

struct ResolvedGraphicsTable {
    ID3D12DescriptorHeap* heap = nullptr;
    UINT heapIndex = 0;
    bool isSampler = false;
    UINT resolvedSpan = 0;
};

inline constexpr uint32_t kMaxHalfViewSlotsPerTable = 64u;

struct GraphicsTableResolveRequest {
    uint8_t tableSlot = 0u;
    UINT64 titleHandle = 0ull;
    std::span<const uint32_t> halfViewRelSlots{};
    uint32_t halfViewRequiredSpan = 0u;
};

using ResolveGraphicsTableFn = bool (*)(
    void* context, UINT64 titleHandle, ResolvedGraphicsTable& out) noexcept;
using ResolveGraphicsTableExFn = bool (*)(
    void* context, const GraphicsTableResolveRequest& request, ResolvedGraphicsTable& out) noexcept;
using ResolveGraphicsRootVaFn = bool (*)(
    void* context, UINT64 titleVa, D3D12_ROOT_PARAMETER_TYPE type,
    scarlett_compute::ResolvedRootGpuVa& out) noexcept;
using MakeBoundedGraphicsRootViewExFn = bool (*)(
    void* context, ID3D12DescriptorHeap* heap, D3D12_ROOT_PARAMETER_TYPE type,
    const scarlett_compute::ResolvedRootGpuVa& root, bool allowUnalignedBias,
    D3D12_GPU_DESCRIPTOR_HANDLE& out) noexcept;
using ResolveGraphicsTableViewVaFn = bool (*)(
    void* context, uint8_t tableSlot, uint32_t dwordOffset, uint64_t& outTitleVa) noexcept;
using ResolveGraphicsTlasFn = bool (*)(
    void* context, uint8_t tableSlot, uint32_t tableDword,
    D3D12_GPU_VIRTUAL_ADDRESS& outHostGpuVa) noexcept;
using RefreshBindlessHeapBuffersFn = void (*)(
    void* context, ID3D12DescriptorHeap* viewHeap) noexcept;

inline constexpr UINT kStrideDwords = 1u << 21u;

struct TranslatedDrawContext {
    ID3D12GraphicsCommandList* cmdList = nullptr;
    ID3D12PipelineState* desktopPso = nullptr;
    ID3D12RootSignature* translatedRoot = nullptr;
    const translated_shader_cache::TranslatedGraphicsPlan* plan = nullptr;
    // Optional override for callers that build their MS/PS plan separately.
    std::span<const translated_shader_cache::TranslatedStagePlan> meshStages;

    const scarlett_compute::StagedRootConstants* constants = nullptr;
    std::span<const StagedGraphicsTable> tables;
    ResolveGraphicsTableFn resolveTable = nullptr;
    ResolveGraphicsTableExFn resolveTableEx = nullptr;
    void* tableContext = nullptr;
    std::span<const StagedGraphicsRootDescriptor> rootDescriptors;
    ResolveGraphicsRootVaFn resolveRootVa = nullptr;
    MakeBoundedGraphicsRootViewExFn makeBoundedRootViewEx = nullptr;
    void* rootVaContext = nullptr;
    ResolveGraphicsTableViewVaFn resolveTableViewTitleVa = nullptr;
    void* tableViewVaContext = nullptr;
    ResolveGraphicsTlasFn resolveTlas = nullptr;
    void* tlasContext = nullptr;
    RefreshBindlessHeapBuffersFn refreshBindlessHeapBuffers = nullptr;
    void* bindlessHeapContext = nullptr;

    ID3D12DescriptorHeap* viewHeap = nullptr;
    ID3D12DescriptorHeap* samplerHeap = nullptr;
    // Optional shader-visible fallback sampler heap owned by the caller for
    // single-heap (CBV_SRV_UAV only) bindings when the root signature sets
    // D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED. Used only to
    // satisfy SetDescriptorHeaps; sampler tables still require samplerHeap.
    ID3D12DescriptorHeap* fallbackSamplerHeap = nullptr;
    UINT rawViewsBase = 0;
    // The heap publisher certifies descriptor types, null/raw slots and the
    // full range this PSO may index, including indices computed on the GPU.
    bool heapContentsReady = false;

    D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    UINT firstVertexBufferSlot = 0;
    std::span<const D3D12_VERTEX_BUFFER_VIEW> vertexBuffers;
    D3D12_INDEX_BUFFER_VIEW indexBuffer{};

    // An external table must cover the full ABI range and supply its byte size.
    D3D12_GPU_VIRTUAL_ADDRESS strideBufferVa = 0;
    UINT64 strideBufferBytes = 0;

    // Verified page-directory / fault-buffer / heap-run binding required for
    // shaders carrying kFeatSlotMemory (t254 / u253 / kUserMemoryBase).
    // Default ready==false fails closed until the caller establishes bindings.
    translated_shader_cache::TranslatedPageDirectoryBinding pageDirectory{};

    // Optional active resolver for shaders carrying kFeatRootIndexedViews.
    // When non-null, Prepare() evaluates every stage.rootIndexedViews entry
    // against the staged root constants, groups them per tableSlot, invokes
    // resolveRootIndexedTable to materialize and retain the exact required
    // descriptor span and source views, and marshals the returned heapIndex
    // directly into stage user data (bypassing generic resolveTable for those
    // slots). Fails closed if resolution, span bounds, or lifetime retention fail.
    ResolveRootIndexedTableFn resolveRootIndexedTable = nullptr;
    void* rootIndexedTableContext = nullptr;

    // When true, unwritten root constant slots/dwords default to 0u instead of
    // rejecting the draw (matches hardware zero-default behavior at runtime).
    bool allowZeroDefaultConstants = false;
    // Reflects kUserBvhEmpty special user-data (false when BVH raytracing is active).
    bool bvhEmpty = true;

    // True when desktopPso carries a synthesized RECTLIST Geometry Shader
    // (either from LazyGraphicsPsoSpec::isRectList or MaterializeRectListVariant).
    // Permits Direct, Indexed, and ExecuteIndirect RECTLIST draws to execute
    // natively on GPU with D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST and unchanged counts.
    bool rectListExpandedByGs = false;

    // Optional per-command-list native desktop state cache. When non-null,
    // Prepare/Bind/BindIa filter redundant D3D12 state-setting calls and
    // heap GetDesc() queries while preserving strict D3D12 dynamic-resource
    // invalidation rules.
    struct TranslatedGraphicsStateCache* stateCache = nullptr;
};

// Standard-layout, non-owning native graphics state cache embedded on
// ScarlettCommandList to eliminate redundant per-draw D3D12 API calls.
// Holds zero COM references; invalidated on Reset, ClearState, segment seal,
// descriptor heap changes, internal blits, external passes, and intervening ops.
struct TranslatedGraphicsStateCache {
    struct StageConstCache {
        bool valid = false;
        UINT param = UINT_MAX;
        UINT count = 0u;
        std::array<uint32_t, translated_shader_cache::kMaxUserDataDwords> data{};
    };

    ID3D12GraphicsCommandList* cmdList = nullptr;
    UINT64 recordingGeneration = 0ull;
    UINT32 lastRecentOpTotal = 0u;
    const void* boundTitlePso = nullptr;

    bool heapsValid = false;
    std::array<ID3D12DescriptorHeap*, 2u> boundHeaps{};
    ID3D12DescriptorHeap* cachedViewHeap = nullptr;
    UINT cachedViewHeapCount = 0u;
    ID3D12DescriptorHeap* cachedSamplerHeap = nullptr;
    UINT cachedSamplerHeapCount = 0u;

    ID3D12Resource* cachedStrideBuffer = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS cachedStrideVa = 0ull;
    UINT64 cachedStrideBytes = 0ull;

    bool rootSigValid = false;
    ID3D12RootSignature* boundRootSig = nullptr;

    bool psoValid = false;
    ID3D12PipelineState* boundPso = nullptr;

    UINT64 rootParamValidMask = 0ull;
    std::array<uint8_t, 64u> rootParamKinds{};
    std::array<uint64_t, 64u> rootParamValues{};
    std::array<StageConstCache, 2u> stageConsts{};
    bool lastRootSrv3Valid = false;
    bool lastRootSrv3UmaPool = false;
    ID3D12Resource* lastRootSrv3Resource = nullptr;
    UINT64 lastRootSrv3Offset = 0ull;
    UINT64 lastRootSrv3Bytes = 0ull;

    bool topologyValid = false;
    D3D_PRIMITIVE_TOPOLOGY boundTopology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;

    bool vbValid = false;
    UINT vbFirstSlot = 0u;
    UINT vbCount = 0u;
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> boundVbs{};

    bool ibValid = false;
    D3D12_INDEX_BUFFER_VIEW boundIb{};

    bool omValid = false;
    struct AttachmentViewRange {
        UINT mip;
        UINT plane;
        UINT firstArraySlice;
        UINT arraySize;
        bool operator==(const AttachmentViewRange&) const = default;
    };
    UINT boundRtvCount = 0u;
    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> boundRtvHandles{};
    std::array<const ID3D12Resource*, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> boundRtvResources{};
    std::array<DXGI_FORMAT, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> boundRtvFormats{};
    std::array<AttachmentViewRange, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> boundRtvRanges{};
    bool boundHasDsv = false;
    D3D12_CPU_DESCRIPTOR_HANDLE boundDsvHandle{};
    const ID3D12Resource* boundDsvResource = nullptr;
    DXGI_FORMAT boundDsvFormat = DXGI_FORMAT_UNKNOWN;
    AttachmentViewRange boundDsvRange{};
    D3D12_DSV_FLAGS boundDsvFlags = D3D12_DSV_FLAG_NONE;

    bool viewportValid = false;
    UINT boundViewportCount = 0u;
    std::array<D3D12_VIEWPORT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> boundViewports{};

    bool scissorValid = false;
    UINT boundScissorCount = 0u;
    std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> boundScissors{};

    bool stencilValid = false;
    UINT boundStencilRef = 0u;

    bool blendFactorValid = false;
    std::array<FLOAT, 4u> boundBlendFactor{};

    bool depthBoundsValid = false;
    FLOAT boundDepthBoundsMin = 0.0f;
    FLOAT boundDepthBoundsMax = 1.0f;

    bool desktopListTypeValid = false;
    D3D12_COMMAND_LIST_TYPE cachedDesktopListType = D3D12_COMMAND_LIST_TYPE_BUNDLE;

    bool resolvedHeapsValid = false;
    UINT resolvedHeapInputCount = 0u;
    std::array<ID3D12DescriptorHeap*, 2u> resolvedHeapInputs{};
    ID3D12DescriptorHeap* resolvedViewHeap = nullptr;
    ID3D12DescriptorHeap* resolvedSamplerHeap = nullptr;
    ID3D12DescriptorHeap* resolvedFallbackSamplerHeap = nullptr;

    const void* cachedPreTablePlanKey = nullptr;
    const void* cachedPreTablePlanPtr = nullptr;

    bool overlayValid = false;
    const void* overlayBindingPtr = nullptr;
    const void* overlayBasePtr = nullptr;
    D3D_PRIMITIVE_TOPOLOGY overlayTopology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D12PipelineState* overlayPso = nullptr;
    ID3D12RootSignature* overlayRoot = nullptr;
    const void* overlayPlan = nullptr;
    bool overlayIsRectList = false;
    std::shared_ptr<const void> overlayOwner;

    bool formatValidated = false;
    const void* formatValidatedPlan = nullptr;

    UINT64 omTextureStateEpoch = UINT64_MAX;
    const void* omBoundPlan = nullptr;
    UINT64 omRtW = 0ull;
    UINT omRtH = 0u;

    bool bindingsRetained = false;
    size_t retainedTransfersMin = 0u;
    size_t retainedHeapsMin = 0u;
    ID3D12Resource* retainedStrideBuffer = nullptr;
    ID3D12DescriptorHeap* retainedViewHeap = nullptr;
    ID3D12DescriptorHeap* retainedSamplerHeap = nullptr;
    ID3D12DescriptorHeap* retainedFallbackSamplerHeap = nullptr;
    const void* retainedPlan = nullptr;

    uint32_t fastDirtyFlagsSet = 0u;

    const ID3D12Resource* lastBakeFlushRtv = nullptr;
    const ID3D12DescriptorHeap* lastBakeFlushHeap = nullptr;

    void InvalidateOmAndOverlay() noexcept
    {
        omValid = false;
        omTextureStateEpoch = UINT64_MAX;
        omBoundPlan = nullptr;
        omRtW = 0ull;
        omRtH = 0u;
        overlayValid = false;
        overlayBindingPtr = nullptr;
        overlayBasePtr = nullptr;
        overlayPso = nullptr;
        overlayRoot = nullptr;
        overlayPlan = nullptr;
        overlayIsRectList = false;
        overlayOwner.reset();
        formatValidated = false;
        formatValidatedPlan = nullptr;
        bindingsRetained = false;
    }

    void InvalidateRootArguments() noexcept
    {
        rootParamValidMask = 0ull;
        stageConsts[0].valid = false;
        stageConsts[1].valid = false;
        lastRootSrv3Valid = false;
        lastRootSrv3UmaPool = false;
        lastRootSrv3Resource = nullptr;
        lastRootSrv3Offset = 0ull;
        lastRootSrv3Bytes = 0ull;
    }

    void InvalidatePso() noexcept
    {
        psoValid = false;
        boundPso = nullptr;
        boundTitlePso = nullptr;
    }

    void InvalidateHeapsAndRoot() noexcept
    {
        heapsValid = false;
        boundHeaps = {};
        resolvedHeapsValid = false;
        resolvedHeapInputCount = 0u;
        resolvedHeapInputs = {};
        resolvedViewHeap = nullptr;
        resolvedSamplerHeap = nullptr;
        resolvedFallbackSamplerHeap = nullptr;
        rootSigValid = false;
        boundRootSig = nullptr;
        bindingsRetained = false;
        lastBakeFlushRtv = nullptr;
        lastBakeFlushHeap = nullptr;
        InvalidateRootArguments();
    }

    void InvalidateAll() noexcept
    {
        cmdList = nullptr;
        recordingGeneration = 0ull;
        lastRecentOpTotal = 0u;
        cachedViewHeap = nullptr;
        cachedViewHeapCount = 0u;
        cachedSamplerHeap = nullptr;
        cachedSamplerHeapCount = 0u;
        cachedStrideBuffer = nullptr;
        cachedStrideVa = 0ull;
        cachedStrideBytes = 0ull;
        desktopListTypeValid = false;
        cachedDesktopListType = D3D12_COMMAND_LIST_TYPE_BUNDLE;
        cachedPreTablePlanKey = nullptr;
        cachedPreTablePlanPtr = nullptr;
        fastDirtyFlagsSet = 0u;
        InvalidateHeapsAndRoot();
        InvalidatePso();
        InvalidateOmAndOverlay();
        topologyValid = false;
        vbValid = false;
        ibValid = false;
        viewportValid = false;
        scissorValid = false;
        stencilValid = false;
        blendFactorValid = false;
        depthBoundsValid = false;
    }
};
static_assert(std::is_standard_layout_v<TranslatedGraphicsStateCache>);

struct TranslatedDrawCounters {
    std::atomic<UINT64> execDrawIndexed{0};
    std::atomic<UINT64> execDrawInstanced{0};
    std::atomic<UINT64> execDispatchMesh{0};
    std::atomic<UINT64> execExecuteIndirect{0};
    std::atomic<UINT64> skipUnboundTable{0};
    std::atomic<UINT64> skipUnbackedRootVa{0};
    std::atomic<UINT64> skipHeapNotBound{0};
    std::atomic<UINT64> skipInvalidDraw{0};
};

struct TranslatedGraphicsSkipBreakdown {
    UINT64 recording = 0;
    UINT64 pendingCustom = 0;
    UINT64 constant = 0;
    UINT64 heaps = 0;
    UINT64 providerNoPlan = 0;
    UINT64 providerRtv = 0;
    UINT64 providerDsv = 0;
    UINT64 providerStride = 0;
    UINT64 providerOther = 0;
    UINT64 topology = 0;
    UINT64 iaStage = 0;
    UINT64 strides = 0;
    UINT64 lifetime = 0;
    UINT64 bridgeInvalid = 0;
    UINT64 bridgeHeap = 0;
    UINT64 bridgeTable = 0;
    UINT64 bridgeRootVa = 0;

    [[nodiscard]] constexpr UINT64 Total() const noexcept
    {
        return recording + pendingCustom + constant + heaps +
            providerNoPlan + providerRtv + providerDsv + providerStride + providerOther +
            topology + iaStage + strides + lifetime +
            bridgeInvalid + bridgeHeap + bridgeTable + bridgeRootVa;
    }
};

// The caller supplies the matched PSO/root/plan and active raster state on a direct list. It
// owns resource transitions, descriptor and resource lifetime through GPU
// completion, and restoration of its root state after a successful call.
// False leaves the command list untouched and permits the existing fallback.
[[nodiscard]] bool TryRecordTranslatedDrawIndexed(
    const TranslatedDrawContext& ctx, UINT indexCount, UINT instanceCount, UINT startIndex,
    INT baseVertex, UINT startInstance, TranslatedDrawCounters& counters,
    const char** outSkipReason = nullptr) noexcept;

[[nodiscard]] bool TryRecordTranslatedDrawInstanced(
    const TranslatedDrawContext& ctx, UINT vertexCount, UINT instanceCount, UINT startVertex,
    UINT startInstance, TranslatedDrawCounters& counters, const char** outSkipReason = nullptr) noexcept;

[[nodiscard]] bool TryRecordTranslatedDispatchMesh(
    ID3D12GraphicsCommandList6* cmdList6, const TranslatedDrawContext& ctx,
    UINT gx, UINT gy, UINT gz, TranslatedDrawCounters& counters,
    const char** outSkipReason = nullptr) noexcept;

struct IndirectMeshStatistics {
    ID3D12QueryHeap* heap;
    ID3D12Resource* readback;
    UINT64 offset;
};

[[nodiscard]] bool TryRecordTranslatedExecuteIndirect(
    const TranslatedDrawContext& ctx, ID3D12CommandSignature* cmdSig, UINT maxCommandCount,
    ID3D12Resource* argumentBuffer, UINT64 argumentBufferOffset,
    ID3D12Resource* countBuffer, UINT64 countBufferOffset,
    bool isMesh, bool isIndexed, TranslatedDrawCounters& counters,
    const char** outSkipReason = nullptr,
    bool clampDispatchedPso = true,
    bool signatureMutatesState = true,
    const IndirectMeshStatistics* statistics = nullptr) noexcept;

// Lightweight fixed-state + pack-entry snapshot stored when a Scarlett graphics/mesh
// PSO is registered. Zero DXIL reads, zero root signature creation, and zero native
// ID3D12PipelineState / LoadPipeline calls occur until first bind.
struct LazyGraphicsPsoSpec {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    GraphicsDepthStencilState depthStencil;
    std::vector<D3D12_INPUT_ELEMENT_DESC> inputElements;
    std::vector<std::string> semanticNames;
    const translated_shader_cache::PackIndexEntry* primaryEntry = nullptr;
    const translated_shader_cache::PackIndexEntry* psEntry = nullptr;
    bool isMesh = false;
    // True when the title created this graphics PSO with Xbox
    // D3D12XBOX_PRIMITIVE_TOPOLOGY_TYPE_RECT (19). Must be captured before
    // SanitizeGraphicsPrimitiveTopologyType maps 19 -> TRIANGLE.
    bool isRectList = false;

    // Rebinds desc.InputLayout.pInputElementDescs and element SemanticName pointers
    // after building, copying, or moving this spec.
    void FixupInputLayoutPointers() noexcept;
};

// Isolated host worker replays captured native fixed state. No shared
// pipeline-library writes, and no synthesized combinations of shaders.
// Pass a TranslatedPipelineLibrary (or set PC_COMPAT_D3D12_HOST_PREWARM_PSOLIB=1)
// to reuse/populate the persistent .psolib; default nullptr warms driver cache only.
HRESULT RunHostGraphicsPrewarm(ID3D12Device* device,
    const translated_shader_cache::PackCache& pack,
    const std::filesystem::path& manifest,
    std::shared_ptr<translated_shader_cache::TranslatedPipelineLibrary> library = nullptr) noexcept;

struct GraphicsPrewarmProgress {
    uint64_t queued = 0;
    uint64_t outstanding = 0;
    uint64_t ready = 0;
    uint64_t failed = 0;
    uint64_t cancelled = 0;
    // Stale or incompatible .gpr records skipped before native PSO compilation
    // (for example shader not in the active pack, hostPipelineIdentity mismatch,
    // or unsupported device feature). Never counted as ready or failed.
    uint64_t stale = 0;
    uint64_t cached = 0;
    uint64_t compiled = 0;
};
[[nodiscard]] GraphicsPrewarmProgress SnapshotGraphicsPrewarmProgress() noexcept;

struct MaterializedGraphicsPso {
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature;
    std::shared_ptr<const translated_shader_cache::TranslatedGraphicsPlan> plan;
    bool loadedFromCache = false;
    bool loadedFromDedup = false;
    bool isRectListVariant = false;
    uint64_t rectListGsSignatureHash = 0ull;
};

// Per-device on-demand materializer for lazily registered graphics/mesh PSOs.
// Owns a 32-way sharded PreparedGraphicsTemplate cache populated only on first bind,
// checks TranslatedPipelineLibrary (128-shard in-memory dedup -> disk .psolib in <1ms)
// inline so warm hits never drop the first draw, and dispatches cold misses through
// AsyncPsoCompiler without holding any global lock during driver PSO compilation.
class LazyGraphicsPsoMaterializer {
public:
    using PublishCallback = std::function<void(HRESULT, MaterializedGraphicsPso)>;
    using FatalHrCallback = std::function<void(const char*, HRESULT)>;
    // Registers the exact pending key and returns whether a critical draw already demands it.
    using PendingKeyCallback = std::function<bool(const std::wstring&)>;

    LazyGraphicsPsoMaterializer();
    ~LazyGraphicsPsoMaterializer();
    LazyGraphicsPsoMaterializer(const LazyGraphicsPsoMaterializer&) = delete;
    LazyGraphicsPsoMaterializer& operator=(const LazyGraphicsPsoMaterializer&) = delete;

    // Returns S_OK if materialized inline (publish invoked before return),
    // S_FALSE if queued for async high-priority compilation, or FAILED(hr) on error.
    HRESULT MaterializeOnFirstBind(
        ID3D12Device* device,
        const translated_shader_cache::PackCache& pack,
        const std::shared_ptr<translated_shader_cache::TranslatedPipelineLibrary>& library,
        const std::shared_ptr<translated_shader_cache::AsyncPsoCompiler>& compiler,
        const std::shared_ptr<const LazyGraphicsPsoSpec>& spec,
        PublishCallback publish,
        bool syncOnMiss = translated_shader_cache::LazyTranslatedPsoSyncOnFirstBind(),
        FatalHrCallback onFatalHr = {},
        PendingKeyCallback onPendingKey = {}) noexcept;

    // Materializes an alternate single-RT color-space variant (UNORM <-> SRGB) reusing
    // the base overlay's synthesized root signature and the disk/dedup PipelineLibrary.
    HRESULT MaterializeColorSpaceVariant(
        ID3D12Device* device,
        const translated_shader_cache::PackCache& pack,
        const std::shared_ptr<translated_shader_cache::TranslatedPipelineLibrary>& library,
        const std::shared_ptr<const LazyGraphicsPsoSpec>& spec,
        ID3D12RootSignature* baseRoot,
        const translated_shader_cache::TranslatedGraphicsPlan& basePlan,
        DXGI_FORMAT alternateRtvFormat,
        MaterializedGraphicsPso& outVariant,
        FatalHrCallback onFatalHr = {}) noexcept;

    // Materializes a general 0..8 RTV + DSV + MSAA target format variant reusing
    // the base overlay's synthesized root signature and the disk/dedup PipelineLibrary.
    // Always re-runs integer RT blend sanitization and clamps invalid RTV/DSV/SampleDesc.
    HRESULT MaterializeTargetVariant(
        ID3D12Device* device,
        const translated_shader_cache::PackCache& pack,
        const std::shared_ptr<translated_shader_cache::TranslatedPipelineLibrary>& library,
        const std::shared_ptr<const LazyGraphicsPsoSpec>& spec,
        ID3D12RootSignature* baseRoot,
        const translated_shader_cache::TranslatedGraphicsPlan& basePlan,
        const GraphicsTargetSignature& targetSignature,
        MaterializedGraphicsPso& outVariant,
        FatalHrCallback onFatalHr = {}) noexcept;

    // Materializes a GPU RECTLIST variant of a non-mesh graphics PSO by attaching
    // a clean-room gs_6_0 Geometry Shader synthesized from the VS OSG1 (and
    // optional PS PSV0 nointerpolation modes), setting CullMode = NONE and
    // PrimitiveTopologyType = TRIANGLE, and keying the PipelineLibrary entry
    // with AppendRectListPsoKeySuffix so it never collides with TRIANGLELIST PSOs.
    // Optional targetSignature overrides RTV/DSV/SampleDesc when non-null.
    HRESULT MaterializeRectListVariant(
        ID3D12Device* device,
        const translated_shader_cache::PackCache& pack,
        const std::shared_ptr<translated_shader_cache::TranslatedPipelineLibrary>& library,
        const std::shared_ptr<const LazyGraphicsPsoSpec>& spec,
        ID3D12RootSignature* baseRoot,
        const translated_shader_cache::TranslatedGraphicsPlan& basePlan,
        const GraphicsTargetSignature* targetSignature,
        MaterializedGraphicsPso& outVariant,
        FatalHrCallback onFatalHr = {}) noexcept;

    // Resets the per-frame atomic cold-miss PSO wait budget (call on PresentX).
    static void ResetFramePsoWaitBudget() noexcept;

    // Start the captured-use history on the same device and compiler used
    // by normal draws. Stop the feeder before shutting down the compiler.
    // Pass blobWarmMode=true during startup menu prewarm to validate/populate
    // .psolib without retaining transient DXIL templates or COM PSOs in RAM.
    void StartKnownPrewarm(ID3D12Device* device,
        const translated_shader_cache::PackCache& pack,
        const std::shared_ptr<translated_shader_cache::TranslatedPipelineLibrary>& library,
        const std::shared_ptr<translated_shader_cache::AsyncPsoCompiler>& compiler,
        bool blobWarmMode = false,
        std::function<void()> onFeederComplete = {}) noexcept;
    void StopKnownPrewarm() noexcept;
    void ClearTemplateCache() noexcept;
    void TrimIdleTemplateCache(uint64_t nowMs, bool force = false) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pc_compat::translated_gfx
