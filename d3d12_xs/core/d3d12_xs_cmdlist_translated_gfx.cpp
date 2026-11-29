#include "binding/binding_internal.h"
#include "uma/uma_budget_trim.h"
#include "uma/uma_buffer_refresh.h"
#include "uma/uma_native_root_cbv.h"
#include "../memory/scarlett_translated_page_directory.h"
#include "../scarlett_gpu_written_tracker.h"
#include "../translated/translated_pipeline_library.h"

#include <cstdio>

namespace pc_compat::d3d12_internal {
namespace {

namespace gfx = pc_compat::translated_gfx;
namespace cache = pc_compat::translated_shader_cache;

gfx::TranslatedDrawCounters g_translatedGfxCounters{};
std::atomic<UINT64> g_translatedGfxNoOverlay{0ull};
std::atomic<UINT64> g_gfxTableResolveOom{0ull};
std::atomic<UINT64> g_gfxTableResolveInv{0ull};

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
Translated3DDiagAtomics g_translated3DDiag{};

struct UnregComputePsoTracker {
    static constexpr size_t kCapacity = 16u;
    struct Slot {
        const void* titlePso = nullptr;
        UINT creationSlot = 0u;
        bool hasHash = false;
        std::array<unsigned char, 16> shaderHash{};
        UINT64 hits = 0ull;
    };
    std::mutex mutex;
    std::array<Slot, kCapacity> slots{};
    size_t count = 0u;
    UINT64 overflowHits = 0ull;

    void Record(const void* titlePso,
                const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry* entry) noexcept
    {
        UINT64 newHits = 0ull;
        bool isNew = false;
        const UINT creationSlot = entry ? entry->creationSlot : 0u;
        const bool hasHash = entry ? entry->hasHash : false;
        std::array<unsigned char, 16> hash{};
        if (entry && entry->hasHash) {
            hash = entry->shaderHash;
        }
        {
            const std::lock_guard<std::mutex> lock(mutex);
            for (size_t i = 0u; i < count; ++i) {
                const bool match = hasHash
                    ? (slots[i].hasHash && slots[i].shaderHash == hash)
                    : (slots[i].titlePso == titlePso);
                if (match) {
                    newHits = ++slots[i].hits;
                    break;
                }
            }
            if (newHits == 0ull) {
                if (count < kCapacity) {
                    auto& s = slots[count++];
                    s.titlePso = titlePso;
                    s.creationSlot = creationSlot;
                    s.hasHash = hasHash;
                    s.shaderHash = hash;
                    s.hits = 1ull;
                    newHits = 1ull;
                    isNew = true;
                } else {
                    ++overflowHits;
                }
            }
        }
        if (pc_compat::TraceEnabled() &&
            (isNew || (newHits >= 16ull && (newHits & (newHits - 1ull)) == 0ull))) {
            char hashHex[33] = "none";
            if (hasHash) {
                for (size_t i = 0u; i < 16u; ++i) {
                    (void)std::snprintf(hashHex + i * 2u, 3u, "%02x", static_cast<unsigned>(hash[i]));
                }
            }
            pc_compat::Trace(
                "[pc_compat][ind-skip][cPsoUnreg] pso=%p slot=0x%X hash=%s hits=%llu",
                titlePso, creationSlot, hashHex, static_cast<unsigned long long>(newHits));
        }
    }
};
UnregComputePsoTracker g_unregComputePsoTracker{};

void TryBoundedWaitForPendingGraphicsOverlay(
    const pipeline_binding::GraphicsPipelineRegistry::Binding& binding) noexcept
{
    const auto& slot = binding.translatedOverlay.Slot();
    if (!slot || slot->LoadRaw() || !slot->HasPendingCompilation()) {
        return;
    }
    const uint64_t remUs = cache::RemainingFramePsoWaitBudgetUs(/*screenPassPriority=*/false);
    if (remUs == 0ull) {
        return;
    }
    constexpr uint32_t kMaxRewaitSliceMs = 50u;
    const uint64_t remMs = (remUs + 999ull) / 1000ull;
    const uint32_t waitMs = static_cast<uint32_t>(
        (std::min)(remMs, static_cast<uint64_t>(kMaxRewaitSliceMs)));
    if (waitMs == 0u) {
        return;
    }
    const auto waitStart = std::chrono::steady_clock::now();
    (void)slot->WaitForPendingOverlay(waitMs);
    const uint64_t waitedUs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - waitStart).count());
    cache::ConsumeFramePsoWaitBudgetUs(waitedUs, /*screenPassPriority=*/false);
}

void RecordGfxNoOverlayDiag(
    const pipeline_binding::GraphicsPipelineRegistry::Binding& binding) noexcept
{
    const auto& slot = binding.translatedOverlay.Slot();
    if (slot && (slot->HasPendingCompilation() || slot->LoadRaw())) {
        g_translated3DDiag.gNoOvPending.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }
    g_translated3DDiag.gNoOvFailed.fetch_add(1ull, std::memory_order_relaxed);
    auto& detail = slot ? g_translated3DDiag.gNoOvSlotNoLazy : g_translated3DDiag.gNoOvNoSlot;
    detail.fetch_add(1ull, std::memory_order_relaxed);
}

struct TranslatedIndirectCounters {
    std::atomic<UINT64> execDraw{0ull};
    std::atomic<UINT64> execIndexed{0ull};
    std::atomic<UINT64> execDispatch{0ull};
    std::atomic<UINT64> execDispatchMesh{0ull};
    std::atomic<UINT64> windowCacheHits{0ull};
    std::atomic<UINT64> batchOpens{0ull};
    std::atomic<UINT64> batchAppends{0ull};
    std::atomic<UINT64> computeBatchOpens{0ull};
    std::atomic<UINT64> computeBatchAppends{0ull};
    std::atomic<UINT64> singleClamps{0ull};
    std::atomic<UINT64> singleFastClamps{0ull};
    std::atomic<UINT64> skipped{0ull};
};
TranslatedIndirectCounters g_translatedIndirectCounters{};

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
    std::atomic<UINT64> gfxConst{0ull};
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
TranslatedIndirectSkipBreakdownAtomics g_translatedIndirectSkipBreakdown{};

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
    GfxConst,
    GfxHeap,
    GfxState,
    ClampFail,
    ExecFail,
};

void RecordIndirectSkip(IndirectSkipBucket bucket) noexcept
{
    g_translatedIndirectCounters.skipped.fetch_add(1ull, std::memory_order_relaxed);
    switch (bucket) {
    case IndirectSkipBucket::ClosedOrNull:
        g_translatedIndirectSkipBreakdown.closedOrNull.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case IndirectSkipBucket::NoSigMeta:
        g_translatedIndirectSkipBreakdown.noSigMeta.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case IndirectSkipBucket::RootArgsOrStride:
        g_translatedIndirectSkipBreakdown.rootArgsOrStride.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case IndirectSkipBucket::BadKindOrPayload:
        g_translatedIndirectSkipBreakdown.badKindOrPayload.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case IndirectSkipBucket::SizeLimit:
        g_translatedIndirectSkipBreakdown.sizeLimit.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case IndirectSkipBucket::NoNativeSig:
        g_translatedIndirectSkipBreakdown.noNativeSig.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case IndirectSkipBucket::ArgResolve:
        g_translatedIndirectSkipBreakdown.argResolve.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case IndirectSkipBucket::CountResolve:
        g_translatedIndirectSkipBreakdown.countResolve.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case IndirectSkipBucket::ComputeNoPso:
        g_translatedIndirectSkipBreakdown.computeNoPso.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case IndirectSkipBucket::GfxNoPso:
        g_translatedIndirectSkipBreakdown.gfxNoPso.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case IndirectSkipBucket::GfxNoOverlay:
        g_translatedIndirectSkipBreakdown.gfxNoOverlay.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case IndirectSkipBucket::GfxPolicyOrRoot:
        g_translatedIndirectSkipBreakdown.gfxPolicyOrRoot.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case IndirectSkipBucket::GfxPending:
        g_translatedIndirectSkipBreakdown.gfxPending.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case IndirectSkipBucket::GfxConst:
        g_translatedIndirectSkipBreakdown.gfxConst.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case IndirectSkipBucket::GfxHeap:
        g_translatedIndirectSkipBreakdown.gfxHeap.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case IndirectSkipBucket::GfxState:
        g_translatedIndirectSkipBreakdown.gfxState.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case IndirectSkipBucket::ClampFail:
        g_translatedIndirectSkipBreakdown.clampFail.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case IndirectSkipBucket::ExecFail:
        g_translatedIndirectSkipBreakdown.execFail.fetch_add(1ull, std::memory_order_relaxed);
        break;
    }
}

constexpr UINT kScarlettRectListTopology = 17u;
constexpr UINT kScarlettQuadListTopology19 = 19u;
constexpr UINT kScarlettQuadListTopology32 = 32u;
constexpr UINT kXboxExtendedDispatchArgType = 0x69u;
constexpr UINT kXboxDispatchMeshXArgType = 0x6Bu;
constexpr UINT kInitialIndirectClampScratchBytes = 256u * 1024u;
constexpr UINT kMaxIndirectClampScratchBytes = 64u * 1024u * 1024u;

struct SkipBreakdownAtomics {
    std::atomic<UINT64> recording{0ull};
    std::atomic<UINT64> pendingCustom{0ull};
    std::atomic<UINT64> constant{0ull};
    std::atomic<UINT64> heaps{0ull};
    std::atomic<UINT64> providerNoPlan{0ull};
    std::atomic<UINT64> providerRtv{0ull};
    std::atomic<UINT64> providerDsv{0ull};
    std::atomic<UINT64> providerStride{0ull};
    std::atomic<UINT64> providerOther{0ull};
    std::atomic<UINT64> topology{0ull};
    std::atomic<UINT64> iaStage{0ull};
    std::atomic<UINT64> strides{0ull};
    std::atomic<UINT64> lifetime{0ull};
};
SkipBreakdownAtomics g_translatedGfxSkipBreakdown{};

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

void RecordPreSkip(SkipBucket bucket) noexcept
{
    switch (bucket) {
    case SkipBucket::Recording:
        g_translatedGfxSkipBreakdown.recording.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case SkipBucket::PendingCustom:
        g_translatedGfxSkipBreakdown.pendingCustom.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case SkipBucket::Constant:
        g_translatedGfxSkipBreakdown.constant.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case SkipBucket::Heaps:
        g_translatedGfxSkipBreakdown.heaps.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case SkipBucket::ProviderNoPlan:
        g_translatedGfxSkipBreakdown.providerNoPlan.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case SkipBucket::ProviderRtv:
        g_translatedGfxSkipBreakdown.providerRtv.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case SkipBucket::ProviderDsv:
        g_translatedGfxSkipBreakdown.providerDsv.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case SkipBucket::ProviderStride:
        g_translatedGfxSkipBreakdown.providerStride.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case SkipBucket::ProviderOther:
        g_translatedGfxSkipBreakdown.providerOther.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case SkipBucket::Topology:
        g_translatedGfxSkipBreakdown.topology.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case SkipBucket::IaStage:
        g_translatedGfxSkipBreakdown.iaStage.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case SkipBucket::Strides:
        g_translatedGfxSkipBreakdown.strides.fetch_add(1ull, std::memory_order_relaxed);
        break;
    case SkipBucket::Lifetime:
        g_translatedGfxSkipBreakdown.lifetime.fetch_add(1ull, std::memory_order_relaxed);
        break;
    }
}

SkipBucket ClassifyProviderSkipBucket(const char* reason) noexcept
{
    if (!reason) {
        return SkipBucket::ProviderOther;
    }
    const std::string_view sv(reason);
    if (sv == "skip=provider-no-plan") {
        return SkipBucket::ProviderNoPlan;
    }
    if (sv == "skip=provider-rtv-count-mismatch" || sv == "skip=provider-rtv-format-mismatch") {
        return SkipBucket::ProviderRtv;
    }
    if (sv == "skip=provider-dsv-format-mismatch") {
        return SkipBucket::ProviderDsv;
    }
    if (sv == "skip=provider-stride-buffer-unavailable") {
        return SkipBucket::ProviderStride;
    }
    return SkipBucket::ProviderOther;
}

ID3D12Device* ResolveDesktopDevice(const ScarlettCommandList& list, ComPtr<ID3D12Device>& hold) noexcept
{
    if (list.cachedDesktopDevice) {
        return list.cachedDesktopDevice.Get();
    }
    if (list.desktop && SUCCEEDED(list.desktop->GetDevice(IID_PPV_ARGS(hold.GetAddressOf())))) {
        return hold.Get();
    }
    return nullptr;
}

void NotifyUmaGpuBufferCopyForIndirectClamp(const void* listKey, ID3D12Resource* dstBuffer) noexcept
{
    if (listKey && dstBuffer) {
        const_cast<ScarlettCommandList*>(static_cast<const ScarlettCommandList*>(listKey))
            ->NotifyIndirectClampBarrierOrWrite(dstBuffer);
    }
}

UmaBufferRefreshContext MakeTranslatedBufRefreshCtx(
    ScarlettCommandList& list,
    ComPtr<ID3D12Device>& devHold,
    bool* recordedGpuCopy) noexcept
{
    UmaBufferRefreshContext ctx{};
    ctx.device = ResolveDesktopDevice(list, devHold);
    ctx.cmdList = list.desktop.Get();
    ctx.transferResources = &list.transferResources;
    ctx.resourceRegistry = list.resourceRegistry.get();
    ctx.listKey = &list;
    ctx.computeRecording = &list.computeRecording;
    ctx.listGeneration = list.recordingGeneration ^ (list.cpuCopyMutationEpoch << 32u);
    ctx.frameKey = list.activePassShared
        ? (list.activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
        : 0ull;
    ctx.outRecordedGpuCopy = recordedGpuCopy;
    ctx.onGpuBufferCopy = &NotifyUmaGpuBufferCopyForIndirectClamp;
    return ctx;
}

struct LiveStrideBufferHook {
    ID3D12Resource* (*acquire)(const ScarlettCommandList& list) noexcept = nullptr;
};
LiveStrideBufferHook g_liveStrideHook{};

struct TranslatedResolvers {
    struct CachedTable {
        UINT64 titleHandle = 0ull;
        UINT tableCount = 0u;
        gfx::ResolvedGraphicsTable resolved{};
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
    };
    ScarlettCommandList& list;
    const TranslatedGraphicsReadyState& ready;
    std::shared_ptr<const scarlett_compute::RootSignatureCatalog::Entry> titleRootEntry;
    const cache::TranslatedGraphicsPlan& plan;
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
    bool recordedUavShadowSync = false;
    UINT lastBoundedRootViewByteBias = 0u;
    HRESULT lastTableResolveHr = S_OK;
    ID3D12DescriptorHeap* boundViewHeap = nullptr;
};

bool TraceTranslatedGfxDrawsEnabled() noexcept;
bool RetainResource(ScarlettCommandList& list, ID3D12Resource* resource) noexcept;

bool IsDynamicUmaTextureFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_A8_UNORM:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return true;
    default:
        return false;
    }
}

struct TranslatedUmaSyncListCache {
    struct Entry {
        const ScarlettCommandList* list = nullptr;
        UINT64 generation = 0ull;
        const ID3D12Resource* resource = nullptr;
        UINT64 touchedFrame = 0ull;
        bool isTouchEligibleTexture = false;
    };

    static constexpr size_t kSetCount = 256u;
    static constexpr size_t kWays = 4u;
    static_assert((kSetCount & (kSetCount - 1u)) == 0u);
    static_assert((kWays & (kWays - 1u)) == 0u);

    std::array<std::array<Entry, kWays>, kSetCount> sets{};
    std::array<uint8_t, kSetCount> nextWay{};

    static size_t SetIndex(const ScarlettCommandList* list, UINT64 gen, const ID3D12Resource* res) noexcept
    {
        uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res)) ^
                     (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(list)) * 0x9E3779B185EBCA87ull) ^
                     (gen * 0xBF58476D1CE4E5B9ull);
        x ^= x >> 30u;
        x *= 0xBF58476D1CE4E5B9ull;
        x ^= x >> 27u;
        return static_cast<size_t>(x) & (kSetCount - 1u);
    }

    Entry* Find(const ScarlettCommandList* list, UINT64 gen, const ID3D12Resource* res) noexcept
    {
        const size_t setIdx = SetIndex(list, gen, res);
        auto& ways = sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].list == list && ways[w].generation == gen && ways[w].resource == res) {
                return &ways[w];
            }
        }
        return nullptr;
    }

    void Insert(const ScarlettCommandList* list,
                UINT64 gen,
                const ID3D12Resource* res,
                UINT64 touchedFrame,
                bool isTouchEligibleTexture) noexcept
    {
        const size_t setIdx = SetIndex(list, gen, res);
        auto& ways = sets[setIdx];
        const size_t victim = static_cast<size_t>(nextWay[setIdx]++ & (kWays - 1u));
        ways[victim] = Entry{list, gen, res, touchedFrame, isTouchEligibleTexture};
    }
};

thread_local TranslatedUmaSyncListCache g_translatedUmaListCache{};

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
        gfx::ResolvedGraphicsTable resolved{};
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
                           uint64_t halfViewSig) noexcept
    {
        uint64_t x = handle ^
                     (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(list)) * 0x9E3779B185EBCA87ull) ^
                     (gen * 0xBF58476D1CE4E5B9ull) ^
                     (static_cast<uint64_t>(count) * 0x94D049BB133111EBull) ^
                     (halfViewSig * 0x517CC1B727220A95ull);
        x ^= x >> 30u;
        x *= 0xBF58476D1CE4E5B9ull;
        x ^= x >> 27u;
        return static_cast<size_t>(x) & (kSetCount - 1u);
    }

    Entry* Find(const ScarlettCommandList* list, UINT64 gen, UINT64 copyEpoch,
                UINT64 handle, UINT count, uint64_t bridgeEpoch, uint64_t heapGen,
                uint64_t halfViewSig = 0ull) noexcept
    {
        const size_t setIdx = SetIndex(list, gen, handle, count, halfViewSig);
        auto& ways = sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].list == list && ways[w].generation == gen &&
                ways[w].cpuCopyEpoch == copyEpoch &&
                ways[w].titleHandle == handle && ways[w].tableCount == count &&
                ways[w].bridgeEpoch == bridgeEpoch &&
                ways[w].heapGen == heapGen &&
                ways[w].halfViewSig == halfViewSig) {
                return &ways[w];
            }
        }
        return nullptr;
    }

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
                const gfx::ResolvedGraphicsTable& resolved,
                UINT64 aliasTwinCreateSeq = 0ull,
                UINT boundAliasTwinCount = 0u,
                const std::array<ID3D12Resource*, 8u>& boundAliasTwins = {},
                UINT writtenAliasSourceCount = 0u,
                const std::array<ID3D12Resource*, 8u>& writtenAliasSources = {},
                uint64_t bridgeEpoch = 0ull,
                uint64_t heapGen = 0ull,
                uint64_t halfViewSig = 0ull) noexcept
    {
        const size_t setIdx = SetIndex(list, gen, handle, count, halfViewSig);
        auto& ways = sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].list == list && ways[w].generation == gen &&
                ways[w].titleHandle == handle && ways[w].tableCount == count &&
                ways[w].halfViewSig == halfViewSig) {
                ways[w] = Entry{
                    list, gen, copyEpoch, handle, count, digestLo, digestHi,
                    leaseIndex, leasePtr, isDirectVisible, umaBuffersRefreshed, resolved,
                    aliasTwinCreateSeq, boundAliasTwinCount, boundAliasTwins,
                    writtenAliasSourceCount, writtenAliasSources,
                    bridgeEpoch, heapGen, halfViewSig};
                return;
            }
        }
        const size_t victim = static_cast<size_t>(nextWay[setIdx]++ & (kWays - 1u));
        ways[victim] = Entry{
            list, gen, copyEpoch, handle, count, digestLo, digestHi,
            leaseIndex, leasePtr, isDirectVisible, umaBuffersRefreshed, resolved,
            aliasTwinCreateSeq, boundAliasTwinCount, boundAliasTwins,
            writtenAliasSourceCount, writtenAliasSources,
            bridgeEpoch, heapGen, halfViewSig};
    }
};

thread_local TranslatedTableLeaseListCache g_translatedTableLeaseCache{};

struct TranslatedGfxBindFilterStats {
    std::atomic<UINT64> heapScanDedup{0ull};
    std::atomic<UINT64> strideDescDedup{0ull};
    std::atomic<UINT64> omDedup{0ull};
    std::atomic<UINT64> viewportDedup{0ull};
    std::atomic<UINT64> scissorDedup{0ull};
    std::atomic<UINT64> stencilDedup{0ull};
    std::atomic<UINT64> blendDedup{0ull};
    std::atomic<UINT64> depthBoundsDedup{0ull};
    std::atomic<UINT64> tableCacheHits{0ull};
    std::atomic<UINT64> tableUmaSkips{0ull};
    std::atomic<UINT64> postBarrierMerges{0ull};
    std::atomic<UINT64> deferredBarrierSkips{0ull};
};
TranslatedGfxBindFilterStats g_translatedGfxBindFilterStats{};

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
    UINT64 indirectWindowEpoch = 1ull;
    UINT64 indirectUploadEpoch = 1ull;

    void ResetOmRsState() noexcept
    {
        streakActive = false;
        lastTranslatedRoot = nullptr;
        omValid = false;
        vpValid = false;
        scValid = false;
        stencilValid = false;
        blendValid = false;
        depthBoundsValid = false;
    }

    void EnsureList(const ScarlettCommandList& cmdList) noexcept
    {
        ID3D12GraphicsCommandList* const curDesktop = cmdList.desktop.Get();
        if (list != &cmdList || generation != cmdList.recordingGeneration || desktop != curDesktop) {
            list = &cmdList;
            generation = cmdList.recordingGeneration;
            desktop = curDesktop;
            cachedHeapCount = 0u;
            cachedHeaps = {};
            cachedViewHeap = nullptr;
            cachedSamplerHeap = nullptr;
            cachedStrideRes = nullptr;
            cachedStrideVa = 0ull;
            cachedStrideBytes = 0ull;
            cachedStrideValid = false;
            hasViewportBind = false;
            hasScissorBind = false;
            ++indirectWindowEpoch;
            ++indirectUploadEpoch;
            ResetOmRsState();
            return;
        }
        if (streakActive &&
            (!cmdList.desktopGraphicsRootClobbered ||
             cmdList.activeDesktopGraphicsRoot != lastTranslatedRoot)) {
            ResetOmRsState();
        }
    }

    void InvalidateStreak(const ScarlettCommandList* cmdList) noexcept
    {
        if (list == cmdList) {
            ResetOmRsState();
        }
    }

    void InvalidateOm(const ScarlettCommandList* cmdList) noexcept
    {
        if (list == cmdList) {
            omValid = false;
        }
    }

    void Invalidate(const ScarlettCommandList* cmdList) noexcept
    {
        if (list == cmdList) {
            list = nullptr;
            generation = 0ull;
            desktop = nullptr;
            cachedHeapCount = 0u;
            cachedHeaps = {};
            cachedViewHeap = nullptr;
            cachedSamplerHeap = nullptr;
            cachedStrideRes = nullptr;
            cachedStrideVa = 0ull;
            cachedStrideBytes = 0ull;
            cachedStrideValid = false;
            hasViewportBind = false;
            hasScissorBind = false;
            ++indirectWindowEpoch;
            ++indirectUploadEpoch;
            ResetOmRsState();
        }
    }

    void MarkStreakCommitted(const ScarlettCommandList& cmdList, ID3D12RootSignature* targetRoot) noexcept
    {
        if (list == &cmdList && generation == cmdList.recordingGeneration &&
            desktop == cmdList.desktop.Get()) {
            lastTranslatedRoot = targetRoot;
            streakActive = true;
        }
    }
};
thread_local TranslatedGfxBindFilterCache g_translatedGfxBindFilter{};

std::atomic<int> g_deferredOutputBarriersSetting{-1}; // -1=uninit, 0=off, 1=on

bool DeferredOutputBarriersEnabled() noexcept
{
    int val = g_deferredOutputBarriersSetting.load(std::memory_order_acquire);
    if (val < 0) {
        int resolved = 1;
        char envBuf[16]{};
        const DWORD envLen = GetEnvironmentVariableA(
            "PC_COMPAT_D3D12_DEFER_OUTPUT_BARRIERS", envBuf, static_cast<DWORD>(sizeof(envBuf)));
        if (envLen > 0u && envLen < sizeof(envBuf) && envBuf[0] == '0') {
            resolved = 0;
        }
        int expected = -1;
        if (g_deferredOutputBarriersSetting.compare_exchange_strong(
                expected, resolved, std::memory_order_acq_rel, std::memory_order_acquire)) {
            val = resolved;
        } else {
            val = expected;
        }
    }
    return val != 0;
}

UINT ResolveMaxIndirectDispatchMeshGroups() noexcept
{
    static const UINT kCap = []() noexcept -> UINT {
        // DispatchMeshX supplies a single group count, limited by the desktop X axis.
        constexpr UINT kDefaultCap = 65535u;
        char envBuf[32]{};
        const DWORD envLen = GetEnvironmentVariableA(
            "PC_COMPAT_D3D12_MAX_INDIRECT_MESH_GROUPS", envBuf, static_cast<DWORD>(sizeof(envBuf)));
        if (envLen == 0u || envLen >= sizeof(envBuf)) {
            return kDefaultCap;
        }
        char* endPtr = nullptr;
        const unsigned long parsed = std::strtoul(envBuf, &endPtr, 10);
        if (endPtr == envBuf || *endPtr != '\0') {
            return kDefaultCap;
        }
        if (parsed > pc_compat::ScarlettIndirectClampPass::kMaxTotalDispatchMeshGroups) {
            return pc_compat::ScarlettIndirectClampPass::kMaxTotalDispatchMeshGroups;
        }
        return static_cast<UINT>(parsed);
    }();
    return kCap;
}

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

    static TranslatedOutputBarrierTracker& Instance() noexcept
    {
        static auto* s_inst = new TranslatedOutputBarrierTracker();
        return *s_inst;
    }

    // Updates tracked states for desktopList to desired[0..desiredCount-1], filling
    // outBarriers with the minimal delta transitions (returning removed attachments
    // to COMMON and transitioning new/changed attachments to their target states).
    UINT UpdateAndComputeDeltaBarriers(
        ID3D12GraphicsCommandList* desktopList,
        const AttachmentState* desired,
        UINT desiredCount,
        std::array<D3D12_RESOURCE_BARRIER, kMaxTrackedAttachments * 2u>& outBarriers) noexcept
    {
        if (!desktopList) {
            return 0u;
        }
        auto& shard = shards_[ShardIndex(desktopList)];
        UINT barrierCount = 0u;
        UINT skippedCount = 0u;
        AcquireSRWLockExclusive(&shard.lock);
        auto it = shard.lists.find(desktopList);
        const ListEntry prev = (it != shard.lists.end()) ? it->second : ListEntry{};

        // Transition any previously active RT/DS not in desired back to COMMON,
        // or directly to its new state if still bound with a different state.
        for (UINT i = 0u; i < prev.count; ++i) {
            bool foundInDesired = false;
            D3D12_RESOURCE_STATES newState = D3D12_RESOURCE_STATE_COMMON;
            for (UINT j = 0u; j < desiredCount; ++j) {
                if (desired[j].resource == prev.items[i].resource) {
                    foundInDesired = true;
                    newState = desired[j].state;
                    break;
                }
            }
            if (!foundInDesired) {
                if (prev.items[i].state != D3D12_RESOURCE_STATE_COMMON &&
                    barrierCount < outBarriers.size()) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition.pResource = prev.items[i].resource;
                    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    b.Transition.StateBefore = prev.items[i].state;
                    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                    outBarriers[barrierCount++] = b;
                }
            } else if (newState != prev.items[i].state) {
                if (barrierCount < outBarriers.size()) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition.pResource = prev.items[i].resource;
                    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    b.Transition.StateBefore = prev.items[i].state;
                    b.Transition.StateAfter = newState;
                    outBarriers[barrierCount++] = b;
                }
            } else {
                ++skippedCount;
            }
        }

        // Transition newly bound RT/DS from COMMON to their desired states.
        for (UINT j = 0u; j < desiredCount; ++j) {
            bool wasInPrev = false;
            for (UINT i = 0u; i < prev.count; ++i) {
                if (prev.items[i].resource == desired[j].resource) {
                    wasInPrev = true;
                    break;
                }
            }
            if (!wasInPrev && desired[j].state != D3D12_RESOURCE_STATE_COMMON &&
                barrierCount < outBarriers.size()) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = desired[j].resource;
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                b.Transition.StateAfter = desired[j].state;
                outBarriers[barrierCount++] = b;
            }
        }

        if (desiredCount == 0u) {
            if (it != shard.lists.end()) {
                shard.lists.erase(it);
                activeListCount_.fetch_sub(1u, std::memory_order_release);
            }
        } else {
            ListEntry next{};
            next.count = (std::min)(desiredCount, static_cast<UINT>(kMaxTrackedAttachments));
            for (UINT j = 0u; j < next.count; ++j) {
                next.items[j] = desired[j];
            }
            if (it != shard.lists.end()) {
                it->second = next;
            } else {
                try {
                    shard.lists.emplace(desktopList, next);
                    activeListCount_.fetch_add(1u, std::memory_order_release);
                } catch (...) {
                }
            }
        }
        ReleaseSRWLockExclusive(&shard.lock);
        if (skippedCount > 0u) {
            g_translatedGfxBindFilterStats.deferredBarrierSkips.fetch_add(
                skippedCount, std::memory_order_relaxed);
        }
        return barrierCount;
    }

    void Flush(ID3D12GraphicsCommandList* desktopList) noexcept
    {
        if (!desktopList) {
            return;
        }
        auto& shard = shards_[ShardIndex(desktopList)];
        shard.flushEpochs[BucketIndex(desktopList)].fetch_add(1ull, std::memory_order_release);
        if (desktopList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
            return;
        }
        if (activeListCount_.load(std::memory_order_acquire) == 0u) {
            return;
        }
        ListEntry prev{};
        bool hadEntry = false;
        AcquireSRWLockExclusive(&shard.lock);
        auto it = shard.lists.find(desktopList);
        if (it != shard.lists.end()) {
            prev = it->second;
            shard.lists.erase(it);
            activeListCount_.fetch_sub(1u, std::memory_order_release);
            hadEntry = true;
        }
        ReleaseSRWLockExclusive(&shard.lock);
        if (!hadEntry || prev.count == 0u) {
            return;
        }
        std::array<D3D12_RESOURCE_BARRIER, kMaxTrackedAttachments> barriers{};
        UINT count = 0u;
        for (UINT i = 0u; i < prev.count; ++i) {
            if (prev.items[i].resource && prev.items[i].state != D3D12_RESOURCE_STATE_COMMON) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = prev.items[i].resource;
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.Transition.StateBefore = prev.items[i].state;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                barriers[count++] = b;
            }
        }
        if (count > 0u) {
            desktopList->ResourceBarrier(count, barriers.data());
        }
    }

    UINT64 ShardEpoch(const ID3D12GraphicsCommandList* desktopList) const noexcept
    {
        if (!desktopList) {
            return 0ull;
        }
        return shards_[ShardIndex(desktopList)].flushEpochs[BucketIndex(desktopList)].load(
            std::memory_order_acquire) + 1ull;
    }

    D3D12_RESOURCE_STATES LookupState(
        ID3D12GraphicsCommandList* desktopList,
        const ID3D12Resource* resource) noexcept
    {
        if (!desktopList || !resource || activeListCount_.load(std::memory_order_acquire) == 0u) {
            return D3D12_RESOURCE_STATE_COMMON;
        }
        auto& shard = shards_[ShardIndex(desktopList)];
        D3D12_RESOURCE_STATES result = D3D12_RESOURCE_STATE_COMMON;
        AcquireSRWLockShared(&shard.lock);
        const auto it = shard.lists.find(desktopList);
        if (it != shard.lists.end()) {
            const auto& entry = it->second;
            for (UINT i = 0u; i < entry.count; ++i) {
                if (entry.items[i].resource == resource) {
                    result = entry.items[i].state;
                    break;
                }
            }
        }
        ReleaseSRWLockShared(&shard.lock);
        return result;
    }

private:
    static uint64_t HashListPtr(const ID3D12GraphicsCommandList* list) noexcept
    {
        uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(list));
        x ^= x >> 33u;
        x *= 0xFF51AFD7ED558CCDull;
        x ^= x >> 33u;
        return x;
    }

    static size_t ShardIndex(const ID3D12GraphicsCommandList* list) noexcept
    {
        return static_cast<size_t>(HashListPtr(list)) & (kShardCount - 1u);
    }

    static size_t BucketIndex(const ID3D12GraphicsCommandList* list) noexcept
    {
        return static_cast<size_t>(HashListPtr(list) >> 4u) & (kEpochBucketsPerShard - 1u);
    }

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

UINT64 MakeIndirectWindowEpoch(const ScarlettCommandList& list) noexcept
{
    g_translatedGfxBindFilter.EnsureList(list);
    const UINT64 localEpoch = g_translatedGfxBindFilter.indirectWindowEpoch;
    const UINT64 barrierEpoch =
        TranslatedOutputBarrierTracker::Instance().ShardEpoch(list.desktop.Get());
    const UINT64 writeEpoch =
        list.cpuCopyMutationEpoch ^
        (list.indirectClampBarrierEpoch * 0x2545F4914F6CDD1Dull) ^
        (static_cast<UINT64>(list.frameMarkerUploads.size()) * 0xBF58476D1CE4E5B9ull) ^
        (static_cast<UINT64>(list.deferredCompletionWrites.size()) * 0x94D049BB133111EBull);
    return (localEpoch * 0x9E3779B185EBCA87ull) ^ barrierEpoch ^ writeEpoch;
}

// Epoch for indirect argument buffers in UPLOAD and GPU_UPLOAD heaps.
// Invalidates on list/generation changes, CPU copy mutations, and UMA syncs,
// but not on GPU shader UAV writes (both heap types use GENERIC_READ).
UINT64 MakeIndirectUploadEpoch(const ScarlettCommandList& list) noexcept
{
    g_translatedGfxBindFilter.EnsureList(list);
    const UINT64 uploadEpoch = g_translatedGfxBindFilter.indirectUploadEpoch;
    return (uploadEpoch * 0x9E3779B185EBCA87ull) ^
           (list.recordingGeneration * 0xBF58476D1CE4E5B9ull) ^
           list.cpuCopyMutationEpoch;
}

UINT64 CurrentTranslatedFrameIndex(const ScarlettCommandList& list) noexcept
{
    if (list.activePassShared) {
        return list.activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull;
    }
    return 0ull;
}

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

    static SharedReadOnlyTableLeaseCache& Instance() noexcept
    {
        static auto* s_instance = []() noexcept {
            auto* inst = new SharedReadOnlyTableLeaseCache();
            pc_compat::scarlett_compute::RegisterBridgeLeaseEvictHook(
                [](const Bridge* bridge) noexcept {
                    SharedReadOnlyTableLeaseCache::Instance().EvictForBridge(bridge);
                });
            return inst;
        }();
        return *s_instance;
    }

    bool Lookup(const Bridge* bridgePtr,
                UINT64 titleHandle,
                UINT tableCount,
                uint64_t digestLo,
                uint64_t digestHi,
                uint64_t bridgeEpoch,
                uint64_t heapGen,
                UINT64 curFrame,
                gfx::ResolvedGraphicsTable& outResolved,
                ComPtr<Lease>& outLease,
                uint64_t halfViewSig = 0ull) noexcept
    {
        outLease.Reset();
        if (!bridgePtr || titleHandle == 0ull || tableCount == 0u || tableCount > kMaxCachedTableCount) {
            return false;
        }
        auto& shard = shards_[ShardIndex(bridgePtr, titleHandle, tableCount, halfViewSig)];
        AcquireSRWLockShared(&shard.lock);
        bool hit = false;
        for (size_t i = 0u; i < shard.count; ++i) {
            const auto& e = shard.entries[i];
            if (e.bridgePtr != bridgePtr || e.titleHandle != titleHandle ||
                e.tableCount != tableCount || e.digestLo != digestLo || e.digestHi != digestHi ||
                e.bridgeEpoch != bridgeEpoch || e.heapGen != heapGen ||
                e.halfViewSig != halfViewSig) {
                continue;
            }
            if (!e.lease || e.lease->Count() != tableCount || e.bridgeWeak.expired()) {
                continue;
            }
            if (curFrame != 0ull && e.lastUsedFrame != 0ull &&
                curFrame > e.lastUsedFrame + kMaxFrameAge) {
                continue;
            }
            outResolved = e.resolved;
            outLease = e.lease;
            hit = true;
            break;
        }
        ReleaseSRWLockShared(&shard.lock);
        return hit;
    }

    void Insert(const std::shared_ptr<const Bridge>& bridge,
                UINT64 titleHandle,
                UINT tableCount,
                uint64_t digestLo,
                uint64_t digestHi,
                uint64_t bridgeEpoch,
                uint64_t heapGen,
                UINT64 curFrame,
                const gfx::ResolvedGraphicsTable& resolved,
                Lease* lease,
                uint64_t halfViewSig = 0ull) noexcept
    {
        if (!bridge || !lease || titleHandle == 0ull || tableCount == 0u ||
            tableCount > kMaxCachedTableCount || lease->Count() != tableCount) {
            return;
        }
        const Bridge* const bridgePtr = bridge.get();
        auto& shard = shards_[ShardIndex(bridgePtr, titleHandle, tableCount, halfViewSig)];
        std::array<ComPtr<Lease>, kMaxEntriesPerShard> evicted{};
        size_t evictedCount = 0u;
        AcquireSRWLockExclusive(&shard.lock);
        // Purge expired bridges or aged-out frames first.
        size_t writeIdx = 0u;
        for (size_t i = 0u; i < shard.count; ++i) {
            auto& e = shard.entries[i];
            const bool stale = !e.lease || e.bridgeWeak.expired() ||
                e.heapGen != heapGen ||
                (e.bridgePtr == bridgePtr && e.bridgeEpoch != bridgeEpoch) ||
                (curFrame != 0ull && e.lastUsedFrame != 0ull && curFrame > e.lastUsedFrame + kMaxFrameAge);
            if (stale) {
                if (e.lease) {
                    totalSlots_.fetch_sub(e.tableCount, std::memory_order_relaxed);
                    evicted[evictedCount++] = std::move(e.lease);
                }
                e = {};
                continue;
            }
            if (writeIdx != i) {
                shard.entries[writeIdx] = std::move(e);
                e = {};
            }
            ++writeIdx;
        }
        shard.count = writeIdx;

        const uint64_t seq = ++shard.seq;
        for (size_t i = 0u; i < shard.count; ++i) {
            auto& e = shard.entries[i];
            if (e.bridgePtr == bridgePtr && e.titleHandle == titleHandle &&
                e.tableCount == tableCount && e.halfViewSig == halfViewSig) {
                if (e.lease.Get() != lease) {
                    if (e.lease && evictedCount < evicted.size()) {
                        evicted[evictedCount++] = std::move(e.lease);
                    }
                    e.lease = lease;
                }
                e.bridgeWeak = bridge;
                e.digestLo = digestLo;
                e.digestHi = digestHi;
                e.bridgeEpoch = bridgeEpoch;
                e.heapGen = heapGen;
                e.halfViewSig = halfViewSig;
                e.resolved = resolved;
                e.lastUsedFrame = curFrame;
                e.lruSeq = seq;
                ReleaseSRWLockExclusive(&shard.lock);
                return;
            }
        }

        const UINT curTotal = totalSlots_.load(std::memory_order_relaxed);
        if (shard.count < kMaxEntriesPerShard && curTotal + tableCount <= kMaxTotalCachedSlots) {
            auto& dst = shard.entries[shard.count++];
            dst.bridgeWeak = bridge;
            dst.bridgePtr = bridgePtr;
            dst.titleHandle = titleHandle;
            dst.tableCount = tableCount;
            dst.digestLo = digestLo;
            dst.digestHi = digestHi;
            dst.bridgeEpoch = bridgeEpoch;
            dst.heapGen = heapGen;
            dst.halfViewSig = halfViewSig;
            dst.resolved = resolved;
            dst.lease = lease;
            dst.lastUsedFrame = curFrame;
            dst.lruSeq = seq;
            totalSlots_.fetch_add(tableCount, std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&shard.lock);
            return;
        }

        if (shard.count > 0u) {
            size_t victimIdx = 0u;
            for (size_t i = 1u; i < shard.count; ++i) {
                if (shard.entries[i].lruSeq < shard.entries[victimIdx].lruSeq) {
                    victimIdx = i;
                }
            }
            auto& victim = shard.entries[victimIdx];
            const UINT victimSlots = victim.lease ? victim.tableCount : 0u;
            if (curTotal >= victimSlots && (curTotal - victimSlots) + tableCount <= kMaxTotalCachedSlots) {
                if (victim.lease && evictedCount < evicted.size()) {
                    evicted[evictedCount++] = std::move(victim.lease);
                }
                if (victimSlots > 0u) {
                    totalSlots_.fetch_sub(victimSlots, std::memory_order_relaxed);
                }
                victim.bridgeWeak = bridge;
                victim.bridgePtr = bridgePtr;
                victim.titleHandle = titleHandle;
                victim.tableCount = tableCount;
                victim.digestLo = digestLo;
                victim.digestHi = digestHi;
                victim.bridgeEpoch = bridgeEpoch;
                victim.heapGen = heapGen;
                victim.halfViewSig = halfViewSig;
                victim.resolved = resolved;
                victim.lease = lease;
                victim.lastUsedFrame = curFrame;
                victim.lruSeq = seq;
                totalSlots_.fetch_add(tableCount, std::memory_order_relaxed);
            }
        }
        ReleaseSRWLockExclusive(&shard.lock);
        // evicted leases release outside the SRW lock.
    }

    void EvictForBridge(const Bridge* bridgePtr) noexcept
    {
        if (!bridgePtr) {
            return;
        }
        for (auto& shard : shards_) {
            std::array<ComPtr<Lease>, kMaxEntriesPerShard> evicted{};
            size_t evictedCount = 0u;
            AcquireSRWLockExclusive(&shard.lock);
            size_t writeIdx = 0u;
            for (size_t i = 0u; i < shard.count; ++i) {
                auto& e = shard.entries[i];
                if (e.bridgePtr == bridgePtr || e.bridgeWeak.expired()) {
                    if (e.lease) {
                        totalSlots_.fetch_sub(e.tableCount, std::memory_order_relaxed);
                        evicted[evictedCount++] = std::move(e.lease);
                    }
                    e = {};
                    continue;
                }
                if (writeIdx != i) {
                    shard.entries[writeIdx] = std::move(e);
                    e = {};
                }
                ++writeIdx;
            }
            shard.count = writeIdx;
            ReleaseSRWLockExclusive(&shard.lock);
        }
    }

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
        gfx::ResolvedGraphicsTable resolved{};
        ComPtr<Lease> lease;
        UINT64 lastUsedFrame = 0ull;
        uint64_t lruSeq = 0ull;
    };

    static size_t ShardIndex(const Bridge* bridgePtr, UINT64 handle, UINT count,
                             uint64_t halfViewSig) noexcept
    {
        uint64_t x = handle ^
                     (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(bridgePtr)) * 0x9E3779B185EBCA87ull) ^
                     (static_cast<uint64_t>(count) * 0x94D049BB133111EBull) ^
                     (halfViewSig * 0x517CC1B727220A95ull);
        x ^= x >> 33u;
        x *= 0xFF51AFD7ED558CCDull;
        x ^= x >> 33u;
        return static_cast<size_t>(x) & (kShardCount - 1u);
    }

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

struct ThreadLocalRootCatalogCache {
    const scarlett_compute::RootSignatureCatalog* catalog = nullptr;
    const void* titleRoot = nullptr;
    std::weak_ptr<const scarlett_compute::RootSignatureCatalog::Entry> entry;
};
thread_local ThreadLocalRootCatalogCache g_rootCatalogCache{};

const scarlett_compute::RootSignatureCatalog::Entry* ResolveTitleRootEntryLazy(
    TranslatedResolvers& state) noexcept
{
    if (!state.titleRootResolved) {
        state.titleRootResolved = true;
        const auto* catalog = state.list.rootSignatureCatalog.get();
        const void* titleRoot = state.list.lastBoundTitleRoot;
        if (catalog && titleRoot) {
            if (g_rootCatalogCache.catalog == catalog && g_rootCatalogCache.titleRoot == titleRoot) {
                state.titleRootEntry = g_rootCatalogCache.entry.lock();
            }
            if (!state.titleRootEntry) {
                state.titleRootEntry = catalog->Find(titleRoot);
                g_rootCatalogCache.catalog = catalog;
                g_rootCatalogCache.titleRoot = titleRoot;
                g_rootCatalogCache.entry = state.titleRootEntry;
            }
        }
    }
    return state.titleRootEntry.get();
}

bool HashCpuMirrorTableTokens(
    UINT64 titleHandle,
    UINT tableCount,
    uint64_t& outLo,
    uint64_t& outHi,
    bool& outAllTokensMirrored,
    bool& outReadOnlyCrossListSafe,
    UINT* outPopulatedEnd = nullptr,
    bool* outScanCompletedNoCbv = nullptr,
    bool* outHasCbvToken = nullptr) noexcept
{
    outLo = 0ull;
    outHi = 0ull;
    outAllTokensMirrored = false;
    outReadOnlyCrossListSafe = false;
    if (outPopulatedEnd) {
        *outPopulatedEnd = 0u;
    }
    if (outScanCompletedNoCbv) {
        *outScanCompletedNoCbv = false;
    }
    if (outHasCbvToken) {
        *outHasCbvToken = false;
    }
    if (titleHandle < 0x10000ull || tableCount == 0u || tableCount > 4096u) {
        return false;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    constexpr UINT kChunkTokens = 64u;
    constexpr UINT kMaxCbvHashBytesPerTable = 16384u;
    constexpr UINT kCbvHashChunkBytes = 256u;
    Bridge::CpuMirrorToken chunk[kChunkTokens];
    const auto* const srcBase =
        reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle));
    bool hasAnyToken = false;
    bool hasCbvToken = false;
    bool cbvContentHashFailed = false;
    UINT totalCbvBytesHashed = 0u;
    bool allTokensMirrored = true;
    bool readOnlyCrossListSafe = true;
    UINT populatedEnd = 0u;
    uint64_t h0 = 0xCBF29CE484222325ull ^ static_cast<uint64_t>(tableCount);
    uint64_t h1 = 0x9E3779B97F4A7C15ull ^ titleHandle;
    static_assert((sizeof(Bridge::CpuMirrorToken) % sizeof(uint64_t)) == 0u);
    constexpr size_t kQwordsPerToken = sizeof(Bridge::CpuMirrorToken) / sizeof(uint64_t);
    auto mixU64 = [&](uint64_t val) noexcept {
        h0 ^= val;
        h0 *= 0x100000001B3ull;
        h1 ^= val + 0x9E3779B97F4A7C15ull + (h1 << 6u) + (h1 >> 2u);
    };
    for (UINT offset = 0u; offset < tableCount; offset += kChunkTokens) {
        const UINT chunkCount = (std::min)(kChunkTokens, tableCount - offset);
        const SIZE_T byteCount = static_cast<SIZE_T>(chunkCount) * sizeof(Bridge::CpuMirrorToken);
        if (!FastSehCopyCurrentProcessMemory(
                chunk, srcBase + static_cast<SIZE_T>(offset) * sizeof(Bridge::CpuMirrorToken), byteCount)) {
            return false;
        }
        for (UINT i = 0u; i < chunkCount; ++i) {
            const auto& tok = chunk[i];
            const UINT slotIdx = offset + i;
            if (tok.magic == Bridge::kCpuMirrorTokenMagic) {
                const uint8_t kind = static_cast<uint8_t>(tok.kindAndGen & 0xFu);
                populatedEnd = slotIdx + 1u;
                if (kind == Bridge::kCpuMirrorKindCbv && tok.cbv.titleAddr != 0ull) {
                    // Content-hash small/medium CBVs so unchanged per-pass/per-material CBV
                    // tables reuse their per-list DynamicTableLease instead of exhausting the
                    // dynamic descriptor pool. Keep CBV tables per-list only (not cross-list).
                    hasCbvToken = true;
                    readOnlyCrossListSafe = false;
                    if (!cbvContentHashFailed) {
                        const UINT cbvBytes = tok.cbv.titleSize;
                        if (cbvBytes == 0u || cbvBytes > kMaxCbvHashBytesPerTable ||
                            totalCbvBytesHashed > kMaxCbvHashBytesPerTable - cbvBytes) {
                            cbvContentHashFailed = true;
                        } else {
                            const UINT64 cpuCbv = pc_compat::TranslateScarlettUmaAlias(tok.cbv.titleAddr);
                            if (cpuCbv < 0x10000ull ||
                                static_cast<UINT64>(cbvBytes) > UINT64_MAX - cpuCbv) {
                                cbvContentHashFailed = true;
                            } else {
                                mixU64((static_cast<uint64_t>(slotIdx) << 32u) | cbvBytes);
                                alignas(8) std::byte cbvBuf[kCbvHashChunkBytes];
                                UINT cbvOff = 0u;
                                while (cbvOff < cbvBytes) {
                                    const UINT step = (std::min)(kCbvHashChunkBytes, cbvBytes - cbvOff);
                                    if (!FastSehCopyCurrentProcessMemory(
                                            cbvBuf,
                                            reinterpret_cast<const void*>(static_cast<UINT_PTR>(cpuCbv + cbvOff)),
                                            step)) {
                                        cbvContentHashFailed = true;
                                        break;
                                    }
                                    const UINT fullQwords = step / static_cast<UINT>(sizeof(uint64_t));
                                    for (UINT qi = 0u; qi < fullQwords; ++qi) {
                                        uint64_t qv = 0ull;
                                        std::memcpy(&qv, cbvBuf + qi * sizeof(uint64_t), sizeof(qv));
                                        mixU64(qv);
                                    }
                                    const UINT tailBytes = step % static_cast<UINT>(sizeof(uint64_t));
                                    if (tailBytes != 0u) {
                                        uint64_t tailVal = 0ull;
                                        std::memcpy(&tailVal, cbvBuf + fullQwords * sizeof(uint64_t), tailBytes);
                                        mixU64(tailVal);
                                    }
                                    cbvOff += step;
                                }
                                if (!cbvContentHashFailed) {
                                    totalCbvBytesHashed += cbvBytes;
                                }
                            }
                        }
                    }
                }
                if (kind == Bridge::kCpuMirrorKindUav ||
                    kind == Bridge::kCpuMirrorKindLazyUav ||
                    kind == Bridge::kCpuMirrorKindDeferredUmaTex) {
                    readOnlyCrossListSafe = false;
                }
                hasAnyToken = true;
            } else {
                allTokensMirrored = false;
            }
            uint64_t q[kQwordsPerToken];
            std::memcpy(q, &tok, sizeof(q));
            bool allZero = true;
            for (size_t k = 0u; k < kQwordsPerToken; ++k) {
                if (q[k] != 0ull) {
                    allZero = false;
                }
                mixU64(q[k]);
            }
            if (tok.magic != Bridge::kCpuMirrorTokenMagic && !allZero) {
                if (outHasCbvToken) {
                    *outHasCbvToken = hasCbvToken;
                }
                return false;
            }
        }
    }
    if (outPopulatedEnd) {
        *outPopulatedEnd = populatedEnd;
    }
    if (outHasCbvToken) {
        *outHasCbvToken = hasCbvToken;
    }
    if (!hasCbvToken && outScanCompletedNoCbv) {
        *outScanCompletedNoCbv = true;
    }
    if (cbvContentHashFailed) {
        return false;
    }
    if (!hasAnyToken) {
        return false;
    }
    outLo = h0;
    outHi = h1;
    outAllTokensMirrored = allTokensMirrored;
    outReadOnlyCrossListSafe = readOnlyCrossListSafe;
    return true;
}

void CommitResolvedTableLeasesToCache(
    const ScarlettCommandList& list,
    const TranslatedResolvers& resolvers) noexcept
{
    const UINT64 curFrame = CurrentTranslatedFrameIndex(list);
    const bool leasesLive = (list.dynamicTableLeasesGeneration == list.recordingGeneration);
    for (UINT i = 0u; i < resolvers.cachedTableCount; ++i) {
        const auto& ct = resolvers.cachedTables[i];
        if (!ct.hasTokenDigest) {
            continue;
        }
        if (ct.isDirectVisible) {
            g_translatedTableLeaseCache.Insert(
                &list, list.recordingGeneration, list.cpuCopyMutationEpoch, ct.titleHandle, ct.tableCount,
                ct.tokenDigestLo, ct.tokenDigestHi, SIZE_MAX, nullptr, true,
                ct.umaBuffersRefreshed, ct.resolved,
                ct.aliasTwinCreateSeq, ct.boundAliasTwinCount, ct.boundAliasTwins,
                ct.writtenAliasSourceCount, ct.writtenAliasSources,
                ct.bridgeEpoch, ct.heapGen, ct.halfViewSig);
            continue;
        }
        if (!leasesLive || !ct.leasePtr || ct.leaseIndex >= list.dynamicTableLeases.size()) {
            continue;
        }
        auto* const lease = list.dynamicTableLeases[ct.leaseIndex].Get();
        if (lease != ct.leasePtr) {
            continue;
        }
        g_translatedTableLeaseCache.Insert(
            &list, list.recordingGeneration, list.cpuCopyMutationEpoch, ct.titleHandle, ct.tableCount,
            ct.tokenDigestLo, ct.tokenDigestHi, ct.leaseIndex, ct.leasePtr, false,
            ct.umaBuffersRefreshed, ct.resolved,
            ct.aliasTwinCreateSeq, ct.boundAliasTwinCount, ct.boundAliasTwins,
            ct.writtenAliasSourceCount, ct.writtenAliasSources,
            ct.bridgeEpoch, ct.heapGen, ct.halfViewSig);
        if (ct.readOnlyCrossListSafe && !ct.fromSharedCache && list.descriptors) {
            SharedReadOnlyTableLeaseCache::Instance().Insert(
                list.descriptors, ct.titleHandle, ct.tableCount,
                ct.tokenDigestLo, ct.tokenDigestHi, ct.bridgeEpoch, ct.heapGen,
                curFrame, ct.resolved, lease, ct.halfViewSig);
        }
    }
}

class TranslatedUmaTextureDigestCache final {
public:
    struct Entry {
        UINT64 baseAddr = 0ull;
        UINT64 checkBytes = 0ull;
        UINT64 width = 0ull;
        UINT height = 0u;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        uint64_t digestLo = 0ull;
        uint64_t digestHi = 0ull;
        uint64_t lastSeq = 0ull;
        bool hasUploaded = false;
    };

    static constexpr size_t kShardCount = 64u;
    static constexpr size_t kMaxEntriesPerShard = 64u; // 4096 total entries
    static_assert((kShardCount & (kShardCount - 1u)) == 0u);

    static TranslatedUmaTextureDigestCache& Instance() noexcept
    {
        static auto* s_instance = new TranslatedUmaTextureDigestCache();
        return *s_instance;
    }

    bool Lookup(const ID3D12Resource* key, Entry& out) noexcept
    {
        if (!key) {
            return false;
        }
        auto& shard = shards_[ShardIndex(key)];
        AcquireSRWLockShared(&shard.lock);
        const auto it = shard.entries.find(key);
        const bool found = (it != shard.entries.end());
        if (found) {
            out = it->second;
        }
        ReleaseSRWLockShared(&shard.lock);
        return found;
    }

    void Store(const ID3D12Resource* key, const Entry& value) noexcept
    {
        if (!key) {
            return;
        }
        auto& shard = shards_[ShardIndex(key)];
        AcquireSRWLockExclusive(&shard.lock);
        try {
            auto it = shard.entries.find(key);
            Entry stored = value;
            stored.lastSeq = ++shard.seq;
            if (it != shard.entries.end()) {
                it->second = stored;
            } else {
                if (shard.entries.size() >= kMaxEntriesPerShard) {
                    auto oldest = shard.entries.begin();
                    for (auto cur = shard.entries.begin(); cur != shard.entries.end(); ++cur) {
                        if (cur->second.lastSeq < oldest->second.lastSeq) {
                            oldest = cur;
                        }
                    }
                    if (oldest != shard.entries.end()) {
                        shard.entries.erase(oldest);
                    }
                }
                shard.entries.emplace(key, stored);
            }
        } catch (...) {
        }
        ReleaseSRWLockExclusive(&shard.lock);
    }

private:
    static size_t ShardIndex(const ID3D12Resource* key) noexcept
    {
        uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(key));
        x ^= x >> 33u;
        x *= 0xFF51AFD7ED558CCDull;
        x ^= x >> 33u;
        return static_cast<size_t>(x) & (kShardCount - 1u);
    }

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
    struct alignas(64) Shard {
        SRWLOCK lock = SRWLOCK_INIT;
        uint64_t seq = 0ull;
        std::unordered_map<const ID3D12Resource*, Entry> entries;
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    std::array<Shard, kShardCount> shards_{};
};

bool ProbeUmaTextureRangeReadable(UINT64 baseAddr, UINT64 byteCount, UINT64& outCpuVa) noexcept
{
    outCpuVa = 0ull;
    if (baseAddr == 0ull || byteCount == 0ull ||
        byteCount > static_cast<UINT64>((std::numeric_limits<size_t>::max)())) {
        return false;
    }
    const auto probe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
        baseAddr, static_cast<size_t>(byteCount));
    if (probe.readable && probe.cpuVa != 0ull) {
        outCpuVa = probe.cpuVa;
        return true;
    }
    const UINT64 aliased = pc_compat::TranslateScarlettUmaAlias(baseAddr);
    if (aliased != 0ull && aliased != baseAddr) {
        const auto aliasProbe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
            aliased, static_cast<size_t>(byteCount));
        if (aliasProbe.readable && aliasProbe.cpuVa != 0ull) {
            outCpuVa = aliasProbe.cpuVa;
            return true;
        }
    }
    return false;
}

UINT64 SyncRecencyFrameForTranslatedDraw(const ScarlettCommandList& list) noexcept
{
    auto& recency = pc_compat::srv_backing::UmaTextureRecencyTracker::Instance();
    if (list.activePassShared) {
        // frameIndex starts at 0 before Present #1 and increments in ResetFrameCounters();
        // offset by +1 so frame 0 is also protected (UmaTextureRecencyTracker treats 0 as unset).
        const UINT64 curFrame =
            list.activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull;
        recency.UpdateCurrentFrame(curFrame);
        return curFrame;
    }
    return recency.CurrentFrame();
}

void SyncTranslatedTableUmaTextures(
    ScarlettCommandList& list,
    UINT64 titleHandle,
    UINT tableCount,
    bool& outRecordedUpload) noexcept
{
    if (!list.descriptors || !list.descriptors->CpuCopyMirrorEnabled() ||
        titleHandle < 0x10000ull || tableCount == 0u) {
        return;
    }
    const bool canUpload = (list.umaUploader != nullptr && list.desktop != nullptr);
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    constexpr UINT kMaxScanTokens = 512u;
    UINT scanCount = (std::min)(tableCount, kMaxScanTokens);
    Bridge::CpuMirrorToken tokens[kMaxScanTokens];
    const auto* srcBase = reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle));
    if (!FastSehCopyCurrentProcessMemory(
            tokens, srcBase, static_cast<SIZE_T>(scanCount) * sizeof(Bridge::CpuMirrorToken))) {
        UINT validCount = 0u;
        for (UINT i = 0u; i < scanCount; ++i) {
            if (!FastSehCopyCurrentProcessMemory(
                    &tokens[i],
                    srcBase + static_cast<SIZE_T>(i) * sizeof(Bridge::CpuMirrorToken),
                    sizeof(Bridge::CpuMirrorToken))) {
                break;
            }
            ++validCount;
        }
        scanCount = validCount;
    }
    if (scanCount == 0u) {
        return;
    }

    constexpr D3D12_RESOURCE_FLAGS kNativeHardGpuWrittenFlags =
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    constexpr D3D12_RESOURCE_FLAGS kTitleGpuWrittenFlags =
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    auto& recency = pc_compat::srv_backing::UmaTextureRecencyTracker::Instance();
    bool recencyFrameSynced = false;
    UINT64 recencyFrame = 0ull;

    for (UINT i = 0u; i < scanCount; ++i) {
        const auto& token = tokens[i];
        if (token.magic != Bridge::kCpuMirrorTokenMagic) {
            continue;
        }
        const uint8_t kind = static_cast<uint8_t>(token.kindAndGen & 0xFu);
        // Allow SRV, LazySrv, and future SRV-like mirror kinds (e.g. deferred UMA texture
        // tokens, kind == 6u) to flow through InspectCpuMirrorSrv while skipping non-SRVs.
        if (kind == Bridge::kCpuMirrorKindNone ||
            kind == Bridge::kCpuMirrorKindCbv ||
            kind == Bridge::kCpuMirrorKindUav ||
            kind == Bridge::kCpuMirrorKindLazyUav) {
            continue;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        ComPtr<ID3D12Resource> res;
        list.descriptors->InspectCpuMirrorSrv(token, srvDesc, res);
        if (!res) {
            continue;
        }
        if (srvDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER ||
            srvDesc.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE ||
            srvDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS ||
            srvDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) {
            continue;
        }

        if (!recencyFrameSynced) {
            recencyFrame = SyncRecencyFrameForTranslatedDraw(list);
            recencyFrameSynced = true;
        }

        ID3D12Resource* const rawRes = res.Get();
        if (auto* const cachedSeen =
                g_translatedUmaListCache.Find(&list, list.recordingGeneration, rawRes)) {
            if (cachedSeen->isTouchEligibleTexture && cachedSeen->touchedFrame != recencyFrame) {
                cachedSeen->touchedFrame = recencyFrame;
                recency.NoteTouched(rawRes, recencyFrame);
                cmdlist3d::uma_internal::NoteTextureTrueUsed(rawRes, recencyFrame);
                const UINT64 slotKey = titleHandle + static_cast<UINT64>(i) * sizeof(Bridge::CpuMirrorToken);
                cmdlist3d::uma_internal::NoteBindlessSlotSampled(slotKey, rawRes, recencyFrame, 0ull);
            }
            continue;
        }

        const D3D12_RESOURCE_DESC nativeDesc = rawRes->GetDesc();
        const bool isBasicUploadableTexture =
            (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
             nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ||
             nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) &&
            nativeDesc.SampleDesc.Count <= 1u &&
            (nativeDesc.Flags & kNativeHardGpuWrittenFlags) == 0;
        if (!isBasicUploadableTexture) {
            g_translatedUmaListCache.Insert(
                &list, list.recordingGeneration, rawRes, recencyFrame, false);
            continue;
        }

        UINT64 titleBaseAddr = 0ull;
        UINT64 backingBytes = 0ull;
        D3D12_RESOURCE_DESC scarlettDesc{};
        bool fromResourceRegistry = false;
        bool hasUmaSource = false;
        if (list.resourceRegistry) {
            pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry regEntry{};
            if (list.resourceRegistry->ResolveByNative(res.Get(), regEntry) &&
                regEntry.baseAddress != 0ull && regEntry.backingBytes > 0ull) {
                titleBaseAddr = regEntry.baseAddress;
                backingBytes = regEntry.backingBytes;
                scarlettDesc = regEntry.scarlettDesc;
                fromResourceRegistry = true;
                hasUmaSource = true;
            }
        }
        if (!hasUmaSource && list.srvBacking) {
            pc_compat::ScarlettSrvBackingResolver::UmaTextureMeta umaMeta{};
            if (list.srvBacking->ResolveUmaTextureByNative(res.Get(), umaMeta) &&
                umaMeta.titleAddress != 0ull && umaMeta.backingBytes > 0ull) {
                titleBaseAddr = umaMeta.titleAddress;
                backingBytes = umaMeta.backingBytes;
                scarlettDesc = umaMeta.scarlettDesc;
                fromResourceRegistry = false;
                hasUmaSource = true;
            }
        }

        // CreateUmaResource synthetically injects ALLOW_UNORDERED_ACCESS on non-BC,
        // non-sRGB DEFAULT textures (including Bink2 R8_UNORM Y/Cb/Cr planes) so compute
        // shaders can bind UAVs directly without shadow twins. Gate CPU->GPU UMA sync on
        // title-declared scarlettDesc.Flags plus GpuWrittenResourceTracker rather than
        // the synthetic native UAV flag.
        const bool isGpuWrittenTexture = hasUmaSource
            ? (((scarlettDesc.Flags & kTitleGpuWrittenFlags) != 0) ||
               pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(
                   rawRes, 0ull, UINT64_MAX))
            : ((nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0);
        const bool isTouchEligibleTexture = !isGpuWrittenTexture;
        g_translatedUmaListCache.Insert(
            &list, list.recordingGeneration, rawRes, recencyFrame, isTouchEligibleTexture);
        if (!isTouchEligibleTexture) {
            continue;
        }

        // Mark every bound non-RT/DS/GPU-written texture as recently used before any UMA
        // source or digest early-out so proactive VRAM trimming never evicts active UI,
        // Bink2, loading, or static BC7/BC1 world textures.
        recency.NoteTouched(rawRes, recencyFrame);
        cmdlist3d::uma_internal::NoteTextureTrueUsed(rawRes, recencyFrame);
        {
            const UINT64 slotKey = titleHandle + static_cast<UINT64>(i) * sizeof(Bridge::CpuMirrorToken);
            cmdlist3d::uma_internal::NoteBindlessSlotSampled(slotKey, rawRes, recencyFrame, backingBytes);
        }

        if (!canUpload || !hasUmaSource || scarlettDesc.Width == 0ull ||
            scarlettDesc.Dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN) {
            continue;
        }
        auto& digestCache = TranslatedUmaTextureDigestCache::Instance();

        pc_compat::ScarlettTextureLayout layout{};
        if (pc_compat::ComputeScarlettTextureLayout(scarlettDesc, layout) != S_OK ||
            layout.totalSizeBytes == 0u || layout.mipLevels == 0u) {
            continue;
        }

        const UINT nativeMips = (std::max)(UINT{1u}, static_cast<UINT>(nativeDesc.MipLevels));
        const UINT nativeSlices = (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
            ? 1u
            : (std::max)(UINT{1u}, static_cast<UINT>(nativeDesc.DepthOrArraySize));
        const UINT totalSubresources = nativeMips * nativeSlices;

        UINT64 checkBytes = 0ull;
        UINT64 cpuVa = 0ull;
        UINT uploadSubresources = 1u;
        const UINT64 fullBytes = static_cast<UINT64>(layout.totalSizeBytes);
        const UINT64 mip0End =
            static_cast<UINT64>(layout.mips[0].offsetBytes) + static_cast<UINT64>(layout.mips[0].sizeBytes);
        if (fullBytes <= backingBytes && ProbeUmaTextureRangeReadable(titleBaseAddr, fullBytes, cpuVa)) {
            checkBytes = fullBytes;
            uploadSubresources = totalSubresources;
        } else if (mip0End > 0ull && mip0End <= backingBytes &&
                   ProbeUmaTextureRangeReadable(titleBaseAddr, mip0End, cpuVa)) {
            checkBytes = mip0End;
            uploadSubresources = 1u;
        } else {
            continue;
        }

        const bool fullDigest = (checkBytes <= 256ull * 1024ull);
        uint64_t curLo = 0ull;
        uint64_t curHi = 0ull;
        if (!pc_compat::srv_backing::SafeHashUmaBytes128(cpuVa, checkBytes, fullDigest, curLo, curHi)) {
            continue;
        }

        TranslatedUmaTextureDigestCache::Entry cached{};
        const bool found = digestCache.Lookup(res.Get(), cached);
        if (found &&
            cached.baseAddr == titleBaseAddr &&
            cached.checkBytes == checkBytes &&
            cached.width == nativeDesc.Width &&
            cached.height == nativeDesc.Height &&
            cached.format == nativeDesc.Format &&
            cached.digestLo == curLo &&
            cached.digestHi == curHi) {
            continue;
        }

        bool prevHasUploaded = found &&
            cached.baseAddr == titleBaseAddr &&
            cached.checkBytes == checkBytes &&
            cached.width == nativeDesc.Width &&
            cached.height == nativeDesc.Height &&
            cached.format == nativeDesc.Format &&
            cached.hasUploaded;

        if (!found && !fromResourceRegistry && !IsDynamicUmaTextureFormat(scarlettDesc.Format)) {
            pc_compat::srv_backing::UmaTextureCoherencyEntry cohEntry{};
            if (pc_compat::srv_backing::UmaTextureCoherencyCache::Instance().Lookup(res.Get(), cohEntry) &&
                cohEntry.uploaded && cohEntry.minUploadedMip == 0u) {
                TranslatedUmaTextureDigestCache::Entry seeded{};
                seeded.baseAddr = titleBaseAddr;
                seeded.checkBytes = checkBytes;
                seeded.width = nativeDesc.Width;
                seeded.height = nativeDesc.Height;
                seeded.format = nativeDesc.Format;
                seeded.digestLo = curLo;
                seeded.digestHi = curHi;
                seeded.hasUploaded = true;
                digestCache.Store(res.Get(), seeded);
                continue;
            }
        }

        const bool skipIfAllZero = !prevHasUploaded;
        // RecordTextureUpload records inline on list.desktop; keep range validation enabled
        // (arg 10 is skipRangeValidation, not async dispatch).
        HRESULT uploadHr = list.umaUploader->RecordTextureUpload(
            *list.desktop.Get(),
            *res.Get(),
            scarlettDesc,
            reinterpret_cast<const void*>(static_cast<UINT_PTR>(cpuVa)),
            D3D12_RESOURCE_STATE_COMMON,
            list.transferResources,
            0u,
            uploadSubresources,
            skipIfAllZero,
            false,
            &layout);
        if (FAILED(uploadHr) && uploadSubresources > 1u) {
            uploadSubresources = 1u;
            uploadHr = list.umaUploader->RecordTextureUpload(
                *list.desktop.Get(),
                *res.Get(),
                scarlettDesc,
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(cpuVa)),
                D3D12_RESOURCE_STATE_COMMON,
                list.transferResources,
                0u,
                1u,
                skipIfAllZero,
                false,
                &layout);
        }
        if (uploadHr == S_OK) {
            (void)RetainResource(list, res.Get());
            pc_compat::uma_upload::NotifySubresourceDedupInvalidated(res.Get());
            outRecordedUpload = true;
            TranslatedUmaTextureDigestCache::Entry updated{};
            updated.baseAddr = titleBaseAddr;
            updated.checkBytes = checkBytes;
            updated.width = nativeDesc.Width;
            updated.height = nativeDesc.Height;
            updated.format = nativeDesc.Format;
            updated.digestLo = curLo;
            updated.digestHi = curHi;
            updated.hasUploaded = true;
            digestCache.Store(res.Get(), updated);
            if (TraceTranslatedGfxDrawsEnabled()) {
                static std::atomic<UINT64> s_umaSyncUploads{0ull};
                const UINT64 seq = s_umaSyncUploads.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                if (seq <= 16ull || (seq & (seq - 1ull)) == 0ull) {
                    pc_compat::Trace(
                        "[pc_compat][translated-uma-sync] #%llu res=%p reg=%u fmt=%u %llux%u "
                        "bytes=%llu subres=%u va=0x%llX",
                        static_cast<unsigned long long>(seq),
                        static_cast<const void*>(res.Get()),
                        fromResourceRegistry ? 1u : 0u,
                        static_cast<UINT>(nativeDesc.Format),
                        static_cast<unsigned long long>(nativeDesc.Width),
                        nativeDesc.Height,
                        static_cast<unsigned long long>(checkBytes),
                        uploadSubresources,
                        static_cast<unsigned long long>(titleBaseAddr));
                }
            }
        } else if (uploadHr == S_FALSE) {
            TranslatedUmaTextureDigestCache::Entry updated{};
            updated.baseAddr = titleBaseAddr;
            updated.checkBytes = checkBytes;
            updated.width = nativeDesc.Width;
            updated.height = nativeDesc.Height;
            updated.format = nativeDesc.Format;
            updated.digestLo = curLo;
            updated.digestHi = curHi;
            updated.hasUploaded = prevHasUploaded;
            digestCache.Store(res.Get(), updated);
        }
    }
}

UINT ComputeExactTableDescriptorSpan(
    const scarlett_compute::RootSignatureCatalog::Entry& entry, UINT slot, bool* outUnboundedOrDefault = nullptr) noexcept
{
    constexpr UINT kDefaultTableCount = 64u;
    constexpr UINT kUnboundedMinCount = 256u;
    constexpr UINT kUnboundedMaxCount = 4096u;
    if (outUnboundedOrDefault) {
        *outUnboundedOrDefault = false;
    }
    if (slot >= entry.params.size()) {
        if (outUnboundedOrDefault) {
            *outUnboundedOrDefault = true;
        }
        return kDefaultTableCount;
    }
    const auto& p = entry.params[slot];
    if (p.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
        if (outUnboundedOrDefault) {
            *outUnboundedOrDefault = true;
        }
        return kDefaultTableCount;
    }
    // The Scarlett b27/space1 indirect layout declares a single CBV even
    // when its address names a packed table. Translated shaders index the
    // actual descriptors relative to that address (including slots 5 and 6).
    if (p.ranges.size() == 1u) {
        const auto& range = p.ranges.front();
        if (range.rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_CBV &&
            range.baseShaderRegister == 27u && range.registerSpace == 1u &&
            range.numDescriptors == 1u &&
            (range.offsetInDescriptorsFromTableStart == 0u ||
             range.offsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)) {
            constexpr UINT kPackedIndirectGraphicsSpan = 8u;
            return kPackedIndirectGraphicsSpan;
        }
    }
    UINT cursor = 0u;
    UINT maxBoundedEnd = 0u;
    bool hasUnbounded = p.tableHasUnboundedRange;
    for (const auto& range : p.ranges) {
        const UINT start = (range.offsetInDescriptorsFromTableStart == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND)
            ? (cursor == UINT_MAX ? maxBoundedEnd : cursor)
            : range.offsetInDescriptorsFromTableStart;
        if (range.numDescriptors == UINT_MAX) {
            hasUnbounded = true;
            if (start > maxBoundedEnd) {
                maxBoundedEnd = start;
            }
            cursor = UINT_MAX;
        } else {
            const UINT64 end64 = static_cast<UINT64>(start) + static_cast<UINT64>(range.numDescriptors);
            const UINT end = static_cast<UINT>((std::min)(end64, UINT64{UINT_MAX}));
            if (end > maxBoundedEnd) {
                maxBoundedEnd = end;
            }
            cursor = end;
        }
    }
    if (p.tableDescriptorCount > maxBoundedEnd) {
        maxBoundedEnd = p.tableDescriptorCount;
    }
    if (hasUnbounded) {
        if (outUnboundedOrDefault) {
            *outUnboundedOrDefault = true;
        }
        const UINT bounded = (std::max)(maxBoundedEnd, kUnboundedMinCount);
        return (std::min)(bounded, kUnboundedMaxCount);
    }
    if (maxBoundedEnd == 0u) {
        if (outUnboundedOrDefault) {
            *outUnboundedOrDefault = true;
        }
        return kDefaultTableCount;
    }
    if (maxBoundedEnd > kUnboundedMaxCount) {
        if (outUnboundedOrDefault) {
            *outUnboundedOrDefault = true;
        }
        return kUnboundedMaxCount;
    }
    return maxBoundedEnd;
}

void AppendUniqueGfxAliasResource(
    ID3D12Resource* res,
    ID3D12Resource** outArr,
    UINT maxCount,
    UINT& ioCount) noexcept
{
    if (!res || !outArr || ioCount >= maxCount) {
        return;
    }
    for (UINT i = 0u; i < ioCount; ++i) {
        if (outArr[i] == res) {
            return;
        }
    }
    outArr[ioCount++] = res;
}

void ScanGfxTableForAliasTwinsAndSources(
    const ScarlettCommandList& list,
    UINT64 titleHandle,
    UINT tableCount,
    ID3D12Resource** outBoundTwins,
    UINT maxBoundTwins,
    UINT& ioBoundTwinCount,
    ID3D12Resource** outWrittenSources,
    UINT maxWrittenSources,
    UINT& ioWrittenSourceCount) noexcept
{
    auto& reg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (!list.descriptors || !list.descriptors->CpuCopyMirrorEnabled() ||
        !reg.HasActiveTwins() || titleHandle < 0x10000ull || tableCount == 0u) {
        return;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    constexpr UINT kMaxScanTokens = 4096u;
    constexpr UINT kChunkTokens = 64u;
    const UINT scanLimit = (std::min)(tableCount, kMaxScanTokens);
    Bridge::CpuMirrorToken chunk[kChunkTokens];
    const auto* const srcBase = reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle));
    UINT zeroRun = 0u;
    for (UINT offset = 0u; offset < scanLimit; offset += kChunkTokens) {
        const UINT chunkCount = (std::min)(kChunkTokens, scanLimit - offset);
        const SIZE_T byteCount = static_cast<SIZE_T>(chunkCount) * sizeof(Bridge::CpuMirrorToken);
        if (!FastSehCopyCurrentProcessMemory(
                chunk, srcBase + static_cast<SIZE_T>(offset) * sizeof(Bridge::CpuMirrorToken), byteCount)) {
            break;
        }
        bool stopped = false;
        for (UINT i = 0u; i < chunkCount; ++i) {
            const auto& tok = chunk[i];
            uint64_t q[4]{};
            std::memcpy(q, &tok, sizeof(q));
            if ((q[0] | q[1] | q[2] | q[3]) == 0ull) {
                ++zeroRun;
                if (scanLimit > 256u && (offset + i + 1u) >= 256u && zeroRun >= 256u) {
                    stopped = true;
                    break;
                }
                continue;
            }
            zeroRun = 0u;
            if (tok.magic != Bridge::kCpuMirrorTokenMagic) {
                continue;
            }
            const uint8_t kind = static_cast<uint8_t>(tok.kindAndGen & 0xFu);
            if (kind == Bridge::kCpuMirrorKindSrv || kind == Bridge::kCpuMirrorKindLazySrv) {
                D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
                ComPtr<ID3D12Resource> res;
                list.descriptors->InspectCpuMirrorSrv(tok, srvDesc, res);
                if (res && reg.MayBeTrackedTwin(res.Get()) && reg.IsTrackedTwin(res.Get())) {
                    AppendUniqueGfxAliasResource(res.Get(), outBoundTwins, maxBoundTwins, ioBoundTwinCount);
                }
            } else if (kind == Bridge::kCpuMirrorKindUav || kind == Bridge::kCpuMirrorKindLazyUav) {
                Bridge::CpuMirrorToken effectiveTok = tok;
                ComPtr<ID3D12Resource> uavRes;
                if (Bridge::IsPendingRawToken(tok)) {
                    Bridge::PendingRawMaterializeResult matRes{};
                    if (list.descriptors->ResolvePendingRawTokenForExternal(tok, effectiveTok, &matRes) &&
                        matRes.ok && !matRes.isNull && matRes.resource) {
                        uavRes = std::move(matRes.resource);
                    }
                }
                if (uavRes && reg.MayBeTrackedSource(uavRes.Get()) && reg.IsTrackedSource(uavRes.Get())) {
                    AppendUniqueGfxAliasResource(
                        uavRes.Get(), outWrittenSources, maxWrittenSources, ioWrittenSourceCount);
                }
            }
        }
        if (stopped) {
            break;
        }
    }
}

void SyncBoundCrossFormatAliasTwinsForGfxDraw(
    TranslatedResolvers& state,
    ID3D12Resource* const* boundTwins,
    UINT boundTwinCount) noexcept;

void RecordUavShadowPreSyncEntries(
    TranslatedResolvers& state,
    const pc_compat::ScarlettDescriptorBridge::UavShadowEntry* shadows,
    size_t shadowCount) noexcept
{
    if (!shadows || shadowCount == 0u || !state.list.desktop || !state.list.descriptors) {
        return;
    }
    ID3D12GraphicsCommandList* const desktop = state.list.desktop.Get();
    if (desktop->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        return;
    }
    for (size_t idx = 0u; idx < shadowCount; ++idx) {
        const auto& entry = shadows[idx];
        ID3D12Resource* const shadowRes = entry.shadowResource.Get();
        ID3D12Resource* const srcRes = entry.sourceNativeResource.Get();
        if (!shadowRes || !srcRes || shadowRes == srcRes) {
            continue;
        }
        bool dup = false;
        for (UINT k = 0u; k < state.uavShadowSyncCount; ++k) {
            const auto& prevItem = state.uavShadowSynced[k];
            const auto& prev = prevItem.entry;
            if (prev.shadowResource.Get() == shadowRes &&
                prev.sourceNativeResource.Get() == srcRes &&
                prev.subresource == entry.subresource &&
                prev.shadowSubresource == entry.shadowSubresource) {
                dup = true;
                break;
            }
        }
        if (dup || state.uavShadowSyncCount >= state.uavShadowSynced.size()) {
            continue;
        }
        D3D12_RESOURCE_STATES srcState = D3D12_RESOURCE_STATE_COMMON;
        bool foundActiveState = false;
        for (UINT b = 0u; b < state.activePostBarrierCount; ++b) {
            if (state.activePostBarriers[b].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
                state.activePostBarriers[b].Transition.pResource == srcRes) {
                srcState = state.activePostBarriers[b].Transition.StateBefore;
                foundActiveState = true;
                break;
            }
        }
        const bool isBufShadow = shadowRes->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
        if (isBufShadow) {
            srcState = state.list.computeRecording.UmaPoolStateBeforeCopy(srcRes);
        } else if (!foundActiveState) {
            srcState = TranslatedOutputBarrierTracker::Instance().LookupState(desktop, srcRes);
        }
        const D3D12_RESOURCE_STATES shadowPreState = isBufShadow
            ? D3D12_RESOURCE_STATE_COMMON
            : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        constexpr auto graphicsSrvState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        const D3D12_RESOURCE_STATES bufferUseState = entry.readOnly
            ? graphicsSrvState
            : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        if (state.list.descriptors->RecordUavShadowPreSync(
                desktop, entry, srcState, shadowPreState, &state.list.transferResources)) {
            state.recordedUavShadowSync = true;
            if (isBufShadow) {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition = {
                    shadowRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_COMMON, bufferUseState};
                desktop->ResourceBarrier(1u, &barrier);
            }
            state.uavShadowSynced[state.uavShadowSyncCount++] =
                TranslatedResolvers::SyncedUavShadow{
                    entry, srcState, isBufShadow ? bufferUseState : D3D12_RESOURCE_STATE_COMMON};
            if (!entry.readOnly &&
                pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MayBeTrackedSource(srcRes)) {
                AppendUniqueGfxAliasResource(
                    srcRes,
                    state.aliasTwinWrittenSources.data(),
                    static_cast<UINT>(state.aliasTwinWrittenSources.size()),
                    state.aliasTwinWrittenSourceCount);
            }
        }
    }
}

void RecordUavShadowPreSyncForLease(
    TranslatedResolvers& state,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease) noexcept
{
    if (!lease || lease->UavShadows().empty()) {
        return;
    }
    RecordUavShadowPreSyncEntries(state, lease->UavShadows().data(), lease->UavShadows().size());
}

void RecordUavShadowPreSyncForDirectTable(
    TranslatedResolvers& state,
    UINT64 titleHandle,
    UINT tableCount) noexcept
{
    if (!state.list.descriptors || titleHandle == 0ull || tableCount == 0u) {
        return;
    }
    thread_local std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry> s_directShadows;
    if (state.list.descriptors->CollectUavShadowsForGpuRange(
            D3D12_GPU_DESCRIPTOR_HANDLE{titleHandle}, tableCount, s_directShadows) > 0u) {
        RecordUavShadowPreSyncEntries(state, s_directShadows.data(), s_directShadows.size());
    }
}

bool FinishUavShadowPostSyncForDraw(
    ID3D12GraphicsCommandList* desktop,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    bool recorded,
    TranslatedResolvers& resolvers) noexcept
{
    resolvers.activePostBarriers = nullptr;
    resolvers.activePostBarrierCount = 0u;
    if (resolvers.uavShadowSyncCount == 0u) {
        return false;
    }
    bool copiedBack = false;
    if (desktop && descriptors) {
        for (UINT k = 0u; k < resolvers.uavShadowSyncCount; ++k) {
            const auto& item = resolvers.uavShadowSynced[k];
            const auto& entry = item.entry;
            const bool isBufShadow = item.bufferShadowUseState != D3D12_RESOURCE_STATE_COMMON;
            if (recorded && !entry.readOnly) {
                const auto sourceState = isBufShadow
                    ? resolvers.list.computeRecording.UmaPoolStateBeforeCopy(entry.sourceNativeResource.Get())
                    : item.sourceState;
                if (descriptors->RecordUavShadowPostSync(
                        desktop, entry, sourceState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        &resolvers.list.transferResources)) {
                    copiedBack = true;
                }
            }
            if (isBufShadow && entry.shadowResource) {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition = {
                    entry.shadowResource.Get(),
                    D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    item.bufferShadowUseState,
                    D3D12_RESOURCE_STATE_COMMON};
                desktop->ResourceBarrier(1u, &barrier);
            }
        }
    }
    resolvers.uavShadowSyncCount = 0u;
    return copiedBack;
}

bool ResolveTableEx(
    void* context,
    const gfx::GraphicsTableResolveRequest& request,
    gfx::ResolvedGraphicsTable& out) noexcept
try
{
    auto& state = *static_cast<TranslatedResolvers*>(context);
    const UINT64 titleHandle = request.titleHandle;
    state.lastTitleHandle = titleHandle;
    if (!state.list.descriptors) {
        return false;
    }
    const std::span<const uint32_t> halfViewRelSlots = request.halfViewRelSlots;
    const bool hasHalfViews = !halfViewRelSlots.empty();
    UINT halfMinSpan = request.halfViewRequiredSpan;
    if (hasHalfViews) {
        for (size_t i = 0u; i < halfViewRelSlots.size(); ++i) {
            const uint32_t relIdx = halfViewRelSlots[i];
            if (relIdx == UINT32_MAX || (i > 0u && halfViewRelSlots[i - 1u] >= relIdx)) {
                state.lastTableResolveHr = E_INVALIDARG;
                return false;
            }
            halfMinSpan = (std::max)(halfMinSpan, relIdx + 1u);
        }
        if (halfMinSpan == 0u || halfMinSpan > 4096u) {
            state.lastTableResolveHr = E_INVALIDARG;
            return false;
        }
    }
    const uint64_t halfViewSig = pc_compat::ComputeHalfViewOverrideSignature(halfViewRelSlots);
    UINT tableCount = 0u;
    bool isUnboundedOrDefault = false;
    UINT shaderCount = 0u;
    bool hasShaderCbv = false;
    const auto includeStage = [&](const cache::TranslatedStagePlan& stage) noexcept {
        for (const auto& entry : stage.userData) {
            if (entry.rootKind != cache::kRootKindTable ||
                entry.slot >= state.list.translatedGraphicsTables.size()) {
                continue;
            }
            const auto& staged = state.list.translatedGraphicsTables[entry.slot];
            if (!staged.bound || staged.titleHandle != titleHandle) {
                continue;
            }
            // A shared handle needs the union of the ranges read by the active
            // stages. Unused root parameters must not enlarge that snapshot.
            const auto span = stage.TableSpan(entry.slot);
            if (span.descriptors != 0u) {
                shaderCount = (std::max)(shaderCount, span.descriptors);
                hasShaderCbv |= span.hasCbv;
                continue;
            }
            bool estimatedUnbounded = true;
            constexpr UINT kDefaultTableCount = 64u;
            const auto* titleRootEntry = ResolveTitleRootEntryLazy(state);
            if (titleRootEntry) {
                hasShaderCbv |= titleRootEntry->TableHasCbvRange(entry.slot);
            }
            const UINT estimate = titleRootEntry
                ? ComputeExactTableDescriptorSpan(*titleRootEntry, entry.slot, &estimatedUnbounded)
                : kDefaultTableCount;
            if (estimate > tableCount) {
                tableCount = estimate;
                isUnboundedOrDefault = estimatedUnbounded;
            } else if (estimate == tableCount) {
                isUnboundedOrDefault |= estimatedUnbounded;
            }
        }
    };
    includeStage(state.plan.hasMs ? state.plan.ms : state.plan.vs);
    if (state.plan.hasPs) {
        includeStage(state.plan.ps);
    }
    if (tableCount == 0u && shaderCount == 0u) {
        tableCount = 64u;
        isUnboundedOrDefault = true;
    }
    if (hasHalfViews) {
        shaderCount = (std::max)(shaderCount, halfMinSpan);
    }
    tableCount = (std::max)(tableCount, shaderCount);
    for (UINT i = 0u; i < state.cachedTableCount; ++i) {
        if (state.cachedTables[i].titleHandle == titleHandle &&
            state.cachedTables[i].tableCount == tableCount &&
            state.cachedTables[i].halfViewSig == halfViewSig) {
            out = state.cachedTables[i].resolved;
            return true;
        }
    }
    bool hasTokenDigest = false;
    bool allTokensMirrored = false;
    bool readOnlyCrossListSafe = false;
    uint64_t tokenDigestLo = 0ull;
    uint64_t tokenDigestHi = 0ull;
    UINT populatedEnd = 0u;
    bool scanCompletedNoCbv = false;
    bool scanFoundCbvToken = false;
    const uint64_t curBridgeEpoch = state.list.descriptors->DirectMirrorCacheEpoch();
    const uint64_t curHeapGen = pc_compat::descriptor_bridge_detail::HeapGeneration();
    if (state.list.descriptors->CpuCopyMirrorEnabled() && tableCount <= 4096u) {
        hasTokenDigest = HashCpuMirrorTableTokens(
            titleHandle, tableCount, tokenDigestLo, tokenDigestHi,
            allTokensMirrored, readOnlyCrossListSafe,
            &populatedEnd, &scanCompletedNoCbv, &scanFoundCbvToken);
        if (hasTokenDigest) {
            if (auto* cached = g_translatedTableLeaseCache.Find(
                    &state.list, state.list.recordingGeneration, state.list.cpuCopyMutationEpoch,
                    titleHandle, tableCount, curBridgeEpoch, curHeapGen, halfViewSig)) {
                if (cached->digestLo == tokenDigestLo &&
                    cached->digestHi == tokenDigestHi) {
                    const bool directHit = cached->isDirectVisible;
                    const bool leaseHit = !cached->isDirectVisible &&
                        state.list.dynamicTableLeasesGeneration == state.list.recordingGeneration &&
                        cached->leaseIndex < state.list.dynamicTableLeases.size() &&
                        state.list.dynamicTableLeases[cached->leaseIndex].Get() == cached->leasePtr;
                    const bool halfValid = !hasHalfViews ||
                        (!cached->resolved.isSampler &&
                         cached->resolved.resolvedSpan >= halfMinSpan);
                    if ((directHit || leaseHit) && halfValid) {
                        out = cached->resolved;
                        g_translatedGfxBindFilterStats.tableCacheHits.fetch_add(1ull, std::memory_order_relaxed);
                        if (directHit && !out.isSampler && state.list.descriptors->HasAnyShaderVisiblePendingRawDirty()) {
                            (void)state.list.descriptors->EnsureGpuRangeMaterialized(titleHandle, tableCount);
                        }
                        if (!out.isSampler && !cached->umaBuffersRefreshed) {
                            ComPtr<ID3D12Device> devHold;
                            (void)RefreshTranslatedTableUmaBuffers(
                                MakeTranslatedBufRefreshCtx(state.list, devHold, &state.recordedUmaUploads),
                                state.list.descriptors.get(), titleHandle, tableCount);
                        } else if (!out.isSampler) {
                            g_translatedGfxBindFilterStats.tableUmaSkips.fetch_add(1ull, std::memory_order_relaxed);
                        }
                        if (!out.isSampler) {
                            const auto& aliasReg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
                            if (aliasReg.HasActiveTwins()) {
                                const UINT64 curAliasSeq = aliasReg.CreationEpoch();
                                if (cached->aliasTwinCreateSeq != curAliasSeq) {
                                    cached->boundAliasTwinCount = 0u;
                                    cached->writtenAliasSourceCount = 0u;
                                    ScanGfxTableForAliasTwinsAndSources(
                                        state.list, titleHandle, tableCount,
                                        cached->boundAliasTwins.data(),
                                        static_cast<UINT>(cached->boundAliasTwins.size()),
                                        cached->boundAliasTwinCount,
                                        cached->writtenAliasSources.data(),
                                        static_cast<UINT>(cached->writtenAliasSources.size()),
                                        cached->writtenAliasSourceCount);
                                    cached->aliasTwinCreateSeq = curAliasSeq;
                                }
                                if (cached->boundAliasTwinCount > 0u) {
                                    SyncBoundCrossFormatAliasTwinsForGfxDraw(
                                        state, cached->boundAliasTwins.data(), cached->boundAliasTwinCount);
                                }
                                for (UINT si = 0u; si < cached->writtenAliasSourceCount; ++si) {
                                    AppendUniqueGfxAliasResource(
                                        cached->writtenAliasSources[si],
                                        state.aliasTwinWrittenSources.data(),
                                        static_cast<UINT>(state.aliasTwinWrittenSources.size()),
                                        state.aliasTwinWrittenSourceCount);
                                }
                            }
                        }
                        if (state.cachedTableCount < state.cachedTables.size()) {
                            TranslatedResolvers::CachedTable ct{};
                            ct.titleHandle = titleHandle;
                            ct.tableCount = tableCount;
                            ct.resolved = out;
                            ct.halfViewSig = halfViewSig;
                            state.cachedTables[state.cachedTableCount++] = ct;
                        }
                        const auto* const hitLease =
                            leaseHit ? state.list.dynamicTableLeases[cached->leaseIndex].Get() : nullptr;
                        if (hitLease && !hitLease->UavShadows().empty()) {
                            RecordUavShadowPreSyncForLease(state, hitLease);
                        } else if (!hitLease && !out.isSampler) {
                            RecordUavShadowPreSyncForDirectTable(state, titleHandle, tableCount);
                        }
                        return true;
                    }
                }
            }
            if (readOnlyCrossListSafe &&
                tableCount <= SharedReadOnlyTableLeaseCache::kMaxCachedTableCount) {
                ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> sharedLease;
                gfx::ResolvedGraphicsTable sharedResolved{};
                const UINT64 curFrame = CurrentTranslatedFrameIndex(state.list);
                if (SharedReadOnlyTableLeaseCache::Instance().Lookup(
                        state.list.descriptors.get(), titleHandle, tableCount,
                        tokenDigestLo, tokenDigestHi, curBridgeEpoch, curHeapGen,
                        curFrame, sharedResolved, sharedLease, halfViewSig) &&
                    sharedLease &&
                    (!hasHalfViews ||
                     (!sharedResolved.isSampler && sharedLease->Count() >= halfMinSpan))) {
                    out = sharedResolved;
                    if (out.resolvedSpan == 0u) {
                        out.resolvedSpan = sharedLease->Count();
                    }
                    if (!out.isSampler) {
                        SyncTranslatedTableUmaTextures(
                            state.list, titleHandle, tableCount, state.recordedUmaUploads);
                        ComPtr<ID3D12Device> devHold;
                        (void)RefreshTranslatedTableUmaBuffers(
                            MakeTranslatedBufRefreshCtx(state.list, devHold, &state.recordedUmaUploads),
                            state.list.descriptors.get(), titleHandle, tableCount);
                    }
                    UINT64 sharedAliasSeq = 0ull;
                    std::array<ID3D12Resource*, 8u> sharedBoundTwins{};
                    UINT sharedBoundTwinCount = 0u;
                    std::array<ID3D12Resource*, 8u> sharedWrittenSources{};
                    UINT sharedWrittenSourceCount = 0u;
                    if (!out.isSampler) {
                        const auto& aliasReg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
                        if (aliasReg.HasActiveTwins()) {
                            sharedAliasSeq = aliasReg.CreationEpoch();
                            ScanGfxTableForAliasTwinsAndSources(
                                state.list, titleHandle, tableCount,
                                sharedBoundTwins.data(), static_cast<UINT>(sharedBoundTwins.size()),
                                sharedBoundTwinCount,
                                sharedWrittenSources.data(), static_cast<UINT>(sharedWrittenSources.size()),
                                sharedWrittenSourceCount);
                            if (sharedBoundTwinCount > 0u) {
                                SyncBoundCrossFormatAliasTwinsForGfxDraw(
                                    state, sharedBoundTwins.data(), sharedBoundTwinCount);
                            }
                            for (UINT si = 0u; si < sharedWrittenSourceCount; ++si) {
                                AppendUniqueGfxAliasResource(
                                    sharedWrittenSources[si],
                                    state.aliasTwinWrittenSources.data(),
                                    static_cast<UINT>(state.aliasTwinWrittenSources.size()),
                                    state.aliasTwinWrittenSourceCount);
                            }
                        }
                    }
                    if (state.list.dynamicTableLeasesGeneration != state.list.recordingGeneration) {
                        state.list.dynamicTableLeases.clear();
                        state.list.dynamicTableLeasesGeneration = state.list.recordingGeneration;
                    }
                    const size_t leaseIndex = state.list.dynamicTableLeases.size();
                    const auto* const leaseRaw = sharedLease.Get();
                    state.list.dynamicTableLeases.push_back(std::move(sharedLease));
                    if (leaseRaw && !leaseRaw->UavShadows().empty()) {
                        RecordUavShadowPreSyncForLease(state, leaseRaw);
                    }
                    if (state.cachedTableCount < state.cachedTables.size()) {
                        state.cachedTables[state.cachedTableCount++] =
                            TranslatedResolvers::CachedTable{
                                titleHandle, tableCount, out,
                                true, false, true, true,
                                tokenDigestLo, tokenDigestHi, leaseIndex, leaseRaw,
                                !out.isSampler,
                                sharedAliasSeq, sharedBoundTwinCount, sharedBoundTwins,
                                sharedWrittenSourceCount, sharedWrittenSources,
                                curBridgeEpoch, curHeapGen, halfViewSig};
                    }
                    return true;
                }
            }
        }
    }
    D3D12_GPU_DESCRIPTOR_HANDLE native{};
    D3D12_DESCRIPTOR_HEAP_TYPE type{};
    ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease;
    UINT resolvedCount = tableCount;
    const bool effectiveRequireCbvSnapshot =
        (hasShaderCbv || scanFoundCbvToken) && !scanCompletedNoCbv;
    const bool reqFullSpan = hasHalfViews || (!isUnboundedOrDefault && tableCount <= 4096u);
    state.lastTableResolveHr = S_OK;
    HRESULT resolveHr = state.list.descriptors->ResolveGpuTableForTranslated(
        titleHandle, resolvedCount, native, &out.heap, &out.heapIndex, &type, &lease,
        reqFullSpan, effectiveRequireCbvSnapshot, halfViewRelSlots);
    if (resolveHr == E_OUTOFMEMORY) {
        SharedReadOnlyTableLeaseCache::Instance().EvictForBridge(state.list.descriptors.get());
        pc_compat::scarlett_compute::NotifyBridgeLeaseOom(state.list.descriptors.get());
        resolveHr = state.list.descriptors->ResolveGpuTableForTranslated(
            titleHandle, resolvedCount, native, &out.heap, &out.heapIndex, &type, &lease,
            reqFullSpan, effectiveRequireCbvSnapshot, halfViewRelSlots);
    }
    if (shaderCount == 0u) {
        if (FAILED(resolveHr) && reqFullSpan &&
            (resolveHr == E_OUTOFMEMORY || resolveHr == E_INVALIDARG)) {
            resolveHr = state.list.descriptors->ResolveGpuTableForTranslated(
                titleHandle, resolvedCount, native, &out.heap, &out.heapIndex, &type, &lease,
                false, effectiveRequireCbvSnapshot, halfViewRelSlots);
        }
        if (resolveHr == E_OUTOFMEMORY && populatedEnd == 0u &&
            state.list.descriptors->CpuCopyMirrorEnabled() && tableCount > 4096u) {
            uint64_t probeLo = 0ull;
            uint64_t probeHi = 0ull;
            bool probeAll = false;
            bool probeRo = false;
            (void)HashCpuMirrorTableTokens(
                titleHandle, 256u, probeLo, probeHi, probeAll, probeRo, &populatedEnd, nullptr);
        }
        if (resolveHr == E_OUTOFMEMORY && populatedEnd > 0u && populatedEnd < resolvedCount) {
            const HRESULT popHr = state.list.descriptors->ResolveGpuTableForTranslated(
                titleHandle, populatedEnd, native, &out.heap, &out.heapIndex, &type, &lease,
                false, effectiveRequireCbvSnapshot, halfViewRelSlots);
            if (SUCCEEDED(popHr)) {
                resolveHr = popHr;
                resolvedCount = populatedEnd;
            } else {
                resolveHr = popHr;
            }
        }
        if (resolveHr == E_OUTOFMEMORY) {
            const UINT candidates[] = {256u, 128u, 64u, 32u, 16u, 8u};
            for (const UINT stepCount : candidates) {
                if (stepCount == 0u || stepCount >= resolvedCount) {
                    continue;
                }
                const HRESULT retryHr = state.list.descriptors->ResolveGpuTableForTranslated(
                    titleHandle, stepCount, native, &out.heap, &out.heapIndex, &type, &lease,
                    false, effectiveRequireCbvSnapshot, halfViewRelSlots);
                if (SUCCEEDED(retryHr)) {
                    resolveHr = retryHr;
                    resolvedCount = stepCount;
                    break;
                }
                resolveHr = retryHr;
                if (retryHr != E_OUTOFMEMORY) {
                    break;
                }
            }
        }
        if (resolveHr == E_OUTOFMEMORY && effectiveRequireCbvSnapshot) {
            const UINT fbCandidates[4] = {
                (std::min)(resolvedCount, 64u),
                (populatedEnd > 0u && populatedEnd < resolvedCount) ? populatedEnd : 0u,
                (std::min)(resolvedCount, 16u),
                (std::min)(resolvedCount, 8u),
            };
            UINT lastTried = UINT_MAX;
            for (const UINT fallbackCount : fbCandidates) {
                if (fallbackCount == 0u || fallbackCount >= lastTried) {
                    continue;
                }
                lastTried = fallbackCount;
                const HRESULT fbHr = state.list.descriptors->ResolveGpuTableForTranslated(
                    titleHandle, fallbackCount, native, &out.heap, &out.heapIndex, &type, &lease,
                    false, false, halfViewRelSlots);
                if (SUCCEEDED(fbHr)) {
                    resolveHr = fbHr;
                    resolvedCount = fallbackCount;
                    break;
                }
                resolveHr = fbHr;
                if (fbHr != E_OUTOFMEMORY) {
                    break;
                }
            }
        }
    }
    if (SUCCEEDED(resolveHr) && shaderCount != 0u &&
        (resolvedCount < shaderCount || (lease && lease->Count() < shaderCount))) {
        resolveHr = E_OUTOFMEMORY;
    }
    if (SUCCEEDED(resolveHr) && hasHalfViews &&
        type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        resolveHr = E_INVALIDARG;
    }
    if (FAILED(resolveHr)) {
        state.lastTableResolveHr = resolveHr;
        if (resolveHr == E_OUTOFMEMORY) {
            g_gfxTableResolveOom.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            g_gfxTableResolveInv.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> s_tableResolveFail{0ull};
            UINT64 sample = 0ull;
            if (ShouldSampleTrace(s_tableResolveFail, sample)) {
                pc_compat::Trace(
                    "[pc_compat][translated-gfx] table-resolve-failed hr=0x%08lX handle=0x%llX count=%u unb=%u sample=%llu",
                    static_cast<DWORD>(resolveHr),
                    static_cast<unsigned long long>(titleHandle),
                    tableCount,
                    isUnboundedOrDefault ? 1u : 0u,
                    static_cast<unsigned long long>(sample));
            }
        }
        return false;
    }
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        SyncTranslatedTableUmaTextures(state.list, titleHandle, resolvedCount, state.recordedUmaUploads);
    }
    bool refreshedUmaBuffers = false;
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        ComPtr<ID3D12Device> devHold;
        (void)RefreshTranslatedTableUmaBuffers(
            MakeTranslatedBufRefreshCtx(state.list, devHold, &state.recordedUmaUploads),
            state.list.descriptors.get(), titleHandle, resolvedCount);
        refreshedUmaBuffers = true;
    }
    UINT64 tableAliasSeq = 0ull;
    std::array<ID3D12Resource*, 8u> tableBoundTwins{};
    UINT tableBoundTwinCount = 0u;
    std::array<ID3D12Resource*, 8u> tableWrittenSources{};
    UINT tableWrittenSourceCount = 0u;
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        const auto& aliasReg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
        if (aliasReg.HasActiveTwins()) {
            tableAliasSeq = aliasReg.CreationEpoch();
            ScanGfxTableForAliasTwinsAndSources(
                state.list, titleHandle, resolvedCount,
                tableBoundTwins.data(), static_cast<UINT>(tableBoundTwins.size()),
                tableBoundTwinCount,
                tableWrittenSources.data(), static_cast<UINT>(tableWrittenSources.size()),
                tableWrittenSourceCount);
            if (tableBoundTwinCount > 0u) {
                SyncBoundCrossFormatAliasTwinsForGfxDraw(
                    state, tableBoundTwins.data(), tableBoundTwinCount);
            }
            for (UINT si = 0u; si < tableWrittenSourceCount; ++si) {
                AppendUniqueGfxAliasResource(
                    tableWrittenSources[si],
                    state.aliasTwinWrittenSources.data(),
                    static_cast<UINT>(state.aliasTwinWrittenSources.size()),
                    state.aliasTwinWrittenSourceCount);
            }
        }
    }
    if (tableCount == 8u && TraceTranslatedGfxDrawsEnabled()) {
        static std::array<std::atomic<bool>, 256u> traced{};
        const auto& sha = state.plan.primarySha256;
        if (!traced[sha[0]].exchange(true, std::memory_order_relaxed)) {
            using Bridge = pc_compat::ScarlettDescriptorBridge;
            std::array<Bridge::CpuMirrorToken, 8u> words{};
            if (FastSehCopyCurrentProcessMemory(
                    words.data(), reinterpret_cast<const void*>(static_cast<UINT_PTR>(titleHandle)),
                    sizeof(words))) {
                std::array<UINT, 8u> tags{};
                for (size_t i = 0; i < words.size(); ++i) {
                    tags[i] = words[i].magic == Bridge::kCpuMirrorTokenMagic
                        ? words[i].kindAndGen & 0xFu : words[i].magic;
                }
                pc_compat::Trace(
                    "[pc_compat][translated-packed-table] vs=%02X%02X%02X%02X ps=%02X%02X%02X%02X "
                    "rt=%p slot=%u lease=%u tags=%X,%X,%X,%X,%X,%X,%X,%X",
                    UINT{sha[0]}, UINT{sha[1]}, UINT{sha[2]}, UINT{sha[3]},
                    UINT{state.plan.psSha256[0]}, UINT{state.plan.psSha256[1]},
                    UINT{state.plan.psSha256[2]}, UINT{state.plan.psSha256[3]},
                    static_cast<const void*>(state.list.clearAttachments.color[0].resource.Get()),
                    out.heapIndex, lease ? 1u : 0u,
                    tags[0], tags[1], tags[2], tags[3], tags[4], tags[5], tags[6], tags[7]);
                for (UINT i = 0; i < static_cast<UINT>(words.size()); ++i) {
                    const auto& token = words[i];
                    if (token.magic != Bridge::kCpuMirrorTokenMagic) {
                        continue;
                    }
                    if (tags[i] == Bridge::kCpuMirrorKindCbv) {
                        std::array<uint32_t, 20u> block{};
                        const bool read = token.cbv.titleSize >= 26u * 16u && FastSehCopyCurrentProcessMemory(
                            block.data(), reinterpret_cast<const void*>(token.cbv.titleAddr + 21u * 16u),
                            sizeof(block));
                        pc_compat::Trace(
                            "[pc_compat][translated-table-cbv] i=%u bytes=%u regs21_25=%u "
                            "%08X,%08X,%08X,%08X diag=%08X,%08X,%08X,%08X",
                            i, token.cbv.titleSize, read ? 1u : 0u,
                            block[0], block[1], block[2], block[3],
                            block[4], block[9], block[14], block[19]);
                        continue;
                    }
                    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
                    ComPtr<ID3D12Resource> res;
                    state.list.descriptors->InspectCpuMirrorSrv(token, desc, res);
                    if (!res) {
                        continue;
                    }
                    const auto d = res->GetDesc();
                    std::array<uint32_t, 4u> data{};
                    if (desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
                        (desc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0 &&
                        desc.Buffer.NumElements >= data.size()) {
                        D3D12_HEAP_PROPERTIES props{};
                        const UINT64 off = desc.Buffer.FirstElement * sizeof(DWORD);
                        if (off <= d.Width && sizeof(data) <= d.Width - off &&
                            SUCCEEDED(res->GetHeapProperties(&props, nullptr)) &&
                            props.Type == D3D12_HEAP_TYPE_UPLOAD) {
                            void* mapped = nullptr;
                            const D3D12_RANGE readRange{static_cast<SIZE_T>(off), static_cast<SIZE_T>(off + sizeof(data))};
                            if (SUCCEEDED(res->Map(0, &readRange, &mapped)) && mapped) {
                                std::memcpy(data.data(), static_cast<const std::byte*>(mapped) + off, sizeof(data));
                                const D3D12_RANGE noWrite{0, 0};
                                res->Unmap(0, &noWrite);
                            }
                        }
                        pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry entry{};
                        std::array<uint32_t, 4u> titleData{};
                        if (state.list.resourceRegistry &&
                            state.list.resourceRegistry->LookupByNative(res.Get(), entry) &&
                            entry.baseAddress && off <= entry.backingBytes &&
                            sizeof(titleData) <= entry.backingBytes - off &&
                            entry.baseAddress <= UINT64_MAX - off &&
                            FastSehCopyCurrentProcessMemory(
                                titleData.data(), reinterpret_cast<const void*>(entry.baseAddress + off),
                                sizeof(titleData))) {
                            pc_compat::Trace(
                                "[pc_compat][translated-table-uma] i=%u bytes=%u va=%llX data=%08X,%08X,%08X,%08X",
                                i, desc.Buffer.NumElements * 4u,
                                static_cast<unsigned long long>(entry.baseAddress + off),
                                titleData[0], titleData[1], titleData[2], titleData[3]);
                        }
                    }
                    pc_compat::Trace(
                        "[pc_compat][translated-table-srv] i=%u res=%p dim=%u fmt=%u size=%llux%u "
                        "first=%llX data=%08X,%08X,%08X,%08X",
                        i, static_cast<const void*>(res.Get()), static_cast<UINT>(desc.ViewDimension),
                        static_cast<UINT>(desc.Format), static_cast<unsigned long long>(d.Width), d.Height,
                        static_cast<unsigned long long>(desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER
                            ? desc.Buffer.FirstElement : 0ull),
                        data[0], data[1], data[2], data[3]);
                }
            }
        }
    }
    out.isSampler = type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && !out.isSampler) {
        return false;
    }
    out.resolvedSpan = lease ? lease->Count() : resolvedCount;
    size_t leaseIndex = SIZE_MAX;
    const void* leasePtr = nullptr;
    if (lease) {
        if (state.list.dynamicTableLeasesGeneration != state.list.recordingGeneration) {
            state.list.dynamicTableLeases.clear();
            state.list.dynamicTableLeasesGeneration = state.list.recordingGeneration;
        }
        leaseIndex = state.list.dynamicTableLeases.size();
        const auto* const leaseRaw = lease.Get();
        leasePtr = leaseRaw;
        state.list.dynamicTableLeases.push_back(std::move(lease));
        if (leaseRaw && !leaseRaw->UavShadows().empty()) {
            RecordUavShadowPreSyncForLease(state, leaseRaw);
        }
    } else if (!out.isSampler) {
        RecordUavShadowPreSyncForDirectTable(state, titleHandle, resolvedCount);
    }
    if (state.cachedTableCount < state.cachedTables.size()) {
        const bool spanCovered =
            (resolvedCount == tableCount) ||
            (populatedEnd > 0u && resolvedCount >= populatedEnd);
        const bool directCacheable =
            hasTokenDigest && leasePtr == nullptr && spanCovered;
        const bool leaseCacheable =
            hasTokenDigest && leasePtr != nullptr && spanCovered;
        state.cachedTables[state.cachedTableCount++] =
            TranslatedResolvers::CachedTable{
                titleHandle, tableCount, out,
                directCacheable || leaseCacheable,
                directCacheable,
                leaseCacheable && readOnlyCrossListSafe,
                false,
                tokenDigestLo, tokenDigestHi, leaseIndex, leasePtr,
                refreshedUmaBuffers,
                tableAliasSeq, tableBoundTwinCount, tableBoundTwins,
                tableWrittenSourceCount, tableWrittenSources,
                curBridgeEpoch, curHeapGen, halfViewSig};
    }
    return true;
}
catch (...) {
    return false;
}

bool ResolveTable(void* context, UINT64 titleHandle, gfx::ResolvedGraphicsTable& out) noexcept
{
    gfx::GraphicsTableResolveRequest req{};
    req.titleHandle = titleHandle;
    return ResolveTableEx(context, req, out);
}

bool ResolveRootIndexedTable(
    void* context,
    const gfx::RootIndexedTableRequest& req,
    gfx::ResolvedRootIndexedTable& out) noexcept
try
{
    out = {};
    if (!context) {
        return false;
    }
    auto& state = *static_cast<TranslatedResolvers*>(context);
    state.lastTitleHandle = req.titleHandle;
    if (!state.list.descriptors || !state.boundViewHeap ||
        req.titleHandle == 0ull || req.requiredSpan == 0u || req.relativeIndices.empty()) {
        return false;
    }

    const D3D12_DESCRIPTOR_HEAP_DESC viewHeapDesc = state.boundViewHeap->GetDesc();
    if (viewHeapDesc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
        (viewHeapDesc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == 0 ||
        viewHeapDesc.NumDescriptors == 0u) {
        return false;
    }
    const UINT viewHeapCount = viewHeapDesc.NumDescriptors;
    const UINT viewHeapLimit = state.plan.viewHeapLimit;

    std::array<uint32_t, gfx::kMaxHalfViewSlotsPerTable> halfSlots{};
    uint32_t halfSlotCount = 0u;
    uint32_t halfRequiredSpan = 0u;
    {
        const auto appendStageHalfViews = [&](const cache::TranslatedStagePlan& stage) noexcept -> bool {
            for (const auto& place : stage.halfViews) {
                if (place.rootSlot != req.tableSlot) {
                    continue;
                }
                if (!place.IsDescriptorSlotAligned()) {
                    return false;
                }
                const uint32_t relIdx = place.DescriptorIndex();
                if (relIdx == UINT32_MAX || relIdx + 1u > 4096u) {
                    return false;
                }
                bool dup = false;
                for (uint32_t k = 0u; k < halfSlotCount; ++k) {
                    if (halfSlots[k] == relIdx) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    if (halfSlotCount >= halfSlots.size()) {
                        return false;
                    }
                    halfSlots[halfSlotCount++] = relIdx;
                }
                halfRequiredSpan = (std::max)(halfRequiredSpan, relIdx + 1u);
            }
            return true;
        };
        if (!appendStageHalfViews(state.plan.hasMs ? state.plan.ms : state.plan.vs)) {
            state.lastTableResolveHr = E_INVALIDARG;
            return false;
        }
        if (state.plan.hasPs && !appendStageHalfViews(state.plan.ps)) {
            state.lastTableResolveHr = E_INVALIDARG;
            return false;
        }
        if (halfSlotCount > 1u) {
            std::sort(halfSlots.data(), halfSlots.data() + halfSlotCount);
        }
    }
    const std::span<const uint32_t> halfViewRelSlots(halfSlots.data(), halfSlotCount);

    using Bridge = pc_compat::ScarlettDescriptorBridge;
    const bool cpuMirrorOn = state.list.descriptors->CpuCopyMirrorEnabled();
    bool needCbvSnapshot = req.hasCbv;
    if (!needCbvSnapshot) {
        if (const auto* titleRootEntry = ResolveTitleRootEntryLazy(state)) {
            needCbvSnapshot = titleRootEntry->TableHasCbvRange(req.tableSlot);
        }
    }
    if (!needCbvSnapshot && cpuMirrorOn) {
        for (const uint32_t relIndex : req.relativeIndices) {
            UINT64 sourceHandle = 0ull;
            if (!gfx::ComputeRootIndexedSourceHandle(req.titleHandle, relIndex, sourceHandle) ||
                sourceHandle < 0x10000ull) {
                continue;
            }
            Bridge::CpuMirrorToken tok{};
            if (FastSehCopyCurrentProcessMemory(
                    &tok, reinterpret_cast<const void*>(static_cast<UINT_PTR>(sourceHandle)),
                    sizeof(tok)) &&
                tok.magic == Bridge::kCpuMirrorTokenMagic &&
                static_cast<uint8_t>(tok.kindAndGen & 0xFu) == Bridge::kCpuMirrorKindCbv) {
                needCbvSnapshot = true;
                break;
            }
        }
    }

    if (state.list.dynamicTableLeasesGeneration != state.list.recordingGeneration) {
        state.list.dynamicTableLeases.clear();
        state.list.dynamicTableLeasesGeneration = state.list.recordingGeneration;
    }
    const size_t retainedBefore = state.list.transferResources.size();
    const size_t heapsBefore = state.list.boundDescriptorHeaps.size();
    const size_t leasesBefore = state.list.dynamicTableLeases.size();
    bool preparingSourceViews = false;

    ComPtr<Bridge::DynamicTableLease> pendingLease;
    const Bridge::DynamicTableLease* retainedLease = nullptr;
    HRESULT lastResolveHr = S_OK;

    const auto syncAliasRange = [&](UINT64 rangeHandle, UINT rangeCount) noexcept {
        if (rangeHandle < 0x10000ull || rangeCount == 0u) {
            return;
        }
        const auto& aliasReg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
        if (!aliasReg.HasActiveTwins()) {
            return;
        }
        std::array<ID3D12Resource*, 8u> boundTwins{};
        UINT boundTwinCount = 0u;
        std::array<ID3D12Resource*, 8u> writtenSources{};
        UINT writtenSourceCount = 0u;
        ScanGfxTableForAliasTwinsAndSources(
            state.list, rangeHandle, rangeCount,
            boundTwins.data(), static_cast<UINT>(boundTwins.size()), boundTwinCount,
            writtenSources.data(), static_cast<UINT>(writtenSources.size()), writtenSourceCount);
        if (boundTwinCount > 0u) {
            SyncBoundCrossFormatAliasTwinsForGfxDraw(state, boundTwins.data(), boundTwinCount);
        }
        for (UINT si = 0u; si < writtenSourceCount; ++si) {
            AppendUniqueGfxAliasResource(
                writtenSources[si],
                state.aliasTwinWrittenSources.data(),
                static_cast<UINT>(state.aliasTwinWrittenSources.size()),
                state.aliasTwinWrittenSourceCount);
        }
    };

    const auto resolveSpan = [&](const gfx::RootIndexedTableRequest& r,
                                 gfx::ResolvedRootIndexedTable& cand) noexcept -> bool {
        D3D12_GPU_DESCRIPTOR_HANDLE native{};
        D3D12_DESCRIPTOR_HEAP_TYPE type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        ID3D12DescriptorHeap* resolvedHeap = nullptr;
        UINT resolvedHeapIndex = 0u;
        const UINT effectiveSpan = (std::max)(r.requiredSpan, halfRequiredSpan);
        if (halfSlotCount > 0u && effectiveSpan > 4096u) {
            lastResolveHr = E_INVALIDARG;
            state.lastTableResolveHr = E_INVALIDARG;
            return false;
        }
        pendingLease.Reset();
        state.lastTableResolveHr = S_OK;
        HRESULT hr = state.list.descriptors->ResolveGpuTableForTranslated(
            r.titleHandle, effectiveSpan, native,
            &resolvedHeap, &resolvedHeapIndex, &type, &pendingLease,
            /*requireFullSpan=*/true, needCbvSnapshot, halfViewRelSlots);
        if (hr == E_OUTOFMEMORY) {
            SharedReadOnlyTableLeaseCache::Instance().EvictForBridge(state.list.descriptors.get());
            pc_compat::scarlett_compute::NotifyBridgeLeaseOom(state.list.descriptors.get());
            pendingLease.Reset();
            hr = state.list.descriptors->ResolveGpuTableForTranslated(
                r.titleHandle, effectiveSpan, native,
                &resolvedHeap, &resolvedHeapIndex, &type, &pendingLease,
                /*requireFullSpan=*/true, needCbvSnapshot, halfViewRelSlots);
        }
        if (FAILED(hr)) {
            lastResolveHr = hr;
            state.lastTableResolveHr = hr;
            if (hr == E_OUTOFMEMORY) {
                g_gfxTableResolveOom.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                g_gfxTableResolveInv.fetch_add(1ull, std::memory_order_relaxed);
            }
            return false;
        }
        if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            cand.isSampler = (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            return false;
        }
        UINT resolvedSpan = 0u;
        if (pendingLease) {
            if (pendingLease->BaseIndex() != resolvedHeapIndex) {
                return false;
            }
            resolvedSpan = pendingLease->Count();
            if (resolvedSpan < effectiveSpan) {
                return false;
            }
        } else {
            D3D12_GPU_DESCRIPTOR_HANDLE directGpu{};
            ID3D12DescriptorHeap* directHeap = nullptr;
            UINT directIndex = 0u;
            D3D12_DESCRIPTOR_HEAP_TYPE directType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            const HRESULT directHr = state.list.descriptors->ResolveGpuSlot(
                r.titleHandle, effectiveSpan, directGpu,
                &directHeap, &directIndex, &directType, /*requireInitialized=*/false);
            if (FAILED(directHr) ||
                directHeap != resolvedHeap ||
                directIndex != resolvedHeapIndex ||
                directType != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                return false;
            }
            if (state.list.descriptors->HasAnyShaderVisiblePendingRawDirty()) {
                (void)state.list.descriptors->EnsureGpuRangeMaterialized(r.titleHandle, effectiveSpan);
            }
            resolvedSpan = effectiveSpan;
        }
        cand.heap = resolvedHeap;
        cand.heapIndex = resolvedHeapIndex;
        cand.resolvedSpan = resolvedSpan;
        cand.isSampler = false;
        cand.lifetimeRetained = false;
        return true;
    };

    const auto retainTable = [&](const gfx::ResolvedRootIndexedTable& cand) noexcept -> bool {
        try {
            const auto same = [h = cand.heap](const ComPtr<ID3D12DescriptorHeap>& entry) noexcept {
                return entry.Get() == h;
            };
            if (std::none_of(state.list.boundDescriptorHeaps.begin(),
                             state.list.boundDescriptorHeaps.end(), same)) {
                state.list.boundDescriptorHeaps.emplace_back(cand.heap);
            }
            if (pendingLease) {
                const auto* const rawLease = pendingLease.Get();
                state.list.dynamicTableLeases.push_back(std::move(pendingLease));
                retainedLease = rawLease;
            }
            return true;
        } catch (...) {
            return false;
        }
    };

    const auto prepareSourceView = [&](uint8_t /*tableSlot*/, UINT64 sourceHandle,
                                       uint32_t /*relIndex*/, UINT /*absHeapIndex*/) noexcept -> bool {
        preparingSourceViews = true;
        if (cpuMirrorOn && sourceHandle >= 0x10000ull) {
            Bridge::CpuMirrorToken tok{};
            if (FastSehCopyCurrentProcessMemory(
                    &tok, reinterpret_cast<const void*>(static_cast<UINT_PTR>(sourceHandle)),
                    sizeof(tok))) {
                if (tok.magic == Bridge::kCpuMirrorTokenMagic) {
                    const uint8_t kind = static_cast<uint8_t>(tok.kindAndGen & 0xFu);
                    if (kind == Bridge::kCpuMirrorKindUav || kind == Bridge::kCpuMirrorKindLazyUav) {
                        Bridge::CpuMirrorToken effectiveTok = tok;
                        ComPtr<ID3D12Resource> uavRes;
                        if (Bridge::IsPendingRawToken(tok)) {
                            Bridge::PendingRawMaterializeResult matRes{};
                            if (state.list.descriptors->ResolvePendingRawTokenForExternal(
                                    tok, effectiveTok, &matRes) &&
                                matRes.ok && !matRes.isNull && matRes.resource) {
                                uavRes = std::move(matRes.resource);
                            }
                        }
                        if (uavRes && !RetainResource(state.list, uavRes.Get())) {
                            return false;
                        }
                    } else if (kind != Bridge::kCpuMirrorKindNone && kind != Bridge::kCpuMirrorKindCbv) {
                        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
                        ComPtr<ID3D12Resource> res;
                        state.list.descriptors->InspectCpuMirrorSrv(tok, srvDesc, res);
                        if (res && !RetainResource(state.list, res.Get())) {
                            return false;
                        }
                    }
                }
                SyncTranslatedTableUmaTextures(state.list, sourceHandle, 1u, state.recordedUmaUploads);
                ComPtr<ID3D12Device> devHold;
                (void)RefreshTranslatedTableUmaBuffers(
                    MakeTranslatedBufRefreshCtx(state.list, devHold, &state.recordedUmaUploads),
                    state.list.descriptors.get(), sourceHandle, 1u);
                syncAliasRange(sourceHandle, 1u);
            }
        }
        if (!retainedLease) {
            if (state.list.descriptors->HasAnyShaderVisiblePendingRawDirty()) {
                (void)state.list.descriptors->EnsureGpuRangeMaterialized(sourceHandle, 1u);
            }
            RecordUavShadowPreSyncForDirectTable(state, sourceHandle, 1u);
        }
        return true;
    };

    const auto rollback = [&]() noexcept {
        pendingLease.Reset();
        retainedLease = nullptr;
        // A previous view may already have queued texture or shadow copies.
        // Keep anything they reference alive until the command list retires.
        if (!preparingSourceViews) {
            state.list.boundDescriptorHeaps.resize(heapsBefore);
            state.list.dynamicTableLeases.resize(leasesBefore);
            state.list.transferResources.resize(retainedBefore);
        }
    };

    const char* rivErr = nullptr;
    if (!gfx::PrepareRootIndexedTableScoped(
            req, resolveSpan, retainTable, prepareSourceView, rollback,
            state.boundViewHeap, viewHeapCount, viewHeapLimit, out, &rivErr)) {
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> s_rivResolveFail{0ull};
            UINT64 sample = 0ull;
            if (ShouldSampleTrace(s_rivResolveFail, sample)) {
                pc_compat::Trace(
                    "[pc_compat][translated-gfx] root-indexed-table-failed reason=%s hr=0x%08lX "
                    "slot=%u handle=0x%llX base=%u req=%u views=%zu sample=%llu",
                    rivErr ? rivErr : "unknown",
                    static_cast<DWORD>(lastResolveHr),
                    static_cast<UINT>(req.tableSlot),
                    static_cast<unsigned long long>(req.titleHandle),
                    req.baseTableSpan,
                    req.requiredSpan,
                    req.relativeIndices.size(),
                    static_cast<unsigned long long>(sample));
            }
        }
        return false;
    }

    if (req.baseTableSpan > 0u) {
        SyncTranslatedTableUmaTextures(
            state.list, req.titleHandle, req.baseTableSpan, state.recordedUmaUploads);
        ComPtr<ID3D12Device> devHold;
        (void)RefreshTranslatedTableUmaBuffers(
            MakeTranslatedBufRefreshCtx(state.list, devHold, &state.recordedUmaUploads),
            state.list.descriptors.get(), req.titleHandle, req.baseTableSpan);
        syncAliasRange(req.titleHandle, req.baseTableSpan);
    }
    if (retainedLease) {
        if (!retainedLease->UavShadows().empty()) {
            RecordUavShadowPreSyncForLease(state, retainedLease);
        }
    } else if (req.baseTableSpan > 0u) {
        RecordUavShadowPreSyncForDirectTable(state, req.titleHandle, req.baseTableSpan);
    }
    return true;
}
catch (...) {
    out = {};
    return false;
}

struct RetainedResourceListCache {
    struct Entry {
        const ScarlettCommandList* list = nullptr;
        UINT64 generation = 0ull;
        const ID3D12Resource* resource = nullptr;
        size_t index = SIZE_MAX;
    };

    static constexpr size_t kSetCount = 128u;
    static constexpr size_t kWays = 2u;
    static_assert((kSetCount & (kSetCount - 1u)) == 0u);

    std::array<std::array<Entry, kWays>, kSetCount> sets{};
    std::array<uint8_t, kSetCount> nextWay{};

    static size_t SetIndex(const ScarlettCommandList* list, UINT64 gen, const ID3D12Resource* res) noexcept
    {
        uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res)) ^
                     (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(list)) * 0x9E3779B185EBCA87ull) ^
                     (gen * 0xBF58476D1CE4E5B9ull);
        x ^= x >> 30u;
        x *= 0xBF58476D1CE4E5B9ull;
        x ^= x >> 27u;
        return static_cast<size_t>(x) & (kSetCount - 1u);
    }

    bool ContainsValid(const ScarlettCommandList& list, const ID3D12Resource* res) const noexcept
    {
        const auto& ways = sets[SetIndex(&list, list.recordingGeneration, res)];
        for (size_t w = 0u; w < kWays; ++w) {
            const auto& e = ways[w];
            if (e.list == &list && e.generation == list.recordingGeneration && e.resource == res &&
                e.index < list.transferResources.size() &&
                list.transferResources[e.index].Get() == res) {
                return true;
            }
        }
        return false;
    }

    void Record(const ScarlettCommandList& list, const ID3D12Resource* res, size_t index) noexcept
    {
        const size_t setIdx = SetIndex(&list, list.recordingGeneration, res);
        auto& ways = sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].list == &list && ways[w].generation == list.recordingGeneration &&
                ways[w].resource == res) {
                ways[w].index = index;
                return;
            }
        }
        const size_t victim = static_cast<size_t>(nextWay[setIdx]++ & 1u);
        ways[victim] = Entry{&list, list.recordingGeneration, res, index};
    }
};
thread_local RetainedResourceListCache g_retainedResourceCache{};

bool RetainResource(ScarlettCommandList& list, ID3D12Resource* resource) noexcept
try
{
    if (!resource) {
        return false;
    }
    if (g_retainedResourceCache.ContainsValid(list, resource)) {
        return true;
    }
    auto& retained = list.transferResources;
    constexpr size_t recentLimit = 16;
    const size_t start = retained.size() > recentLimit ? retained.size() - recentLimit : 0u;
    for (size_t i = start; i < retained.size(); ++i) {
        if (retained[i].Get() == resource) {
            g_retainedResourceCache.Record(list, resource, i);
            return true;
        }
    }
    const size_t newIndex = retained.size();
    retained.emplace_back(resource);
    g_retainedResourceCache.Record(list, resource, newIndex);
    return true;
}
catch (...) {
    return false;
}

thread_local bool g_lastRootVaRecordedGpuCopy = false;

bool ResolveRootVa(void* context, UINT64 titleVa, D3D12_ROOT_PARAMETER_TYPE type,
                   scarlett_compute::ResolvedRootGpuVa& out) noexcept
{
    auto& state = *static_cast<TranslatedResolvers*>(context);
    state.lastTitleVa = titleVa;
    const size_t transfersBefore = state.list.transferResources.size();
    g_lastRootVaRecordedGpuCopy = false;
    const bool resolved = state.ready.resolveRootVa &&
        state.ready.resolveRootVa(state.ready.rootVaContext, titleVa, type, out);
    if (g_lastRootVaRecordedGpuCopy || state.list.transferResources.size() > transfersBefore) {
        state.recordedUmaUploads = true;
    }
    if (!resolved || !RetainResource(state.list, out.resource.Get())) {
        return false;
    }
    if (type == D3D12_ROOT_PARAMETER_TYPE_UAV && out.resource) {
        ID3D12Resource* const res = out.resource.Get();
        bool seen = false;
        for (UINT i = 0u; i < state.umaUavCount; ++i) {
            if (state.umaUavResources[i] == res) {
                seen = true;
                break;
            }
        }
        if (!seen && state.umaUavCount < state.umaUavResources.size()) {
            state.umaUavResources[state.umaUavCount++] = res;
        }
    }
    return true;
}

bool DefaultResolveGraphicsRootVa(
    void* context, UINT64 titleVa, D3D12_ROOT_PARAMETER_TYPE type,
    scarlett_compute::ResolvedRootGpuVa& out) noexcept
try
{
    out = {};
    auto* list = static_cast<ScarlettCommandList*>(context);
    if (!list || titleVa < 0x10000ull) {
        return false;
    }
    const UINT64 minBytes = (type == D3D12_ROOT_PARAMETER_TYPE_CBV)
        ? static_cast<UINT64>(D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT)
        : sizeof(UINT);
    if (list->resourceRegistry) {
        pc_compat::ScarlettResourceAddressRegistry::ResolveOptions opts{};
        opts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        opts.includeProxy = true;
        opts.includeNative = true;
        pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry entry{};
        if (list->resourceRegistry->ResolveAny(titleVa, entry, opts)) {
            if (!entry.native && entry.proxy &&
                entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                if (ID3D12Resource* materialized = pc_compat::ScarlettResource::Unwrap(entry.proxy.Get())) {
                    entry.native = materialized;
                    entry.desc = materialized->GetDesc();
                }
            }
        }
        if (entry.native && entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            D3D12_RESOURCE_DESC resolvedDesc = entry.desc;
            if (resolvedDesc.Width == 0ull) {
                resolvedDesc = entry.native->GetDesc();
            }
            const UINT64 effectiveWidth =
                (resolvedDesc.Width > 0ull) ? (std::min)(entry.backingBytes, resolvedDesc.Width) : entry.backingBytes;
            if (entry.offset <= effectiveWidth && effectiveWidth - entry.offset >= minBytes) {
                const D3D12_GPU_VIRTUAL_ADDRESS baseGpu = entry.native->GetGPUVirtualAddress();
                const D3D12_GPU_VIRTUAL_ADDRESS gpuVa = baseGpu + entry.offset;
                const bool flagsOk =
                    (type == D3D12_ROOT_PARAMETER_TYPE_CBV) ||
                    (type == D3D12_ROOT_PARAMETER_TYPE_SRV &&
                     (resolvedDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0) ||
                    (type == D3D12_ROOT_PARAMETER_TYPE_UAV &&
                     (resolvedDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0);
                if (baseGpu && flagsOk && (gpuVa % minBytes) == 0ull) {
                    out.resource = entry.native;
                    out.gpuVirtualAddress = gpuVa;
                    out.remainingBytes = effectiveWidth - entry.offset;
                    out.desc = resolvedDesc;
                    out.isUmaPoolBacked = false;
                    if (type == D3D12_ROOT_PARAMETER_TYPE_CBV) {
                        ComPtr<ID3D12Device> devHold;
                        if (!TryStageNativeRootCbv(
                                ResolveDesktopDevice(*list, devHold), titleVa, type, out)) {
                            constexpr UINT64 kMaxCbvBytes =
                                UINT64{D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT} * 4ull * sizeof(UINT32);
                            const UINT64 refreshBytes = (std::min)(out.remainingBytes, kMaxCbvBytes);
                            (void)RefreshRegisteredUmaBufferAtVa(
                                MakeTranslatedBufRefreshCtx(*list, devHold, &g_lastRootVaRecordedGpuCopy),
                                entry.native.Get(), titleVa, refreshBytes);
                        }
                    } else if (type == D3D12_ROOT_PARAMETER_TYPE_SRV) {
                        ComPtr<ID3D12Device> devHold;
                        (void)RefreshRegisteredUmaBufferAtVa(
                            MakeTranslatedBufRefreshCtx(*list, devHold, &g_lastRootVaRecordedGpuCopy),
                            entry.native.Get(), titleVa, out.remainingBytes);
                    } else if (type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                        ComPtr<ID3D12Device> devHold;
                        (void)RefreshRegisteredUmaBufferAtVa(
                            MakeTranslatedBufRefreshCtx(*list, devHold, &g_lastRootVaRecordedGpuCopy),
                            entry.native.Get(), titleVa, out.remainingBytes);
                        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
                            entry.native.Get(), entry.offset, out.remainingBytes);
                    }
                    return true;
                }
            }
        }
    }
    if (list->computeRegistry) {
        ComPtr<ID3D12Device> devHold;
        if (ID3D12Device* dev = ResolveDesktopDevice(*list, devHold)) {
            if (list->computeRegistry->UmaRootBuffers().Resolve(dev, titleVa, type, out)) {
                return true;
            }
        }
    }
    return false;
}
catch (...) {
    out = {};
    return false;
}

struct BoundedRootViewListCache {
    struct Entry {
        const ID3D12DescriptorHeap* heap = nullptr;
        const ID3D12Resource* resource = nullptr;
        UINT64 offset = 0ull;
        UINT64 bytes = 0ull;
        bool isUav = false;
        bool allowUnalignedBias = false;
        D3D12_GPU_DESCRIPTOR_HANDLE handle{};
        size_t leaseIndex = SIZE_MAX;
        const void* leasePtr = nullptr;
        UINT byteBias = 0u;
    };

    static constexpr size_t kSlots = 256u;
    const ScarlettCommandList* list = nullptr;
    UINT64 generation = 0ull;
    std::array<Entry, kSlots> entries{};

    void EnsureList(const ScarlettCommandList& curList) noexcept
    {
        if (list != &curList || generation != curList.recordingGeneration) {
            list = &curList;
            generation = curList.recordingGeneration;
            for (auto& e : entries) {
                e.resource = nullptr;
            }
        }
    }

    static size_t HashKey(
        const ID3D12DescriptorHeap* heap,
        const ID3D12Resource* resource,
        UINT64 offset,
        UINT64 bytes,
        bool isUav,
        bool allowUnalignedBias) noexcept
    {
        UINT64 h = static_cast<UINT64>(reinterpret_cast<uintptr_t>(resource));
        h ^= static_cast<UINT64>(reinterpret_cast<uintptr_t>(heap)) * 0x9E3779B97F4A7C15ull;
        h ^= offset * 0xBF58476D1CE4E5B9ull;
        h ^= (bytes ^ (isUav ? 0x5555555555555555ull : 0ull)) * 0x94D049BB133111EBull;
        h ^= allowUnalignedBias ? 0xCD6BC279692B5CC9ull : 0ull;
        h ^= (h >> 30u);
        return static_cast<size_t>(h) & (kSlots - 1u);
    }

    bool Lookup(
        const ScarlettCommandList& curList,
        const ID3D12DescriptorHeap* heap,
        const ID3D12Resource* resource,
        UINT64 offset,
        UINT64 bytes,
        bool isUav,
        bool allowUnalignedBias,
        D3D12_GPU_DESCRIPTOR_HANDLE& outHandle,
        UINT& outByteBias) noexcept
    {
        EnsureList(curList);
        if (curList.dynamicTableLeasesGeneration != curList.recordingGeneration) {
            return false;
        }
        const size_t base = HashKey(heap, resource, offset, bytes, isUav, allowUnalignedBias);
        for (size_t probe = 0u; probe < 4u; ++probe) {
            const auto& e = entries[(base + probe) & (kSlots - 1u)];
            if (e.resource == resource &&
                e.heap == heap &&
                e.offset == offset &&
                e.bytes == bytes &&
                e.isUav == isUav &&
                e.allowUnalignedBias == allowUnalignedBias &&
                e.leaseIndex < curList.dynamicTableLeases.size() &&
                curList.dynamicTableLeases[e.leaseIndex].Get() == e.leasePtr &&
                e.handle.ptr != 0u) {
                outHandle = e.handle;
                outByteBias = e.byteBias;
                return true;
            }
        }
        return false;
    }

    void Store(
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
        UINT byteBias) noexcept
    {
        EnsureList(curList);
        const size_t base = HashKey(heap, resource, offset, bytes, isUav, allowUnalignedBias);
        size_t dst = base;
        for (size_t probe = 0u; probe < 4u; ++probe) {
            const size_t idx = (base + probe) & (kSlots - 1u);
            if (entries[idx].resource == nullptr ||
                (entries[idx].resource == resource &&
                 entries[idx].heap == heap &&
                 entries[idx].offset == offset &&
                 entries[idx].bytes == bytes &&
                 entries[idx].isUav == isUav &&
                 entries[idx].allowUnalignedBias == allowUnalignedBias)) {
                dst = idx;
                break;
            }
        }
        entries[dst] = Entry{heap, resource, offset, bytes, isUav, allowUnalignedBias,
                             handle, leaseIndex, leasePtr, byteBias};
    }
};

thread_local BoundedRootViewListCache g_boundedRootViewCache{};

bool MakeBoundedRootView(void* context, ID3D12DescriptorHeap* heap,
                         D3D12_ROOT_PARAMETER_TYPE type,
                         const scarlett_compute::ResolvedRootGpuVa& root,
                         bool allowUnalignedBias,
                         D3D12_GPU_DESCRIPTOR_HANDLE& out) noexcept
try
{
    auto& state = *static_cast<TranslatedResolvers*>(context);
    auto& list = state.list;
    ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease;
    const UINT64 offset = root.gpuVirtualAddress - root.resource->GetGPUVirtualAddress();
    const bool isUav = (type == D3D12_ROOT_PARAMETER_TYPE_UAV);
    UINT byteBias = 0u;
    if (!list.descriptors) {
        return false;
    }
    const bool biasedView = allowUnalignedBias && (offset & 15ull) != 0ull;
    if (g_boundedRootViewCache.Lookup(
            list, heap, root.resource.Get(), offset, root.remainingBytes, isUav, biasedView,
            out, byteBias)) {
        state.lastBoundedRootViewByteBias = byteBias;
        g_translated3DDiag.rootSrvCacheHit.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }
    g_translated3DDiag.rootSrvCacheMiss.fetch_add(1ull, std::memory_order_relaxed);
    HRESULT rawHr = list.descriptors->CreateTranslatedRawRootView(
        heap, root.resource.Get(), offset, root.remainingBytes,
        isUav, out, lease, &byteBias, biasedView);
    if (rawHr == E_OUTOFMEMORY) {
        SharedReadOnlyTableLeaseCache::Instance().EvictForBridge(list.descriptors.get());
        pc_compat::scarlett_compute::NotifyBridgeLeaseOom(list.descriptors.get());
        rawHr = list.descriptors->CreateTranslatedRawRootView(
            heap, root.resource.Get(), offset, root.remainingBytes,
            isUav, out, lease, &byteBias, biasedView);
    }
    if (FAILED(rawHr)) {
        return false;
    }
    state.lastBoundedRootViewByteBias = byteBias;
    if (byteBias != 0u) {
        g_translated3DDiag.rootSrvBiased.fetch_add(1ull, std::memory_order_relaxed);
    }
    if (byteBias != 0u && pc_compat::TraceEnabled()) {
        static std::atomic<UINT64> s_biasedRootViews{0ull};
        UINT64 sample = 0ull;
        if (ShouldSampleTrace(s_biasedRootViews, sample)) {
            pc_compat::Trace(
                "[pc_compat][translated-gfx] bounded-root-view-bias sample=%llu type=%u offset=0x%llX bias=%u",
                static_cast<unsigned long long>(sample),
                static_cast<UINT>(type),
                static_cast<unsigned long long>(offset),
                byteBias);
        }
    }
    if (list.dynamicTableLeasesGeneration != list.recordingGeneration) {
        list.dynamicTableLeases.clear();
        list.dynamicTableLeasesGeneration = list.recordingGeneration;
    }
    const size_t leaseIndex = list.dynamicTableLeases.size();
    const void* const leasePtr = lease.Get();
    list.dynamicTableLeases.push_back(std::move(lease));
    if (leasePtr && out.ptr != 0u) {
        g_boundedRootViewCache.Store(
            list, heap, root.resource.Get(), offset, root.remainingBytes, isUav, biasedView,
            out, leaseIndex, leasePtr, byteBias);
    }
    return true;
}
catch (...) {
    return false;
}

void RefreshGraphicsBindlessHeapBuffers(void* context, ID3D12DescriptorHeap* viewHeap) noexcept
{
    auto& state = *static_cast<TranslatedResolvers*>(context);
    ComPtr<ID3D12Device> device;
    (void)RefreshBindlessHeapUmaBuffers(
        MakeTranslatedBufRefreshCtx(state.list, device, &state.recordedUmaUploads),
        state.list.descriptors.get(), viewHeap, CurrentTranslatedFrameIndex(state.list));
}

bool ResolveGraphicsTableViewTitleVa(
    void* context, uint8_t tableSlot, uint32_t dwordOffset, uint64_t& outTitleVa) noexcept
{
    const auto& list = *static_cast<const ScarlettCommandList*>(context);
    outTitleVa = 0ull;
    if (tableSlot >= list.translatedGraphicsTables.size()) {
        return false;
    }
    const auto& table = list.translatedGraphicsTables[tableSlot];
    return table.bound && binding_detail::ResolveTableViewTitleVaFromHandle(
        &list, table.titleHandle, dwordOffset, outTitleVa);
}

bool StageTranslatedIndexBuffer(
    ScarlettCommandList& list,
    D3D12_INDEX_BUFFER_VIEW& outIbView) noexcept
try
{
    outIbView = {};
    if (!list.vertexBufferStaging.hasPendingIb) {
        if (list.lastNativeIbView.BufferLocation && list.lastNativeIbView.SizeInBytes) {
            outIbView = list.lastNativeIbView;
            return true;
        }
        return false;
    }
    const auto& titleIb = list.vertexBufferStaging.pendingTitleIbView;
    if (!titleIb.BufferLocation || !titleIb.SizeInBytes) {
        return false;
    }
    const UINT indexBytes = titleIb.Format == DXGI_FORMAT_R16_UINT ? 2u :
        (titleIb.Format == DXGI_FORMAT_R32_UINT ? 4u : 0u);
    if (indexBytes == 0u || titleIb.SizeInBytes % indexBytes != 0u) {
        return false;
    }
    if (list.lastStagedIbVa == titleIb.BufferLocation &&
        list.lastStagedIbBytes == titleIb.SizeInBytes &&
        list.lastNativeIbView.BufferLocation != 0ull &&
        list.lastNativeIbView.Format == titleIb.Format) {
        outIbView = list.lastNativeIbView;
        return true;
    }
    if (list.resourceRegistry) {
        pc_compat::ScarlettResourceAddressRegistry::ResolveOptions opts{};
        opts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        opts.includeProxy = true;
        opts.includeNative = true;
        pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry entry{};
        if (list.resourceRegistry->ResolveAny(titleIb.BufferLocation, entry, opts)) {
            if (!entry.native && entry.proxy &&
                entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                if (ID3D12Resource* materialized = pc_compat::ScarlettResource::Unwrap(entry.proxy.Get())) {
                    entry.native = materialized;
                    entry.desc = materialized->GetDesc();
                }
            }
        }
        if (entry.native && entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            UINT64 resolvedWidth = entry.desc.Width;
            if (resolvedWidth == 0ull) {
                resolvedWidth = entry.native->GetDesc().Width;
            }
            const UINT64 effectiveWidth = (resolvedWidth > 0ull && entry.backingBytes > 0ull)
                ? (std::min)(resolvedWidth, entry.backingBytes)
                : ((resolvedWidth > 0ull) ? resolvedWidth : entry.backingBytes);
            if (entry.offset < effectiveWidth && (effectiveWidth - entry.offset) >= indexBytes) {
                const UINT64 availBytes = effectiveWidth - entry.offset;
                const UINT64 clampedIbBytes64 =
                    ((std::min)(static_cast<UINT64>(titleIb.SizeInBytes), availBytes) / indexBytes) * indexBytes;
                const UINT clampedIbBytes = static_cast<UINT>(clampedIbBytes64);
                const D3D12_GPU_VIRTUAL_ADDRESS baseGpu = entry.native->GetGPUVirtualAddress();
                if (clampedIbBytes >= indexBytes && baseGpu && entry.offset <= UINT64_MAX - baseGpu &&
                    (baseGpu + entry.offset) % indexBytes == 0u && RetainResource(list, entry.native.Get())) {
                    ComPtr<ID3D12Device> devHold;
                    if (RefreshRegisteredUmaBufferAtVa(
                        MakeTranslatedBufRefreshCtx(list, devHold, nullptr),
                        entry.native.Get(), titleIb.BufferLocation, clampedIbBytes).DidSync()) {
                        ++g_translatedGfxBindFilter.indirectWindowEpoch;
                        if (list.indirectClampScratch) {
                            list.indirectClampScratch->CloseLiveBatch();
                        }
                    }
                    outIbView.BufferLocation = baseGpu + entry.offset;
                    outIbView.SizeInBytes = clampedIbBytes;
                    outIbView.Format = titleIb.Format;
                    list.lastStagedIbVa = titleIb.BufferLocation;
                    list.lastStagedIbBytes = titleIb.SizeInBytes;
                    list.lastNativeIbView = outIbView;
                    return true;
                }
            }
        }
    }
    D3D12_VERTEX_BUFFER_VIEW asVb{};
    asVb.BufferLocation = titleIb.BufferLocation;
    asVb.SizeInBytes = titleIb.SizeInBytes;
    asVb.StrideInBytes = indexBytes;
    D3D12_VERTEX_BUFFER_VIEW nativeAsVb{};
    bool reused = false;
    if (FAILED(list.vertexBufferStaging.StageSingleView(list.desktop.Get(), asVb, nativeAsVb, reused)) ||
        !nativeAsVb.BufferLocation) {
        return false;
    }
    outIbView.BufferLocation = nativeAsVb.BufferLocation;
    outIbView.SizeInBytes = titleIb.SizeInBytes;
    outIbView.Format = titleIb.Format;
    list.lastStagedIbVa = titleIb.BufferLocation;
    list.lastStagedIbBytes = titleIb.SizeInBytes;
    list.lastNativeIbView = outIbView;
    return true;
}
catch (...) {
    outIbView = {};
    return false;
}

bool StageTranslatedVertexBuffers(
    ScarlettCommandList& list,
    const cache::TranslatedGraphicsPlan& plan,
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT>& outViews,
    UINT& outFirstSlot,
    UINT& outCount) noexcept
try
{
    outViews = {};
    outFirstSlot = 0u;
    outCount = 0u;
    // Only stage IA vertex buffer slots actually referenced by the active PSO's InputLayout.
    // Prevents stale/freed VB bindings from earlier draws from failing SV_VertexID or
    // buffer-pulling draws that consume zero IA slots (fixes [ind-skip] gSt-vbStage).
    uint32_t referencedSlotMask = 0u;
    for (const auto& elem : plan.inputElements) {
        if (elem.inputSlot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
            referencedSlotMask |= (1u << elem.inputSlot);
        }
    }
    if (referencedSlotMask == 0u) {
        return true;
    }
    const uint32_t mask = list.vertexBufferStaging.pendingVbValidMask;
    if (mask == 0u) {
        if ((referencedSlotMask & 1u) != 0u &&
            list.lastNativeVbView.BufferLocation && list.lastNativeVbView.SizeInBytes) {
            outViews[0] = list.lastNativeVbView;
            outFirstSlot = 0u;
            outCount = 1u;
        }
        return true;
    }
    const uint32_t activeMask = mask & referencedSlotMask;
    if (activeMask == 0u) {
        return true;
    }
    UINT firstSlot = D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
    UINT lastSlot = 0u;
    for (UINT slot = 0u; slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; ++slot) {
        if ((activeMask & (1u << slot)) == 0u) {
            continue;
        }
        const auto& titleView = list.vertexBufferStaging.pendingTitleVbViews[slot];
        if (!titleView.BufferLocation || !titleView.SizeInBytes) {
            continue;
        }
        D3D12_VERTEX_BUFFER_VIEW nativeView{};
        bool resolvedNative = false;
        // Resolve registered native/GPU-written buffers FIRST (matching StageTranslatedIndexBuffer)
        // so compute-written vertex buffers (skinning, particles, procedural geometry) are never
        // clobbered by copying stale CPU memory through StageSingleView.
        if (list.resourceRegistry) {
            pc_compat::ScarlettResourceAddressRegistry::ResolveOptions opts{};
            opts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            opts.includeProxy = true;
            opts.includeNative = true;
            pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry entry{};
            if (list.resourceRegistry->ResolveAny(titleView.BufferLocation, entry, opts)) {
                if (!entry.native && entry.proxy &&
                    entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                    if (ID3D12Resource* materialized = pc_compat::ScarlettResource::Unwrap(entry.proxy.Get())) {
                        entry.native = materialized;
                        entry.desc = materialized->GetDesc();
                    }
                }
            }
            if (entry.native && entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                UINT64 resolvedWidth = entry.desc.Width;
                if (resolvedWidth == 0ull) {
                    resolvedWidth = entry.native->GetDesc().Width;
                }
                const UINT64 effectiveWidth = (resolvedWidth > 0ull && entry.backingBytes > 0ull)
                    ? (std::min)(resolvedWidth, entry.backingBytes)
                    : ((resolvedWidth > 0ull) ? resolvedWidth : entry.backingBytes);
                if (entry.offset < effectiveWidth) {
                    const UINT64 availBytes = effectiveWidth - entry.offset;
                    const UINT clampedVbBytes = static_cast<UINT>(
                        (std::min)(static_cast<UINT64>(titleView.SizeInBytes), availBytes));
                    const D3D12_GPU_VIRTUAL_ADDRESS baseGpu = entry.native->GetGPUVirtualAddress();
                    if (clampedVbBytes > 0u && baseGpu && entry.offset <= UINT64_MAX - baseGpu &&
                        RetainResource(list, entry.native.Get())) {
                        ComPtr<ID3D12Device> devHold;
                        if (RefreshRegisteredUmaBufferAtVa(
                            MakeTranslatedBufRefreshCtx(list, devHold, nullptr),
                            entry.native.Get(), titleView.BufferLocation, clampedVbBytes).DidSync()) {
                            ++g_translatedGfxBindFilter.indirectWindowEpoch;
                            if (list.indirectClampScratch) {
                                list.indirectClampScratch->CloseLiveBatch();
                            }
                        }
                        if (!list.computeRecording.PrepareNativeVertexRead(list.desktop.Get(), entry.native.Get())) {
                            return false;
                        }
                        nativeView.BufferLocation = baseGpu + entry.offset;
                        nativeView.SizeInBytes = clampedVbBytes;
                        nativeView.StrideInBytes = titleView.StrideInBytes;
                        resolvedNative = true;
                    }
                }
            }
        }
        if (!resolvedNative) {
            bool reused = false;
            if (FAILED(list.vertexBufferStaging.StageSingleView(list.desktop.Get(), titleView, nativeView, reused)) ||
                !nativeView.BufferLocation) {
                return false;
            }
        }
        outViews[slot] = nativeView;
        if (firstSlot == D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
            firstSlot = slot;
        }
        lastSlot = slot;
    }
    if (firstSlot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
        outFirstSlot = firstSlot;
        outCount = (lastSlot - firstSlot) + 1u;
    }
    return true;
}
catch (...) {
    outFirstSlot = 0u;
    outCount = 0u;
    return false;
}

struct BuiltinProviderScratch {
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vbViews{};
    std::vector<std::byte> expandSrc;
    std::vector<std::byte> expandIndices;
    std::vector<std::byte> gatherSrc;
    std::vector<uint8_t> rectCorners;
    std::shared_ptr<const cache::StrideBuffer> zeroStrideHold;
    const ScarlettCommandList* zeroStrideList = nullptr;
    UINT64 zeroStrideGen = 0ull;
    ID3D12Device* zeroStrideDev = nullptr;
    std::shared_ptr<const gfx::SamplerHeapHandle> fallbackSamplerHold;
    const ScarlettCommandList* fallbackSamplerList = nullptr;
    UINT64 fallbackSamplerGen = 0ull;
    ID3D12Device* fallbackSamplerDev = nullptr;
    const ScarlettCommandList* liveStrideList = nullptr;
    UINT64 liveStrideGen = 0ull;
    const pc_compat::ScarlettDescriptorBridge* liveStrideBridge = nullptr;
    ID3D12DescriptorHeap* liveStrideHeap = nullptr;
    ID3D12Resource* liveStrideRes = nullptr;
    const ScarlettCommandList* nullRtvList = nullptr;
    UINT64 nullRtvGen = 0ull;
    ID3D12Device* nullRtvDev = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE nullRtvHandle{};
    const ScarlettCommandList* polyIbList = nullptr;
    UINT64 polyIbGen = 0ull;
    ID3D12Device* polyIbDev = nullptr;
    ID3D12Resource* polyIbRes = nullptr;
};
thread_local BuiltinProviderScratch g_builtinScratch{};

struct AttachmentMetaListCache {
    struct Entry {
        const ScarlettCommandList* list = nullptr;
        UINT64 generation = 0ull;
        const ID3D12Resource* resource = nullptr;
        D3D12_RESOURCE_DESC desc{};
        bool isUploadOrReadback = false;
    };

    static constexpr size_t kSetCount = 32u;
    static constexpr size_t kWays = 2u;
    static_assert((kSetCount & (kSetCount - 1u)) == 0u);

    std::array<std::array<Entry, kWays>, kSetCount> sets{};
    std::array<uint8_t, kSetCount> nextWay{};

    static size_t SetIndex(const ScarlettCommandList* list, UINT64 gen, const ID3D12Resource* res) noexcept
    {
        uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res)) ^
                     (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(list)) * 0x9E3779B185EBCA87ull) ^
                     (gen * 0xBF58476D1CE4E5B9ull);
        x ^= x >> 30u;
        x *= 0xBF58476D1CE4E5B9ull;
        x ^= x >> 27u;
        return static_cast<size_t>(x) & (kSetCount - 1u);
    }

    const Entry& GetOrQuery(const ScarlettCommandList& list, ID3D12Resource* res) noexcept
    {
        const size_t setIdx = SetIndex(&list, list.recordingGeneration, res);
        auto& ways = sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].list == &list && ways[w].generation == list.recordingGeneration &&
                ways[w].resource == res) {
                return ways[w];
            }
        }
        D3D12_HEAP_PROPERTIES heapProps{};
        bool isUploadOrReadback = false;
        if (SUCCEEDED(res->GetHeapProperties(&heapProps, nullptr))) {
            isUploadOrReadback =
                (heapProps.Type == D3D12_HEAP_TYPE_UPLOAD ||
                 heapProps.Type == D3D12_HEAP_TYPE_READBACK);
        }
        const size_t victim = static_cast<size_t>(nextWay[setIdx]++ & 1u);
        ways[victim] = Entry{&list, list.recordingGeneration, res, res->GetDesc(), isUploadOrReadback};
        return ways[victim];
    }
};
thread_local AttachmentMetaListCache g_attachmentMetaCache{};

bool IsConsolePolygonTopology(D3D_PRIMITIVE_TOPOLOGY topo) noexcept
{
    const UINT v = static_cast<UINT>(topo);
    return v == kScarlettRectListTopology ||
           v == kScarlettQuadListTopology19 ||
           v == kScarlettQuadListTopology32;
}

bool HasPerVertexInputElements(const cache::TranslatedGraphicsPlan& plan) noexcept
{
    return std::any_of(plan.inputElements.begin(), plan.inputElements.end(),
        [](const cache::TranslatedGraphicsPlan::InputElement& e) {
            return e.slotClass == D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        });
}

bool SlotHasPerVertexElements(const cache::TranslatedGraphicsPlan& plan, UINT slot) noexcept
{
    if (plan.inputElements.empty()) {
        return true;
    }
    return std::any_of(plan.inputElements.begin(), plan.inputElements.end(),
        [slot](const cache::TranslatedGraphicsPlan::InputElement& e) {
            return e.inputSlot == slot && e.slotClass == D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        });
}

enum class VertexAttrKind : uint8_t {
    F32,
    F16,
    Unorm16,
    Unorm8,
    Snorm16,
    Snorm8,
};

bool DecodeVertexAttrFormat(DXGI_FORMAT fmt, UINT& outComponents, VertexAttrKind& outKind) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: outComponents = 4u; outKind = VertexAttrKind::F32; return true;
    case DXGI_FORMAT_R32G32B32_FLOAT:    outComponents = 3u; outKind = VertexAttrKind::F32; return true;
    case DXGI_FORMAT_R32G32_FLOAT:       outComponents = 2u; outKind = VertexAttrKind::F32; return true;
    case DXGI_FORMAT_R32_FLOAT:          outComponents = 1u; outKind = VertexAttrKind::F32; return true;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: outComponents = 4u; outKind = VertexAttrKind::F16; return true;
    case DXGI_FORMAT_R16G16_FLOAT:       outComponents = 2u; outKind = VertexAttrKind::F16; return true;
    case DXGI_FORMAT_R16_FLOAT:          outComponents = 1u; outKind = VertexAttrKind::F16; return true;
    case DXGI_FORMAT_R16G16B16A16_UNORM: outComponents = 4u; outKind = VertexAttrKind::Unorm16; return true;
    case DXGI_FORMAT_R16G16_UNORM:       outComponents = 2u; outKind = VertexAttrKind::Unorm16; return true;
    case DXGI_FORMAT_R16_UNORM:          outComponents = 1u; outKind = VertexAttrKind::Unorm16; return true;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        outComponents = 4u; outKind = VertexAttrKind::Unorm8; return true;
    case DXGI_FORMAT_R8G8_UNORM:         outComponents = 2u; outKind = VertexAttrKind::Unorm8; return true;
    case DXGI_FORMAT_R8_UNORM:           outComponents = 1u; outKind = VertexAttrKind::Unorm8; return true;
    case DXGI_FORMAT_R16G16B16A16_SNORM: outComponents = 4u; outKind = VertexAttrKind::Snorm16; return true;
    case DXGI_FORMAT_R16G16_SNORM:       outComponents = 2u; outKind = VertexAttrKind::Snorm16; return true;
    case DXGI_FORMAT_R16_SNORM:          outComponents = 1u; outKind = VertexAttrKind::Snorm16; return true;
    case DXGI_FORMAT_R8G8B8A8_SNORM:     outComponents = 4u; outKind = VertexAttrKind::Snorm8; return true;
    case DXGI_FORMAT_R8G8_SNORM:         outComponents = 2u; outKind = VertexAttrKind::Snorm8; return true;
    case DXGI_FORMAT_R8_SNORM:           outComponents = 1u; outKind = VertexAttrKind::Snorm8; return true;
    default:
        return false;
    }
}

UINT VertexAttrKindBytes(VertexAttrKind kind) noexcept
{
    switch (kind) {
    case VertexAttrKind::F32: return 4u;
    case VertexAttrKind::F16:
    case VertexAttrKind::Unorm16:
    case VertexAttrKind::Snorm16: return 2u;
    case VertexAttrKind::Unorm8:
    case VertexAttrKind::Snorm8: return 1u;
    }
    return 1u;
}

float HalfBitsToFloat(uint16_t h) noexcept
{
    const uint32_t sign = static_cast<uint32_t>(h >> 15u) << 31u;
    const uint32_t exp = static_cast<uint32_t>((h >> 10u) & 0x1Fu);
    const uint32_t mant = static_cast<uint32_t>(h & 0x3FFu);
    if (exp == 0u) {
        if (mant == 0u) {
            return std::bit_cast<float>(sign);
        }
        const float v = static_cast<float>(mant) * (1.0f / 16777216.0f);
        return sign != 0u ? -v : v;
    }
    if (exp == 31u) {
        return std::bit_cast<float>(sign | 0x7F800000u | (mant << 13u));
    }
    return std::bit_cast<float>(sign | ((exp + 112u) << 23u) | (mant << 13u));
}

uint16_t FloatToHalfBits(float value) noexcept
{
    const uint32_t bits = std::bit_cast<uint32_t>(value);
    const uint16_t sign = static_cast<uint16_t>((bits >> 16u) & 0x8000u);
    const int32_t exp = static_cast<int32_t>((bits >> 23u) & 0xFFu) - 127 + 15;
    const uint32_t mant = bits & 0x7FFFFFu;
    if (exp >= 31) {
        if (exp == 143 && mant != 0u) {
            return static_cast<uint16_t>(sign | 0x7E00u);
        }
        return static_cast<uint16_t>(sign | 0x7C00u);
    }
    if (exp <= 0) {
        if (exp < -10) {
            return sign;
        }
        const uint32_t sig = 0x800000u | mant;
        const uint32_t shift = static_cast<uint32_t>(14 - exp);
        const uint32_t halfway = 1u << (shift - 1u);
        uint32_t q = sig >> shift;
        const uint32_t rem = sig & ((1u << shift) - 1u);
        if (rem > halfway || (rem == halfway && (q & 1u) != 0u)) {
            ++q;
        }
        return static_cast<uint16_t>(sign | q);
    }
    const uint32_t roundBit = (mant >> 13u) & 1u;
    const uint32_t rounded = mant + 0x0FFFu + roundBit;
    const uint32_t packed = (static_cast<uint32_t>(exp) << 10u) + (rounded >> 13u);
    if (packed >= 0x7C00u) {
        return static_cast<uint16_t>(sign | 0x7C00u);
    }
    return static_cast<uint16_t>(sign | packed);
}

float ReadVertexComponent(VertexAttrKind kind, const std::byte* attrBase, UINT compIndex) noexcept
{
    const std::byte* p = attrBase + static_cast<size_t>(compIndex) * VertexAttrKindBytes(kind);
    switch (kind) {
    case VertexAttrKind::F32: {
        float v = 0.0f;
        std::memcpy(&v, p, sizeof(v));
        return v;
    }
    case VertexAttrKind::F16: {
        uint16_t h = 0u;
        std::memcpy(&h, p, sizeof(h));
        return HalfBitsToFloat(h);
    }
    case VertexAttrKind::Unorm16: {
        uint16_t u = 0u;
        std::memcpy(&u, p, sizeof(u));
        return static_cast<float>(u) / 65535.0f;
    }
    case VertexAttrKind::Unorm8: {
        uint8_t u = 0u;
        std::memcpy(&u, p, sizeof(u));
        return static_cast<float>(u) / 255.0f;
    }
    case VertexAttrKind::Snorm16: {
        int16_t s = 0;
        std::memcpy(&s, p, sizeof(s));
        return (std::max)(-1.0f, static_cast<float>(s) / 32767.0f);
    }
    case VertexAttrKind::Snorm8: {
        int8_t s = 0;
        std::memcpy(&s, p, sizeof(s));
        return (std::max)(-1.0f, static_cast<float>(s) / 127.0f);
    }
    }
    return 0.0f;
}

void WriteVertexComponent(VertexAttrKind kind, std::byte* attrBase, UINT compIndex, float value) noexcept
{
    std::byte* p = attrBase + static_cast<size_t>(compIndex) * VertexAttrKindBytes(kind);
    switch (kind) {
    case VertexAttrKind::F32: {
        std::memcpy(p, &value, sizeof(value));
        break;
    }
    case VertexAttrKind::F16: {
        const uint16_t h = FloatToHalfBits(value);
        std::memcpy(p, &h, sizeof(h));
        break;
    }
    case VertexAttrKind::Unorm16: {
        const float clamped = (std::clamp)(value, 0.0f, 1.0f);
        const uint16_t u = static_cast<uint16_t>(std::lround(clamped * 65535.0f));
        std::memcpy(p, &u, sizeof(u));
        break;
    }
    case VertexAttrKind::Unorm8: {
        const float clamped = (std::clamp)(value, 0.0f, 1.0f);
        const uint8_t u = static_cast<uint8_t>(std::lround(clamped * 255.0f));
        std::memcpy(p, &u, sizeof(u));
        break;
    }
    case VertexAttrKind::Snorm16: {
        const float clamped = (std::clamp)(value, -1.0f, 1.0f);
        const int16_t s = static_cast<int16_t>(std::lround(clamped * 32767.0f));
        std::memcpy(p, &s, sizeof(s));
        break;
    }
    case VertexAttrKind::Snorm8: {
        const float clamped = (std::clamp)(value, -1.0f, 1.0f);
        const int8_t s = static_cast<int8_t>(std::lround(clamped * 127.0f));
        std::memcpy(p, &s, sizeof(s));
        break;
    }
    }
}

bool AllocateExpandedVertexUpload(
    ScarlettCommandList& list,
    UINT64 byteCount,
    std::byte*& outMapped,
    D3D12_GPU_VIRTUAL_ADDRESS& outGpuVa) noexcept
try
{
    outMapped = nullptr;
    outGpuVa = 0ull;
    constexpr UINT64 kMaxExpandedBytes = 64ull * 1024ull * 1024ull;
    if (byteCount == 0ull || byteCount > kMaxExpandedBytes || !list.desktop) {
        return false;
    }
    auto& pool = list.vertexBufferStaging;
    UINT64 alignedOffset = (pool.uploadCursor + 15ull) & ~15ull;
    if (pool.uploads.empty() || pool.activeMappedChunks.empty() ||
        alignedOffset > pool.uploadCapacity || byteCount > pool.uploadCapacity - alignedOffset ||
        !pool.activeMappedChunks.back().mapped) {
        ComPtr<ID3D12Device> devHold;
        ID3D12Device* dev = ResolveDesktopDevice(list, devHold);
        if (!dev) {
            return false;
        }
        constexpr UINT64 kMinChunkBytes = 256ull * 1024ull;
        constexpr UINT64 kChunkAlign = 64ull * 1024ull;
        const UINT64 allocBytes = (std::max)(
            kMinChunkBytes,
            ((byteCount + kChunkAlign - 1ull) / kChunkAlign) * kChunkAlign);
        const UINT64 maxReuseCap = (std::max)(allocBytes * 4ull, 4ull * 1024ull * 1024ull);
        size_t bestIdx = (std::numeric_limits<size_t>::max)();
        UINT64 bestCap = (std::numeric_limits<UINT64>::max)();
        for (size_t i = 0u; i < pool.recycledChunks.size(); ++i) {
            auto& cand = pool.recycledChunks[i];
            if (!cand.resource || !cand.mapped || cand.ownerDevice != dev ||
                cand.capacity < allocBytes || cand.capacity > maxReuseCap) {
                continue;
            }
            const ULONG refsAfterAdd = cand.resource->AddRef();
            cand.resource->Release();
            if (refsAfterAdd == 2u && cand.capacity < bestCap) {
                bestIdx = i;
                bestCap = cand.capacity;
            }
        }
        if (bestIdx != (std::numeric_limits<size_t>::max)()) {
            pool.uploads.reserve(pool.uploads.size() + 1u);
            pool.activeMappedChunks.reserve(pool.activeMappedChunks.size() + 1u);
            auto reused = std::move(pool.recycledChunks[bestIdx]);
            pool.recycledChunks.erase(pool.recycledChunks.begin() + static_cast<std::ptrdiff_t>(bestIdx));
            const UINT64 reusedCap = reused.capacity;
            pool.uploads.emplace_back(reused.resource);
            pool.activeMappedChunks.emplace_back(std::move(reused));
            pool.uploadCursor = 0ull;
            pool.uploadCapacity = reusedCap;
            alignedOffset = 0ull;
            ++pool.totalChunkReuses;
        } else {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_UPLOAD;
            heap.CreationNodeMask = 1u;
            heap.VisibleNodeMask = 1u;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = allocBytes;
            desc.Height = 1u;
            desc.DepthOrArraySize = 1u;
            desc.MipLevels = 1u;
            desc.Format = DXGI_FORMAT_UNKNOWN;
            desc.SampleDesc = {1u, 0u};
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            ComPtr<ID3D12Resource> chunk;
            if (FAILED(dev->CreateCommittedResource(
                    &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                    IID_PPV_ARGS(chunk.GetAddressOf())))) {
                return false;
            }
            void* mapped = nullptr;
            const D3D12_RANGE emptyRange{0u, 0u};
            if (FAILED(chunk->Map(0u, &emptyRange, &mapped)) || !mapped) {
                return false;
            }
            pool.uploads.reserve(pool.uploads.size() + 1u);
            pool.activeMappedChunks.reserve(pool.activeMappedChunks.size() + 1u);
            pool.uploads.emplace_back(chunk);
            pool.activeMappedChunks.push_back(pipeline_binding::MappedVertexUploadChunk{
                std::move(chunk), dev, static_cast<std::byte*>(mapped), allocBytes});
            pipeline_binding::VertexBufferStagingPool::NotifyStagingAlloc(allocBytes);
            pool.uploadCursor = 0ull;
            pool.uploadCapacity = allocBytes;
            alignedOffset = 0ull;
            ++pool.totalChunkAllocations;
        }
    }
    auto& activeChunk = pool.activeMappedChunks.back();
    const UINT64 baseGpu = activeChunk.resource ? activeChunk.resource->GetGPUVirtualAddress() : 0ull;
    if (!activeChunk.mapped || !baseGpu) {
        return false;
    }
    outMapped = activeChunk.mapped + alignedOffset;
    outGpuVa = baseGpu + alignedOffset;
    pool.uploadCursor = alignedOffset + byteCount;
    return true;
}
catch (...) {
    outMapped = nullptr;
    outGpuVa = 0ull;
    return false;
}

bool FindRectPositionElement(
    const std::vector<cache::TranslatedGraphicsPlan::InputElement>& elements,
    UINT slot,
    UINT stride,
    size_t& outOffset,
    VertexAttrKind& outKind) noexcept
{
    bool found = false;
    int bestRank = 0;
    for (const auto& elem : elements) {
        if (elem.inputSlot != slot ||
            elem.slotClass != D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA ||
            elem.alignedByteOffset >= stride) {
            continue;
        }
        UINT compCount = 0u;
        VertexAttrKind kind{};
        if (!DecodeVertexAttrFormat(elem.format, compCount, kind)) {
            continue;
        }
        const UINT elemBytes = VertexAttrKindBytes(kind);
        const UINT fitComps = (stride - elem.alignedByteOffset) / elemBytes;
        if ((std::min)(compCount, fitComps) < 2u) {
            continue;
        }
        const int rank = (kind == VertexAttrKind::F32) ? 3 : ((kind == VertexAttrKind::F16) ? 2 : 1);
        if (rank > bestRank) {
            bestRank = rank;
            outOffset = static_cast<size_t>(elem.alignedByteOffset);
            outKind = kind;
            found = true;
            if (rank == 3) {
                break;
            }
        }
    }
    return found;
}

UINT DetectRectRightAngleCorner(const float x[3], const float y[3]) noexcept
{
    for (UINT i = 0u; i < 3u; ++i) {
        if (!std::isfinite(x[i]) || !std::isfinite(y[i])) {
            return 1u;
        }
    }
    float maxCoord = 1.0f;
    for (UINT i = 0u; i < 3u; ++i) {
        maxCoord = (std::max)(maxCoord, std::fabs(x[i]));
        maxCoord = (std::max)(maxCoord, std::fabs(y[i]));
    }
    const float eps = 1e-4f * maxCoord;
    for (UINT i = 0u; i < 3u; ++i) {
        const UINT j = (i + 1u) % 3u;
        if (std::fabs(x[i] - x[j]) <= eps && std::fabs(y[i] - y[j]) <= eps) {
            return 1u;
        }
    }
    for (UINT k = 0u; k < 3u; ++k) {
        const UINT a = (k + 1u) % 3u;
        const UINT c = (k + 2u) % 3u;
        const bool xa = std::fabs(x[k] - x[a]) <= eps;
        const bool yc = std::fabs(y[k] - y[c]) <= eps;
        const bool xc = std::fabs(x[k] - x[c]) <= eps;
        const bool ya = std::fabs(y[k] - y[a]) <= eps;
        if ((xa && yc) || (xc && ya)) {
            return k;
        }
    }
    UINT bestCorner = 1u;
    float bestAbsCos = 2.0f;
    for (UINT k = 0u; k < 3u; ++k) {
        const UINT a = (k + 1u) % 3u;
        const UINT c = (k + 2u) % 3u;
        const float dax = x[a] - x[k];
        const float day = y[a] - y[k];
        const float dcx = x[c] - x[k];
        const float dcy = y[c] - y[k];
        const float lenA = std::hypot(dax, day);
        const float lenC = std::hypot(dcx, dcy);
        if (lenA <= 0.0f || lenC <= 0.0f) {
            continue;
        }
        const float absCos = std::fabs(dax * dcx + day * dcy) / (lenA * lenC);
        if (absCos < bestAbsCos) {
            bestAbsCos = absCos;
            bestCorner = k;
        }
    }
    return bestCorner;
}

void ExpandRectListVertices(
    const std::byte* src,
    std::byte* dst,
    UINT rectCount,
    UINT stride,
    UINT slot,
    const std::vector<cache::TranslatedGraphicsPlan::InputElement>& elements,
    const uint8_t* overrideCorners = nullptr) noexcept
{
    const size_t s = static_cast<size_t>(stride);
    const size_t inStride = s * 3u;
    const size_t outStride = s * 6u;
    size_t posOffset = 0u;
    VertexAttrKind posKind = VertexAttrKind::F32;
    const bool hasPosElem = !overrideCorners &&
        FindRectPositionElement(elements, slot, stride, posOffset, posKind);
    for (UINT r = 0u; r < rectCount; ++r) {
        const std::byte* inBase = src + static_cast<size_t>(r) * inStride;
        std::byte* outBase = dst + static_cast<size_t>(r) * outStride;
        const std::byte* verts[3] = {inBase, inBase + s, inBase + s * 2u};
        UINT corner = 1u;
        if (overrideCorners) {
            const UINT ov = static_cast<UINT>(overrideCorners[r]);
            corner = (ov < 3u) ? ov : 1u;
        } else if (hasPosElem) {
            const float x[3] = {
                ReadVertexComponent(posKind, verts[0] + posOffset, 0u),
                ReadVertexComponent(posKind, verts[1] + posOffset, 0u),
                ReadVertexComponent(posKind, verts[2] + posOffset, 0u),
            };
            const float y[3] = {
                ReadVertexComponent(posKind, verts[0] + posOffset, 1u),
                ReadVertexComponent(posKind, verts[1] + posOffset, 1u),
                ReadVertexComponent(posKind, verts[2] + posOffset, 1u),
            };
            corner = DetectRectRightAngleCorner(x, y);
        }
        const UINT a = (corner + 1u) % 3u;
        const UINT c = (corner + 2u) % 3u;
        const std::byte* v0 = verts[0];
        const std::byte* v1 = verts[1];
        const std::byte* v2 = verts[2];
        std::byte* v3 = (corner == 0u)
            ? (outBase + s * 2u)
            : ((corner == 1u) ? (outBase + s * 5u) : (outBase + s * 4u));
        std::memcpy(v3, v0, s);
        for (const auto& elem : elements) {
            if (elem.inputSlot != slot ||
                elem.slotClass != D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA ||
                elem.alignedByteOffset >= stride) {
                continue;
            }
            UINT compCount = 0u;
            VertexAttrKind kind{};
            if (!DecodeVertexAttrFormat(elem.format, compCount, kind)) {
                continue;
            }
            const UINT elemBytes = VertexAttrKindBytes(kind);
            const UINT fitComps = (stride - elem.alignedByteOffset) / elemBytes;
            const UINT n = (std::min)(compCount, fitComps);
            const size_t off = static_cast<size_t>(elem.alignedByteOffset);
            for (UINT ci = 0u; ci < n; ++ci) {
                const float val = ReadVertexComponent(kind, verts[a] + off, ci) +
                                  ReadVertexComponent(kind, verts[c] + off, ci) -
                                  ReadVertexComponent(kind, verts[corner] + off, ci);
                WriteVertexComponent(kind, v3 + off, ci, val);
            }
        }
        if (corner == 0u) {
            std::memcpy(outBase + s * 0u, v0, s);
            std::memcpy(outBase + s * 1u, v1, s);
            std::memcpy(outBase + s * 3u, v0, s);
            std::memcpy(outBase + s * 4u, v3, s);
            std::memcpy(outBase + s * 5u, v2, s);
        } else if (corner == 1u) {
            std::memcpy(outBase + s * 0u, v0, s);
            std::memcpy(outBase + s * 1u, v1, s);
            std::memcpy(outBase + s * 2u, v2, s);
            std::memcpy(outBase + s * 3u, v0, s);
            std::memcpy(outBase + s * 4u, v2, s);
        } else {
            std::memcpy(outBase + s * 0u, v0, s);
            std::memcpy(outBase + s * 1u, v1, s);
            std::memcpy(outBase + s * 2u, v2, s);
            std::memcpy(outBase + s * 3u, v0, s);
            std::memcpy(outBase + s * 5u, v1, s);
        }
    }
}

void ExpandQuadListVertices(
    const std::byte* src,
    std::byte* dst,
    UINT quadCount,
    UINT stride) noexcept
{
    const size_t s = static_cast<size_t>(stride);
    const size_t inStride = s * 4u;
    const size_t outStride = s * 6u;
    for (UINT q = 0u; q < quadCount; ++q) {
        const std::byte* inBase = src + static_cast<size_t>(q) * inStride;
        std::byte* outBase = dst + static_cast<size_t>(q) * outStride;
        std::memcpy(outBase + s * 0u, inBase + s * 0u, s);
        std::memcpy(outBase + s * 1u, inBase + s * 1u, s);
        std::memcpy(outBase + s * 2u, inBase + s * 2u, s);
        std::memcpy(outBase + s * 3u, inBase + s * 0u, s);
        std::memcpy(outBase + s * 4u, inBase + s * 2u, s);
        std::memcpy(outBase + s * 5u, inBase + s * 3u, s);
    }
}

constexpr UINT kCachedQuadIndexCapacity = 16384u;
constexpr UINT64 kCachedRectIndexByteOffset = 0ull;
constexpr UINT64 kCachedQuadIndexByteOffset = 256ull;

ID3D12Resource* AcquireDeviceConsolePolyIndexBuffer(
    const ScarlettCommandList& list, ID3D12Device* dev) noexcept
{
    if (!dev) {
        return nullptr;
    }
    if (g_builtinScratch.polyIbList == &list &&
        g_builtinScratch.polyIbGen == list.recordingGeneration &&
        g_builtinScratch.polyIbDev == dev &&
        g_builtinScratch.polyIbRes != nullptr) {
        return g_builtinScratch.polyIbRes;
    }
    // {9C4B2A71-6D13-4E8B-8A92-3F5C1E27D408}
    static constexpr GUID kConsolePolyIbGuid = {
        0x9c4b2a71u, 0x6d13u, 0x4e8bu,
        {0x8au, 0x92u, 0x3fu, 0x5cu, 0x1eu, 0x27u, 0xd4u, 0x08u}
    };
    static std::mutex mutex;
    const std::lock_guard lock(mutex);
    IUnknown* existingUnk = nullptr;
    UINT dataSize = sizeof(existingUnk);
    if (SUCCEEDED(dev->GetPrivateData(kConsolePolyIbGuid, &dataSize, &existingUnk)) && existingUnk) {
        ComPtr<IUnknown> unkHold;
        unkHold.Attach(existingUnk);
        ComPtr<ID3D12Resource> existingRes;
        if (SUCCEEDED(unkHold.As(&existingRes)) && existingRes) {
            g_builtinScratch.polyIbList = &list;
            g_builtinScratch.polyIbGen = list.recordingGeneration;
            g_builtinScratch.polyIbDev = dev;
            g_builtinScratch.polyIbRes = existingRes.Get();
            return existingRes.Get();
        }
    }
    const UINT64 totalBytes =
        kCachedQuadIndexByteOffset + static_cast<UINT64>(kCachedQuadIndexCapacity) * 6ull * sizeof(uint32_t);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    heap.CreationNodeMask = 1u;
    heap.VisibleNodeMask = 1u;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = totalBytes;
    desc.Height = 1u;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc = {1u, 0u};
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buf;
    if (FAILED(dev->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(buf.GetAddressOf()))) || !buf) {
        return nullptr;
    }
    void* mapped = nullptr;
    const D3D12_RANGE noRead{0u, 0u};
    if (FAILED(buf->Map(0u, &noRead, &mapped)) || !mapped) {
        return nullptr;
    }
    std::memset(mapped, 0, static_cast<size_t>(kCachedQuadIndexByteOffset));
    auto* rectDst = static_cast<uint32_t*>(mapped);
    rectDst[0] = 0u;
    rectDst[1] = 1u;
    rectDst[2] = 2u;
    rectDst[3] = 2u;
    rectDst[4] = 1u;
    rectDst[5] = 3u;
    auto* quadDst = reinterpret_cast<uint32_t*>(
        static_cast<std::byte*>(mapped) + kCachedQuadIndexByteOffset);
    for (UINT q = 0u; q < kCachedQuadIndexCapacity; ++q) {
        const uint32_t base = q * 4u;
        quadDst[q * 6u + 0u] = base + 0u;
        quadDst[q * 6u + 1u] = base + 1u;
        quadDst[q * 6u + 2u] = base + 2u;
        quadDst[q * 6u + 3u] = base + 0u;
        quadDst[q * 6u + 4u] = base + 2u;
        quadDst[q * 6u + 5u] = base + 3u;
    }
    buf->Unmap(0u, nullptr);
    static_cast<void>(buf->SetName(L"Scarlett console polygon static IB"));
    (void)dev->SetPrivateDataInterface(kConsolePolyIbGuid, buf.Get());
    g_builtinScratch.polyIbList = &list;
    g_builtinScratch.polyIbGen = list.recordingGeneration;
    g_builtinScratch.polyIbDev = dev;
    g_builtinScratch.polyIbRes = buf.Get();
    return buf.Get();
}

bool TryBuildSvVertexIdConsolePolyIndexBuffer(
    ScarlettCommandList& list,
    const cache::TranslatedGraphicsPlan& plan,
    D3D_PRIMITIVE_TOPOLOGY titleTopology,
    UINT vertexCount,
    UINT instanceCount,
    UINT startVertex,
    D3D12_INDEX_BUFFER_VIEW& outIbView,
    UINT& outIndexCount,
    INT& outBaseVertex) noexcept
try
{
    outIbView = {};
    outIndexCount = 0u;
    outBaseVertex = 0;
    if (startVertex > static_cast<UINT>((std::numeric_limits<INT>::max)())) {
        return false;
    }
    const UINT topo = static_cast<UINT>(titleTopology);
    const bool isQuad = (topo == kScarlettQuadListTopology32) ||
                        (topo == kScarlettQuadListTopology19 && vertexCount >= 4u && (vertexCount % 4u) == 0u);
    if (isQuad) {
        if (vertexCount < 4u || (vertexCount % 4u) != 0u) {
            return false;
        }
        const UINT quadCount = vertexCount / 4u;
        const UINT64 expandedIdx64 = static_cast<UINT64>(quadCount) * 6ull;
        if (expandedIdx64 == 0ull || expandedIdx64 > 0x00FFFFFFull) {
            return false;
        }
        const UINT64 ibBytes64 = expandedIdx64 * sizeof(uint32_t);
        if (quadCount <= kCachedQuadIndexCapacity) {
            ComPtr<ID3D12Device> devHold;
            ID3D12Device* dev = ResolveDesktopDevice(list, devHold);
            ID3D12Resource* staticIb = AcquireDeviceConsolePolyIndexBuffer(list, dev);
            if (staticIb && RetainResource(list, staticIb)) {
                const D3D12_GPU_VIRTUAL_ADDRESS baseGpu = staticIb->GetGPUVirtualAddress();
                if (baseGpu != 0ull) {
                    outIbView.BufferLocation = baseGpu + kCachedQuadIndexByteOffset;
                    outIbView.SizeInBytes = static_cast<UINT>(ibBytes64);
                    outIbView.Format = DXGI_FORMAT_R32_UINT;
                    outIndexCount = static_cast<UINT>(expandedIdx64);
                    outBaseVertex = static_cast<INT>(startVertex);
                    return true;
                }
            }
        }
        std::byte* mapped = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull;
        if (!AllocateExpandedVertexUpload(list, ibBytes64, mapped, gpuVa)) {
            return false;
        }
        auto* dst = reinterpret_cast<uint32_t*>(mapped);
        for (UINT q = 0u; q < quadCount; ++q) {
            const uint32_t base = q * 4u;
            dst[q * 6u + 0u] = base + 0u;
            dst[q * 6u + 1u] = base + 1u;
            dst[q * 6u + 2u] = base + 2u;
            dst[q * 6u + 3u] = base + 0u;
            dst[q * 6u + 4u] = base + 2u;
            dst[q * 6u + 5u] = base + 3u;
        }
        outIbView.BufferLocation = gpuVa;
        outIbView.SizeInBytes = static_cast<UINT>(ibBytes64);
        outIbView.Format = DXGI_FORMAT_R32_UINT;
        outIndexCount = static_cast<UINT>(expandedIdx64);
        outBaseVertex = static_cast<INT>(startVertex);
        return true;
    }
    // RECTLIST with SV_VertexID (no per-vertex IA elements):
    // For a single 3-vertex rect, {0,1,2, 2,1,3} preserves winding for both bit-op rect
    // generators (emitting the 4th corner at vid=3) and oversized fullscreen triangles
    // (where triangle (2,1,3) lies entirely outside [0,1]^2).
    if (vertexCount == 3u) {
        static std::atomic<UINT64> s_rectSvidSingleLog{0ull};
        if (pc_compat::TraceEnabled() &&
            s_rectSvidSingleLog.fetch_add(1ull, std::memory_order_relaxed) == 0ull) {
            pc_compat::Trace(
                "[pc_compat][rectlist-svid] 3-vert SV_VertexID RECTLIST -> 6-index rect IB "
                "topo=%u verts=%u inst=%u startV=%u pso=%02X%02X%02X%02X",
                topo, vertexCount, instanceCount, startVertex,
                static_cast<UINT>(plan.primarySha256[0]), static_cast<UINT>(plan.primarySha256[1]),
                static_cast<UINT>(plan.primarySha256[2]), static_cast<UINT>(plan.primarySha256[3]));
        }
        ComPtr<ID3D12Device> devHold;
        ID3D12Device* dev = ResolveDesktopDevice(list, devHold);
        ID3D12Resource* staticIb = AcquireDeviceConsolePolyIndexBuffer(list, dev);
        if (staticIb && RetainResource(list, staticIb)) {
            const D3D12_GPU_VIRTUAL_ADDRESS baseGpu = staticIb->GetGPUVirtualAddress();
            if (baseGpu != 0ull) {
                outIbView.BufferLocation = baseGpu + kCachedRectIndexByteOffset;
                outIbView.SizeInBytes = 6u * sizeof(uint32_t);
                outIbView.Format = DXGI_FORMAT_R32_UINT;
                outIndexCount = 6u;
                outBaseVertex = static_cast<INT>(startVertex);
                return true;
            }
        }
        return false;
    }
    if (vertexCount > 3u && (vertexCount % 3u) == 0u) {
        static std::atomic<UINT64> s_rectSvidMultiLog{0ull};
        if (pc_compat::TraceEnabled() &&
            s_rectSvidMultiLog.fetch_add(1ull, std::memory_order_relaxed) == 0ull) {
            pc_compat::Trace(
                "[pc_compat][rectlist-svid] multi-rect SV_VertexID RECTLIST fallback to TRIANGLELIST "
                "topo=%u verts=%u inst=%u startV=%u pso=%02X%02X%02X%02X",
                topo, vertexCount, instanceCount, startVertex,
                static_cast<UINT>(plan.primarySha256[0]), static_cast<UINT>(plan.primarySha256[1]),
                static_cast<UINT>(plan.primarySha256[2]), static_cast<UINT>(plan.primarySha256[3]));
        }
    }
    return false;
}
catch (...) {
    outIbView = {};
    outIndexCount = 0u;
    outBaseVertex = 0;
    return false;
}

bool TryExpandConsolePolygonIndexed(
    ScarlettCommandList& list,
    const cache::TranslatedGraphicsPlan& plan,
    D3D_PRIMITIVE_TOPOLOGY titleTopology,
    UINT indexCount,
    UINT startIndex,
    INT baseVertex,
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT>& ioVbViews,
    UINT ioFirstSlot,
    UINT ioVbCount,
    D3D12_INDEX_BUFFER_VIEW& outIbView,
    TranslatedGraphicsOperation& outOp,
    UINT& outDrawX,
    UINT& outDrawZ,
    INT& outBaseVertex) noexcept
try
{
    outIbView = {};
    outOp = TranslatedGraphicsOperation::DrawIndexed;
    outDrawX = indexCount;
    outDrawZ = startIndex;
    outBaseVertex = baseVertex;
    const UINT topo = static_cast<UINT>(titleTopology);
    const bool isQuad = (topo == kScarlettQuadListTopology32) ||
                        (topo == kScarlettQuadListTopology19 && indexCount >= 4u && (indexCount % 4u) == 0u);
    const UINT vertsPerPrim = isQuad ? 4u : 3u;
    if (indexCount < vertsPerPrim || (indexCount % vertsPerPrim) != 0u) {
        return false;
    }
    const UINT primCount = indexCount / vertsPerPrim;
    const UINT64 expandedCount64 = static_cast<UINT64>(primCount) * 6ull;
    if (expandedCount64 == 0ull || expandedCount64 > 0x00FFFFFFull) {
        return false;
    }
    D3D12_INDEX_BUFFER_VIEW titleIb{};
    if (list.vertexBufferStaging.hasPendingIb) {
        titleIb = list.vertexBufferStaging.pendingTitleIbView;
    } else if (list.lastStagedIbVa != 0ull && list.lastStagedIbBytes != 0u) {
        titleIb.BufferLocation = list.lastStagedIbVa;
        titleIb.SizeInBytes = list.lastStagedIbBytes;
        titleIb.Format = list.lastNativeIbView.Format;
    }
    const UINT indexBytes = (titleIb.Format == DXGI_FORMAT_R16_UINT) ? 2u
        : ((titleIb.Format == DXGI_FORMAT_R32_UINT) ? 4u : 0u);
    if (!titleIb.BufferLocation || indexBytes == 0u) {
        return false;
    }
    const UINT64 ibSrcOffset = static_cast<UINT64>(startIndex) * indexBytes;
    const UINT64 ibSrcBytes = static_cast<UINT64>(indexCount) * indexBytes;
    constexpr UINT64 kMaxIndexedExpandBytes = 16ull * 1024ull * 1024ull;
    if (ibSrcOffset > titleIb.SizeInBytes ||
        ibSrcBytes > titleIb.SizeInBytes - ibSrcOffset ||
        titleIb.BufferLocation > UINT64_MAX - ibSrcOffset ||
        ibSrcBytes == 0ull ||
        ibSrcBytes > kMaxIndexedExpandBytes) {
        return false;
    }
    g_builtinScratch.expandIndices.resize(static_cast<size_t>(ibSrcBytes));
    if (!FastSehCopyCurrentProcessMemory(
            g_builtinScratch.expandIndices.data(),
            reinterpret_cast<const void*>(static_cast<UINT_PTR>(titleIb.BufferLocation + ibSrcOffset)),
            static_cast<SIZE_T>(ibSrcBytes))) {
        return false;
    }
    auto readRawIndex = [&](UINT idx) noexcept -> uint32_t {
        const std::byte* p = g_builtinScratch.expandIndices.data() + static_cast<size_t>(idx) * indexBytes;
        if (indexBytes == 2u) {
            uint16_t v = 0u;
            std::memcpy(&v, p, sizeof(v));
            return static_cast<uint32_t>(v);
        }
        uint32_t v = 0u;
        std::memcpy(&v, p, sizeof(v));
        return v;
    };
    if (isQuad) {
        const UINT64 dstIbBytes = expandedCount64 * indexBytes;
        std::byte* mapped = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull;
        if (!AllocateExpandedVertexUpload(list, dstIbBytes, mapped, gpuVa)) {
            return false;
        }
        if (indexBytes == 2u) {
            const auto* src16 = reinterpret_cast<const uint16_t*>(g_builtinScratch.expandIndices.data());
            auto* dst16 = reinterpret_cast<uint16_t*>(mapped);
            for (UINT q = 0u; q < primCount; ++q) {
                const uint16_t i0 = src16[q * 4u + 0u];
                const uint16_t i1 = src16[q * 4u + 1u];
                const uint16_t i2 = src16[q * 4u + 2u];
                const uint16_t i3 = src16[q * 4u + 3u];
                dst16[q * 6u + 0u] = i0;
                dst16[q * 6u + 1u] = i1;
                dst16[q * 6u + 2u] = i2;
                dst16[q * 6u + 3u] = i0;
                dst16[q * 6u + 4u] = i2;
                dst16[q * 6u + 5u] = i3;
            }
        } else {
            const auto* src32 = reinterpret_cast<const uint32_t*>(g_builtinScratch.expandIndices.data());
            auto* dst32 = reinterpret_cast<uint32_t*>(mapped);
            for (UINT q = 0u; q < primCount; ++q) {
                const uint32_t i0 = src32[q * 4u + 0u];
                const uint32_t i1 = src32[q * 4u + 1u];
                const uint32_t i2 = src32[q * 4u + 2u];
                const uint32_t i3 = src32[q * 4u + 3u];
                dst32[q * 6u + 0u] = i0;
                dst32[q * 6u + 1u] = i1;
                dst32[q * 6u + 2u] = i2;
                dst32[q * 6u + 3u] = i0;
                dst32[q * 6u + 4u] = i2;
                dst32[q * 6u + 5u] = i3;
            }
        }
        outIbView.BufferLocation = gpuVa;
        outIbView.SizeInBytes = static_cast<UINT>(dstIbBytes);
        outIbView.Format = titleIb.Format;
        outOp = TranslatedGraphicsOperation::DrawIndexed;
        outDrawX = static_cast<UINT>(expandedCount64);
        outDrawZ = 0u;
        outBaseVertex = baseVertex;
        return true;
    }
    if (ioVbCount == 0u || !HasPerVertexInputElements(plan)) {
        if (indexCount == 3u) {
            const uint32_t i0 = readRawIndex(0u);
            const uint32_t i1 = readRawIndex(1u);
            const uint32_t i2 = readRawIndex(2u);
            if (i1 == i0 + 1u && i2 == i0 + 2u && i0 <= UINT32_MAX - 3u) {
                std::byte* mapped = nullptr;
                D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull;
                if (!AllocateExpandedVertexUpload(list, 6ull * sizeof(uint32_t), mapped, gpuVa)) {
                    return false;
                }
                auto* dst32 = reinterpret_cast<uint32_t*>(mapped);
                dst32[0] = i0;
                dst32[1] = i1;
                dst32[2] = i2;
                dst32[3] = i2;
                dst32[4] = i1;
                dst32[5] = i0 + 3u;
                outIbView.BufferLocation = gpuVa;
                outIbView.SizeInBytes = 6u * sizeof(uint32_t);
                outIbView.Format = DXGI_FORMAT_R32_UINT;
                outOp = TranslatedGraphicsOperation::DrawIndexed;
                outDrawX = 6u;
                outDrawZ = 0u;
                outBaseVertex = baseVertex;
                return true;
            }
        }
        return false;
    }
    // Indexed RECTLIST with per-vertex VBs: gather indexed vertices and expand 3 -> 6.
    UINT64 minVIdx = UINT64_MAX;
    UINT64 maxVIdx = 0ull;
    for (UINT i = 0u; i < indexCount; ++i) {
        const INT64 signedIdx = static_cast<INT64>(readRawIndex(i)) + static_cast<INT64>(baseVertex);
        if (signedIdx < 0) {
            return false;
        }
        const UINT64 uIdx = static_cast<UINT64>(signedIdx);
        if (uIdx < minVIdx) minVIdx = uIdx;
        if (uIdx > maxVIdx) maxVIdx = uIdx;
    }
    if (minVIdx > maxVIdx) {
        return false;
    }
    const UINT64 spanVerts = (maxVIdx - minVIdx) + 1ull;
    constexpr UINT64 kMaxExpandedBytes = 64ull * 1024ull * 1024ull;
    const uint32_t mask = list.vertexBufferStaging.pendingVbValidMask;
    const UINT slotEnd = (std::min)(
        ioFirstSlot + ioVbCount, static_cast<UINT>(D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT));
    auto resolveTitleVb = [&](UINT slot, D3D12_VERTEX_BUFFER_VIEW& outView) noexcept -> bool {
        if (mask != 0u) {
            if ((mask & (1u << slot)) == 0u) {
                return false;
            }
            outView = list.vertexBufferStaging.pendingTitleVbViews[slot];
            return true;
        }
        if (slot == 0u && list.lastStagedVbVa != 0ull && list.lastStagedVbBytes != 0u) {
            outView = {list.lastStagedVbVa, list.lastStagedVbBytes, list.lastStagedVbStride};
            return true;
        }
        return false;
    };
    auto gatherSlotVertices = [&](const D3D12_VERTEX_BUFFER_VIEW& tv, std::vector<std::byte>& outGathered) -> bool {
        const UINT stride = tv.StrideInBytes;
        if (!tv.BufferLocation || stride == 0u || spanVerts > kMaxExpandedBytes / stride) {
            return false;
        }
        const UINT64 srcOffset = minVIdx * stride;
        const UINT64 spanBytes = spanVerts * stride;
        const UINT64 gatheredBytes = static_cast<UINT64>(indexCount) * stride;
        if (srcOffset > tv.SizeInBytes || spanBytes > tv.SizeInBytes - srcOffset ||
            tv.BufferLocation > UINT64_MAX - srcOffset ||
            spanBytes > kMaxExpandedBytes || gatheredBytes > kMaxExpandedBytes) {
            return false;
        }
        g_builtinScratch.gatherSrc.resize(static_cast<size_t>(spanBytes));
        if (!FastSehCopyCurrentProcessMemory(
                g_builtinScratch.gatherSrc.data(),
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(tv.BufferLocation + srcOffset)),
                static_cast<SIZE_T>(spanBytes))) {
            return false;
        }
        outGathered.resize(static_cast<size_t>(gatheredBytes));
        const size_t s = static_cast<size_t>(stride);
        const std::byte* spanBase = g_builtinScratch.gatherSrc.data();
        std::byte* dstBase = outGathered.data();
        for (UINT i = 0u; i < indexCount; ++i) {
            const UINT64 uIdx = static_cast<UINT64>(
                static_cast<INT64>(readRawIndex(i)) + static_cast<INT64>(baseVertex));
            const size_t rel = static_cast<size_t>(uIdx - minVIdx);
            std::memcpy(dstBase + static_cast<size_t>(i) * s, spanBase + rel * s, s);
        }
        return true;
    };
    const uint8_t* sharedRectCorners = nullptr;
    {
        UINT perVertexSlotCount = 0u;
        UINT posSlot = UINT_MAX;
        size_t posOffset = 0u;
        VertexAttrKind posKind = VertexAttrKind::F32;
        D3D12_VERTEX_BUFFER_VIEW posTitleView{};
        for (UINT slot = ioFirstSlot; slot < slotEnd; ++slot) {
            if (!ioVbViews[slot].BufferLocation || !ioVbViews[slot].SizeInBytes ||
                !SlotHasPerVertexElements(plan, slot)) {
                continue;
            }
            D3D12_VERTEX_BUFFER_VIEW tv{};
            if (!resolveTitleVb(slot, tv)) {
                continue;
            }
            ++perVertexSlotCount;
            if (posSlot == UINT_MAX && tv.StrideInBytes > 0u &&
                FindRectPositionElement(plan.inputElements, slot, tv.StrideInBytes, posOffset, posKind)) {
                posSlot = slot;
                posTitleView = tv;
            }
        }
        if (perVertexSlotCount > 1u && posSlot != UINT_MAX &&
            gatherSlotVertices(posTitleView, g_builtinScratch.expandSrc)) {
            g_builtinScratch.rectCorners.resize(primCount);
            const size_t ps = static_cast<size_t>(posTitleView.StrideInBytes);
            const std::byte* base = g_builtinScratch.expandSrc.data();
            for (UINT r = 0u; r < primCount; ++r) {
                const std::byte* rb = base + static_cast<size_t>(r) * ps * 3u;
                const float x[3] = {
                    ReadVertexComponent(posKind, rb + posOffset, 0u),
                    ReadVertexComponent(posKind, rb + ps + posOffset, 0u),
                    ReadVertexComponent(posKind, rb + ps * 2u + posOffset, 0u),
                };
                const float y[3] = {
                    ReadVertexComponent(posKind, rb + posOffset, 1u),
                    ReadVertexComponent(posKind, rb + ps + posOffset, 1u),
                    ReadVertexComponent(posKind, rb + ps * 2u + posOffset, 1u),
                };
                g_builtinScratch.rectCorners[r] = static_cast<uint8_t>(DetectRectRightAngleCorner(x, y));
            }
            sharedRectCorners = g_builtinScratch.rectCorners.data();
        }
    }
    bool expandedAny = false;
    for (UINT slot = ioFirstSlot; slot < slotEnd; ++slot) {
        if (!ioVbViews[slot].BufferLocation || !ioVbViews[slot].SizeInBytes ||
            !SlotHasPerVertexElements(plan, slot)) {
            continue;
        }
        D3D12_VERTEX_BUFFER_VIEW titleView{};
        if (!resolveTitleVb(slot, titleView)) {
            return false;
        }
        const UINT stride = titleView.StrideInBytes;
        if (stride == 0u) {
            return false;
        }
        const UINT64 dstBytes = expandedCount64 * stride;
        if (dstBytes == 0ull || dstBytes > kMaxExpandedBytes) {
            return false;
        }
        if (!gatherSlotVertices(titleView, g_builtinScratch.expandSrc)) {
            return false;
        }
        std::byte* mapped = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull;
        if (!AllocateExpandedVertexUpload(list, dstBytes, mapped, gpuVa)) {
            return false;
        }
        ExpandRectListVertices(
            g_builtinScratch.expandSrc.data(), mapped, primCount, stride, slot, plan.inputElements,
            sharedRectCorners);
        ioVbViews[slot].BufferLocation = gpuVa;
        ioVbViews[slot].SizeInBytes = static_cast<UINT>(dstBytes);
        ioVbViews[slot].StrideInBytes = stride;
        expandedAny = true;
    }
    if (!expandedAny) {
        return false;
    }
    outOp = TranslatedGraphicsOperation::DrawInstanced;
    outDrawX = static_cast<UINT>(expandedCount64);
    outDrawZ = 0u;
    outBaseVertex = 0;
    return true;
}
catch (...) {
    outIbView = {};
    return false;
}

bool TryExpandConsolePolygonVertexBuffers(
    ScarlettCommandList& list,
    const cache::TranslatedGraphicsPlan& plan,
    D3D_PRIMITIVE_TOPOLOGY titleTopology,
    UINT vertexCount,
    UINT startVertex,
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT>& ioVbViews,
    UINT& ioFirstSlot,
    UINT& ioVbCount,
    UINT& outExpandedVertexCount,
    UINT& outExpandedStartVertex) noexcept
try
{
    outExpandedVertexCount = vertexCount;
    outExpandedStartVertex = startVertex;
    if (ioVbCount == 0u || !HasPerVertexInputElements(plan)) {
        // SV_VertexID fullscreen triangle/rect draw without per-vertex VB input.
        return true;
    }
    const UINT topo = static_cast<UINT>(titleTopology);
    const bool isQuad = (topo == kScarlettQuadListTopology32) ||
                        (topo == kScarlettQuadListTopology19 && vertexCount >= 4u && (vertexCount % 4u) == 0u);
    const UINT vertsPerPrim = isQuad ? 4u : 3u;
    if (vertexCount < vertsPerPrim || (vertexCount % vertsPerPrim) != 0u) {
        return false;
    }
    const UINT primCount = vertexCount / vertsPerPrim;
    const UINT64 expandedVerts64 = static_cast<UINT64>(primCount) * 6ull;
    if (expandedVerts64 == 0ull || expandedVerts64 > 0x00FFFFFFull) {
        return false;
    }
    const uint32_t mask = list.vertexBufferStaging.pendingVbValidMask;
    bool expandedAny = false;
    const UINT slotEnd = (std::min)(
        ioFirstSlot + ioVbCount, static_cast<UINT>(D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT));
    const uint8_t* sharedRectCorners = nullptr;
    if (!isQuad) {
        UINT perVertexSlotCount = 0u;
        UINT posSlot = UINT_MAX;
        size_t posOffset = 0u;
        VertexAttrKind posKind = VertexAttrKind::F32;
        D3D12_VERTEX_BUFFER_VIEW posTitleView{};
        for (UINT slot = ioFirstSlot; slot < slotEnd; ++slot) {
            if (!ioVbViews[slot].BufferLocation || !ioVbViews[slot].SizeInBytes ||
                !SlotHasPerVertexElements(plan, slot)) {
                continue;
            }
            D3D12_VERTEX_BUFFER_VIEW tv{};
            if (mask != 0u) {
                if ((mask & (1u << slot)) == 0u) {
                    continue;
                }
                tv = list.vertexBufferStaging.pendingTitleVbViews[slot];
            } else if (slot == 0u && list.lastStagedVbVa != 0ull && list.lastStagedVbBytes != 0u) {
                tv = {list.lastStagedVbVa, list.lastStagedVbBytes, list.lastStagedVbStride};
            } else {
                continue;
            }
            ++perVertexSlotCount;
            if (posSlot == UINT_MAX && tv.StrideInBytes > 0u &&
                FindRectPositionElement(plan.inputElements, slot, tv.StrideInBytes, posOffset, posKind)) {
                posSlot = slot;
                posTitleView = tv;
            }
        }
        if (perVertexSlotCount > 1u && posSlot != UINT_MAX && posTitleView.BufferLocation != 0ull) {
            const UINT posStride = posTitleView.StrideInBytes;
            const UINT64 posSrcOffset = static_cast<UINT64>(startVertex) * posStride;
            const UINT64 posSrcBytes = static_cast<UINT64>(vertexCount) * posStride;
            constexpr UINT64 kMaxExpandedBytes = 64ull * 1024ull * 1024ull;
            if (posSrcOffset <= posTitleView.SizeInBytes &&
                posTitleView.BufferLocation <= UINT64_MAX - posSrcOffset &&
                posSrcBytes <= posTitleView.SizeInBytes - posSrcOffset &&
                posSrcBytes <= kMaxExpandedBytes) {
                g_builtinScratch.expandSrc.resize(static_cast<size_t>(posSrcBytes));
                if (FastSehCopyCurrentProcessMemory(
                        g_builtinScratch.expandSrc.data(),
                        reinterpret_cast<const void*>(static_cast<UINT_PTR>(posTitleView.BufferLocation + posSrcOffset)),
                        static_cast<SIZE_T>(posSrcBytes))) {
                    g_builtinScratch.rectCorners.resize(primCount);
                    const size_t ps = static_cast<size_t>(posStride);
                    const std::byte* base = g_builtinScratch.expandSrc.data();
                    for (UINT r = 0u; r < primCount; ++r) {
                        const std::byte* rb = base + static_cast<size_t>(r) * ps * 3u;
                        const float x[3] = {
                            ReadVertexComponent(posKind, rb + posOffset, 0u),
                            ReadVertexComponent(posKind, rb + ps + posOffset, 0u),
                            ReadVertexComponent(posKind, rb + ps * 2u + posOffset, 0u),
                        };
                        const float y[3] = {
                            ReadVertexComponent(posKind, rb + posOffset, 1u),
                            ReadVertexComponent(posKind, rb + ps + posOffset, 1u),
                            ReadVertexComponent(posKind, rb + ps * 2u + posOffset, 1u),
                        };
                        g_builtinScratch.rectCorners[r] = static_cast<uint8_t>(DetectRectRightAngleCorner(x, y));
                    }
                    sharedRectCorners = g_builtinScratch.rectCorners.data();
                }
            }
        }
    }
    for (UINT slot = ioFirstSlot; slot < slotEnd; ++slot) {
        if (!ioVbViews[slot].BufferLocation || !ioVbViews[slot].SizeInBytes) {
            continue;
        }
        if (!SlotHasPerVertexElements(plan, slot)) {
            continue;
        }
        D3D12_VERTEX_BUFFER_VIEW titleView{};
        if (mask != 0u) {
            if ((mask & (1u << slot)) == 0u) {
                continue;
            }
            titleView = list.vertexBufferStaging.pendingTitleVbViews[slot];
        } else if (slot == 0u && list.lastStagedVbVa != 0ull && list.lastStagedVbBytes != 0u) {
            titleView.BufferLocation = list.lastStagedVbVa;
            titleView.SizeInBytes = list.lastStagedVbBytes;
            titleView.StrideInBytes = list.lastStagedVbStride;
        } else {
            return false;
        }
        const UINT stride = titleView.StrideInBytes;
        if (!titleView.BufferLocation || stride == 0u) {
            return false;
        }
        const UINT64 srcOffset = static_cast<UINT64>(startVertex) * stride;
        const UINT64 srcBytes = static_cast<UINT64>(vertexCount) * stride;
        const UINT64 dstBytes = expandedVerts64 * stride;
        constexpr UINT64 kMaxExpandedBytes = 64ull * 1024ull * 1024ull;
        if (srcOffset > titleView.SizeInBytes || srcBytes > titleView.SizeInBytes - srcOffset ||
            dstBytes == 0ull || dstBytes > kMaxExpandedBytes) {
            return false;
        }
        g_builtinScratch.expandSrc.resize(static_cast<size_t>(srcBytes));
        const UINT64 srcAddr = titleView.BufferLocation + srcOffset;
        if (!FastSehCopyCurrentProcessMemory(
                g_builtinScratch.expandSrc.data(),
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(srcAddr)),
                static_cast<SIZE_T>(srcBytes))) {
            return false;
        }
        std::byte* mapped = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull;
        if (!AllocateExpandedVertexUpload(list, dstBytes, mapped, gpuVa)) {
            return false;
        }
        if (isQuad) {
            ExpandQuadListVertices(g_builtinScratch.expandSrc.data(), mapped, primCount, stride);
        } else {
            ExpandRectListVertices(
                g_builtinScratch.expandSrc.data(), mapped, primCount, stride, slot, plan.inputElements,
                sharedRectCorners);
        }
        ioVbViews[slot].BufferLocation = gpuVa;
        ioVbViews[slot].SizeInBytes = static_cast<UINT>(dstBytes);
        ioVbViews[slot].StrideInBytes = stride;
        expandedAny = true;
    }
    if (expandedAny) {
        outExpandedVertexCount = static_cast<UINT>(expandedVerts64);
        outExpandedStartVertex = 0u;
    }
    return true;
}
catch (...) {
    return false;
}

void RecordTranslatedFrameDrawCounters(const ScarlettCommandList& list, bool isMesh) noexcept
{
    if (!list.activePassShared) {
        return;
    }
    list.activePassShared->translatedDrawsThisFrame.fetch_add(1ull, std::memory_order_relaxed);
    if (isMesh) {
        list.activePassShared->translatedMeshDrawsThisFrame.fetch_add(1ull, std::memory_order_relaxed);
        list.activePassShared->translated3dDrawsThisFrame.fetch_add(1ull, std::memory_order_relaxed);
    } else if (list.clearAttachments.depth.resource != nullptr &&
               (list.clearAttachments.count >= 2u || list.clearAttachments.count == 0u)) {
        list.activePassShared->translated3dDrawsThisFrame.fetch_add(1ull, std::memory_order_relaxed);
    }
}

std::shared_ptr<pc_compat::ScarlettIndirectClampPass> AcquireDeviceIndirectClampPass(
    ID3D12Device* device) noexcept
try
{
    if (!device) {
        return {};
    }
    static std::mutex mutex;
    static ID3D12Device* cachedDevice = nullptr;
    static std::weak_ptr<pc_compat::ScarlettIndirectClampPass> cachedPass;
    const std::lock_guard lock(mutex);
    if (cachedDevice == device) {
        if (auto existing = cachedPass.lock()) {
            return existing;
        }
    }
    auto created = std::make_shared<pc_compat::ScarlettIndirectClampPass>(device);
    cachedDevice = device;
    cachedPass = created;
    return created;
}
catch (...) {
    return {};
}

__declspec(noinline) ID3D12Resource* TryUnwrapComResourceRawSeh(
    void* rawPtr, UINT64* outFallbackTitleVa = nullptr) noexcept
{
    if (outFallbackTitleVa) {
        *outFallbackTitleVa = 0ull;
    }
    if (!rawPtr || reinterpret_cast<UINT_PTR>(rawPtr) < 0x10000ull) {
        return nullptr;
    }
    __try {
        auto* unk = static_cast<IUnknown*>(rawPtr);
        void* srView = nullptr;
        if (SUCCEEDED(unk->QueryInterface(__uuidof(pc_compat::ScarlettResource), &srView)) && srView) {
            auto* sr = static_cast<pc_compat::ScarlettResource*>(srView);
            ID3D12Resource* nat = sr->NativeResourceIfMaterialized();
            if (!nat) {
                nat = sr->EnsureNative();
            }
            if (nat) {
                nat->AddRef();
            } else if (outFallbackTitleVa) {
                *outFallbackTitleVa = sr->GetGPUVirtualAddress();
            }
            sr->Release();
            return nat;
        }
        ID3D12Resource* direct = nullptr;
        if (SUCCEEDED(unk->QueryInterface(
                __uuidof(ID3D12Resource), reinterpret_cast<void**>(&direct))) && direct) {
            return direct;
        }
        return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

__declspec(noinline) ID3D12CommandSignature* TryUnwrapCommandSignatureRawSeh(void* rawPtr) noexcept
{
    if (!rawPtr || reinterpret_cast<UINT_PTR>(rawPtr) < 0x10000ull) {
        return nullptr;
    }
    __try {
        ID3D12CommandSignature* sig = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(rawPtr)->QueryInterface(
                __uuidof(ID3D12CommandSignature), reinterpret_cast<void**>(&sig))) && sig) {
            return sig;
        }
        return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

struct ResolvedIndirectBuffer {
    ComPtr<ID3D12Resource> resource;
    UINT64 titleBaseVa = 0ull;
    UINT64 byteOffset = 0ull;
    UINT64 remainingBytes = 0ull;
    UINT64 widthBytes = 0ull;
    UINT64 gpuVa = 0ull;
    bool isUploadHeap = false;
    bool allowUav = false;
    bool didUmaSync = false;
};

bool ResolveIndirectBufferResource(
    ScarlettCommandList& list,
    void* rawBuffer,
    UINT64 rawOffset,
    UINT64 minRequiredBytes,
    ResolvedIndirectBuffer& out) noexcept
try
{
    out = {};
    if (!rawBuffer || minRequiredBytes == 0ull) {
        return false;
    }
    UINT64 proxyFallbackTitleVa = 0ull;
    UINT64 resolvedTitleVa = 0ull;
    UINT64 resolvedTitleBaseVa = 0ull;
    ComPtr<ID3D12Resource> native;
    native.Attach(TryUnwrapComResourceRawSeh(rawBuffer, &proxyFallbackTitleVa));
    UINT64 effectiveOffset = rawOffset;
    if (!native) {
        const UINT64 baseVa = (proxyFallbackTitleVa >= 0x10000ull)
            ? proxyFallbackTitleVa
            : static_cast<UINT64>(reinterpret_cast<UINT_PTR>(rawBuffer));
        if (baseVa < 0x10000ull || rawOffset > UINT64_MAX - baseVa) {
            return false;
        }
        const UINT64 titleVa = baseVa + rawOffset;
        if (list.resourceRegistry) {
            pc_compat::ScarlettResourceAddressRegistry::ResolveOptions opts{};
            opts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            opts.includeProxy = true;
            opts.includeNative = true;
            pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry entry{};
            if (list.resourceRegistry->ResolveAny(titleVa, entry, opts)) {
                if (!entry.native && entry.proxy &&
                    entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                    if (ID3D12Resource* materialized = pc_compat::ScarlettResource::Unwrap(entry.proxy.Get())) {
                        entry.native = materialized;
                        entry.desc = materialized->GetDesc();
                    }
                }
            }
            if (entry.native && entry.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                native = entry.native;
                effectiveOffset = entry.offset;
                resolvedTitleVa = titleVa;
                if (entry.baseAddress != 0ull) {
                    resolvedTitleBaseVa = entry.baseAddress;
                } else if (effectiveOffset <= titleVa) {
                    resolvedTitleBaseVa = titleVa - effectiveOffset;
                }
            }
        }
        if (!native && list.computeRegistry) {
            ComPtr<ID3D12Device> devHold;
            if (ID3D12Device* dev = ResolveDesktopDevice(list, devHold)) {
                scarlett_compute::ResolvedRootGpuVa resolved{};
                if (list.computeRegistry->UmaRootBuffers().Resolve(
                        dev, titleVa, D3D12_ROOT_PARAMETER_TYPE_SRV, resolved) &&
                    resolved.resource) {
                    const UINT64 baseGpu = resolved.resource->GetGPUVirtualAddress();
                    if (baseGpu && resolved.gpuVirtualAddress >= baseGpu) {
                        native = resolved.resource;
                        effectiveOffset = resolved.gpuVirtualAddress - baseGpu;
                    }
                }
            }
        }
    }
    if (!native) {
        return false;
    }
    const D3D12_RESOURCE_DESC desc = native->GetDesc();
    const D3D12_GPU_VIRTUAL_ADDRESS baseGpuVa = native->GetGPUVirtualAddress();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 ||
        !baseGpuVa ||
        effectiveOffset > UINT64_MAX - baseGpuVa ||
        ((baseGpuVa + effectiveOffset) & 3ull) != 0ull ||
        (effectiveOffset & 3ull) != 0ull ||
        effectiveOffset > desc.Width ||
        minRequiredBytes > desc.Width - effectiveOffset) {
        return false;
    }
    D3D12_HEAP_PROPERTIES heapProps{};
    bool isUpload = false;
    if (SUCCEEDED(native->GetHeapProperties(&heapProps, nullptr))) {
        if (heapProps.Type == D3D12_HEAP_TYPE_READBACK) {
            return false;
        }
        isUpload = heapProps.Type == D3D12_HEAP_TYPE_UPLOAD ||
            heapProps.Type == D3D12_HEAP_TYPE_GPU_UPLOAD;
    }
    bool didUmaSync = false;
    if (list.resourceRegistry) {
        const UINT64 refreshSpan = (std::max)(minRequiredBytes, 65536ull);
        if (resolvedTitleVa != 0ull) {
            ComPtr<ID3D12Device> devHold;
            const auto refreshRes = RefreshRegisteredUmaBufferAtVa(
                MakeTranslatedBufRefreshCtx(list, devHold, nullptr),
                native.Get(), resolvedTitleVa, refreshSpan);
            didUmaSync = refreshRes.DidSync();
        } else {
            pc_compat::ScarlettResourceAddressRegistry::ResolveOptions regOpts{};
            regOpts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            regOpts.includeProxy = false;
            regOpts.includeNative = false;
            pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry regEntry{};
            if (list.resourceRegistry->ResolveByNative(native.Get(), regEntry, regOpts) &&
                regEntry.baseAddress != 0ull && effectiveOffset <= regEntry.backingBytes &&
                regEntry.baseAddress <= UINT64_MAX - effectiveOffset) {
                resolvedTitleBaseVa = regEntry.baseAddress;
                ComPtr<ID3D12Device> devHold;
                const auto refreshRes = RefreshRegisteredUmaBufferAtVa(
                    MakeTranslatedBufRefreshCtx(list, devHold, nullptr),
                    native.Get(), regEntry.baseAddress + effectiveOffset, refreshSpan);
                didUmaSync = refreshRes.DidSync();
            }
        }
    }
    out.resource = std::move(native);
    out.titleBaseVa = resolvedTitleBaseVa;
    out.byteOffset = effectiveOffset;
    out.remainingBytes = desc.Width - effectiveOffset;
    out.widthBytes = desc.Width;
    out.gpuVa = baseGpuVa;
    out.isUploadHeap = isUpload;
    out.allowUav = !isUpload && ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0);
    out.didUmaSync = didUmaSync;
    return true;
}
catch (...) {
    out = {};
    return false;
}

UINT AlignUp64K(UINT bytes) noexcept
{
    constexpr UINT kAlign = 64u * 1024u;
    if (bytes > UINT_MAX - (kAlign - 1u)) {
        return kMaxIndirectClampScratchBytes;
    }
    return (bytes + (kAlign - 1u)) & ~(kAlign - 1u);
}

bool RetainIndirectClampScratch(
    ScarlettCommandList& list,
    const pc_compat::ScarlettIndirectClampPass& pass,
    pc_compat::ScarlettIndirectClampPass::ListScratch& scratch) noexcept
{
    if (list.recordingGeneration != 0ull &&
        scratch.RetainedGeneration() == list.recordingGeneration) {
        return true;
    }
    ID3D12Resource* const dummyRes = pass.DummyResource();
    if (!RetainResource(list, scratch.Arguments()) ||
        !RetainResource(list, scratch.Budget()) ||
        (dummyRes && !RetainResource(list, dummyRes))) {
        return false;
    }
    scratch.SetRetainedGeneration(list.recordingGeneration);
    return true;
}

bool RetainIndirectClampJobTable(
    ScarlettCommandList& list,
    pc_compat::ScarlettIndirectClampPass::ListScratch& scratch,
    ID3D12Resource* jobTableRes) noexcept
{
    if (!jobTableRes) {
        return false;
    }
    if (list.recordingGeneration != 0ull &&
        scratch.RetainedGeneration() == list.recordingGeneration &&
        scratch.RetainedBatchJobTable() == jobTableRes) {
        return true;
    }
    if (!RetainResource(list, jobTableRes)) {
        return false;
    }
    scratch.SetRetainedBatchJobTable(jobTableRes);
    return true;
}

bool IsComputePsoProvablyZeroUav(
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry* pso) noexcept
{
    if (!pso || pso->pendingTranslation || !pso->pipeline || !pso->translatedPlan) {
        return false;
    }
    const auto& plan = *pso->translatedPlan;
    if (plan.memory.Required()) {
        return false;
    }
    constexpr uint32_t kOpaqueWriteFeatures =
        pc_compat::translated_shader_cache::kFeatSlotMemory |
        pc_compat::translated_shader_cache::kFeatRootIndexedViews |
        pc_compat::translated_shader_cache::kFeatSlotStrides;
    if ((plan.featureMask & kOpaqueWriteFeatures) != 0u) {
        return false;
    }
    if (pc_compat::scarlett_compute::ComputePipelineRegistry::TranslatedPlanMayWriteUav(plan)) {
        return false;
    }
    if (!pso->psv0.parsed || pso->psv0.uavCount > 0u) {
        return false;
    }
    return true;
}

bool EnsureIndirectClampScratchAndReserve(
    ScarlettCommandList& list,
    UINT requiredBytes,
    UINT64& outClampedOffset) noexcept
try
{
    outClampedOffset = 0ull;
    if (!list.desktop || requiredBytes == 0u || requiredBytes > kMaxIndirectClampScratchBytes) {
        return false;
    }
    const UINT alignedReq = (requiredBytes + 3u) & ~3u;
    if (alignedReq == 0u || alignedReq > kMaxIndirectClampScratchBytes) {
        return false;
    }
    if (!list.indirectClampPass) {
        ComPtr<ID3D12Device> devHold;
        ID3D12Device* dev = ResolveDesktopDevice(list, devHold);
        if (!dev) {
            return false;
        }
        list.indirectClampPass = AcquireDeviceIndirectClampPass(dev);
        if (!list.indirectClampPass) {
            return false;
        }
    }

    bool needFresh = !list.indirectClampScratch || !list.indirectClampScratch->IsValid();
    if (!needFresh && list.indirectClampScratch->RecordingGeneration() != list.recordingGeneration) {
        if (list.indirectClampScratch->NeedsFinalizeToCommon()) {
            // Previous list closed without finalize; drop and acquire fresh scratch.
            needFresh = true;
        } else if (list.indirectClampScratch->HasInFlightExternalReferences() ||
                   list.indirectClampScratch->CapacityBytes() < alignedReq) {
            // Previous submission is still in flight or too small; hand back to inFlight/ready pool.
            list.indirectClampPass->RecycleListScratch(std::move(*list.indirectClampScratch));
            needFresh = true;
        }
    }
    if (needFresh) {
        const UINT allocCap = (std::min)(
            kMaxIndirectClampScratchBytes,
            AlignUp64K((std::max)(alignedReq, kInitialIndirectClampScratchBytes)));
        auto fresh = std::make_unique<pc_compat::ScarlettIndirectClampPass::ListScratch>();
        if (FAILED(list.indirectClampPass->AcquireListScratch(allocCap, *fresh))) {
            return false;
        }
        list.indirectClampScratch = std::move(fresh);
    }
    if (!list.indirectClampScratch->IsBudgetReady()) {
        if (FAILED(list.indirectClampPass->ResetListBudget(
                list.desktop.Get(), *list.indirectClampScratch))) {
            return false;
        }
        list.indirectClampScratch->SetRecordingGeneration(list.recordingGeneration);
        list.computeRecording.InvalidateDesktopPipeline();
    }
    if (!list.indirectClampScratch->TryReserveRange(alignedReq, outClampedOffset)) {
        if (alignedReq <= list.indirectClampScratch->CapacityBytes()) {
            list.indirectClampScratch->ResetCursor();
            if (list.indirectClampScratch->TryReserveRange(alignedReq, outClampedOffset)) {
                return RetainIndirectClampScratch(
                    list, *list.indirectClampPass, *list.indirectClampScratch);
            }
        }
        // Scratch ran out of capacity mid-list: retain & finalize current scratch to COMMON, then grow.
        if (!RetainResource(list, list.indirectClampScratch->Arguments()) ||
            !RetainResource(list, list.indirectClampScratch->Budget())) {
            return false;
        }
        list.indirectClampPass->FinalizeListToCommon(list.desktop.Get(), *list.indirectClampScratch);
        const UINT prevCap = list.indirectClampScratch->CapacityBytes();
        list.indirectClampPass->RecycleListScratch(std::move(*list.indirectClampScratch));
        const UINT64 doubled = static_cast<UINT64>(prevCap) * 2ull;
        const UINT64 target = (std::min)(
            static_cast<UINT64>(kMaxIndirectClampScratchBytes),
            (std::max)(doubled, static_cast<UINT64>(alignedReq)));
        const UINT newCap = (std::min)(kMaxIndirectClampScratchBytes, AlignUp64K(static_cast<UINT>(target)));
        if (newCap < alignedReq) {
            return false;
        }
        auto grown = std::make_unique<pc_compat::ScarlettIndirectClampPass::ListScratch>();
        if (FAILED(list.indirectClampPass->AcquireListScratch(newCap, *grown))) {
            return false;
        }
        if (FAILED(list.indirectClampPass->ResetListBudget(list.desktop.Get(), *grown))) {
            return false;
        }
        grown->SetRecordingGeneration(list.recordingGeneration);
        list.computeRecording.InvalidateDesktopPipeline();
        if (!grown->TryReserveRange(alignedReq, outClampedOffset)) {
            return false;
        }
        list.indirectClampScratch = std::move(grown);
    }
    return RetainIndirectClampScratch(
        list, *list.indirectClampPass, *list.indirectClampScratch);
}
catch (...) {
    outClampedOffset = 0ull;
    return false;
}

UINT EffectivePlanRtvCount(const cache::TranslatedGraphicsPlan& plan) noexcept
{
    UINT count = (std::min)(plan.numRenderTargets,
        static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    while (count > 0u && plan.rtvFormats[count - 1u] == DXGI_FORMAT_UNKNOWN) {
        --count;
    }
    return count;
}

D3D12_CPU_DESCRIPTOR_HANDLE ResolveBoundRtvHandle(const ScarlettCommandList& list, UINT slot) noexcept
{
    if (slot >= D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) {
        return {};
    }
    const auto& att = list.clearAttachments.color[slot];
    if (att.handle.ptr != 0u) {
        return att.handle;
    }
    if (!att.resource || !list.attachmentScratch.rtvHeap) {
        return {};
    }
    ComPtr<ID3D12Device> devHold;
    ID3D12Device* dev = ResolveDesktopDevice(list, devHold);
    if (!dev) {
        return {};
    }
    const auto start = list.attachmentScratch.rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr;
    if (!start) {
        return {};
    }
    const SIZE_T stride = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return D3D12_CPU_DESCRIPTOR_HANDLE{start + static_cast<SIZE_T>(slot) * stride};
}

D3D12_CPU_DESCRIPTOR_HANDLE ResolveBoundDsvHandle(const ScarlettCommandList& list) noexcept
{
    const auto& dsv = list.clearAttachments.depth;
    if (dsv.handle.ptr != 0u) {
        return dsv.handle;
    }
    if (!dsv.resource || !list.attachmentScratch.dsvHeap) {
        return {};
    }
    return list.attachmentScratch.dsvHeap->GetCPUDescriptorHandleForHeapStart();
}

D3D12_CPU_DESCRIPTOR_HANDLE AcquireDeviceNullRtvHandle(
    const ScarlettCommandList& list, ID3D12Device* dev) noexcept
{
    if (!dev) {
        return {};
    }
    if (g_builtinScratch.nullRtvList == &list &&
        g_builtinScratch.nullRtvGen == list.recordingGeneration &&
        g_builtinScratch.nullRtvDev == dev &&
        g_builtinScratch.nullRtvHandle.ptr != 0u) {
        return g_builtinScratch.nullRtvHandle;
    }
    // {B3B7F1E4-8B92-45E1-9D37-4A2E7C61D809}
    static constexpr GUID kNullRtvHeapGuid = {
        0xb3b7f1e4u, 0x8b92u, 0x45e1u,
        {0x9du, 0x37u, 0x4au, 0x2eu, 0x7cu, 0x61u, 0xd8u, 0x09u}
    };
    static std::mutex mutex;
    const std::lock_guard lock(mutex);
    IUnknown* existingUnk = nullptr;
    UINT dataSize = sizeof(existingUnk);
    if (SUCCEEDED(dev->GetPrivateData(kNullRtvHeapGuid, &dataSize, &existingUnk)) && existingUnk) {
        ComPtr<IUnknown> unkHold;
        unkHold.Attach(existingUnk);
        ComPtr<ID3D12DescriptorHeap> heap;
        if (SUCCEEDED(unkHold.As(&heap)) && heap) {
            const auto handle = heap->GetCPUDescriptorHandleForHeapStart();
            if (handle.ptr != 0u) {
                g_builtinScratch.nullRtvList = &list;
                g_builtinScratch.nullRtvGen = list.recordingGeneration;
                g_builtinScratch.nullRtvDev = dev;
                g_builtinScratch.nullRtvHandle = handle;
            }
            return handle;
        }
    }
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    ComPtr<ID3D12DescriptorHeap> heap;
    if (FAILED(dev->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(heap.GetAddressOf()))) || !heap) {
        return {};
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE handle = heap->GetCPUDescriptorHandleForHeapStart();
    if (handle.ptr == 0u) {
        return {};
    }
    D3D12_RENDER_TARGET_VIEW_DESC nullDesc{};
    nullDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    nullDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    dev->CreateRenderTargetView(nullptr, &nullDesc, handle);
    (void)dev->SetPrivateDataInterface(kNullRtvHeapGuid, heap.Get());
    g_builtinScratch.nullRtvList = &list;
    g_builtinScratch.nullRtvGen = list.recordingGeneration;
    g_builtinScratch.nullRtvDev = dev;
    g_builtinScratch.nullRtvHandle = handle;
    return handle;
}

bool StageCanSampleDepthSrv(
    const cache::TranslatedStagePlan& stage,
    const cache::TranslatedGraphicsPlan& plan) noexcept
{
    if ((stage.featureMask & (cache::kFeatDirectHeap |
                              cache::kFeatRootIndexedViews |
                              cache::kFeatRootDescriptors |
                              cache::kFeatSlotMemory)) != 0u) {
        return true;
    }
    if (!stage.tableSpans.empty()) {
        return true;
    }
    for (const auto& entry : stage.userData) {
        if (entry.rootKind == cache::kRootKindTable ||
            entry.rootKind == cache::kRootKindDescriptor) {
            return true;
        }
    }
    for (const auto& rd : plan.rootDescriptors) {
        if (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            return true;
        }
    }
    return false;
}

template <typename T>
bool HasExplicitViewportBindField(const T& list) noexcept
{
    if constexpr (requires { list.hasViewportBind; }) {
        return list.hasViewportBind;
    } else {
        return false;
    }
}

template <typename T>
bool HasExplicitScissorBindField(const T& list) noexcept
{
    if constexpr (requires { list.hasScissorBind; }) {
        return list.hasScissorBind;
    } else {
        return false;
    }
}

UINT BindTranslatedOutputAndRasterState(
    ScarlettCommandList& list,
    const cache::TranslatedGraphicsPlan& plan,
    std::array<D3D12_RESOURCE_BARRIER, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1u>& postBarriers) noexcept
{
    g_translatedGfxBindFilter.EnsureList(list);
    const bool deferBarriers = DeferredOutputBarriersEnabled();
    std::array<TranslatedOutputBarrierTracker::AttachmentState,
               TranslatedOutputBarrierTracker::kMaxTrackedAttachments> desiredStates{};
    UINT desiredCount = 0u;
    std::array<D3D12_RESOURCE_BARRIER, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1u> preBarriers{};
    UINT barrierCount = 0u;
    auto canTransitionMeta = [](const AttachmentMetaListCache::Entry& meta, D3D12_RESOURCE_STATES afterState) noexcept -> bool {
        if (meta.isUploadOrReadback) {
            return false;
        }
        if (afterState == D3D12_RESOURCE_STATE_RENDER_TARGET) {
            return (meta.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
        }
        if ((afterState & (D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_DEPTH_READ)) != 0) {
            return (meta.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
        }
        return true;
    };
    auto addUniqueBarrier = [&](ID3D12Resource* res, const AttachmentMetaListCache::Entry& meta,
                                D3D12_RESOURCE_STATES afterState) noexcept {
        if (!res || !canTransitionMeta(meta, afterState)) {
            return;
        }
        if (deferBarriers) {
            if (desiredCount >= desiredStates.size()) {
                return;
            }
            for (UINT j = 0u; j < desiredCount; ++j) {
                if (desiredStates[j].resource == res) {
                    return;
                }
            }
            desiredStates[desiredCount++] = {res, afterState};
            return;
        }
        if (barrierCount >= preBarriers.size()) {
            return;
        }
        for (UINT j = 0u; j < barrierCount; ++j) {
            if (preBarriers[j].Transition.pResource == res) {
                return;
            }
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        b.Transition.StateAfter = afterState;
        preBarriers[barrierCount] = b;
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        postBarriers[barrierCount] = b;
        ++barrierCount;
    };

    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvHandles{};
    std::array<ID3D12Resource*, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> activeRtvResources{};
    UINT64 rtW = 0ull;
    UINT rtH = 0u;
    const auto intersectRasterExtent = [&](const D3D12_RESOURCE_DESC& desc, UINT mip) noexcept {
        const UINT64 width = (std::max)(UINT64{1}, desc.Width >> mip);
        const UINT height = (std::max)(UINT{1}, desc.Height >> mip);
        rtW = rtW == 0ull ? width : (std::min)(rtW, width);
        rtH = rtH == 0u ? height : (std::min)(rtH, height);
    };
    const UINT effectiveRtvCount = EffectivePlanRtvCount(plan);
    const UINT boundRtvCount = (std::min)(
        list.clearAttachments.count, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    UINT bindRtvCount = (std::min)(boundRtvCount, effectiveRtvCount);
    for (UINT i = 0u; i < bindRtvCount; ++i) {
        if (plan.rtvFormats[i] == DXGI_FORMAT_UNKNOWN) {
            ComPtr<ID3D12Device> devHold;
            if (ID3D12Device* dev = ResolveDesktopDevice(list, devHold)) {
                rtvHandles[i] = AcquireDeviceNullRtvHandle(list, dev);
            }
            continue;
        }
        const auto& att = list.clearAttachments.color[i];
        rtvHandles[i] = ResolveBoundRtvHandle(list, i);
        if (rtvHandles[i].ptr == 0u) {
            ComPtr<ID3D12Device> devHold;
            if (ID3D12Device* dev = ResolveDesktopDevice(list, devHold)) {
                if (!list.attachmentScratch.rtvHeap) {
                    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
                        D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
                        D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT,
                        D3D12_DESCRIPTOR_HEAP_FLAG_NONE,
                        0u};
                    (void)dev->CreateDescriptorHeap(
                        &heapDesc, IID_PPV_ARGS(list.attachmentScratch.rtvHeap.GetAddressOf()));
                }
                if (list.attachmentScratch.rtvHeap) {
                    const auto start =
                        list.attachmentScratch.rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr;
                    if (start != 0u) {
                        const SIZE_T stride =
                            dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
                        const D3D12_CPU_DESCRIPTOR_HANDLE nullHandle{
                            start + static_cast<SIZE_T>(i) * stride};
                        D3D12_RENDER_TARGET_VIEW_DESC nullDesc{};
                        nullDesc.Format = (plan.rtvFormats[i] != DXGI_FORMAT_UNKNOWN)
                            ? plan.rtvFormats[i]
                            : DXGI_FORMAT_R8G8B8A8_UNORM;
                        nullDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                        dev->CreateRenderTargetView(nullptr, &nullDesc, nullHandle);
                        rtvHandles[i] = nullHandle;
                    }
                }
            }
        }
        if (att.resource) {
            const auto& meta = g_attachmentMetaCache.GetOrQuery(list, att.resource.Get());
            if (rtvHandles[i].ptr != 0u) {
                const UINT mip = att.mipSlice < 32u ? att.mipSlice : 0u;
                intersectRasterExtent(meta.desc, mip);
            }
            activeRtvResources[i] = att.resource.Get();
            addUniqueBarrier(att.resource.Get(), meta, D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
    }
    while (bindRtvCount > 0u && rtvHandles[bindRtvCount - 1u].ptr == 0u) {
        --bindRtvCount;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE boundDsvHandle{};
    const D3D12_CPU_DESCRIPTOR_HANDLE* dsvPtr = nullptr;
    if (plan.dsvFormat != DXGI_FORMAT_UNKNOWN && list.clearAttachments.depth.resource) {
        ID3D12Resource* const depthRes = list.clearAttachments.depth.resource.Get();
        bool aliasesActiveRtv = false;
        for (UINT i = 0u; i < bindRtvCount; ++i) {
            if (activeRtvResources[i] == depthRes) {
                aliasesActiveRtv = true;
                break;
            }
        }
        if (!aliasesActiveRtv) {
            boundDsvHandle = ResolveBoundDsvHandle(list);
            if (boundDsvHandle.ptr != 0u) {
                const auto& meta = g_attachmentMetaCache.GetOrQuery(list, depthRes);
                const auto& d = meta.desc;
                const bool hasStencil =
                    (list.clearAttachments.depth.format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
                     list.clearAttachments.depth.format == DXGI_FORMAT_D24_UNORM_S8_UINT);
                const bool depthReadOnly =
                    ((list.clearAttachments.depth.dsvFlags & D3D12_DSV_FLAG_READ_ONLY_DEPTH) != 0) &&
                    (!hasStencil || (list.clearAttachments.depth.dsvFlags & D3D12_DSV_FLAG_READ_ONLY_STENCIL) != 0);
                D3D12_RESOURCE_STATES dsvState = D3D12_RESOURCE_STATE_DEPTH_WRITE;
                if (depthReadOnly) {
                    dsvState = D3D12_RESOURCE_STATE_DEPTH_READ;
                    if ((d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0) {
                        if (plan.hasPs && StageCanSampleDepthSrv(plan.ps, plan)) {
                            dsvState |= D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                        }
                        if (StageCanSampleDepthSrv(plan.hasMs ? plan.ms : plan.vs, plan)) {
                            dsvState |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                        }
                    }
                }
                if (canTransitionMeta(meta, dsvState)) {
                    dsvPtr = &boundDsvHandle;
                    const UINT mip = list.clearAttachments.depth.mipSlice < 32u
                        ? list.clearAttachments.depth.mipSlice : 0u;
                    intersectRasterExtent(d, mip);
                    addUniqueBarrier(depthRes, meta, dsvState);
                }
            }
        }
    }
    if (deferBarriers) {
        std::array<D3D12_RESOURCE_BARRIER,
                   TranslatedOutputBarrierTracker::kMaxTrackedAttachments * 2u> deltaBarriers{};
        const UINT deltaCount = TranslatedOutputBarrierTracker::Instance().UpdateAndComputeDeltaBarriers(
            list.desktop.Get(), desiredStates.data(), desiredCount, deltaBarriers);
        if (deltaCount > 0u) {
            list.desktop->ResourceBarrier(deltaCount, deltaBarriers.data());
        }
    } else if (barrierCount > 0u) {
        list.desktop->ResourceBarrier(barrierCount, preBarriers.data());
    }
    bool allRtvHandlesValid = true;
    for (UINT i = 0u; i < bindRtvCount; ++i) {
        if (rtvHandles[i].ptr == 0u) {
            allRtvHandlesValid = false;
            break;
        }
    }
    auto& bf = g_translatedGfxBindFilter;
    const UINT effRtvCount = allRtvHandlesValid ? bindRtvCount : 0u;
    const SIZE_T effDsvPtr = dsvPtr ? dsvPtr->ptr : 0u;
    const ID3D12Resource* const effDsvRes = dsvPtr ? list.clearAttachments.depth.resource.Get() : nullptr;
    const DXGI_FORMAT effDsvFmt = dsvPtr ? list.clearAttachments.depth.format : DXGI_FORMAT_UNKNOWN;
    const UINT effDsvMip = dsvPtr ? list.clearAttachments.depth.mipSlice : 0u;
    const UINT effDsvPlane = dsvPtr ? list.clearAttachments.depth.planeSlice : 0u;
    const D3D12_DSV_FLAGS effDsvFlags = dsvPtr ? list.clearAttachments.depth.dsvFlags : D3D12_DSV_FLAG_NONE;
    const bool hadNonZeroOm = bf.omValid && (bf.omRtvCount > 0u || bf.omDsvPtr != 0u);
    if (allRtvHandlesValid || dsvPtr || hadNonZeroOm) {
        bool omMatch = bf.omValid &&
            bf.omRtvCount == effRtvCount &&
            bf.omDsvPtr == effDsvPtr &&
            bf.omDsvResource == effDsvRes &&
            bf.omDsvFormat == effDsvFmt &&
            bf.omDsvMip == effDsvMip &&
            bf.omDsvPlane == effDsvPlane &&
            bf.omDsvFlags == effDsvFlags;
        if (omMatch) {
            for (UINT i = 0u; i < effRtvCount; ++i) {
                const auto& att = list.clearAttachments.color[i];
                const bool validSlot = (plan.rtvFormats[i] != DXGI_FORMAT_UNKNOWN);
                const ID3D12Resource* const curRes = validSlot ? att.resource.Get() : nullptr;
                const DXGI_FORMAT curFmt = validSlot ? att.format : DXGI_FORMAT_UNKNOWN;
                const UINT curMip = validSlot ? att.mipSlice : 0u;
                const UINT curPlane = validSlot ? att.planeSlice : 0u;
                if (bf.omRtvPtrs[i] != rtvHandles[i].ptr ||
                    bf.omRtvResources[i] != curRes ||
                    bf.omRtvFormats[i] != curFmt ||
                    bf.omRtvMips[i] != curMip ||
                    bf.omRtvPlanes[i] != curPlane) {
                    omMatch = false;
                    break;
                }
            }
        }
        if (omMatch) {
            g_translatedGfxBindFilterStats.omDedup.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            list.desktop->OMSetRenderTargets(
                effRtvCount, effRtvCount ? rtvHandles.data() : nullptr, FALSE, dsvPtr);
            bf.omValid = true;
            bf.omRtvCount = effRtvCount;
            for (UINT i = 0u; i < effRtvCount; ++i) {
                bf.omRtvPtrs[i] = rtvHandles[i].ptr;
                const auto& att = list.clearAttachments.color[i];
                const bool validSlot = (plan.rtvFormats[i] != DXGI_FORMAT_UNKNOWN);
                bf.omRtvResources[i] = validSlot ? att.resource.Get() : nullptr;
                bf.omRtvFormats[i] = validSlot ? att.format : DXGI_FORMAT_UNKNOWN;
                bf.omRtvMips[i] = validSlot ? att.mipSlice : 0u;
                bf.omRtvPlanes[i] = validSlot ? att.planeSlice : 0u;
            }
            bf.omDsvPtr = effDsvPtr;
            bf.omDsvResource = effDsvRes;
            bf.omDsvFormat = effDsvFmt;
            bf.omDsvMip = effDsvMip;
            bf.omDsvPlane = effDsvPlane;
            bf.omDsvFlags = effDsvFlags;
        }
    }
    std::array<D3D12_VIEWPORT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> effectiveVps{};
    UINT effectiveVpCount = 0u;
    const bool hasExplicitVpBind = HasExplicitViewportBindField(list) || bf.hasViewportBind;
    bool explicitEmptyVp = false;
    if (list.lastViewportCount > 0u) {
        bf.hasViewportBind = true;
        effectiveVpCount = (std::min)(list.lastViewportCount, static_cast<UINT>(list.lastViewports.size()));
        for (UINT i = 0u; i < effectiveVpCount; ++i) {
            effectiveVps[i] = list.lastViewports[i];
        }
    } else if (list.hasLastViewport) {
        bf.hasViewportBind = true;
        effectiveVpCount = 1u;
        effectiveVps[0] = list.lastViewport;
    } else if (hasExplicitVpBind) {
        explicitEmptyVp = true;
        effectiveVpCount = 0u;
    } else if (rtW > 0ull && rtH > 0u) {
        effectiveVpCount = 1u;
        effectiveVps[0] = D3D12_VIEWPORT{0.0f, 0.0f, static_cast<float>(rtW), static_cast<float>(rtH), 0.0f, 1.0f};
    }
    if (effectiveVpCount > 0u || explicitEmptyVp) {
        const bool vpMatch = bf.vpValid && bf.vpCount == effectiveVpCount &&
            (effectiveVpCount == 0u ||
             std::memcmp(bf.vps.data(), effectiveVps.data(), effectiveVpCount * sizeof(D3D12_VIEWPORT)) == 0);
        if (vpMatch) {
            g_translatedGfxBindFilterStats.viewportDedup.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            list.desktop->RSSetViewports(
                effectiveVpCount, effectiveVpCount > 0u ? effectiveVps.data() : nullptr);
            bf.vpValid = true;
            bf.vpCount = effectiveVpCount;
            if (effectiveVpCount > 0u) {
                std::memcpy(bf.vps.data(), effectiveVps.data(), effectiveVpCount * sizeof(D3D12_VIEWPORT));
            }
        }
    }
    const auto sanitizeScissor = [rtW, rtH](D3D12_RECT r) noexcept -> D3D12_RECT {
        if (r.left < 0) r.left = 0;
        if (r.top < 0) r.top = 0;
        if (r.right < r.left) r.right = r.left;
        if (r.bottom < r.top) r.bottom = r.top;
        if (rtW > 0ull && rtH > 0u) {
            const LONG width = static_cast<LONG>(rtW);
            const LONG height = static_cast<LONG>(rtH);
            r.left = (std::min)(r.left, width);
            r.right = (std::min)(r.right, width);
            r.top = (std::min)(r.top, height);
            r.bottom = (std::min)(r.bottom, height);
        }
        return r;
    };
    std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> effectiveScs{};
    UINT effectiveScCount = 0u;
    const bool hasExplicitScBind = HasExplicitScissorBindField(list) || bf.hasScissorBind;
    bool explicitEmptySc = false;
    if (list.lastScissorCount > 0u) {
        bf.hasScissorBind = true;
        effectiveScCount = (std::min)(list.lastScissorCount, static_cast<UINT>(list.lastScissors.size()));
        for (UINT i = 0u; i < effectiveScCount; ++i) {
            effectiveScs[i] = sanitizeScissor(list.lastScissors[i]);
        }
    } else if (list.hasLastScissor) {
        bf.hasScissorBind = true;
        effectiveScCount = 1u;
        effectiveScs[0] = sanitizeScissor(list.lastScissor);
    } else if (hasExplicitScBind) {
        explicitEmptySc = true;
        effectiveScCount = 0u;
    } else if (rtW > 0ull && rtH > 0u) {
        effectiveScCount = 1u;
        effectiveScs[0] = D3D12_RECT{0, 0, static_cast<LONG>(rtW), static_cast<LONG>(rtH)};
    }
    if (effectiveScCount > 0u || explicitEmptySc) {
        const bool scMatch = bf.scValid && bf.scCount == effectiveScCount &&
            (effectiveScCount == 0u ||
             std::memcmp(bf.scs.data(), effectiveScs.data(), effectiveScCount * sizeof(D3D12_RECT)) == 0);
        if (scMatch) {
            g_translatedGfxBindFilterStats.scissorDedup.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            list.desktop->RSSetScissorRects(
                effectiveScCount, effectiveScCount > 0u ? effectiveScs.data() : nullptr);
            bf.scValid = true;
            bf.scCount = effectiveScCount;
            if (effectiveScCount > 0u) {
                std::memcpy(bf.scs.data(), effectiveScs.data(), effectiveScCount * sizeof(D3D12_RECT));
            }
        }
    }
    if (bf.stencilValid && bf.stencilRef == list.lastStencilRef) {
        g_translatedGfxBindFilterStats.stencilDedup.fetch_add(1ull, std::memory_order_relaxed);
    } else {
        list.desktop->OMSetStencilRef(list.lastStencilRef);
        bf.stencilValid = true;
        bf.stencilRef = list.lastStencilRef;
    }
    if (list.hasLastBlendFactor) {
        const bool blendMatch = bf.blendValid &&
            std::memcmp(bf.blendFactor.data(), list.lastBlendFactor.data(), sizeof(bf.blendFactor)) == 0;
        if (blendMatch) {
            g_translatedGfxBindFilterStats.blendDedup.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            list.desktop->OMSetBlendFactor(list.lastBlendFactor.data());
            bf.blendValid = true;
            bf.blendFactor = list.lastBlendFactor;
        }
    } else if (bf.blendValid) {
        list.desktop->OMSetBlendFactor(nullptr);
        bf.blendValid = false;
        bf.blendFactor = {};
    }
    if (list.hasLastDepthBounds &&
        list.lastDepthBoundsMin >= 0.0f &&
        list.lastDepthBoundsMin <= list.lastDepthBoundsMax &&
        list.lastDepthBoundsMax <= 1.0f) {
        if (bf.depthBoundsValid &&
            bf.depthBoundsMin == list.lastDepthBoundsMin &&
            bf.depthBoundsMax == list.lastDepthBoundsMax) {
            g_translatedGfxBindFilterStats.depthBoundsDedup.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            if (!list.cachedFeatures.initialized) {
                ComPtr<ID3D12Device> devHold;
                if (ID3D12Device* dev = ResolveDesktopDevice(list, devHold)) {
                    list.cachedFeatures = CachedDeviceFeatures::Query(dev);
                }
            }
            if (list.cachedFeatures.depthBoundsSupported) {
                ComPtr<ID3D12GraphicsCommandList1> list1;
                if (SUCCEEDED(list.desktop.As(&list1)) && list1) {
                    list1->OMSetDepthBounds(list.lastDepthBoundsMin, list.lastDepthBoundsMax);
                    bf.depthBoundsValid = true;
                    bf.depthBoundsMin = list.lastDepthBoundsMin;
                    bf.depthBoundsMax = list.lastDepthBoundsMax;
                }
            }
        }
    }
    return deferBarriers ? 0u : barrierCount;
}

void ResolveBoundDescriptorHeapsCached(
    const ScarlettCommandList& list,
    ID3D12DescriptorHeap*& outViewHeap,
    ID3D12DescriptorHeap*& outSamplerHeap) noexcept
{
    outViewHeap = nullptr;
    outSamplerHeap = nullptr;
    g_translatedGfxBindFilter.EnsureList(list);
    auto& bf = g_translatedGfxBindFilter;
    const UINT count = (std::min)(
        list.activeDesktopDescriptorHeapCount,
        static_cast<UINT>(list.activeDesktopDescriptorHeaps.size()));
    ID3D12DescriptorHeap* const h0 = (count > 0u) ? list.activeDesktopDescriptorHeaps[0] : nullptr;
    ID3D12DescriptorHeap* const h1 = (count > 1u) ? list.activeDesktopDescriptorHeaps[1] : nullptr;
    if (bf.cachedHeapCount == count && bf.cachedHeaps[0] == h0 && bf.cachedHeaps[1] == h1 &&
        count > 0u) {
        outViewHeap = bf.cachedViewHeap;
        outSamplerHeap = bf.cachedSamplerHeap;
        g_translatedGfxBindFilterStats.heapScanDedup.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }
    for (UINT i = 0u; i < count; ++i) {
        auto* heap = list.activeDesktopDescriptorHeaps[i];
        if (!heap) {
            continue;
        }
        const auto type = heap->GetDesc().Type;
        if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            outViewHeap = heap;
        } else if (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
            outSamplerHeap = heap;
        }
    }
    bf.cachedHeapCount = count;
    bf.cachedHeaps[0] = h0;
    bf.cachedHeaps[1] = h1;
    bf.cachedViewHeap = outViewHeap;
    bf.cachedSamplerHeap = outSamplerHeap;
}

bool ValidateStrideBufferCached(
    const ScarlettCommandList& list,
    ID3D12Resource* strideBuffer,
    D3D12_GPU_VIRTUAL_ADDRESS& outVa,
    UINT64& outBytes) noexcept
{
    outVa = 0ull;
    outBytes = 0ull;
    if (!strideBuffer) {
        return true;
    }
    g_translatedGfxBindFilter.EnsureList(list);
    auto& bf = g_translatedGfxBindFilter;
    if (bf.cachedStrideRes == strideBuffer) {
        g_translatedGfxBindFilterStats.strideDescDedup.fetch_add(1ull, std::memory_order_relaxed);
        if (!bf.cachedStrideValid) {
            return false;
        }
        outVa = bf.cachedStrideVa;
        outBytes = bf.cachedStrideBytes;
        return true;
    }
    const auto desc = strideBuffer->GetDesc();
    const D3D12_GPU_VIRTUAL_ADDRESS va = strideBuffer->GetGPUVirtualAddress();
    constexpr UINT64 strideBytes = UINT64{gfx::kStrideDwords} * sizeof(UINT);
    const bool valid = (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                        desc.Width >= strideBytes &&
                        (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0 &&
                        va != 0ull);
    bf.cachedStrideRes = strideBuffer;
    bf.cachedStrideVa = valid ? va : 0ull;
    bf.cachedStrideBytes = valid ? desc.Width : 0ull;
    bf.cachedStrideValid = valid;
    if (!valid) {
        return false;
    }
    outVa = va;
    outBytes = desc.Width;
    return true;
}

// Merges post-draw UMA UAV barriers and RT/DS restore barriers into a single ResourceBarrier call.
void EmitMergedPostDrawBarriers(
    ID3D12GraphicsCommandList* desktop,
    bool recorded,
    const TranslatedResolvers& resolvers,
    const D3D12_RESOURCE_BARRIER* postBarriers,
    UINT postBarrierCount) noexcept
{
    const UINT uavCount = recorded ? resolvers.umaUavCount : 0u;
    if (uavCount == 0u && postBarrierCount == 0u) {
        return;
    }
    if (uavCount == 0u) {
        desktop->ResourceBarrier(postBarrierCount, postBarriers);
        return;
    }
    std::array<D3D12_RESOURCE_BARRIER, 16u + D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1u> merged{};
    UINT total = 0u;
    for (UINT i = 0u; i < uavCount && total < merged.size(); ++i) {
        merged[total].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        merged[total].UAV.pResource = resolvers.umaUavResources[i];
        ++total;
    }
    for (UINT i = 0u; i < postBarrierCount && total < merged.size(); ++i) {
        merged[total++] = postBarriers[i];
    }
    if (postBarrierCount > 0u) {
        g_translatedGfxBindFilterStats.postBarrierMerges.fetch_add(1ull, std::memory_order_relaxed);
    }
    if (total > 0u) {
        desktop->ResourceBarrier(total, merged.data());
    }
}

struct TranslatedRtvMismatchEntry {
    UINT slot = 0u;
    UINT boundFmt = 0u;
    UINT planFmt = 0u;
    UINT boundCount = 0u;
    UINT planCount = 0u;
    bool hasRes = false;
    bool hasHandle = false;
    UINT dsvBoundFmt = 0u;
    UINT dsvPlanFmt = 0u;
    std::array<uint8_t, 4> psoPrefix{};
    UINT64 hits = 0ull;
};

struct TranslatedRtvMismatchRing {
    static constexpr size_t kCapacity = 8u;
    std::mutex mutex;
    std::array<TranslatedRtvMismatchEntry, kCapacity> entries{};
    size_t count = 0u;
    size_t nextOverwrite = 0u;
    UINT64 totalMismatches = 0ull;
};

TranslatedRtvMismatchRing& GetTranslatedRtvMismatchRing() noexcept
{
    static TranslatedRtvMismatchRing* s_ring = new TranslatedRtvMismatchRing();
    return *s_ring;
}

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
    const std::array<uint8_t, 32>& psoSha) noexcept
{
    auto& ring = GetTranslatedRtvMismatchRing();
    const std::lock_guard<std::mutex> lock(ring.mutex);
    ++ring.totalMismatches;
    const UINT bFmt = static_cast<UINT>(boundFmt);
    const UINT pFmt = static_cast<UINT>(planFmt);
    const UINT dbFmt = static_cast<UINT>(dsvBoundFmt);
    const UINT dpFmt = static_cast<UINT>(dsvPlanFmt);
    for (size_t i = 0u; i < ring.count; ++i) {
        auto& e = ring.entries[i];
        if (e.slot == slot &&
            e.boundFmt == bFmt &&
            e.planFmt == pFmt &&
            e.boundCount == boundCount &&
            e.planCount == planCount &&
            e.hasRes == hasRes &&
            e.hasHandle == hasHandle &&
            e.dsvBoundFmt == dbFmt &&
            e.dsvPlanFmt == dpFmt) {
            ++e.hits;
            return;
        }
    }
    const size_t dstIdx = (ring.count < TranslatedRtvMismatchRing::kCapacity)
        ? ring.count++
        : (ring.nextOverwrite++ % TranslatedRtvMismatchRing::kCapacity);
    auto& dst = ring.entries[dstIdx];
    dst.slot = slot;
    dst.boundFmt = bFmt;
    dst.planFmt = pFmt;
    dst.boundCount = boundCount;
    dst.planCount = planCount;
    dst.hasRes = hasRes;
    dst.hasHandle = hasHandle;
    dst.dsvBoundFmt = dbFmt;
    dst.dsvPlanFmt = dpFmt;
    dst.psoPrefix = {psoSha[0], psoSha[1], psoSha[2], psoSha[3]};
    dst.hits = 1ull;
}

bool TraceTranslatedGfxDrawsEnabled() noexcept
{
    static const bool enabled = []() noexcept {
        const DWORD savedErr = GetLastError();
        wchar_t value[4]{};
        const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_TRACE_TRANSLATED_GFX", value, 4u);
        SetLastError(savedErr);
        return len == 1u && value[0] == L'1';
    }();
    return enabled;
}

const pipeline_binding::GraphicsPipelineRegistry::TranslatedOverlay* SelectTranslatedOverlay(
    const ScarlettCommandList& list,
    const pipeline_binding::GraphicsPipelineRegistry::Binding& binding) noexcept
{
    using Registry = pipeline_binding::GraphicsPipelineRegistry;
    const auto* overlay = binding.translatedOverlay.get();
    if (!overlay || !overlay->plan || !binding.translatedOverlay.Slot() ||
        list.translatedGraphicsStateProvider) {
        return overlay;
    }
    const auto& plan = *overlay->plan;
    const UINT boundRtvCount = (std::min)(
        list.clearAttachments.count, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    Registry::GraphicsTargetSignature sig{};
    sig.numRtvs = (std::min)(boundRtvCount, plan.numRenderTargets);
    bool mismatch = false;
    UINT sampleCount = 0u;
    for (UINT i = 0u; i < sig.numRtvs; ++i) {
        const auto& att = list.clearAttachments.color[i];
        if (att.resource && att.format != DXGI_FORMAT_UNKNOWN && ResolveBoundRtvHandle(list, i).ptr != 0u) {
            sig.rtvFormats[i] = att.format;
            if (att.format != plan.rtvFormats[i]) {
                mismatch = true;
            }
            if (sampleCount == 0u) {
                const UINT sc = att.resource->GetDesc().SampleDesc.Count;
                if (sc > 0u) {
                    sampleCount = sc;
                }
            }
        } else {
            sig.rtvFormats[i] = plan.rtvFormats[i];
        }
    }
    if (list.clearAttachments.depth.resource && list.clearAttachments.depth.format != DXGI_FORMAT_UNKNOWN &&
        ResolveBoundDsvHandle(list).ptr != 0u) {
        sig.dsvFormat = list.clearAttachments.depth.format;
        if (plan.dsvFormat != DXGI_FORMAT_UNKNOWN && sig.dsvFormat != plan.dsvFormat) {
            mismatch = true;
        }
        if (sampleCount == 0u) {
            const UINT sc = list.clearAttachments.depth.resource->GetDesc().SampleDesc.Count;
            if (sc > 0u) {
                sampleCount = sc;
            }
        }
    } else if (plan.dsvFormat != DXGI_FORMAT_UNKNOWN) {
        sig.dsvFormat = DXGI_FORMAT_UNKNOWN;
        mismatch = true;
    } else {
        sig.dsvFormat = plan.dsvFormat;
    }
    sig.sampleCount = (sampleCount > 0u) ? sampleCount : 1u;
    if (plan.sampleCount > 0u && sig.sampleCount != plan.sampleCount) {
        mismatch = true;
    }
    const bool wantRectList = !plan.hasMs && gfx::IsXboxRectListTopology(list.topology);
    if (wantRectList) {
        if (overlay->isRectListVariant && !mismatch) {
            return overlay;
        }
        if (const auto* rectVariant = binding.translatedOverlay.Slot()->ResolveRectListVariant(
                overlay, mismatch ? &sig : nullptr)) {
            return rectVariant;
        }
    }
    if (mismatch) {
        if (const auto* variant = binding.translatedOverlay.Slot()->ResolveTargetVariant(overlay, sig)) {
            return variant;
        }
    }
    return overlay;
}

bool BuiltinTranslatedGraphicsStateProvider(
    const ScarlettCommandList& list,
    const TranslatedGraphicsCommand& command,
    const cache::TranslatedGraphicsPlan& selectedPlan,
    ID3D12DescriptorHeap* boundViewHeap,
    TranslatedGraphicsReadyState& outReady,
    const char** outReason) noexcept
{
    const auto* plan = &selectedPlan;
    const UINT effectiveRtvCount = EffectivePlanRtvCount(*plan);
    const UINT boundRtvCount = (std::min)(
        list.clearAttachments.count, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    const UINT checkRtvCount = (std::min)(boundRtvCount, effectiveRtvCount);
    const auto traceMismatch = [&](const char* reason, UINT slot, DXGI_FORMAT boundFmt,
                                   DXGI_FORMAT planFmt, bool hasRes, bool hasHandle) noexcept {
        if (outReason) {
            *outReason = reason;
        }
        RecordTranslatedRtvMismatch(
            slot, boundFmt, planFmt, boundRtvCount, effectiveRtvCount,
            hasRes, hasHandle, list.clearAttachments.depth.format,
            plan->dsvFormat, plan->primarySha256);
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> s_mismatchSamples{0ull};
            if (s_mismatchSamples.load(std::memory_order_relaxed) < 16ull) {
                const UINT64 sample =
                    s_mismatchSamples.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                if (sample <= 16ull) {
                    pc_compat::Trace(
                        "[pc_compat][translated-gfx] %s sample=%llu boundCount=%u planCount=%u "
                        "slot=%u boundFmt=%u planFmt=%u hasRes=%u hasHandle=%u "
                        "dsvBoundFmt=%u dsvPlanFmt=%u pso=%02X%02X%02X%02X",
                        reason,
                        static_cast<unsigned long long>(sample),
                        boundRtvCount,
                        effectiveRtvCount,
                        slot,
                        static_cast<UINT>(boundFmt),
                        static_cast<UINT>(planFmt),
                        hasRes ? 1u : 0u,
                        hasHandle ? 1u : 0u,
                        static_cast<UINT>(list.clearAttachments.depth.format),
                        static_cast<UINT>(plan->dsvFormat),
                        static_cast<UINT>(plan->primarySha256[0]),
                        static_cast<UINT>(plan->primarySha256[1]),
                        static_cast<UINT>(plan->primarySha256[2]),
                        static_cast<UINT>(plan->primarySha256[3]));
                }
            }
        }
    };
    for (UINT i = 0u; i < checkRtvCount; ++i) {
        if (plan->rtvFormats[i] == DXGI_FORMAT_UNKNOWN) {
            continue;
        }
        const auto& att = list.clearAttachments.color[i];
        const auto rtvHandle = ResolveBoundRtvHandle(list, i);
        // The descriptor already has a typed view format. The PSO must match
        // that view exactly even when the resource itself is typeless.
        if (!att.resource || !rtvHandle.ptr || att.format != plan->rtvFormats[i]) {
            traceMismatch("skip=provider-rtv-format-mismatch", i, att.format,
                          plan->rtvFormats[i], att.resource != nullptr, rtvHandle.ptr != 0u);
            return false;
        }
    }
    if (plan->dsvFormat != DXGI_FORMAT_UNKNOWN) {
        const auto& dsv = list.clearAttachments.depth;
        const auto dsvHandle = ResolveBoundDsvHandle(list);
        if (!dsv.resource || !dsvHandle.ptr || dsv.format != plan->dsvFormat) {
            traceMismatch("skip=provider-dsv-format-mismatch", 0u, DXGI_FORMAT_UNKNOWN,
                          DXGI_FORMAT_UNKNOWN, dsv.resource != nullptr, dsvHandle.ptr != 0u);
            return false;
        }
    }
    const bool mesh = (command.operation == TranslatedGraphicsOperation::DispatchMesh);
    outReady = {};
    outReady.rawViewsBase = plan->rawViewsBase;
    outReady.topology = mesh ? D3D_PRIMITIVE_TOPOLOGY_UNDEFINED : list.topology;
    outReady.resolveRootVa = &DefaultResolveGraphicsRootVa;
    outReady.rootVaContext = const_cast<ScarlettCommandList*>(&list);
    const bool needsStrides = plan->strides.Required() ||
        ((plan->featureMask & (cache::kFeatSlotStrides | cache::kFeatSlotTableStrides)) != 0u);
    const bool needsBindlessMaterialize =
        ((plan->featureMask & cache::kFeatDirectHeap) != 0u);
    if (needsBindlessMaterialize && list.descriptors) {
        list.descriptors->MaterializeDirtyForVisibleHeap(boundViewHeap);
    }
    if (needsStrides) {
        ID3D12Resource* liveStride = g_liveStrideHook.acquire ? g_liveStrideHook.acquire(list) : nullptr;
        if (!liveStride && list.descriptors && boundViewHeap) {
            if (g_builtinScratch.liveStrideList == &list &&
                g_builtinScratch.liveStrideGen == list.recordingGeneration &&
                g_builtinScratch.liveStrideBridge == list.descriptors.get() &&
                g_builtinScratch.liveStrideHeap == boundViewHeap &&
                g_builtinScratch.liveStrideRes != nullptr) {
                liveStride = g_builtinScratch.liveStrideRes;
            } else {
                liveStride = list.descriptors->AcquireLiveStrideBufferForNativeHeap(boundViewHeap);
                if (liveStride) {
                    g_builtinScratch.liveStrideList = &list;
                    g_builtinScratch.liveStrideGen = list.recordingGeneration;
                    g_builtinScratch.liveStrideBridge = list.descriptors.get();
                    g_builtinScratch.liveStrideHeap = boundViewHeap;
                    g_builtinScratch.liveStrideRes = liveStride;
                }
            }
        }
        if (liveStride) {
            outReady.strideBuffer = liveStride;
        } else {
            ComPtr<ID3D12Device> devHold;
            if (ID3D12Device* dev = ResolveDesktopDevice(list, devHold)) {
                if (!(g_builtinScratch.zeroStrideHold &&
                      g_builtinScratch.zeroStrideList == &list &&
                      g_builtinScratch.zeroStrideGen == list.recordingGeneration &&
                      g_builtinScratch.zeroStrideDev == dev)) {
                    g_builtinScratch.zeroStrideHold = cache::AcquireZeroStrideBuffer(dev);
                    g_builtinScratch.zeroStrideList = &list;
                    g_builtinScratch.zeroStrideGen = list.recordingGeneration;
                    g_builtinScratch.zeroStrideDev = dev;
                }
                if (g_builtinScratch.zeroStrideHold) {
                    outReady.strideBuffer = g_builtinScratch.zeroStrideHold->Get();
                }
            }
        }
        if (!outReady.strideBuffer) {
            if (outReason) *outReason = "skip=provider-stride-buffer-unavailable";
            return false;
        }
    }
    return true;
}

bool FindMissingConstant(const ScarlettCommandList& list, const cache::TranslatedStagePlan& stage,
                         UINT& slot, UINT& dword) noexcept
{
    for (const auto& entry : stage.userData) {
        if (entry.rootKind == cache::kRootKindConstants &&
            (entry.slot >= list.translatedGraphicsConstantWrites.size() || entry.dword >= 64u ||
             !(list.translatedGraphicsConstantWrites[entry.slot] & (UINT64{1} << entry.dword)))) {
            slot = entry.slot;
            dword = entry.dword;
            return true;
        }
    }
    return false;
}

enum class TraceKind : size_t {
    Recording, PendingCustom, Constant, Publisher, Heaps, Strides, Lifetime, Bridge, Count
};

void TraceResult(const ScarlettCommandList& list, const TranslatedGraphicsCommand& command,
                 TraceKind kind, const char* reason, UINT64 a = 0, UINT64 b = 0) noexcept
{
    static std::array<std::atomic<UINT64>, static_cast<size_t>(TraceKind::Count)> counts{};
    UINT64 sample = 0;
    if (pc_compat::TraceEnabled() && ShouldSampleTrace(counts[static_cast<size_t>(kind)], sample)) {
        pc_compat::Trace(
            "[pc_compat][translated-gfx] %s op=%u list=%p pso=%p root=%p gen=%llu "
            "args=%u,%u,%u,%d,%u detail=0x%llX,0x%llX sample=%llu",
            reason, static_cast<UINT>(command.operation), &list, list.graphicsPipelineIdentity,
            list.lastBoundTitleRoot, static_cast<unsigned long long>(list.recordingGeneration),
            command.x, command.y, command.z, command.baseVertex, command.startInstance,
            static_cast<unsigned long long>(a), static_cast<unsigned long long>(b),
            static_cast<unsigned long long>(sample));
    }
}

struct AliasTwinGfxStateLookupCtx {
    ID3D12GraphicsCommandList* desktop = nullptr;
    const D3D12_RESOURCE_BARRIER* postBarriers = nullptr;
    UINT postBarrierCount = 0u;
};

D3D12_RESOURCE_STATES LookupAliasTwinSourceStateForGfx(void* rawCtx, ID3D12Resource* res) noexcept
{
    const auto* ctx = static_cast<const AliasTwinGfxStateLookupCtx*>(rawCtx);
    if (!ctx || !res) {
        return D3D12_RESOURCE_STATE_COMMON;
    }
    for (UINT b = 0u; b < ctx->postBarrierCount; ++b) {
        if (ctx->postBarriers[b].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
            ctx->postBarriers[b].Transition.pResource == res) {
            return ctx->postBarriers[b].Transition.StateBefore;
        }
    }
    return TranslatedOutputBarrierTracker::Instance().LookupState(ctx->desktop, res);
}

void SweepClearResourcesForAliasSourcesGfx(const ScarlettCommandList& list) noexcept
{
    struct ClearSweepEntry {
        const ScarlettCommandList* list = nullptr;
        UINT64 generation = 0ull;
        size_t checkedCount = 0u;
    };
    static constexpr size_t kSlots = 16u;
    static thread_local std::array<ClearSweepEntry, kSlots> s_entries{};
    const size_t idx = (static_cast<size_t>(reinterpret_cast<uintptr_t>(&list)) >> 5u) & (kSlots - 1u);
    auto& e = s_entries[idx];
    if (e.list != &list || e.generation != list.recordingGeneration) {
        e.list = &list;
        e.generation = list.recordingGeneration;
        e.checkedCount = 0u;
    }
    const size_t total = list.clearResources.size();
    if (total < e.checkedCount) {
        e.checkedCount = 0u;
    }
    auto& reg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (!reg.HasActiveTwins()) {
        e.checkedCount = total;
        return;
    }
    for (size_t i = e.checkedCount; i < total; ++i) {
        ID3D12Resource* const res = list.clearResources[i].Get();
        if (res && reg.MayBeTrackedSource(res)) {
            reg.MarkSourceWritten(res);
        }
    }
    e.checkedCount = total;
}

void SyncBoundCrossFormatAliasTwinsForGfxDraw(
    TranslatedResolvers& state,
    ID3D12Resource* const* boundTwins,
    UINT boundTwinCount) noexcept
{
    auto& reg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (!boundTwins || boundTwinCount == 0u || !reg.HasActiveTwins() || !state.list.desktop) {
        return;
    }
    SweepClearResourcesForAliasSourcesGfx(state.list);
    auto& list = state.list;
    const auto& plan = state.plan;
    std::array<ID3D12Resource*, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1u> excluded{};
    UINT excludedCount = 0u;
    const UINT bindRtvCount = (std::min)(
        (std::min)(list.clearAttachments.count, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)),
        EffectivePlanRtvCount(plan));
    for (UINT i = 0u; i < bindRtvCount; ++i) {
        if (plan.rtvFormats[i] != DXGI_FORMAT_UNKNOWN && list.clearAttachments.color[i].resource) {
            excluded[excludedCount++] = list.clearAttachments.color[i].resource.Get();
        }
    }
    if (plan.dsvFormat != DXGI_FORMAT_UNKNOWN && list.clearAttachments.depth.resource) {
        excluded[excludedCount++] = list.clearAttachments.depth.resource.Get();
    }
    AliasTwinGfxStateLookupCtx lookupCtx{
        list.desktop.Get(), state.activePostBarriers, state.activePostBarrierCount};
    const UINT copied = reg.SyncBoundTwins(
        list.cachedDesktopDevice.Get(),
        list.desktop.Get(),
        list.recordingGeneration,
        boundTwins,
        boundTwinCount,
        &list.transferResources,
        excluded.data(),
        excludedCount,
        &LookupAliasTwinSourceStateForGfx,
        &lookupCtx);
    if (copied > 0u) {
        state.recordedUmaUploads = true;
    }
}

void MarkCrossFormatAliasSourcesAfterGfxDraw(
    const ScarlettCommandList& list,
    const cache::TranslatedGraphicsPlan& plan,
    const TranslatedResolvers& resolvers) noexcept
{
    auto& reg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (!reg.HasActiveTwins()) {
        return;
    }
    const UINT bindRtvCount = (std::min)(
        (std::min)(list.clearAttachments.count, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)),
        EffectivePlanRtvCount(plan));
    for (UINT i = 0u; i < bindRtvCount; ++i) {
        if (plan.rtvFormats[i] != DXGI_FORMAT_UNKNOWN && list.clearAttachments.color[i].resource) {
            reg.MarkSourceWritten(list.clearAttachments.color[i].resource.Get());
        }
    }
    for (UINT u = 0u; u < resolvers.umaUavCount; ++u) {
        reg.MarkSourceWritten(resolvers.umaUavResources[u]);
    }
    for (UINT u = 0u; u < resolvers.aliasTwinWrittenSourceCount; ++u) {
        reg.MarkSourceWritten(resolvers.aliasTwinWrittenSources[u]);
    }
}

} // namespace

void SetTranslatedLiveStrideBufferHook(
    ID3D12Resource* (*acquireFn)(const ScarlettCommandList&) noexcept) noexcept
{
    g_liveStrideHook.acquire = acquireFn;
}

void GetTranslatedGraphicsSkipBreakdown(gfx::TranslatedGraphicsSkipBreakdown& out) noexcept
{
    out = {};
    out.recording = g_translatedGfxSkipBreakdown.recording.load(std::memory_order_relaxed);
    out.pendingCustom = g_translatedGfxSkipBreakdown.pendingCustom.load(std::memory_order_relaxed);
    out.constant = g_translatedGfxSkipBreakdown.constant.load(std::memory_order_relaxed);
    out.heaps = g_translatedGfxSkipBreakdown.heaps.load(std::memory_order_relaxed);
    out.providerNoPlan = g_translatedGfxSkipBreakdown.providerNoPlan.load(std::memory_order_relaxed);
    out.providerRtv = g_translatedGfxSkipBreakdown.providerRtv.load(std::memory_order_relaxed);
    out.providerDsv = g_translatedGfxSkipBreakdown.providerDsv.load(std::memory_order_relaxed);
    out.providerStride = g_translatedGfxSkipBreakdown.providerStride.load(std::memory_order_relaxed);
    out.providerOther = g_translatedGfxSkipBreakdown.providerOther.load(std::memory_order_relaxed);
    out.topology = g_translatedGfxSkipBreakdown.topology.load(std::memory_order_relaxed);
    out.iaStage = g_translatedGfxSkipBreakdown.iaStage.load(std::memory_order_relaxed);
    out.strides = g_translatedGfxSkipBreakdown.strides.load(std::memory_order_relaxed);
    out.lifetime = g_translatedGfxSkipBreakdown.lifetime.load(std::memory_order_relaxed);
    out.bridgeInvalid = g_translatedGfxCounters.skipInvalidDraw.load(std::memory_order_relaxed);
    out.bridgeHeap = g_translatedGfxCounters.skipHeapNotBound.load(std::memory_order_relaxed);
    out.bridgeTable = g_translatedGfxCounters.skipUnboundTable.load(std::memory_order_relaxed);
    out.bridgeRootVa = g_translatedGfxCounters.skipUnbackedRootVa.load(std::memory_order_relaxed);
}

void GetTranslatedGraphicsTelemetrySnapshot(
    UINT64& execIndexed, UINT64& execInstanced, UINT64& execMesh, UINT64& skipped, UINT64& noOverlay) noexcept
{
    execIndexed = g_translatedGfxCounters.execDrawIndexed.load(std::memory_order_relaxed);
    execInstanced = g_translatedGfxCounters.execDrawInstanced.load(std::memory_order_relaxed);
    execMesh = g_translatedGfxCounters.execDispatchMesh.load(std::memory_order_relaxed);
    noOverlay = g_translatedGfxNoOverlay.load(std::memory_order_relaxed);
    gfx::TranslatedGraphicsSkipBreakdown breakdown{};
    GetTranslatedGraphicsSkipBreakdown(breakdown);
    skipped = breakdown.Total();
}

void GetTranslatedIndirectTelemetrySnapshot(
    UINT64& indDraw, UINT64& indIdx, UINT64& indDisp, UINT64& indMesh, UINT64& indSkip) noexcept
{
    indDraw = g_translatedIndirectCounters.execDraw.load(std::memory_order_relaxed);
    indIdx = g_translatedIndirectCounters.execIndexed.load(std::memory_order_relaxed);
    indDisp = g_translatedIndirectCounters.execDispatch.load(std::memory_order_relaxed);
    indMesh = g_translatedIndirectCounters.execDispatchMesh.load(std::memory_order_relaxed);
    indSkip = g_translatedIndirectCounters.skipped.load(std::memory_order_relaxed);
}

void GetTranslatedGfxTableResolveErrorCounts(UINT64& outOom, UINT64& outInv) noexcept
{
    outOom = g_gfxTableResolveOom.load(std::memory_order_relaxed);
    outInv = g_gfxTableResolveInv.load(std::memory_order_relaxed);
}

void InvalidateTranslatedGfxOmState(const ScarlettCommandList* list) noexcept
{
    g_translatedGfxBindFilter.InvalidateOm(list);
}

void FormatTranslatedIndirectSkipSummary(char* outBuf, size_t outBufBytes) noexcept
{
    if (!outBuf || outBufBytes == 0u) {
        return;
    }
    const auto& s = g_translatedIndirectSkipBreakdown;
    const UINT64 total = g_translatedIndirectCounters.skipped.load(std::memory_order_relaxed);
    const int written = std::snprintf(
        outBuf, outBufBytes,
        "total=%llu null=%llu sig=%llu rarg=%llu kind=%llu sz=%llu nsig=%llu arg=%llu cnt=%llu "
        "cPso=%llu gPso=%llu gNoOv=%llu gPol=%llu gPend=%llu gCst=%llu gHeap=%llu gSt=%llu clamp=%llu "
        "exec=%llu(cs=%llu d=%llu i=%llu m=%llu tOom=%llu) "
        "clampBatch(open=%llu add=%llu sng=%llu sng1=%llu csOpen=%llu csAdd=%llu win=%llu)",
        static_cast<unsigned long long>(total),
        static_cast<unsigned long long>(s.closedOrNull.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.noSigMeta.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.rootArgsOrStride.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.badKindOrPayload.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.sizeLimit.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.noNativeSig.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.argResolve.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.countResolve.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.computeNoPso.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.gfxNoPso.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.gfxNoOverlay.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.gfxPolicyOrRoot.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.gfxPending.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.gfxConst.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.gfxHeap.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.gfxState.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.clampFail.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.execFail.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.execFailCompute.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.execFailGfxDraw.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.execFailGfxIndexed.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.execFailGfxMesh.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.execFailGfxTableOom.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.batchOpens.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.batchAppends.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.singleClamps.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.singleFastClamps.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.computeBatchOpens.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.computeBatchAppends.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.windowCacheHits.load(std::memory_order_relaxed)));
    if (written < 0) {
        outBuf[0] = '\0';
    }
}

void FormatTranslatedRtvMismatchSummary(char* outBuf, size_t outBufSize) noexcept
{
    if (!outBuf || outBufSize == 0u) {
        return;
    }
    outBuf[0] = '\0';
    const auto appendDiagLine = [&](size_t usedLen) noexcept {
        if (usedLen + 1u >= outBufSize) {
            return;
        }
        const auto twinStats = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().GetStats();
        (void)std::snprintf(
            outBuf + usedLen, outBufSize - usedLen,
            "\n[pc_compat][translated_3d_diag] aliasTwinCreated=%llu aliasTwinCopied=%llu "
            "aliasTwinSkippedClean=%llu cPsoMock=%llu(null=%llu pend=%llu drop=%llu unreg=%llu fail=%llu) "
            "cPsoNoPlan=%llu gNoOvPending=%llu gNoOvFailed=%llu(noSlot=%llu noLazy=%llu) "
            "rootSrvCache(hit=%llu miss=%llu bias=%llu)",
            static_cast<unsigned long long>(twinStats.created),
            static_cast<unsigned long long>(twinStats.copied),
            static_cast<unsigned long long>(twinStats.skippedClean),
            static_cast<unsigned long long>(g_translated3DDiag.cPsoMock.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_translated3DDiag.cPsoMockNull.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_translated3DDiag.cPsoMockPending.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_translated3DDiag.cPsoMockDrop.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_translated3DDiag.cPsoMockUnreg.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_translated3DDiag.cPsoMockFail.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_translated3DDiag.cPsoNoPlan.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_translated3DDiag.gNoOvPending.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_translated3DDiag.gNoOvFailed.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_translated3DDiag.gNoOvNoSlot.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_translated3DDiag.gNoOvSlotNoLazy.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_translated3DDiag.rootSrvCacheHit.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_translated3DDiag.rootSrvCacheMiss.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_translated3DDiag.rootSrvBiased.load(std::memory_order_relaxed)));
        if (g_translated3DDiag.cPsoMockUnreg.load(std::memory_order_relaxed) != 0ull) {
            const size_t curLen = std::strlen(outBuf);
            if (curLen + 32u < outBufSize) {
                std::array<UnregComputePsoTracker::Slot, UnregComputePsoTracker::kCapacity> unregSnap{};
                size_t unregCount = 0u;
                {
                    const std::lock_guard<std::mutex> lock(g_unregComputePsoTracker.mutex);
                    unregCount = g_unregComputePsoTracker.count;
                    for (size_t i = 0u; i < unregCount; ++i) {
                        unregSnap[i] = g_unregComputePsoTracker.slots[i];
                    }
                }
                size_t pos = curLen;
                int wrote = std::snprintf(
                    outBuf + pos, outBufSize - pos, " cPsoUnregUnique=%zu[", unregCount);
                if (wrote > 0 && static_cast<size_t>(wrote) < outBufSize - pos) {
                    pos += static_cast<size_t>(wrote);
                    const size_t emitCount = (std::min)(unregCount, size_t{6u});
                    for (size_t i = 0u; i < emitCount && pos + 24u < outBufSize; ++i) {
                        char h8[17] = "nohash";
                        if (unregSnap[i].hasHash) {
                            for (size_t b = 0u; b < 8u; ++b) {
                                (void)std::snprintf(
                                    h8 + b * 2u, 3u, "%02x", static_cast<unsigned>(unregSnap[i].shaderHash[b]));
                            }
                        }
                        wrote = std::snprintf(
                            outBuf + pos, outBufSize - pos, "%s%s:%llu",
                            i == 0u ? "" : ",", h8, static_cast<unsigned long long>(unregSnap[i].hits));
                        if (wrote <= 0 || static_cast<size_t>(wrote) >= outBufSize - pos) {
                            break;
                        }
                        pos += static_cast<size_t>(wrote);
                    }
                    if (pos + 2u < outBufSize) {
                        outBuf[pos++] = ']';
                        outBuf[pos] = '\0';
                    }
                }
            }
        }
    };
    auto& ring = GetTranslatedRtvMismatchRing();
    std::array<TranslatedRtvMismatchEntry, TranslatedRtvMismatchRing::kCapacity> snapshot{};
    size_t count = 0u;
    UINT64 total = 0ull;
    {
        const std::lock_guard<std::mutex> lock(ring.mutex);
        count = ring.count;
        total = ring.totalMismatches;
        for (size_t i = 0u; i < count; ++i) {
            snapshot[i] = ring.entries[i];
        }
    }
    if (total == 0ull || count == 0u) {
        const int head0 = std::snprintf(outBuf, outBufSize, "total=0");
        if (head0 > 0) {
            const size_t used0 = (static_cast<size_t>(head0) < outBufSize)
                ? static_cast<size_t>(head0)
                : (outBufSize - 1u);
            appendDiagLine(used0);
        }
        return;
    }
    const int head = std::snprintf(
        outBuf, outBufSize, "total=%llu distinct=%zu",
        static_cast<unsigned long long>(total), count);
    if (head <= 0) {
        outBuf[0] = '\0';
        return;
    }
    size_t used = (static_cast<size_t>(head) < outBufSize) ? static_cast<size_t>(head) : (outBufSize - 1u);
    const size_t mismatchCap = (outBufSize > 340u) ? (outBufSize - 300u) : outBufSize;
    for (size_t i = 0u; i < count && used + 1u < mismatchCap; ++i) {
        const auto& e = snapshot[i];
        const int written = std::snprintf(
            outBuf + used, mismatchCap - used,
            " #%zu(s=%u b=%u p=%u bc=%u pc=%u r=%u h=%u db=%u dp=%u pso=%02X%02X%02X%02X n=%llu)",
            i,
            e.slot,
            e.boundFmt,
            e.planFmt,
            e.boundCount,
            e.planCount,
            e.hasRes ? 1u : 0u,
            e.hasHandle ? 1u : 0u,
            e.dsvBoundFmt,
            e.dsvPlanFmt,
            static_cast<UINT>(e.psoPrefix[0]),
            static_cast<UINT>(e.psoPrefix[1]),
            static_cast<UINT>(e.psoPrefix[2]),
            static_cast<UINT>(e.psoPrefix[3]),
            static_cast<unsigned long long>(e.hits));
        if (written <= 0) {
            break;
        }
        const size_t step = static_cast<size_t>(written);
        used = (used + step < mismatchCap) ? (used + step) : (mismatchCap - 1u);
    }
    appendDiagLine(used);
}

void ScarlettCommandList::FinalizeTranslatedIndirectScratch() noexcept
{
    if (desktop && !closed) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop.Get());
    }
    if (desktop) {
        pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().OnCommandListClosing(
            desktop.Get(), recordingGeneration);
    }
    g_translatedGfxBindFilter.Invalidate(this);
    if (!desktop || closed || !indirectClampPass || !indirectClampScratch ||
        !indirectClampScratch->IsValid()) {
        return;
    }
    if (indirectClampScratch->NeedsFinalizeToCommon()) {
        indirectClampPass->FinalizeListToCommon(desktop.Get(), *indirectClampScratch);
    }
}

bool ScarlettCommandList::TryRecordTranslatedGraphics(const TranslatedGraphicsCommand& command) noexcept
{
    const auto& binding = graphicsRecording.Active();
    if (!graphicsPipelineIdentity || !binding) {
        return false;
    }
    ID3D12PipelineState* targetPso = nullptr;
    ID3D12RootSignature* targetRoot = nullptr;
    const cache::TranslatedGraphicsPlan* targetPlan = nullptr;
    bool rectListExpandedByGs = false;
    const auto* overlay = SelectTranslatedOverlay(*this, *binding);
    if (overlay && overlay->pipeline && overlay->root && overlay->plan) {
        targetPso = overlay->pipeline.Get();
        targetRoot = overlay->root.Get();
        targetPlan = overlay->plan.get();
        rectListExpandedByGs = overlay->isRectListVariant;
    } else if (binding->translatedPlan && binding->pipeline && binding->root) {
        targetPso = binding->pipeline.Get();
        targetRoot = binding->root.Get();
        targetPlan = binding->translatedPlan.get();
    }
    if (!targetPso || !targetRoot || !targetPlan) {
        if (!targetPso) {
            (void)binding->translatedOverlay.TriggerLazyCompile();
            overlay = SelectTranslatedOverlay(*this, *binding);
            if (!overlay) {
                TryBoundedWaitForPendingGraphicsOverlay(*binding);
                overlay = SelectTranslatedOverlay(*this, *binding);
            }
            if (overlay && overlay->pipeline && overlay->root && overlay->plan) {
                targetPso = overlay->pipeline.Get();
                targetRoot = overlay->root.Get();
                targetPlan = overlay->plan.get();
                rectListExpandedByGs = overlay->isRectListVariant;
            }
        }
    }
    if (!targetPso || !targetRoot || !targetPlan) {
        if (desktop) {
            pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop.Get());
        }
        g_translatedGfxBindFilter.InvalidateStreak(this);
        g_translatedGfxNoOverlay.fetch_add(1ull, std::memory_order_relaxed);
        RecordGfxNoOverlayDiag(*binding);
        return false;
    }
    const auto skip = [&](TraceKind kind, SkipBucket bucket, const char* reason, UINT64 a = 0, UINT64 b = 0) {
        if (desktop) {
            pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop.Get());
        }
        g_translatedGfxBindFilter.InvalidateStreak(this);
        RecordPreSkip(bucket);
        TraceResult(*this, command, kind, reason, a, b);
        return false;
    };
    const auto& plan = *targetPlan;
    const bool mesh = command.operation == TranslatedGraphicsOperation::DispatchMesh;
    {
        UINT64 mismatchFlags = 0ull;
        if (closed) mismatchFlags |= (1ull << 0u);
        if (FAILED(recordingStatus)) mismatchFlags |= (1ull << 1u);
        if (lastPipelineWasCompute) mismatchFlags |= (1ull << 2u);
        if (mesh != plan.hasMs) mismatchFlags |= (1ull << 3u);
        if (!desktop || desktop->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) mismatchFlags |= (1ull << 4u);
        if (FAILED(pipeline_binding::detail::ValidateVtableRecording(stream))) mismatchFlags |= (1ull << 5u);
        if (!binding->titleRoot || binding->titleRoot != lastBoundTitleRoot) mismatchFlags |= (1ull << 6u);
        if (mismatchFlags != 0ull) {
            return skip(TraceKind::Recording, SkipBucket::Recording, "skip=list-or-pso-root-mismatch",
                        mismatchFlags, static_cast<UINT64>(plan.hasMs ? 1u : 0u));
        }
    }
    const bool usingBuiltin = (translatedGraphicsStateProvider == nullptr);
    if (!usingBuiltin) {
        UINT slot = 0;
        UINT dword = 0;
        if (FindMissingConstant(*this, mesh ? plan.ms : plan.vs, slot, dword) ||
            (plan.hasPs && FindMissingConstant(*this, plan.ps, slot, dword))) {
            return skip(TraceKind::Constant, SkipBucket::Constant,
                        "skip=unwritten-root-constant (slot,dword)", slot, dword);
        }
    }
    if (!descriptors || activeDesktopDescriptorHeapCount < 1u) {
        return skip(TraceKind::Heaps, SkipBucket::Heaps, "skip=descriptor-heaps-required",
                    activeDesktopDescriptorHeapCount);
    }
    ID3D12DescriptorHeap* boundViewHeap = nullptr;
    ID3D12DescriptorHeap* boundSamplerHeap = nullptr;
    ResolveBoundDescriptorHeapsCached(*this, boundViewHeap, boundSamplerHeap);
    if (!boundViewHeap) {
        return skip(TraceKind::Heaps, SkipBucket::Heaps, "skip=view-heap-required",
                    activeDesktopDescriptorHeapCount);
    }
    ID3D12DescriptorHeap* fallbackSamplerHeap = nullptr;
    if (!boundSamplerHeap) {
        ComPtr<ID3D12Device> devHold;
        if (ID3D12Device* dev = ResolveDesktopDevice(*this, devHold)) {
            if (!(g_builtinScratch.fallbackSamplerHold &&
                  g_builtinScratch.fallbackSamplerList == this &&
                  g_builtinScratch.fallbackSamplerGen == recordingGeneration &&
                  g_builtinScratch.fallbackSamplerDev == dev)) {
                g_builtinScratch.fallbackSamplerHold = gfx::AcquireFallbackSamplerHeap(dev);
                g_builtinScratch.fallbackSamplerList = this;
                g_builtinScratch.fallbackSamplerGen = recordingGeneration;
                g_builtinScratch.fallbackSamplerDev = dev;
            }
            if (g_builtinScratch.fallbackSamplerHold && *g_builtinScratch.fallbackSamplerHold) {
                fallbackSamplerHeap = g_builtinScratch.fallbackSamplerHold->Get();
            }
        }
        if (!fallbackSamplerHeap) {
            return skip(TraceKind::Heaps, SkipBucket::Heaps, "skip=fallback-sampler-heap-unavailable",
                        activeDesktopDescriptorHeapCount);
        }
    }
    TranslatedGraphicsReadyState ready{};
    const char* reason = nullptr;
    const bool readyForDraw = usingBuiltin
        ? BuiltinTranslatedGraphicsStateProvider(*this, command, plan, boundViewHeap, ready, &reason)
        : translatedGraphicsStateProvider(*this, command, ready, &reason);
    if (!readyForDraw) {
        return skip(TraceKind::Publisher, ClassifyProviderSkipBucket(reason),
                    reason ? reason : "skip=publisher-state-unready",
                    clearAttachments.count,
                    static_cast<UINT64>(clearAttachments.depth.format));
    }
    const bool consolePoly = !mesh && IsConsolePolygonTopology(topology);
    const bool gpuRectList = !mesh && rectListExpandedByGs && gfx::IsXboxRectListTopology(topology);
    const bool cpuConsolePoly = consolePoly && !gpuRectList;
    if (!mesh && (ready.topology != topology || topology == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED)) {
        return skip(TraceKind::Recording, SkipBucket::Topology, "skip=title-ia-topology-unsupported",
                    static_cast<UINT>(topology), static_cast<UINT>(ready.topology));
    }
    if (cpuConsolePoly &&
        command.operation != TranslatedGraphicsOperation::DrawInstanced &&
        !(usingBuiltin && command.operation == TranslatedGraphicsOperation::DrawIndexed)) {
        return skip(TraceKind::Recording, SkipBucket::Topology, "skip=console-poly-indexed-unsupported",
                    static_cast<UINT>(topology), static_cast<UINT>(command.operation));
    }
    TranslatedGraphicsOperation effectiveOp = command.operation;
    UINT effectiveDrawX = command.x;
    UINT effectiveDrawZ = command.z;
    INT effectiveBaseVertex = command.baseVertex;
    if (usingBuiltin && !mesh) {
        UINT firstVb = 0u;
        UINT vbCount = 0u;
        if (!StageTranslatedVertexBuffers(*this, plan, g_builtinScratch.vbViews, firstVb, vbCount)) {
            return skip(TraceKind::Recording, SkipBucket::IaStage, "skip=builtin-vb-stage-failed");
        }
        if (cpuConsolePoly) {
            if (command.operation == TranslatedGraphicsOperation::DrawIndexed) {
                if (!TryExpandConsolePolygonIndexed(
                        *this, plan, topology, command.x, command.z, command.baseVertex,
                        g_builtinScratch.vbViews, firstVb, vbCount,
                        ready.indexBuffer, effectiveOp, effectiveDrawX, effectiveDrawZ, effectiveBaseVertex)) {
                    return skip(TraceKind::Recording, SkipBucket::Topology,
                                "skip=console-poly-indexed-expand-failed",
                                static_cast<UINT>(topology), command.x);
                }
            } else if (!HasPerVertexInputElements(plan)) {
                D3D12_INDEX_BUFFER_VIEW synthIb{};
                UINT synthIndexCount = 0u;
                INT synthBaseVertex = 0;
                if (TryBuildSvVertexIdConsolePolyIndexBuffer(
                        *this, plan, topology, command.x, command.y, command.z,
                        synthIb, synthIndexCount, synthBaseVertex)) {
                    ready.indexBuffer = synthIb;
                    effectiveOp = TranslatedGraphicsOperation::DrawIndexed;
                    effectiveDrawX = synthIndexCount;
                    effectiveDrawZ = 0u;
                    effectiveBaseVertex = synthBaseVertex;
                }
            } else {
                if (!TryExpandConsolePolygonVertexBuffers(
                        *this, plan, topology, command.x, command.z,
                        g_builtinScratch.vbViews, firstVb, vbCount,
                        effectiveDrawX, effectiveDrawZ)) {
                    return skip(TraceKind::Recording, SkipBucket::Topology, "skip=console-poly-expand-failed",
                                static_cast<UINT>(topology), command.x);
                }
            }
            ready.topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        }
        ready.firstVertexBufferSlot = firstVb;
        ready.vertexBuffers = vbCount
            ? std::span<const D3D12_VERTEX_BUFFER_VIEW>(g_builtinScratch.vbViews.data() + firstVb, vbCount)
            : std::span<const D3D12_VERTEX_BUFFER_VIEW>{};
        if (!cpuConsolePoly && command.operation == TranslatedGraphicsOperation::DrawIndexed) {
            if (!StageTranslatedIndexBuffer(*this, ready.indexBuffer)) {
                return skip(TraceKind::Recording, SkipBucket::IaStage, "skip=builtin-ib-stage-failed");
            }
        }
    } else if (cpuConsolePoly) {
        if (!ready.vertexBuffers.empty()) {
            return skip(TraceKind::Recording, SkipBucket::Topology, "skip=console-poly-external-vb-unsupported",
                        static_cast<UINT>(topology), ready.vertexBuffers.size());
        }
        ready.topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    }

    TranslatedResolvers resolvers{
        *this,
        ready,
        nullptr,
        plan
    };
    resolvers.boundViewHeap = boundViewHeap;
    gfx::TranslatedDrawContext ctx{};
    ctx.cmdList = desktop.Get();
    ctx.desktopPso = targetPso;
    ctx.translatedRoot = targetRoot;
    ctx.plan = &plan;
    ctx.constants = &stagedGraphicsRootConstants;
    ctx.tables = translatedGraphicsTables;
    ctx.resolveTable = ResolveTable;
    ctx.resolveTableEx = ResolveTableEx;
    ctx.tableContext = &resolvers;
    ctx.resolveRootIndexedTable = ResolveRootIndexedTable;
    ctx.rootIndexedTableContext = &resolvers;
    ctx.rootDescriptors = translatedGraphicsRootDescriptors;
    ctx.resolveRootVa = ResolveRootVa;
    ctx.makeBoundedRootViewEx = &MakeBoundedRootView;
    ctx.rootVaContext = &resolvers;
    ctx.resolveTableViewTitleVa = &ResolveGraphicsTableViewTitleVa;
    ctx.tableViewVaContext = this;
    ctx.refreshBindlessHeapBuffers = &RefreshGraphicsBindlessHeapBuffers;
    ctx.bindlessHeapContext = &resolvers;
    ctx.viewHeap = boundViewHeap;
    ctx.samplerHeap = boundSamplerHeap;
    ctx.fallbackSamplerHeap = fallbackSamplerHeap;
    // The publisher has certified the complete shader-accessible range.
    ctx.heapContentsReady = true;
    ctx.rawViewsBase = ready.rawViewsBase;
    ctx.topology = ready.topology;
    ctx.firstVertexBufferSlot = ready.firstVertexBufferSlot;
    ctx.vertexBuffers = ready.vertexBuffers;
    ctx.indexBuffer = ready.indexBuffer;
    ctx.allowZeroDefaultConstants = true;
    ctx.rectListExpandedByGs = gpuRectList;
    ctx.bvhEmpty =
        !(bvhRaytracingActive && translatedPageDirectory &&
          translatedPageDirectory->HasPopulatedBackingFast());
    if (plan.memory.Required() && translatedPageDirectory && boundViewHeap && descriptors) {
        if (EnsureHeapRegisteredWithPageDirectory(
                translatedPageDirectory.get(), descriptors.get(), boundViewHeap)) {
            pc_compat::ScarlettTranslatedPageDirectory::DispatchPrepareRequest memReq{};
            memReq.cmdList = desktop.Get();
            memReq.listType = desktop->GetType();
            memReq.visibleHeap = boundViewHeap;
            memReq.transferKeepAlive = &transferResources;
            memReq.frameIndex = CurrentTranslatedFrameIndex(*this);
            memReq.inoutDirectoryState = &slotMemoryDirectoryState;
            ctx.pageDirectory = translatedPageDirectory->PrepareForDispatch(memReq);
            if (ctx.pageDirectory.ready) {
                if (ID3D12Resource* dirRes = translatedPageDirectory->DirectoryGpuResourceForTesting()) {
                    (void)RetainResource(*this, dirRes);
                }
                if (ID3D12Resource* faultRes = translatedPageDirectory->FaultResourceForTesting()) {
                    (void)RetainResource(*this, faultRes);
                }
                slotMemoryUsedInList = true;
            }
        }
    }
    if (ready.strideBuffer) {
        constexpr UINT64 strideBytes = UINT64{gfx::kStrideDwords} * sizeof(UINT);
        if (!ValidateStrideBufferCached(*this, ready.strideBuffer, ctx.strideBufferVa, ctx.strideBufferBytes)) {
            return skip(TraceKind::Strides, SkipBucket::Strides, "skip=published-stride-buffer-invalid",
                        ctx.strideBufferBytes, strideBytes);
        }
    }

    ComPtr<ID3D12GraphicsCommandList6> list6;
    if (mesh && FAILED(desktop.As(&list6))) {
        return skip(TraceKind::Recording, SkipBucket::Recording, "skip=desktop-mesh-command-list-unavailable");
    }
    if (dynamicTableLeasesGeneration != recordingGeneration) {
        dynamicTableLeases.clear();
        dynamicTableLeasesGeneration = recordingGeneration;
    }
    const size_t retainedBefore = transferResources.size();
    const size_t heapsBefore = boundDescriptorHeaps.size();
    const size_t leasesBefore = dynamicTableLeases.size();
    const bool retained = (!ready.strideBuffer || RetainResource(*this, ready.strideBuffer)) &&
        std::all_of(ready.resources.begin(), ready.resources.end(), [&](auto* resource) {
            return RetainResource(*this, resource);
        });
    bool attachmentsRetained = true;
    if (retained && usingBuiltin) {
        const UINT bindRtvCount = (std::min)(
            (std::min)(clearAttachments.count, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)),
            EffectivePlanRtvCount(plan));
        for (UINT i = 0u; i < bindRtvCount; ++i) {
            if (clearAttachments.color[i].resource &&
                !RetainResource(*this, clearAttachments.color[i].resource.Get())) {
                attachmentsRetained = false;
                break;
            }
        }
        if (attachmentsRetained && plan.dsvFormat != DXGI_FORMAT_UNKNOWN &&
            clearAttachments.depth.resource &&
            !RetainResource(*this, clearAttachments.depth.resource.Get())) {
            attachmentsRetained = false;
        }
    }
    bool heapRetained = true;
    if (retained && attachmentsRetained) {
        try {
            auto retainHeap = [&](ID3D12DescriptorHeap* heap) {
                if (!heap) {
                    return;
                }
                const auto same = [heap](const ComPtr<ID3D12DescriptorHeap>& h) {
                    return h.Get() == heap;
                };
                if (std::none_of(boundDescriptorHeaps.begin(), boundDescriptorHeaps.end(), same)) {
                    boundDescriptorHeaps.emplace_back(heap);
                }
            };
            retainHeap(boundViewHeap);
            retainHeap(boundSamplerHeap);
            retainHeap(fallbackSamplerHeap);
        } catch (...) {
            heapRetained = false;
        }
    }
    if (!retained || !attachmentsRetained || !heapRetained) {
        transferResources.resize(retainedBefore);
        boundDescriptorHeaps.resize(heapsBefore);
        dynamicTableLeases.resize(leasesBefore);
        return skip(TraceKind::Lifetime, SkipBucket::Lifetime, "skip=resource-retention-failed");
    }

    std::array<D3D12_RESOURCE_BARRIER, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1u> postBarriers{};
    UINT barrierCount = 0u;
    if (usingBuiltin) {
        barrierCount = BindTranslatedOutputAndRasterState(*this, plan, postBarriers);
    }
    resolvers.activePostBarriers = postBarriers.data();
    resolvers.activePostBarrierCount = barrierCount;

    bool recorded = false;
    switch (effectiveOp) {
    case TranslatedGraphicsOperation::DrawIndexed:
        recorded = gfx::TryRecordTranslatedDrawIndexed(ctx, effectiveDrawX, command.y, effectiveDrawZ,
            effectiveBaseVertex, command.startInstance, g_translatedGfxCounters, &reason);
        break;
    case TranslatedGraphicsOperation::DrawInstanced:
        recorded = gfx::TryRecordTranslatedDrawInstanced(ctx, effectiveDrawX, command.y, effectiveDrawZ,
            command.startInstance, g_translatedGfxCounters, &reason);
        break;
    case TranslatedGraphicsOperation::DispatchMesh:
        recorded = gfx::TryRecordTranslatedDispatchMesh(
            list6.Get(), ctx, command.x, command.y, command.z, g_translatedGfxCounters, &reason);
        break;
    }
    if (recorded) {
        UINT64 psLo = 0ull;
        if (plan.hasPs) {
            std::memcpy(&psLo, plan.psSha256.data(), sizeof(psLo));
        }
        PushRecentOpTrace(
            mesh ? 5u : 3u,
            plan.primarySha256.data(),
            effectiveDrawX,
            command.y,
            effectiveDrawZ,
            psLo,
            static_cast<UINT8>(plan.featureMask & 0xFFu));
    }
    const bool copiedBack = FinishUavShadowPostSyncForDraw(
        desktop.Get(), descriptors.get(), recorded, resolvers);
    EmitMergedPostDrawBarriers(desktop.Get(), recorded, resolvers, postBarriers.data(), barrierCount);
    const bool planHasRootUav = std::any_of(
        plan.rootDescriptors.begin(), plan.rootDescriptors.end(),
        [](const auto& rd) noexcept {
            return rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV;
        });
    const bool planUsesSlotMemory = (plan.featureMask & cache::kFeatSlotMemory) != 0u;
    if (recorded && (resolvers.umaUavCount > 0u || copiedBack || planHasRootUav ||
                     resolvers.recordedUmaUploads || planUsesSlotMemory)) {
        ++g_translatedGfxBindFilter.indirectWindowEpoch;
        if (indirectClampScratch) {
            indirectClampScratch->CloseLiveBatch();
        }
    }
    if (recorded) {
        MarkCrossFormatAliasSourcesAfterGfxDraw(*this, plan, resolvers);
    }
    if (!recorded) {
        // Return any deferred RT/DS states to COMMON before falling back to non-translated paths.
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop.Get());
        g_translatedGfxBindFilter.InvalidateStreak(this);
        if (!usingBuiltin && !resolvers.recordedUmaUploads && !resolvers.recordedUavShadowSync && barrierCount == 0u) {
            transferResources.resize(retainedBefore);
        }
        boundDescriptorHeaps.resize(heapsBefore);
        dynamicTableLeases.resize(leasesBefore);
        TraceResult(*this, command, TraceKind::Bridge, reason ? reason : "skip=bridge-rejected",
                    resolvers.lastTitleHandle, resolvers.lastTitleVa);
        return false;
    }

    CommitResolvedTableLeasesToCache(*this, resolvers);

    // The bridge binds the registered root with translated arguments. Keep
    // legacy title-root updates from writing directly into that layout.
    activeDesktopGraphicsRoot = targetRoot;
    desktopGraphicsRootClobbered = true;
    g_translatedGfxBindFilter.MarkStreakCommitted(*this, targetRoot);
    computeRecording.InvalidateDesktopPipeline();
    RecordTranslatedFrameDrawCounters(*this, mesh);
    if (TraceTranslatedGfxDrawsEnabled()) {
        static std::atomic<UINT64> s_recordedDrawTraceCount{0ull};
        if (s_recordedDrawTraceCount.load(std::memory_order_relaxed) < 16ull) {
            const UINT64 sample = s_recordedDrawTraceCount.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            if (sample <= 16ull) {
                const DWORD savedErr = GetLastError();
                const auto& rt0Att = clearAttachments.color[0];
                ID3D12Resource* rt0Res = (clearAttachments.count > 0u) ? rt0Att.resource.Get() : nullptr;
                UINT64 rt0W = 0ull;
                UINT rt0H = 0u;
                if (rt0Res) {
                    const auto d = rt0Res->GetDesc();
                    const UINT mip = (rt0Att.mipSlice < 32u) ? rt0Att.mipSlice : 0u;
                    rt0W = (std::max)(UINT64{1}, d.Width >> mip);
                    rt0H = (std::max)(UINT{1}, d.Height >> mip);
                }
                const auto& dsvAtt = clearAttachments.depth;
                ID3D12Resource* dsvRes = dsvAtt.resource.Get();
                D3D12_VIEWPORT vp{};
                if (lastViewportCount > 0u) {
                    vp = lastViewports[0];
                } else if (hasLastViewport) {
                    vp = lastViewport;
                } else if (!(HasExplicitViewportBindField(*this) || g_translatedGfxBindFilter.hasViewportBind) &&
                           rt0W > 0ull && rt0H > 0u) {
                    vp = {0.0f, 0.0f, static_cast<float>(rt0W), static_cast<float>(rt0H), 0.0f, 1.0f};
                }
                D3D12_RECT sc{};
                if (lastScissorCount > 0u) {
                    sc = lastScissors[0];
                } else if (hasLastScissor) {
                    sc = lastScissor;
                } else if (!(HasExplicitScissorBindField(*this) || g_translatedGfxBindFilter.hasScissorBind) &&
                           rt0W > 0ull && rt0H > 0u) {
                    sc = {0, 0, static_cast<LONG>(rt0W), static_cast<LONG>(rt0H)};
                }
                UINT64 firstTitleHandle = 0ull;
                UINT firstResolvedIdx = 0u;
                UINT firstTableCount = 0u;
                if (resolvers.cachedTableCount > 0u) {
                    firstTitleHandle = resolvers.cachedTables[0].titleHandle;
                    firstResolvedIdx = resolvers.cachedTables[0].resolved.heapIndex;
                    firstTableCount = resolvers.cachedTables[0].tableCount;
                }
                char line[512]{};
                std::snprintf(
                    line, sizeof(line),
                    "[pc_compat][translated-gfx-draw] #%llu op=%u topo=%u->%u args=(%u,%u,%u) "
                    "rt0=(%p,%u,%llux%u) dsv=(%p,%u) vp=(%.1f,%.1f,%.1f,%.1f) "
                    "sc=(%ld,%ld,%ld,%ld) vbCount=%zu firstTable=(0x%llX,%u,%u) pso=%02X%02X%02X%02X",
                    static_cast<unsigned long long>(sample),
                    static_cast<UINT>(command.operation),
                    static_cast<UINT>(topology),
                    static_cast<UINT>(ready.topology),
                    mesh ? command.x : effectiveDrawX,
                    command.y,
                    mesh ? command.z : effectiveDrawZ,
                    static_cast<const void*>(rt0Res),
                    static_cast<UINT>(rt0Res ? rt0Att.format : DXGI_FORMAT_UNKNOWN),
                    static_cast<unsigned long long>(rt0W),
                    rt0H,
                    static_cast<const void*>(dsvRes),
                    static_cast<UINT>(dsvRes ? dsvAtt.format : DXGI_FORMAT_UNKNOWN),
                    static_cast<double>(vp.TopLeftX),
                    static_cast<double>(vp.TopLeftY),
                    static_cast<double>(vp.Width),
                    static_cast<double>(vp.Height),
                    sc.left, sc.top, sc.right, sc.bottom,
                    ready.vertexBuffers.size(),
                    static_cast<unsigned long long>(firstTitleHandle),
                    firstResolvedIdx,
                    firstTableCount,
                    static_cast<UINT>(plan.primarySha256[0]),
                    static_cast<UINT>(plan.primarySha256[1]),
                    static_cast<UINT>(plan.primarySha256[2]),
                    static_cast<UINT>(plan.primarySha256[3]));
                OutputDebugStringA(line);
                SetLastError(savedErr);
            }
        }
    }
    return true;
}

template <typename T>
bool HasIndirectIaArgsField(const T& meta) noexcept
{
    if constexpr (requires { meta.hasIaArgs; }) {
        return meta.hasIaArgs;
    } else if constexpr (requires { meta.hasIaOnlyArgs; }) {
        return meta.hasIaOnlyArgs;
    } else {
        return false;
    }
}

bool ScarlettCommandList::TryRecordTranslatedExecuteIndirect(
    void* cmdSig, UINT maxCount, void* argBuffer, UINT64 argOffset,
    void* countBuffer, UINT64 countOffset) noexcept
{
    const auto skipIndirect = [&](IndirectSkipBucket bucket) noexcept -> bool {
        if (desktop) {
            pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop.Get());
        }
        g_translatedGfxBindFilter.InvalidateStreak(this);
        RecordIndirectSkip(bucket);
        return false;
    };
    if (closed || FAILED(recordingStatus) || !desktop || !cmdSig || !argBuffer || maxCount == 0u) {
        return skipIndirect(IndirectSkipBucket::ClosedOrNull);
    }
    CommandSignatureMeta sigMeta{};
    if (!LookupCommandSignatureMeta(
            static_cast<UINT64>(reinterpret_cast<UINT_PTR>(cmdSig)), sigMeta)) {
        return skipIndirect(IndirectSkipBucket::NoSigMeta);
    }
    // Reject multi-argument signatures (including indirect VERTEX_BUFFER_VIEW /
    // INDEX_BUFFER_VIEW / root arguments): their inline records hold raw untranslated
    // Xbox GPU VAs that would page-fault Desktop ExecuteIndirect.
    if (sigMeta.hasRootArgs ||
        sigMeta.numArguments != 1u ||
        HasIndirectIaArgsField(sigMeta) ||
        sigMeta.byteStride == 0u ||
        (sigMeta.byteStride & 3u) != 0u) {
        return skipIndirect(IndirectSkipBucket::RootArgsOrStride);
    }
    pc_compat::IndirectArgumentKind kind = pc_compat::IndirectArgumentKind::DrawIndexed;
    UINT payloadOffset = sigMeta.primaryArgumentByteOffset;
    bool kindKnown = false;
    if (sigMeta.isDrawInstanced ||
        sigMeta.primaryArgumentType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW)) {
        kind = pc_compat::IndirectArgumentKind::DrawInstanced;
        kindKnown = true;
    } else if (sigMeta.hasDrawIndexed ||
               sigMeta.primaryArgumentType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED)) {
        kind = pc_compat::IndirectArgumentKind::DrawIndexed;
        if (payloadOffset == 0u && sigMeta.drawIndexedByteOffset != 0u) {
            payloadOffset = sigMeta.drawIndexedByteOffset;
        }
        kindKnown = true;
    } else if (sigMeta.isDispatch || sigMeta.isXboxExtendedDispatch ||
               sigMeta.primaryArgumentType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH) ||
               sigMeta.primaryArgumentType == kXboxExtendedDispatchArgType) {
        kind = pc_compat::IndirectArgumentKind::Dispatch;
        kindKnown = true;
    } else if (sigMeta.isDispatchMesh ||
               sigMeta.primaryArgumentType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH)) {
        kind = pc_compat::IndirectArgumentKind::DispatchMesh;
        kindKnown = true;
    }
    const bool xboxMeshX = sigMeta.primaryArgumentType == kXboxDispatchMeshXArgType;
    const UINT payloadBytes = xboxMeshX ? pc_compat::ScarlettIndirectClampPass::kXboxMeshXArgumentBytes
        : pc_compat::ScarlettIndirectClampPass::PayloadSizeBytes(kind);
    if (!kindKnown || payloadBytes == 0u || (payloadOffset & 3u) != 0u ||
        payloadOffset > sigMeta.byteStride || payloadBytes > sigMeta.byteStride - payloadOffset) {
        return skipIndirect(IndirectSkipBucket::BadKindOrPayload);
    }
    ComPtr<ID3D12CommandSignature> nativeCmdSig;
    nativeCmdSig.Attach(TryUnwrapCommandSignatureRawSeh(cmdSig));
    if (!nativeCmdSig) {
        return skipIndirect(IndirectSkipBucket::NoNativeSig);
    }
    const bool hasCount = (countBuffer != nullptr);
    ResolvedIndirectBuffer resolvedArg{};
    if (!ResolveIndirectBufferResource(
            *this, argBuffer, argOffset, static_cast<UINT64>(sigMeta.byteStride), resolvedArg)) {
        return skipIndirect(IndirectSkipBucket::ArgResolve);
    }
    ResolvedIndirectBuffer resolvedCount{};
    if (hasCount &&
        !ResolveIndirectBufferResource(*this, countBuffer, countOffset, 4ull, resolvedCount)) {
        return skipIndirect(IndirectSkipBucket::CountResolve);
    }

    const UINT64 availRecords64 = resolvedArg.remainingBytes / static_cast<UINT64>(sigMeta.byteStride);
    const UINT64 countBytes = hasCount ? sizeof(UINT) : 0u;
    const UINT64 scratchCapRecords64 =
        (kMaxIndirectClampScratchBytes - countBytes) / sigMeta.byteStride;
    const UINT64 clampPassCapRecords64 =
        static_cast<UINT64>(pc_compat::ScarlettIndirectClampPass::kMaxRecordsPerCall);
    const UINT64 hardCapRecords64 = (std::min)(scratchCapRecords64, clampPassCapRecords64);
    if (availRecords64 == 0ull || hardCapRecords64 == 0ull) {
        return skipIndirect(IndirectSkipBucket::ArgResolve);
    }
    UINT64 totalRecords64 = static_cast<UINT64>(maxCount);
    if (hasCount) {
        const UINT64 safeCapRecords64 = (std::min)(availRecords64, hardCapRecords64);
        if (safeCapRecords64 == 0ull) {
            return skipIndirect(IndirectSkipBucket::ArgResolve);
        }
        if (totalRecords64 > safeCapRecords64) {
            totalRecords64 = safeCapRecords64;
        }
    } else {
        constexpr UINT64 kMaxNonCountedChunks = 16ull;
        const UINT64 maxChunkedRecords64 =
            (hardCapRecords64 <= UINT64_MAX / kMaxNonCountedChunks)
                ? (hardCapRecords64 * kMaxNonCountedChunks)
                : UINT64_MAX;
        totalRecords64 = (std::min)(totalRecords64, availRecords64);
        if (totalRecords64 > maxChunkedRecords64) {
            totalRecords64 = maxChunkedRecords64;
        }
    }
    if (totalRecords64 == 0ull) {
        return skipIndirect(IndirectSkipBucket::SizeLimit);
    }
    const UINT firstChunkMaxCount = static_cast<UINT>((std::min)(totalRecords64, hardCapRecords64));
    if (resolvedArg.didUmaSync || resolvedCount.didUmaSync) {
        if (indirectClampScratch) {
            if (resolvedArg.didUmaSync) {
                indirectClampScratch->InvalidateCachedWindowsForSource(resolvedArg.resource.Get());
            }
            if (resolvedCount.didUmaSync) {
                indirectClampScratch->InvalidateCachedWindowsForSource(resolvedCount.resource.Get());
            }
            indirectClampScratch->CloseLiveBatch();
        }
        ++g_translatedGfxBindFilter.indirectWindowEpoch;
        ++g_translatedGfxBindFilter.indirectUploadEpoch;
    }

    const D3D12_COMMAND_LIST_TYPE listType = desktop->GetType();
    const bool allInputsGpuImmutableUpload =
        resolvedArg.isUploadHeap && (!hasCount || resolvedCount.isUploadHeap);

    // Helper to clamp source arguments into device-local scratch using batched UAV +
    // scratch transitions inside ScarlettIndirectClampPass, conservatively coalescing
    // consecutive same-epoch indirect calls into an open live GPU batch when input
    // immutability or write-free lifetime is proven, and reusing contiguous
    // clamped windows for sequential max==1 non-counted calls.
    auto runClampPassChunk = [&](
        UINT64 chunkSrcOffset,
        UINT chunkRecords,
        bool allowSpeculativeWindow,
        bool allowLiveBatch,
        UINT64& outClampedOffset) noexcept -> bool {
        outClampedOffset = 0ull;
        const UINT clampFlags =
            pc_compat::ScarlettIndirectClampPass::kFlagPreserveRemainingAfterPoison |
            (xboxMeshX ? pc_compat::ScarlettIndirectClampPass::kFlagXboxMeshX : 0u) |
            (hasCount ? pc_compat::ScarlettIndirectClampPass::kFlagHasCountBuffer : 0u);
        const UINT meshCap = xboxMeshX ? ResolveMaxIndirectDispatchMeshGroups() : 0u;
        const bool allowWindowCache = allowSpeculativeWindow && !hasCount && chunkRecords == 1u;
        UINT64 clampEpoch = MakeIndirectWindowEpoch(*this);
        UINT clampRecords = chunkRecords;
        UINT clampStepBytes = sigMeta.byteStride;
        bool seededWindowTracker = false;
        if (allowWindowCache) {
            if (indirectClampScratch &&
                indirectClampScratch->IsValid() &&
                indirectClampScratch->RecordingGeneration() == recordingGeneration &&
                indirectClampScratch->TryLookupCachedWindow(
                    resolvedArg.resource.Get(),
                    chunkSrcOffset,
                    kind,
                    sigMeta.byteStride,
                    payloadOffset,
                    clampFlags,
                    meshCap,
                    clampEpoch,
                    outClampedOffset)) {
                if (indirectClampPass &&
                    RetainIndirectClampScratch(*this, *indirectClampPass, *indirectClampScratch)) {
                    g_translatedIndirectCounters.windowCacheHits.fetch_add(
                        1ull, std::memory_order_relaxed);
                    return true;
                }
                return false;
            }
            const UINT64 srcConsumed = chunkSrcOffset - resolvedArg.byteOffset;
            const UINT64 srcRemBytes = (srcConsumed <= resolvedArg.remainingBytes)
                ? (resolvedArg.remainingBytes - srcConsumed)
                : 0ull;
            const UINT64 srcRemRecords = srcRemBytes / static_cast<UINT64>(sigMeta.byteStride);
            const UINT maxWindowRecords = static_cast<UINT>(
                (std::min)(static_cast<UINT64>(128u), (std::min)(srcRemRecords, hardCapRecords64)));
            if (indirectClampScratch &&
                indirectClampScratch->IsValid() &&
                indirectClampScratch->RecordingGeneration() == recordingGeneration) {
                clampRecords = indirectClampScratch->RecommendSingleRecordWindow(
                    resolvedArg.resource.Get(),
                    chunkSrcOffset,
                    kind,
                    sigMeta.byteStride,
                    payloadOffset,
                    clampFlags,
                    meshCap,
                    clampEpoch,
                    maxWindowRecords,
                    &clampStepBytes);
                seededWindowTracker = true;
                if (clampRecords > 1u && clampStepBytes > sigMeta.byteStride) {
                    const UINT64 stepRemRecords =
                        srcRemBytes / static_cast<UINT64>(clampStepBytes);
                    const UINT maxStepRecords = static_cast<UINT>(
                        (std::min)(static_cast<UINT64>(128u), (std::min)(stepRemRecords, hardCapRecords64)));
                    if (maxStepRecords <= 1u) {
                        clampRecords = 1u;
                        clampStepBytes = sigMeta.byteStride;
                    } else if (clampRecords > maxStepRecords) {
                        clampRecords = maxStepRecords;
                    }
                }
            }
        }
        const UINT effectiveClampStride = (clampRecords > 1u) ? clampStepBytes : sigMeta.byteStride;
        const UINT64 clampArgBytes = static_cast<UINT64>(clampRecords) * effectiveClampStride;
        const UINT64 clampReqBytes64 = clampArgBytes + countBytes;
        if (clampReqBytes64 == 0ull ||
            clampReqBytes64 > static_cast<UINT64>(kMaxIndirectClampScratchBytes)) {
            return false;
        }
        // Refresh any argument range beyond the initial 64 KiB refresh performed in
        // ResolveIndirectBufferResource (e.g. multi-chunk or expanded ahead windows).
        if (resourceRegistry && resolvedArg.titleBaseVa != 0ull &&
            chunkSrcOffset <= UINT64_MAX - resolvedArg.titleBaseVa &&
            (chunkSrcOffset > resolvedArg.byteOffset || clampArgBytes > 65536ull)) {
            ComPtr<ID3D12Device> devHold;
            const auto refreshRes = RefreshRegisteredUmaBufferAtVa(
                MakeTranslatedBufRefreshCtx(*this, devHold, nullptr),
                resolvedArg.resource.Get(),
                resolvedArg.titleBaseVa + chunkSrcOffset,
                clampArgBytes);
            if (refreshRes.DidSync()) {
                if (indirectClampScratch) {
                    indirectClampScratch->InvalidateCachedWindowsForSource(resolvedArg.resource.Get());
                    indirectClampScratch->CloseLiveBatch();
                }
                ++g_translatedGfxBindFilter.indirectWindowEpoch;
                ++g_translatedGfxBindFilter.indirectUploadEpoch;
                clampEpoch = MakeIndirectWindowEpoch(*this);
            }
        }
        if (!RetainResource(*this, resolvedArg.resource.Get()) ||
            (hasCount && !RetainResource(*this, resolvedCount.resource.Get()))) {
            return false;
        }

        pc_compat::ScarlettIndirectClampPass::Options clampOpts{};
        clampOpts.kind = kind;
        clampOpts.strideBytes = effectiveClampStride;
        clampOpts.payloadOffsetBytes = payloadOffset;
        clampOpts.maxRecords = clampRecords;
        clampOpts.srcArgsOffsetBytes = chunkSrcOffset;
        clampOpts.dstArgsOffsetBytes = 0ull;
        clampOpts.flags = clampFlags;
        clampOpts.countOffsetBytes = hasCount ? resolvedCount.byteOffset : 0ull;
        clampOpts.writeCountToScratch = hasCount;
        clampOpts.syncSourceUavBeforeRead = true;
        clampOpts.aheadWindow = (allowWindowCache && clampRecords > 1u);
        clampOpts.clampWideDispatchAxis = (kind == pc_compat::IndirectArgumentKind::Dispatch);
        clampOpts.knownSource = pc_compat::ScarlettIndirectClampPass::KnownBufferInfo{
            resolvedArg.widthBytes,
            resolvedArg.gpuVa,
            resolvedArg.allowUav,
            resolvedArg.isUploadHeap,
            resolvedArg.gpuVa != 0ull && resolvedArg.widthBytes > 0ull
        };
        if (hasCount) {
            clampOpts.knownCount = pc_compat::ScarlettIndirectClampPass::KnownBufferInfo{
                resolvedCount.widthBytes,
                resolvedCount.gpuVa,
                resolvedCount.allowUav,
                resolvedCount.isUploadHeap,
                resolvedCount.gpuVa != 0ull && resolvedCount.widthBytes > 0ull
            };
        }
        if (kind == pc_compat::IndirectArgumentKind::DispatchMesh) {
            clampOpts.maxDispatchMeshGroups = meshCap;
        }

        std::array<ID3D12Resource*, pc_compat::scarlett_compute::ComputeCommandRecording::kMaxRootTables> clampRestore{};
        UINT clampRestoreCount = 0u;
        if (computeRecording.UmaPoolStateBeforeCopy(resolvedArg.resource.Get()) != D3D12_RESOURCE_STATE_COMMON) {
            clampRestore[clampRestoreCount++] = resolvedArg.resource.Get();
        }
        if (hasCount &&
            resolvedCount.resource.Get() != resolvedArg.resource.Get() &&
            computeRecording.UmaPoolStateBeforeCopy(resolvedCount.resource.Get()) != D3D12_RESOURCE_STATE_COMMON) {
            clampRestore[clampRestoreCount++] = resolvedCount.resource.Get();
        }

        const bool canUseLiveBatch =
            allowLiveBatch &&
            clampRecords > 0u &&
            clampRecords <= pc_compat::ScarlettIndirectClampPass::kMaxBatchTotalRecords;
        const UINT32 ownerTid = static_cast<UINT32>(GetCurrentThreadId());
        const UINT64 uploadEpoch = allInputsGpuImmutableUpload ? MakeIndirectUploadEpoch(*this) : 0ull;

        // Fast path: append to an already-open live batch in the exact same write/barrier
        // epoch with zero additional GPU dispatches or resource barriers.
        if (canUseLiveBatch &&
            clampRestoreCount == 0u &&
            indirectClampPass &&
            indirectClampScratch &&
            indirectClampScratch->HasOpenLiveBatch()) {
            const bool openIsGpuImmutable = indirectClampScratch->IsLiveBatchGpuImmutableInputsOnly();
            // UPLOAD-only open batches survive mutable-buffer barriers under uploadEpoch and
            // can only accept GPU-immutable UPLOAD jobs; mutable batches run under clampEpoch
            // (which tracks barriers/copies/targeted UAV writes) and safely accept both
            // graphics and compute jobs referencing the same bound input streams.
            const bool compatibleMutability = !openIsGpuImmutable || allInputsGpuImmutableUpload;
            const UINT64 appendEpoch = openIsGpuImmutable ? uploadEpoch : clampEpoch;
            const UINT reqBytes = static_cast<UINT>(clampReqBytes64);
            const UINT usedBytes = indirectClampScratch->UsedBytes();
            const UINT capBytes = indirectClampScratch->CapacityBytes();
            if (compatibleMutability && reqBytes <= capBytes && usedBytes <= (capBytes - reqBytes)) {
                pc_compat::ScarlettIndirectClampPass::BatchJob appendJob{};
                appendJob.source = resolvedArg.resource.Get();
                appendJob.count = hasCount ? resolvedCount.resource.Get() : nullptr;
                appendJob.options = clampOpts;
                appendJob.options.dstArgsOffsetBytes = static_cast<UINT64>(usedBytes);
                if (indirectClampScratch->CanAppendToLiveBatch(
                        appendEpoch, recordingGeneration, ownerTid, appendJob)) {
                    ID3D12Resource* const jobTableRes = indirectClampScratch->BatchJobTable();
                    if (RetainIndirectClampScratch(*this, *indirectClampPass, *indirectClampScratch) &&
                        RetainIndirectClampJobTable(*this, *indirectClampScratch, jobTableRes)) {
                        UINT64 reservedOffset = 0ull;
                        if (indirectClampScratch->TryReserveRange(reqBytes, reservedOffset)) {
                            appendJob.options.dstArgsOffsetBytes = reservedOffset;
                            if (SUCCEEDED(indirectClampPass->AppendLiveBatchJob(
                                    *indirectClampScratch,
                                    appendEpoch,
                                    recordingGeneration,
                                    ownerTid,
                                    appendJob))) {
                                outClampedOffset = reservedOffset;
                                g_translatedIndirectCounters.batchAppends.fetch_add(
                                    1ull, std::memory_order_relaxed);
                                if (kind == pc_compat::IndirectArgumentKind::Dispatch) {
                                    g_translatedIndirectCounters.computeBatchAppends.fetch_add(
                                        1ull, std::memory_order_relaxed);
                                }
                                if (allowWindowCache) {
                                    indirectClampScratch->RecordCachedWindow(
                                        resolvedArg.resource.Get(),
                                        chunkSrcOffset,
                                        outClampedOffset,
                                        clampRecords,
                                        kind,
                                        sigMeta.byteStride,
                                        payloadOffset,
                                        clampFlags,
                                        meshCap,
                                        clampEpoch,
                                        effectiveClampStride,
                                        resolvedArg.isUploadHeap);
                                }
                                return true;
                            }
                        }
                    }
                }
            }
            indirectClampScratch->CloseLiveBatch();
        } else if (indirectClampScratch && indirectClampScratch->HasOpenLiveBatch()) {
            indirectClampScratch->CloseLiveBatch();
        }

        if (!EnsureIndirectClampScratchAndReserve(*this, static_cast<UINT>(clampReqBytes64), outClampedOffset)) {
            return false;
        }
        if (allowWindowCache && !seededWindowTracker && indirectClampScratch) {
            (void)indirectClampScratch->RecommendSingleRecordWindow(
                resolvedArg.resource.Get(),
                chunkSrcOffset,
                kind,
                sigMeta.byteStride,
                payloadOffset,
                clampFlags,
                meshCap,
                clampEpoch,
                1u,
                &clampStepBytes);
        }

        clampOpts.dstArgsOffsetBytes = outClampedOffset;
        if (clampRestoreCount > 0u) {
            computeRecording.RestoreTranslatedUmaPoolBarriers(desktop.Get(), clampRestore, clampRestoreCount);
        }

        if (canUseLiveBatch) {
            ID3D12Resource* jobTableRes = nullptr;
            if (SUCCEEDED(indirectClampPass->PrepareLiveBatchTable(*indirectClampScratch, jobTableRes)) &&
                RetainIndirectClampJobTable(*this, *indirectClampScratch, jobTableRes)) {
                pc_compat::ScarlettIndirectClampPass::BatchJob firstJob{};
                firstJob.source = resolvedArg.resource.Get();
                firstJob.count = hasCount ? resolvedCount.resource.Get() : nullptr;
                firstJob.options = clampOpts;
                const UINT64 openEpoch = allInputsGpuImmutableUpload ? uploadEpoch : clampEpoch;
                const HRESULT openHr = indirectClampPass->OpenLiveBatch(
                    desktop.Get(),
                    *indirectClampScratch,
                    openEpoch,
                    recordingGeneration,
                    ownerTid,
                    nullptr,
                    0u,
                    firstJob);
                if (SUCCEEDED(openHr)) {
                    computeRecording.InvalidateDesktopPipeline();
                    g_translatedIndirectCounters.batchOpens.fetch_add(1ull, std::memory_order_relaxed);
                    if (kind == pc_compat::IndirectArgumentKind::Dispatch) {
                        g_translatedIndirectCounters.computeBatchOpens.fetch_add(
                            1ull, std::memory_order_relaxed);
                    }
                    if (allowWindowCache && indirectClampScratch) {
                        indirectClampScratch->RecordCachedWindow(
                            resolvedArg.resource.Get(),
                            chunkSrcOffset,
                            outClampedOffset,
                            clampRecords,
                            kind,
                            sigMeta.byteStride,
                            payloadOffset,
                            clampFlags,
                            meshCap,
                            clampEpoch,
                            effectiveClampStride,
                            resolvedArg.isUploadHeap);
                    }
                    return true;
                }
            }
        }

        const HRESULT clampHr = indirectClampPass->Record(
            desktop.Get(),
            *indirectClampScratch,
            resolvedArg.resource.Get(),
            hasCount ? resolvedCount.resource.Get() : nullptr,
            clampOpts);
        computeRecording.InvalidateDesktopPipeline();
        if (SUCCEEDED(clampHr)) {
            g_translatedIndirectCounters.singleClamps.fetch_add(1ull, std::memory_order_relaxed);
            if (clampRecords == 1u) {
                g_translatedIndirectCounters.singleFastClamps.fetch_add(
                    1ull, std::memory_order_relaxed);
            }
        }
        if (SUCCEEDED(clampHr) && allowWindowCache && indirectClampScratch) {
            indirectClampScratch->RecordCachedWindow(
                resolvedArg.resource.Get(),
                chunkSrcOffset,
                outClampedOffset,
                clampRecords,
                kind,
                sigMeta.byteStride,
                payloadOffset,
                clampFlags,
                meshCap,
                clampEpoch,
                effectiveClampStride,
                resolvedArg.isUploadHeap);
        }
        return SUCCEEDED(clampHr);
    };

    // -----------------------------------------------------------------------
    // Path 1: Indirect Compute Dispatch
    // -----------------------------------------------------------------------
    if (kind == pc_compat::IndirectArgumentKind::Dispatch) {
        const auto* activeComputePso = computeRecording.ActivePso().get();
        if (activeComputePso && (activeComputePso->dropOnly || activeComputePso->unavailableTranslation)) {
            g_translated3DDiag.cPsoMock.fetch_add(1ull, std::memory_order_relaxed);
            g_translated3DDiag.cPsoMockDrop.fetch_add(1ull, std::memory_order_relaxed);
            return skipIndirect(IndirectSkipBucket::ComputeNoPso);
        }
        const void* const curTitlePso = computeRecording.ActiveTitlePso();
        HRESULT lazyResolveHr = S_FALSE;
        bool attemptedLazyResolve = false;
        if ((!activeComputePso || activeComputePso->pendingTranslation || !activeComputePso->pipeline) &&
            curTitlePso != nullptr && computeRegistry) {
            if (auto latest = computeRegistry->Find(curTitlePso);
                latest && !latest->pendingTranslation && latest->pipeline) {
                computeRecording.BindComputePipeline(latest, curTitlePso);
                activeComputePso = computeRecording.ActivePso().get();
            } else {
                attemptedLazyResolve = true;
                if (auto mat = pc_compat::translated_shader_cache::LazyComputePsoRegistry::Global().ResolveOnBind(
                        curTitlePso,
                        !pc_compat::translated_shader_cache::LazyComputePsoAsyncOnMiss(),
                        nullptr,
                        &lazyResolveHr,
                        /*unregisterOnResolve=*/false)) {
                    if (SUCCEEDED(computeRegistry->AttachTranslatedOverlay(
                            curTitlePso, mat->pipeline.Get(), mat->rootSignature.Get(), mat->plan))) {
                        pc_compat::translated_shader_cache::LazyComputePsoRegistry::Global().Unregister(curTitlePso);
                    }
                    if (auto upgraded = computeRegistry->Find(curTitlePso)) {
                        computeRecording.BindComputePipeline(upgraded, curTitlePso);
                        activeComputePso = computeRecording.ActivePso().get();
                    }
                } else if (auto latestAfter = computeRegistry->Find(curTitlePso);
                           latestAfter && !latestAfter->pendingTranslation && latestAfter->pipeline) {
                    computeRecording.BindComputePipeline(latestAfter, curTitlePso);
                    activeComputePso = computeRecording.ActivePso().get();
                }
            }
        }
        if ((listType != D3D12_COMMAND_LIST_TYPE_DIRECT && listType != D3D12_COMMAND_LIST_TYPE_COMPUTE) ||
            !activeComputePso || activeComputePso->pendingTranslation || !activeComputePso->pipeline ||
            !activeComputePso->translatedPlan || !activeComputePso->translatedRoot) {
            if (!activeComputePso || activeComputePso->pendingTranslation || !activeComputePso->pipeline) {
                g_translated3DDiag.cPsoMock.fetch_add(1ull, std::memory_order_relaxed);
                if (!activeComputePso || !curTitlePso) {
                    g_translated3DDiag.cPsoMockNull.fetch_add(1ull, std::memory_order_relaxed);
                } else if (activeComputePso->dropOnly || activeComputePso->unavailableTranslation) {
                    g_translated3DDiag.cPsoMockDrop.fetch_add(1ull, std::memory_order_relaxed);
                } else if (attemptedLazyResolve && lazyResolveHr == E_PENDING) {
                    g_translated3DDiag.cPsoMockPending.fetch_add(1ull, std::memory_order_relaxed);
                } else if (attemptedLazyResolve && FAILED(lazyResolveHr)) {
                    g_translated3DDiag.cPsoMockFail.fetch_add(1ull, std::memory_order_relaxed);
                } else {
                    g_translated3DDiag.cPsoMockUnreg.fetch_add(1ull, std::memory_order_relaxed);
                    g_unregComputePsoTracker.Record(curTitlePso, activeComputePso);
                }
            } else {
                g_translated3DDiag.cPsoNoPlan.fetch_add(1ull, std::memory_order_relaxed);
            }
            if (pc_compat::TraceEnabled()) {
                static std::atomic<UINT64> s_indCpSkips{0ull};
                const UINT64 n = s_indCpSkips.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                if (n <= 16ull || (n & (n - 1ull)) == 0ull) {
                    pc_compat::Trace("[pc_compat][ind-skip] cPso #%llu mock=%u hasPipe=%u hasPlan=%u hasRoot=%u titlePso=%p",
                        static_cast<unsigned long long>(n),
                        activeComputePso ? (activeComputePso->pendingTranslation ? 1u : 0u) : 2u,
                        (activeComputePso && activeComputePso->pipeline) ? 1u : 0u,
                        (activeComputePso && activeComputePso->translatedPlan) ? 1u : 0u,
                        (activeComputePso && activeComputePso->translatedRoot) ? 1u : 0u,
                        computeRecording.ActiveTitlePso());
                }
            }
            return skipIndirect(IndirectSkipBucket::ComputeNoPso);
        }
        if (activeComputePso->translatedPlan->memory.Required() && !translatedPageDirectory) {
            pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters()
                .skipSlotMemoryIndirect.fetch_add(1ull, std::memory_order_relaxed);
            if (pc_compat::TraceEnabled()) {
                static std::atomic<uint64_t> slotMemorySkips{0ull};
                if (pc_compat::ShouldSampleHotTrace(slotMemorySkips)) {
                    pc_compat::Trace("[pc_compat][ind-skip] slot-memory backing unavailable");
                }
            }
            return skipIndirect(IndirectSkipBucket::ComputeNoPso);
        }
        const bool psoProvablyZeroUav = IsComputePsoProvablyZeroUav(activeComputePso);
        // Safe live-batching for consecutive compute indirect dispatches sharing the same
        // write/barrier epoch: barriers, copies, clears, UMA buffer copies to a tracked
        // source, direct producer dispatches, and UAV writes targeting a tracked source
        // automatically close the live batch and advance indirectClampBarrierEpoch.
        UINT64 remaining = totalRecords64;
        UINT64 chunkRecordBase = 0ull;
        while (remaining > 0ull) {
            const UINT chunkCount = static_cast<UINT>((std::min)(remaining, hardCapRecords64));
            const UINT64 chunkSrcOffset =
                resolvedArg.byteOffset + chunkRecordBase * static_cast<UINT64>(sigMeta.byteStride);
            const UINT64 chunkArgBytes = static_cast<UINT64>(chunkCount) * sigMeta.byteStride;
            UINT64 clampedOffset = 0ull;
            // Never speculatively pre-clamp future records for indirect compute dispatches:
            // compute producers frequently fill sequential slots between adjacent ExecuteIndirect calls.
            if (!runClampPassChunk(
                    chunkSrcOffset,
                    chunkCount,
                    /*allowSpeculativeWindow=*/false,
                    /*allowLiveBatch=*/true,
                    clampedOffset)) {
                return skipIndirect(IndirectSkipBucket::ClampFail);
            }
            bool mayMutateLiveBatchInputs = false;
            const bool ok = TryRecordTranslatedIndirectCompute(
                nativeCmdSig.Get(),
                chunkCount,
                indirectClampScratch->Arguments(),
                clampedOffset,
                hasCount ? indirectClampScratch->Arguments() : nullptr,
                hasCount ? clampedOffset + chunkArgBytes : 0ull,
                &mayMutateLiveBatchInputs);
            if (!ok) {
                g_translatedIndirectSkipBreakdown.execFailCompute.fetch_add(1ull, std::memory_order_relaxed);
                return skipIndirect(IndirectSkipBucket::ExecFail);
            }
            if (!psoProvablyZeroUav) {
                if (mayMutateLiveBatchInputs) {
                    // Dispatch may have written a tracked indirect input buffer (or used opaque UAVs).
                    ++g_translatedGfxBindFilter.indirectWindowEpoch;
                    ++indirectClampBarrierEpoch;
                    if (indirectClampScratch) {
                        if (indirectClampScratch->IsLiveBatchGpuImmutableInputsOnly()) {
                            indirectClampScratch->InvalidateMutableCachedWindows();
                        } else {
                            indirectClampScratch->CloseLiveBatch();
                        }
                    }
                } else {
                    // Bound UAVs are disjoint from live-batch input buffers and no barrier occurred:
                    // invalidate mutable cached single-record windows while keeping the live batch open.
                    NotifyIndirectClampComputeDispatchDone(/*mayMutateTrackedInputs=*/false);
                }
            }
            remaining -= chunkCount;
            chunkRecordBase += chunkCount;
        }
        g_translatedIndirectCounters.execDispatch.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }

    // -----------------------------------------------------------------------
    // Path 2: Indirect Graphics / Mesh (DrawInstanced, DrawIndexed, DispatchMesh)
    // -----------------------------------------------------------------------
    const bool isMesh = (kind == pc_compat::IndirectArgumentKind::DispatchMesh);
    const bool isIndexed = (kind == pc_compat::IndirectArgumentKind::DrawIndexed);
    const auto& binding = graphicsRecording.Active();
    if (!graphicsPipelineIdentity || !binding || listType != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return skipIndirect(IndirectSkipBucket::GfxNoPso);
    }
    ID3D12PipelineState* targetPso = nullptr;
    ID3D12RootSignature* targetRoot = nullptr;
    const cache::TranslatedGraphicsPlan* targetPlan = nullptr;
    bool rectListExpandedByGs = false;
    const auto* overlay = SelectTranslatedOverlay(*this, *binding);
    if (overlay && overlay->pipeline && overlay->root && overlay->plan) {
        targetPso = overlay->pipeline.Get();
        targetRoot = overlay->root.Get();
        targetPlan = overlay->plan.get();
        rectListExpandedByGs = overlay->isRectListVariant;
    } else if (binding->translatedPlan && binding->pipeline && binding->root) {
        targetPso = binding->pipeline.Get();
        targetRoot = binding->root.Get();
        targetPlan = binding->translatedPlan.get();
    }
    if (!targetPso || !targetRoot || !targetPlan) {
        if (!targetPso) {
            (void)binding->translatedOverlay.TriggerLazyCompile();
            overlay = SelectTranslatedOverlay(*this, *binding);
            if (!overlay) {
                TryBoundedWaitForPendingGraphicsOverlay(*binding);
                overlay = SelectTranslatedOverlay(*this, *binding);
            }
            if (overlay && overlay->pipeline && overlay->root && overlay->plan) {
                targetPso = overlay->pipeline.Get();
                targetRoot = overlay->root.Get();
                targetPlan = overlay->plan.get();
                rectListExpandedByGs = overlay->isRectListVariant;
            }
        }
    }
    if (!targetPso || !targetRoot || !targetPlan) {
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> s_indNoOv{0ull};
            const UINT64 n = s_indNoOv.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            if (n <= 16ull || (n & (n - 1ull)) == 0ull) {
                pc_compat::Trace("[pc_compat][ind-skip] gNoOv #%llu isMesh=%u pso=%p hasTargetPso=%u hasRoot=%u hasPlan=%u",
                    static_cast<unsigned long long>(n), isMesh ? 1u : 0u, binding.get(),
                    targetPso ? 1u : 0u, targetRoot ? 1u : 0u, targetPlan ? 1u : 0u);
            }
        }
        g_translatedGfxNoOverlay.fetch_add(1ull, std::memory_order_relaxed);
        RecordGfxNoOverlayDiag(*binding);
        return skipIndirect(IndirectSkipBucket::GfxNoOverlay);
    }
    const auto& plan = *targetPlan;
    if (lastPipelineWasCompute || isMesh != plan.hasMs ||
        FAILED(pipeline_binding::detail::ValidateVtableRecording(stream)) ||
        !binding->titleRoot || binding->titleRoot != lastBoundTitleRoot) {
        return skipIndirect(IndirectSkipBucket::GfxPolicyOrRoot);
    }
    const bool usingBuiltin = (translatedGraphicsStateProvider == nullptr);
    if (!usingBuiltin) {
        UINT slot = 0u;
        UINT dword = 0u;
        if (FindMissingConstant(*this, isMesh ? plan.ms : plan.vs, slot, dword) ||
            (plan.hasPs && FindMissingConstant(*this, plan.ps, slot, dword))) {
            return skipIndirect(IndirectSkipBucket::GfxConst);
        }
    }
    if (!descriptors || activeDesktopDescriptorHeapCount < 1u) {
        return skipIndirect(IndirectSkipBucket::GfxHeap);
    }
    ID3D12DescriptorHeap* boundViewHeap = nullptr;
    ID3D12DescriptorHeap* boundSamplerHeap = nullptr;
    ResolveBoundDescriptorHeapsCached(*this, boundViewHeap, boundSamplerHeap);
    if (!boundViewHeap) {
        return skipIndirect(IndirectSkipBucket::GfxHeap);
    }
    ID3D12DescriptorHeap* fallbackSamplerHeap = nullptr;
    if (!boundSamplerHeap) {
        ComPtr<ID3D12Device> devHold;
        if (ID3D12Device* dev = ResolveDesktopDevice(*this, devHold)) {
            if (!(g_builtinScratch.fallbackSamplerHold &&
                  g_builtinScratch.fallbackSamplerList == this &&
                  g_builtinScratch.fallbackSamplerGen == recordingGeneration &&
                  g_builtinScratch.fallbackSamplerDev == dev)) {
                g_builtinScratch.fallbackSamplerHold = gfx::AcquireFallbackSamplerHeap(dev);
                g_builtinScratch.fallbackSamplerList = this;
                g_builtinScratch.fallbackSamplerGen = recordingGeneration;
                g_builtinScratch.fallbackSamplerDev = dev;
            }
            if (g_builtinScratch.fallbackSamplerHold && *g_builtinScratch.fallbackSamplerHold) {
                fallbackSamplerHeap = g_builtinScratch.fallbackSamplerHold->Get();
            }
        }
        if (!fallbackSamplerHeap) {
            return skipIndirect(IndirectSkipBucket::GfxHeap);
        }
    }
    const TranslatedGraphicsCommand synthCmd{
        isMesh ? TranslatedGraphicsOperation::DispatchMesh
               : (isIndexed ? TranslatedGraphicsOperation::DrawIndexed
                            : TranslatedGraphicsOperation::DrawInstanced),
        firstChunkMaxCount, 1u, 0u, 0, 0u
    };
    TranslatedGraphicsReadyState ready{};
    const char* reason = nullptr;
    const bool readyForDraw = usingBuiltin
        ? BuiltinTranslatedGraphicsStateProvider(*this, synthCmd, plan, boundViewHeap, ready, &reason)
        : translatedGraphicsStateProvider(*this, synthCmd, ready, &reason);
    if (!readyForDraw) {
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> s_gstA{0ull};
            const UINT64 n = s_gstA.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            if (n <= 16ull || (n & (n - 1ull)) == 0ull) {
                pc_compat::Trace("[pc_compat][ind-skip] gSt-provider #%llu isMesh=%u reason=%s",
                    static_cast<unsigned long long>(n), isMesh ? 1u : 0u, reason ? reason : "null");
            }
        }
        return skipIndirect(IndirectSkipBucket::GfxState);
    }
    const bool consolePoly = !isMesh && IsConsolePolygonTopology(topology);
    const bool gpuRectList = !isMesh && rectListExpandedByGs && gfx::IsXboxRectListTopology(topology);
    const bool cpuConsolePoly = consolePoly && !gpuRectList;
    if (!isMesh && (ready.topology != topology || topology == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED)) {
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> s_gstB{0ull};
            const UINT64 n = s_gstB.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            if (n <= 16ull || (n & (n - 1ull)) == 0ull) {
                pc_compat::Trace("[pc_compat][ind-skip] gSt-topo #%llu readyTopo=%u topo=%u",
                    static_cast<unsigned long long>(n), static_cast<UINT>(ready.topology), static_cast<UINT>(topology));
            }
        }
        return skipIndirect(IndirectSkipBucket::GfxState);
    }
    if (cpuConsolePoly) {
        // Indirect console RECTLIST/QUADLIST can only execute directly when no per-vertex VB expansion is needed.
        // Do not reject on stale VBs from earlier draws when the active PSO has no per-vertex input elements.
        if (isIndexed || HasPerVertexInputElements(plan)) {
            if (pc_compat::TraceEnabled()) {
                static std::atomic<UINT64> s_gstC{0ull};
                const UINT64 n = s_gstC.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                if (n <= 16ull || (n & (n - 1ull)) == 0ull) {
                    pc_compat::Trace("[pc_compat][ind-skip] gSt-consolePoly #%llu isIdx=%u vbMask=0x%X",
                        static_cast<unsigned long long>(n), isIndexed ? 1u : 0u, vertexBufferStaging.pendingVbValidMask);
                }
            }
            return skipIndirect(IndirectSkipBucket::GfxState);
        }
        static std::atomic<UINT64> s_indConsolePolyOnce{0ull};
        if (pc_compat::TraceEnabled() &&
            s_indConsolePolyOnce.fetch_add(1ull, std::memory_order_relaxed) == 0ull) {
            pc_compat::Trace(
                "[pc_compat][rectlist-svid] indirect SV_VertexID consolePoly topo=%u pso=%02X%02X%02X%02X",
                static_cast<UINT>(topology),
                static_cast<UINT>(plan.primarySha256[0]), static_cast<UINT>(plan.primarySha256[1]),
                static_cast<UINT>(plan.primarySha256[2]), static_cast<UINT>(plan.primarySha256[3]));
        }
        ready.topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    }
    if (usingBuiltin && !isMesh) {
        UINT firstVb = 0u;
        UINT vbCount = 0u;
        if (!StageTranslatedVertexBuffers(*this, plan, g_builtinScratch.vbViews, firstVb, vbCount)) {
            if (pc_compat::TraceEnabled()) {
                static std::atomic<UINT64> s_gstD{0ull};
                const UINT64 n = s_gstD.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                if (n <= 16ull || (n & (n - 1ull)) == 0ull) {
                    pc_compat::Trace("[pc_compat][ind-skip] gSt-vbStage #%llu vbMask=0x%X",
                        static_cast<unsigned long long>(n), vertexBufferStaging.pendingVbValidMask);
                }
            }
            return skipIndirect(IndirectSkipBucket::GfxState);
        }
        ready.firstVertexBufferSlot = firstVb;
        ready.vertexBuffers = vbCount
            ? std::span<const D3D12_VERTEX_BUFFER_VIEW>(g_builtinScratch.vbViews.data() + firstVb, vbCount)
            : std::span<const D3D12_VERTEX_BUFFER_VIEW>{};
        if (isIndexed && !StageTranslatedIndexBuffer(*this, ready.indexBuffer)) {
            if (pc_compat::TraceEnabled()) {
                static std::atomic<UINT64> s_gstE{0ull};
                const UINT64 n = s_gstE.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                if (n <= 16ull || (n & (n - 1ull)) == 0ull) {
                    pc_compat::Trace("[pc_compat][ind-skip] gSt-ibStage #%llu", static_cast<unsigned long long>(n));
                }
            }
            return skipIndirect(IndirectSkipBucket::GfxState);
        }
    }
    TranslatedResolvers resolvers{
        *this,
        ready,
        nullptr,
        plan
    };
    resolvers.boundViewHeap = boundViewHeap;
    gfx::TranslatedDrawContext ctx{};
    ctx.cmdList = desktop.Get();
    ctx.desktopPso = targetPso;
    ctx.translatedRoot = targetRoot;
    ctx.plan = &plan;
    ctx.constants = &stagedGraphicsRootConstants;
    ctx.tables = translatedGraphicsTables;
    ctx.resolveTable = ResolveTable;
    ctx.resolveTableEx = ResolveTableEx;
    ctx.tableContext = &resolvers;
    ctx.resolveRootIndexedTable = ResolveRootIndexedTable;
    ctx.rootIndexedTableContext = &resolvers;
    ctx.rootDescriptors = translatedGraphicsRootDescriptors;
    ctx.resolveRootVa = ResolveRootVa;
    ctx.makeBoundedRootViewEx = &MakeBoundedRootView;
    ctx.rootVaContext = &resolvers;
    ctx.resolveTableViewTitleVa = &ResolveGraphicsTableViewTitleVa;
    ctx.tableViewVaContext = this;
    ctx.refreshBindlessHeapBuffers = &RefreshGraphicsBindlessHeapBuffers;
    ctx.bindlessHeapContext = &resolvers;
    ctx.viewHeap = boundViewHeap;
    ctx.samplerHeap = boundSamplerHeap;
    ctx.fallbackSamplerHeap = fallbackSamplerHeap;
    ctx.heapContentsReady = true;
    ctx.rawViewsBase = ready.rawViewsBase;
    ctx.topology = ready.topology;
    ctx.firstVertexBufferSlot = ready.firstVertexBufferSlot;
    ctx.vertexBuffers = ready.vertexBuffers;
    ctx.indexBuffer = ready.indexBuffer;
    ctx.allowZeroDefaultConstants = true;
    ctx.rectListExpandedByGs = gpuRectList;
    ctx.bvhEmpty =
        !(bvhRaytracingActive && translatedPageDirectory &&
          translatedPageDirectory->HasPopulatedBackingFast());
    if (plan.memory.Required() && translatedPageDirectory && boundViewHeap && descriptors) {
        if (EnsureHeapRegisteredWithPageDirectory(
                translatedPageDirectory.get(), descriptors.get(), boundViewHeap)) {
            pc_compat::ScarlettTranslatedPageDirectory::DispatchPrepareRequest memReq{};
            memReq.cmdList = desktop.Get();
            memReq.listType = desktop->GetType();
            memReq.visibleHeap = boundViewHeap;
            memReq.transferKeepAlive = &transferResources;
            memReq.frameIndex = CurrentTranslatedFrameIndex(*this);
            memReq.inoutDirectoryState = &slotMemoryDirectoryState;
            ctx.pageDirectory = translatedPageDirectory->PrepareForDispatch(memReq);
            if (ctx.pageDirectory.ready) {
                if (ID3D12Resource* dirRes = translatedPageDirectory->DirectoryGpuResourceForTesting()) {
                    (void)RetainResource(*this, dirRes);
                }
                if (ID3D12Resource* faultRes = translatedPageDirectory->FaultResourceForTesting()) {
                    (void)RetainResource(*this, faultRes);
                }
                slotMemoryUsedInList = true;
            }
        }
    }
    if (ready.strideBuffer) {
        if (!ValidateStrideBufferCached(*this, ready.strideBuffer, ctx.strideBufferVa, ctx.strideBufferBytes)) {
            return skipIndirect(IndirectSkipBucket::GfxState);
        }
    }

    if (dynamicTableLeasesGeneration != recordingGeneration) {
        dynamicTableLeases.clear();
        dynamicTableLeasesGeneration = recordingGeneration;
    }
    const size_t retainedBefore = transferResources.size();
    const size_t heapsBefore = boundDescriptorHeaps.size();
    const size_t leasesBefore = dynamicTableLeases.size();
    const bool retained = (!ready.strideBuffer || RetainResource(*this, ready.strideBuffer)) &&
        std::all_of(ready.resources.begin(), ready.resources.end(), [&](auto* resource) {
            return RetainResource(*this, resource);
        });
    bool attachmentsRetained = true;
    if (retained && usingBuiltin) {
        const UINT bindRtvCount = (std::min)(
            (std::min)(clearAttachments.count, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)),
            EffectivePlanRtvCount(plan));
        for (UINT i = 0u; i < bindRtvCount; ++i) {
            if (clearAttachments.color[i].resource &&
                !RetainResource(*this, clearAttachments.color[i].resource.Get())) {
                attachmentsRetained = false;
                break;
            }
        }
        if (attachmentsRetained && plan.dsvFormat != DXGI_FORMAT_UNKNOWN &&
            clearAttachments.depth.resource &&
            !RetainResource(*this, clearAttachments.depth.resource.Get())) {
            attachmentsRetained = false;
        }
    }
    bool heapRetained = true;
    if (retained && attachmentsRetained) {
        try {
            auto retainHeap = [&](ID3D12DescriptorHeap* heap) {
                if (!heap) {
                    return;
                }
                const auto same = [heap](const ComPtr<ID3D12DescriptorHeap>& h) {
                    return h.Get() == heap;
                };
                if (std::none_of(boundDescriptorHeaps.begin(), boundDescriptorHeaps.end(), same)) {
                    boundDescriptorHeaps.emplace_back(heap);
                }
            };
            retainHeap(boundViewHeap);
            retainHeap(boundSamplerHeap);
            retainHeap(fallbackSamplerHeap);
        } catch (...) {
            heapRetained = false;
        }
    }
    if (!retained || !attachmentsRetained || !heapRetained) {
        transferResources.resize(retainedBefore);
        boundDescriptorHeaps.resize(heapsBefore);
        dynamicTableLeases.resize(leasesBefore);
        return skipIndirect(IndirectSkipBucket::GfxState);
    }

    const bool hasPlanRootUav = std::any_of(
        plan.rootDescriptors.begin(), plan.rootDescriptors.end(),
        [](const auto& rd) noexcept {
            return rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV;
        });
    const bool planUsesSlotMemory = (plan.featureMask & cache::kFeatSlotMemory) != 0u;
    const bool allowBatchForDraw = !hasPlanRootUav && !planUsesSlotMemory;
    UINT64 remaining = totalRecords64;
    UINT64 chunkRecordBase = 0ull;
    while (remaining > 0ull) {
        if (chunkRecordBase > 0ull) {
            resolvers.umaUavCount = 0u;
            resolvers.aliasTwinWrittenSourceCount = 0u;
            resolvers.cachedTableCount = 0u;
            resolvers.uavShadowSyncCount = 0u;
        }
        const UINT chunkCount = static_cast<UINT>((std::min)(remaining, hardCapRecords64));
        const UINT64 chunkSrcOffset =
            resolvedArg.byteOffset + chunkRecordBase * static_cast<UINT64>(sigMeta.byteStride);
        const UINT64 chunkArgBytes = static_cast<UINT64>(chunkCount) * sigMeta.byteStride;
        UINT64 clampedOffset = 0ull;
        if (!runClampPassChunk(
                chunkSrcOffset,
                chunkCount,
                allowBatchForDraw,
                allowBatchForDraw,
                clampedOffset)) {
            return skipIndirect(IndirectSkipBucket::ClampFail);
        }

        std::array<D3D12_RESOURCE_BARRIER, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1u> postBarriers{};
        UINT barrierCount = 0u;
        if (usingBuiltin) {
            barrierCount = BindTranslatedOutputAndRasterState(*this, plan, postBarriers);
        }
        resolvers.activePostBarriers = postBarriers.data();
        resolvers.activePostBarrierCount = barrierCount;

        PushRecentOpTrace(
            isMesh ? 5u : 4u,
            plan.primarySha256.data(),
            chunkCount,
            isMesh ? 1u : 0u,
            isIndexed ? 1u : 0u,
            clampedOffset,
            hasCount ? 1u : 0u);

        const bool recorded = gfx::TryRecordTranslatedExecuteIndirect(
            ctx,
            nativeCmdSig.Get(),
            chunkCount,
            indirectClampScratch->Arguments(),
            clampedOffset,
            hasCount ? indirectClampScratch->Arguments() : nullptr,
            hasCount ? clampedOffset + chunkArgBytes : 0ull,
            isMesh,
            isIndexed,
            g_translatedGfxCounters,
            &reason);
        const bool copiedBack = FinishUavShadowPostSyncForDraw(
            desktop.Get(), descriptors.get(), recorded, resolvers);
        EmitMergedPostDrawBarriers(desktop.Get(), recorded, resolvers, postBarriers.data(), barrierCount);
        if (!recorded) {
            pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop.Get());
            g_translatedGfxBindFilter.InvalidateStreak(this);
            // Keep transferResources intact because runClampPassChunk already recorded GPU work referencing them.
            if (chunkRecordBase == 0ull) {
                boundDescriptorHeaps.resize(heapsBefore);
                dynamicTableLeases.resize(leasesBefore);
            }
            TraceResult(*this, synthCmd, TraceKind::Bridge, reason ? reason : "skip=indirect-bridge-rejected",
                        resolvers.lastTitleHandle, resolvers.lastTitleVa);
            if (isMesh) {
                g_translatedIndirectSkipBreakdown.execFailGfxMesh.fetch_add(1ull, std::memory_order_relaxed);
            } else if (isIndexed) {
                g_translatedIndirectSkipBreakdown.execFailGfxIndexed.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                g_translatedIndirectSkipBreakdown.execFailGfxDraw.fetch_add(1ull, std::memory_order_relaxed);
            }
            if (resolvers.lastTableResolveHr == E_OUTOFMEMORY) {
                g_translatedIndirectSkipBreakdown.execFailGfxTableOom.fetch_add(1ull, std::memory_order_relaxed);
            }
            return skipIndirect(IndirectSkipBucket::ExecFail);
        }
        if (resolvers.umaUavCount > 0u || copiedBack || hasPlanRootUav ||
            resolvers.recordedUmaUploads || planUsesSlotMemory) {
            ++g_translatedGfxBindFilter.indirectWindowEpoch;
            if (indirectClampScratch) {
                indirectClampScratch->CloseLiveBatch();
            }
        }
        MarkCrossFormatAliasSourcesAfterGfxDraw(*this, plan, resolvers);
        remaining -= chunkCount;
        chunkRecordBase += chunkCount;
    }

    CommitResolvedTableLeasesToCache(*this, resolvers);

    activeDesktopGraphicsRoot = targetRoot;
    desktopGraphicsRootClobbered = true;
    g_translatedGfxBindFilter.MarkStreakCommitted(*this, targetRoot);
    computeRecording.InvalidateDesktopPipeline();
    RecordTranslatedFrameDrawCounters(*this, isMesh);
    if (isMesh) {
        g_translatedIndirectCounters.execDispatchMesh.fetch_add(1ull, std::memory_order_relaxed);
    } else if (isIndexed) {
        g_translatedIndirectCounters.execIndexed.fetch_add(1ull, std::memory_order_relaxed);
    } else {
        g_translatedIndirectCounters.execDraw.fetch_add(1ull, std::memory_order_relaxed);
    }
    return true;
}

void STDMETHODCALLTYPE ScarlettCommandList::DrawIndexedInstancedX(
    ScarlettCommandList* self, UINT indexCount, UINT instanceCount,
    UINT startIndex, INT baseVertex, UINT startInstance)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("DrawIndexedInstancedX", 0x68, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, indexCount, instanceCount);
        return;
    }
    if (self->TryRecordTranslatedGraphics(
            {TranslatedGraphicsOperation::DrawIndexed, indexCount, instanceCount,
             startIndex, baseVertex, startInstance})) {
        return;
    }
    if (ScarlettGraphicsMockEnabled()) {
        static std::atomic<UINT64> mock68Count{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(mock68Count, sample)) {
            pc_compat::Trace("[pc_compat] Scarlett graphics mock slot=0x68 list=%p pso=%p idx=%u inst=%u "
                             "startI=%u baseV=%d startInst=%u -> 0x00000000 (sample=%llu)",
                             self, self->graphicsPipelineIdentity, indexCount, instanceCount,
                             startIndex, baseVertex, startInstance, static_cast<unsigned long long>(sample));
        }
        return;
    }
    pc_compat::RejectScarlettRecording<0x68>(self->recordingStatus, self, _ReturnAddress(),
                                             indexCount, instanceCount, startIndex, baseVertex, startInstance);
}

void STDMETHODCALLTYPE ScarlettCommandList::DrawInstancedX(
    ScarlettCommandList* self, UINT vertexCount, UINT instanceCount,
    UINT startVertex, UINT startInstance)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("DrawInstancedX", 0x60, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            vertexCount, instanceCount);
        return;
    }
    if (self->TryRecordTranslatedGraphics(
            {TranslatedGraphicsOperation::DrawInstanced, vertexCount, instanceCount,
             startVertex, 0, startInstance})) {
        return;
    }
    if (ScarlettGraphicsMockEnabled()) {
        static std::atomic<UINT64> drawMockCount{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(drawMockCount, sample)) {
            pc_compat::Trace("[pc_compat] Scarlett graphics mock slot=0x60 list=%p pso=%p vertices=%u instances=%u "
                             "startV=%u startI=%u -> 0x00000000 (sample=%llu)",
                             self, self->graphicsPipelineIdentity, vertexCount, instanceCount,
                             startVertex, startInstance, static_cast<unsigned long long>(sample));
        }
        return;
    }
    pc_compat::RejectScarlettRecording<0x60>(self->recordingStatus, self, _ReturnAddress(),
        vertexCount, instanceCount, startVertex, startInstance);
}

} // namespace pc_compat::d3d12_internal

namespace pc_compat {

void FlushTranslatedOutputBarriersForDesktopList(ID3D12GraphicsCommandList* desktopList) noexcept
{
    d3d12_internal::TranslatedOutputBarrierTracker::Instance().Flush(desktopList);
}

void SetTranslatedDeferredOutputBarriersEnabled(bool enabled) noexcept
{
    d3d12_internal::g_deferredOutputBarriersSetting.store(
        enabled ? 1 : 0, std::memory_order_release);
}

} // namespace pc_compat
