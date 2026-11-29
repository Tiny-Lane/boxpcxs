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
using MakeBoundedGraphicsRootViewFn = bool (*)(
    void* context, ID3D12DescriptorHeap* heap, D3D12_ROOT_PARAMETER_TYPE type,
    const scarlett_compute::ResolvedRootGpuVa& root, D3D12_GPU_DESCRIPTOR_HANDLE& out) noexcept;
using MakeBoundedGraphicsRootViewExFn = bool (*)(
    void* context, ID3D12DescriptorHeap* heap, D3D12_ROOT_PARAMETER_TYPE type,
    const scarlett_compute::ResolvedRootGpuVa& root, bool allowUnalignedBias,
    D3D12_GPU_DESCRIPTOR_HANDLE& out) noexcept;
using ResolveGraphicsTableViewVaFn = bool (*)(
    void* context, uint8_t tableSlot, uint32_t dwordOffset, uint64_t& outTitleVa) noexcept;
using RefreshBindlessHeapBuffersFn = void (*)(
    void* context, ID3D12DescriptorHeap* viewHeap) noexcept;

inline constexpr UINT kStrideDwords = 1u << 21u;
inline constexpr UINT kMaxSparseStrides = 32u;

struct StrideEntry {
    UINT heapIndex = 0;
    // Low 30 bits: byte stride. Bits 31 and 30: integer and signed format.
    UINT encodedStride = 0;
};

struct StrideUploadTicket {
    ID3D12Fence* fence = nullptr;
    UINT64 value = 0;
};

// Owned per device. The completion fence must cover all executions of the
// recorded commands, including replay, on one ordered queue timeline. Discard
// is only for recordings that have been abandoned and can never be submitted.
// Drain the owning queues before destroying the ring.
class StrideUploadRing {
public:
    explicit StrideUploadRing(ID3D12Device* device, UINT capacity = 8);
    ~StrideUploadRing();
    StrideUploadRing(const StrideUploadRing&) = delete;
    StrideUploadRing& operator=(const StrideUploadRing&) = delete;

    [[nodiscard]] D3D12_GPU_VIRTUAL_ADDRESS Stage(
        std::span<const StrideEntry> entries, StrideUploadTicket ticket) noexcept;
    void DiscardUnsubmitted(StrideUploadTicket ticket) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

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
    MakeBoundedGraphicsRootViewFn makeBoundedRootView = nullptr;
    MakeBoundedGraphicsRootViewExFn makeBoundedRootViewEx = nullptr;
    void* rootVaContext = nullptr;
    ResolveGraphicsTableViewVaFn resolveTableViewTitleVa = nullptr;
    void* tableViewVaContext = nullptr;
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

    // An external table must cover the full ABI range and supply its byte
    // size. A complete sparse snapshot defines every omitted slot as zero.
    D3D12_GPU_VIRTUAL_ADDRESS strideBufferVa = 0;
    UINT64 strideBufferBytes = 0;
    std::span<const StrideEntry> sparseStrides;
    bool sparseStridesComplete = false;
    StrideUploadRing* strideRing = nullptr;
    StrideUploadTicket strideTicket{};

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

    // Legacy certification flag when resolveRootIndexedTable is not supplied.
    // Required when kFeatRootIndexedViews is set and resolveRootIndexedTable is null.
    bool rootIndexedViewsPrepared = false;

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

    // Optional streak-filter state pointers (default nullptr = always bind).
    // When non-null, Bind()/BindIa() skip redundant SetDescriptorHeaps,
    // SetGraphicsRootSignature, SetPipelineState, and IASetPrimitiveTopology
    // calls when unchanged and update the pointed-to values on emit.
    ID3D12PipelineState** lastPso = nullptr;
    ID3D12RootSignature** lastRootSig = nullptr;
    ID3D12DescriptorHeap** lastViewHeap = nullptr;
    ID3D12DescriptorHeap** lastSamplerHeap = nullptr;
    D3D12_PRIMITIVE_TOPOLOGY* lastTopology = nullptr;
};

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

using SamplerHeapHandle = Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>;

// Acquires a per-device shader-visible sampler heap initialized with valid
// default samplers (weak-cached so it never extends device lifetime globally).
[[nodiscard]] std::shared_ptr<const SamplerHeapHandle> AcquireFallbackSamplerHeap(
    ID3D12Device* device) noexcept;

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

[[nodiscard]] bool TryRecordTranslatedExecuteIndirect(
    const TranslatedDrawContext& ctx, ID3D12CommandSignature* cmdSig, UINT maxCommandCount,
    ID3D12Resource* argumentBuffer, UINT64 argumentBufferOffset,
    ID3D12Resource* countBuffer, UINT64 countBufferOffset,
    bool isMesh, bool isIndexed, TranslatedDrawCounters& counters,
    const char** outSkipReason = nullptr) noexcept;

// Lightweight fixed-state + pack-entry snapshot stored when a Scarlett graphics/mesh
// PSO is registered. Zero DXIL reads, zero root signature creation, and zero native
// ID3D12PipelineState / LoadPipeline calls occur until first bind.
struct LazyGraphicsPsoSpec {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    D3D12_DEPTH_STENCIL_DESC1 depthStencil1{};
    std::vector<D3D12_INPUT_ELEMENT_DESC> inputElements;
    std::vector<std::string> semanticNames;
    const translated_shader_cache::PackIndexEntry* primaryEntry = nullptr;
    const translated_shader_cache::PackIndexEntry* psEntry = nullptr;
    bool isMesh = false;
    bool useDepthStencil1 = false;
    // True when the title created this graphics PSO with Xbox
    // D3D12XBOX_PRIMITIVE_TOPOLOGY_TYPE_RECT (19). Must be captured before
    // SanitizeGraphicsPrimitiveTopologyType maps 19 -> TRIANGLE.
    bool isRectList = false;

    // Rebinds desc.InputLayout.pInputElementDescs and element SemanticName pointers
    // after building, copying, or moving this spec.
    void FixupInputLayoutPointers() noexcept;
};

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
        FatalHrCallback onFatalHr = {}) noexcept;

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

    void ClearTemplateCache() noexcept;
    [[nodiscard]] size_t TemplateCacheSize() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pc_compat::translated_gfx
