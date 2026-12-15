#include "translated_graphics_bridge.h"

#include "../scarlett_compute_binding.h"
#include "../scarlett_descriptor_bridge.h"
#include "../hwrt/scarlett_hwrt.h"
#include "../scarlett_sync_diagnostics.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <iterator>
#include <memory>
#include <new>

namespace pc_compat::translated_gfx {
namespace {

namespace cache = translated_shader_cache;
using Microsoft::WRL::ComPtr;
using scarlett_compute::ResolvedRootGpuVa;

constexpr UINT64 kStrideBytes = UINT64{kStrideDwords} * sizeof(UINT);
constexpr uint8_t kHeapStridesSlot = 255;
constexpr uint8_t kTableStridesSlot = 252;
constexpr uint8_t kViewAddressesSlot = cache::kSlotViewAddressesRegister;
constexpr UINT64 kViewAddressBytes = cache::kViewAddressTableBytes;
constexpr UINT kMaxRootParams = 64;

} // namespace

namespace {

using Counter = std::atomic<UINT64>;

bool Skip(Counter& count, const char* reason,
          const char** outReason) noexcept
{
    if (outReason) {
        *outReason = reason;
    }
    count.fetch_add(1, std::memory_order_relaxed);
    return false;
}

struct StageWords {
    UINT param = 0;
    UINT count = 0;
    std::array<uint32_t, cache::kMaxUserDataDwords> data;
};

struct DrawBindings {
    StageWords stages[2];
    size_t stageCount = 0;
    ID3D12Resource* rootResources[kMaxRootParams];
    D3D12_GPU_VIRTUAL_ADDRESS rootVas[kMaxRootParams];
    UINT64 rootBytes[kMaxRootParams];
    D3D12_GPU_DESCRIPTOR_HANDLE rootTables[kMaxRootParams];
    const UINT* originalWords[kMaxRootParams];
    size_t rootCount = 0;
    std::array<UINT, 2> strideParams{UINT_MAX, UINT_MAX};
    D3D12_GPU_VIRTUAL_ADDRESS strideVa = 0;
    UINT viewAddressParam = UINT_MAX;
    D3D12_GPU_VIRTUAL_ADDRESS viewAddressVa = 0;
    ID3D12Resource* viewAddressResource = nullptr;
    UINT memoryParam = UINT_MAX;
    UINT faultsParam = UINT_MAX;
    D3D12_GPU_VIRTUAL_ADDRESS pageDirectoryVa = 0;
    D3D12_GPU_VIRTUAL_ADDRESS faultBufferVa = 0;

    DrawBindings() noexcept = default;
    ~DrawBindings() noexcept
    {
        for (size_t i = 0; i < rootCount; ++i) {
            if (rootResources[i]) {
                rootResources[i]->Release();
            }
        }
        if (viewAddressResource) {
            viewAddressResource->Release();
        }
    }
    DrawBindings(const DrawBindings&) = delete;
    DrawBindings& operator=(const DrawBindings&) = delete;
};

template<class Plan>
const cache::TranslatedStagePlan* PrimaryStage(const Plan& plan, bool mesh) noexcept
{
    if constexpr (requires { plan.hasMs; plan.ms; }) {
        if (plan.hasMs) {
            return mesh ? &plan.ms : nullptr;
        }
    }
    return mesh ? nullptr : &plan.vs;
}

template<class Plan>
std::array<UINT, 2> StrideParams(const Plan& plan) noexcept
{
    if constexpr (requires { plan.strides.slotStridesParamIndex; plan.strides.slotTableStridesParamIndex; }) {
        return {plan.strides.slotStridesParamIndex, plan.strides.slotTableStridesParamIndex};
    }
    return {UINT_MAX, UINT_MAX};
}

template<class Plan>
UINT ViewAddressParam(const Plan& plan) noexcept
{
    if constexpr (requires { plan.strides.slotViewAddressesParamIndex; }) {
        return plan.strides.slotViewAddressesParamIndex;
    } else {
        return UINT_MAX;
    }
}

UINT HeapSize(ID3D12DescriptorHeap* heap, D3D12_DESCRIPTOR_HEAP_TYPE type) noexcept
{
    if (!heap) {
        return 0;
    }
    const auto desc = heap->GetDesc();
    return desc.Type == type && (desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
        ? desc.NumDescriptors : 0;
}

bool ValidRootVa(const ResolvedRootGpuVa& root, D3D12_ROOT_PARAMETER_TYPE type) noexcept
{
    if (!root.resource || !root.gpuVirtualAddress ||
        root.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        return false;
    }
    const UINT64 minBytes = type == D3D12_ROOT_PARAMETER_TYPE_CBV
        ? D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT : sizeof(UINT);
    const auto base = root.resource->GetGPUVirtualAddress();
    const auto delta = root.gpuVirtualAddress - base;
    if (!base || root.gpuVirtualAddress < base || delta > root.desc.Width ||
        root.remainingBytes < minBytes || root.remainingBytes > root.desc.Width - delta ||
        (root.gpuVirtualAddress % minBytes) != 0) {
        return false;
    }
    switch (type) {
    case D3D12_ROOT_PARAMETER_TYPE_CBV:
        return true;
    case D3D12_ROOT_PARAMETER_TYPE_SRV:
        return (root.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0;
    case D3D12_ROOT_PARAMETER_TYPE_UAV:
        return (root.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    default:
        return false;
    }
}

bool IsStrideSlot(uint8_t slot) noexcept
{
    return slot == kHeapStridesSlot || slot == kTableStridesSlot;
}

bool Prepare(const TranslatedDrawContext& ctx, bool mesh, DrawBindings& bindings,
             TranslatedDrawCounters& counters, const char** outReason) noexcept
{
    if (outReason) {
        *outReason = nullptr;
    }
    if (!ctx.cmdList || !ctx.desktopPso || !ctx.translatedRoot || !ctx.plan) {
        return Skip(counters.skipInvalidDraw, "translated-missing-draw-context", outReason);
    }
    D3D12_COMMAND_LIST_TYPE cmdListType = D3D12_COMMAND_LIST_TYPE_BUNDLE;
    if (ctx.stateCache && ctx.stateCache->desktopListTypeValid &&
        ctx.stateCache->cmdList == ctx.cmdList) {
        cmdListType = ctx.stateCache->cachedDesktopListType;
    } else {
        cmdListType = ctx.cmdList->GetType();
        if (ctx.stateCache && ctx.stateCache->cmdList == ctx.cmdList) {
            ctx.stateCache->cachedDesktopListType = cmdListType;
            ctx.stateCache->desktopListTypeValid = true;
        }
    }
    if (cmdListType != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return Skip(counters.skipInvalidDraw, "translated-missing-draw-context", outReason);
    }
    const auto& plan = *ctx.plan;
    const std::array<const cache::TranslatedStagePlan*, 2> plannedStages{
        PrimaryStage(plan, mesh), plan.hasPs ? &plan.ps : nullptr
    };
    const bool externalMesh = mesh && !ctx.meshStages.empty();
    const size_t stageCount = externalMesh ? ctx.meshStages.size() : (plan.hasPs ? 2u : 1u);
    if ((!externalMesh && !plannedStages[0]) || stageCount > std::size(bindings.stages)) {
        return Skip(counters.skipInvalidDraw, "translated-missing-stage-plan", outReason);
    }

    const auto cachedHeapSize = [&](ID3D12DescriptorHeap* heap,
                                    D3D12_DESCRIPTOR_HEAP_TYPE type) noexcept -> UINT {
        if (!heap) {
            return 0u;
        }
        if (ctx.stateCache) {
            if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                if (ctx.stateCache->cachedViewHeap == heap && ctx.stateCache->cachedViewHeapCount != 0u) {
                    return ctx.stateCache->cachedViewHeapCount;
                }
                const UINT count = HeapSize(heap, type);
                ctx.stateCache->cachedViewHeap = heap;
                ctx.stateCache->cachedViewHeapCount = count;
                return count;
            }
            if (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
                if (ctx.stateCache->cachedSamplerHeap == heap && ctx.stateCache->cachedSamplerHeapCount != 0u) {
                    return ctx.stateCache->cachedSamplerHeapCount;
                }
                const UINT count = HeapSize(heap, type);
                ctx.stateCache->cachedSamplerHeap = heap;
                ctx.stateCache->cachedSamplerHeapCount = count;
                return count;
            }
        }
        return HeapSize(heap, type);
    };
    const UINT viewCount = cachedHeapSize(ctx.viewHeap, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT samplerCount = cachedHeapSize(ctx.samplerHeap, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    const UINT effectiveSamplerCount = ctx.samplerHeap
        ? samplerCount
        : cachedHeapSize(ctx.fallbackSamplerHeap, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    const UINT effectiveRawLimit = (ctx.rawViewsBase != 0u)
        ? (plan.viewHeapLimit != 0u ? plan.viewHeapLimit : (ctx.rawViewsBase - 1u))
        : plan.viewHeapLimit;
    const bool needsViews=!plan.nativeLayout || !plan.nativeLayout->views.empty() ||
                          cache::UsesDirectResourceHeap(plan.featureMask);
    if (!ctx.heapContentsReady || (needsViews && !viewCount) ||
        (!plan.nativeLayout && !effectiveSamplerCount) ||
        (plan.viewHeapLimit && plan.viewHeapLimit >= viewCount) ||
        (ctx.rawViewsBase && (UINT64{ctx.rawViewsBase} + UINT64{effectiveRawLimit} >= viewCount ||
                             ctx.rawViewsBase <= effectiveRawLimit))) {
        return Skip(counters.skipHeapNotBound, "translated-incompatible-heaps", outReason);
    }

    if (const auto& layout=plan.nativeLayout) {
        // Desktop shaders compiled for the original root use its tables
        // directly. Never upload a synthetic user-data block into slot 0.
        if (plan.shaderFaultParam!=UINT_MAX &&
            (!ctx.shaderFaultVa || plan.shaderFaultParam>=kMaxRootParams))
            return Skip(counters.skipInvalidDraw,"native-shader-fault-binding",outReason);
        if (plan.samplerClassesParam!=UINT_MAX && (!plan.hasPs || !ctx.samplerClassesVa ||
            !samplerCount || !ctx.nativeSamplersReady || plan.shaderFaultParam==UINT_MAX ||
            plan.samplerClassesParam>=kMaxRootParams))
            return Skip(counters.skipInvalidDraw,"native-sampler-metadata",outReason);
        if (externalMesh || plan.rootDescriptors.size()>kMaxRootParams ||
            (!layout->samplers.empty() && (!ctx.nativeSamplersReady || !samplerCount)))
            return Skip(counters.skipInvalidDraw,"native-graphics-layout",outReason);
        UINT64 usedSlots=0;
        for (const auto& block:layout->constants) {
            UINT count=0,value=0;
            if (block.slot>=kMaxRootParams || (usedSlots & (UINT64{1}<<block.slot)) || !ctx.constants ||
                !ctx.constants->TryGetPadded(block.slot,bindings.originalWords[block.slot],count) ||
                count!=block.count)
                return Skip(counters.skipInvalidDraw,"native-graphics-constants",outReason);
            usedSlots|=UINT64{1}<<block.slot;
            for (UINT i=0;i<count;++i)
                if (!ctx.constants->TryGetWrittenDword(block.slot,i,value))
                    return Skip(counters.skipInvalidDraw,"native-graphics-constant-hole",outReason);
        }
        size_t srvCount=0;
        for (size_t i=0;i<plan.rootDescriptors.size();++i) {
            const auto& rd=plan.rootDescriptors[i];
            const auto slot=rd.titleSlot;
            if (slot>=kMaxRootParams || rd.desktopParamIndex!=slot || (usedSlots & (UINT64{1}<<slot)))
                return Skip(counters.skipInvalidDraw,"native-graphics-root-slot",outReason);
            usedSlots|=UINT64{1}<<slot;
            // Keep the release prefix valid even for interleaved tables
            // and root SRVs, including early rejection of a later slot.
            bindings.rootResources[i]=nullptr;
            if (!rd.boundedTable) {
                if (rd.paramType!=D3D12_ROOT_PARAMETER_TYPE_SRV || slot>=ctx.rootDescriptors.size() ||
                    !ctx.resolveRootVa)
                    return Skip(counters.skipInvalidDraw,"native-graphics-root-type",outReason);
                const auto& srvs=layout->rootSrvs;
                const auto srv=std::find_if(srvs.begin(),srvs.end(),
                    [slot](const auto& use){ return use.slot==slot; });
                // A root SRV has no length field. Dynamic loads must have
                // their own host constant, distinct from every guest slot.
                if (srv==srvs.end() || (!srv->variableAddress && !srv->bytes) || srv->bytes%sizeof(UINT))
                    return Skip(counters.skipInvalidDraw,"native-graphics-root-range",outReason);
                if (srv->variableAddress) {
                    const auto param=srv->boundParameter;
                    if (param>=kMaxRootParams || (usedSlots & (UINT64{1}<<param)))
                        return Skip(counters.skipInvalidDraw,"native-graphics-root-bound",outReason);
                    usedSlots|=UINT64{1}<<param;
                }
                const auto& staged=ctx.rootDescriptors[slot];
                // Keep the aggregate root-VA counter, but distinguish a missing
                // title binding from a failed projection or a bad native range.
                const auto reject = [&](const char* reason) noexcept {
                    return Skip(counters.skipUnbackedRootVa, reason, outReason);
                };
                // A null SRV write preserves its type but clears bound. An
                // untouched slot has the default descriptor type instead.
                if (staged.type==rd.paramType && !staged.titleVa)
                    return reject("native-graphics-root-srv-null");
                if (!staged.bound) return reject("native-graphics-unbound-srv");
                if (staged.type!=rd.paramType) return reject("native-graphics-root-srv-type");
                ResolvedRootGpuVa root{};
                if (!ctx.resolveRootVa(ctx.rootVaContext,staged.titleVa,rd.paramType,&*srv,root))
                    return reject("native-graphics-root-srv-resolve");
                if (!ValidRootVa(root,rd.paramType)) return reject("native-graphics-root-srv-backing");
                if (root.remainingBytes<srv->bytes) return reject("native-graphics-root-srv-short");
                if (root.gpuVirtualAddress%D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT)
                    return reject("native-graphics-root-srv-alignment");
                if (root.remainingBytes>UINT_MAX || root.remainingBytes%sizeof(UINT))
                    return reject("native-graphics-root-srv-size");
                if (root.gpuVirtualAddress>UINT64_MAX-root.remainingBytes)
                    return reject("native-graphics-root-srv-overflow");
                bindings.rootVas[i]=root.gpuVirtualAddress;
                // The layout order is independent of the PSO descriptor list.
                bindings.rootBytes[slot]=root.remainingBytes;
                bindings.rootResources[i]=root.resource.Detach();
                bindings.rootCount=i+1;
                ++srvCount;
                continue;
            }
            ResolvedGraphicsTable resolved{};
            if (rd.paramType!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
                slot>=ctx.tables.size() || !ctx.tables[slot].bound ||
                !ctx.resolveTableEx || !ctx.resolveTableEx(ctx.tableContext,
                    {slot,ctx.tables[slot].titleHandle},resolved) ||
                resolved.isSampler || resolved.heap!=ctx.viewHeap || !resolved.gpu.ptr ||
                !resolved.resolvedSpan || UINT64{resolved.heapIndex}+resolved.resolvedSpan>viewCount)
                return Skip(counters.skipUnboundTable,"native-graphics-table",outReason);
            bindings.rootTables[i]=resolved.gpu;
        }
        if (srvCount!=layout->rootSrvs.size())
            return Skip(counters.skipInvalidDraw,"native-graphics-root-count",outReason);
        // Use the live heap metadata retained by the common graphics
        // preparation path. Never bind a synthetic table for an absent heap.
        if (cache::UsesDirectResourceHeap(plan.featureMask)) {
            const UINT param=plan.strides.slotStridesParamIndex;
            if (param>=kMaxRootParams || (usedSlots & (UINT64{1}<<param)))
                return Skip(counters.skipUnbackedRootVa,"native-graphics-strides-slot",outReason);
            if (!ctx.strideBufferVa || ctx.strideBufferVa%sizeof(UINT))
                return Skip(counters.skipUnbackedRootVa,"native-graphics-strides-address",outReason);
            if (ctx.strideBufferBytes<kStrideBytes)
                return Skip(counters.skipUnbackedRootVa,"native-graphics-strides-short",outReason);
            if (cache::NeedsBindlessHeapUmaRefresh(plan.featureMask) && ctx.refreshBindlessHeapBuffers)
                ctx.refreshBindlessHeapBuffers(ctx.bindlessHeapContext,ctx.viewHeap);
            bindings.strideParams[0]=param;
            bindings.strideVa=ctx.strideBufferVa;
        }
        return true;
    }
    uint32_t features = plan.featureMask;
    UINT64 usedParams = 0;
    UINT rootCost = 0;
    const auto markParameter = [&](UINT index, UINT cost) {
        if (index >= kMaxRootParams || cost > kMaxRootParams - rootCost ||
            (usedParams & (UINT64{1} << index))) {
            return false;
        }
        usedParams |= UINT64{1} << index;
        rootCost += cost;
        return true;
    };
    struct ResolvedRivTableOverride {
        uint8_t tableSlot = 0u;
        uint32_t heapIndex = 0u;
    };
    std::array<ResolvedRivTableOverride, kMaxRootIndexedTableSlots> rivTableOverrides;
    size_t rivTableOverrideCount = 0u;

    struct HalfViewTableGroup {
        uint8_t tableSlot = 0u;
        uint32_t requiredSpan = 0u;
        uint32_t slotCount = 0u;
        std::array<uint32_t, kMaxHalfViewSlotsPerTable> relSlots{};
    };
    constexpr size_t kMaxHalfViewTableGroups = 16u;
    using HalfViewGroupArray = std::array<HalfViewTableGroup, kMaxHalfViewTableGroups>;
    // Lazy per-thread heap scratch: 8 bytes in .tls$, allocated only when a
    // draw actually uses half-views (zero alloc/stack cost on normal draws).
    thread_local std::unique_ptr<HalfViewGroupArray> tlHalfViewGroupsPtr;
    HalfViewTableGroup* halfViewGroups = nullptr;
    size_t halfViewGroupCount = 0u;
    const auto findHalfViewGroup = [&](uint8_t slot) noexcept -> const HalfViewTableGroup* {
        for (size_t i = 0u; i < halfViewGroupCount; ++i) {
            if (halfViewGroups[i].tableSlot == slot) {
                return &halfViewGroups[i];
            }
        }
        return nullptr;
    };

    const char* tableError = nullptr;
    // Both graphics stages consume the same validated table snapshot for this draw.
    // This cache never survives Prepare(), so later draws still resolve fresh state.
    std::array<uint32_t, 256u> resolvedIndices;
    std::array<uint64_t, 4u> resolvedSlots{};
    std::array<uint64_t, 4u> samplerSlots{};
    const auto resolveTable = [&](uint8_t slot, uint32_t& index, bool& sampler) noexcept {
        const size_t word = slot / 64u;
        const uint64_t bit = uint64_t{1} << (slot % 64u);
        if (resolvedSlots[word] & bit) {
            index = resolvedIndices[slot];
            sampler = (samplerSlots[word] & bit) != 0u;
            return true;
        }
        for (size_t i = 0u; i < rivTableOverrideCount; ++i) {
            if (rivTableOverrides[i].tableSlot == slot) {
                sampler = false;
                index = rivTableOverrides[i].heapIndex;
                return true;
            }
        }
        if (slot >= ctx.tables.size() || !ctx.tables[slot].bound) {
            return false;
        }
        const HalfViewTableGroup* const hvGroup = findHalfViewGroup(slot);
        ResolvedGraphicsTable table{};
        if (hvGroup != nullptr) {
            if (!ctx.resolveTableEx) {
                tableError = "translated-half-views-resolver-missing";
                return false;
            }
            GraphicsTableResolveRequest req{};
            req.tableSlot = slot;
            req.titleHandle = ctx.tables[slot].titleHandle;
            req.halfViewRelSlots = std::span<const uint32_t>(hvGroup->relSlots.data(), hvGroup->slotCount);
            req.halfViewRequiredSpan = hvGroup->requiredSpan;
            if (!ctx.resolveTableEx(ctx.tableContext, req, table)) {
                return false;
            }
        } else if (ctx.resolveTableEx) {
            GraphicsTableResolveRequest req{};
            req.tableSlot = slot;
            req.titleHandle = ctx.tables[slot].titleHandle;
            if (!ctx.resolveTableEx(ctx.tableContext, req, table)) {
                return false;
            }
        } else if (!ctx.resolveTable ||
                   !ctx.resolveTable(ctx.tableContext, ctx.tables[slot].titleHandle, table)) {
            return false;
        }
        if (hvGroup != nullptr && table.isSampler) {
            tableError = "translated-half-views-sampler-table";
            return false;
        }
        const auto expected = table.isSampler ? ctx.samplerHeap : ctx.viewHeap;
        if (!table.heap || !expected || table.heap != expected) {
            tableError = "translated-table-heap-not-bound";
            return false;
        }
        if (table.heapIndex >= (table.isSampler ? samplerCount : viewCount) ||
            (!table.isSampler && plan.viewHeapLimit && table.heapIndex >= plan.viewHeapLimit)) {
            tableError = "translated-table-heap-index-oob";
            return false;
        }
        if (table.isSampler && samplerCount < D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE) {
            tableError = "translated-sampler-heap-too-small";
            return false;
        }
        if (hvGroup != nullptr) {
            if (table.resolvedSpan != 0u && table.resolvedSpan < hvGroup->requiredSpan) {
                tableError = "translated-half-views-span-truncated";
                return false;
            }
            const UINT64 hvEnd = UINT64{table.heapIndex} + UINT64{hvGroup->requiredSpan};
            if (hvEnd > UINT64{viewCount} ||
                (plan.viewHeapLimit && hvEnd > UINT64{plan.viewHeapLimit})) {
                tableError = "translated-half-views-slot-oob";
                return false;
            }
        }
        sampler = table.isSampler;
        index = table.heapIndex;
        resolvedIndices[slot] = index;
        resolvedSlots[word] |= bit;
        if (sampler) samplerSlots[word] |= bit;
        return true;
    };
    struct GfxSpecialUdHelper {
        const TranslatedDrawContext* ctx = nullptr;

        static bool ResolveViewAddress(
            void* raw, uint8_t tableSlot, uint32_t dwordIndex, uint64_t& outTitleVa) noexcept
        {
            outTitleVa = 0ull;
            const auto* h = static_cast<const GfxSpecialUdHelper*>(raw);
            if (!h || !h->ctx || !h->ctx->resolveTableViewTitleVa) {
                return false;
            }
            return h->ctx->resolveTableViewTitleVa(
                h->ctx->tableViewVaContext, tableSlot, dwordIndex, outTitleVa);
        }

        static bool ResolveRootAddress(
            void* raw, uint8_t rootSlot, uint64_t& outTitleVa) noexcept
        {
            outTitleVa = 0ull;
            const auto* h = static_cast<const GfxSpecialUdHelper*>(raw);
            if (!h || !h->ctx || rootSlot >= h->ctx->rootDescriptors.size()) {
                return false;
            }
            const auto& staged = h->ctx->rootDescriptors[rootSlot];
            // Required root address: a bound slot with a zero VA is unbacked,
            // matching the direct root path below, not a resolved null root.
            if (!staged.bound || staged.titleVa == 0ull) {
                return false;
            }
            outTitleVa = staged.titleVa;
            return true;
        }
    };
    GfxSpecialUdHelper specialHelper{&ctx};
    cache::SpecialUserDataContext specialCtx{};
    specialCtx.context = &specialHelper;
    specialCtx.resolveViewAddress = &GfxSpecialUdHelper::ResolveViewAddress;
    specialCtx.resolveRootAddress = &GfxSpecialUdHelper::ResolveRootAddress;
    specialCtx.dispatchThreadsX = 0u;
    specialCtx.bvhEmpty = ctx.bvhEmpty;
    specialCtx.memoryHeapBaseSlot = 0u;
    specialCtx.hasMemoryHeapBase = false;

    const auto getConstDword = [&](uint8_t slot, uint32_t dword, uint32_t& out) noexcept -> bool {
        if (dword >= scarlett_compute::StagedRootConstants::kMaxDwordsPerParam) {
            return false;
        }
        const UINT32* words = nullptr;
        UINT count = 0;
        if (!ctx.constants || !ctx.constants->TryGetPadded(slot, words, count)) {
            if (ctx.allowZeroDefaultConstants) {
                out = 0u;
                return true;
            }
            return false;
        }
        out = dword < count ? words[dword] : 0u;
        return true;
    };
    // Root-indexed view selection must not invent a zero constant: if the
    // title never staged the addressed dword, the constant is unbound and
    // the collector rejects the draw instead of indexing the base view.
    const auto getConstDwordStrict = [&](uint8_t slot, uint32_t dword, uint32_t& out) noexcept -> bool {
        return ctx.constants && ctx.constants->TryGetWrittenDword(slot, dword, out);
    };

    bool anyStageUsesMemoryBase = false;
    bool anyStageHasRootIndexedViews = false;
    bool anyStageHasHalfViews = false;
    for (size_t i = 0; i < stageCount; ++i) {
        const auto& stage = externalMesh ? ctx.meshStages[i] : *plannedStages[i];
        features = (i == 0u)
            ? stage.featureMask
            : cache::MergeStageFeatureMasks(features, stage.featureMask);
        if (stage.UsesSpecialUserData(cache::kUserMemoryBase)) {
            anyStageUsesMemoryBase = true;
        }
        if (stage.HasRootIndexedViews()) {
            anyStageHasRootIndexedViews = true;
        }
        if ((stage.featureMask & cache::kFeatHalfViews) != 0u && !stage.HasHalfViews()) {
            return Skip(counters.skipInvalidDraw, "translated-half-views-missing-metadata", outReason);
        }
        if (stage.HasHalfViews()) {
            anyStageHasHalfViews = true;
        }
    }

    const bool needsHalfViews =
        ((features & cache::kFeatHalfViews) != 0u) || anyStageHasHalfViews;
    if (needsHalfViews) {
        if (!anyStageHasHalfViews) {
            return Skip(counters.skipInvalidDraw, "translated-half-views-missing-metadata", outReason);
        }
        if (!tlHalfViewGroupsPtr) {
            tlHalfViewGroupsPtr.reset(new (std::nothrow) HalfViewGroupArray{});
            if (!tlHalfViewGroupsPtr) {
                return Skip(counters.skipInvalidDraw, "translated-half-views-oom", outReason);
            }
        }
        halfViewGroups = tlHalfViewGroupsPtr->data();
        const auto isRootDescriptorSlot = [&](uint8_t slot) noexcept -> bool {
            for (const auto& rd : plan.rootDescriptors) {
                if (rd.titleSlot == slot) {
                    return true;
                }
            }
            return false;
        };
        const auto stageUsesTableSlot = [](const cache::TranslatedStagePlan& stage, uint8_t slot) noexcept -> bool {
            for (const auto& u : stage.userData) {
                if (u.rootKind == cache::kRootKindTable && u.slot == slot) {
                    return true;
                }
            }
            return false;
        };
        for (size_t s = 0u; s < stageCount; ++s) {
            const auto& stage = externalMesh ? ctx.meshStages[s] : *plannedStages[s];
            for (const auto& place : stage.halfViews) {
                if (!place.IsDescriptorSlotAligned()) {
                    return Skip(counters.skipInvalidDraw, "translated-half-views-unaligned-place", outReason);
                }
                if (place.rootSlot >= cache::kMinSyntheticRootSlot ||
                    place.rootSlot >= ctx.tables.size() ||
                    isRootDescriptorSlot(place.rootSlot) ||
                    !stageUsesTableSlot(stage, place.rootSlot)) {
                    return Skip(counters.skipInvalidDraw, "translated-half-views-unsupported-slot", outReason);
                }
                const uint32_t relIdx = place.DescriptorIndex();
                if (relIdx == UINT32_MAX ||
                    UINT64{relIdx} >= UINT64{viewCount} ||
                    (plan.viewHeapLimit && UINT64{relIdx} >= UINT64{plan.viewHeapLimit})) {
                    return Skip(counters.skipHeapNotBound, "translated-half-views-slot-oob", outReason);
                }
                if (!ctx.tables[place.rootSlot].bound || ctx.tables[place.rootSlot].titleHandle == 0ull) {
                    return Skip(counters.skipUnboundTable, "translated-half-views-table-unbound", outReason);
                }
                HalfViewTableGroup* group = nullptr;
                for (size_t g = 0u; g < halfViewGroupCount; ++g) {
                    if (halfViewGroups[g].tableSlot == place.rootSlot) {
                        group = &halfViewGroups[g];
                        break;
                    }
                }
                if (!group) {
                    if (halfViewGroupCount >= kMaxHalfViewTableGroups) {
                        return Skip(counters.skipInvalidDraw, "translated-half-views-too-many-tables", outReason);
                    }
                    group = &halfViewGroups[halfViewGroupCount++];
                    *group = {};
                    group->tableSlot = place.rootSlot;
                }
                bool duplicate = false;
                for (uint32_t k = 0u; k < group->slotCount; ++k) {
                    if (group->relSlots[k] == relIdx) {
                        duplicate = true;
                        break;
                    }
                }
                if (!duplicate) {
                    if (group->slotCount >= kMaxHalfViewSlotsPerTable) {
                        return Skip(counters.skipInvalidDraw, "translated-half-views-slot-overflow", outReason);
                    }
                    group->relSlots[group->slotCount++] = relIdx;
                }
                group->requiredSpan = (std::max)(group->requiredSpan, relIdx + 1u);
            }
        }
        for (size_t g = 0u; g < halfViewGroupCount; ++g) {
            auto& grp = halfViewGroups[g];
            if (grp.slotCount > 1u) {
                std::sort(grp.relSlots.data(), grp.relSlots.data() + grp.slotCount);
            }
        }
    }

    const bool needsMemory =
        ((features & cache::kFeatSlotMemory) != 0u) ||
        plan.memory.Required() ||
        anyStageUsesMemoryBase;
    if (needsMemory) {
        if (!plan.memory.IsContractComplete() || !plan.memory.HasDirectory()) {
            return Skip(counters.skipInvalidDraw, "translated-invalid-memory-plan", outReason);
        }
        if (!markParameter(plan.memory.slotMemoryParamIndex, 2u)) {
            return Skip(counters.skipInvalidDraw, "translated-invalid-memory-param", outReason);
        }
        if (plan.memory.HasFaults() && !markParameter(plan.memory.slotFaultsParamIndex, 2u)) {
            return Skip(counters.skipInvalidDraw, "translated-invalid-memory-faults-param", outReason);
        }
        if (!ctx.pageDirectory.Satisfies(plan.memory, viewCount)) {
            return Skip(counters.skipUnbackedRootVa, "translated-unavailable-page-directory", outReason);
        }
        bindings.memoryParam = plan.memory.slotMemoryParamIndex;
        bindings.faultsParam = plan.memory.slotFaultsParamIndex;
        bindings.pageDirectoryVa = ctx.pageDirectory.pageDirectoryVa;
        bindings.faultBufferVa = ctx.pageDirectory.faultBufferVa;
        specialCtx.memoryHeapBaseSlot = ctx.pageDirectory.memoryHeapBaseSlot;
        specialCtx.hasMemoryHeapBase = true;
    }

    const bool needsRootIndexedViews =
        ((features & cache::kFeatRootIndexedViews) != 0u) || anyStageHasRootIndexedViews;
    if (needsRootIndexedViews) {
        if (!anyStageHasRootIndexedViews) {
            return Skip(counters.skipInvalidDraw, "translated-root-indexed-views-missing-metadata", outReason);
        }
        if (!ctx.resolveRootIndexedTable) {
            return Skip(counters.skipUnboundTable, "translated-root-indexed-views-unprepared", outReason);
        }
        std::array<const cache::TranslatedStagePlan*, 2> activeStagePtrs{};
        for (size_t i = 0u; i < stageCount; ++i) {
            activeStagePtrs[i] = externalMesh ? &ctx.meshStages[i] : plannedStages[i];
        }
        const auto getTableHandle = [&](uint8_t slot, UINT64& outHandle) noexcept -> bool {
            if (slot >= ctx.tables.size() || !ctx.tables[slot].bound || ctx.tables[slot].titleHandle == 0ull) {
                return false;
            }
            outHandle = ctx.tables[slot].titleHandle;
            return true;
        };
        RootIndexedViewPlan rivPlan{};
        const char* rivCollectErr = nullptr;
        const auto collectStatus = CollectRootIndexedViewPlan(
            activeStagePtrs.data(), stageCount, getConstDwordStrict, getTableHandle, rivPlan, &rivCollectErr);
        if (collectStatus != RootIndexedCollectStatus::Ok) {
            auto& counter = (collectStatus == RootIndexedCollectStatus::ConstantUnbound ||
                             collectStatus == RootIndexedCollectStatus::TableUnbound)
                ? counters.skipUnboundTable
                : counters.skipInvalidDraw;
            return Skip(counter, rivCollectErr ? rivCollectErr : "translated-root-indexed-views-invalid", outReason);
        }

        for (size_t g = 0u; g < rivPlan.groupCount; ++g) {
            const auto req = rivPlan.MakeRequest(g);
            ResolvedRootIndexedTable resolved{};
            if (!ctx.resolveRootIndexedTable(ctx.rootIndexedTableContext, req, resolved)) {
                return Skip(counters.skipUnboundTable, "translated-root-indexed-table-resolve-failed", outReason);
            }
            const char* validateErr = nullptr;
            bool isHeapError = false;
            if (!ValidateResolvedRootIndexedTable(
                    req, resolved, ctx.viewHeap, viewCount, plan.viewHeapLimit,
                    &validateErr, &isHeapError)) {
                auto& counter = isHeapError ? counters.skipHeapNotBound : counters.skipUnboundTable;
                return Skip(counter, validateErr ? validateErr : "translated-root-indexed-view-invalid", outReason);
            }
            if (const HalfViewTableGroup* const hvGroup = findHalfViewGroup(req.tableSlot)) {
                if (resolved.resolvedSpan < hvGroup->requiredSpan) {
                    return Skip(counters.skipUnboundTable, "translated-half-views-span-truncated", outReason);
                }
                const UINT64 hvEnd = UINT64{resolved.heapIndex} + UINT64{hvGroup->requiredSpan};
                if (hvEnd > UINT64{viewCount} ||
                    (plan.viewHeapLimit && hvEnd > UINT64{plan.viewHeapLimit})) {
                    return Skip(counters.skipHeapNotBound, "translated-half-views-slot-oob", outReason);
                }
            }
            rivTableOverrides[rivTableOverrideCount++] =
                ResolvedRivTableOverride{req.tableSlot, resolved.heapIndex};
        }
    }

    if (needsHalfViews && !ctx.resolveTableEx) {
        for (size_t g = 0u; g < halfViewGroupCount; ++g) {
            bool handledByRiv = false;
            for (size_t r = 0u; r < rivTableOverrideCount; ++r) {
                if (rivTableOverrides[r].tableSlot == halfViewGroups[g].tableSlot) {
                    handledByRiv = true;
                    break;
                }
            }
            if (!handledByRiv) {
                return Skip(counters.skipInvalidDraw, "translated-half-views-resolver-missing", outReason);
            }
        }
    }

    for (size_t i = 0; i < stageCount; ++i) {
        const auto& stage = externalMesh ? ctx.meshStages[i] : *plannedStages[i];
        const auto expected = i == 0 ? (mesh ? cache::Stage::Mesh : cache::Stage::Vertex)
                                    : cache::Stage::Pixel;
        const UINT cost = (std::max)(stage.userDataDwords, 1u);
        if (stage.stage != expected ||
            !markParameter(stage.desktopUserDataParamIndex, cost)) {
            return Skip(counters.skipInvalidDraw, "translated-unsupported-stage-plan", outReason);
        }
        auto& data = bindings.stages[i];
        data.param = stage.desktopUserDataParamIndex;
        tableError = nullptr;
        const char* reason = "translated-userdata-failed";
        const bool packed = cache::FillTranslatedUserDataDwords(stage,
            getConstDword,
            resolveTable, data.data, data.count, nullptr, &reason, &specialCtx);
        if (!packed) {
            return tableError ? Skip(counters.skipHeapNotBound, tableError, outReason)
                : Skip(counters.skipUnboundTable, reason, outReason);
        }
    }
    bindings.stageCount = stageCount;
    if (cache::UsesDirectSamplerHeap(features) &&
        effectiveSamplerCount < D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE) {
        return Skip(counters.skipHeapNotBound, "translated-sampler-heap-too-small", outReason);
    }

    if (plan.rootDescriptors.size() > kMaxRootParams) {
        return Skip(counters.skipInvalidDraw, "translated-too-many-root-views", outReason);
    }
    bindings.strideParams = StrideParams(plan);
    for (const auto param : bindings.strideParams) {
        if (param != UINT_MAX && !markParameter(param, 2)) {
            return Skip(counters.skipInvalidDraw, "translated-invalid-stride-param", outReason);
        }
    }
    bindings.viewAddressParam = ViewAddressParam(plan);
    if (bindings.viewAddressParam != UINT_MAX && !markParameter(bindings.viewAddressParam, 2)) {
        return Skip(counters.skipInvalidDraw, "translated-invalid-view-address-param", outReason);
    }
    for (size_t i = 0; i < plan.rootDescriptors.size(); ++i) {
        const auto& rd = plan.rootDescriptors[i];
        if (!markParameter(rd.desktopParamIndex, rd.boundedTable ? 1u : 2u)) {
            return Skip(counters.skipInvalidDraw, "translated-invalid-root-param", outReason);
        }
        if (IsStrideSlot(rd.titleSlot) && rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            auto& param = bindings.strideParams[rd.titleSlot == kHeapStridesSlot ? 0 : 1];
            if (param != UINT_MAX) {
                return Skip(counters.skipInvalidDraw, "translated-duplicate-stride-param", outReason);
            }
            param = rd.desktopParamIndex;
            bindings.rootResources[i] = nullptr;
            bindings.rootVas[i] = 0;
            bindings.rootBytes[i] = 0;
            bindings.rootTables[i] = {};
            bindings.rootCount = i + 1;
            continue;
        }
        if (rd.titleSlot == kViewAddressesSlot && rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            if (bindings.viewAddressParam != UINT_MAX) {
                return Skip(counters.skipInvalidDraw, "translated-duplicate-view-address-param", outReason);
            }
            bindings.viewAddressParam = rd.desktopParamIndex;
            bindings.rootResources[i] = nullptr;
            bindings.rootVas[i] = 0;
            bindings.rootBytes[i] = 0;
            bindings.rootTables[i] = {};
            bindings.rootCount = i + 1;
            continue;
        }
        if (cache::IsHwRtTriangleInstanceSlot(rd.titleSlot) && rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            bindings.rootResources[i] = nullptr;
            bindings.rootVas[i] = 0ull;
            bindings.rootBytes[i] = 0ull;
            bindings.rootTables[i] = {};
            bindings.rootCount = i + 1;
            continue;
        }
        if (cache::IsHwRtTlasRootSlot(rd.titleSlot) && rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            const cache::HwRtTlasBinding* tb = nullptr;
            std::array<uint32_t, 2> triangleUserIndex{UINT_MAX, UINT_MAX};
            bool needsTriangles = false;
            for (size_t s = 0u; s < stageCount; ++s) {
                const auto& st = externalMesh ? ctx.meshStages[s] : *plannedStages[s];
                if (const auto* candidate = st.FindTlasBinding(rd.titleSlot)) {
                    if (tb && (tb->tableSlot != candidate->tableSlot ||
                               tb->tableDword != candidate->tableDword)) {
                        return Skip(counters.skipInvalidDraw, "translated-tlas-stage-conflict", outReason);
                    }
                    tb = candidate;
                    triangleUserIndex[s] = candidate->triangleGeometryUserIndex;
                    needsTriangles |= triangleUserIndex[s] != UINT_MAX;
                }
            }
            if (!tb) {
                return Skip(counters.skipInvalidDraw, "translated-missing-tlas-binding", outReason);
            }
            if (!ctx.resolveTlas) {
                return Skip(counters.skipUnbackedRootVa, "translated-tlas-resolver-missing", outReason);
            }
            hwrt::NativeTlasBinding native{};
            if (!ctx.resolveTlas(ctx.tlasContext, tb->tableSlot, tb->tableDword,
                    ctx.viewHeap, needsTriangles, native) || native.gpuVa == 0ull) {
                return Skip(counters.skipUnbackedRootVa, "translated-tlas-unavailable", outReason);
            }
            if (needsTriangles) {
                const auto instanceSlot = rd.titleSlot - cache::kHwRtTriangleRegisterDelta;
                const auto begin = plan.rootDescriptors.begin();
                const auto prefixEnd = begin + i; // Synthesized roots are sorted by register.
                const auto instance = std::find_if(begin, prefixEnd, [instanceSlot](const auto& entry) {
                    return entry.titleSlot == instanceSlot && entry.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV;
                });
                if (instance == prefixEnd || native.triangleInstancesGpuVa == 0ull) {
                    return Skip(counters.skipInvalidDraw, "translated-missing-tlas-triangle-view", outReason);
                }
                bindings.rootVas[static_cast<size_t>(instance - begin)] = native.triangleInstancesGpuVa;
                for (size_t s = 0u; s < stageCount; ++s) {
                    const uint32_t index = triangleUserIndex[s];
                    if (index == UINT_MAX) continue;
                    if (index >= bindings.stages[s].count) {
                        return Skip(counters.skipInvalidDraw, "translated-tlas-triangle-index-oob", outReason);
                    }
                    bindings.stages[s].data[index] = native.geometryHeapBase;
                }
            }
            bindings.rootResources[i] = nullptr;
            bindings.rootVas[i] = native.gpuVa;
            bindings.rootBytes[i] = 0ull;
            bindings.rootTables[i] = {};
            bindings.rootCount = i + 1;
            continue;
        }
        if (rd.titleSlot >= cache::kMinSyntheticRootSlot ||
            rd.titleSlot >= ctx.rootDescriptors.size() || !ctx.resolveRootVa) {
            return Skip(counters.skipUnbackedRootVa, "translated-unbound-root-desc", outReason);
        }
        const auto& staged = ctx.rootDescriptors[rd.titleSlot];
        ResolvedRootGpuVa resolved{};
        const auto tryBindNullBoundedRoot = [&]() noexcept -> bool {
            if (!rd.boundedTable || !ctx.makeBoundedRootViewEx) {
                return false;
            }
            for (size_t s = 0u; s < stageCount; ++s) {
                const auto& st = externalMesh ? ctx.meshStages[s] : *plannedStages[s];
                for (const auto& u : st.userData) {
                    if (u.rootKind == cache::kRootKindOther &&
                        u.otherCode == cache::kUserViewBias &&
                        u.slot == rd.titleSlot) {
                        bindings.stages[s].data[u.index] = 0u;
                    }
                }
            }
            bindings.rootTables[i] = {};
            ResolvedRootGpuVa nullRoot{};
            if (!ctx.makeBoundedRootViewEx(ctx.rootVaContext, ctx.viewHeap, rd.paramType,
                                           nullRoot, false, bindings.rootTables[i]) ||
                !bindings.rootTables[i].ptr) {
                return false;
            }
            bindings.rootResources[i] = nullptr;
            bindings.rootVas[i] = 0ull;
            bindings.rootBytes[i] = 0ull;
            bindings.rootCount = i + 1;
            return true;
        };
        if (!staged.bound || staged.type != rd.paramType) {
            if (tryBindNullBoundedRoot()) {
                continue;
            }
            return Skip(counters.skipUnbackedRootVa, "translated-unbound-root-desc", outReason);
        }
        if (!staged.titleVa || !ctx.resolveRootVa(ctx.rootVaContext, staged.titleVa, rd.paramType, nullptr, resolved) ||
            !ValidRootVa(resolved, rd.paramType)) {
            if (!staged.titleVa && tryBindNullBoundedRoot()) {
                continue;
            }
            return Skip(counters.skipUnbackedRootVa, "translated-unbacked-root-va", outReason);
        }
        for (size_t j = 0; j < i; ++j) {
            if (bindings.rootResources[j] == resolved.resource.Get() &&
                (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV) !=
                (plan.rootDescriptors[j].paramType == D3D12_ROOT_PARAMETER_TYPE_UAV)) {
                const D3D12_GPU_VIRTUAL_ADDRESS aStart = bindings.rootVas[j];
                const UINT64 aSize = bindings.rootBytes[j];
                const D3D12_GPU_VIRTUAL_ADDRESS bStart = resolved.gpuVirtualAddress;
                const UINT64 bSize = resolved.remainingBytes;
                bool overlaps = true;
                if (aStart != 0ull && bStart != 0ull && aSize > 0ull && bSize > 0ull) {
                    const UINT64 aEnd = (aStart <= UINT64_MAX - aSize) ? (aStart + aSize) : UINT64_MAX;
                    const UINT64 bEnd = (bStart <= UINT64_MAX - bSize) ? (bStart + bSize) : UINT64_MAX;
                    overlaps = (aStart < bEnd) && (bStart < aEnd);
                }
                if (overlaps) {
                    return Skip(counters.skipUnbackedRootVa, "translated-root-view-alias", outReason);
                }
            }
        }
        bindings.rootTables[i] = {};
        if (rd.boundedTable) {
            bool stageUsesViewBiasForSlot = false;
            // Fill the bias from the same native view we bind. Resolving during
            // user-data packing would do a second, potentially different UMA resolve.
            constexpr UINT64 alignment = D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT;
            const auto biasBytes = static_cast<uint32_t>(
                (resolved.gpuVirtualAddress - resolved.resource->GetGPUVirtualAddress()) % alignment);
            for (size_t s = 0u; s < stageCount; ++s) {
                const auto& st = externalMesh ? ctx.meshStages[s] : *plannedStages[s];
                for (const auto& u : st.userData) {
                    if (u.rootKind == cache::kRootKindOther &&
                        u.otherCode == cache::kUserViewBias &&
                        u.slot == rd.titleSlot) {
                        stageUsesViewBiasForSlot = true;
                        bindings.stages[s].data[u.index] = biasBytes;
                    }
                }
            }
            const bool boundedOk = ctx.makeBoundedRootViewEx &&
                ctx.makeBoundedRootViewEx(ctx.rootVaContext, ctx.viewHeap, rd.paramType,
                                          resolved, stageUsesViewBiasForSlot, bindings.rootTables[i]);
            if (!boundedOk || !bindings.rootTables[i].ptr) {
                return Skip(counters.skipUnbackedRootVa, "translated-bounded-root-view-unavailable", outReason);
            }
        }
        bindings.rootResources[i] = resolved.resource.Detach();
        bindings.rootVas[i] = resolved.gpuVirtualAddress;
        bindings.rootBytes[i] = resolved.remainingBytes;
        bindings.rootCount = i + 1;
    }
    const bool needsHeapStrides = bindings.strideParams[0] != UINT_MAX;
    const bool needsTableStrides = bindings.strideParams[1] != UINT_MAX;
    const bool needsViewAddresses = bindings.viewAddressParam != UINT_MAX;
    if (((features & cache::kFeatSlotStrides) && !needsHeapStrides) ||
        ((features & cache::kFeatSlotTableStrides) && !needsTableStrides)) {
        return Skip(counters.skipInvalidDraw, "translated-missing-stride-param", outReason);
    }
    if ((features & cache::kFeatSlotViewAddresses) && !needsViewAddresses) {
        return Skip(counters.skipInvalidDraw, "translated-missing-view-address-param", outReason);
    }
    const bool needsBindlessUma = cache::HasPreciseDirectHeapClass(features)
        ? cache::NeedsBindlessHeapUmaRefresh(features)
        : ((features & cache::kFeatSlotStrides) != 0u || needsHeapStrides);
    if (needsBindlessUma &&
        ctx.refreshBindlessHeapBuffers && ctx.viewHeap) {
        ctx.refreshBindlessHeapBuffers(ctx.bindlessHeapContext, ctx.viewHeap);
    }
    if (std::bit_width(usedParams) != static_cast<UINT64>(std::popcount(usedParams))) {
        return Skip(counters.skipInvalidDraw, "translated-incomplete-root-plan", outReason);
    }
    if (needsHeapStrides || needsTableStrides) {
        if ((ctx.strideBufferVa % sizeof(UINT)) == 0 && ctx.strideBufferBytes >= kStrideBytes) {
            bindings.strideVa = ctx.strideBufferVa;
        }
        if (!bindings.strideVa) {
            return Skip(counters.skipUnbackedRootVa, "translated-unavailable-stride-table", outReason);
        }
    }
    if (needsViewAddresses) {
        ComPtr<ID3D12Resource> viewAddrBuf =
            ScarlettDescriptorBridge::AcquireLiveViewAddressBufferByNativeHeap(ctx.viewHeap);
        const D3D12_GPU_VIRTUAL_ADDRESS viewAddrVa =
            viewAddrBuf ? viewAddrBuf->GetGPUVirtualAddress() : 0ull;
        if (!viewAddrBuf || !viewAddrVa || (viewAddrVa % sizeof(UINT64)) != 0ull ||
            viewAddrBuf->GetDesc().Width < kViewAddressBytes) {
            return Skip(counters.skipUnbackedRootVa, "translated-unavailable-view-address-table", outReason);
        }
        bindings.viewAddressVa = viewAddrVa;
        bindings.viewAddressResource = viewAddrBuf.Detach();
    }
    return true;
}

void Bind(const TranslatedDrawContext& ctx, const DrawBindings& bindings) noexcept
{
    constexpr uint8_t kRootKindCbv = 1u;
    constexpr uint8_t kRootKindSrv = 2u;
    constexpr uint8_t kRootKindUav = 3u;
    constexpr uint8_t kRootKindTable = 4u;

    auto* list = ctx.cmdList;
    auto* cache = ctx.stateCache;
    if (cache && cache->cmdList != list) {
        cache->InvalidateAll();
        cache->cmdList = list;
    }

    ID3D12DescriptorHeap* const samplerHeap = ctx.samplerHeap ? ctx.samplerHeap : ctx.fallbackSamplerHeap;
    ID3D12DescriptorHeap* const heaps[]{ctx.viewHeap, samplerHeap};
    const bool needHeaps = !cache || !cache->heapsValid ||
        cache->boundHeaps[0] != heaps[0] || cache->boundHeaps[1] != heaps[1];
    if (needHeaps && (ctx.viewHeap || samplerHeap)) {
        // Keep the two cache slots typed even when only one heap is bound.
        list->SetDescriptorHeaps(ctx.viewHeap && samplerHeap ? 2u : 1u, heaps+(ctx.viewHeap ? 0 : 1));
        if (cache) {
            cache->boundHeaps[0] = heaps[0];
            cache->boundHeaps[1] = heaps[1];
            cache->heapsValid = true;
            // Per D3D12 dynamic-resource rules, changing descriptor heaps requires re-binding
            // any root signature that uses CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED or
            // SAMPLER_HEAP_DIRECTLY_INDEXED after SetDescriptorHeaps.
            cache->rootSigValid = false;
            cache->boundRootSig = nullptr;
            cache->InvalidateRootArguments();
        }
    }

    const bool needRootSig = !cache || !cache->rootSigValid ||
        cache->boundRootSig != ctx.translatedRoot;
    if (needRootSig) {
        list->SetGraphicsRootSignature(ctx.translatedRoot);
        if (cache) {
            cache->boundRootSig = ctx.translatedRoot;
            cache->rootSigValid = true;
            cache->InvalidateRootArguments();
        }
    }

    const bool needPso = !cache || !cache->psoValid || cache->boundPso != ctx.desktopPso;
    if (needPso) {
        list->SetPipelineState(ctx.desktopPso);
        if (cache) {
            cache->boundPso = ctx.desktopPso;
            cache->psoValid = true;
        }
    }

    if (const auto& layout=ctx.plan->nativeLayout) {
        if (ctx.plan->shaderFaultParam!=UINT_MAX)
            list->SetGraphicsRootUnorderedAccessView(ctx.plan->shaderFaultParam,ctx.shaderFaultVa);
        if (ctx.plan->samplerClassesParam!=UINT_MAX)
            list->SetGraphicsRootShaderResourceView(ctx.plan->samplerClassesParam,ctx.samplerClassesVa);
        for (const auto& block:layout->constants)
            list->SetGraphicsRoot32BitConstants(block.slot,block.count,bindings.originalWords[block.slot],0);
        // The same PSO can see a shorter projection on the next draw, even
        // when the GPU VA itself is unchanged. Always publish the live bound.
        for (const auto& srv:layout->rootSrvs)
            if (srv.variableAddress)
                list->SetGraphicsRoot32BitConstant(srv.boundParameter,static_cast<UINT>(bindings.rootBytes[srv.slot]),0);
    }
    for (size_t i = 0; i < bindings.stageCount; ++i) {
        const auto& stage = bindings.stages[i];
        bool needConsts = true;
        if (cache && i < cache->stageConsts.size()) {
            const auto& cachedStage = cache->stageConsts[i];
            if (cachedStage.valid &&
                cachedStage.param == stage.param &&
                cachedStage.count == stage.count &&
                (stage.count == 0u ||
                 std::memcmp(cachedStage.data.data(), stage.data.data(),
                             static_cast<size_t>(stage.count) * sizeof(uint32_t)) == 0)) {
                needConsts = false;
            }
        }
        if (needConsts) {
            list->SetGraphicsRoot32BitConstants(stage.param, stage.count, stage.data.data(), 0);
            if (cache && i < cache->stageConsts.size()) {
                auto& cachedStage = cache->stageConsts[i];
                cachedStage.param = stage.param;
                cachedStage.count = stage.count;
                if (stage.count > 0u) {
                    std::memcpy(cachedStage.data.data(), stage.data.data(),
                                static_cast<size_t>(stage.count) * sizeof(uint32_t));
                }
                cachedStage.valid = true;
            }
        }
    }
    if (cache) {
        for (size_t i = bindings.stageCount; i < cache->stageConsts.size(); ++i) {
            cache->stageConsts[i].valid = false;
        }
    }

    const auto needRootParam = [&](UINT param, uint8_t kind, uint64_t value) noexcept -> bool {
        if (!cache || param >= 64u) {
            return true;
        }
        const UINT64 bit = UINT64{1} << param;
        if ((cache->rootParamValidMask & bit) != 0ull &&
            cache->rootParamKinds[param] == kind &&
            cache->rootParamValues[param] == value) {
            return false;
        }
        cache->rootParamValidMask |= bit;
        cache->rootParamKinds[param] = kind;
        cache->rootParamValues[param] = value;
        return true;
    };

    const auto& descriptors = ctx.plan->rootDescriptors;
    for (size_t i = 0; i < descriptors.size(); ++i) {
        const auto& rd = descriptors[i];
        if (IsStrideSlot(rd.titleSlot) || rd.titleSlot == kViewAddressesSlot) {
            continue;
        }
        if (rd.boundedTable) {
            if (needRootParam(rd.desktopParamIndex, kRootKindTable, bindings.rootTables[i].ptr)) {
                list->SetGraphicsRootDescriptorTable(rd.desktopParamIndex, bindings.rootTables[i]);
            }
            continue;
        }
        const auto va = bindings.rootVas[i];
        switch (rd.paramType) {
        case D3D12_ROOT_PARAMETER_TYPE_CBV:
            if (needRootParam(rd.desktopParamIndex, kRootKindCbv, va)) {
                list->SetGraphicsRootConstantBufferView(rd.desktopParamIndex, va);
            }
            break;
        case D3D12_ROOT_PARAMETER_TYPE_SRV:
            if (needRootParam(rd.desktopParamIndex, kRootKindSrv, va)) {
                list->SetGraphicsRootShaderResourceView(rd.desktopParamIndex, va);
            }
            break;
        case D3D12_ROOT_PARAMETER_TYPE_UAV:
            if (needRootParam(rd.desktopParamIndex, kRootKindUav, va)) {
                list->SetGraphicsRootUnorderedAccessView(rd.desktopParamIndex, va);
            }
            break;
        default:
            break;
        }
    }
    for (const UINT param : bindings.strideParams) {
        if (param != UINT_MAX && needRootParam(param, kRootKindSrv, bindings.strideVa)) {
            list->SetGraphicsRootShaderResourceView(param, bindings.strideVa);
        }
    }
    if (bindings.viewAddressParam != UINT_MAX &&
        needRootParam(bindings.viewAddressParam, kRootKindSrv, bindings.viewAddressVa)) {
        list->SetGraphicsRootShaderResourceView(bindings.viewAddressParam, bindings.viewAddressVa);
    }
    if (bindings.memoryParam != UINT_MAX &&
        needRootParam(bindings.memoryParam, kRootKindSrv, bindings.pageDirectoryVa)) {
        list->SetGraphicsRootShaderResourceView(bindings.memoryParam, bindings.pageDirectoryVa);
    }
    if (bindings.faultsParam != UINT_MAX &&
        needRootParam(bindings.faultsParam, kRootKindUav, bindings.faultBufferVa)) {
        list->SetGraphicsRootUnorderedAccessView(bindings.faultsParam, bindings.faultBufferVa);
    }
}

bool ValidIa(const TranslatedDrawContext& ctx) noexcept
{
    if (ctx.rectListExpandedByGs != IsXboxRectListTopology(ctx.topology)) {
        return false;
    }
    constexpr UINT slots = D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
    const D3D_PRIMITIVE_TOPOLOGY effectiveTopology =
        ResolveDesktopTopologyForRectList(ctx.topology, ctx.rectListExpandedByGs);
    const UINT rawTopology = static_cast<UINT>(effectiveTopology);
    if (effectiveTopology == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED ||
        rawTopology == kXboxPrimitiveTopologyRectList ||
        rawTopology == kXboxPrimitiveTopologyLineLoop ||
        rawTopology == kXboxPrimitiveTopologyQuadList ||
        rawTopology == kXboxPrimitiveTopologyQuadStrip) {
        return false;
    }
    return ctx.firstVertexBufferSlot < slots && ctx.vertexBuffers.size() <= slots - ctx.firstVertexBufferSlot;
}

void BindIa(const TranslatedDrawContext& ctx) noexcept
{
    auto* cache = ctx.stateCache;
    const D3D_PRIMITIVE_TOPOLOGY effectiveTopology =
        ResolveDesktopTopologyForRectList(ctx.topology, ctx.rectListExpandedByGs);
    if (!cache || !cache->topologyValid || cache->boundTopology != effectiveTopology) {
        ctx.cmdList->IASetPrimitiveTopology(effectiveTopology);
        if (cache) {
            cache->boundTopology = effectiveTopology;
            cache->topologyValid = true;
        }
    }
    if (!ctx.vertexBuffers.empty()) {
        const UINT count = static_cast<UINT>(ctx.vertexBuffers.size());
        bool needVb = true;
        if (cache && cache->vbValid &&
            cache->vbFirstSlot == ctx.firstVertexBufferSlot &&
            cache->vbCount == count &&
            count <= cache->boundVbs.size() &&
            std::memcmp(cache->boundVbs.data(), ctx.vertexBuffers.data(),
                        static_cast<size_t>(count) * sizeof(D3D12_VERTEX_BUFFER_VIEW)) == 0) {
            needVb = false;
        }
        if (needVb) {
            ctx.cmdList->IASetVertexBuffers(ctx.firstVertexBufferSlot, count, ctx.vertexBuffers.data());
            if (cache && count <= cache->boundVbs.size()) {
                cache->vbFirstSlot = ctx.firstVertexBufferSlot;
                cache->vbCount = count;
                std::memcpy(cache->boundVbs.data(), ctx.vertexBuffers.data(),
                            static_cast<size_t>(count) * sizeof(D3D12_VERTEX_BUFFER_VIEW));
                cache->vbValid = true;
            } else if (cache) {
                cache->vbValid = false;
            }
        }
    }
}

void BindIndexBuffer(const TranslatedDrawContext& ctx, const D3D12_INDEX_BUFFER_VIEW& ib) noexcept
{
    auto* cache = ctx.stateCache;
    if (cache && cache->ibValid &&
        cache->boundIb.BufferLocation == ib.BufferLocation &&
        cache->boundIb.SizeInBytes == ib.SizeInBytes &&
        cache->boundIb.Format == ib.Format) {
        return;
    }
    ctx.cmdList->IASetIndexBuffer(&ib);
    if (cache) {
        cache->boundIb = ib;
        cache->ibValid = true;
    }
}

} // namespace

bool TryRecordTranslatedDrawIndexed(
    const TranslatedDrawContext& ctx, UINT indexCount, UINT instanceCount, UINT startIndex,
    INT baseVertex, UINT startInstance, TranslatedDrawCounters& counters,
    const char** outSkipReason) noexcept
{
    const auto& ib = ctx.indexBuffer;
    const UINT elementSize = ib.Format == DXGI_FORMAT_R16_UINT ? 2u :
        (ib.Format == DXGI_FORMAT_R32_UINT ? 4u : 0u);
    if (!indexCount || !instanceCount || !ValidIa(ctx) || !elementSize || !ib.BufferLocation ||
        ib.BufferLocation % elementSize || (UINT64{startIndex} + indexCount) * elementSize > ib.SizeInBytes) {
        return Skip(counters.skipInvalidDraw, "translated-invalid-indexed-draw", outSkipReason);
    }
    DrawBindings bindings;
    if (!Prepare(ctx, false, bindings, counters, outSkipReason)) {
        return false;
    }
    Bind(ctx, bindings);
    BindIa(ctx);
    BindIndexBuffer(ctx, ib);
    ctx.cmdList->DrawIndexedInstanced(indexCount, instanceCount, startIndex, baseVertex, startInstance);
    counters.execDrawIndexed.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool TryRecordTranslatedDrawInstanced(
    const TranslatedDrawContext& ctx, UINT vertexCount, UINT instanceCount, UINT startVertex,
    UINT startInstance, TranslatedDrawCounters& counters, const char** outSkipReason) noexcept
{
    if (!vertexCount || !instanceCount || !ValidIa(ctx)) {
        return Skip(counters.skipInvalidDraw, "translated-invalid-draw", outSkipReason);
    }
    DrawBindings bindings;
    if (!Prepare(ctx, false, bindings, counters, outSkipReason)) {
        return false;
    }
    Bind(ctx, bindings);
    BindIa(ctx);
    ctx.cmdList->DrawInstanced(vertexCount, instanceCount, startVertex, startInstance);
    counters.execDrawInstanced.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool TryRecordTranslatedDispatchMesh(
    ID3D12GraphicsCommandList6* cmdList6, const TranslatedDrawContext& ctx,
    UINT gx, UINT gy, UINT gz, TranslatedDrawCounters& counters, const char** outSkipReason) noexcept
{
    constexpr UINT maxDimension = 65535;
    constexpr UINT64 maxGroupsExclusive = UINT64{1} << 22;
    if (!cmdList6 || static_cast<ID3D12GraphicsCommandList*>(cmdList6) != ctx.cmdList ||
        !gx || !gy || !gz || gx > maxDimension || gy > maxDimension || gz > maxDimension ||
        UINT64{gx} * gy * gz >= maxGroupsExclusive) {
        return Skip(counters.skipInvalidDraw, "translated-invalid-mesh-dispatch", outSkipReason);
    }
    DrawBindings bindings;
    if (!Prepare(ctx, true, bindings, counters, outSkipReason)) {
        return false;
    }
    Bind(ctx, bindings);
    cmdList6->DispatchMesh(gx, gy, gz);
    counters.execDispatchMesh.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool TryRecordTranslatedExecuteIndirect(
    const TranslatedDrawContext& ctx, ID3D12CommandSignature* cmdSig, UINT maxCommandCount,
    ID3D12Resource* argumentBuffer, UINT64 argumentBufferOffset,
    ID3D12Resource* countBuffer, UINT64 countBufferOffset,
    bool isMesh, bool isIndexed, TranslatedDrawCounters& counters,
    const char** outSkipReason,
    bool clampDispatchedPso,
    bool signatureMutatesState,
    const IndirectMeshStatistics* statistics) noexcept
{
    if (!cmdSig || !maxCommandCount || !argumentBuffer) {
        return Skip(counters.skipInvalidDraw, "translated-invalid-execute-indirect", outSkipReason);
    }
    // Root-changing indirect records require GPU-side descriptor validation.
    if (ctx.plan && ctx.plan->nativeLayout && signatureMutatesState)
        return Skip(counters.skipInvalidDraw,"native-indirect-root-change",outSkipReason);
    if (!isMesh) {
        if (!ValidIa(ctx)) {
            return Skip(counters.skipInvalidDraw, "translated-invalid-indirect-ia", outSkipReason);
        }
        if (isIndexed) {
            const auto& ib = ctx.indexBuffer;
            const UINT elementSize = ib.Format == DXGI_FORMAT_R16_UINT ? 2u :
                (ib.Format == DXGI_FORMAT_R32_UINT ? 4u : 0u);
            if (!elementSize || !ib.BufferLocation || (ib.BufferLocation % elementSize) != 0u ||
                ib.SizeInBytes < elementSize) {
                return Skip(counters.skipInvalidDraw, "translated-invalid-indirect-ib", outSkipReason);
            }
        }
    }
    DrawBindings bindings;
    if (!Prepare(ctx, isMesh, bindings, counters, outSkipReason)) {
        return false;
    }
    if (ctx.stateCache && clampDispatchedPso) {
        // Indirect argument clamping dispatched a compute PSO on ctx.cmdList.
        ctx.stateCache->InvalidatePso();
    }
    Bind(ctx, bindings);
    if (!isMesh) {
        BindIa(ctx);
        if (isIndexed) {
            BindIndexBuffer(ctx, ctx.indexBuffer);
        }
    }
    if (statistics) {
        ctx.cmdList->BeginQuery(statistics->heap, D3D12_QUERY_TYPE_PIPELINE_STATISTICS1, 0u);
    }
    ctx.cmdList->ExecuteIndirect(
        cmdSig, maxCommandCount, argumentBuffer, argumentBufferOffset, countBuffer, countBufferOffset);
    if (statistics) {
        ctx.cmdList->EndQuery(statistics->heap, D3D12_QUERY_TYPE_PIPELINE_STATISTICS1, 0u);
        ctx.cmdList->ResolveQueryData(statistics->heap, D3D12_QUERY_TYPE_PIPELINE_STATISTICS1,
            0u, 1u, statistics->readback, statistics->offset);
    }
    if (ctx.stateCache && signatureMutatesState) {
        // Indirect signatures with root/IA args may mutate root constants or IA views on the GPU.
        ctx.stateCache->InvalidateRootArguments();
        ctx.stateCache->vbValid = false;
        ctx.stateCache->ibValid = false;
    }
    counters.execExecuteIndirect.fetch_add(1, std::memory_order_relaxed);
    return true;
}

} // namespace pc_compat::translated_gfx
