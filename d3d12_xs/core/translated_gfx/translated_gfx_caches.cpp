#include "translated_gfx_internal.h"
#include "../binding/binding_internal.h"
#include "../binding/cmdlist_binding_internal.h"
#include "../uma/uma_buffer_refresh.h"
#include "../uma/uma_budget_trim.h"
#include "../../memory/scarlett_memory_domains.h"
#include "../../scarlett_gpu_written_tracker.h"
#include "../../scarlett_sha256.h"

#include <bit>
#include <cstdio>
#include <limits>
#include <memory>
#include <new>
#include <string_view>

namespace pc_compat::d3d12_internal {
namespace {

namespace gfx = pc_compat::translated_gfx;

struct TranslatedComputeDropSamples {
    static constexpr size_t kCapacity = 16u;
    struct Slot {
        UINT creationSlot = 0u;
        pc_compat::ComputeBytecodeFormat format = pc_compat::ComputeBytecodeFormat::Invalid;
        pc_compat::ComputeTranslationDisposition disposition =
            pc_compat::ComputeTranslationDisposition::UnsupportedConsoleMicrocode;
        bool hasHash = false;
        std::array<unsigned char, 16> shaderHash{};
        UINT64 directSamples = 0ull;
        UINT64 indirectSamples = 0ull;
        const void* titlePso = nullptr;
    };
    std::mutex mutex;
    std::array<Slot, kCapacity> slots{};
    size_t count = 0u;
    UINT64 overflowHits = 0ull;
};
TranslatedComputeDropSamples g_translatedComputeDropSamples{};

void AccumulateTranslatedComputePsoDropSampleImpl(
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry* entry,
    const void* titlePso,
    bool indirect) noexcept
{
    if (!entry) {
        return;
    }
    {
        const std::lock_guard<std::mutex> lock(g_translatedComputeDropSamples.mutex);
        for (size_t i = 0u; i < g_translatedComputeDropSamples.count; ++i) {
            auto& slot = g_translatedComputeDropSamples.slots[i];
            const bool match = entry->hasHash
                ? (slot.hasHash && slot.shaderHash == entry->shaderHash &&
                   slot.creationSlot == entry->creationSlot)
                : (!slot.hasHash && slot.titlePso == titlePso &&
                   slot.creationSlot == entry->creationSlot &&
                   slot.format == entry->format && slot.disposition == entry->disposition);
            if (match) {
                if (indirect) {
                    ++slot.indirectSamples;
                } else {
                    ++slot.directSamples;
                }
                return;
            }
        }
        if (g_translatedComputeDropSamples.count == TranslatedComputeDropSamples::kCapacity) {
            ++g_translatedComputeDropSamples.overflowHits;
            return;
        }
        auto& slot = g_translatedComputeDropSamples.slots[g_translatedComputeDropSamples.count++];
        slot.creationSlot = entry->creationSlot;
        slot.format = entry->format;
        slot.disposition = entry->disposition;
        slot.hasHash = entry->hasHash;
        slot.shaderHash = entry->shaderHash;
        slot.titlePso = entry->hasHash ? nullptr : titlePso;
        if (indirect) {
            ++slot.indirectSamples;
        } else {
            ++slot.directSamples;
        }
    }
}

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
                pc_compat::FormatHexLower(
                    std::span<const uint8_t>(
                        reinterpret_cast<const uint8_t*>(hash.data()), hash.size()),
                    hashHex);
            }
            pc_compat::Trace(
                "[pc_compat][ind-skip][cPsoUnreg] pso=%p slot=0x%X hash=%s hits=%llu",
                titlePso, creationSlot, hashHex, static_cast<unsigned long long>(newHits));
        }
    }
};
UnregComputePsoTracker g_unregComputePsoTracker{};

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
    UINT64 recordingGeneration = 0ull;
    uint64_t heapGen = 0ull;
    const ScarlettDescriptorBridge* bridge = nullptr;
    std::array<Entry, kSlots> entries{};

    void EnsureList(const ScarlettCommandList& curList) noexcept
    {
        // Leases stored here pin their native resources and live for the duration of
        // curList's current recordingGeneration; unrelated registry/copy bumps do not
        // invalidate them.
        const uint64_t curHeapGen = pc_compat::descriptor_bridge_detail::HeapGeneration();
        if (list != &curList ||
            recordingGeneration != curList.recordingGeneration ||
            bridge != curList.descriptors.get() ||
            heapGen != curHeapGen) {
            list = &curList;
            recordingGeneration = curList.recordingGeneration;
            bridge = curList.descriptors.get();
            heapGen = curHeapGen;
            for (auto& e : entries) {
                e.resource = nullptr;
                e.handle.ptr = 0u;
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
            if (e.handle.ptr != 0u &&
                e.resource == resource &&
                e.heap == heap &&
                e.offset == offset &&
                e.bytes == bytes &&
                e.isUav == isUav &&
                e.allowUnalignedBias == allowUnalignedBias &&
                e.leaseIndex < curList.dynamicTableLeases.size() &&
                curList.dynamicTableLeases[e.leaseIndex].Get() == e.leasePtr) {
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
            if (entries[idx].handle.ptr == 0u ||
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

BoundedRootViewListCache* GetBoundedRootViewListCache() noexcept
{
    thread_local std::unique_ptr<BoundedRootViewListCache> s_cache;
    if (!s_cache) {
        s_cache.reset(new (std::nothrow) BoundedRootViewListCache());
    }
    return s_cache.get();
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

struct TableUmaProfCounters {
    std::atomic<UINT64> computeTexTicks{0ull};
    std::atomic<UINT64> computeBufTicks{0ull};
    std::atomic<UINT64> texCalls{0ull};
    std::atomic<UINT64> tblHit{0ull};
    std::atomic<UINT64> seenHit{0ull};
    std::atomic<UINT64> bufStrideSkip{0ull};
    std::atomic<UINT64> tokDedupSkip{0ull};
    std::atomic<UINT64> nonTexCacheHit{0ull};
    std::atomic<UINT64> inspectCalls{0ull};
    std::atomic<UINT64> cohFastHit{0ull};
    std::atomic<UINT64> texAllZero{0ull};
    std::atomic<UINT64> texUnread{0ull};
    std::atomic<UINT64> texHash{0ull};
    std::atomic<UINT64> texUpload{0ull};
    std::atomic<UINT64> summaryCalls{0ull};
    std::atomic<UINT64> summaryFallbacks{0ull};
    std::atomic<UINT64> revalidateHits{0ull};
    std::atomic<UINT64> revalidateFallbacks{0ull};
    std::atomic<UINT64> summarySourceRejects{0ull};
    // Face-texture defect-6 evidence (diagnostic only, no behavior change):
    // compare the summary view's own title address against the registration
    // the upload source was resolved from.
    std::atomic<UINT64> viewAddrChecked{0ull};
    std::atomic<UINT64> viewAddrNativeMismatch{0ull};
    std::atomic<UINT64> viewAddrBaseMismatch{0ull};
    std::atomic<UINT64> viewAddrUnresolved{0ull};
    std::atomic<UINT64> viewAddrMultiBinding{0ull};
};

TableUmaProfCounters g_tableUmaProf{};

} // namespace

namespace translated_gfx_detail {

gfx::TranslatedDrawCounters g_translatedGfxCounters{};
gfx::TranslatedDrawCounters g_translatedIndirectGfxCounters{};
std::atomic<UINT64> g_translatedGfxNoOverlay{0ull};
std::atomic<UINT64> g_gfxTableResolveOom{0ull};
std::atomic<UINT64> g_gfxTableResolveInv{0ull};
std::atomic<UINT64> g_gfxStableCrossEpochHits{0ull};
Translated3DDiagAtomics g_translated3DDiag{};
TranslatedIndirectCounters g_translatedIndirectCounters{};
TranslatedIndirectSkipBreakdownAtomics g_translatedIndirectSkipBreakdown{};

void RecordUnregComputePso(
    const void* titlePso,
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry* entry) noexcept
{
    g_unregComputePsoTracker.Record(titlePso, entry);
}

void RecordGfxNoOverlayDiag(
    const pipeline_binding::GraphicsPipelineRegistry::Binding& binding,
    const void* titlePso, bool indirect, UINT operation) noexcept
{
    const auto& slot = binding.translatedOverlay.Slot();
    const bool pending = slot && slot->HasPendingCompilation();
    if (pc_compat::TraceEnabled()) {
        // Join to gfx-demand using the overlay identity, not only a reused title pointer.
        pc_compat::Trace("[pc_compat][gfx-no-overlay] pso=%p overlay=%p indirect=%u op=%u pending=%u screen=%u hr=0x%08lX",
            titlePso, slot.get(), indirect ? 1u : 0u, operation, pending ? 1u : 0u,
            slot && slot->IsScreenPassPriority() ? 1u : 0u,
            static_cast<unsigned long>(slot ? slot->LastLazyCompileHr() : E_FAIL));
    }
    if (pending) {
        g_translated3DDiag.gNoOvPending.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }
    g_translated3DDiag.gNoOvFailed.fetch_add(1ull, std::memory_order_relaxed);
    auto& detail = slot ? g_translated3DDiag.gNoOvSlotNoLazy : g_translated3DDiag.gNoOvNoSlot;
    detail.fetch_add(1ull, std::memory_order_relaxed);
}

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

UmaBufferRefreshContext MakeTranslatedBufRefreshCtx(
    ScarlettCommandList& list,
    ComPtr<ID3D12Device>& devHold,
    bool* recordedGpuCopy) noexcept
{
    return binding_detail::MakeBindingUmaRefreshContext(list, ResolveDesktopDevice(list, devHold),
        recordedGpuCopy);
}

BuiltinProviderScratch& GetBuiltinProviderScratch() noexcept
{
    thread_local BuiltinProviderScratch s_builtinScratch{};
    return s_builtinScratch;
}

const AttachmentMetaCacheEntry& QueryAttachmentMetaCached(
    const ScarlettCommandList& list, ID3D12Resource* res) noexcept
{
    thread_local std::array<AttachmentMetaCacheEntry, 8u> s_recent{};
    const size_t slot = (reinterpret_cast<uintptr_t>(res) >> 6u) & 7u;
    auto& e = s_recent[slot];
    if (e.list == &list && e.generation == list.recordingGeneration && e.resource == res) {
        return e;
    }
    D3D12_HEAP_PROPERTIES heapProps{};
    bool isUploadOrReadback = false;
    if (SUCCEEDED(GetBufferBackingHeapProperties(*res, &heapProps, nullptr))) {
        isUploadOrReadback =
            (heapProps.Type == D3D12_HEAP_TYPE_UPLOAD ||
             heapProps.Type == D3D12_HEAP_TYPE_READBACK);
    }
    e = AttachmentMetaCacheEntry{&list, list.recordingGeneration, res, res->GetDesc(), isUploadOrReadback};
    return e;
}

UINT64 CurrentTranslatedFrameIndex(const ScarlettCommandList& list) noexcept
{
    if (list.activePassShared) {
        return list.activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull;
    }
    return 0ull;
}

bool AcquireBoundedRootViewWithBaseHint(
    ScarlettCommandList& list, ID3D12DescriptorHeap* heap, ID3D12Resource* resource,
    D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 bytes, bool unordered, bool allowUnalignedBias,
    D3D12_GPU_DESCRIPTOR_HANDLE& outHandle, UINT& outByteBias, bool* outCacheHit,
    D3D12_GPU_VIRTUAL_ADDRESS cachedBaseGpuVa) noexcept
try
{
    outHandle = {};
    outByteBias = 0u;
    if (outCacheHit) {
        *outCacheHit = false;
    }
    const bool bindNull = (resource == nullptr);
    UINT64 offset = 0ull;
    UINT64 effectiveBytes = bytes;
    bool biased = false;
    if (!bindNull) {
        // A verified base from stable root resolution identifies the same
        // immutable resource GPU VA; only fall back to querying when absent.
        const auto base = cachedBaseGpuVa != 0ull
            ? cachedBaseGpuVa
            : resource->GetGPUVirtualAddress();
        if (!list.descriptors || !heap || !base || address < base || !bytes) {
            return false;
        }
        offset = address - base;
        biased = allowUnalignedBias && (offset & 15ull) != 0ull;
    } else {
        if (!list.descriptors || !heap) {
            return false;
        }
        effectiveBytes = 0ull;
    }
    const auto recordDeferredRootUavWrite = [&]() noexcept {
        if (!unordered || !resource) {
            return;
        }
        const UINT64 uavEnd =
            (effectiveBytes != 0ull && effectiveBytes <= (std::numeric_limits<UINT64>::max)() - offset)
                ? (offset + effectiveBytes)
                : (std::numeric_limits<UINT64>::max)();
        RecordListDeferredGpuWriteRange(
            list.cachedDesktopDevice.Get(),
            &list,
            list.bindingIdentity,
            list.recordingGeneration,
            resource,
            offset,
            uavEnd);
    };
    auto* const boundedRootViewCache = GetBoundedRootViewListCache();
    if (boundedRootViewCache && boundedRootViewCache->Lookup(
            list, heap, resource, offset, effectiveBytes, unordered, biased, outHandle, outByteBias)) {
        recordDeferredRootUavWrite();
        if (outCacheHit) {
            *outCacheHit = true;
        }
        return true;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE handle{};
    UINT bias = 0u;
    ComPtr<ScarlettDescriptorBridge::DynamicTableLease> lease;
    const HRESULT hr = list.descriptors->CreateTranslatedRawRootView(
        heap, resource, offset, effectiveBytes, unordered, handle, lease, &bias, biased);
    if (FAILED(hr) || !lease || !handle.ptr) {
        return false;
    }
    const auto* identity = lease.Get();
    const auto index = list.AppendDynamicTableLeaseUnique(std::move(lease));
    if (index == UINT_MAX) {
        return false;
    }
    if (auto* const cache = GetBoundedRootViewListCache()) {
        cache->Store(list, heap, resource, offset, effectiveBytes, unordered, biased,
            handle, index, identity, bias);
    }
    recordDeferredRootUavWrite();
    outHandle = handle;
    outByteBias = bias;
    return true;
}
catch (...) {
    return false;
}

bool AcquireBoundedRootView(
    ScarlettCommandList& list, ID3D12DescriptorHeap* heap, ID3D12Resource* resource,
    D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 bytes, bool unordered, bool allowUnalignedBias,
    D3D12_GPU_DESCRIPTOR_HANDLE& outHandle, UINT& outByteBias, bool* outCacheHit,
    D3D12_GPU_VIRTUAL_ADDRESS cachedBaseGpuVa) noexcept
{
    return AcquireBoundedRootViewWithBaseHint(
        list, heap, resource, address, bytes, unordered, allowUnalignedBias,
        outHandle, outByteBias, outCacheHit, cachedBaseGpuVa);
}

const scarlett_compute::RootSignatureCatalog::Entry* ResolveTitleRootEntryLazy(
    TranslatedResolvers& state) noexcept
{
    if (!state.titleRootResolved) {
        state.titleRootResolved = true;
        const auto* catalog = state.list.rootSignatureCatalog.get();
        const void* titleRoot = state.list.lastBoundTitleRoot;
        if (catalog && titleRoot) {
            // Reuse the shared 2-way TLS RootSignatureCatalog cache from binding_root_tables.cpp.
            state.titleRootEntry = binding_detail::LookupCachedRootSignature(catalog, titleRoot);
        }
    }
    return state.titleRootEntry.get();
}

namespace {

using MirrorEpochs = pc_compat::ScarlettDescriptorBridge::MirrorEpochSnapshot;
using CpuToken = pc_compat::ScarlettDescriptorBridge::CpuMirrorToken;

bool MirrorEpochsRelevantEqual(const MirrorEpochs& a, const MirrorEpochs& b) noexcept
{
    // Ignore vaTopology and directMirror: tokenDigest hashes the exact 32-byte tokens in this
    // table, and InspectCpuMirrorSrv reads CPU mirror records rather than direct heap slots.
    return a.vaInvalidation == b.vaInvalidation &&
        a.recordEvict == b.recordEvict &&
        a.deferredTexEvict == b.deferredTexEvict;
}

uint64_t HashMirrorTokens64(std::span<const CpuToken> tokens) noexcept
{
    uint64_t h = 14695981039346656037ull;
    constexpr uint64_t kPrime = 1099511628211ull;
    for (const auto& t : tokens) {
        uint64_t words[4]{};
        std::memcpy(words, &t, sizeof(words));
        for (const uint64_t w : words) {
            h ^= w;
            h *= kPrime;
        }
    }
    return h;
}

struct UmaTexTableCleanEntry {
    static constexpr size_t kMaxTrackedTextures = 128u;

    bool valid = false;
    bool hasUnresolvedSlot = false;
    bool hasGpuWrittenTex = false;
    bool requireTexMutationEpoch = false;
    const ScarlettCommandList* list = nullptr;
    UINT64 bindingIdentity = 0ull;
    UINT64 recordingGeneration = 0ull;
    const pc_compat::ScarlettDescriptorBridge* descriptors = nullptr;
    UINT64 titleHandle = 0ull;
    UINT effectiveCount = 0u;
    uint64_t tokenDigest = 0ull;

    MirrorEpochs mirrorEpochs{};
    uint64_t xcrdapiEpoch = 0ull;
    uint64_t cpuReclaimEpoch = 0ull;
    UINT64 cpuCopyMutationEpoch = 0ull;
    UINT64 xmemMapGen = 0ull;
    UINT64 texMutationEpoch = 0ull;
    UINT64 lastRecencyFrame = 0ull;

    UINT uniqueTexCount = 0u;
    // Only non-GPU-written UMA textures (used for cross-frame recency touch).
    std::array<ID3D12Resource*, kMaxTrackedTextures> uniqueTex{};
};

// Per-list / same-frame POD cache of already-verified textures (zero COM refs, ABA-safe
// via bindingIdentity + recordingGeneration or curFrame + evict/xmem/reclaim epochs).
struct UmaTexListSeenEntry {
    const ScarlettCommandList* list = nullptr;
    UINT64 bindingIdentity = 0ull;
    UINT64 recordingGeneration = 0ull;
    UINT64 cpuCopyMutationEpoch = 0ull;
    uint64_t xcrdapiEpoch = 0ull;
    uint64_t vaInvalidationEpoch = 0ull;
    uint64_t recordEvictEpoch = 0ull;
    uint64_t deferredTexEvictEpoch = 0ull;
    uint64_t cpuReclaimEpoch = 0ull;
    UINT64 xmemMapGen = 0ull;
    UINT64 texMutationEpoch = 0ull;
    UINT64 lastRecencyFrame = 0ull;
    const ID3D12Resource* rawRes = nullptr;
    bool isGpuWritten = false;
    bool trackInTable = false;
    bool requireTexMutationEpoch = false;
};

// Unified per-thread POD cache of resolved SRV tokens (both non-texture SRVs and texture
// raw resource identities, zero COM refs). Avoids repeated InspectCpuMirrorSrv shard locks
// and COM AddRef/Release on tokens already verified in seenTex or known non-texture.
struct UmaResolvedTokenEntry {
    const pc_compat::ScarlettDescriptorBridge* descriptors = nullptr;
    uint32_t kindAndGen = 0u;
    uint32_t recordId = 0u;
    uint32_t encodedStride = 0u;
    uint64_t contentHash = 0ull;
    uint64_t reserved = 0ull;
    uint64_t recordEvictEpoch = 0ull;
    uint64_t vaInvalidationEpoch = 0ull;
    uint64_t deferredTexEvictEpoch = 0ull;
    UINT64 texMutationEpoch = 0ull;
    ID3D12Resource* rawRes = nullptr; // opaque key only (never dereferenced on hit)
    bool isNonTex = false;
    bool needsVaInvalidation = false;
    bool needsDeferredAndTexEpoch = false;
    bool valid = false;
};

struct UmaTexCoherencyTlsCache {
    static constexpr size_t kTableSets = 64u;
    static constexpr size_t kTableWays = 4u;
    static constexpr size_t kSeenTexSets = 512u;
    static constexpr size_t kSeenTexWays = 4u;
    static constexpr size_t kResolvedTokSets = 1024u;
    static constexpr size_t kResolvedTokWays = 4u;
    static_assert((kTableSets & (kTableSets - 1u)) == 0u);
    static_assert((kSeenTexSets & (kSeenTexSets - 1u)) == 0u);
    static_assert((kResolvedTokSets & (kResolvedTokSets - 1u)) == 0u);

    std::array<std::array<UmaTexTableCleanEntry, kTableWays>, kTableSets> tables{};
    std::array<uint8_t, kTableSets> nextTableWay{};
    std::array<std::array<UmaTexListSeenEntry, kSeenTexWays>, kSeenTexSets> seenTex{};
    std::array<uint8_t, kSeenTexSets> nextSeenWay{};
    std::array<std::array<UmaResolvedTokenEntry, kResolvedTokWays>, kResolvedTokSets> resolvedTokens{};
    std::array<uint8_t, kResolvedTokSets> nextResolvedTokWay{};

    static size_t TableSetIndex(
        const pc_compat::ScarlettDescriptorBridge* descriptors,
        UINT64 titleHandle,
        UINT effectiveCount) noexcept
    {
        uint64_t h = reinterpret_cast<uintptr_t>(descriptors);
        h ^= titleHandle;
        h ^= (static_cast<uint64_t>(effectiveCount) << 40u);
        h ^= (h >> 33u);
        h *= 0xff51afd7ed558ccdull;
        h ^= (h >> 33u);
        return static_cast<size_t>(h) & (kTableSets - 1u);
    }

    static size_t SeenTexSetIndex(const ID3D12Resource* rawRes) noexcept
    {
        const uint64_t h = reinterpret_cast<uintptr_t>(rawRes) * 14029467366897019727ull;
        return static_cast<size_t>(h >> 55u) & (kSeenTexSets - 1u);
    }

    static size_t ResolvedTokenSetIndex(
        const pc_compat::ScarlettDescriptorBridge* descriptors,
        const CpuToken& token) noexcept
    {
        uint64_t h = reinterpret_cast<uintptr_t>(descriptors);
        h ^= (static_cast<uint64_t>(token.view.recordId) << 32u) | token.view.encodedStride;
        h ^= token.view.contentHash * 0x9E3779B97F4A7C15ull;
        h ^= token.view.reserved * 0xBF58476D1CE4E5B9ull;
        h ^= (h >> 33u);
        h *= 0xff51afd7ed558ccdull;
        return static_cast<size_t>(h >> 54u) & (kResolvedTokSets - 1u);
    }

    bool LookupResolvedToken(
        const pc_compat::ScarlettDescriptorBridge* descriptors,
        const CpuToken& token,
        const MirrorEpochs& mirrorEpochs,
        UINT64 texMutationEpoch,
        bool& outIsNonTex,
        ID3D12Resource*& outRawRes) const noexcept
    {
        const auto& ways = resolvedTokens[ResolvedTokenSetIndex(descriptors, token)];
        for (size_t w = 0u; w < kResolvedTokWays; ++w) {
            const auto& e = ways[w];
            if (e.valid &&
                e.descriptors == descriptors &&
                e.kindAndGen == token.kindAndGen &&
                e.recordId == token.view.recordId &&
                e.encodedStride == token.view.encodedStride &&
                e.contentHash == token.view.contentHash &&
                e.reserved == token.view.reserved &&
                e.recordEvictEpoch == mirrorEpochs.recordEvict &&
                (!e.needsVaInvalidation || e.vaInvalidationEpoch == mirrorEpochs.vaInvalidation) &&
                (!e.needsDeferredAndTexEpoch ||
                 (e.deferredTexEvictEpoch == mirrorEpochs.deferredTexEvict &&
                  e.texMutationEpoch == texMutationEpoch))) {
                outIsNonTex = e.isNonTex;
                outRawRes = e.rawRes;
                return true;
            }
        }
        return false;
    }

    void MarkResolvedToken(
        const pc_compat::ScarlettDescriptorBridge* descriptors,
        const CpuToken& token,
        const MirrorEpochs& mirrorEpochs,
        UINT64 texMutationEpoch,
        bool isNonTex,
        ID3D12Resource* rawRes) noexcept
    {
        using Bridge = pc_compat::ScarlettDescriptorBridge;
        const bool isPending = Bridge::IsPendingRawToken(token);
        const uint8_t kind = static_cast<uint8_t>(token.kindAndGen & 0xFu);
        const bool needsDeferredAndTex = isPending || (kind == Bridge::kCpuMirrorKindDeferredUmaTex);
        const bool needsVa = needsDeferredAndTex || (kind == Bridge::kCpuMirrorKindLazySrv);
        const size_t setIdx = ResolvedTokenSetIndex(descriptors, token);
        auto& ways = resolvedTokens[setIdx];
        const UmaResolvedTokenEntry entry{
            descriptors,
            token.kindAndGen,
            token.view.recordId,
            token.view.encodedStride,
            token.view.contentHash,
            token.view.reserved,
            mirrorEpochs.recordEvict,
            mirrorEpochs.vaInvalidation,
            mirrorEpochs.deferredTexEvict,
            texMutationEpoch,
            rawRes,
            isNonTex,
            needsVa,
            needsDeferredAndTex,
            true};
        for (size_t w = 0u; w < kResolvedTokWays; ++w) {
            if (ways[w].valid &&
                ways[w].descriptors == descriptors &&
                ways[w].recordId == token.view.recordId &&
                ways[w].contentHash == token.view.contentHash &&
                ways[w].reserved == token.view.reserved) {
                ways[w] = entry;
                return;
            }
        }
        const size_t victim = static_cast<size_t>(nextResolvedTokWay[setIdx]++ & (kResolvedTokWays - 1u));
        ways[victim] = entry;
    }

    bool LookupSeenTex(
        const ScarlettCommandList& list,
        const ID3D12Resource* rawRes,
        uint64_t xcrdapiEpoch,
        const MirrorEpochs& mirrorEpochs,
        uint64_t cpuReclaimEpoch,
        UINT64 curFrame,
        bool allowCrossListSameFrame,
        UINT64 curXmemMapGen,
        UINT64 curTexMutationEpoch,
        bool& outIsGpuWritten,
        bool& outTrackInTable,
        bool& outRequireTexMutationEpoch) const noexcept
    {
        const auto& ways = seenTex[SeenTexSetIndex(rawRes)];
        for (size_t w = 0u; w < kSeenTexWays; ++w) {
            const auto& e = ways[w];
            if (e.rawRes != rawRes ||
                e.xcrdapiEpoch != xcrdapiEpoch ||
                e.vaInvalidationEpoch != mirrorEpochs.vaInvalidation ||
                e.recordEvictEpoch != mirrorEpochs.recordEvict ||
                e.deferredTexEvictEpoch != mirrorEpochs.deferredTexEvict ||
                (e.isGpuWritten && e.cpuReclaimEpoch != cpuReclaimEpoch)) {
                continue;
            }
            const bool sameList =
                e.list == &list &&
                e.bindingIdentity == list.bindingIdentity &&
                e.recordingGeneration == list.recordingGeneration &&
                e.cpuCopyMutationEpoch == list.cpuCopyMutationEpoch;
            const bool sameFrameCrossList =
                allowCrossListSameFrame &&
                e.lastRecencyFrame == curFrame &&
                e.cpuCopyMutationEpoch == 0ull &&
                e.xmemMapGen == curXmemMapGen &&
                (!e.requireTexMutationEpoch || e.texMutationEpoch == curTexMutationEpoch);
            if (!sameList && !sameFrameCrossList) {
                continue;
            }
            outIsGpuWritten = e.isGpuWritten;
            outTrackInTable = e.trackInTable;
            outRequireTexMutationEpoch = e.requireTexMutationEpoch;
            return true;
        }
        return false;
    }

    void MarkSeenTex(
        const ScarlettCommandList& list,
        const ID3D12Resource* rawRes,
        uint64_t xcrdapiEpoch,
        const MirrorEpochs& mirrorEpochs,
        uint64_t cpuReclaimEpoch,
        UINT64 curFrame,
        UINT64 curXmemMapGen,
        UINT64 curTexMutationEpoch,
        bool isGpuWritten,
        bool trackInTable,
        bool requireTexMutationEpoch) noexcept
    {
        const size_t setIdx = SeenTexSetIndex(rawRes);
        auto& ways = seenTex[setIdx];
        const UmaTexListSeenEntry entry{
            &list,
            list.bindingIdentity,
            list.recordingGeneration,
            list.cpuCopyMutationEpoch,
            xcrdapiEpoch,
            mirrorEpochs.vaInvalidation,
            mirrorEpochs.recordEvict,
            mirrorEpochs.deferredTexEvict,
            cpuReclaimEpoch,
            curXmemMapGen,
            curTexMutationEpoch,
            curFrame,
            rawRes,
            isGpuWritten,
            trackInTable,
            requireTexMutationEpoch};
        for (size_t w = 0u; w < kSeenTexWays; ++w) {
            if (ways[w].rawRes == rawRes) {
                ways[w] = entry;
                return;
            }
        }
        const size_t victim = static_cast<size_t>(nextSeenWay[setIdx]++ & (kSeenTexWays - 1u));
        ways[victim] = entry;
    }
};

UmaTexCoherencyTlsCache* GetUmaTexCoherencyTlsCache() noexcept
{
    thread_local std::unique_ptr<UmaTexCoherencyTlsCache> s_cache;
    if (!s_cache) {
        s_cache.reset(new (std::nothrow) UmaTexCoherencyTlsCache());
    }
    return s_cache.get();
}

} // namespace

// textureSummary != nullptr selects the summary path: the caller has
// already proven the summary complete, mirror-current and covering the
// requested range starting at relativeSlotStart. Token reading, the token
// digest/table-clean cache and InspectCpuMirrorSrv/GetDesc are then
// skipped; every dynamic per-resource fact still runs through
// syncUmaTextureResource below. nullptr keeps the exact token path.
static void SyncTranslatedTableUmaTexturesImpl(
    ScarlettCommandList& list,
    UINT64 titleHandle,
    UINT tableCount,
    bool& outRecordedUpload,
    const cmdlist_binding_detail::DescriptorTableScan* scan,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    const TableResourceAccessSummary* textureSummary,
    UINT relativeSlotStart = 0u) noexcept
{
    if (!list.descriptors || !list.descriptors->CpuCopyMirrorEnabled() ||
        titleHandle < 0x10000ull || tableCount == 0u) {
        return;
    }
    const bool canUpload = (list.umaUploader != nullptr && list.desktop != nullptr);
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    if (UINT64{tableCount} * sizeof(Bridge::CpuMirrorToken) > UINTPTR_MAX - titleHandle) {
        return;
    }
    UINT effectiveCount = tableCount;
    if (scan && scan->valid && scan->scannedCount >= tableCount && !scan->hasNonTokenNonZero) {
        if (scan->lastAnySrvSlot == 0u) {
            return;
        }
        effectiveCount = (std::min)(tableCount, scan->lastAnySrvSlot);
        if (effectiveCount == 0u) {
            return;
        }
    }

    UmaTexCoherencyTlsCache* const tlsCachePtr = GetUmaTexCoherencyTlsCache();
    if (!tlsCachePtr) {
        return;
    }
    g_tableUmaProf.texCalls.fetch_add(1ull, std::memory_order_relaxed);
    auto& tlsCache = *tlsCachePtr;
    auto& gpuWritten = pc_compat::GpuWrittenResourceTracker::Instance();
    auto& recency = pc_compat::srv_backing::UmaTextureRecencyTracker::Instance();
    const auto mirrorEpochs = list.descriptors->SnapshotMirrorEpochs();
    const uint64_t curXcrdapiEpoch = pc_compat::srv_backing::XcrdapiDirtyRangeTracker::Instance().CurrentEpoch();
    const UINT64 curFrame = CurrentTranslatedFrameIndex(list);
    // Require curFrame > 1 (at least one PresentX elapsed) so single-frame unit tests that
    // mutate CPU textures across command lists without PresentX always re-verify on new lists.
    const bool allowCrossListSameFrame =
        (curFrame > 1ull) && (list.cpuCopyMutationEpoch == 0ull);
    const UINT64 curTexMutationEpoch =
        list.resourceRegistry ? list.resourceRegistry->TextureMutationEpoch() : 0ull;
    const UINT64 curXmemMapGen =
        pc_compat::srv_backing::QueryXMemMappingGenerationSrv();
    const uint64_t curCpuReclaimEpoch = gpuWritten.CpuReclaimEpoch();

    // When the caller did not supply preScannedTokens (e.g. graphics tables after lazy/pending
    // materialization or small UI tables), read <= 256 tokens once into a local buffer so
    // the O(1) table cache still hits and miss iteration avoids re-reading title memory.
    std::array<Bridge::CpuMirrorToken, 256u> localTokens;
    std::span<const Bridge::CpuMirrorToken> effectiveTokens = preScannedTokens;
    bool localReadIncomplete = false;
    if (textureSummary == nullptr && effectiveTokens.size() < effectiveCount &&
        effectiveCount <= localTokens.size()) {
        const auto* source = reinterpret_cast<const Bridge::CpuMirrorToken*>(
            static_cast<UINT_PTR>(titleHandle));
        if (binding_detail::CopyTitleTableBytes(
                localTokens.data(), source, SIZE_T{effectiveCount} * sizeof(localTokens[0]))) {
            effectiveTokens = std::span<const Bridge::CpuMirrorToken>(localTokens.data(), effectiveCount);
        } else {
            localReadIncomplete = true;
            for (UINT i = 0u; i < effectiveCount; ++i) {
                if (!binding_detail::CopyTitleTableBytes(&localTokens[i], source + i, sizeof(localTokens[i]))) {
                    localTokens[i] = {};
                }
            }
            effectiveTokens = std::span<const Bridge::CpuMirrorToken>(localTokens.data(), effectiveCount);
        }
    }

    const bool hasCompletePreScan = textureSummary == nullptr && !localReadIncomplete &&
        (effectiveTokens.size() >= effectiveCount);
    uint64_t tableTokenDigest = 0ull;
    const size_t tableCacheSet = hasCompletePreScan
        ? UmaTexCoherencyTlsCache::TableSetIndex(list.descriptors.get(), titleHandle, effectiveCount)
        : 0u;
    if (hasCompletePreScan) {
        tableTokenDigest = HashMirrorTokens64(effectiveTokens.first(effectiveCount));
        auto& ways = tlsCache.tables[tableCacheSet];
        for (size_t w = 0u; w < UmaTexCoherencyTlsCache::kTableWays; ++w) {
            auto& tbl = ways[w];
            if (!tbl.valid ||
                tbl.descriptors != list.descriptors.get() ||
                tbl.titleHandle != titleHandle ||
                tbl.effectiveCount != effectiveCount ||
                tbl.tokenDigest != tableTokenDigest ||
                tbl.xcrdapiEpoch != curXcrdapiEpoch ||
                !MirrorEpochsRelevantEqual(tbl.mirrorEpochs, mirrorEpochs)) {
                continue;
            }
            if (tbl.hasGpuWrittenTex && tbl.cpuReclaimEpoch != curCpuReclaimEpoch) {
                tbl.valid = false;
                continue;
            }
            const bool sameList =
                tbl.list == &list &&
                tbl.bindingIdentity == list.bindingIdentity &&
                tbl.recordingGeneration == list.recordingGeneration &&
                tbl.cpuCopyMutationEpoch == list.cpuCopyMutationEpoch;
            const bool pureNonUmaTable =
                (tbl.uniqueTexCount == 0u && !tbl.hasGpuWrittenTex && !tbl.hasUnresolvedSlot);
            const bool sameFrameCrossList =
                allowCrossListSameFrame &&
                tbl.cpuCopyMutationEpoch == 0ull &&
                (!tbl.requireTexMutationEpoch || tbl.texMutationEpoch == curTexMutationEpoch) &&
                (pureNonUmaTable || (tbl.lastRecencyFrame == curFrame && tbl.xmemMapGen == curXmemMapGen));
            if (!sameList && !sameFrameCrossList) {
                continue;
            }
            if (tbl.uniqueTexCount > 0u && curFrame != 0ull && tbl.lastRecencyFrame != curFrame) {
                const UINT64 recFrame = SyncRecencyFrameForTranslatedDraw(list);
                for (UINT t = 0u; t < tbl.uniqueTexCount; ++t) {
                    if (ID3D12Resource* const rawTex = tbl.uniqueTex[t]) {
                        recency.NoteTouched(rawTex, recFrame);
                        cmdlist3d::uma_internal::NoteTextureTrueUsed(rawTex, recFrame);
                    }
                }
                tbl.lastRecencyFrame = curFrame;
            }
            g_tableUmaProf.tblHit.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
    }

    constexpr D3D12_RESOURCE_FLAGS kNativeHardGpuWrittenFlags =
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    constexpr D3D12_RESOURCE_FLAGS kTitleGpuWrittenFlags =
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    bool recencyFrameSynced = false;
    UINT64 recencyFrame = 0ull;
    const auto getXmemMapGen = [&]() noexcept -> UINT64 {
        return curXmemMapGen;
    };

    std::array<ID3D12Resource*, 128u> seenRes{};
    UINT seenResCount = 0u;
    auto markResSeen = [&](ID3D12Resource* resPtr) noexcept -> bool {
        for (UINT s = 0u; s < seenResCount; ++s) {
            if (seenRes[s] == resPtr) {
                return true;
            }
        }
        if (seenResCount < seenRes.size()) {
            seenRes[seenResCount++] = resPtr;
        }
        return false;
    };

    struct SeenTokenSlot {
        uint32_t kindAndGen = 0u;
        uint32_t recordId = 0u;
        uint32_t encodedStride = 0u;
        uint64_t contentHash = 0ull;
        uint64_t reserved = 0ull;
        bool used = false;
    };
    std::array<SeenTokenSlot, 128u> seenTokens{};
    auto markTokenSeen = [&](const Bridge::CpuMirrorToken& token) noexcept -> bool {
        const uint64_t h =
            (static_cast<uint64_t>(token.view.recordId) * 0x9E3779B97F4A7C15ull) ^
            (token.view.contentHash * 0xBF58476D1CE4E5B9ull) ^
            token.view.reserved;
        auto& slot = seenTokens[static_cast<size_t>(h >> 57u) & 127u];
        if (slot.used &&
            slot.kindAndGen == token.kindAndGen &&
            slot.recordId == token.view.recordId &&
            slot.encodedStride == token.view.encodedStride &&
            slot.contentHash == token.view.contentHash &&
            slot.reserved == token.view.reserved) {
            return true;
        }
        slot = SeenTokenSlot{
            token.kindAndGen, token.view.recordId, token.view.encodedStride,
            token.view.contentHash, token.view.reserved, true};
        return false;
    };

    bool tableEligibleForCleanCache = hasCompletePreScan && canUpload;
    bool tableHasUnresolvedSlot = false;
    bool tableHasGpuWrittenTex = false;
    bool tableRequireTexMutationEpoch = false;
    std::array<ID3D12Resource*, UmaTexTableCleanEntry::kMaxTrackedTextures> tableUniqueTex{};
    UINT tableUniqueTexCount = 0u;
    auto recordCleanTableTex = [&](ID3D12Resource* rawRes,
                                   bool isGpuWritten,
                                   bool requireTexMut) noexcept {
        if (requireTexMut) {
            tableRequireTexMutationEpoch = true;
        }
        if (isGpuWritten) {
            tableHasGpuWrittenTex = true;
            return;
        }
        if (!tableEligibleForCleanCache) {
            return;
        }
        for (UINT t = 0u; t < tableUniqueTexCount; ++t) {
            if (tableUniqueTex[t] == rawRes) {
                return;
            }
        }
        if (tableUniqueTexCount >= tableUniqueTex.size()) {
            tableEligibleForCleanCache = false;
            return;
        }
        tableUniqueTex[tableUniqueTexCount++] = rawRes;
    };

    // Shared per-resource UMA texture sync used by both the token path
    // below and the summary path: registry/backing resolution, GPU-written
    // and CPU-dirty (hash/upload) checks, recency and alias marking run
    // identically; only the way the resource/view was obtained differs.
    const auto syncUmaTextureResource = [&](ID3D12Resource* rawRes,
                                            const D3D12_RESOURCE_DESC& nativeDesc,
                                            bool tokenNeedsTexMut,
                                            UINT64 viewTitleAddr = 0ull) noexcept {
        if (!recencyFrameSynced) {
            recencyFrame = SyncRecencyFrameForTranslatedDraw(list);
            recencyFrameSynced = true;
        }

        const bool isBasicUploadableTexture =
            (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
             nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ||
             nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) &&
            nativeDesc.SampleDesc.Count <= 1u &&
            (nativeDesc.Flags & kNativeHardGpuWrittenFlags) == 0;
        if (!isBasicUploadableTexture) {
            if (tokenNeedsTexMut) {
                tableRequireTexMutationEpoch = true;
            }
            tlsCache.MarkSeenTex(
                list, rawRes, curXcrdapiEpoch, mirrorEpochs, curCpuReclaimEpoch,
                curFrame, curXmemMapGen, curTexMutationEpoch, true, false, tokenNeedsTexMut);
            return;
        }

        UINT64 titleBaseAddr = 0ull;
        UINT64 backingBytes = 0ull;
        D3D12_RESOURCE_DESC scarlettDesc{};
        bool fromResourceRegistry = false;
        bool hasUmaSource = false;
        if (list.resourceRegistry) {
            pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry regEntry{};
            if (list.resourceRegistry->ResolveByNative(rawRes, regEntry) &&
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
            if (list.srvBacking->ResolveUmaTextureByNative(rawRes, umaMeta) &&
                umaMeta.titleAddress != 0ull && umaMeta.backingBytes > 0ull) {
                titleBaseAddr = umaMeta.titleAddress;
                backingBytes = umaMeta.backingBytes;
                scarlettDesc = umaMeta.scarlettDesc;
                hasUmaSource = true;
            }
        }

        {
            // Sampled (1/1024 syncs): the dedicated query takes a stripe read
            // lock, too costly per sync on the hot path.
            static std::atomic<UINT64> s_syncSample{0ull};
            if ((s_syncSample.fetch_add(1ull, std::memory_order_relaxed) & 1023ull) == 0ull &&
                list.resourceRegistry && list.resourceRegistry->HasMultipleNativeBindings(rawRes)) {
                g_tableUmaProf.viewAddrMultiBinding.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        if (viewTitleAddr != 0ull && list.resourceRegistry) {
            g_tableUmaProf.viewAddrChecked.fetch_add(1ull, std::memory_order_relaxed);
            pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry byAddr{};
            pc_compat::ScarlettResourceAddressRegistry::ResolveOptions vaOpts{};
            vaOpts.preferredDimension = nativeDesc.Dimension;
            if (!list.resourceRegistry->ResolveAny(viewTitleAddr, byAddr, vaOpts)) {
                g_tableUmaProf.viewAddrUnresolved.fetch_add(1ull, std::memory_order_relaxed);
            } else if (byAddr.native.Get() != rawRes) {
                g_tableUmaProf.viewAddrNativeMismatch.fetch_add(1ull, std::memory_order_relaxed);
            } else if (hasUmaSource && titleBaseAddr != byAddr.baseAddress) {
                g_tableUmaProf.viewAddrBaseMismatch.fetch_add(1ull, std::memory_order_relaxed);
            }
        }

        const bool reqTexMutForEntry = tokenNeedsTexMut || !hasUmaSource;
        const bool isGpuWrittenTexture = hasUmaSource
            ? (((scarlettDesc.Flags & kTitleGpuWrittenFlags) != 0) ||
               gpuWritten.IsRangeWritten(rawRes, 0ull, UINT64_MAX))
            : ((nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0);
        if (isGpuWrittenTexture) {
            if (reqTexMutForEntry) {
                tableRequireTexMutationEpoch = true;
            }
            const bool trackGpuWritten =
                hasUmaSource && (scarlettDesc.Flags & kTitleGpuWrittenFlags) == 0;
            if (trackGpuWritten) {
                recordCleanTableTex(rawRes, true, reqTexMutForEntry);
            }
            tlsCache.MarkSeenTex(
                list, rawRes, curXcrdapiEpoch, mirrorEpochs, curCpuReclaimEpoch,
                curFrame, curXmemMapGen, curTexMutationEpoch, true, trackGpuWritten, reqTexMutForEntry);
            return;
        }

        recency.NoteTouched(rawRes, recencyFrame);
        cmdlist3d::uma_internal::NoteTextureTrueUsed(rawRes, recencyFrame);

        if (!canUpload || !hasUmaSource || scarlettDesc.Width == 0ull ||
            scarlettDesc.Dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN) {
            if (canUpload) {
                if (reqTexMutForEntry) {
                    tableRequireTexMutationEpoch = true;
                }
                tlsCache.MarkSeenTex(
                    list, rawRes, curXcrdapiEpoch, mirrorEpochs, curCpuReclaimEpoch,
                    curFrame, curXmemMapGen, curTexMutationEpoch, false, false, reqTexMutForEntry);
            }
            return;
        }

        auto& coherencyCache = pc_compat::srv_backing::UmaTextureCoherencyCache::Instance();
        pc_compat::srv_backing::UmaTextureCoherencyEntry cohEntry{};
        const bool found = coherencyCache.Lookup(rawRes, cohEntry);
        const bool sameMeta = found &&
            cohEntry.titleAddr == titleBaseAddr &&
            cohEntry.resolvedScarlettDesc.Width == scarlettDesc.Width &&
            cohEntry.resolvedScarlettDesc.Height == scarlettDesc.Height &&
            cohEntry.resolvedScarlettDesc.Dimension == scarlettDesc.Dimension &&
            cohEntry.resolvedScarlettDesc.DepthOrArraySize == scarlettDesc.DepthOrArraySize &&
            cohEntry.resolvedScarlettDesc.MipLevels == scarlettDesc.MipLevels &&
            cohEntry.resolvedScarlettDesc.Layout == scarlettDesc.Layout &&
            cohEntry.resolvedScarlettDesc.Format == scarlettDesc.Format;

        const auto noteClean = [&](bool verifiedUploadedNow) noexcept {
            if (verifiedUploadedNow) {
                recordCleanTableTex(rawRes, false, reqTexMutForEntry);
                tlsCache.MarkSeenTex(
                    list, rawRes, curXcrdapiEpoch, mirrorEpochs, curCpuReclaimEpoch,
                    curFrame, curXmemMapGen, curTexMutationEpoch, false, true, reqTexMutForEntry);
            } else {
                tableEligibleForCleanCache = false;
            }
        };

        // Streaming / mip-clamped / shared content-store textures created by ScarlettSrvBackingResolver
        // are owned by TextureContentStore and UmaStreamingRecheckRegistry. Never mutate shared
        // immutable resources in place or bypass streaming mip-range management with full-mip UploadTextureNow.
        if (!fromResourceRegistry) {
            if (pc_compat::srv_backing::TextureContentStore::Instance().IsResourceShared(rawRes) ||
                (sameMeta && (cohEntry.allocatedBaseMip > 0u || cohEntry.minUploadedMip > 0u))) {
                noteClean(true);
                return;
            }
        }
        // Same-frame skip covers both uploaded and verified all-zero textures (avoiding repeated
        // full-memory hashing/zero-scans across command lists when xcrdapiWriteEpoch and xmemMapGen
        // are unchanged). Cross-frame content is always digest-verified below: the global write
        // epoch does not observe direct CPU writes that bypass RecordCpuWriteRange, so an
        // epoch-only cross-frame skip would keep stale bytes indefinitely.
        const bool uploadedFull = sameMeta && cohEntry.uploaded && cohEntry.minUploadedMip == 0u;
        const bool verifiedAllZeroFull = sameMeta && !cohEntry.uploaded && cohEntry.hasDigest &&
            cohEntry.digestBytes > 0ull && cohEntry.digestBytes == cohEntry.totalBytes;
        if (uploadedFull || verifiedAllZeroFull) {
            const bool allowRegistryFastSkip = !fromResourceRegistry || allowCrossListSameFrame;
            if (allowRegistryFastSkip &&
                recencyFrame != 0ull &&
                cohEntry.lastCheckedFrame == recencyFrame &&
                cohEntry.xcrdapiWriteEpoch == curXcrdapiEpoch &&
                (!fromResourceRegistry || cohEntry.lastCheckedXmemGen == getXmemMapGen())) {
                g_tableUmaProf.cohFastHit.fetch_add(1ull, std::memory_order_relaxed);
                noteClean(true);
                return;
            }
        }

        pc_compat::ScarlettTextureLayout layout{};
        if (pc_compat::ComputeScarlettTextureLayout(scarlettDesc, layout) != S_OK ||
            layout.totalSizeBytes == 0u || layout.mipLevels == 0u) {
            tableEligibleForCleanCache = false;
            return;
        }
        const UINT nativeMips = (std::max)(UINT{1u}, static_cast<UINT>(nativeDesc.MipLevels));
        const UINT nativeSlices = (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
            ? 1u
            : (std::max)(UINT{1u}, static_cast<UINT>(nativeDesc.DepthOrArraySize));
        const UINT totalSubresources = nativeMips * nativeSlices;
        const UINT64 fullBytes = static_cast<UINT64>(layout.totalSizeBytes);
        const UINT64 mip0End =
            static_cast<UINT64>(layout.mips[0].offsetBytes) + static_cast<UINT64>(layout.mips[0].sizeBytes);
        UINT64 checkBytes = 0ull;
        UINT64 cpuVa = 0ull;
        UINT uploadSubresources = 1u;
        if (fullBytes <= backingBytes && ProbeUmaTextureRangeReadable(titleBaseAddr, fullBytes, cpuVa)) {
            checkBytes = fullBytes;
            uploadSubresources = totalSubresources;
        } else if (mip0End > 0ull && mip0End <= backingBytes &&
                   ProbeUmaTextureRangeReadable(titleBaseAddr, mip0End, cpuVa)) {
            checkBytes = mip0End;
            uploadSubresources = 1u;
        } else {
            // Unmapped/unreadable placeholder texture: mark seen for this list / (curFrame, xmemMapGen)
            // so we stop re-probing on every dispatch while still re-checking on any xmem remap or next frame.
            g_tableUmaProf.texUnread.fetch_add(1ull, std::memory_order_relaxed);
            noteClean(true);
            return;
        }

        const bool effectivePinned = (found && !cohEntry.fromRegistry) ? cohEntry.isPinned : false;
        const bool fullDigest = pc_compat::srv_backing::ShouldUseFullUmaTextureDigest(
            checkBytes, scarlettDesc.Format, effectivePinned);
        uint64_t curLo = 0ull;
        uint64_t curHi = 0ull;
        g_tableUmaProf.texHash.fetch_add(1ull, std::memory_order_relaxed);
        if (!pc_compat::srv_backing::SafeHashUmaBytes128(cpuVa, checkBytes, fullDigest, curLo, curHi)) {
            tableEligibleForCleanCache = false;
            return;
        }

        // srv_backing entries store the full layout byte count in totalBytes while leaving
        // digestBytes zero until explicitly updated; treat totalBytes as the fallback length.
        const UINT64 effectiveDigestBytes =
            (cohEntry.digestBytes != 0ull) ? cohEntry.digestBytes : cohEntry.totalBytes;
        const bool bytesMatch = sameMeta &&
            ((cohEntry.uploaded && cohEntry.minUploadedMip == 0u) ||
             (!cohEntry.uploaded && cohEntry.hasDigest)) &&
            effectiveDigestBytes == checkBytes;
        if (bytesMatch && cohEntry.hasDigest && cohEntry.digestLo == curLo && cohEntry.digestHi == curHi) {
            if (recencyFrame != 0ull) {
                coherencyCache.NoteCheckedFrame(rawRes, recencyFrame, curXcrdapiEpoch, getXmemMapGen());
            }
            noteClean(uploadSubresources == totalSubresources);
            return;
        }

        const bool prevHasUploaded = sameMeta && cohEntry.uploaded;
        const auto recordDigest = [&](bool uploaded) noexcept {
            if (fromResourceRegistry) {
                pc_compat::ScarlettResourceAddressRegistry::SpanMetadata liveMeta{};
                if (list.resourceRegistry &&
                    list.resourceRegistry->TryPeekByNativeMetadata(rawRes, liveMeta)) {
                    coherencyCache.UpdateDigestOrInsert(
                        rawRes, titleBaseAddr, fullBytes, checkBytes, scarlettDesc,
                        curLo, curHi, uploaded);
                    if (recencyFrame != 0ull) {
                        coherencyCache.NoteCheckedFrame(
                            rawRes, recencyFrame, curXcrdapiEpoch, getXmemMapGen());
                    }
                }
            } else {
                coherencyCache.UpdateDigestIfPresent(rawRes, checkBytes, true, curLo, curHi, uploaded, 0u);
                if (recencyFrame != 0ull) {
                    coherencyCache.NoteCheckedFrame(rawRes, recencyFrame, curXcrdapiEpoch, getXmemMapGen());
                }
            }
        };

        const bool skipIfAllZero = !prevHasUploaded;
        const bool trackedOnList = list.textureStates.IsTracked(rawRes);
        // RecordTextureUpload retains only its staging buffer, not the
        // destination. Take the destination keep-alive before recording any
        // upload command; if registration fails, record nothing and leave
        // the entry unmarked instead of stranding recorded commands.
        if (!RetainResource(list, rawRes)) {
            noteClean(false);
            return;
        }
        HRESULT uploadHr = E_FAIL;
        bool usedInlineRecord = false;
        g_tableUmaProf.texUpload.fetch_add(1ull, std::memory_order_relaxed);
        if (!trackedOnList && uploadSubresources == totalSubresources) {
            uploadHr = list.umaUploader->UploadTextureNow(
                *rawRes, scarlettDesc, reinterpret_cast<const void*>(static_cast<UINT_PTR>(cpuVa)),
                D3D12_RESOURCE_STATE_COMMON, skipIfAllZero, &layout);
        }
        if (FAILED(uploadHr)) {
            if (trackedOnList) {
                list.textureStates.RestoreResource(*list.desktop.Get(), rawRes);
            }
            uploadHr = list.umaUploader->RecordTextureUpload(
                *list.desktop.Get(), *rawRes, scarlettDesc,
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(cpuVa)),
                D3D12_RESOURCE_STATE_COMMON, list.transferResources,
                0u, uploadSubresources, skipIfAllZero, &layout);
            usedInlineRecord = (uploadHr == S_OK);
        }
        if (uploadHr == S_OK) {
            pc_compat::uma_upload::NotifySubresourceDedupInvalidated(rawRes);
            pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(rawRes);
            if (usedInlineRecord) {
                outRecordedUpload = true;
            }
            if (uploadSubresources == totalSubresources) {
                recordDigest(true);
                noteClean(true);
            } else {
                coherencyCache.UpdateDigestIfPresent(rawRes, 0ull, false, 0ull, 0ull, false, UINT_MAX);
                noteClean(false);
            }
            if (TraceTranslatedGfxDrawsEnabled()) {
                static std::atomic<UINT64> s_umaSyncUploads{0ull};
                const UINT64 seq = s_umaSyncUploads.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                if (seq <= 16ull || (seq & (seq - 1ull)) == 0ull) {
                    pc_compat::Trace(
                        "[pc_compat][translated-uma-sync] #%llu res=%p reg=%u fmt=%u %llux%u "
                        "bytes=%llu subres=%u va=0x%llX",
                        static_cast<unsigned long long>(seq), static_cast<const void*>(rawRes),
                        fromResourceRegistry ? 1u : 0u, static_cast<UINT>(nativeDesc.Format),
                        static_cast<unsigned long long>(nativeDesc.Width), nativeDesc.Height,
                        static_cast<unsigned long long>(checkBytes), uploadSubresources,
                        static_cast<unsigned long long>(titleBaseAddr));
                }
            }
        } else if (uploadHr == S_FALSE && skipIfAllZero && uploadSubresources == totalSubresources) {
            // Verified all-zero CPU backing: record the exact all-zero digest (uploaded=false)
            // and mark clean for this command list / frame so we don't re-hash, re-scan, or
            // poison UmaTexTableCleanEntry on every subsequent dispatch.
            g_tableUmaProf.texAllZero.fetch_add(1ull, std::memory_order_relaxed);
            recordDigest(false);
            noteClean(true);
        } else {
            noteClean(false);
        }
    };

    const auto syncToken = [&](const Bridge::CpuMirrorToken& token) noexcept {
        if (token.magic != Bridge::kCpuMirrorTokenMagic) {
            return;
        }
        const uint8_t kind = static_cast<uint8_t>(token.kindAndGen & 0xFu);
        if (kind == Bridge::kCpuMirrorKindNone ||
            kind == Bridge::kCpuMirrorKindCbv ||
            kind == Bridge::kCpuMirrorKindUav ||
            kind == Bridge::kCpuMirrorKindLazyUav) {
            return;
        }
        // Non-pending SRV/LazySrv tokens with non-zero encodedStride are guaranteed
        // D3D12_SRV_DIMENSION_BUFFER (ViewStride returns 0 for every texture view).
        const bool isPending = Bridge::IsPendingRawToken(token);
        const bool tokenNeedsTexMut = isPending || (kind == Bridge::kCpuMirrorKindDeferredUmaTex);
        if (!isPending &&
            (kind == Bridge::kCpuMirrorKindSrv || kind == Bridge::kCpuMirrorKindLazySrv) &&
            token.view.encodedStride != 0u) {
            g_tableUmaProf.bufStrideSkip.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
        if (markTokenSeen(token)) {
            g_tableUmaProf.tokDedupSkip.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
        bool cachedIsNonTex = false;
        ID3D12Resource* cachedRawRes = nullptr;
        if (tlsCache.LookupResolvedToken(
                list.descriptors.get(), token, mirrorEpochs, curTexMutationEpoch,
                cachedIsNonTex, cachedRawRes)) {
            if (tokenNeedsTexMut) {
                tableRequireTexMutationEpoch = true;
            }
            if (cachedIsNonTex) {
                g_tableUmaProf.nonTexCacheHit.fetch_add(1ull, std::memory_order_relaxed);
                return;
            }
            if (cachedRawRes) {
                // Fast lock-free path: never dereferences cachedRawRes; uses it solely as an
                // opaque key guarded by recordEvict/vaInvalidation/deferredTexEvict/reclaim epochs.
                bool seenGpuWritten = false;
                bool seenTrackInTable = false;
                bool seenReqTexMut = false;
                if (tlsCache.LookupSeenTex(
                        list, cachedRawRes, curXcrdapiEpoch, mirrorEpochs, curCpuReclaimEpoch,
                        curFrame, allowCrossListSameFrame, curXmemMapGen, curTexMutationEpoch,
                        seenGpuWritten, seenTrackInTable, seenReqTexMut)) {
                    if (seenReqTexMut || tokenNeedsTexMut) {
                        tableRequireTexMutationEpoch = true;
                    }
                    if (!markResSeen(cachedRawRes) && seenTrackInTable) {
                        recordCleanTableTex(cachedRawRes, seenGpuWritten, seenReqTexMut || tokenNeedsTexMut);
                    }
                    g_tableUmaProf.seenHit.fetch_add(1ull, std::memory_order_relaxed);
                    return;
                }
                D3D12_SRV_DIMENSION revalidatedDim = D3D12_SRV_DIMENSION_UNKNOWN;
                ComPtr<ID3D12Resource> revalidatedRes;
                if (list.descriptors->TryRevalidateCpuMirrorSrvResource(
                        token, cachedRawRes, revalidatedDim, revalidatedRes) &&
                    revalidatedRes &&
                    revalidatedDim != D3D12_SRV_DIMENSION_UNKNOWN &&
                    revalidatedDim != D3D12_SRV_DIMENSION_BUFFER &&
                    revalidatedDim != D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE &&
                    revalidatedDim != D3D12_SRV_DIMENSION_TEXTURE2DMS &&
                    revalidatedDim != D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) {
                    g_tableUmaProf.revalidateHits.fetch_add(1ull, std::memory_order_relaxed);
                    ID3D12Resource* const rawRes = revalidatedRes.Get();
                    if (markResSeen(rawRes)) {
                        if (tokenNeedsTexMut) {
                            tableRequireTexMutationEpoch = true;
                        }
                        return;
                    }
                    syncUmaTextureResource(rawRes, rawRes->GetDesc(), tokenNeedsTexMut);
                    return;
                }
                g_tableUmaProf.revalidateFallbacks.fetch_add(1ull, std::memory_order_relaxed);
            }
        }

        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        ComPtr<ID3D12Resource> res;
        g_tableUmaProf.inspectCalls.fetch_add(1ull, std::memory_order_relaxed);
        list.descriptors->InspectCpuMirrorSrv(token, srvDesc, res);
        if (!res) {
            tableHasUnresolvedSlot = true;
            tableRequireTexMutationEpoch = true;
            return;
        }
        if (srvDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER ||
            srvDesc.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE ||
            srvDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS ||
            srvDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) {
            if (tokenNeedsTexMut) {
                tableRequireTexMutationEpoch = true;
            }
            tlsCache.MarkResolvedToken(
                list.descriptors.get(), token, mirrorEpochs, curTexMutationEpoch,
                /*isNonTex=*/true, nullptr);
            return;
        }

        ID3D12Resource* const rawRes = res.Get();
        // cachedRawRes is the resource pointer recorded by the resolved-token
        // lookup above, whose LookupSeenTex already missed for this token
        // (a hit returns earlier). When Inspect returned that same pointer,
        // the resolved entry already exists and nothing between the two
        // lookups mutates the seen-tex cache, so the duplicate
        // MarkResolvedToken write and the second LookupSeenTex are omitted
        // and the first miss stands. Any other pointer keeps both, with
        // this MarkResolvedToken as the first write for the token.
        const bool reuseFirstSeenMiss = cachedRawRes != nullptr && rawRes == cachedRawRes;
        if (!reuseFirstSeenMiss) {
            tlsCache.MarkResolvedToken(
                list.descriptors.get(), token, mirrorEpochs, curTexMutationEpoch,
                /*isNonTex=*/false, rawRes);
        }
        if (markResSeen(rawRes)) {
            if (tokenNeedsTexMut) {
                tableRequireTexMutationEpoch = true;
            }
            return;
        }

        bool seenGpuWritten = false;
        bool seenTrackInTable = false;
        bool seenReqTexMut = false;
        if (!reuseFirstSeenMiss && tlsCache.LookupSeenTex(
                list, rawRes, curXcrdapiEpoch, mirrorEpochs, curCpuReclaimEpoch,
                curFrame, allowCrossListSameFrame, curXmemMapGen, curTexMutationEpoch,
                seenGpuWritten, seenTrackInTable, seenReqTexMut)) {
            if (seenReqTexMut || tokenNeedsTexMut) {
                tableRequireTexMutationEpoch = true;
            }
            if (seenTrackInTable) {
                recordCleanTableTex(rawRes, seenGpuWritten, seenReqTexMut || tokenNeedsTexMut);
            }
            g_tableUmaProf.seenHit.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }

        syncUmaTextureResource(rawRes, rawRes->GetDesc(), tokenNeedsTexMut);
    };

    if (textureSummary != nullptr) {
        // Summary path. The overload already validated every entry in the
        // requested range (known view facts within the native resource
        // window, ascending slots), and the range starts at relative slot
        // relativeSlotStart, so entries in
        // [relativeSlotStart, relativeSlotStart + effectiveCount) are
        // exactly the requested texture accesses; a wide summary entry at
        // slot 0 is never substituted for another slot. UAV views never
        // upload here and MSAA / buffer / raytracing views are not UMA
        // textures, mirroring the token path above; each remaining SRV
        // resource runs the full dynamic sync (registry/backing,
        // GPU-written, recency, coherency hash/upload) through
        // syncUmaTextureResource.
        const bool summaryNeedsTexMut = textureSummary->hasPendingRaw;
        const UINT summaryRangeEnd = relativeSlotStart + effectiveCount;
        for (const auto& entry : textureSummary->textureEntries) {
            if (entry.slot < relativeSlotStart) {
                continue;
            }
            if (entry.slot >= summaryRangeEnd) {
                break;
            }
            if (entry.isUav) {
                continue;
            }
            using TexDim = TextureViewDimension;
            if (entry.viewDimension == TexDim::Texture2DMS ||
                entry.viewDimension == TexDim::Texture2DMSArray ||
                entry.viewDimension == TexDim::Buffer ||
                entry.viewDimension == TexDim::RaytracingAccelerationStructure) {
                continue;
            }
            ID3D12Resource* const rawRes = entry.resource;
            if (rawRes == nullptr || markResSeen(rawRes)) {
                continue;
            }
            bool seenGpuWritten = false;
            bool seenTrackInTable = false;
            bool seenReqTexMut = false;
            if (tlsCache.LookupSeenTex(
                    list, rawRes, curXcrdapiEpoch, mirrorEpochs, curCpuReclaimEpoch,
                    curFrame, allowCrossListSameFrame, curXmemMapGen, curTexMutationEpoch,
                    seenGpuWritten, seenTrackInTable, seenReqTexMut)) {
                if (seenReqTexMut || summaryNeedsTexMut) {
                    tableRequireTexMutationEpoch = true;
                }
                if (seenTrackInTable) {
                    recordCleanTableTex(rawRes, seenGpuWritten, seenReqTexMut || summaryNeedsTexMut);
                }
                g_tableUmaProf.seenHit.fetch_add(1ull, std::memory_order_relaxed);
                continue;
            }
            syncUmaTextureResource(rawRes, entry.nativeDesc, summaryNeedsTexMut, entry.titleAddr);
        }
        return;
    }

    const UINT preCount = (std::min)(effectiveCount, static_cast<UINT>(effectiveTokens.size()));
    for (UINT i = 0u; i < preCount; ++i) {
        syncToken(effectiveTokens[i]);
    }
    if (preCount >= effectiveCount) {
        if (tableEligibleForCleanCache) {
            auto& ways = tlsCache.tables[tableCacheSet];
            size_t targetWay = SIZE_MAX;
            for (size_t w = 0u; w < UmaTexCoherencyTlsCache::kTableWays; ++w) {
                if (ways[w].valid &&
                    ways[w].descriptors == list.descriptors.get() &&
                    ways[w].titleHandle == titleHandle &&
                    ways[w].effectiveCount == effectiveCount) {
                    targetWay = w;
                    break;
                }
            }
            if (targetWay == SIZE_MAX) {
                targetWay = static_cast<size_t>(
                    tlsCache.nextTableWay[tableCacheSet]++ & (UmaTexCoherencyTlsCache::kTableWays - 1u));
            }
            auto& slot = ways[targetWay];
            slot.valid = true;
            slot.hasUnresolvedSlot = tableHasUnresolvedSlot;
            slot.hasGpuWrittenTex = tableHasGpuWrittenTex;
            slot.requireTexMutationEpoch = tableRequireTexMutationEpoch;
            slot.list = &list;
            slot.bindingIdentity = list.bindingIdentity;
            slot.recordingGeneration = list.recordingGeneration;
            slot.descriptors = list.descriptors.get();
            slot.titleHandle = titleHandle;
            slot.effectiveCount = effectiveCount;
            slot.tokenDigest = tableTokenDigest;
            slot.mirrorEpochs = mirrorEpochs;
            slot.xcrdapiEpoch = curXcrdapiEpoch;
            slot.cpuReclaimEpoch = curCpuReclaimEpoch;
            slot.cpuCopyMutationEpoch = list.cpuCopyMutationEpoch;
            slot.xmemMapGen = curXmemMapGen;
            slot.texMutationEpoch = curTexMutationEpoch;
            slot.lastRecencyFrame = curFrame;
            slot.uniqueTexCount = tableUniqueTexCount;
            for (UINT t = 0u; t < tableUniqueTexCount; ++t) {
                slot.uniqueTex[t] = tableUniqueTex[t];
            }
        }
        return;
    }

    for (UINT first = preCount; first < effectiveCount;) {
        const UINT count = (std::min)(static_cast<UINT>(localTokens.size()), effectiveCount - first);
        const auto* source = reinterpret_cast<const Bridge::CpuMirrorToken*>(
            static_cast<UINT_PTR>(titleHandle + UINT64{first} * sizeof(Bridge::CpuMirrorToken)));
        if (binding_detail::CopyTitleTableBytes(
                localTokens.data(), source, SIZE_T{count} * sizeof(localTokens[0]))) {
            for (UINT i = 0u; i < count; ++i) {
                syncToken(localTokens[i]);
            }
        } else {
            // A chunk may straddle an inaccessible page. Visit every readable slot.
            for (UINT i = 0u; i < count; ++i) {
                if (binding_detail::CopyTitleTableBytes(&localTokens[i], source + i, sizeof(localTokens[i]))) {
                    syncToken(localTokens[i]);
                }
            }
        }
        first += count;
    }
}

void SyncTranslatedTableUmaTextures(
    ScarlettCommandList& list,
    UINT64 titleHandle,
    UINT tableCount,
    bool& outRecordedUpload,
    const cmdlist_binding_detail::DescriptorTableScan* scan,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens) noexcept
{
    SyncTranslatedTableUmaTexturesImpl(
        list, titleHandle, tableCount, outRecordedUpload, scan, preScannedTokens, nullptr);
}

namespace {

bool IsUploadCandidateTextureSummaryEntry(const TextureAccessEntry& entry) noexcept
{
    const D3D12_RESOURCE_DESC& nativeDesc = entry.nativeDesc;
    using TexDim2 = TextureViewDimension;
    return !entry.isUav &&
        entry.viewDimension != TexDim2::Texture2DMS &&
        entry.viewDimension != TexDim2::Texture2DMSArray &&
        entry.viewDimension != TexDim2::Buffer &&
        entry.viewDimension != TexDim2::RaytracingAccelerationStructure &&
        (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
         nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
         nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) &&
        nativeDesc.SampleDesc.Count <= 1u &&
        (nativeDesc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                             D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) == 0;
}

bool IsTextureSummaryLiveUmaSourceCurrent(
    const ScarlettCommandList& list,
    const TextureAccessEntry& entry) noexcept
{
    if (!IsUploadCandidateTextureSummaryEntry(entry)) {
        return true;
    }
    if (entry.resource == nullptr || entry.titleAddr < 0x10000ull) {
        return false;
    }
    if (list.resourceRegistry) {
        pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry regEntry{};
        if (list.resourceRegistry->ResolveByNative(entry.resource, regEntry) &&
            regEntry.baseAddress != 0ull && regEntry.backingBytes > 0ull) {
            return entry.titleAddr >= regEntry.baseAddress &&
                (entry.titleAddr - regEntry.baseAddress) < regEntry.backingBytes;
        }
    }
    if (list.srvBacking) {
        pc_compat::ScarlettSrvBackingResolver::UmaTextureMeta umaMeta{};
        if (list.srvBacking->ResolveUmaTextureByNative(entry.resource, umaMeta) &&
            umaMeta.titleAddress != 0ull && umaMeta.backingBytes > 0ull) {
            return entry.titleAddr >= umaMeta.titleAddress &&
                (entry.titleAddr - umaMeta.titleAddress) < umaMeta.backingBytes;
        }
    }
    return false;
}

// Re-checks one published texture entry against its own native resource
// window. Any inconsistency (unknown facts, out-of-range mip/array/W
// window, impossible plane) rejects the whole
// summary path so the caller falls back to the exact token path.
bool IsTextureSummaryEntryValid(const TextureAccessEntry& entry) noexcept
{
    if (!entry.viewKnown || entry.resource == nullptr) {
        return false;
    }
    const D3D12_RESOURCE_DESC& nativeDesc = entry.nativeDesc;
    if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN ||
        nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return false;
    }
    const UINT nativeMips = (std::max)(1u, static_cast<UINT>(nativeDesc.MipLevels));
    if (entry.firstMipLevel >= nativeMips) {
        return false;
    }
    if (entry.mipLevelCount != 0u &&
        static_cast<UINT64>(entry.firstMipLevel) + entry.mipLevelCount > nativeMips) {
        return false;
    }
    const UINT nativeSlices = (std::max)(1u, static_cast<UINT>(nativeDesc.DepthOrArraySize));
    using TexDim = TextureViewDimension;
    switch (entry.viewDimension) {
    case TexDim::Texture1D:
    case TexDim::Texture2D:
    case TexDim::Texture2DMS:
        if (entry.firstArraySlice != 0u || entry.arraySliceCount != 1u) {
            return false;
        }
        break;
    case TexDim::Texture1DArray:
    case TexDim::Texture2DArray:
    case TexDim::Texture2DMSArray:
    case TexDim::Texture3D:
        // For Texture3D the array fields carry the W-slice window.
        if (entry.firstArraySlice >= nativeSlices) {
            return false;
        }
        if (entry.arraySliceCount != 0u &&
            static_cast<UINT64>(entry.firstArraySlice) + entry.arraySliceCount > nativeSlices) {
            return false;
        }
        break;
    case TexDim::TextureCube:
        if (entry.firstArraySlice != 0u || entry.arraySliceCount != 1u || nativeSlices < 6u) {
            return false;
        }
        break;
    case TexDim::TextureCubeArray:
        if (entry.firstArraySlice >= nativeSlices) {
            return false;
        }
        if (entry.arraySliceCount != 0u &&
            static_cast<UINT64>(entry.firstArraySlice) + 6ull * entry.arraySliceCount > nativeSlices) {
            return false;
        }
        break;
    case TexDim::Buffer:
    case TexDim::RaytracingAccelerationStructure:
        break;
    case TexDim::Unknown:
        return false;
    }
    const bool uploadCandidate = IsUploadCandidateTextureSummaryEntry(entry);
    if (uploadCandidate && entry.titleAddr < 0x10000ull) {
        // No publication-time backing address to cross-check the dynamic
        // registry resolution against; keep the exact token path.
        return false;
    }
    if (entry.planeSlice > 1u) {
        return false;
    }
    if (entry.planeSlice == 1u) {
        if (entry.viewDimension != TexDim::Texture2D &&
            entry.viewDimension != TexDim::Texture2DArray) {
            return false;
        }
        const DXGI_FORMAT effFmt = entry.viewFormat != DXGI_FORMAT_UNKNOWN
            ? entry.viewFormat : nativeDesc.Format;
        if (effFmt != DXGI_FORMAT_R24G8_TYPELESS &&
            effFmt != DXGI_FORMAT_R32G8X24_TYPELESS) {
            return false;
        }
    }
    return true;
}

} // namespace

// Summary-aware entry point used by translated graphics callers that hold
// the DynamicTableLease behind the table. When the lease summary is
// complete for the requested range, texture-source-current, and proves
// there is no texture SRV/UAV to sync, token reading and digest work are
// skipped. When it proves complete texture access with valid view facts
// and live UMA backing in range, the summary path consumes textureEntries
// directly. Every other case keeps the exact existing token path.
void SyncTranslatedTableUmaTextures(
    ScarlettCommandList& list,
    UINT64 titleHandle,
    UINT tableCount,
    bool& outRecordedUpload,
    const cmdlist_binding_detail::DescriptorTableScan* scan,
    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens,
    const TableResourceAccessSummary* accessSummary,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease,
    UINT relativeSlotStart) noexcept
{
    // The requested range is
    // [relativeSlotStart, relativeSlotStart + tableCount) inside the
    // summary. Full-table and prefix callers pass 0; root-indexed
    // single-slot preparation passes its actual relative index, so a
    // wide summary is consumed at that slot and never read as slot 0.
    const UINT64 rangeEnd64 = UINT64{relativeSlotStart} + tableCount;
    const bool summaryCandidate = accessSummary != nullptr && lease != nullptr &&
        lease->ResourceAccessSummary().get() == accessSummary &&
        accessSummary->summaryId != 0ull &&
        rangeEnd64 <= UINT32_MAX &&
        accessSummary->coveredSlotCount >= static_cast<UINT>(rangeEnd64) &&
        !accessSummary->hasDynamicOrUnresolvedSlot &&
        list.descriptors;
    const UINT64 curRegTexEpoch = list.resourceRegistry
        ? list.resourceRegistry->TextureMutationEpoch() : 0ull;
    const bool summaryOwned = summaryCandidate &&
        list.descriptors->IsAccessSummaryTextureSourceCurrent(
            lease, *accessSummary, curRegTexEpoch, list.resourceRegistry != nullptr);
    if (!summaryOwned) {
        if (summaryCandidate) {
            g_tableUmaProf.summarySourceRejects.fetch_add(1ull, std::memory_order_relaxed);
        }
        SyncTranslatedTableUmaTexturesImpl(
            list, titleHandle, tableCount, outRecordedUpload, scan, preScannedTokens, nullptr);
        return;
    }
    if (!accessSummary->hasTextureSrvOrUav) {
        return;
    }
    const UINT rangeEnd = static_cast<UINT>(rangeEnd64);
    bool entriesValid = accessSummary->hasCompleteTextureAccess;
    if (entriesValid) {
        UINT prevSlot = 0u;
        bool firstEntry = true;
        for (const auto& entry : accessSummary->textureEntries) {
            if (!firstEntry && entry.slot < prevSlot) {
                entriesValid = false;
                break;
            }
            firstEntry = false;
            prevSlot = entry.slot;
            if (entry.slot < relativeSlotStart || entry.slot >= rangeEnd) {
                continue; // outside the requested range (prefix reuse or later slots)
            }
            if (entry.slot >= accessSummary->coveredSlotCount ||
                !IsTextureSummaryEntryValid(entry)) {
                entriesValid = false;
                break;
            }
            if (!IsTextureSummaryLiveUmaSourceCurrent(list, entry)) {
                g_tableUmaProf.summarySourceRejects.fetch_add(1ull, std::memory_order_relaxed);
                entriesValid = false;
                break;
            }
        }
    }
    if (!entriesValid) {
        g_tableUmaProf.summaryFallbacks.fetch_add(1ull, std::memory_order_relaxed);
        SyncTranslatedTableUmaTexturesImpl(
            list, titleHandle, tableCount, outRecordedUpload, scan, preScannedTokens, nullptr);
        return;
    }
    g_tableUmaProf.summaryCalls.fetch_add(1ull, std::memory_order_relaxed);
    SyncTranslatedTableUmaTexturesImpl(
        list, titleHandle, tableCount, outRecordedUpload, scan, preScannedTokens, accessSummary,
        relativeSlotStart);
}

bool RetainResource(ScarlettCommandList& list, ID3D12Resource* resource) noexcept
{
    return list.RetainTransferResource(resource);
}

void RecordTranslatedFrameDrawCounters(const ScarlettCommandList& list, bool isMesh) noexcept
{
    if (!list.activePassShared) {
        return;
    }
    list.activePassShared->translatedDrawsThisFrame.fetch_add(1ull, std::memory_order_relaxed);
    RecordFramewaitsDraw();
    if (isMesh) {
        list.activePassShared->translatedMeshDrawsThisFrame.fetch_add(1ull, std::memory_order_relaxed);
        list.activePassShared->translated3dDrawsThisFrame.fetch_add(1ull, std::memory_order_relaxed);
    } else if (list.clearAttachments.depth.resource != nullptr &&
               (list.clearAttachments.count >= 2u || list.clearAttachments.count == 0u)) {
        list.activePassShared->translated3dDrawsThisFrame.fetch_add(1ull, std::memory_order_relaxed);
    }
}

void ResolveGraphicsDescriptorHeaps(
    const ScarlettCommandList& list,
    ID3D12DescriptorHeap*& outViewHeap,
    ID3D12DescriptorHeap*& outSamplerHeap) noexcept
{
    const UINT count = (std::min)(
        list.activeDesktopDescriptorHeapCount,
        static_cast<UINT>(list.activeDesktopDescriptorHeaps.size()));
    const auto heaps = binding_detail::ResolveBoundDescriptorHeaps(
        {list.activeDesktopDescriptorHeaps.data(), count});
    outViewHeap = heaps.view;
    outSamplerHeap = heaps.sampler;
}

bool ValidateGraphicsStrideBuffer(
    ID3D12Resource* strideBuffer,
    D3D12_GPU_VIRTUAL_ADDRESS& outVa,
    UINT64& outBytes) noexcept
{
    outVa = 0ull;
    outBytes = 0ull;
    if (!strideBuffer) return true;
    const auto desc = strideBuffer->GetDesc();
    const auto va = strideBuffer->GetGPUVirtualAddress();
    constexpr UINT64 strideBytes = UINT64{gfx::kStrideDwords} * sizeof(UINT);
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || desc.Width < strideBytes ||
        (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 || !va) {
        return false;
    }
    outVa = va;
    outBytes = desc.Width;
    return true;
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

void TraceResult(const ScarlettCommandList& list, const TranslatedGraphicsCommand& command,
                 TraceKind kind, const char* reason, UINT64 a, UINT64 b) noexcept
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

} // namespace translated_gfx_detail

using namespace translated_gfx_detail;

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

void GetTranslatedGraphicsTelemetryWithSkipBreakdown(
    UINT64& execIndexed, UINT64& execInstanced, UINT64& execMesh, UINT64& noOverlay,
    gfx::TranslatedGraphicsSkipBreakdown& breakdown) noexcept
{
    execIndexed = g_translatedGfxCounters.execDrawIndexed.load(std::memory_order_relaxed);
    execInstanced = g_translatedGfxCounters.execDrawInstanced.load(std::memory_order_relaxed);
    execMesh = g_translatedGfxCounters.execDispatchMesh.load(std::memory_order_relaxed);
    noOverlay = g_translatedGfxNoOverlay.load(std::memory_order_relaxed);
    GetTranslatedGraphicsSkipBreakdown(breakdown);
}

void GetTranslatedGraphicsTelemetrySnapshot(
    UINT64& execIndexed, UINT64& execInstanced, UINT64& execMesh, UINT64& skipped, UINT64& noOverlay) noexcept
{
    gfx::TranslatedGraphicsSkipBreakdown breakdown{};
    GetTranslatedGraphicsTelemetryWithSkipBreakdown(
        execIndexed, execInstanced, execMesh, noOverlay, breakdown);
    skipped = breakdown.Total();
}

UINT64 GetNativeGraphicsIndirectChunkCount() noexcept
{
    return g_translatedIndirectGfxCounters.execExecuteIndirect.load(std::memory_order_relaxed);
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

UINT64 GetGraphicsStableCrossEpochHits() noexcept
{
    return translated_gfx_detail::g_gfxStableCrossEpochHits.load(std::memory_order_relaxed);
}

void AccumulateTranslatedComputePsoDropSample(
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry* entry,
    const void* titlePso,
    bool indirect) noexcept
{
    AccumulateTranslatedComputePsoDropSampleImpl(entry, titlePso, indirect);
}

void FormatTranslatedComputeDropSummary(char* outBuf, size_t outBufBytes) noexcept
{
    if (!outBuf || outBufBytes == 0u) {
        return;
    }
    outBuf[0] = '\0';
    std::array<TranslatedComputeDropSamples::Slot, TranslatedComputeDropSamples::kCapacity> snapshot{};
    size_t count = 0u;
    UINT64 overflowHits = 0ull;
    {
        const std::lock_guard<std::mutex> lock(g_translatedComputeDropSamples.mutex);
        count = g_translatedComputeDropSamples.count;
        overflowHits = g_translatedComputeDropSamples.overflowHits;
        for (size_t i = 0u; i < count; ++i) {
            snapshot[i] = g_translatedComputeDropSamples.slots[i];
        }
    }
    size_t used = 0u;
    const int header = std::snprintf(outBuf, outBufBytes, "unique=%zu overflow=%llu[",
        count, static_cast<unsigned long long>(overflowHits));
    if (header <= 0 || static_cast<size_t>(header) >= outBufBytes) {
        outBuf[0] = '\0';
        return;
    }
    used = static_cast<size_t>(header);
    for (size_t i = 0u; i < count && used + 1u < outBufBytes; ++i) {
        const auto& slot = snapshot[i];
        char hashHex[33] = "none";
        if (slot.hasHash) {
            for (size_t b = 0u; b < slot.shaderHash.size(); ++b) {
                (void)std::snprintf(hashHex + b * 2u, 3u, "%02x", static_cast<unsigned>(slot.shaderHash[b]));
            }
        }
        const int written = std::snprintf(outBuf + used, outBufBytes - used,
            "%s(slot=0x%X hash=%s fmt=%u disp=%u direct=%llu indirect=%llu)",
            i == 0u ? "" : ",", slot.creationSlot, hashHex,
            static_cast<unsigned>(slot.format),
            static_cast<unsigned>(slot.disposition),
            static_cast<unsigned long long>(slot.directSamples),
            static_cast<unsigned long long>(slot.indirectSamples));
        if (written <= 0) {
            break;
        }
        const size_t remaining = outBufBytes - used;
        if (static_cast<size_t>(written) >= remaining) {
            used = outBufBytes - 1u;
            break;
        }
        used += static_cast<size_t>(written);
    }
    if (used + 2u < outBufBytes) {
        outBuf[used++] = ']';
        outBuf[used] = '\0';
    }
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
        "cPso=%llu gPso=%llu gNoOv=%llu gPol=%llu gPend=%llu gHeap=%llu gSt=%llu clamp=%llu "
        "exec=%llu(cs=%llu d=%llu i=%llu m=%llu tOom=%llu) "
        "gInd(inv=%llu h=%llu t=%llu va=%llu) "
        "clampBatch(open=%llu add=%llu sng=%llu sng1=%llu csOpen=%llu csAdd=%llu) "
        "clampUav(glob=%llu tgt=%llu elid=%llu) "
        "csBatchBlock(closed=%llu epoch=%llu layout=%llu other=%llu writes=%llu)",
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
        static_cast<unsigned long long>(s.gfxHeap.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.gfxState.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.clampFail.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.execFail.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.execFailCompute.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.execFailGfxDraw.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.execFailGfxIndexed.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.execFailGfxMesh.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(s.execFailGfxTableOom.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectGfxCounters.skipInvalidDraw.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectGfxCounters.skipHeapNotBound.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectGfxCounters.skipUnboundTable.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectGfxCounters.skipUnbackedRootVa.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.batchOpens.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.batchAppends.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.singleClamps.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.singleFastClamps.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.computeBatchOpens.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.computeBatchAppends.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.clampUavGlobal.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.clampUavTargeted.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.clampUavElided.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.computeBatchClosed.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.computeBatchEpochChanged.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.computeBatchLayoutChanged.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.computeBatchOtherBlocked.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.computeBatchClosedForWrite.load(std::memory_order_relaxed)));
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
        const int writtenDiag = std::snprintf(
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
        if (writtenDiag > 0 && twinStats.pairSampleCount > 0u) {
            size_t pos = usedLen + static_cast<size_t>(writtenDiag);
            if (pos + 16u < outBufSize) {
                const int hdr = std::snprintf(outBuf + pos, outBufSize - pos, " twinPairs=[");
                if (hdr > 0) {
                    pos += static_cast<size_t>(hdr);
                }
                for (UINT32 pi = 0u; pi < twinStats.pairSampleCount && pi < twinStats.pairSamples.size(); ++pi) {
                    if (pos + 32u >= outBufSize) {
                        break;
                    }
                    const auto& ps = twinStats.pairSamples[pi];
                    const int n = std::snprintf(
                        outBuf + pos, outBufSize - pos, "%s%u->%u:%ux%u(x%u)",
                        pi == 0u ? "" : ",", ps.srcFmt, ps.dstFmt, ps.width, ps.height, ps.count);
                    if (n > 0) {
                        pos += static_cast<size_t>(n);
                    }
                }
                if (pos + 2u < outBufSize) {
                    outBuf[pos++] = ']';
                    outBuf[pos] = '\0';
                }
            }
        }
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

void AddComputeTblUmaSubTicks(UINT64 texTicks, UINT64 bufTicks) noexcept
{
    if (texTicks != 0ull) {
        g_tableUmaProf.computeTexTicks.fetch_add(texTicks, std::memory_order_relaxed);
    }
    if (bufTicks != 0ull) {
        g_tableUmaProf.computeBufTicks.fetch_add(bufTicks, std::memory_order_relaxed);
    }
}

bool FormatTableUmaProfile(char* outBuf, size_t outBufBytes, double msPerTick) noexcept
{
    if (!outBuf || outBufBytes == 0u) {
        return false;
    }
    const auto loadMs = [&](const std::atomic<UINT64>& ticks) noexcept -> double {
        return static_cast<double>(ticks.load(std::memory_order_relaxed)) * msPerTick;
    };
    const auto loadUll = [](const std::atomic<UINT64>& v) noexcept -> unsigned long long {
        return static_cast<unsigned long long>(v.load(std::memory_order_relaxed));
    };
    const int n = std::snprintf(
        outBuf, outBufBytes,
        "[pc_compat][tbl_uma_prof] tex=%.2fms buf=%.2fms calls=%llu tblHit=%llu seenHit=%llu "
        "bufTokSkip=%llu tokDedup=%llu nonTexHit=%llu inspect=%llu cohHit=%llu "
        "allZero=%llu unread=%llu hash=%llu up=%llu sum=%llu sumFb=%llu "
        "revalHit=%llu revalFb=%llu sumSrcRej=%llu vaChk=%llu vaNatMis=%llu vaBaseMis=%llu vaUnres=%llu vaMulti=%llu\n",
        loadMs(g_tableUmaProf.computeTexTicks),
        loadMs(g_tableUmaProf.computeBufTicks),
        loadUll(g_tableUmaProf.texCalls),
        loadUll(g_tableUmaProf.tblHit),
        loadUll(g_tableUmaProf.seenHit),
        loadUll(g_tableUmaProf.bufStrideSkip),
        loadUll(g_tableUmaProf.tokDedupSkip),
        loadUll(g_tableUmaProf.nonTexCacheHit),
        loadUll(g_tableUmaProf.inspectCalls),
        loadUll(g_tableUmaProf.cohFastHit),
        loadUll(g_tableUmaProf.texAllZero),
        loadUll(g_tableUmaProf.texUnread),
        loadUll(g_tableUmaProf.texHash),
        loadUll(g_tableUmaProf.texUpload),
        loadUll(g_tableUmaProf.summaryCalls),
        loadUll(g_tableUmaProf.summaryFallbacks),
        loadUll(g_tableUmaProf.revalidateHits),
        loadUll(g_tableUmaProf.revalidateFallbacks),
        loadUll(g_tableUmaProf.summarySourceRejects),
        loadUll(g_tableUmaProf.viewAddrChecked),
        loadUll(g_tableUmaProf.viewAddrNativeMismatch),
        loadUll(g_tableUmaProf.viewAddrBaseMismatch),
        loadUll(g_tableUmaProf.viewAddrUnresolved),
        loadUll(g_tableUmaProf.viewAddrMultiBinding));
    return n > 0;
}

} // namespace pc_compat::d3d12_internal
