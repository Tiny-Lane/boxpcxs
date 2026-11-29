#include "translated_graphics_bridge.h"

#include "../scarlett_compute_binding.h"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

namespace pc_compat::translated_gfx {
namespace {

namespace cache = translated_shader_cache;
using Microsoft::WRL::ComPtr;
using scarlett_compute::ResolvedRootGpuVa;

constexpr UINT64 kStrideBytes = UINT64{kStrideDwords} * sizeof(UINT);
constexpr uint8_t kHeapStridesSlot = 255;
constexpr uint8_t kTableStridesSlot = 252;
constexpr UINT kMaxRootParams = 64;

} // namespace

struct StrideUploadRing::Impl {
    struct Slot {
        ComPtr<ID3D12Resource> buffer;
        UINT* mapped = nullptr;
        ComPtr<ID3D12Fence> fence;
        UINT64 value = 0;
        std::array<StrideEntry, kMaxSparseStrides> dirty{};
        size_t dirtyCount = 0;
    };

    ComPtr<ID3D12Device> device;
    std::mutex mutex;
    std::vector<Slot> slots;
    Slot zero;
    size_t next = 0;

    bool Allocate(Slot& slot) noexcept
    {
        if (slot.buffer) {
            return true;
        }
        if (!device) {
            return false;
        }
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        heap.CreationNodeMask = 1;
        heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = kStrideBytes;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(slot.buffer.GetAddressOf())))) {
            return false;
        }
        const D3D12_RANGE noRead{0, 0};
        void* mapped = nullptr;
        if (FAILED(slot.buffer->Map(0, &noRead, &mapped)) || !mapped) {
            slot.buffer.Reset();
            return false;
        }
        slot.mapped = static_cast<UINT*>(mapped);
        std::memset(slot.mapped, 0, static_cast<size_t>(kStrideBytes));
        return true;
    }
};

StrideUploadRing::StrideUploadRing(ID3D12Device* device, UINT capacity)
    : impl_(std::make_unique<Impl>())
{
    impl_->device = device;
    impl_->slots.resize(capacity);
}

StrideUploadRing::~StrideUploadRing() = default;

D3D12_GPU_VIRTUAL_ADDRESS StrideUploadRing::Stage(
    std::span<const StrideEntry> entries, StrideUploadTicket ticket) noexcept
{
    if (entries.size() > kMaxSparseStrides ||
        std::any_of(entries.begin(), entries.end(), [](const StrideEntry& entry) {
            return entry.heapIndex >= kStrideDwords;
        })) {
        return 0;
    }
    std::lock_guard lock(impl_->mutex);
    if (entries.empty()) {
        auto& zero = impl_->zero;
        return impl_->Allocate(zero) ? zero.buffer->GetGPUVirtualAddress() : 0;
    }
    if (!ticket.fence || ticket.value == UINT64_MAX) {
        return 0;
    }
    const UINT64 ticketCompleted = ticket.fence->GetCompletedValue();
    if (ticketCompleted >= ticket.value) {
        return 0;
    }
    auto& slots = impl_->slots;
    for (const auto& slot : slots) {
        if (slot.fence.Get() == ticket.fence && slot.value == ticket.value &&
            entries.size() == slot.dirtyCount &&
            std::equal(entries.begin(), entries.end(), slot.dirty.begin(),
                [](const StrideEntry& a, const StrideEntry& b) {
                    return a.heapIndex == b.heapIndex && a.encodedStride == b.encodedStride;
                })) {
            return slot.buffer->GetGPUVirtualAddress();
        }
    }
    for (size_t i = 0; i < slots.size(); ++i) {
        const size_t index = (impl_->next + i) % slots.size();
        auto& slot = slots[index];
        if (slot.fence) {
            const UINT64 completed = (slot.fence.Get() == ticket.fence)
                ? ticketCompleted
                : slot.fence->GetCompletedValue();
            if (completed < slot.value) {
                continue;
            }
        }
        if (!impl_->Allocate(slot)) {
            return 0;
        }
        for (size_t j = 0; j < slot.dirtyCount; ++j) {
            slot.mapped[slot.dirty[j].heapIndex] = 0;
        }
        for (const auto& entry : entries) {
            slot.mapped[entry.heapIndex] = entry.encodedStride;
        }
        std::copy(entries.begin(), entries.end(), slot.dirty.begin());
        slot.dirtyCount = entries.size();
        slot.fence = ticket.fence;
        slot.value = ticket.value;
        impl_->next = (index + 1) % slots.size();
        return slot.buffer->GetGPUVirtualAddress();
    }
    return 0;
}

void StrideUploadRing::DiscardUnsubmitted(StrideUploadTicket ticket) noexcept
{
    std::lock_guard lock(impl_->mutex);
    for (auto& slot : impl_->slots) {
        if (slot.fence.Get() == ticket.fence && slot.value == ticket.value) {
            slot.fence.Reset();
        }
    }
}

std::shared_ptr<const SamplerHeapHandle> AcquireFallbackSamplerHeap(ID3D12Device* device) noexcept
try
{
    if (!device) {
        return {};
    }
    static std::mutex mutex;
    static ID3D12Device* cachedDevice = nullptr;
    static std::weak_ptr<const SamplerHeapHandle> cachedHeap;
    const std::lock_guard guard(mutex);
    if (cachedDevice == device) {
        if (auto existing = cachedHeap.lock()) {
            return existing;
        }
    }
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    desc.NumDescriptors = D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE;
    desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    auto heap = std::make_shared<SamplerHeapHandle>();
    if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(heap->GetAddressOf()))) || !(*heap)) {
        return {};
    }
    D3D12_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1u;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    auto handle = (*heap)->GetCPUDescriptorHandleForHeapStart();
    const SIZE_T step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    for (UINT i = 0u; i < desc.NumDescriptors; ++i) {
        device->CreateSampler(&sampler, handle);
        handle.ptr += step;
    }
    cachedHeap = heap;
    cachedDevice = device;
    return heap;
}
catch (...) {
    return {};
}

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
    UINT64 rootBytes[kMaxRootParams]{};
    D3D12_GPU_DESCRIPTOR_HANDLE rootTables[kMaxRootParams];
    size_t rootCount = 0;
    std::array<UINT, 2> strideParams{UINT_MAX, UINT_MAX};
    D3D12_GPU_VIRTUAL_ADDRESS strideVa = 0;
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
    if (!ctx.cmdList || !ctx.desktopPso || !ctx.translatedRoot || !ctx.plan ||
        ctx.cmdList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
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

    const UINT viewCount = HeapSize(ctx.viewHeap, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT samplerCount = HeapSize(ctx.samplerHeap, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    const UINT effectiveSamplerCount = ctx.samplerHeap
        ? samplerCount
        : HeapSize(ctx.fallbackSamplerHeap, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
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
    std::array<ResolvedRivTableOverride, kMaxRootIndexedTableSlots> rivTableOverrides{};
    size_t rivTableOverrideCount = 0u;

    struct HalfViewTableGroup {
        uint8_t tableSlot = 0u;
        uint32_t requiredSpan = 0u;
        uint32_t slotCount = 0u;
        std::array<uint32_t, kMaxHalfViewSlotsPerTable> relSlots{};
    };
    constexpr size_t kMaxHalfViewTableGroups = 16u;
    std::array<HalfViewTableGroup, kMaxHalfViewTableGroups> halfViewGroups{};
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
    const auto resolveTable = [&](uint8_t slot, uint32_t& index, bool& sampler) noexcept {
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
        return true;
    };
    struct GfxSpecialUdHelper {
        const TranslatedDrawContext* ctx = nullptr;
        const cache::TranslatedGraphicsPlan* plan = nullptr;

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

        static bool ResolveViewBias(
            void* raw, uint8_t rootSlot, uint32_t& outBiasBytes) noexcept
        {
            outBiasBytes = 0u;
            const auto* h = static_cast<const GfxSpecialUdHelper*>(raw);
            if (!h || !h->ctx || !h->plan || !h->ctx->resolveRootVa ||
                rootSlot >= h->ctx->rootDescriptors.size()) {
                return true;
            }
            for (const auto& rd : h->plan->rootDescriptors) {
                if (rd.titleSlot != rootSlot) {
                    continue;
                }
                if (!rd.boundedTable) {
                    return true;
                }
                const auto& staged = h->ctx->rootDescriptors[rootSlot];
                if (!staged.bound || staged.titleVa == 0ull) {
                    return true;
                }
                scarlett_compute::ResolvedRootGpuVa resolved{};
                if (h->ctx->resolveRootVa(h->ctx->rootVaContext, staged.titleVa, rd.paramType, resolved) &&
                    resolved.resource) {
                    const UINT64 baseVa = resolved.resource->GetGPUVirtualAddress();
                    if (resolved.gpuVirtualAddress >= baseVa) {
                        outBiasBytes = static_cast<uint32_t>((resolved.gpuVirtualAddress - baseVa) & 15ull);
                    }
                }
                return true;
            }
            return true;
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
    GfxSpecialUdHelper specialHelper{&ctx, &plan};
    cache::SpecialUserDataContext specialCtx{};
    specialCtx.context = &specialHelper;
    specialCtx.resolveViewAddress = &GfxSpecialUdHelper::ResolveViewAddress;
    specialCtx.resolveViewBias = &GfxSpecialUdHelper::ResolveViewBias;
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
        features |= stage.featureMask;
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
        if (!ctx.resolveRootIndexedTable && !ctx.rootIndexedViewsPrepared) {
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
            if (ctx.resolveRootIndexedTable) {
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
            } else {
                tableError = nullptr;
                uint32_t tableHeapIndex = 0u;
                bool tableIsSampler = false;
                if (!resolveTable(req.tableSlot, tableHeapIndex, tableIsSampler) || tableIsSampler) {
                    return tableError
                        ? Skip(counters.skipHeapNotBound, tableError, outReason)
                        : Skip(counters.skipUnboundTable, "translated-root-indexed-table-unbound", outReason);
                }
                for (const uint32_t relIndex : req.relativeIndices) {
                    const uint64_t absIndex = uint64_t{tableHeapIndex} + uint64_t{relIndex};
                    if (absIndex >= uint64_t{viewCount} ||
                        (plan.viewHeapLimit && absIndex >= uint64_t{plan.viewHeapLimit})) {
                        return Skip(counters.skipHeapNotBound, "translated-root-indexed-view-oob", outReason);
                    }
                }
                rivTableOverrides[rivTableOverrideCount++] =
                    ResolvedRivTableOverride{req.tableSlot, tableHeapIndex};
            }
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
    if ((features & cache::kFeatDirectHeap) &&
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
        if (rd.titleSlot >= cache::kMinSyntheticRootSlot ||
            rd.titleSlot >= ctx.rootDescriptors.size() || !ctx.resolveRootVa) {
            return Skip(counters.skipUnbackedRootVa, "translated-unbound-root-desc", outReason);
        }
        const auto& staged = ctx.rootDescriptors[rd.titleSlot];
        ResolvedRootGpuVa resolved{};
        if (!staged.bound || staged.type != rd.paramType) {
            return Skip(counters.skipUnbackedRootVa, "translated-unbound-root-desc", outReason);
        }
        if (!staged.titleVa || !ctx.resolveRootVa(ctx.rootVaContext, staged.titleVa, rd.paramType, resolved) ||
            !ValidRootVa(resolved, rd.paramType)) {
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
            for (size_t s = 0u; s < stageCount; ++s) {
                const auto& st = externalMesh ? ctx.meshStages[s] : *plannedStages[s];
                for (const auto& u : st.userData) {
                    if (u.rootKind == cache::kRootKindOther &&
                        u.otherCode == cache::kUserViewBias &&
                        u.slot == rd.titleSlot) {
                        stageUsesViewBiasForSlot = true;
                        break;
                    }
                }
                if (stageUsesViewBiasForSlot) {
                    break;
                }
            }
            const bool boundedOk = ctx.makeBoundedRootViewEx
                ? ctx.makeBoundedRootViewEx(ctx.rootVaContext, ctx.viewHeap, rd.paramType,
                                            resolved, stageUsesViewBiasForSlot, bindings.rootTables[i])
                : (ctx.makeBoundedRootView &&
                   ctx.makeBoundedRootView(ctx.rootVaContext, ctx.viewHeap, rd.paramType,
                                           resolved, bindings.rootTables[i]));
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
    if (((features & cache::kFeatSlotStrides) && !needsHeapStrides) ||
        ((features & cache::kFeatSlotTableStrides) && !needsTableStrides)) {
        return Skip(counters.skipInvalidDraw, "translated-missing-stride-param", outReason);
    }
    if (((features & cache::kFeatSlotStrides) != 0u || needsHeapStrides) &&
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
        if (!bindings.strideVa && ctx.sparseStridesComplete && ctx.strideRing) {
            bindings.strideVa = ctx.strideRing->Stage(ctx.sparseStrides, ctx.strideTicket);
        }
        if (!bindings.strideVa) {
            return Skip(counters.skipUnbackedRootVa, "translated-unavailable-stride-table", outReason);
        }
    }
    return true;
}

void Bind(const TranslatedDrawContext& ctx, const DrawBindings& bindings) noexcept
{
    auto* list = ctx.cmdList;
    ID3D12DescriptorHeap* const samplerHeap = ctx.samplerHeap ? ctx.samplerHeap : ctx.fallbackSamplerHeap;
    const bool heapsUnchanged =
        ctx.lastViewHeap && ctx.lastSamplerHeap &&
        *ctx.lastViewHeap == ctx.viewHeap &&
        *ctx.lastSamplerHeap == samplerHeap;
    if (!heapsUnchanged) {
        ID3D12DescriptorHeap* const heaps[]{ctx.viewHeap, samplerHeap};
        list->SetDescriptorHeaps(static_cast<UINT>(std::size(heaps)), heaps);
        if (ctx.lastViewHeap) {
            *ctx.lastViewHeap = ctx.viewHeap;
        }
        if (ctx.lastSamplerHeap) {
            *ctx.lastSamplerHeap = samplerHeap;
        }
    }
    // Per D3D12 dynamic-resource rules, changing descriptor heaps requires re-binding
    // any root signature that uses CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED or
    // SAMPLER_HEAP_DIRECTLY_INDEXED after SetDescriptorHeaps.
    if (!heapsUnchanged || !ctx.lastRootSig || *ctx.lastRootSig != ctx.translatedRoot) {
        list->SetGraphicsRootSignature(ctx.translatedRoot);
        if (ctx.lastRootSig) {
            *ctx.lastRootSig = ctx.translatedRoot;
        }
    }
    if (!ctx.lastPso || *ctx.lastPso != ctx.desktopPso) {
        list->SetPipelineState(ctx.desktopPso);
        if (ctx.lastPso) {
            *ctx.lastPso = ctx.desktopPso;
        }
    }
    for (size_t i = 0; i < bindings.stageCount; ++i) {
        const auto& stage = bindings.stages[i];
        list->SetGraphicsRoot32BitConstants(stage.param, stage.count, stage.data.data(), 0);
    }
    const auto& descriptors = ctx.plan->rootDescriptors;
    for (size_t i = 0; i < descriptors.size(); ++i) {
        const auto& rd = descriptors[i];
        if (IsStrideSlot(rd.titleSlot)) {
            continue;
        }
        if (rd.boundedTable) {
            list->SetGraphicsRootDescriptorTable(rd.desktopParamIndex, bindings.rootTables[i]);
            continue;
        }
        const auto va = bindings.rootVas[i];
        switch (rd.paramType) {
        case D3D12_ROOT_PARAMETER_TYPE_CBV:
            list->SetGraphicsRootConstantBufferView(rd.desktopParamIndex, va);
            break;
        case D3D12_ROOT_PARAMETER_TYPE_SRV:
            list->SetGraphicsRootShaderResourceView(rd.desktopParamIndex, va);
            break;
        case D3D12_ROOT_PARAMETER_TYPE_UAV:
            list->SetGraphicsRootUnorderedAccessView(rd.desktopParamIndex, va);
            break;
        default:
            break;
        }
    }
    for (const UINT param : bindings.strideParams) {
        if (param != UINT_MAX) {
            list->SetGraphicsRootShaderResourceView(param, bindings.strideVa);
        }
    }
    if (bindings.memoryParam != UINT_MAX) {
        list->SetGraphicsRootShaderResourceView(bindings.memoryParam, bindings.pageDirectoryVa);
    }
    if (bindings.faultsParam != UINT_MAX) {
        list->SetGraphicsRootUnorderedAccessView(bindings.faultsParam, bindings.faultBufferVa);
    }
}

bool ValidIa(const TranslatedDrawContext& ctx) noexcept
{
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
    const D3D_PRIMITIVE_TOPOLOGY effectiveTopology =
        ResolveDesktopTopologyForRectList(ctx.topology, ctx.rectListExpandedByGs);
    if (!ctx.lastTopology || *ctx.lastTopology != effectiveTopology) {
        ctx.cmdList->IASetPrimitiveTopology(effectiveTopology);
        if (ctx.lastTopology) {
            *ctx.lastTopology = effectiveTopology;
        }
    }
    if (!ctx.vertexBuffers.empty()) {
        ctx.cmdList->IASetVertexBuffers(ctx.firstVertexBufferSlot,
            static_cast<UINT>(ctx.vertexBuffers.size()), ctx.vertexBuffers.data());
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
    ctx.cmdList->IASetIndexBuffer(&ib);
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
    const char** outSkipReason) noexcept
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
    Bind(ctx, bindings);
    if (!isMesh) {
        BindIa(ctx);
        if (isIndexed) {
            ctx.cmdList->IASetIndexBuffer(&ctx.indexBuffer);
        }
    }
    ctx.cmdList->ExecuteIndirect(
        cmdSig, maxCommandCount, argumentBuffer, argumentBufferOffset, countBuffer, countBufferOffset);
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
    const cache::PackIndexEntry* primary = nullptr;
    const cache::PackIndexEntry* ps = nullptr;
    bool isMesh = false;

    bool operator==(const GraphicsTemplateKey& other) const noexcept = default;
};

struct GraphicsTemplateKeyHash {
    size_t operator()(const GraphicsTemplateKey& k) const noexcept
    {
        uint64_t h = 14695981039346656037ull;
        const uintptr_t a = reinterpret_cast<uintptr_t>(k.primary);
        const uintptr_t b = reinterpret_cast<uintptr_t>(k.ps);
        const uint8_t m = k.isMesh ? 1u : 0u;
        h = cache::detail::Fnv1a64Update(h, &a, sizeof(a));
        h = cache::detail::Fnv1a64Update(h, &b, sizeof(b));
        h = cache::detail::Fnv1a64Update(h, &m, sizeof(m));
        return static_cast<size_t>(h);
    }
};

D3D12_PIPELINE_STATE_STREAM_DESC BuildGraphicsPipelineStream(
    const LazyGraphicsPsoSpec& fixed,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    std::array<std::byte, 1024u>& storage,
    bool useDepthStencil1Override,
    const D3D12_DEPTH_STENCIL_DESC1& depthStencil1Override) noexcept
{
    if (!fixed.isMesh && desc.GS.pShaderBytecode && desc.GS.BytecodeLength > 0u) {
        D3D12_PIPELINE_STATE_STREAM_DESC rectStream{};
        if (BuildRectListGraphicsPipelineStream(
                desc, useDepthStencil1Override, depthStencil1Override, storage, rectStream)) {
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
    if (fixed.isMesh) {
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, desc.VS);
    } else {
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, desc.VS);
    }
    if (fixed.psEntry) {
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, desc.PS);
    }
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, desc.BlendState);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, desc.SampleMask);
    append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, desc.RasterizerState);
    if (useDepthStencil1Override) {
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, depthStencil1Override);
    } else {
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, desc.DepthStencilState);
    }
    if (!fixed.isMesh) {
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
    const LazyGraphicsPsoSpec& fixed,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    bool useDepthStencil1Override,
    const D3D12_DEPTH_STENCIL_DESC1& depthStencil1Override) noexcept
{
    if (fixed.isMesh || useDepthStencil1Override) {
        alignas(void*) std::array<std::byte, 1024u> storage{};
        const auto stream = BuildGraphicsPipelineStream(
            fixed, desc, storage, useDepthStencil1Override, depthStencil1Override);
        return cache::TranslatedPipelineLibrary::FingerprintStreamDesc(stream);
    }
    return cache::TranslatedPipelineLibrary::FingerprintGraphicsDesc(desc);
}

HRESULT TryLoadGraphicsFromLibrary(
    cache::TranslatedPipelineLibrary& library,
    const wchar_t* name,
    const LazyGraphicsPsoSpec& fixed,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    bool useDepthStencil1Override,
    const D3D12_DEPTH_STENCIL_DESC1& depthStencil1Override,
    ComPtr<ID3D12PipelineState>& outPso,
    bool& outFromDedup) noexcept
{
    outFromDedup = false;
    if (fixed.isMesh || useDepthStencil1Override) {
        alignas(void*) std::array<std::byte, 1024u> storage{};
        const auto stream = BuildGraphicsPipelineStream(
            fixed, desc, storage, useDepthStencil1Override, depthStencil1Override);
        return library.TryLoadPipeline(name, stream, IID_PPV_ARGS(outPso.GetAddressOf()), &outFromDedup);
    }
    return library.TryLoadGraphics(name, desc, IID_PPV_ARGS(outPso.GetAddressOf()), &outFromDedup);
}

HRESULT CreateNativeGraphicsPso(
    ID3D12Device* device,
    const LazyGraphicsPsoSpec& fixed,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    bool useDepthStencil1Override,
    const D3D12_DEPTH_STENCIL_DESC1& depthStencil1Override,
    ComPtr<ID3D12PipelineState>& outPso,
    const LazyGraphicsPsoMaterializer::FatalHrCallback& onFatalHr,
    const char* contextTag) noexcept
{
    if (!device) {
        return E_INVALIDARG;
    }
    if (fixed.isMesh || useDepthStencil1Override) {
        ComPtr<ID3D12Device2> dev2;
        const HRESULT qi = device->QueryInterface(IID_PPV_ARGS(dev2.GetAddressOf()));
        if (SUCCEEDED(qi) && dev2) {
            alignas(void*) std::array<std::byte, 1024u> storage{};
            const auto stream = BuildGraphicsPipelineStream(
                fixed, desc, storage, useDepthStencil1Override, depthStencil1Override);
            const HRESULT hr = dev2->CreatePipelineState(&stream, IID_PPV_ARGS(outPso.GetAddressOf()));
            if (FAILED(hr) && onFatalHr) {
                onFatalHr(contextTag, hr);
            }
            return hr;
        }
        if (fixed.isMesh) {
            return DXGI_ERROR_UNSUPPORTED;
        }
    }
    const HRESULT hr = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(outPso.GetAddressOf()));
    if (FAILED(hr) && onFatalHr) {
        onFatalHr(contextTag, hr);
    }
    return hr;
}

bool IsScreenPassPriorityDesc(
    bool isMesh, size_t inputElementCount, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept
{
    if (isMesh) {
        return false;
    }
    if (cache::detail::SanitizeGraphicsPrimitiveTopologyType(desc.PrimitiveTopologyType) !=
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

void AppendProcessScopedStaticSamplerPsoKeySuffix(
    std::wstring& key, const ID3D12RootSignature* root)
{
    // The prepared template retains only the root object. Without the bytes
    // used to create that exact root, keep async jobs and dedup root-scoped.
    // The library rejects this key for disk I/O regardless of vendor or opt-in.
    static constexpr wchar_t kHex[] = L"0123456789abcdef";
    const uintptr_t addr = reinterpret_cast<uintptr_t>(root);
    wchar_t tag[18]{L'_', L'r'};
    for (int i = 0; i < 16; ++i) {
        tag[2 + i] = kHex[(addr >> ((15 - i) * 4)) & 0xFu];
    }
    key.append(tag, 18u);
    key.append(L"_ss", 3u);
}

bool AttachRectListGs(
    const cache::PackCache::PreparedGraphicsTemplate& tmpl,
    bool hasPs,
    D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    std::shared_ptr<const RectListGsBlob>& outGsBlob) noexcept
{
    outGsBlob.reset();
    if (tmpl.primaryDxil.empty()) {
        return false;
    }
    const std::span<const uint8_t> psSpan = (hasPs && !tmpl.psDxil.empty())
        ? std::span<const uint8_t>(tmpl.psDxil.data(), tmpl.psDxil.size())
        : std::span<const uint8_t>{};
    auto gsBlob = AcquireGlobalRectListGsCache().GetOrSynthesize(tmpl.primaryDxil, psSpan);
    if (!gsBlob || !gsBlob->Valid()) {
        return false;
    }
    ApplyRectListPsoFixedState(desc, gsBlob->Bytecode());
    outGsBlob = std::move(gsBlob);
    return true;
}

std::wstring BuildGraphicsPsoCacheKey(
    const cache::TranslatedGraphicsPlan& plan,
    bool hasPs,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    bool useDepthStencil1,
    bool isRectListVariant,
    uint64_t rectListGsSignatureHash,
    const ID3D12RootSignature* root)
{
    wchar_t keyBuf[96]{};
    const uint64_t stateHash = cache::detail::HashGraphicsFixedState(desc, useDepthStencil1);
    cache::detail::FormatPsoCacheKeyName(
        keyBuf, plan.PipelineCacheTag(), plan.primarySha256,
        hasPs ? &plan.psSha256 : nullptr, stateHash);
    std::wstring cacheKey(keyBuf);
    if (isRectListVariant) {
        AppendRectListPsoKeySuffix(cacheKey, rectListGsSignatureHash);
    }
    if ((plan.featureMask & cache::kFeatStaticSamplers) != 0u) {
        AppendProcessScopedStaticSamplerPsoKeySuffix(cacheKey, root);
    }
    return cacheKey;
}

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
    D3D12_DEPTH_STENCIL_DESC1& depthStencil1,
    bool& useDepthStencil1) noexcept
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
        depthStencil1.DepthEnable = FALSE;
        depthStencil1.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        depthStencil1.StencilEnable = FALSE;
        depthStencil1.DepthBoundsTestEnable = FALSE;
        useDepthStencil1 = false;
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
        if (useDepthStencil1) {
            const BOOL bounds = depthStencil1.DepthBoundsTestEnable;
            if (bounds == FALSE) {
                useDepthStencil1 = false;
            } else {
                std::memcpy(&depthStencil1, &desc.DepthStencilState, sizeof(D3D12_DEPTH_STENCIL_DESC));
                depthStencil1.DepthBoundsTestEnable = TRUE;
            }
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
        return DXGI_FORMAT_R10G10B10A2_UNORM;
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
    D3D12_DEPTH_STENCIL_DESC1& depthStencil1,
    bool& useDepthStencil1) noexcept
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
    SanitizeCommonGraphicsFixedState(desc, depthStencil1, useDepthStencil1);
}

void SanitizeBaseGraphicsDesc(
    ID3D12Device* device,
    D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    D3D12_DEPTH_STENCIL_DESC1& depthStencil1,
    bool& useDepthStencil1) noexcept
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
    SanitizeCommonGraphicsFixedState(desc, depthStencil1, useDepthStencil1);
}

} // namespace

struct LazyGraphicsPsoMaterializer::Impl {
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
    std::atomic<size_t> totalCached{0u};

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

    std::shared_ptr<const cache::PackCache::PreparedGraphicsTemplate> GetOrPrepareTemplate(
        ID3D12Device* device,
        const cache::PackCache& pack,
        const LazyGraphicsPsoSpec& spec) noexcept
    try
    {
        if (!device || !spec.primaryEntry) {
            return nullptr;
        }
        const GraphicsTemplateKey key{spec.primaryEntry, spec.psEntry, spec.isMesh};
        const size_t shardIdx = GraphicsTemplateKeyHash{}(key) % kShardCount;
        auto& shard = shards[shardIdx];
        {
            std::shared_lock lock(shard.mutex);
            const auto it = shard.entries.find(key);
            if (it != shard.entries.end()) {
                return it->second;
            }
        }
        cache::PackCache::PreparedGraphicsTemplate raw{};
        const HRESULT hr = pack.PrepareGraphicsTemplateFromEntries(
            device, *spec.primaryEntry, spec.psEntry, spec.isMesh, raw);
        if (hr != S_OK || !raw.translatedRoot || !raw.basePlanTemplate ||
            raw.primaryDxil.empty() || (spec.psEntry && raw.psDxil.empty())) {
            return nullptr;
        }
        auto candidate = std::make_shared<const cache::PackCache::PreparedGraphicsTemplate>(std::move(raw));
        std::unique_lock lock(shard.mutex);
        if (shard.entries.size() >= kMaxTemplatesPerShard) {
            const size_t evicted = shard.entries.size();
            shard.entries.clear();
            totalCached.fetch_sub(evicted, std::memory_order_relaxed);
        }
        const auto [it, inserted] = shard.entries.try_emplace(key, std::move(candidate));
        if (inserted) {
            totalCached.fetch_add(1u, std::memory_order_relaxed);
        }
        return it->second;
    }
    catch (...) {
        return nullptr;
    }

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
        auto tmpl = GetOrPrepareTemplate(device, pack, *spec);
        if (!tmpl || tmpl->primaryDxil.empty() || (spec->psEntry && tmpl->psDxil.empty())) {
            return S_FALSE;
        }
        const bool wantRectList = !spec->isMesh &&
            (forceRectList || spec->isRectList ||
             IsXboxRectListTopologyType(spec->desc.PrimitiveTopologyType));

        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = spec->desc;
        D3D12_DEPTH_STENCIL_DESC1 depthStencil1 = spec->depthStencil1;
        bool useDepthStencil1 = spec->useDepthStencil1;
        if (!spec->isMesh && !spec->inputElements.empty()) {
            desc.InputLayout = {
                spec->inputElements.data(),
                static_cast<UINT>(spec->inputElements.size())};
        } else {
            desc.InputLayout = {};
        }
        if (targetSignature) {
            SanitizeVariantGraphicsDesc(device, desc, *targetSignature, depthStencil1, useDepthStencil1);
        } else {
            SanitizeBaseGraphicsDesc(device, desc, depthStencil1, useDepthStencil1);
        }
        desc.pRootSignature = baseRoot;
        desc.VS = {tmpl->primaryDxil.data(), tmpl->primaryDxil.size()};
        desc.PS = spec->psEntry
            ? D3D12_SHADER_BYTECODE{tmpl->psDxil.data(), tmpl->psDxil.size()}
            : D3D12_SHADER_BYTECODE{};
        desc.GS = {};
        if (spec->isMesh) {
            desc.PrimitiveTopologyType = cache::detail::ResolveMeshOutputTopologyType(
                tmpl->primaryDxil, desc.PrimitiveTopologyType);
        } else {
            desc.PrimitiveTopologyType = cache::detail::SanitizeGraphicsPrimitiveTopologyType(
                desc.PrimitiveTopologyType);
        }

        std::shared_ptr<const RectListGsBlob> rectListGs;
        bool isRectListVariant = false;
        uint64_t rectListGsSignatureHash = 0ull;
        if (wantRectList) {
            if (AttachRectListGs(*tmpl, spec->psEntry != nullptr, desc, rectListGs)) {
                isRectListVariant = true;
                rectListGsSignatureHash = rectListGs->signatureHash;
            } else if (forceRectList) {
                return DXGI_ERROR_UNSUPPORTED;
            }
        }

        auto variantPlan = cache::PackCache::CloneGraphicsPlanWithFixedState(basePlan, desc, spec->isMesh);
        if (!variantPlan) {
            return E_OUTOFMEMORY;
        }

        const std::wstring cacheKey = BuildGraphicsPsoCacheKey(
            *variantPlan, spec->psEntry != nullptr, desc, useDepthStencil1,
            isRectListVariant, rectListGsSignatureHash, baseRoot);

        ComPtr<ID3D12PipelineState> pso;
        bool fromDedup = false;
        const bool cacheHit = library && SUCCEEDED(library->Status()) &&
            SUCCEEDED(TryLoadGraphicsFromLibrary(
                *library, cacheKey.c_str(), *spec, desc, useDepthStencil1, depthStencil1, pso, fromDedup)) && pso;
        bool coalescedWait = false;
        if (!cacheHit) {
            const bool screenPassPriority =
                IsScreenPassPriorityDesc(spec->isMesh, spec->inputElements.size(), spec->desc) ||
                IsScreenPassPriorityDesc(spec->isMesh, spec->inputElements.size(), desc);
            (void)cache::RemainingFramePsoWaitBudgetUs(screenPassPriority);

            const uint64_t fp = ComputeGraphicsDescFingerprint(
                *spec, desc, useDepthStencil1, depthStencil1);
            const auto compileStart = std::chrono::steady_clock::now();

            InFlightVariantKey inFlightKey{device, baseRoot, fp, cacheKey};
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
                    std::shared_ptr<InFlightVariant> job;
                    HRESULT resultHr = E_FAIL;
                    ComPtr<ID3D12PipelineState> resultPso;
                    bool committed = false;

                    ~InFlightFinalizer()
                    {
                        if (!committed && owner && key && job) {
                            {
                                const std::lock_guard mapLock(owner->inFlightVariantMutex);
                                const auto it = owner->inFlightVariants.find(*key);
                                if (it != owner->inFlightVariants.end() && it->second == job) {
                                    owner->inFlightVariants.erase(it);
                                }
                            }
                            {
                                const std::lock_guard doneLock(job->doneMutex);
                                job->hr = resultHr;
                                job->pso = resultPso;
                                job->finished = true;
                            }
                            job->doneCv.notify_all();
                        }
                    }
                };
                InFlightFinalizer finalizer{this, &inFlightKey, job, E_FAIL, {}, false};

                pso.Reset();
                const char* contextTag = isRectListVariant
                    ? "TranslatedGraphicsRectListPso"
                    : "TranslatedGraphicsVariantPso";
                hr = CreateNativeGraphicsPso(
                    device, *spec, desc, useDepthStencil1, depthStencil1, pso,
                    onFatalHr, contextTag);
                if (SUCCEEDED(hr) && pso && library) {
                    (void)library->StorePipelineWithFingerprint(cacheKey.c_str(), pso.Get(), fp);
                }
                finalizer.resultHr = (SUCCEEDED(hr) && pso) ? S_OK : (FAILED(hr) ? hr : E_FAIL);
                finalizer.resultPso = pso;
                {
                    const std::lock_guard mapLock(inFlightVariantMutex);
                    const auto it = inFlightVariants.find(inFlightKey);
                    if (it != inFlightVariants.end() && it->second == job) {
                        inFlightVariants.erase(it);
                    }
                }
                {
                    const std::lock_guard doneLock(job->doneMutex);
                    job->hr = finalizer.resultHr;
                    job->pso = finalizer.resultPso;
                    job->finished = true;
                }
                job->doneCv.notify_all();
                finalizer.committed = true;
            } else {
                coalescedWait = true;
                std::unique_lock doneLock(job->doneMutex);
                job->doneCv.wait(doneLock, [&] { return job->finished; });
                hr = job->hr;
                pso = job->pso;
            }

            const auto elapsedDelta = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - compileStart).count();
            if (elapsedDelta > 0) {
                cache::ConsumeFramePsoWaitBudgetUs(static_cast<uint64_t>(elapsedDelta), screenPassPriority);
            }
            if (FAILED(hr) || !pso) {
                return FAILED(hr) ? hr : E_FAIL;
            }
        }
        const bool effectiveCacheHit = cacheHit || coalescedWait;
        pack.NoteExternalGraphicsPsoResult(spec->isMesh, true, effectiveCacheHit);
        pack.NoteLazyMaterialized(effectiveCacheHit, fromDedup);
        if (library) {
            library->NoteLazyMaterialized(effectiveCacheHit, fromDedup);
            library->NoteWarmGraphicsPair(
                variantPlan->primarySha256,
                spec->psEntry ? &variantPlan->psSha256 : nullptr,
                spec->isMesh);
        }
        outVariant.pipeline = std::move(pso);
        outVariant.rootSignature = baseRoot;
        outVariant.plan = std::move(variantPlan);
        outVariant.loadedFromCache = effectiveCacheHit;
        outVariant.loadedFromDedup = fromDedup;
        outVariant.isRectListVariant = isRectListVariant;
        outVariant.rectListGsSignatureHash = rectListGsSignatureHash;
        return S_OK;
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

LazyGraphicsPsoMaterializer::~LazyGraphicsPsoMaterializer() = default;

HRESULT LazyGraphicsPsoMaterializer::MaterializeOnFirstBind(
    ID3D12Device* device,
    const cache::PackCache& pack,
    const std::shared_ptr<cache::TranslatedPipelineLibrary>& library,
    const std::shared_ptr<cache::AsyncPsoCompiler>& compiler,
    const std::shared_ptr<const LazyGraphicsPsoSpec>& spec,
    PublishCallback publish,
    bool syncOnMiss,
    FatalHrCallback onFatalHr) noexcept
try
{
    if (!device || !spec || !spec->primaryEntry || !pack.IsLoaded()) {
        return E_INVALIDARG;
    }

    auto tmpl = impl_->GetOrPrepareTemplate(device, pack, *spec);
    if (!tmpl || !tmpl->translatedRoot || !tmpl->basePlanTemplate ||
        tmpl->primaryDxil.empty() || (spec->psEntry && tmpl->psDxil.empty())) {
        pack.NoteGfxSchedRejectPrep();
        return E_FAIL;
    }

    struct PreparedState {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        D3D12_DEPTH_STENCIL_DESC1 depthStencil1{};
        bool useDepthStencil1 = false;
        std::shared_ptr<const cache::PackCache::PreparedGraphicsTemplate> tmpl;
        std::shared_ptr<const cache::TranslatedGraphicsPlan> plan;
        std::shared_ptr<const RectListGsBlob> rectListGs;
        bool isRectListVariant = false;
        uint64_t rectListGsSignatureHash = 0ull;
        uint64_t descFingerprint = 0ull;
    };
    auto state = std::make_shared<PreparedState>();
    state->tmpl = std::move(tmpl);
    state->desc = spec->desc;
    state->depthStencil1 = spec->depthStencil1;
    state->useDepthStencil1 = spec->useDepthStencil1;
    const bool wantRectList = !spec->isMesh &&
        (spec->isRectList || IsXboxRectListTopologyType(spec->desc.PrimitiveTopologyType));
    SanitizeBaseGraphicsDesc(device, state->desc, state->depthStencil1, state->useDepthStencil1);
    if (!spec->isMesh && !spec->inputElements.empty()) {
        state->desc.InputLayout = {
            spec->inputElements.data(),
            static_cast<UINT>(spec->inputElements.size())};
    } else {
        state->desc.InputLayout = {};
    }
    if (spec->isMesh) {
        state->desc.PrimitiveTopologyType = cache::detail::ResolveMeshOutputTopologyType(
            state->tmpl->primaryDxil, state->desc.PrimitiveTopologyType);
    } else {
        state->desc.PrimitiveTopologyType = cache::detail::SanitizeGraphicsPrimitiveTopologyType(
            state->desc.PrimitiveTopologyType);
    }
    state->desc.pRootSignature = state->tmpl->translatedRoot.Get();
    state->desc.VS = {state->tmpl->primaryDxil.data(), state->tmpl->primaryDxil.size()};
    state->desc.PS = spec->psEntry
        ? D3D12_SHADER_BYTECODE{state->tmpl->psDxil.data(), state->tmpl->psDxil.size()}
        : D3D12_SHADER_BYTECODE{};
    state->desc.GS = {};
    if (wantRectList &&
        AttachRectListGs(*state->tmpl, spec->psEntry != nullptr, state->desc, state->rectListGs)) {
        state->isRectListVariant = true;
        state->rectListGsSignatureHash = state->rectListGs->signatureHash;
    }
    state->plan = cache::PackCache::CloneGraphicsPlanWithFixedState(
        *state->tmpl->basePlanTemplate, state->desc, spec->isMesh);
    if (!state->plan) {
        pack.NoteGfxSchedRejectPrep();
        return E_OUTOFMEMORY;
    }
    state->descFingerprint = ComputeGraphicsDescFingerprint(
        *spec, state->desc, state->useDepthStencil1, state->depthStencil1);

    const std::wstring cacheKey = BuildGraphicsPsoCacheKey(
        *state->plan, spec->psEntry != nullptr, state->desc, state->useDepthStencil1,
        state->isRectListVariant, state->rectListGsSignatureHash, state->tmpl->translatedRoot.Get());

    // Fast inline path: check 128-shard in-memory dedup table -> disk PipelineLibrary (<1ms).
    if (library && SUCCEEDED(library->Status())) {
        ComPtr<ID3D12PipelineState> warmPso;
        bool fromDedup = false;
        if (SUCCEEDED(TryLoadGraphicsFromLibrary(
                *library, cacheKey.c_str(), *spec, state->desc,
                state->useDepthStencil1, state->depthStencil1, warmPso, fromDedup)) &&
            warmPso) {
            pack.NoteExternalGraphicsPsoResult(spec->isMesh, true, true);
            pack.NoteLazyMaterialized(true, fromDedup);
            library->NoteLazyMaterialized(true, fromDedup);
            library->NoteWarmGraphicsPair(
                state->plan->primarySha256,
                spec->psEntry ? &state->plan->psSha256 : nullptr,
                spec->isMesh);
            if (publish) {
                MaterializedGraphicsPso mat{};
                mat.pipeline = std::move(warmPso);
                mat.rootSignature = state->tmpl->translatedRoot;
                mat.plan = state->plan;
                mat.loadedFromCache = true;
                mat.loadedFromDedup = fromDedup;
                mat.isRectListVariant = state->isRectListVariant;
                mat.rectListGsSignatureHash = state->rectListGsSignatureHash;
                publish(S_OK, std::move(mat));
            }
            return S_OK;
        }
    }

    // Cold miss path: route through AsyncPsoCompiler (high-priority async by default,
    // or inline sync when syncOnMiss=true; coalesced per cacheKey with zero global lock).
    ComPtr<ID3D12Device> deviceKeep(device);
    const cache::PackCache* packPtr = &pack;
    if (compiler) {
        auto fromCacheFlag = std::make_shared<std::atomic<bool>>(false);
        auto fromDedupFlag = std::make_shared<std::atomic<bool>>(false);
        // Keep distinct owned key copies: MSVC evaluates function arguments right-to-left,
        // so moving cacheKey into the completion lambda while reading it in argument 1
        // would pass an empty key and trigger E_INVALIDARG / prep rejection.
        std::wstring submitKey(cacheKey);
        std::wstring completionKey(cacheKey);
        uint32_t waitTimeoutMs = 0u;
        const bool screenPassPriority = IsScreenPassPriorityDesc(
            spec->isMesh, spec->inputElements.size(), state->desc);
        if (!syncOnMiss) {
            const uint64_t remUs = cache::RemainingFramePsoWaitBudgetUs(screenPassPriority);
            if (remUs > 0ull) {
                const uint64_t remMs = (remUs + 999ull) / 1000ull;
                waitTimeoutMs = remMs > 30000ull ? 30000u : static_cast<uint32_t>(remMs);
                if (!screenPassPriority) {
                    // Allow typical cold graphics/mesh compiles to finish on first bind
                    // while still capping single-PSO stall within the remaining frame budget.
                    constexpr uint32_t kMaxSingleNormalGfxWaitMs = 750u;
                    waitTimeoutMs = (std::min)(waitTimeoutMs, kMaxSingleNormalGfxWaitMs);
                }
            }
        }
        const HRESULT submitHr = compiler->Submit(
            std::move(submitKey),
            [library, spec, state, fromCacheFlag, fromDedupFlag](
                cache::TranslatedPipelineLibrary& libRef, const wchar_t* name,
                ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                // MaterializeOnFirstBind already probed this library inline above.
                if (&libRef == library.get()) {
                    return S_FALSE;
                }
                bool dedup = false;
                const HRESULT hr = TryLoadGraphicsFromLibrary(
                    libRef, name, *spec, state->desc,
                    state->useDepthStencil1, state->depthStencil1, outPso, dedup);
                if (SUCCEEDED(hr) && outPso) {
                    fromCacheFlag->store(true, std::memory_order_relaxed);
                    fromDedupFlag->store(dedup, std::memory_order_relaxed);
                }
                return hr;
            },
            [deviceKeep, spec, state, onFatalHr](ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                const char* tag = state->isRectListVariant
                    ? (state->useDepthStencil1
                        ? "LazyTranslatedGraphicsRectListStreamPso"
                        : "LazyTranslatedGraphicsRectListPso")
                    : ((spec->isMesh || state->useDepthStencil1)
                        ? "LazyTranslatedGraphicsStreamPso"
                        : "LazyTranslatedGraphicsPso");
                return CreateNativeGraphicsPso(
                    deviceKeep.Get(), *spec, state->desc,
                    state->useDepthStencil1, state->depthStencil1, outPso, onFatalHr, tag);
            },
            [spec, state, packPtr, library, publish = std::move(publish),
             fromCacheFlag, fromDedupFlag, keyCopy = std::move(completionKey)](
                HRESULT hr, ComPtr<ID3D12PipelineState> built) {
                const bool fromCache = fromCacheFlag->load(std::memory_order_relaxed);
                const bool fromDedup = fromDedupFlag->load(std::memory_order_relaxed);
                if (SUCCEEDED(hr) && built) {
                    ComPtr<ID3D12PipelineState> builtForCache;
                    if (library && !fromCache) {
                        builtForCache = built;
                    }
                    if (publish) {
                        MaterializedGraphicsPso mat{};
                        mat.pipeline = std::move(built);
                        mat.rootSignature = state->tmpl->translatedRoot;
                        mat.plan = state->plan;
                        mat.loadedFromCache = fromCache;
                        mat.loadedFromDedup = fromDedup;
                        mat.isRectListVariant = state->isRectListVariant;
                        mat.rectListGsSignatureHash = state->rectListGsSignatureHash;
                        publish(S_OK, std::move(mat));
                    }
                    if (builtForCache) {
                        (void)library->StorePipelineWithFingerprint(
                            keyCopy.c_str(), builtForCache.Get(), state->descFingerprint);
                    }
                    packPtr->NoteExternalGraphicsPsoResult(spec->isMesh, true, fromCache);
                    packPtr->NoteLazyMaterialized(fromCache, fromDedup);
                    if (library) {
                        library->NoteLazyMaterialized(fromCache, fromDedup);
                        library->NoteWarmGraphicsPair(
                            state->plan->primarySha256,
                            spec->psEntry ? &state->plan->psSha256 : nullptr,
                            spec->isMesh);
                    }
                } else {
                    packPtr->NoteExternalGraphicsPsoResult(spec->isMesh, false, false);
                    if (publish) {
                        publish(FAILED(hr) ? hr : E_FAIL, MaterializedGraphicsPso{});
                    }
                }
            },
            syncOnMiss, /*highPriority=*/screenPassPriority, waitTimeoutMs);
        if (FAILED(submitHr)) {
            pack.NoteGfxSchedRejectPrep();
        }
        return submitHr;
    }

    // Direct fallback when no AsyncPsoCompiler is attached.
    const bool directScreenPass = IsScreenPassPriorityDesc(
        spec->isMesh, spec->inputElements.size(), state->desc);
    (void)cache::RemainingFramePsoWaitBudgetUs(directScreenPass);
    const auto directCompileStart = std::chrono::steady_clock::now();
    ComPtr<ID3D12PipelineState> built;
    const char* tag = state->isRectListVariant
        ? (state->useDepthStencil1
            ? "LazyTranslatedGraphicsRectListStreamPso"
            : "LazyTranslatedGraphicsRectListPso")
        : ((spec->isMesh || state->useDepthStencil1)
            ? "LazyTranslatedGraphicsStreamPso"
            : "LazyTranslatedGraphicsPso");
    const HRESULT createHr = CreateNativeGraphicsPso(
        device, *spec, state->desc,
        state->useDepthStencil1, state->depthStencil1, built, onFatalHr, tag);
    const auto directElapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - directCompileStart).count();
    if (directElapsed > 0) {
        cache::ConsumeFramePsoWaitBudgetUs(static_cast<uint64_t>(directElapsed), directScreenPass);
    }
    if (FAILED(createHr) || !built) {
        pack.NoteExternalGraphicsPsoResult(spec->isMesh, false, false);
        if (publish) {
            publish(FAILED(createHr) ? createHr : E_FAIL, MaterializedGraphicsPso{});
        }
        return FAILED(createHr) ? createHr : E_FAIL;
    }
    if (library) {
        (void)library->StorePipelineWithFingerprint(cacheKey.c_str(), built.Get(), state->descFingerprint);
        library->NoteLazyMaterialized(false, false);
        library->NoteWarmGraphicsPair(
            state->plan->primarySha256,
            spec->psEntry ? &state->plan->psSha256 : nullptr,
            spec->isMesh);
    }
    pack.NoteExternalGraphicsPsoResult(spec->isMesh, true, false);
    pack.NoteLazyMaterialized(false, false);
    if (publish) {
        MaterializedGraphicsPso mat{};
        mat.pipeline = std::move(built);
        mat.rootSignature = state->tmpl->translatedRoot;
        mat.plan = state->plan;
        mat.isRectListVariant = state->isRectListVariant;
        mat.rectListGsSignatureHash = state->rectListGsSignatureHash;
        publish(S_OK, std::move(mat));
    }
    return S_OK;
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

void LazyGraphicsPsoMaterializer::ResetFramePsoWaitBudget() noexcept
{
    cache::NotifyPresentFrameEnd();
}

void LazyGraphicsPsoMaterializer::ClearTemplateCache() noexcept
{
    for (auto& shard : impl_->shards) {
        std::unique_lock lock(shard.mutex);
        shard.entries.clear();
    }
    impl_->totalCached.store(0u, std::memory_order_relaxed);
}

size_t LazyGraphicsPsoMaterializer::TemplateCacheSize() const noexcept
{
    return impl_->totalCached.load(std::memory_order_relaxed);
}

} // namespace pc_compat::translated_gfx
