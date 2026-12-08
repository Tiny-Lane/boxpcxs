#include "translated_graphics_bridge.h"
#include "terrain_mesh_gpu_capture.h"
#include "graphics_warm_record.h"
#include "translated_pso_internal.h"
#include "translated_root_signature_cache.h"
#include "../../common/compute_warm_manifest.h"
#include "../../common/win32_file_path.h"
#include <fstream>
#include <cstdio>

#include "../scarlett_compute_binding.h"
#include "../scarlett_descriptor_bridge.h"
#include "../scarlett_sha256.h"
#include "../scarlett_sync_diagnostics.h"

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <thread>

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
    bool rootUmaPool[kMaxRootParams]{};
    D3D12_GPU_DESCRIPTOR_HANDLE rootTables[kMaxRootParams];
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
    if (!ctx.heapContentsReady || !viewCount || !effectiveSamplerCount ||
        (plan.viewHeapLimit && plan.viewHeapLimit >= viewCount) ||
        (ctx.rawViewsBase && (UINT64{ctx.rawViewsBase} + UINT64{effectiveRawLimit} >= viewCount ||
                             ctx.rawViewsBase <= effectiveRawLimit))) {
        return Skip(counters.skipHeapNotBound, "translated-incompatible-heaps", outReason);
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
            if (!h || !h->ctx || rootSlot >= h->ctx->rootDescriptors.size() ||
                !h->ctx->rootDescriptors[rootSlot].bound) {
                return false;
            }
            outTitleVa = h->ctx->rootDescriptors[rootSlot].titleVa;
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
            activeStagePtrs.data(), stageCount, getConstDword, getTableHandle, rivPlan, &rivCollectErr);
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
        if (cache::IsHwRtTlasRootSlot(rd.titleSlot) && rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            const cache::HwRtTlasBinding* tb = nullptr;
            for (size_t s = 0u; s < stageCount; ++s) {
                const auto& st = externalMesh ? ctx.meshStages[s] : *plannedStages[s];
                if (const auto* candidate = st.FindTlasBinding(rd.titleSlot)) {
                    if (tb && (tb->tableSlot != candidate->tableSlot ||
                               tb->tableDword != candidate->tableDword)) {
                        return Skip(counters.skipInvalidDraw, "translated-tlas-stage-conflict", outReason);
                    }
                    tb = candidate;
                }
            }
            if (!tb) {
                return Skip(counters.skipInvalidDraw, "translated-missing-tlas-binding", outReason);
            }
            if (!ctx.resolveTlas) {
                return Skip(counters.skipUnbackedRootVa, "translated-tlas-resolver-missing", outReason);
            }
            D3D12_GPU_VIRTUAL_ADDRESS hostTlasVa = 0ull;
            if (!ctx.resolveTlas(ctx.tlasContext, tb->tableSlot, tb->tableDword, hostTlasVa) ||
                hostTlasVa == 0ull) {
                return Skip(counters.skipUnbackedRootVa, "translated-tlas-unavailable", outReason);
            }
            bindings.rootResources[i] = nullptr;
            bindings.rootVas[i] = hostTlasVa;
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
            bindings.rootUmaPool[i] = false;
            bindings.rootCount = i + 1;
            return true;
        };
        if (!staged.bound || staged.type != rd.paramType) {
            if (tryBindNullBoundedRoot()) {
                continue;
            }
            return Skip(counters.skipUnbackedRootVa, "translated-unbound-root-desc", outReason);
        }
        if (!staged.titleVa || !ctx.resolveRootVa(ctx.rootVaContext, staged.titleVa, rd.paramType, resolved) ||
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
        bindings.rootUmaPool[i] = resolved.isUmaPoolBacked;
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
    if (needHeaps) {
        list->SetDescriptorHeaps(static_cast<UINT>(std::size(heaps)), heaps);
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

    if (cache) {
        cache->lastRootSrv3Valid = false;
        cache->lastRootSrv3UmaPool = false;
        cache->lastRootSrv3Resource = nullptr;
        cache->lastRootSrv3Offset = 0ull;
        cache->lastRootSrv3Bytes = 0ull;
    }
    const auto& descriptors = ctx.plan->rootDescriptors;
    for (size_t i = 0; i < descriptors.size(); ++i) {
        const auto& rd = descriptors[i];
        if (IsStrideSlot(rd.titleSlot) || rd.titleSlot == kViewAddressesSlot) {
            continue;
        }
        if (cache && rd.titleSlot == 3u && rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            ID3D12Resource* const rootRes = bindings.rootResources[i];
            const UINT64 baseVa = rootRes ? rootRes->GetGPUVirtualAddress() : 0ull;
            cache->lastRootSrv3Valid = true;
            cache->lastRootSrv3UmaPool = bindings.rootUmaPool[i];
            cache->lastRootSrv3Resource = rootRes;
            cache->lastRootSrv3Offset = (baseVa && bindings.rootVas[i] >= baseVa)
                ? (bindings.rootVas[i] - baseVa) : 0ull;
            cache->lastRootSrv3Bytes = bindings.rootBytes[i];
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
    const IndirectMeshStatistics* statistics,
    terrain_mesh_gpu_capture::DrawCapture* capture) noexcept
{
    if (!cmdSig || !maxCommandCount || !argumentBuffer) {
        return Skip(counters.skipInvalidDraw, "translated-invalid-execute-indirect", outSkipReason);
    }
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
    UINT originalMeshWord = 0u;
    const bool capturingMesh = capture && isMesh && maxCommandCount == 1u && !countBuffer &&
        !signatureMutatesState && terrain_mesh_gpu_capture::Bind(ctx, *capture, originalMeshWord);
    if (capturingMesh && capture->beforeDraw) {
        capture->beforeDrawStatus = capture->beforeDraw(capture->beforeDrawContext);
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
    if (capturingMesh) terrain_mesh_gpu_capture::RestoreAndCopy(ctx, *capture, originalMeshWord);
    if (ctx.stateCache && signatureMutatesState) {
        // Indirect signatures with root/IA args may mutate root constants or IA views on the GPU.
        ctx.stateCache->InvalidateRootArguments();
        ctx.stateCache->vbValid = false;
        ctx.stateCache->ibValid = false;
    }
    counters.execExecuteIndirect.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void LazyGraphicsPsoSpec::FixupInputLayoutPointers() noexcept
{
    if (isMesh || inputElements.empty()) {
        desc.InputLayout = {};
        return;
    }
    const size_t count = inputElements.size();
    for (size_t i = 0u; i < count; ++i) {
        if (i < semanticNames.size() && !semanticNames[i].empty()) {
            inputElements[i].SemanticName = semanticNames[i].c_str();
        } else {
            inputElements[i].SemanticName = nullptr;
        }
    }
    desc.InputLayout = {inputElements.data(), static_cast<UINT>(count)};
}

namespace {

struct GraphicsTemplateKey {
    ID3D12Device* device = nullptr;
    const cache::PackIndexEntry* primary = nullptr;
    const cache::PackIndexEntry* ps = nullptr;
    bool isMesh = false;

    bool operator==(const GraphicsTemplateKey& other) const noexcept = default;
};

struct GraphicsTemplateKeyHash {
    size_t operator()(const GraphicsTemplateKey& k) const noexcept
    {
        uint64_t h = 14695981039346656037ull;
        const uintptr_t d = reinterpret_cast<uintptr_t>(k.device);
        const uintptr_t a = reinterpret_cast<uintptr_t>(k.primary);
        const uintptr_t b = reinterpret_cast<uintptr_t>(k.ps);
        const uint8_t m = k.isMesh ? 1u : 0u;
        h = cache::detail::Fnv1a64Update(h, &d, sizeof(d));
        h = cache::detail::Fnv1a64Update(h, &a, sizeof(a));
        h = cache::detail::Fnv1a64Update(h, &b, sizeof(b));
        h = cache::detail::Fnv1a64Update(h, &m, sizeof(m));
        return static_cast<size_t>(h);
    }
};

D3D12_PIPELINE_STATE_STREAM_DESC BuildGraphicsPipelineStream(
    bool isMesh,
    bool hasPs,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    std::array<std::byte, 1024u>& storage,
    const GraphicsDepthStencilState& depthStencil) noexcept
{
    if (!isMesh && desc.GS.pShaderBytecode && desc.GS.BytecodeLength > 0u) {
        D3D12_PIPELINE_STATE_STREAM_DESC rectStream{};
        if (BuildRectListGraphicsPipelineStream(
                desc, depthStencil, storage, rectStream)) {
            return rectStream;
        }
        return {};
    }
    D3D12_RT_FORMAT_ARRAY formats{};
    const UINT nRt = (std::min)(
        desc.NumRenderTargets, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    std::copy_n(desc.RTVFormats, nRt, formats.RTFormats);
    formats.NumRenderTargets = nRt;
    size_t length = 0u;
    const auto append = [&]<typename T>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type, const T& value) {
        static_assert(alignof(T) <= alignof(void*));
        constexpr size_t payload = (sizeof(type) + alignof(T) - 1u) & ~(alignof(T) - 1u);
        constexpr size_t step = (payload + sizeof(value) + alignof(void*) - 1u) & ~(alignof(void*) - 1u);
        if (length + step > storage.size()) {
            return;
        }
        std::memcpy(storage.data() + length, &type, sizeof(type));
        std::memcpy(storage.data() + length + payload, &value, sizeof(value));
        length += step;
    };
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, desc.pRootSignature);
    if (isMesh) {
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, desc.VS);
    } else {
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, desc.VS);
    }
    if (hasPs) {
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, desc.PS);
    }
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, desc.BlendState);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, desc.SampleMask);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, desc.RasterizerState);
    depthStencil.AppendSubobject(desc.DepthStencilState, append);
    if (!isMesh) {
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, desc.InputLayout);
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE, desc.IBStripCutValue);
    }
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, desc.PrimitiveTopologyType);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, formats);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, desc.DSVFormat);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, desc.SampleDesc);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK, desc.NodeMask);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS, desc.Flags);
    return {length, storage.data()};
}

uint64_t ComputeGraphicsDescFingerprint(
    bool isMesh,
    bool hasPs,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    const GraphicsDepthStencilState& depthStencil) noexcept
{
    if (isMesh || depthStencil.RequiresStream()) {
        alignas(void*) std::array<std::byte, 1024u> storage{};
        const auto stream = BuildGraphicsPipelineStream(
            isMesh, hasPs, desc, storage, depthStencil);
        return cache::TranslatedPipelineLibrary::FingerprintStreamDesc(stream);
    }
    return cache::TranslatedPipelineLibrary::FingerprintGraphicsDesc(desc);
}

HRESULT CreateNativeGraphicsPso(
    ID3D12Device* device,
    bool isMesh,
    bool hasPs,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    const GraphicsDepthStencilState& depthStencil,
    ComPtr<ID3D12PipelineState>& outPso,
    const LazyGraphicsPsoMaterializer::FatalHrCallback& onFatalHr,
    const char* contextTag) noexcept
{
    if (!device) {
        return E_INVALIDARG;
    }
    if (isMesh || depthStencil.RequiresStream()) {
        ComPtr<ID3D12Device2> dev2;
        const HRESULT qi = device->QueryInterface(IID_PPV_ARGS(dev2.GetAddressOf()));
        if (SUCCEEDED(qi) && dev2) {
            alignas(void*) std::array<std::byte, 1024u> storage{};
            const auto stream = BuildGraphicsPipelineStream(
                isMesh, hasPs, desc, storage, depthStencil);
            const HRESULT hr = dev2->CreatePipelineState(&stream, IID_PPV_ARGS(outPso.GetAddressOf()));
            if (FAILED(hr) && onFatalHr) {
                onFatalHr(contextTag, hr);
            }
            return hr;
        }
        return DXGI_ERROR_UNSUPPORTED;
    }
    const HRESULT hr = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(outPso.GetAddressOf()));
    if (FAILED(hr) && onFatalHr) {
        onFatalHr(contextTag, hr);
    }
    return hr;
}

bool CanUseStandaloneRectListGs(
    const cache::PackCache::PreparedGraphicsTemplate& tmpl) noexcept
{
    const auto& ps = tmpl.psDxil;
    if (ps.empty()) {
        return true;
    }
    if (ps.size() < 32u || std::memcmp(ps.data(), "DXBC", 4u) != 0) {
        return false;
    }
    const uint32_t chunks = cache::detail::ReadU32(ps.data() + 28u);
    if (chunks > (ps.size() - 32u) / 4u) {
        return false;
    }
    for (size_t i = 0u; i < chunks; ++i) {
        const size_t offset = cache::detail::ReadU32(ps.data() + 32u + i * 4u);
        if (offset > ps.size() - 16u ||
            std::memcmp(ps.data() + offset, "ISG1", 4u) != 0) {
            continue;
        }
        const auto* signature = ps.data() + offset + 8u;
        const size_t bytes = cache::detail::ReadU32(ps.data() + offset + 4u);
        if (bytes < 8u || bytes > ps.size() - offset - 8u) {
            return false;
        }
        const size_t elements = cache::detail::ReadU32(signature);
        const size_t first = cache::detail::ReadU32(signature + 4u);
        constexpr size_t kIsg1ElementBytes = 32u;
        if (first > bytes || elements > (bytes - first) / kIsg1ElementBytes) {
            return false;
        }
        for (size_t element = 0u; element < elements; ++element) {
            const auto* param = signature + first + element * kIsg1ElementBytes;
            if (cache::detail::ReadU32(param + 12u) == D3D_NAME_PRIMITIVE_ID) {
                return false;
            }
        }

        RectListSignature vsSignature{};
        if (!ParseVsOutputSignatureFromDxil(tmpl.primaryDxil, vsSignature)) {
            return false;
        }
        const uint64_t standaloneHash = vsSignature.canonicalHash;
        AnnotateFlatElementsFromPsDxil(ps, vsSignature);
        return vsSignature.canonicalHash == standaloneHash;
    }
    return false;
}

std::shared_ptr<const RectListGsBlob> LoadPackedRectListGs(
    const cache::PackCache& pack,
    const cache::PackIndexEntry& vs,
    const cache::PackIndexEntry* ps,
    const cache::PackCache::PreparedGraphicsTemplate& tmpl)
{
    // PCSH stage 2 contains synthesized geometry shaders. A paired record can
    // include the PS primitive ID input, which the standalone VS record lacks.
    constexpr auto geometryStage = static_cast<cache::Stage>(2u);
    constexpr char pairDomain[] = "PCSH-RECT-PAIR-1";
    constexpr size_t domainBytes = sizeof(pairDomain) - 1u;
    std::array<uint8_t, domainBytes + 64u> pairBytes{};
    std::memcpy(pairBytes.data(), pairDomain, domainBytes);
    std::memcpy(pairBytes.data() + domainBytes, vs.sourceSha256.data(), vs.sourceSha256.size());
    if (ps) {
        std::memcpy(pairBytes.data() + domainBytes + vs.sourceSha256.size(),
                    ps->sourceSha256.data(), ps->sourceSha256.size());
    }
    const auto pairKey = ComputeSha256Array(pairBytes.data(), pairBytes.size());
    const auto* entry = pack.FindIndexEntry(geometryStage, pairKey);
    if (!entry && CanUseStandaloneRectListGs(tmpl)) {
        entry = pack.FindIndexEntry(geometryStage, vs.sourceSha256);
    }
    cache::TranslatedShaderRecord record{};
    if (!entry || !pack.LoadRecordFromEntry(*entry, record) ||
        record.sourceSha256 != entry->sourceSha256 || record.dxil.empty()) {
        return {};
    }
    auto result = std::make_shared<RectListGsBlob>();
    // Keep pipeline-library keys specific to the selected GS bytecode.
    result->signatureHash = cache::detail::Fnv1a64Update(
        14695981039346656037ull, record.dxil.data(), record.dxil.size());
    result->dxil = std::move(record.dxil);
    return result;
}

bool AttachRectListGs(
    const cache::PackCache& pack,
    const LazyGraphicsPsoSpec& spec,
    const cache::PackCache::PreparedGraphicsTemplate& tmpl,
    D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    std::shared_ptr<const RectListGsBlob>& outGsBlob)
{
    auto gsBlob = LoadPackedRectListGs(pack, *spec.primaryEntry, spec.psEntry, tmpl);
    if (!gsBlob) {
        gsBlob = AcquireGlobalRectListGsCache().GetOrSynthesize(tmpl.primaryDxil, tmpl.psDxil);
    }
    if (!gsBlob || !gsBlob->Valid()) {
        return false;
    }
    ApplyRectListPsoFixedState(desc, gsBlob->Bytecode());
    outGsBlob = std::move(gsBlob);
    return true;
}

std::filesystem::path GraphicsWarmDirectoryForPack(
    const std::filesystem::path& baseCacheDir,
    const cache::PackCache& pack)
{
    const uint64_t fp = pack.PackFingerprint();
    if (fp == 0ull) {
        return baseCacheDir / L"warm_graphics_v1";
    }
    wchar_t sub[32]{};
    std::swprintf(sub, std::size(sub), L"pack_%016llx", static_cast<unsigned long long>(fp));
    return baseCacheDir / L"warm_graphics_v1" / sub;
}

void PromoteLegacyGraphicsWarmFile(
    const std::filesystem::path& legacyPath,
    const std::filesystem::path& packDir) noexcept
{
    try {
        std::error_code ec;
        std::filesystem::create_directories(packDir, ec);
        const auto dst = packDir / legacyPath.filename();
        if (std::filesystem::exists(dst, ec)) {
            return;
        }
        if (!CreateHardLinkW(dst.c_str(), legacyPath.c_str(), nullptr)) {
            std::filesystem::copy_file(
                legacyPath, dst, std::filesystem::copy_options::skip_existing, ec);
        }
    } catch (...) {
    }
}

void WritePackMigrationMarker(const std::filesystem::path& packDir) noexcept
{
    try {
        std::error_code ec;
        std::filesystem::create_directories(packDir, ec);
        const auto marker = packDir / L".migrated";
        const auto temp = marker.native() + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
        {
            std::ofstream out(std::filesystem::path(temp), std::ios::binary | std::ios::trunc);
            if (!out) return;
            const char tag[] = "migrated_v1\n";
            out.write(tag, sizeof(tag) - 1u);
            out.close();
            if (!out) {
                DeleteFileW(temp.c_str());
                return;
            }
        }
        if (!MoveFileExW(temp.c_str(), marker.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(temp.c_str());
        }
    } catch (...) {
    }
}

// Record the active pack_<16hex> subdirectory for offline tools (prewarm.ps1,
// warm_processes.py) under warm_graphics_v1/<packFilename>.active once per dir.
void WritePackActivePointerOnce(
    const std::filesystem::path& legacyDir,
    const cache::PackCache& pack,
    const std::filesystem::path& packDir) noexcept
{
    if (packDir == legacyDir || pack.PackFilename().empty()) {
        return;
    }
    try {
        const auto pointerPath = legacyDir / (pack.PackFilename() + L".active");
        const std::string subdirName = packDir.filename().string();
        if (subdirName.empty()) {
            return;
        }
        const std::wstring dedupKey = pointerPath.native() + L"|" + packDir.filename().native();
        {
            static std::mutex pointerMutex;
            static std::unordered_set<std::wstring> published;
            const std::lock_guard lock(pointerMutex);
            if (!published.insert(dedupKey).second) {
                return;
            }
        }
        std::error_code ec;
        std::filesystem::create_directories(legacyDir, ec);
        const auto temp = pointerPath.native() + L"." + std::to_wstring(GetCurrentProcessId()) +
            L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp";
        {
            std::ofstream out(std::filesystem::path(temp), std::ios::binary | std::ios::trunc);
            if (!out) return;
            out.write(subdirName.data(), static_cast<std::streamsize>(subdirName.size()));
            out.put('\n');
            out.close();
            if (!out) {
                DeleteFileW(temp.c_str());
                return;
            }
        }
        if (!MoveFileExW(temp.c_str(), pointerPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(temp.c_str());
        }
    } catch (...) {
    }
}

bool EncodeGraphicsWarmState(
    const LazyGraphicsPsoSpec& spec, const cache::TranslatedGraphicsPlan& plan,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    const GraphicsDepthStencilState& depthStencil,
    bool rect, uint64_t gsIdentity, std::vector<uint8_t>& bytes)
{
    if (!spec.primaryEntry) return false;
    warm::Record record{};
    record.primary = spec.primaryEntry->sourceSha256;
    if (spec.psEntry) record.pixel = spec.psEntry->sourceSha256;
    record.hostIdentity = plan.hostPipelineIdentity;
    record.mesh = spec.isMesh;
    record.hasPixel = spec.psEntry != nullptr;
    record.depth1 = depthStencil.depthBounds;
    record.rect = rect;
    record.gsIdentity = gsIdentity;
    record.desc = desc;
    record.ds1 = depthStencil.ToDesc1(desc.DepthStencilState);
    record.backFaceMasks = depthStencil.backFaceMasks;
    for (UINT i = 0; i < desc.InputLayout.NumElements; ++i) {
        const auto& e = desc.InputLayout.pInputElementDescs[i];
        record.elements.push_back(e);
        record.names.emplace_back(e.SemanticName ? e.SemanticName : "");
    }
    return warm::Encode(record, bytes);
}

// Record the complete *native* state, including variants, before a driver
// creation can block or crash. An interrupted run never publishes a partial file.
void RecordGraphicsWarmStateToCacheDir(
    const std::filesystem::path& baseCacheDir,
    const cache::PackCache& pack,
    const LazyGraphicsPsoSpec& spec, const cache::TranslatedGraphicsPlan& plan,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    const GraphicsDepthStencilState& depthStencil,
    bool rect, uint64_t gsIdentity) noexcept
try
{
    if (baseCacheDir.empty()) return;
    std::vector<uint8_t> bytes;
    if (!EncodeGraphicsWarmState(spec, plan, desc, depthStencil, rect, gsIdentity, bytes)) return;
    const auto key = warm::Hex(ComputeSha256Array(bytes.data(), bytes.size()));
    // A cache hit still records state: previous builds may have created the
    // PSO without a replay record. Do not keep opening existing files.
    static std::mutex mutex;
    static std::unordered_set<std::wstring> recorded;
    const auto legacyDirectory = baseCacheDir / L"warm_graphics_v1";
    const auto directory = GraphicsWarmDirectoryForPack(baseCacheDir, pack);
    const auto target = directory / (key + ".gpr");
    {
        const std::lock_guard lock(mutex);
        if (!recorded.insert(target.native()).second) return;
    }
    WritePackActivePointerOnce(legacyDirectory, pack, directory);
    std::error_code error;
    // An unchanged record from a prior run already certifies these bytes.
    // Avoid repeated atomic replacement and disk flush on the draw thread.
    {
        std::ifstream existing(target, std::ios::binary | std::ios::ate);
        if (existing && existing.tellg() == static_cast<std::streamoff>(bytes.size())) {
            std::vector<uint8_t> prior(bytes.size());
            existing.seekg(0);
            if (existing.read(reinterpret_cast<char*>(prior.data()), prior.size()) &&
                prior == bytes) return;
        }
    }
    std::filesystem::create_directories(directory, error);
    const auto temp = target.native() + L"." + std::to_wstring(GetCurrentProcessId()) +
        L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp";
    bool written = false;
    {
        std::ofstream out(std::filesystem::path(temp), std::ios::binary | std::ios::trunc);
        if (out) {
            out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            out.close();
            written = bool(out);
        }
    }
    if (!written || !MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temp.c_str());
        const std::lock_guard lock(mutex);
        recorded.erase(target.native());
    }
}
catch (...) {
    // History is optional evidence, not an alternate rendering path.
}

void RecordGraphicsWarmState(
    const cache::TranslatedPipelineLibrary* library,
    const cache::PackCache& pack,
    const LazyGraphicsPsoSpec& spec, const cache::TranslatedGraphicsPlan& plan,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    const GraphicsDepthStencilState& depthStencil,
    bool rect, uint64_t gsIdentity) noexcept
{
    if (!library || library->Path().empty()) return;
    RecordGraphicsWarmStateToCacheDir(
        library->Path().parent_path(), pack, spec, plan, desc, depthStencil, rect, gsIdentity);
}

std::wstring BuildGraphicsPsoCacheKey(
    const cache::TranslatedGraphicsPlan& plan,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    const GraphicsDepthStencilState& depthStencil,
    bool isRectListVariant,
    uint64_t rectListGsSignatureHash,
    const ID3D12RootSignature* root,
    const cache::TranslatedPipelineLibrary* library)
{
    uint64_t stateHash = cache::detail::HashGraphicsFixedState(desc, depthStencil.depthBounds);
    if (depthStencil.backFaceMasks) {
        // The common hash already contains the front masks and the stencil ops.
        const uint8_t independentMasks[] = {
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2,
            depthStencil.backFaceMasks->read,
            depthStencil.backFaceMasks->write};
        stateHash = cache::detail::Fnv1a64Update(stateHash, independentMasks, sizeof(independentMasks));
    }
    const bool hasStaticSamplers = (plan.featureMask & cache::kFeatStaticSamplers) != 0u;
    const bool allowDeterministicSs = library
        ? library->CanUseDeterministicStaticSamplerKey(hasStaticSamplers, plan.allStaticSamplersPrimed)
        : plan.allStaticSamplersPrimed;
    return cache::BuildUnifiedGraphicsPsoCacheKey(
        plan.PipelineCacheTag(),
        plan.hostPipelineIdentity,
        stateHash,
        isRectListVariant,
        rectListGsSignatureHash,
        hasStaticSamplers,
        root,
        allowDeterministicSs);
}

std::atomic<uint64_t> g_gfxPrewarmQueued{0u};
std::atomic<uint64_t> g_gfxPrewarmOutstanding{0u};
std::atomic<uint64_t> g_gfxPrewarmReady{0u};
std::atomic<uint64_t> g_gfxPrewarmFailed{0u};
std::atomic<uint64_t> g_gfxPrewarmCancelled{0u};
std::atomic<uint64_t> g_gfxPrewarmStale{0u};

void SanitizeDepthStencilOp(D3D12_DEPTH_STENCILOP_DESC& op) noexcept
{
    const auto validOp = [](D3D12_STENCIL_OP v) noexcept {
        const UINT raw = static_cast<UINT>(v);
        return raw >= static_cast<UINT>(D3D12_STENCIL_OP_KEEP) &&
               raw <= static_cast<UINT>(D3D12_STENCIL_OP_DECR);
    };
    const auto validFunc = [](D3D12_COMPARISON_FUNC v) noexcept {
        const UINT raw = static_cast<UINT>(v);
        return raw >= static_cast<UINT>(D3D12_COMPARISON_FUNC_NEVER) &&
               raw <= static_cast<UINT>(D3D12_COMPARISON_FUNC_ALWAYS);
    };
    if (!validOp(op.StencilFailOp)) {
        op.StencilFailOp = D3D12_STENCIL_OP_KEEP;
    }
    if (!validOp(op.StencilDepthFailOp)) {
        op.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    }
    if (!validOp(op.StencilPassOp)) {
        op.StencilPassOp = D3D12_STENCIL_OP_KEEP;
    }
    if (!validFunc(op.StencilFunc)) {
        op.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    }
}

void SanitizeBlendTargetDesc(D3D12_RENDER_TARGET_BLEND_DESC& rt) noexcept
{
    const auto validBlend = [](D3D12_BLEND b) noexcept {
        const UINT raw = static_cast<UINT>(b);
        return (raw >= static_cast<UINT>(D3D12_BLEND_ZERO) &&
                raw <= static_cast<UINT>(D3D12_BLEND_INV_SRC1_ALPHA) &&
                raw != 12u && raw != 13u);
    };
    const auto validBlendOp = [](D3D12_BLEND_OP op) noexcept {
        const UINT raw = static_cast<UINT>(op);
        return raw >= static_cast<UINT>(D3D12_BLEND_OP_ADD) &&
               raw <= static_cast<UINT>(D3D12_BLEND_OP_MAX);
    };
    if (rt.BlendEnable != FALSE) {
        if (!validBlend(rt.SrcBlend)) {
            rt.SrcBlend = D3D12_BLEND_ONE;
        }
        if (!validBlend(rt.DestBlend)) {
            rt.DestBlend = D3D12_BLEND_ZERO;
        }
        if (!validBlendOp(rt.BlendOp)) {
            rt.BlendOp = D3D12_BLEND_OP_ADD;
        }
        if (!validBlend(rt.SrcBlendAlpha)) {
            rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        }
        if (!validBlend(rt.DestBlendAlpha)) {
            rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        }
        if (!validBlendOp(rt.BlendOpAlpha)) {
            rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        }
    }
    if (rt.LogicOpEnable != FALSE) {
        const UINT rawOp = static_cast<UINT>(rt.LogicOp);
        if (rawOp > static_cast<UINT>(D3D12_LOGIC_OP_SET)) {
            rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        }
    }
}

void SanitizeCommonGraphicsFixedState(
    D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    GraphicsDepthStencilState& depthStencil) noexcept
{
    if (desc.NumRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) {
        desc.NumRenderTargets = D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT;
    }
    for (UINT i = desc.NumRenderTargets; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        desc.RTVFormats[i] = DXGI_FORMAT_UNKNOWN;
    }
    if (desc.SampleDesc.Count == 0u) {
        desc.SampleDesc = {1u, 0u};
    }
    if (desc.RasterizerState.FillMode != D3D12_FILL_MODE_WIREFRAME &&
        desc.RasterizerState.FillMode != D3D12_FILL_MODE_SOLID) {
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    }
    if (desc.RasterizerState.CullMode != D3D12_CULL_MODE_NONE &&
        desc.RasterizerState.CullMode != D3D12_CULL_MODE_FRONT &&
        desc.RasterizerState.CullMode != D3D12_CULL_MODE_BACK) {
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    }
    if (desc.RasterizerState.ConservativeRaster != D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF &&
        desc.RasterizerState.ConservativeRaster != D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON) {
        desc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    }
    if (desc.DSVFormat == DXGI_FORMAT_UNKNOWN) {
        desc.DepthStencilState.DepthEnable = FALSE;
        desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        desc.DepthStencilState.StencilEnable = FALSE;
        depthStencil = {};
    } else {
        if (desc.DepthStencilState.DepthWriteMask != D3D12_DEPTH_WRITE_MASK_ZERO &&
            desc.DepthStencilState.DepthWriteMask != D3D12_DEPTH_WRITE_MASK_ALL) {
            desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        }
        if (desc.DepthStencilState.DepthEnable != FALSE) {
            const UINT func = static_cast<UINT>(desc.DepthStencilState.DepthFunc);
            if (func < static_cast<UINT>(D3D12_COMPARISON_FUNC_NEVER) ||
                func > static_cast<UINT>(D3D12_COMPARISON_FUNC_ALWAYS)) {
                desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
            }
        }
        SanitizeDepthStencilOp(desc.DepthStencilState.FrontFace);
        SanitizeDepthStencilOp(desc.DepthStencilState.BackFace);
        if (!desc.DepthStencilState.StencilEnable) {
            depthStencil.backFaceMasks.reset();
        }
    }
    if (desc.RasterizerState.ForcedSampleCount != 0u) {
        const UINT fsc = desc.RasterizerState.ForcedSampleCount;
        const bool validFsc = (fsc == 1u || fsc == 4u || fsc == 8u || fsc == 16u);
        const bool depthOrStencil =
            desc.DSVFormat != DXGI_FORMAT_UNKNOWN &&
            (desc.DepthStencilState.DepthEnable != FALSE ||
             desc.DepthStencilState.StencilEnable != FALSE);
        if (!validFsc || depthOrStencil || desc.SampleDesc.Count > 1u) {
            desc.RasterizerState.ForcedSampleCount = 0u;
        }
    }
    desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
    cache::detail::SanitizeIntegerRtBlend(desc);
    if (desc.NumRenderTargets > 0u && cache::detail::IsIntegerDxgiFormat(desc.RTVFormats[0])) {
        desc.BlendState.AlphaToCoverageEnable = FALSE;
    }
    // Desktop D3D12 forbids LogicOpEnable when IndependentBlendEnable is TRUE or
    // when BlendEnable is TRUE on the same target.
    const bool indep = (desc.BlendState.IndependentBlendEnable != FALSE);
    for (UINT i = 0u; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (desc.BlendState.RenderTarget[i].LogicOpEnable != FALSE &&
            (indep || desc.BlendState.RenderTarget[i].BlendEnable != FALSE)) {
            desc.BlendState.RenderTarget[i].LogicOpEnable = FALSE;
        }
        SanitizeBlendTargetDesc(desc.BlendState.RenderTarget[i]);
    }
}

DXGI_FORMAT SanitizeVariantRtvFormat(
    ID3D12Device* device,
    DXGI_FORMAT fmt,
    DXGI_FORMAT fallbackConcrete) noexcept
{
    if (fmt == DXGI_FORMAT_UNKNOWN || static_cast<UINT>(fmt) > 191u) {
        return DXGI_FORMAT_UNKNOWN;
    }
    auto supportsRt = [device](DXGI_FORMAT candidate) noexcept -> bool {
        if (!device || candidate == DXGI_FORMAT_UNKNOWN) {
            return false;
        }
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{};
        fs.Format = candidate;
        return SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) &&
               (fs.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0;
    };
    switch (static_cast<UINT>(fmt)) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return (fallbackConcrete == DXGI_FORMAT_R32G32B32A32_FLOAT ||
                fallbackConcrete == DXGI_FORMAT_R32G32B32A32_UINT ||
                fallbackConcrete == DXGI_FORMAT_R32G32B32A32_SINT)
            ? fallbackConcrete : DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return (fallbackConcrete == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                fallbackConcrete == DXGI_FORMAT_R16G16B16A16_UNORM ||
                fallbackConcrete == DXGI_FORMAT_R16G16B16A16_UINT ||
                fallbackConcrete == DXGI_FORMAT_R16G16B16A16_SNORM ||
                fallbackConcrete == DXGI_FORMAT_R16G16B16A16_SINT)
            ? fallbackConcrete : DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return (fallbackConcrete == DXGI_FORMAT_R32G32_FLOAT ||
                fallbackConcrete == DXGI_FORMAT_R32G32_UINT ||
                fallbackConcrete == DXGI_FORMAT_R32G32_SINT)
            ? fallbackConcrete : DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return (fallbackConcrete == DXGI_FORMAT_R10G10B10A2_UNORM ||
                fallbackConcrete == DXGI_FORMAT_R10G10B10A2_UINT)
            ? fallbackConcrete : DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return (fallbackConcrete == DXGI_FORMAT_R8G8B8A8_UNORM ||
                fallbackConcrete == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                fallbackConcrete == DXGI_FORMAT_R8G8B8A8_UINT ||
                fallbackConcrete == DXGI_FORMAT_R8G8B8A8_SNORM ||
                fallbackConcrete == DXGI_FORMAT_R8G8B8A8_SINT)
            ? fallbackConcrete : DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return (fallbackConcrete == DXGI_FORMAT_R16G16_FLOAT ||
                fallbackConcrete == DXGI_FORMAT_R16G16_UNORM ||
                fallbackConcrete == DXGI_FORMAT_R16G16_UINT ||
                fallbackConcrete == DXGI_FORMAT_R16G16_SNORM ||
                fallbackConcrete == DXGI_FORMAT_R16G16_SINT)
            ? fallbackConcrete : DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS:
        return (fallbackConcrete == DXGI_FORMAT_R32_FLOAT ||
                fallbackConcrete == DXGI_FORMAT_R32_UINT ||
                fallbackConcrete == DXGI_FORMAT_R32_SINT)
            ? fallbackConcrete : DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R8G8_TYPELESS:
        return (fallbackConcrete == DXGI_FORMAT_R8G8_UNORM ||
                fallbackConcrete == DXGI_FORMAT_R8G8_UINT ||
                fallbackConcrete == DXGI_FORMAT_R8G8_SNORM ||
                fallbackConcrete == DXGI_FORMAT_R8G8_SINT)
            ? fallbackConcrete : DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R16_TYPELESS:
        return (fallbackConcrete == DXGI_FORMAT_R16_FLOAT ||
                fallbackConcrete == DXGI_FORMAT_R16_UNORM ||
                fallbackConcrete == DXGI_FORMAT_R16_UINT ||
                fallbackConcrete == DXGI_FORMAT_R16_SNORM ||
                fallbackConcrete == DXGI_FORMAT_R16_SINT)
            ? fallbackConcrete : DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R8_TYPELESS:
        return (fallbackConcrete == DXGI_FORMAT_R8_UNORM ||
                fallbackConcrete == DXGI_FORMAT_R8_UINT ||
                fallbackConcrete == DXGI_FORMAT_R8_SNORM ||
                fallbackConcrete == DXGI_FORMAT_R8_SINT)
            ? fallbackConcrete : DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return (fallbackConcrete == DXGI_FORMAT_B8G8R8A8_UNORM ||
                fallbackConcrete == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
            ? fallbackConcrete : DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        return (fallbackConcrete == DXGI_FORMAT_B8G8R8X8_UNORM ||
                fallbackConcrete == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB)
            ? fallbackConcrete : DXGI_FORMAT_B8G8R8X8_UNORM;
    case 116u: // Scarlett DXGI_FORMAT_R10G10B10_7E3_A2_FLOAT
    case 117u: // Scarlett DXGI_FORMAT_R10G10B10_6E4_A2_FLOAT
    case 189u: // Scarlett DXGI_FORMAT_R10G10B10_SNORM_A2_UNORM
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        if (supportsRt(fmt)) {
            return fmt;
        }
        return (!device || supportsRt(DXGI_FORMAT_R11G11B10_FLOAT))
            ? DXGI_FORMAT_R11G11B10_FLOAT
            : DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_B4G4R4A4_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
        return (!device || supportsRt(fmt)) ? fmt : DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        return DXGI_FORMAT_UNKNOWN;
    default:
        return fmt;
    }
}

DXGI_FORMAT SanitizeVariantDsvFormat(DXGI_FORMAT fmt) noexcept
{
    switch (static_cast<UINT>(fmt)) {
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
        return DXGI_FORMAT_D32_FLOAT;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case 118u: // Scarlett DXGI_FORMAT_D16_UNORM_S8_UINT
    case 119u: // Scarlett DXGI_FORMAT_R16_UNORM_X8_TYPELESS
    case 120u: // Scarlett DXGI_FORMAT_X16_TYPELESS_G8_UINT
        return DXGI_FORMAT_D24_UNORM_S8_UINT;
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_UNORM:
        return DXGI_FORMAT_D16_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

DXGI_SAMPLE_DESC SanitizeVariantSampleDesc(
    ID3D12Device* device,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    UINT requestedCount) noexcept
{
    UINT count = 1u;
    if (requestedCount >= 8u) {
        count = 8u;
    } else if (requestedCount >= 4u) {
        count = 4u;
    } else if (requestedCount >= 2u) {
        count = 2u;
    }
    if (count > 1u && device) {
        auto supportsAllTargets = [&](UINT candidate) noexcept -> bool {
            bool anyTarget = false;
            D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS msaa{};
            msaa.SampleCount = candidate;
            for (UINT i = 0u; i < desc.NumRenderTargets && i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
                if (desc.RTVFormats[i] == DXGI_FORMAT_UNKNOWN) {
                    continue;
                }
                anyTarget = true;
                msaa.Format = desc.RTVFormats[i];
                msaa.NumQualityLevels = 0u;
                if (FAILED(device->CheckFeatureSupport(
                        D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &msaa, sizeof(msaa))) ||
                    msaa.NumQualityLevels == 0u) {
                    return false;
                }
            }
            if (desc.DSVFormat != DXGI_FORMAT_UNKNOWN) {
                anyTarget = true;
                msaa.Format = desc.DSVFormat;
                msaa.NumQualityLevels = 0u;
                if (FAILED(device->CheckFeatureSupport(
                        D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &msaa, sizeof(msaa))) ||
                    msaa.NumQualityLevels == 0u) {
                    return false;
                }
            }
            return anyTarget;
        };
        while (count > 1u && !supportsAllTargets(count)) {
            count /= 2u;
        }
    }
    return {count, 0u};
}

void SanitizeVariantGraphicsDesc(
    ID3D12Device* device,
    D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    const GraphicsTargetSignature& targetSig,
    GraphicsDepthStencilState& depthStencil) noexcept
{
    const DXGI_FORMAT baseDsvFormat = desc.DSVFormat;
    std::array<DXGI_FORMAT, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> baseRtvFormats{};
    std::copy_n(desc.RTVFormats, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT, baseRtvFormats.begin());
    const UINT nRt = (std::min)(
        targetSig.numRtvs, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    desc.NumRenderTargets = nRt;
    for (UINT i = 0u; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        desc.RTVFormats[i] = (i < nRt)
            ? SanitizeVariantRtvFormat(device, targetSig.rtvFormats[i], baseRtvFormats[i])
            : DXGI_FORMAT_UNKNOWN;
    }
    // Preserve depthless base pipelines as depthless even if an unrelated DSV
    // happens to remain bound during an RTV format mismatch, so stale console
    // depth-stencil state cannot unexpectedly activate.
    desc.DSVFormat = (baseDsvFormat == DXGI_FORMAT_UNKNOWN)
        ? DXGI_FORMAT_UNKNOWN
        : SanitizeVariantDsvFormat(targetSig.dsvFormat);
    desc.SampleDesc = SanitizeVariantSampleDesc(device, desc, targetSig.sampleCount);
    if (targetSig.sampleMaskOverride) {
        desc.SampleMask = *targetSig.sampleMaskOverride;
    }
    SanitizeCommonGraphicsFixedState(desc, depthStencil);
}

void SanitizeBaseGraphicsDesc(
    ID3D12Device* device,
    D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    GraphicsDepthStencilState& depthStencil) noexcept
{
    const UINT baseRtCount = (std::min)(
        desc.NumRenderTargets, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    desc.NumRenderTargets = baseRtCount;
    for (UINT i = 0u; i < baseRtCount; ++i) {
        if (desc.RTVFormats[i] != DXGI_FORMAT_UNKNOWN) {
            desc.RTVFormats[i] = SanitizeVariantRtvFormat(
                device, desc.RTVFormats[i], desc.RTVFormats[i]);
        }
    }
    if (desc.DSVFormat != DXGI_FORMAT_UNKNOWN) {
        desc.DSVFormat = SanitizeVariantDsvFormat(desc.DSVFormat);
    }
    desc.SampleDesc = SanitizeVariantSampleDesc(
        device, desc, desc.SampleDesc.Count ? desc.SampleDesc.Count : 1u);
    SanitizeCommonGraphicsFixedState(desc, depthStencil);
}

struct GraphicsTemplateStore {
    static constexpr size_t kShardCount = 32u;
    static constexpr size_t kMaxTemplatesPerShard = 256u; // 8,192 total templates across 32 shards.

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
    struct alignas(64) TemplateShard {
        mutable std::shared_mutex mutex;
        std::unordered_map<
            GraphicsTemplateKey,
            std::shared_ptr<const cache::PackCache::PreparedGraphicsTemplate>,
            GraphicsTemplateKeyHash>
            entries;
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif
    std::array<TemplateShard, kShardCount> shards;
    std::atomic<uint64_t> lastUseMs{0ull};
    std::atomic<uint64_t> lastUseFrame3d{0ull};

    std::shared_ptr<const cache::PackCache::PreparedGraphicsTemplate> GetOrPrepareTemplate(
        ID3D12Device* device,
        const cache::PackCache& pack,
        const LazyGraphicsPsoSpec& spec) noexcept
    try
    {
        if (!device || !spec.primaryEntry) {
            return nullptr;
        }
        lastUseMs.store(cache::CurrentPsoLruClockMs(), std::memory_order_relaxed);
        lastUseFrame3d.store(cache::CurrentPsoLruFrame3d(), std::memory_order_relaxed);
        const GraphicsTemplateKey key{device, spec.primaryEntry, spec.psEntry, spec.isMesh};
        const size_t shardIdx = GraphicsTemplateKeyHash{}(key) % kShardCount;
        auto& shard = shards[shardIdx];
        {
            std::shared_lock lock(shard.mutex);
            const auto it = shard.entries.find(key);
            if (it != shard.entries.end()) {
                return it->second;
            }
        }
        // Misses are serialized only within one of 32 shards. Recheck before
        // reading DXIL or synthesizing a native root: concurrent first binds
        // of the same shader pair must not create duplicate native objects.
        std::unique_lock lock(shard.mutex);
        if (const auto it = shard.entries.find(key); it != shard.entries.end()) {
            return it->second;
        }
        cache::PackCache::PreparedGraphicsTemplate raw{};
        const HRESULT hr = pack.PrepareGraphicsTemplateFromEntries(
            device, *spec.primaryEntry, spec.psEntry, spec.isMesh, raw);
        if (hr != S_OK || !raw.translatedRoot || !raw.basePlanTemplate ||
            raw.primaryDxil.empty() || (spec.psEntry && raw.psDxil.empty())) {
            return nullptr;
        }
        auto candidate = std::make_shared<const cache::PackCache::PreparedGraphicsTemplate>(std::move(raw));
        if (shard.entries.size() >= kMaxTemplatesPerShard) {
            shard.entries.clear();
        }
        const auto [it, inserted] = shard.entries.try_emplace(key, std::move(candidate));
        return it->second;
    }
    catch (...) {
        return nullptr;
    }

    void Clear() noexcept
    {
        for (auto& shard : shards) {
            std::unique_lock lock(shard.mutex);
            shard.entries.clear();
        }
    }

    void TrimIfIdle(
        uint64_t nowMs,
        uint64_t idleThresholdMs,
        uint64_t curFrame3d,
        uint64_t idleThresholdFrames,
        bool force) noexcept
    {
        if (!force) {
            if (idleThresholdFrames > 0ull) {
                if (curFrame3d == 0ull) {
                    return;
                }
                const uint64_t usedFrame = lastUseFrame3d.load(std::memory_order_relaxed);
                if (curFrame3d < usedFrame || (curFrame3d - usedFrame) < idleThresholdFrames) {
                    return;
                }
            }
            const uint64_t used = lastUseMs.load(std::memory_order_relaxed);
            if (used == 0ull || nowMs < used || (nowMs - used) < idleThresholdMs) {
                return;
            }
        }
        bool anyCleared = false;
        for (auto& shard : shards) {
            std::unique_lock lock(shard.mutex);
            if (!shard.entries.empty()) {
                shard.entries.clear();
                anyCleared = true;
            }
        }
        if (anyCleared) {
            lastUseMs.store(0ull, std::memory_order_relaxed);
        }
    }
};

// Canonical prepared inputs shared across all graphics/mesh PSO build paths
// (lazy first-bind, target/color-space/rectlist variants, runtime prewarm,
// and isolated host prewarm).
struct PreparedGraphicsPso {
    bool isMesh = false;
    bool hasPs = false;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    GraphicsDepthStencilState depthStencil;
    ComPtr<ID3D12RootSignature> rootSignature;
    std::shared_ptr<const LazyGraphicsPsoSpec> specOwner;
    std::shared_ptr<const cache::PackCache::PreparedGraphicsTemplate> tmpl;
    std::shared_ptr<const cache::TranslatedGraphicsPlan> plan;
    std::shared_ptr<const RectListGsBlob> rectListGs;
    bool isRectListVariant = false;
    uint64_t rectListGsSignatureHash = 0ull;
    std::wstring cacheKey;
    uint64_t descFingerprint = 0ull;
    bool templateMissing = false;
};

const char* SelectLazyGraphicsContextTag(const PreparedGraphicsPso& prepared) noexcept
{
    if (prepared.isRectListVariant) {
        return prepared.depthStencil.RequiresStream()
            ? "LazyTranslatedGraphicsRectListStreamPso"
            : "LazyTranslatedGraphicsRectListPso";
    }
    return (prepared.isMesh || prepared.depthStencil.RequiresStream())
        ? "LazyTranslatedGraphicsStreamPso"
        : "LazyTranslatedGraphicsPso";
}

HRESULT CreateTerrainProbePipeline(ID3D12Device* device, const PreparedGraphicsPso& prepared,
                                   uint64_t packFingerprint, UINT64 shader,
                                   ComPtr<ID3D12PipelineState>& sibling) noexcept
{
    using namespace terrain_mesh_gpu_capture;
    if (!device || !prepared.isMesh || !MatchesShader(shader) || packFingerprint != kPackFingerprint) {
        return E_INVALIDARG;
    }
    const auto diagnostic = DiagnosticBytecode(shader, prepared.desc.VS);
    if (!diagnostic.BytecodeLength) return E_INVALIDARG;
    auto desc = prepared.desc;
    desc.VS = diagnostic;
    desc.CachedPSO = {};
    // Use the actual resolved graphics state and root in both the host validation
    // and the game's private sibling. Never store the sibling in the PSO library.
    return CreateNativeGraphicsPso(device, true, prepared.hasPs,
        desc, prepared.depthStencil, sibling, {}, "TerrainMeshGpuCapture");
}

MaterializedGraphicsPso BuildMaterializedGraphicsPso(
    const PreparedGraphicsPso& prepared,
    uint64_t packFingerprint,
    ComPtr<ID3D12PipelineState> built,
    bool loadedFromCache,
    bool loadedFromDedup) noexcept
{
    using namespace terrain_mesh_gpu_capture;
    if (built && prepared.isMesh && prepared.plan && prepared.specOwner && (SnapshotEnabled() || Enabled())) {
        const auto shader = ShaderPrefix(prepared.plan->primarySha256.data());
        if (MatchesShader(shader)) {
            PsoIdentity identity{prepared.descFingerprint};
            try {
                std::vector<uint8_t> bytes;
                if (EncodeGraphicsWarmState(*prepared.specOwner, *prepared.plan, prepared.desc, prepared.depthStencil,
                        prepared.isRectListVariant, prepared.rectListGsSignatureHash, bytes)) {
                    identity.warmRecordSha = ComputeSha256Array(bytes.data(), bytes.size());
                }
                if (Enabled()) {
                    ComPtr<ID3D12Device> device;
                    identity.siblingStatus = built->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
                    if (SUCCEEDED(identity.siblingStatus)) {
                        ComPtr<ID3D12PipelineState> sibling;
                        identity.siblingStatus =
                            CreateTerrainProbePipeline(device.Get(), prepared, packFingerprint, shader, sibling);
                        if (SUCCEEDED(identity.siblingStatus)) {
                            identity.siblingStatus = sibling
                                ? built->SetPrivateDataInterface(kSiblingGuid, sibling.Get()) : E_UNEXPECTED;
                        }
                    }
                }
            } catch (...) {
                identity.siblingStatus = E_FAIL;
            }
            (void)built->SetPrivateData(kPsoIdentityGuid, sizeof(identity), &identity);
        }
    }
    MaterializedGraphicsPso mat{};
    mat.pipeline = std::move(built);
    mat.rootSignature = prepared.rootSignature;
    mat.plan = prepared.plan;
    mat.loadedFromCache = loadedFromCache;
    mat.loadedFromDedup = loadedFromDedup;
    mat.isRectListVariant = prepared.isRectListVariant;
    mat.rectListGsSignatureHash = prepared.rectListGsSignatureHash;
    return mat;
}

// Canonical Phase 1 (Prepare) shared by lazy first-bind and graphics variants.
// When baseRoot/basePlan are supplied, reuses the base overlay's root signature
// and plan (target/color-space/rectlist variant); otherwise uses template defaults.
HRESULT PrepareGraphicsPsoFromSpec(
    ID3D12Device* device,
    const cache::PackCache& pack,
    GraphicsTemplateStore* templateStore,
    const std::shared_ptr<const LazyGraphicsPsoSpec>& spec,
    ID3D12RootSignature* baseRoot,
    const cache::TranslatedGraphicsPlan* basePlan,
    const GraphicsTargetSignature* targetSignature,
    bool forceRectList,
    const cache::TranslatedPipelineLibrary* library,
    PreparedGraphicsPso& outPrepared) noexcept
try
{
    outPrepared = {};
    if (!device || !spec || !spec->primaryEntry || !pack.IsLoaded()) {
        return E_INVALIDARG;
    }
    if (forceRectList && spec->isMesh) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    auto tmpl = templateStore
        ? templateStore->GetOrPrepareTemplate(device, pack, *spec)
        : nullptr;
    if (!tmpl || tmpl->primaryDxil.empty() || (spec->psEntry && tmpl->psDxil.empty()) ||
        (!baseRoot && !tmpl->translatedRoot) || (!basePlan && !tmpl->basePlanTemplate)) {
        outPrepared.templateMissing = true;
        return E_FAIL;
    }

    outPrepared.isMesh = spec->isMesh;
    outPrepared.hasPs = (spec->psEntry != nullptr);
    outPrepared.specOwner = spec;
    outPrepared.tmpl = std::move(tmpl);
    outPrepared.rootSignature = baseRoot ? baseRoot : outPrepared.tmpl->translatedRoot.Get();
    outPrepared.desc = spec->desc;
    outPrepared.depthStencil = spec->depthStencil;
    if (!spec->isMesh && !spec->inputElements.empty()) {
        outPrepared.desc.InputLayout = {
            spec->inputElements.data(),
            static_cast<UINT>(spec->inputElements.size())};
    } else {
        outPrepared.desc.InputLayout = {};
    }
    if (targetSignature) {
        SanitizeVariantGraphicsDesc(
            device, outPrepared.desc, *targetSignature, outPrepared.depthStencil);
    } else {
        SanitizeBaseGraphicsDesc(device, outPrepared.desc, outPrepared.depthStencil);
    }
    outPrepared.desc.pRootSignature = outPrepared.rootSignature.Get();
    outPrepared.desc.VS = {
        outPrepared.tmpl->primaryDxil.data(), outPrepared.tmpl->primaryDxil.size()};
    outPrepared.desc.PS = spec->psEntry
        ? D3D12_SHADER_BYTECODE{
              outPrepared.tmpl->psDxil.data(), outPrepared.tmpl->psDxil.size()}
        : D3D12_SHADER_BYTECODE{};
    outPrepared.desc.GS = {};
    if (spec->isMesh) {
        outPrepared.desc.PrimitiveTopologyType = cache::detail::ResolveMeshOutputTopologyType(
            outPrepared.tmpl->primaryDxil, outPrepared.desc.PrimitiveTopologyType);
    } else {
        outPrepared.desc.PrimitiveTopologyType = cache::detail::SanitizeGraphicsPrimitiveTopologyType(
            outPrepared.desc.PrimitiveTopologyType);
    }

    const bool wantRectList = !spec->isMesh &&
        (forceRectList || spec->isRectList ||
         IsXboxRectListTopologyType(spec->desc.PrimitiveTopologyType));
    if (wantRectList) {
        if (!AttachRectListGs(
                pack, *spec, *outPrepared.tmpl, outPrepared.desc, outPrepared.rectListGs)) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        outPrepared.isRectListVariant = true;
        outPrepared.rectListGsSignatureHash = outPrepared.rectListGs->signatureHash;
    }

    const auto& srcPlan = basePlan ? *basePlan : *outPrepared.tmpl->basePlanTemplate;
    outPrepared.plan = cache::PackCache::CloneGraphicsPlanWithFixedState(
        srcPlan, outPrepared.desc, spec->isMesh);
    if (!outPrepared.plan) {
        return E_OUTOFMEMORY;
    }

    outPrepared.descFingerprint = ComputeGraphicsDescFingerprint(
        outPrepared.isMesh, outPrepared.hasPs, outPrepared.desc, outPrepared.depthStencil);
    RecordGraphicsWarmState(
        library, pack, *spec, *outPrepared.plan, outPrepared.desc, outPrepared.depthStencil,
        outPrepared.isRectListVariant, outPrepared.rectListGsSignatureHash);
    outPrepared.cacheKey = BuildGraphicsPsoCacheKey(
        *outPrepared.plan, outPrepared.desc, outPrepared.depthStencil,
        outPrepared.isRectListVariant, outPrepared.rectListGsSignatureHash,
        outPrepared.rootSignature.Get(), library);
    return S_OK;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

// Canonical Phase 2 (TryLoad) shared across all graphics/mesh PSO build paths.
// Returns S_OK on 128-way dedup or on-disk .psolib hit, S_FALSE on miss.
HRESULT TryLoadPreparedGraphicsPso(
    cache::TranslatedPipelineLibrary* library,
    const PreparedGraphicsPso& prepared,
    ComPtr<ID3D12PipelineState>& outPso,
    bool& outFromDedup,
    uint64_t* outLoadUs = nullptr) noexcept
{
    outPso.Reset();
    outFromDedup = false;
    if (outLoadUs) {
        *outLoadUs = 0ull;
    }
    if (!library || FAILED(library->Status()) || prepared.cacheKey.empty() ||
        !prepared.rootSignature || !prepared.desc.VS.pShaderBytecode ||
        prepared.desc.VS.BytecodeLength == 0u) {
        return S_FALSE;
    }
    const auto loadBegin = std::chrono::steady_clock::now();
    HRESULT hr = E_FAIL;
    if (prepared.isMesh || prepared.depthStencil.RequiresStream()) {
        alignas(void*) std::array<std::byte, 1024u> storage{};
        const auto stream = BuildGraphicsPipelineStream(
            prepared.isMesh, prepared.hasPs, prepared.desc, storage, prepared.depthStencil);
        hr = library->TryLoadPipeline(
            prepared.cacheKey.c_str(), stream,
            IID_PPV_ARGS(outPso.GetAddressOf()), &outFromDedup);
    } else {
        hr = library->TryLoadGraphics(
            prepared.cacheKey.c_str(), prepared.desc,
            IID_PPV_ARGS(outPso.GetAddressOf()), &outFromDedup);
    }
    if (outLoadUs) {
        *outLoadUs = cache::pso_internal::ElapsedUs(loadBegin);
    }
    if (SUCCEEDED(hr) && outPso) {
        return S_OK;
    }
    outPso.Reset();
    outFromDedup = false;
    return S_FALSE;
}

// Canonical Phase 3 (CompileAndStore) shared across all graphics/mesh PSO paths.
// Stores under prepared.cacheKey with its descriptor fingerprint and notifies
// ActiveCompileOutcome::storedLibrary so the scheduler never falls back to
// storing under synthetic prewarm job keys.
HRESULT CompileAndStorePreparedGraphicsPso(
    ID3D12Device* device,
    cache::TranslatedPipelineLibrary* library,
    const PreparedGraphicsPso& prepared,
    const LazyGraphicsPsoMaterializer::FatalHrCallback& onFatalHr,
    const char* contextTag,
    ComPtr<ID3D12PipelineState>& outPso,
    uint64_t* outCompileUs = nullptr) noexcept
{
    outPso.Reset();
    if (outCompileUs) {
        *outCompileUs = 0ull;
    }
    if (!device || !prepared.rootSignature || !prepared.desc.VS.pShaderBytecode ||
        prepared.desc.VS.BytecodeLength == 0u) {
        return E_INVALIDARG;
    }
    const auto compileBegin = std::chrono::steady_clock::now();
    const HRESULT hr = CreateNativeGraphicsPso(
        device, prepared.isMesh, prepared.hasPs, prepared.desc,
        prepared.depthStencil, outPso, onFatalHr, contextTag);
    if (outCompileUs) {
        *outCompileUs = cache::pso_internal::ElapsedUs(compileBegin);
    }
    if (FAILED(hr) || !outPso) {
        outPso.Reset();
        return FAILED(hr) ? hr : E_FAIL;
    }
    if (library && !prepared.cacheKey.empty()) {
        (void)library->StorePipelineWithFingerprint(
            prepared.cacheKey.c_str(), outPso.Get(), prepared.descFingerprint);
        if (cache::pso_internal::g_activeCompileOutcome) {
            cache::pso_internal::g_activeCompileOutcome->storedLibrary = library;
        }
    }
    return S_OK;
}

// Canonical Phase 4 (Publish) helper shared by lazy first-bind inline warm hit,
// AsyncPsoCompiler::SubmitPhased completion, and direct no-compiler fallback.
void PublishLazyGraphicsOutcome(
    const PreparedGraphicsPso& prepared,
    const cache::PackCache& pack,
    cache::TranslatedPipelineLibrary* library,
    const LazyGraphicsPsoMaterializer::PublishCallback& publish,
    HRESULT hr,
    ComPtr<ID3D12PipelineState> built,
    bool loadedFromCache,
    bool loadedFromDedup)
{
    if (SUCCEEDED(hr) && built) {
        if (publish) {
            publish(S_OK, BuildMaterializedGraphicsPso(
                prepared, pack.PackFingerprint(), std::move(built), loadedFromCache, loadedFromDedup));
        }
        pack.NoteExternalGraphicsPsoResult(prepared.isMesh, true, loadedFromCache);
        pack.NoteLazyMaterialized(loadedFromCache, loadedFromDedup);
        if (library) {
            library->NoteLazyMaterialized(loadedFromCache, loadedFromDedup);
        }
        return;
    }
    const HRESULT effectiveHr = FAILED(hr) ? hr : E_FAIL;
    // Transient OOM/abort/shutdown failures must not inflate terminal failure
    // telemetry, while still notifying the caller slot to clear in-flight state
    // and retry once memory recovers.
    if (!cache::IsRetryablePsoCompileFailure(effectiveHr)) {
        pack.NoteExternalGraphicsPsoResult(prepared.isMesh, false, false);
    }
    if (publish) {
        publish(effectiveHr, MaterializedGraphicsPso{});
    }
}

bool IsStaleGraphicsReplayReadHr(HRESULT hr) noexcept
{
    return hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) ||
           hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ||
           hr == E_INVALIDARG;
}

bool IsStaleGraphicsReplayBindHr(HRESULT hr) noexcept
{
    return hr == HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH) ||
           hr == DXGI_ERROR_UNSUPPORTED;
}

void RecordKnownGraphicsPrewarmOutcome(
    cache::TranslatedPipelineLibrary* library,
    uint64_t jobKey,
    HRESULT result,
    bool hasPso,
    bool staleRecord) noexcept
{
    g_gfxPrewarmOutstanding.fetch_sub(1u, std::memory_order_relaxed);
    if (SUCCEEDED(result) && hasPso) {
        g_gfxPrewarmReady.fetch_add(1u, std::memory_order_relaxed);
    } else if (cache::IsRetryablePsoCompileFailure(result)) {
        g_gfxPrewarmCancelled.fetch_add(1u, std::memory_order_relaxed);
    } else if (staleRecord) {
        g_gfxPrewarmStale.fetch_add(1u, std::memory_order_relaxed);
    } else {
        g_gfxPrewarmFailed.fetch_add(1u, std::memory_order_relaxed);
    }
    if (library) {
        library->NotePrewarmCompleted();
    }
    sync_diag::Note(sync_diag::GfxPrewarmReady, jobKey, static_cast<uint32_t>(result), hasPso);
}

} // namespace

struct LazyGraphicsPsoMaterializer::Impl {
    std::shared_ptr<GraphicsTemplateStore> templateStore = std::make_shared<GraphicsTemplateStore>();
    std::jthread knownPrewarm;

    struct InFlightVariantKey {
        ID3D12Device* device = nullptr;
        ID3D12RootSignature* root = nullptr;
        uint64_t descFingerprint = 0ull;
        std::wstring cacheKey;

        bool operator==(const InFlightVariantKey& other) const noexcept = default;
    };

    struct InFlightVariantKeyHash {
        size_t operator()(const InFlightVariantKey& k) const noexcept
        {
            uint64_t h = 14695981039346656037ull;
            const uintptr_t d = reinterpret_cast<uintptr_t>(k.device);
            const uintptr_t r = reinterpret_cast<uintptr_t>(k.root);
            h = cache::detail::Fnv1a64Update(h, &d, sizeof(d));
            h = cache::detail::Fnv1a64Update(h, &r, sizeof(r));
            h = cache::detail::Fnv1a64Update(h, &k.descFingerprint, sizeof(k.descFingerprint));
            if (!k.cacheKey.empty()) {
                h = cache::detail::Fnv1a64Update(
                    h, k.cacheKey.data(), k.cacheKey.size() * sizeof(wchar_t));
            }
            return static_cast<size_t>(h);
        }
    };

    struct InFlightVariant {
        std::mutex doneMutex;
        std::condition_variable doneCv;
        bool finished = false;
        HRESULT hr = E_FAIL;
        ComPtr<ID3D12PipelineState> pso;
    };

    std::mutex inFlightVariantMutex;
    std::unordered_map<
        InFlightVariantKey,
        std::shared_ptr<InFlightVariant>,
        InFlightVariantKeyHash>
        inFlightVariants;

    HRESULT MaterializeVariant(
        ID3D12Device* device,
        const cache::PackCache& pack,
        const std::shared_ptr<cache::TranslatedPipelineLibrary>& library,
        const std::shared_ptr<const LazyGraphicsPsoSpec>& spec,
        ID3D12RootSignature* baseRoot,
        const cache::TranslatedGraphicsPlan& basePlan,
        const GraphicsTargetSignature* targetSignature,
        bool forceRectList,
        MaterializedGraphicsPso& outVariant,
        FatalHrCallback onFatalHr) noexcept
    try
    {
        outVariant = {};
        if (!device || !spec || !spec->primaryEntry || !baseRoot || !pack.IsLoaded()) {
            return E_INVALIDARG;
        }
        if (forceRectList && spec->isMesh) {
            return DXGI_ERROR_UNSUPPORTED;
        }

        PreparedGraphicsPso prepared{};
        bool coalescedWait = false;
        cache::PsoBuildPhaseCallbacks phases{};
        phases.prepare = [&](cache::TranslatedPipelineLibrary* activeLib) -> HRESULT {
            return PrepareGraphicsPsoFromSpec(
                device, pack, templateStore.get(), spec,
                baseRoot, &basePlan, targetSignature, forceRectList,
                activeLib, prepared);
        };
        phases.tryLoad = [&](cache::TranslatedPipelineLibrary* activeLib,
                             ComPtr<ID3D12PipelineState>& outPso,
                             bool& outFromDedup) -> HRESULT {
            return TryLoadPreparedGraphicsPso(activeLib, prepared, outPso, outFromDedup);
        };
        phases.compileAndStore = [&](cache::TranslatedPipelineLibrary* activeLib,
                                     ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
            const bool screenPassPriority =
                IsScreenPassPriorityDesc(spec->isMesh, spec->inputElements.size(), spec->desc) ||
                IsScreenPassPriorityDesc(spec->isMesh, spec->inputElements.size(), prepared.desc);
            (void)cache::RemainingFramePsoWaitBudgetUs(screenPassPriority);
            const auto compileStart = std::chrono::steady_clock::now();

            InFlightVariantKey inFlightKey{
                device, baseRoot, prepared.descFingerprint, prepared.cacheKey};
            std::shared_ptr<InFlightVariant> job;
            bool isLeader = false;
            {
                const std::lock_guard lock(inFlightVariantMutex);
                const auto it = inFlightVariants.find(inFlightKey);
                if (it != inFlightVariants.end()) {
                    job = it->second;
                } else {
                    job = std::make_shared<InFlightVariant>();
                    inFlightVariants.emplace(inFlightKey, job);
                    isLeader = true;
                }
            }

            HRESULT hr = E_FAIL;
            if (isLeader) {
                struct InFlightFinalizer {
                    LazyGraphicsPsoMaterializer::Impl* owner = nullptr;
                    const InFlightVariantKey* key = nullptr;
                    std::shared_ptr<InFlightVariant> inFlightJob;
                    HRESULT resultHr = E_FAIL;
                    ComPtr<ID3D12PipelineState> resultPso;
                    bool committed = false;

                    void Commit() noexcept
                    {
                        if (committed || !owner || !key || !inFlightJob) {
                            return;
                        }
                        committed = true;
                        {
                            const std::lock_guard mapLock(owner->inFlightVariantMutex);
                            const auto it = owner->inFlightVariants.find(*key);
                            if (it != owner->inFlightVariants.end() && it->second == inFlightJob) {
                                owner->inFlightVariants.erase(it);
                            }
                        }
                        {
                            const std::lock_guard doneLock(inFlightJob->doneMutex);
                            inFlightJob->hr = resultHr;
                            inFlightJob->pso = resultPso;
                            inFlightJob->finished = true;
                        }
                        inFlightJob->doneCv.notify_all();
                    }

                    ~InFlightFinalizer() { Commit(); }
                };
                InFlightFinalizer finalizer{this, &inFlightKey, job, E_FAIL, {}, false};

                // Recheck cache under leader ownership in case a concurrent builder
                // completed between Phase 2 TryLoad and acquiring the in-flight slot.
                bool recheckDedup = false;
                if (TryLoadPreparedGraphicsPso(activeLib, prepared, outPso, recheckDedup) == S_OK &&
                    outPso) {
                    hr = S_OK;
                    if (cache::pso_internal::g_activeCompileOutcome) {
                        cache::pso_internal::g_activeCompileOutcome->resolvedFromCache = true;
                        cache::pso_internal::g_activeCompileOutcome->resolvedFromDedup = recheckDedup;
                    }
                } else {
                    outPso.Reset();
                    const char* contextTag = prepared.isRectListVariant
                        ? "TranslatedGraphicsRectListPso"
                        : "TranslatedGraphicsVariantPso";
                    hr = CompileAndStorePreparedGraphicsPso(
                        device, activeLib, prepared, onFatalHr, contextTag, outPso);
                }
                finalizer.resultHr = (SUCCEEDED(hr) && outPso) ? S_OK : (FAILED(hr) ? hr : E_FAIL);
                finalizer.resultPso = outPso;
                finalizer.Commit();
            } else {
                coalescedWait = true;
                std::unique_lock doneLock(job->doneMutex);
                job->doneCv.wait(doneLock, [&] { return job->finished; });
                hr = job->hr;
                outPso = job->pso;
                if (SUCCEEDED(hr) && outPso && cache::pso_internal::g_activeCompileOutcome) {
                    // Coalesced waiter reused the leader's compile result; avoid
                    // double-recording coldCompileTiming for the waiter.
                    cache::pso_internal::g_activeCompileOutcome->resolvedFromCache = true;
                }
            }

            const uint64_t elapsedUs = cache::pso_internal::ElapsedUs(compileStart);
            if (elapsedUs > 0ull) {
                cache::ConsumeFramePsoWaitBudgetUs(elapsedUs, screenPassPriority);
            }
            if (FAILED(hr) || !outPso) {
                outPso.Reset();
                return FAILED(hr) ? hr : E_FAIL;
            }
            return S_OK;
        };
        phases.publish = [&](HRESULT hr, ComPtr<ID3D12PipelineState> built,
                             bool loadedFromCache, bool loadedFromDedup) {
            if (FAILED(hr) || !built) {
                return;
            }
            const bool effectiveCacheHit = loadedFromCache || coalescedWait;
            pack.NoteExternalGraphicsPsoResult(prepared.isMesh, true, effectiveCacheHit);
            pack.NoteLazyMaterialized(effectiveCacheHit, loadedFromDedup);
            if (library) {
                library->NoteLazyMaterialized(effectiveCacheHit, loadedFromDedup);
            }
            outVariant = BuildMaterializedGraphicsPso(
                prepared, pack.PackFingerprint(), std::move(built), effectiveCacheHit, loadedFromDedup);
        };

        const HRESULT execHr = cache::ExecutePsoBuildPhasesSync(
            library.get(), phases, /*inspectOnly=*/false);
        if (prepared.templateMissing) {
            return S_FALSE;
        }
        return execHr;
    }
    catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    catch (...) {
        return E_FAIL;
    }
};

LazyGraphicsPsoMaterializer::LazyGraphicsPsoMaterializer()
    : impl_(std::make_unique<Impl>())
{
}

LazyGraphicsPsoMaterializer::~LazyGraphicsPsoMaterializer()
{
    StopKnownPrewarm();
}

HRESULT LazyGraphicsPsoMaterializer::MaterializeOnFirstBind(
    ID3D12Device* device,
    const cache::PackCache& pack,
    const std::shared_ptr<cache::TranslatedPipelineLibrary>& library,
    const std::shared_ptr<cache::AsyncPsoCompiler>& compiler,
    const std::shared_ptr<const LazyGraphicsPsoSpec>& spec,
    PublishCallback publish,
    bool syncOnMiss,
    FatalHrCallback onFatalHr,
    PendingKeyCallback onPendingKey) noexcept
try
{
    if (!device || !spec || !spec->primaryEntry || !pack.IsLoaded()) {
        return E_INVALIDARG;
    }

    auto prepared = std::make_shared<PreparedGraphicsPso>();
    auto preparePhase = [this, device, &pack, spec, prepared](
                            cache::TranslatedPipelineLibrary* activeLib) -> HRESULT {
        const HRESULT prepHr = PrepareGraphicsPsoFromSpec(
            device, pack, impl_->templateStore.get(), spec,
            /*baseRoot=*/nullptr, /*basePlan=*/nullptr, /*targetSignature=*/nullptr,
            /*forceRectList=*/false, activeLib, *prepared);
        if (FAILED(prepHr) && prepHr != DXGI_ERROR_UNSUPPORTED) {
            pack.NoteGfxSchedRejectPrep();
        }
        return prepHr;
    };

    if (!compiler) {
        // Direct 4-phase fallback when no AsyncPsoCompiler is attached.
        cache::PsoBuildPhaseCallbacks directPhases{};
        directPhases.prepare = std::move(preparePhase);
        directPhases.tryLoad = [prepared](
                                   cache::TranslatedPipelineLibrary* activeLib,
                                   ComPtr<ID3D12PipelineState>& outPso,
                                   bool& outFromDedup) -> HRESULT {
            return TryLoadPreparedGraphicsPso(activeLib, *prepared, outPso, outFromDedup);
        };
        directPhases.compileAndStore = [device, spec, prepared, onFatalHr](
                                           cache::TranslatedPipelineLibrary* activeLib,
                                           ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
            const bool screenPass = IsScreenPassPriorityDesc(
                spec->isMesh, spec->inputElements.size(), prepared->desc);
            (void)cache::RemainingFramePsoWaitBudgetUs(screenPass);
            uint64_t compileUs = 0ull;
            const HRESULT hr = CompileAndStorePreparedGraphicsPso(
                device, activeLib, *prepared, onFatalHr,
                SelectLazyGraphicsContextTag(*prepared), outPso, &compileUs);
            if (compileUs > 0ull) {
                cache::ConsumeFramePsoWaitBudgetUs(compileUs, screenPass);
            }
            return hr;
        };
        directPhases.publish = [prepared, &pack, library, publishCb = std::move(publish)](
                                   HRESULT hr, ComPtr<ID3D12PipelineState> built,
                                   bool loadedFromCache, bool loadedFromDedup) {
            // Preserve prep-rejection contract: only publish once Phase 1 prepared a key.
            if (prepared->cacheKey.empty()) {
                return;
            }
            PublishLazyGraphicsOutcome(
                *prepared, pack, library.get(), publishCb,
                hr, std::move(built), loadedFromCache, loadedFromDedup);
        };
        return cache::ExecutePsoBuildPhasesSync(
            library.get(), directPhases, /*inspectOnly=*/false);
    }

    // Fast inline path via canonical 4-phase inspectOnly execution: prepares once
    // and checks 128-shard in-memory dedup -> disk PipelineLibrary (<1ms) so warm
    // hits publish immediately without dropping the first draw.
    cache::PsoBuildPhaseCallbacks inspectPhases{};
    inspectPhases.prepare = std::move(preparePhase);
    inspectPhases.tryLoad = [prepared](
                                cache::TranslatedPipelineLibrary* activeLib,
                                ComPtr<ID3D12PipelineState>& outPso,
                                bool& outFromDedup) -> HRESULT {
        return TryLoadPreparedGraphicsPso(activeLib, *prepared, outPso, outFromDedup);
    };
    inspectPhases.publish = [prepared, &pack, library, &publish](
                                HRESULT hr, ComPtr<ID3D12PipelineState> built,
                                bool loadedFromCache, bool loadedFromDedup) {
        if (hr == S_OK && built) {
            PublishLazyGraphicsOutcome(
                *prepared, pack, library.get(), publish,
                S_OK, std::move(built), loadedFromCache, loadedFromDedup);
        }
    };
    const HRESULT warmHr = cache::ExecutePsoBuildPhasesSync(
        library.get(), inspectPhases, /*inspectOnly=*/true);
    if (warmHr == S_OK || FAILED(warmHr)) {
        return warmHr;
    }

    // Cold miss path: route through AsyncPsoCompiler::SubmitPhased (high/normal
    // priority async by default, or sync=true inline coalesced when syncOnMiss).
    const uint64_t jobKey = cache::detail::Fnv1a64Update(
        14695981039346656037ull,
        prepared->cacheKey.data(), prepared->cacheKey.size() * sizeof(wchar_t));
    const bool screenPassPriority = IsScreenPassPriorityDesc(
        spec->isMesh, spec->inputElements.size(), prepared->desc);
    const bool criticalDemand = onPendingKey && onPendingKey(prepared->cacheKey);
    // Actual draw demand already has a bounded outer wait. The worker
    // submission must not spend a second frame-budget wait inside it.
    uint32_t waitTimeoutMs = 0u;
    if (!syncOnMiss && !criticalDemand) {
        const uint64_t remUs = cache::RemainingFramePsoWaitBudgetUs(screenPassPriority);
        if (remUs > 0ull) {
            const uint64_t remMs = (remUs + 999ull) / 1000ull;
            waitTimeoutMs = remMs > 30000ull ? 30000u : static_cast<uint32_t>(remMs);
            if (!screenPassPriority) {
                // Keep speculative bind waits short so demanded draws retain frame budget.
                constexpr uint32_t kMaxSingleNormalGfxWaitMs = 5u;
                waitTimeoutMs = (std::min)(waitTimeoutMs, kMaxSingleNormalGfxWaitMs);
            }
        }
    }
    const bool isHighPriority = screenPassPriority || criticalDemand;
    sync_diag::Note(sync_diag::GfxQueue, jobKey, spec->isMesh, isHighPriority,
        prepared->tmpl->primaryDxil.size(), prepared->tmpl->psDxil.size(), waitTimeoutMs);

    ComPtr<ID3D12Device> deviceKeep(device);
    const cache::PackCache* packPtr = &pack;
    cache::PsoBuildPhaseCallbacks phases{};
    // Phase 1 already completed inline above; keep phases.prepare empty so
    // Prepare timing is never double-counted.
    phases.tryLoad = [prepared, library](
                         cache::TranslatedPipelineLibrary* activeLib,
                         ComPtr<ID3D12PipelineState>& outPso,
                         bool& outFromDedup) -> HRESULT {
        return TryLoadPreparedGraphicsPso(
            activeLib ? activeLib : library.get(), *prepared, outPso, outFromDedup);
    };
    phases.compileAndStore = [deviceKeep, prepared, library, onFatalHr, jobKey](
                                 cache::TranslatedPipelineLibrary* activeLib,
                                 ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
        cache::TranslatedPipelineLibrary* effectiveLib =
            activeLib ? activeLib : library.get();
        sync_diag::Note(sync_diag::GfxCompileBegin, jobKey, prepared->isMesh);
        uint64_t compileUs = 0ull;
        const HRESULT hr = CompileAndStorePreparedGraphicsPso(
            deviceKeep.Get(), effectiveLib, *prepared,
            onFatalHr, SelectLazyGraphicsContextTag(*prepared), outPso, &compileUs);
        sync_diag::Note(sync_diag::GfxCompileEnd, jobKey, static_cast<uint32_t>(hr), compileUs);
        return hr;
    };
    phases.publish = [prepared, packPtr, library, publishCb = std::move(publish), jobKey](
                         HRESULT hr, ComPtr<ID3D12PipelineState> built,
                         bool loadedFromCache, bool loadedFromDedup) {
        sync_diag::Note(sync_diag::GfxPublish, jobKey, static_cast<uint32_t>(hr),
            static_cast<bool>(built));
        PublishLazyGraphicsOutcome(
            *prepared, *packPtr, library.get(), publishCb,
            hr, std::move(built), loadedFromCache, loadedFromDedup);
    };

    cache::PsoBuildExecutionOptions execOpts{};
    execOpts.priority = isHighPriority
        ? cache::PsoCompilePriority::High
        : cache::PsoCompilePriority::Normal;
    execOpts.sync = syncOnMiss;
    execOpts.isScreenPass = isHighPriority;
    execOpts.isHeavyOrSlow = false;
    execOpts.waitTimeoutMs = waitTimeoutMs;
    execOpts.isUrgentDemand = criticalDemand;

    std::wstring submitKey(prepared->cacheKey);
    const HRESULT submitHr = compiler->SubmitPhased(
        std::move(submitKey), std::move(phases), execOpts);
    if (FAILED(submitHr)) {
        pack.NoteGfxSchedRejectPrep();
    }
    return submitHr;
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

HRESULT LazyGraphicsPsoMaterializer::MaterializeColorSpaceVariant(
    ID3D12Device* device,
    const cache::PackCache& pack,
    const std::shared_ptr<cache::TranslatedPipelineLibrary>& library,
    const std::shared_ptr<const LazyGraphicsPsoSpec>& spec,
    ID3D12RootSignature* baseRoot,
    const cache::TranslatedGraphicsPlan& basePlan,
    DXGI_FORMAT alternateRtvFormat,
    MaterializedGraphicsPso& outVariant,
    FatalHrCallback onFatalHr) noexcept
try
{
    outVariant = {};
    if (!device || !spec || !spec->primaryEntry || !spec->psEntry || !baseRoot ||
        alternateRtvFormat == DXGI_FORMAT_UNKNOWN || !pack.IsLoaded()) {
        return E_INVALIDARG;
    }
    GraphicsTargetSignature targetSig{};
    targetSig.numRtvs = (std::min)(
        spec->desc.NumRenderTargets > 0u ? spec->desc.NumRenderTargets : 1u,
        static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    for (UINT i = 0u; i < targetSig.numRtvs; ++i) {
        targetSig.rtvFormats[i] = spec->desc.RTVFormats[i];
    }
    targetSig.rtvFormats[0] = alternateRtvFormat;
    targetSig.dsvFormat = spec->desc.DSVFormat;
    targetSig.sampleCount = spec->desc.SampleDesc.Count ? spec->desc.SampleDesc.Count : 1u;
    return MaterializeTargetVariant(
        device, pack, library, spec, baseRoot, basePlan, targetSig, outVariant, std::move(onFatalHr));
}
catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}
catch (...) {
    return E_FAIL;
}

HRESULT LazyGraphicsPsoMaterializer::MaterializeTargetVariant(
    ID3D12Device* device,
    const cache::PackCache& pack,
    const std::shared_ptr<cache::TranslatedPipelineLibrary>& library,
    const std::shared_ptr<const LazyGraphicsPsoSpec>& spec,
    ID3D12RootSignature* baseRoot,
    const cache::TranslatedGraphicsPlan& basePlan,
    const GraphicsTargetSignature& targetSignature,
    MaterializedGraphicsPso& outVariant,
    FatalHrCallback onFatalHr) noexcept
{
    return impl_->MaterializeVariant(
        device, pack, library, spec, baseRoot, basePlan,
        &targetSignature, /*forceRectList=*/false, outVariant, std::move(onFatalHr));
}

HRESULT LazyGraphicsPsoMaterializer::MaterializeRectListVariant(
    ID3D12Device* device,
    const cache::PackCache& pack,
    const std::shared_ptr<cache::TranslatedPipelineLibrary>& library,
    const std::shared_ptr<const LazyGraphicsPsoSpec>& spec,
    ID3D12RootSignature* baseRoot,
    const cache::TranslatedGraphicsPlan& basePlan,
    const GraphicsTargetSignature* targetSignature,
    MaterializedGraphicsPso& outVariant,
    FatalHrCallback onFatalHr) noexcept
{
    return impl_->MaterializeVariant(
        device, pack, library, spec, baseRoot, basePlan,
        targetSignature, /*forceRectList=*/true, outVariant, std::move(onFatalHr));
}

namespace {

// Replay uses the exact captured native state and the same template, root,
// RECTLIST shader and cache-key construction as demand-driven materialization.
struct GraphicsReplay {
    std::string id;
    warm::Record record;
    LazyGraphicsPsoSpec spec;
    PreparedGraphicsPso prepared;
    // Set only during Phase 1 replay validation when the on-disk .gpr record
    // does not match the active shader pack or current device features.
    bool staleRecord = false;
};

HRESULT ReadGraphicsReplay(const std::filesystem::path& path, const cache::PackCache& pack,
                           GraphicsReplay& target)
{
    target.id = path.stem().string();
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    const auto size = file.tellg();
    if (size <= 0 || static_cast<uint64_t>(size) > warm::kMaxRecordBytes) return E_INVALIDARG;
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), size) ||
        warm::Hex(ComputeSha256Array(bytes.data(), bytes.size())) != target.id ||
        !warm::Decode(bytes, target.record)) return E_INVALIDARG;
    auto& spec = target.spec;
    const auto& record = target.record;
    spec.isMesh = record.mesh;
    spec.isRectList = record.rect;
    spec.primaryEntry = pack.FindIndexEntry(record.mesh ? cache::Stage::Mesh : cache::Stage::Vertex,
                                           record.primary);
    if (record.hasPixel) spec.psEntry = pack.FindIndexEntry(cache::Stage::Pixel, record.pixel);
    if (!spec.primaryEntry || (record.hasPixel && !spec.psEntry))
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    return S_OK;
}

HRESULT BindGraphicsReplay(ID3D12Device* device, GraphicsReplay& target, const cache::PackCache& pack,
    std::shared_ptr<const cache::PackCache::PreparedGraphicsTemplate> tmpl,
    const cache::TranslatedPipelineLibrary* library,
    bool allowCrossPackRebind = false)
{
    auto& record = target.record;
    const auto& spec = target.spec;
    const auto depthStencil = record.DepthStencil();
    // Replay must build exactly the recorded state or skip it.
    if (depthStencil.backFaceMasks && !SupportsIndependentStencilMasks(device)) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (depthStencil.depthBounds) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS2 options{};
        if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &options, sizeof(options))) ||
            !options.DepthBoundsTestSupported) {
            return DXGI_ERROR_UNSUPPORTED;
        }
    }
    if (!tmpl || !tmpl->basePlanTemplate || !tmpl->translatedRoot ||
        tmpl->primaryDxil.empty() || (spec.psEntry && tmpl->psDxil.empty())) {
        return E_FAIL;
    }
    if (!allowCrossPackRebind && tmpl->basePlanTemplate->hostPipelineIdentity != record.hostIdentity) {
        return HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH);
    }
    target.prepared = {};
    target.prepared.isMesh = spec.isMesh;
    target.prepared.hasPs = (spec.psEntry != nullptr);
    target.prepared.tmpl = std::move(tmpl);
    target.prepared.rootSignature = target.prepared.tmpl->translatedRoot;
    record.Fixup();
    target.prepared.desc = record.desc;
    target.prepared.depthStencil = depthStencil;
    auto& desc = target.prepared.desc;
    desc.pRootSignature = target.prepared.rootSignature.Get();
    desc.VS = {target.prepared.tmpl->primaryDxil.data(), target.prepared.tmpl->primaryDxil.size()};
    desc.PS = spec.psEntry ?
        D3D12_SHADER_BYTECODE{target.prepared.tmpl->psDxil.data(), target.prepared.tmpl->psDxil.size()} :
        D3D12_SHADER_BYTECODE{};
    desc.GS = {};
    uint64_t effectiveGsIdentity = record.gsIdentity;
    if (record.rect) {
        if (!AttachRectListGs(pack, spec, *target.prepared.tmpl, desc, target.prepared.rectListGs)) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        if (!allowCrossPackRebind && target.prepared.rectListGs->signatureHash != record.gsIdentity) {
            return HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH);
        }
        effectiveGsIdentity = target.prepared.rectListGs->signatureHash;
        target.prepared.isRectListVariant = true;
        target.prepared.rectListGsSignatureHash = effectiveGsIdentity;
    }
    target.prepared.cacheKey = BuildGraphicsPsoCacheKey(*target.prepared.tmpl->basePlanTemplate,
        desc, depthStencil, record.rect,
        effectiveGsIdentity, target.prepared.rootSignature.Get(), library);
    target.prepared.descFingerprint = ComputeGraphicsDescFingerprint(
        target.prepared.isMesh, target.prepared.hasPs, desc, depthStencil);
    return S_OK;
}

// Canonical 4-phase builder for .gpr replay targets shared by runtime
// StartKnownPrewarm (BackgroundPrewarm) and RunHostGraphicsPrewarm (Normal).
cache::PsoBuildPhaseCallbacks MakeGraphicsReplayPhases(
    std::shared_ptr<GraphicsReplay> target,
    ComPtr<ID3D12Device> device,
    std::shared_ptr<cache::TranslatedPipelineLibrary> library,
    std::function<HRESULT(cache::TranslatedPipelineLibrary*)> prepareFn,
    std::function<void(HRESULT, ComPtr<ID3D12PipelineState>, bool, bool)> publishFn,
    std::shared_ptr<std::atomic<double>> elapsedMsOut = nullptr,
    bool emitSyncDiag = false,
    uint64_t diagJobKey = 0ull,
    bool coalesceColdByCacheKey = false)
{
    cache::PsoBuildPhaseCallbacks phases{};
    phases.prepare = std::move(prepareFn);
    phases.tryLoad = [target, library, elapsedMsOut](
                         cache::TranslatedPipelineLibrary* activeLib,
                         ComPtr<ID3D12PipelineState>& outPso,
                         bool& outFromDedup) -> HRESULT {
        uint64_t loadUs = 0ull;
        const HRESULT hr = TryLoadPreparedGraphicsPso(
            activeLib ? activeLib : library.get(), target->prepared,
            outPso, outFromDedup, elapsedMsOut ? &loadUs : nullptr);
        if (elapsedMsOut && hr == S_OK && outPso) {
            elapsedMsOut->store(
                static_cast<double>(loadUs) / 1000.0, std::memory_order_relaxed);
        }
        return hr;
    };
    phases.compileAndStore = [target, deviceKeep = std::move(device), libraryKeep = std::move(library),
                              elapsedMs = std::move(elapsedMsOut), emitSyncDiag, diagJobKey](
                                 cache::TranslatedPipelineLibrary* activeLib,
                                 ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
        cache::TranslatedPipelineLibrary* effectiveLib =
            activeLib ? activeLib : libraryKeep.get();
        if (emitSyncDiag) {
            sync_diag::Note(sync_diag::GfxCompileBegin, diagJobKey, target->prepared.isMesh);
        }
        uint64_t compileUs = 0ull;
        const HRESULT hr = CompileAndStorePreparedGraphicsPso(
            deviceKeep.Get(), effectiveLib, target->prepared,
            {}, "KnownGraphicsPrewarm", outPso, &compileUs);
        if (elapsedMs) {
            elapsedMs->store(
                static_cast<double>(compileUs) / 1000.0, std::memory_order_relaxed);
        }
        if (emitSyncDiag) {
            sync_diag::Note(
                sync_diag::GfxCompileEnd, diagJobKey, static_cast<uint32_t>(hr), compileUs);
        }
        return hr;
    };
    phases.publish = std::move(publishFn);
    if (coalesceColdByCacheKey) {
        phases.resolveColdKey = [target]() -> std::wstring {
            return target->prepared.cacheKey;
        };
    }
    return phases;
}

} // namespace

GraphicsPrewarmProgress SnapshotGraphicsPrewarmProgress() noexcept
{
    return GraphicsPrewarmProgress{
        g_gfxPrewarmQueued.load(std::memory_order_relaxed),
        g_gfxPrewarmOutstanding.load(std::memory_order_relaxed),
        g_gfxPrewarmReady.load(std::memory_order_relaxed),
        g_gfxPrewarmFailed.load(std::memory_order_relaxed),
        g_gfxPrewarmCancelled.load(std::memory_order_relaxed),
        g_gfxPrewarmStale.load(std::memory_order_relaxed),
    };
}

void LazyGraphicsPsoMaterializer::StartKnownPrewarm(
    ID3D12Device* device, const cache::PackCache& pack,
    const std::shared_ptr<cache::TranslatedPipelineLibrary>& library,
    const std::shared_ptr<cache::AsyncPsoCompiler>& compiler) noexcept
try
{
    if (!device || !pack.IsLoaded() || !library || !compiler ||
        impl_->knownPrewarm.joinable()) return;
    // When the on-disk .psolib is already warm, on-demand LoadGraphicsPipeline
    // hits take <1ms without retaining 1,100+ uncompressed DXIL templates and
    // eager driver PSO objects in private commit across ui_menu -> 3D gameplay.
    wchar_t warmPrewarmFlag[4]{};
    const DWORD warmPrewarmLen = GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_GFX_WARM_PREWARM", warmPrewarmFlag, 4u);
    const bool forceWarmPrewarm = warmPrewarmLen == 1u && warmPrewarmFlag[0] == L'1';
    if (library->IsWarmLibrary() && !forceWarmPrewarm) {
        return;
    }
    auto templateStore = impl_->templateStore;
    // All these records came from real demand. Unlike eager creation of
    // every title PSO, no speculative shader combinations are generated.
    // Enumerate rapidly on the feeder and dispatch every .gpr to the dedicated
    // parallel CacheLoad worker lane via SubmitPhased so warm libraries
    // populate the 128-shard dedup table before 3D entry without blocking on
    // single-threaded file/DXIL preparation or cold-compile throttling.
    impl_->knownPrewarm = std::jthread(
        [templateStore = std::move(templateStore),
         device = ComPtr<ID3D12Device>(device), &pack, library, compiler](std::stop_token stop) {
        try {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            const auto baseCacheDir = library->Path().parent_path();
            const auto legacyDirectory = baseCacheDir / L"warm_graphics_v1";
            const auto packDirectory = GraphicsWarmDirectoryForPack(baseCacheDir, pack);
            const bool hasPackSubdir = (packDirectory != legacyDirectory);
            const auto migratedMarker = packDirectory / L".migrated";
            if (hasPackSubdir) {
                WritePackActivePointerOnce(legacyDirectory, pack, packDirectory);
            }
            std::error_code error;
            const bool alreadyMigrated = hasPackSubdir && std::filesystem::exists(migratedMarker, error);
            struct WarmScanEntry {
                std::filesystem::path path;
                bool fromLegacy = false;
            };
            std::vector<WarmScanEntry> entries;
            std::unordered_set<std::wstring> seenStems;
            error.clear();
            for (std::filesystem::directory_iterator it(packDirectory, error), end;
                 !error && it != end; it.increment(error)) {
                if (stop.stop_requested()) return;
                if (it->path().extension() == L".gpr") {
                    seenStems.insert(it->path().stem().wstring());
                    entries.push_back({it->path(), false});
                }
            }
            size_t legacyTotal = 0u;
            if (hasPackSubdir && !alreadyMigrated) {
                error.clear();
                for (std::filesystem::directory_iterator it(legacyDirectory, error), end;
                     !error && it != end; it.increment(error)) {
                    if (stop.stop_requested()) return;
                    if (it->path().extension() == L".gpr") {
                        const std::wstring stem = it->path().stem().wstring();
                        if (seenStems.insert(stem).second) {
                            entries.push_back({it->path(), true});
                            ++legacyTotal;
                        }
                    }
                }
                if (legacyTotal == 0u) {
                    WritePackMigrationMarker(packDirectory);
                }
            }
            // Stable order, independent of the filesystem's enumeration.
            std::sort(entries.begin(), entries.end(),
                [](const WarmScanEntry& a, const WarmScanEntry& b) { return a.path < b.path; });
            const std::weak_ptr<GraphicsTemplateStore> weakStore =
                templateStore;
            auto legacyRemaining = std::make_shared<std::atomic<size_t>>(legacyTotal);
            auto migrationAborted = std::make_shared<std::atomic<bool>>(false);
            constexpr uint64_t kMaxPrewarmInFlight = 256u;
            for (const auto& entry : entries) {
                while (!stop.stop_requested() &&
                       g_gfxPrewarmOutstanding.load(std::memory_order_relaxed) >= kMaxPrewarmInFlight) {
                    Sleep(2u);
                }
                if (stop.stop_requested()) {
                    migrationAborted->store(true, std::memory_order_release);
                    break;
                }
                const auto& path = entry.path;
                const bool fromLegacy = entry.fromLegacy;
                std::wstring prewarmKey(cache::kGraphicsPrewarmJobKeyPrefix);
                prewarmKey.append(path.stem().wstring());
                const uint64_t jobKey = cache::detail::Fnv1a64Update(14695981039346656037ull,
                    prewarmKey.data(), prewarmKey.size() * sizeof(wchar_t));
                sync_diag::Note(sync_diag::GfxPrewarmSubmit, jobKey);
                g_gfxPrewarmQueued.fetch_add(1u, std::memory_order_relaxed);
                g_gfxPrewarmOutstanding.fetch_add(1u, std::memory_order_relaxed);
                library->NotePrewarmSubmitted();

                auto target = std::make_shared<GraphicsReplay>();
                cache::PsoBuildPhaseCallbacks phases = MakeGraphicsReplayPhases(
                    target,
                    device,
                    library,
                    [path, fromLegacy, packDirectory, target, weakStore, device, &pack, library](
                        cache::TranslatedPipelineLibrary* activeLib) -> HRESULT {
                        auto store = weakStore.lock();
                        if (!store) {
                            return HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS);
                        }
                        HRESULT prepHr = ReadGraphicsReplay(path, pack, *target);
                        if (FAILED(prepHr)) {
                            if (IsStaleGraphicsReplayReadHr(prepHr)) {
                                target->staleRecord = true;
                            }
                            return prepHr;
                        }
                        auto tmpl = store->GetOrPrepareTemplate(device.Get(), pack, target->spec);
                        prepHr = BindGraphicsReplay(
                            device.Get(), *target, pack, std::move(tmpl),
                            activeLib ? activeLib : library.get());
                        if (FAILED(prepHr) && IsStaleGraphicsReplayBindHr(prepHr)) {
                            target->staleRecord = true;
                        } else if (SUCCEEDED(prepHr) && fromLegacy) {
                            PromoteLegacyGraphicsWarmFile(path, packDirectory);
                        }
                        return prepHr;
                    },
                    [target, library, jobKey, fromLegacy, packDirectory, legacyRemaining, migrationAborted](
                        HRESULT result, ComPtr<ID3D12PipelineState> pso, bool, bool) {
                        RecordKnownGraphicsPrewarmOutcome(
                            library.get(), jobKey, result, pso != nullptr, target->staleRecord);
                        if (fromLegacy &&
                            legacyRemaining->fetch_sub(1u, std::memory_order_acq_rel) == 1u &&
                            !migrationAborted->load(std::memory_order_acquire)) {
                            WritePackMigrationMarker(packDirectory);
                        }
                    },
                    /*elapsedMsOut=*/nullptr,
                    /*emitSyncDiag=*/true,
                    jobKey,
                    /*coalesceColdByCacheKey=*/true);
                cache::PsoBuildExecutionOptions execOpts{};
                execOpts.priority = cache::PsoCompilePriority::BackgroundPrewarm;
                execOpts.isScreenPass = false;
                execOpts.isHeavyOrSlow = false;
                execOpts.waitTimeoutMs = 0u;
                const HRESULT hr = compiler->SubmitPhased(
                    std::move(prewarmKey), std::move(phases), execOpts);
                if (FAILED(hr)) {
                    migrationAborted->store(true, std::memory_order_release);
                    RecordKnownGraphicsPrewarmOutcome(library.get(), jobKey, hr, false, false);
                    if (fromLegacy) {
                        legacyRemaining->fetch_sub(1u, std::memory_order_acq_rel);
                    }
                }
            }
        } catch (...) {
            // A failed history scan must not stop the title or certify a PSO.
        }
    });
}
catch (...) {}

void LazyGraphicsPsoMaterializer::StopKnownPrewarm() noexcept
{
    if (impl_->knownPrewarm.joinable()) {
        impl_->knownPrewarm.request_stop();
        impl_->knownPrewarm.join();
    }
}

HRESULT RunHostGraphicsPrewarm(ID3D12Device* device, const cache::PackCache& pack,
                               const std::filesystem::path& manifest,
                               std::shared_ptr<cache::TranslatedPipelineLibrary> library) noexcept
try
{
    if (!device || !pack.IsLoaded()) return E_INVALIDARG;
    cache::ScopedDeviceTranslationCacheCleanup cacheCleanup(device);

    std::error_code pathError;
    const auto manifestPath = pc_compat::ExtendedWin32FilePath(manifest, pathError);
    if (pathError) return HRESULT_FROM_WIN32(pathError.value());
    std::ifstream input(manifestPath, std::ios::binary);
    std::vector<pc_compat::compute_warm::TargetIdentity> identities;
    if (!input || !pc_compat::compute_warm::ParseManifest(input, identities))
        return E_INVALIDARG;
    input.close();

    auto readEnvPath = [](const wchar_t* name, std::filesystem::path& out) -> bool {
        out.clear();
        const DWORD req = GetEnvironmentVariableW(name, nullptr, 0u);
        if (req <= 1u || req > 32768u) return false;
        std::wstring buf(req, L'\0');
        const DWORD got = GetEnvironmentVariableW(name, buf.data(), req);
        if (got == 0u || got >= req) return false;
        buf.resize(got);
        out = std::filesystem::path(std::move(buf));
        return true;
    };
    std::filesystem::path envCachePath;
    const bool hasEnvCachePath = readEnvPath(L"PC_COMPAT_D3D12_PSO_CACHE_DIR", envCachePath);
    const auto baseCacheDir = pc_compat::ExtendedWin32FilePath(
        hasEnvCachePath ? envCachePath : std::filesystem::path(cache::detail::ResolveDefaultPackPath()).parent_path(),
        pathError);
    if (pathError) return HRESULT_FROM_WIN32(pathError.value());
    std::filesystem::path sourceGprDir;
    const bool hasSourceGprDir = readEnvPath(L"PC_COMPAT_D3D12_HOST_PREWARM_GPR_SOURCE_DIR", sourceGprDir);
    if (hasSourceGprDir) {
        sourceGprDir = pc_compat::ExtendedWin32FilePath(sourceGprDir, pathError);
        if (pathError) return HRESULT_FROM_WIN32(pathError.value());
    }
    wchar_t rekeyEnv[8]{};
    const DWORD rekeyLen = GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_HOST_PREWARM_REKEY", rekeyEnv, static_cast<DWORD>(std::size(rekeyEnv)));
    const bool allowCrossPackRebind = hasSourceGprDir || (rekeyLen == 1u && rekeyEnv[0] == L'1');

    if (!library) {
        wchar_t usePsolib[8]{};
        const DWORD useLen = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_HOST_PREWARM_PSOLIB", usePsolib, static_cast<DWORD>(std::size(usePsolib)));
        if (useLen == 1u && usePsolib[0] == L'1' && !baseCacheDir.empty()) {
            auto opened = std::make_shared<cache::TranslatedPipelineLibrary>(device, baseCacheDir);
            if (SUCCEEDED(opened->Status())) {
                library = std::move(opened);
            }
        }
    }
    const auto packDirectory = GraphicsWarmDirectoryForPack(baseCacheDir, pack);
    const auto legacyDirectory = baseCacheDir / L"warm_graphics_v1";
    std::vector<std::shared_ptr<GraphicsReplay>> targets;
    targets.reserve(identities.size());
    for (const auto& id : identities) {
        auto target = std::make_shared<GraphicsReplay>();
        std::error_code ec;
        std::filesystem::path path;
        if (hasSourceGprDir) {
            const auto srcPath = sourceGprDir / (id.hex + ".gpr");
            if (std::filesystem::exists(srcPath, ec)) {
                path = srcPath;
            }
        }
        if (path.empty()) {
            const auto packPath = packDirectory / (id.hex + ".gpr");
            path = std::filesystem::exists(packPath, ec)
                ? packPath
                : (legacyDirectory / (id.hex + ".gpr"));
        }
        const HRESULT hr = ReadGraphicsReplay(path, pack, *target);
        if (FAILED(hr)) return hr;
        targets.push_back(std::move(target));
    }

    auto resultPath = manifestPath;
    resultPath += L".result";
    std::ofstream result(resultPath, std::ios::binary | std::ios::trunc);
    if (!result) return E_FAIL;
    result << "HOST_BEGIN pid=" << GetCurrentProcessId() << " targets=" << targets.size() << '\n' << std::flush;
    const auto start = std::chrono::steady_clock::now();
    HRESULT firstFailure = S_OK;
    wchar_t validateProbe[2]{};
    const bool validateTerrainProbe = GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_HOST_VERIFY_TERRAIN_PROBE", validateProbe, 2u) == 1u && validateProbe[0] == L'1';

    auto compiler = std::make_shared<cache::AsyncPsoCompiler>(library, 0u);
    auto templateStore = std::make_shared<GraphicsTemplateStore>();
    ComPtr<ID3D12Device> deviceKeep(device);
    std::mutex doneMutex;
    std::condition_variable doneCv;
    size_t remaining = targets.size();
    bool streamOk = true;

    for (size_t i = 0u; i < targets.size(); ++i) {
        auto target = targets[i];
        auto elapsedMs = std::make_shared<std::atomic<double>>(0.0);
        std::wstring jobKey(cache::kHostGraphicsPrewarmJobKeyPrefix);
        jobKey.append(std::to_wstring(i));
        jobKey.push_back(L'_');
        for (char c : target->id) {
            jobKey.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
        }
        cache::PsoBuildPhaseCallbacks phases = MakeGraphicsReplayPhases(
            target,
            deviceKeep,
            library,
            [target, templateStore, deviceKeep, &pack, library, allowCrossPackRebind](
                cache::TranslatedPipelineLibrary* activeLib) -> HRESULT {
                auto tmpl = templateStore->GetOrPrepareTemplate(deviceKeep.Get(), pack, target->spec);
                return BindGraphicsReplay(
                    deviceKeep.Get(), *target, pack, std::move(tmpl),
                    activeLib ? activeLib : library.get(), allowCrossPackRebind);
            },
            [target, elapsedMs, &doneMutex, &doneCv, &remaining, deviceKeep, validateTerrainProbe,
             &firstFailure, &result, &streamOk, &pack, baseCacheDir, allowCrossPackRebind](
                HRESULT hr, ComPtr<ID3D12PipelineState> pso,
                bool loadedFromCache, bool) {
                UINT64 terrainShader = 0ull;
                if (validateTerrainProbe && SUCCEEDED(hr) && pso) {
                    // The host warm replay owns the validated GPR identity even
                    // when it does not publish a demand-side materialized plan.
                    terrainShader = terrain_mesh_gpu_capture::ShaderPrefix(target->record.primary.data());
                    ComPtr<ID3D12PipelineState> sibling;
                    hr = CreateTerrainProbePipeline(
                        deviceKeep.Get(), target->prepared, pack.PackFingerprint(), terrainShader, sibling);
                    if (SUCCEEDED(hr) && !sibling) hr = E_UNEXPECTED;
                }
                if (SUCCEEDED(hr) && pso && allowCrossPackRebind &&
                    !baseCacheDir.empty() && target->prepared.tmpl &&
                    target->prepared.tmpl->basePlanTemplate) {
                    RecordGraphicsWarmStateToCacheDir(
                        baseCacheDir, pack, target->spec,
                        *target->prepared.tmpl->basePlanTemplate,
                        target->prepared.desc, target->prepared.depthStencil,
                        target->prepared.isRectListVariant,
                        target->prepared.rectListGsSignatureHash);
                }
                const std::lock_guard lock(doneMutex);
                const double ms = elapsedMs->load(std::memory_order_relaxed);
                if (validateTerrainProbe) {
                    result << "PROBE_TERRAIN " << target->id << ' ' << std::hex << terrainShader
                           << " hr=" << static_cast<uint32_t>(hr) << std::dec << '\n';
                }
                if (SUCCEEDED(hr) && pso) {
                    const char* status = loadedFromCache ? "cached" : "warmed";
                    result << "RESULT " << target->id << ' ' << status << ' ' << ms << '\n' << std::flush;
                } else {
                    if (SUCCEEDED(firstFailure)) firstFailure = FAILED(hr) ? hr : E_FAIL;
                    result << "RESULT " << target->id << " failed " << ms << '\n' << std::flush;
                }
                if (!result) streamOk = false;
                if (remaining > 0u) --remaining;
                if (remaining == 0u) doneCv.notify_all();
            },
            elapsedMs);
        cache::PsoBuildExecutionOptions execOpts{};
        execOpts.priority = cache::PsoCompilePriority::Normal;
        execOpts.isScreenPass = false;
        execOpts.isHeavyOrSlow = false;
        execOpts.waitTimeoutMs = 0u;
        const HRESULT subHr = compiler->SubmitPhased(
            std::move(jobKey), std::move(phases), execOpts);
        if (FAILED(subHr)) {
            const std::lock_guard lock(doneMutex);
            if (SUCCEEDED(firstFailure)) firstFailure = subHr;
            result << "RESULT " << target->id << " failed 0\n" << std::flush;
            if (!result) streamOk = false;
            if (remaining > 0u) --remaining;
            if (remaining == 0u) doneCv.notify_all();
        }
    }
    {
        std::unique_lock lock(doneMutex);
        doneCv.wait(lock, [&] { return remaining == 0u; });
    }
    const HRESULT stopHr = compiler->Shutdown();
    if (FAILED(stopHr) && SUCCEEDED(firstFailure)) firstFailure = stopHr;
    if (library) {
        const HRESULT saveHr = library->SaveIfDirty(true);
        if (FAILED(saveHr) && SUCCEEDED(firstFailure)) firstFailure = saveHr;
    }
    templateStore->Clear();
    targets.clear();
    compiler.reset();
    library.reset();
    if (!streamOk) return E_FAIL;
    result << "HOST_END elapsed_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count()
        << " hr=" << static_cast<uint32_t>(firstFailure) << '\n' << std::flush;
    return result ? firstFailure : E_FAIL;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
catch (...) { return E_FAIL; }

void LazyGraphicsPsoMaterializer::ResetFramePsoWaitBudget() noexcept
{
    cache::AdvancePsoLruClockMs(GetTickCount64());
    cache::NotifyPresentFrameEnd();
}

void LazyGraphicsPsoMaterializer::ClearTemplateCache() noexcept
{
    if (impl_ && impl_->templateStore) {
        impl_->templateStore->Clear();
    }
}

void LazyGraphicsPsoMaterializer::TrimIdleTemplateCache(uint64_t nowMs, bool force) noexcept
{
    if (impl_ && impl_->templateStore) {
        impl_->templateStore->TrimIfIdle(
            nowMs,
            cache::ColdPsoLruIdleThresholdMs(),
            cache::CurrentPsoLruFrame3d(),
            cache::ColdTemplateIdleThresholdFrames(),
            force);
    }
}

} // namespace pc_compat::translated_gfx
