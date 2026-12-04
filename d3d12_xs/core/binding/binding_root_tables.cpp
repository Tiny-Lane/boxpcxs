#include "binding_internal.h"
#include "cmdlist_binding_internal.h"
#include "root_buffer_range.h"
#include "../uma/uma_buffer_refresh.h"
#include "../uma/uma_native_root_cbv.h"
#include "../../scarlett_gpu_written_tracker.h"
#include "../../memory/scarlett_memory_domains.h"
#include "../../memory/scarlett_translated_page_directory.h"
#include "../../srv_backing/srv_backing_formats.h"

#include <memory>
#include <new>
#include <utility>

namespace pc_compat::d3d12_internal::binding_detail {

BoundDescriptorHeaps ResolveBoundDescriptorHeaps(
    std::span<ID3D12DescriptorHeap* const> heaps) noexcept
{
    BoundDescriptorHeaps result{};
    for (auto* heap : heaps) {
        if (!heap) {
            continue;
        }
        const auto desc = heap->GetDesc();
        if ((desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == 0) {
            continue;
        }
        if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            result.view = heap;
            result.viewCapacity = desc.NumDescriptors;
        } else if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
            result.sampler = heap;
        }
    }
    return result;
}

bool CopyTitleTableBytes(void* dest, const void* source, SIZE_T bytes) noexcept
{
    if (!dest || !source || !bytes) {
        return false;
    }
    const auto address = static_cast<UINT64>(reinterpret_cast<uintptr_t>(source));
    return uma_upload::FastSafeCopyUmaBytesZeroExcept(address, dest, bytes) ||
        pc_compat::detail::SehCopyCurrentProcessMemory(dest, source, bytes);
}

namespace {

void InvalidateIndirectBatchForUmaCopy(const void* key, ID3D12Resource* buffer) noexcept
{
    if (key && buffer) {
        const_cast<ScarlettCommandList*>(static_cast<const ScarlettCommandList*>(key))
            ->NotifyIndirectClampBarrierOrWrite(buffer);
    }
}

} // namespace

UmaBufferRefreshContext MakeBindingUmaRefreshContext(
    ScarlettCommandList& list, ID3D12Device* device, bool* recordedGpuCopy) noexcept
{
    UmaBufferRefreshContext context{};
    context.device = device;
    context.cmdList = list.desktop.Get();
    context.transferResources = &list.transferResources;
    context.resourceRegistry = list.resourceRegistry.get();
    context.listKey = &list;
    context.listIdentity = list.bindingIdentity;
    context.computeRecording = &list.computeRecording;
    context.listGeneration =
        (list.recordingGeneration * 0x9E3779B185EBCA87ull) ^ list.cpuCopyMutationEpoch;
    context.frameKey = list.activePassShared
        ? list.activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull : 0ull;
    context.outRecordedGpuCopy = recordedGpuCopy;
    context.onGpuBufferCopy = &InvalidateIndirectBatchForUmaCopy;
    context.deferGpuCopyToPrologue = true;
    context.deferSyncToSubmit = true;
    return context;
}

bool RefreshBufferShadowSource(
    const UmaBufferRefreshContext& context, const ScarlettDescriptorBridge::UavShadowEntry& shadow,
    UINT64 copyBytes, bool slotMemoryUsed, bool protectUntrackedWrites) noexcept
{
    auto* const source = shadow.sourceNativeResource.Get();
    ScarlettResourceAddressRegistry::SpanMetadata metadata{};
    if (!copyBytes || !source || !context.resourceRegistry ||
        !context.resourceRegistry->TryPeekByNativeMetadata(source, metadata) ||
        !metadata.baseAddress || shadow.srcByteOffset >= metadata.backingBytes ||
        shadow.srcByteOffset > UINT64_MAX - metadata.baseAddress) {
        return false;
    }
    constexpr UINT64 kGiantSharedPoolBytes = 64ull * 1024ull * 1024ull;
    if (protectUntrackedWrites && !shadow.readOnly &&
        (slotMemoryUsed || metadata.backingBytes >= kGiantSharedPoolBytes)) {
        return false;
    }
    // The refresher subtracts GPU-owned bytes before recording an upload.
    const auto res = RefreshUmaBufferRange(context, source, metadata.baseAddress, metadata.backingBytes,
        shadow.srcByteOffset, (std::min)(copyBytes, metadata.backingBytes - shadow.srcByteOffset));
    return res.DidSync();
}

UINT SyncBoundAliasTwins(ScarlettCommandList& list, ID3D12GraphicsCommandList* desktop,
    ID3D12Resource* const* twins, UINT count, std::span<ID3D12Resource* const> excluded,
    void (*retain)(void*, IUnknown*) noexcept) noexcept
{
    auto& registry = srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (!desktop || !twins || count == 0u || !registry.HasActiveTwins()) {
        return 0u;
    }
    return registry.SyncBoundTwins(list.cachedDesktopDevice.Get(), desktop, list.recordingGeneration,
        twins, count, &list.transferResources, excluded.data(), static_cast<UINT>(excluded.size()),
        +[](void* context, ID3D12Resource* resource) noexcept {
            return static_cast<ScarlettCommandList*>(context)->textureStates.Lookup(resource);
        }, &list, retain, retain ? &list : nullptr);
}

HRESULT ResolveTranslatedTable(
    const ScarlettDescriptorBridge& bridge, UINT64 titleHandle, UINT requestedCount,
    UINT minimumCount, bool requireFullSpan, bool cbvSnapshot,
    std::span<const uint32_t> halfSlots, std::span<const UINT> fallbackCounts,
    D3D12_GPU_DESCRIPTOR_HANDLE& gpu, ID3D12DescriptorHeap*& heap, UINT& index,
    D3D12_DESCRIPTOR_HEAP_TYPE& type,
    ComPtr<ScarlettDescriptorBridge::DynamicTableLease>& lease, UINT& resolvedCount) noexcept
{
    const auto resolve = [&](UINT count) noexcept -> HRESULT {
        const HRESULT hr = bridge.ResolveGpuTableForTranslated(
            titleHandle, count, gpu, &heap, &index, &type, &lease,
            requireFullSpan, cbvSnapshot, halfSlots, &resolvedCount, minimumCount);
        if (FAILED(hr)) {
            return hr;
        }
        if (!heap || gpu.ptr == 0ull) {
            return E_FAIL;
        }
        if (!descriptor_bridge_detail::TableResultCovers(
                count, resolvedCount, minimumCount) ||
            (lease && (lease->BaseIndex() != index || lease->Count() < resolvedCount))) {
            return E_OUTOFMEMORY;
        }
        return S_OK;
    };

    HRESULT hr = resolve(requestedCount);
    if (!requireFullSpan) {
        for (const UINT count : fallbackCounts) {
            if (hr != E_OUTOFMEMORY) {
                break;
            }
            if (count != 0u && count < requestedCount && count >= minimumCount) {
                hr = resolve(count);
            }
        }
    }
    if (FAILED(hr)) {
        lease.Reset();
        gpu = {};
        heap = nullptr;
        index = 0u;
        resolvedCount = 0u;
    }
    return hr;
}

namespace {

struct ActiveComputeRefreshListState {
    ScarlettCommandList* list = nullptr;
    UINT64 listGeneration = 0ull;
};

thread_local ActiveComputeRefreshListState g_activeComputeRefreshList{};

void FillComputeRootRefreshContext(
    const ComputeRootVaResolveContext* ctx,
    UmaBufferRefreshContext& out) noexcept
{
    out = {};
    if (!ctx) {
        return;
    }
    out.device = ctx->desktopDevice;
    out.cmdList = ctx->desktopList;
    out.resourceRegistry = ctx->registry;
    if (g_activeComputeRefreshList.list != nullptr &&
        g_activeComputeRefreshList.list->desktop.Get() == ctx->desktopList) {
        // A root SRV is read-only for the dispatch, but refreshing its backing
        // can still record a GPU copy into an indirect input.
        out.transferResources = &g_activeComputeRefreshList.list->transferResources;
        out.listKey = g_activeComputeRefreshList.list;
        out.listIdentity = g_activeComputeRefreshList.list->bindingIdentity;
        out.computeRecording = &g_activeComputeRefreshList.list->computeRecording;
        out.listGeneration = g_activeComputeRefreshList.listGeneration;
        out.onGpuBufferCopy = &InvalidateIndirectBatchForUmaCopy;
        out.deferGpuCopyToPrologue = true;
        out.deferSyncToSubmit = true;
    } else if (ctx->desktopList != nullptr) {
        out.listKey = ctx->desktopList;
        out.listGeneration = ctx->registryEpoch;
    }
}

constexpr uint32_t kRootVaDecision_RouteToUmaPool = 1u;
constexpr uint32_t kRootVaDecision_NativeDirect = 2u;
constexpr uint32_t kRootVaDecision_NativeProxy = 3u;

enum class BindingDecisionDomain : uint16_t {
    ComputeRootVaClass = 3u,
    CallerRva = 8u,
};

inline uint64_t BindingMix64(uint64_t a, uint64_t b) noexcept
{
#if defined(_MSC_VER) && defined(_M_X64)
    uint64_t hi = 0ull;
    const uint64_t lo = _umul128(a, b, &hi);
    return lo ^ hi;
#else
    uint64_t h = (a ^ b) * 0xBF58476D1CE4E5B9ull;
    h ^= h >> 30u;
    h *= 0x94D049BB133111EBull;
    return h ^ (h >> 31u);
#endif
}

inline uint64_t MakeBindingDecisionKey(
    BindingDecisionDomain domain, uint64_t id0, uint64_t id1 = 0ull) noexcept
{
    const uint64_t domTag =
        (static_cast<uint64_t>(static_cast<uint16_t>(domain)) * 0x9E3779B97F4A7C15ull) ^
        0xA0761D6478BD642Full;
    const uint64_t h0 = BindingMix64(id0 ^ domTag, 0xE7037ED1A0B428DBull);
    const uint64_t h1 = BindingMix64(id1 ^ 0x8EBC6AF09C88C6E3ull, 0x589965CC75374CC3ull);
    return BindingMix64((h0 + h1) ^ 0x517CC1B727220A95ull, domTag ^ 0x94D049BB133111EBull);
}

// Bounded, sharded, lock-free-read in-memory decision cache for hot binding lookups.
#pragma warning(push)
#pragma warning(disable : 4324)
class BindingDecisionCache {
public:
    static constexpr size_t kShardCount = 64u;
    static constexpr size_t kSetsPerShard = 16u;
    static constexpr size_t kNumSets = kShardCount * kSetsPerShard;
    static constexpr size_t kWays = 4u;

    static BindingDecisionCache& Global() noexcept
    {
        static BindingDecisionCache s_instance;
        return s_instance;
    }

    static uint32_t EpochToGeneration(uint64_t epoch) noexcept
    {
        return static_cast<uint32_t>(epoch & 0x7FFFFFFFull) | 0x80000000u;
    }

    bool TryGet(uint64_t key, uint32_t& outDecision, uint32_t* outGeneration = nullptr) const noexcept
    {
        const size_t setGlobalIdx = SetIndexForKey(key);
        const Set& set = shards_[setGlobalIdx / kSetsPerShard].sets[setGlobalIdx % kSetsPerShard];
        for (int attempt = 0; attempt < 8; ++attempt) {
            const uint32_t seq1 = set.seq.load(std::memory_order_acquire);
            if ((seq1 & 1u) != 0u) {
                continue;
            }
            bool found = false;
            uint64_t packed = 0ull;
            for (size_t w = 0u; w < kWays; ++w) {
                if (set.ways[w].key.load(std::memory_order_relaxed) == key) {
                    packed = set.ways[w].packed.load(std::memory_order_relaxed);
                    found = true;
                    break;
                }
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            if (set.seq.load(std::memory_order_relaxed) != seq1) {
                continue;
            }
            if (!found) {
                return false;
            }
            const uint32_t gen = static_cast<uint32_t>(packed >> 32u);
            if (gen == 0u) {
                return false;
            }
            outDecision = static_cast<uint32_t>(packed & 0xFFFFFFFFull);
            if (outGeneration) {
                *outGeneration = gen;
            }
            return true;
        }
        return false;
    }

    bool TryGetWithGeneration(
        uint64_t key, uint32_t expectedGeneration, uint32_t& outDecision) const noexcept
    {
        if (expectedGeneration == 0u) {
            return false;
        }
        uint32_t gen = 0u;
        uint32_t dec = 0u;
        if (!TryGet(key, dec, &gen) || gen != expectedGeneration) {
            return false;
        }
        outDecision = dec;
        return true;
    }

    void Put(uint64_t key, uint32_t decision, uint32_t generation = 1u) noexcept
    {
        const uint32_t safeGen = (generation != 0u) ? generation : 1u;
        uint32_t existingDec = 0u;
        uint32_t existingGen = 0u;
        if (TryGet(key, existingDec, &existingGen) &&
            existingDec == decision && existingGen == safeGen) {
            return;
        }
        const size_t setGlobalIdx = SetIndexForKey(key);
        Shard& shard = shards_[setGlobalIdx / kSetsPerShard];
        Set& set = shard.sets[setGlobalIdx % kSetsPerShard];
        const uint64_t packed = (static_cast<uint64_t>(safeGen) << 32u) | static_cast<uint64_t>(decision);

        ::AcquireSRWLockExclusive(&shard.mutex);
        size_t targetWay = kWays;
        size_t emptyWay = kWays;
        for (size_t w = 0u; w < kWays; ++w) {
            const uint32_t g = static_cast<uint32_t>(set.ways[w].packed.load(std::memory_order_relaxed) >> 32u);
            if (g == 0u) {
                if (emptyWay == kWays) {
                    emptyWay = w;
                }
                continue;
            }
            if (set.ways[w].key.load(std::memory_order_relaxed) == key) {
                targetWay = w;
                break;
            }
        }
        const size_t slot = (targetWay < kWays)
            ? targetWay
            : ((emptyWay < kWays)
                ? emptyWay
                : static_cast<size_t>((set.nextVictim++) & (kWays - 1u)));
        const uint32_t s = set.seq.load(std::memory_order_relaxed);
        set.seq.store(s + 1u, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_release);
        set.ways[slot].key.store(key, std::memory_order_relaxed);
        set.ways[slot].packed.store(packed, std::memory_order_relaxed);
        set.seq.store(s + 2u, std::memory_order_release);
        ::ReleaseSRWLockExclusive(&shard.mutex);
    }

private:
    struct Way {
        std::atomic<uint64_t> key{0ull};
        std::atomic<uint64_t> packed{0ull};
    };
    struct Set {
        std::atomic<uint32_t> seq{0u};
        uint8_t nextVictim = 0u;
        Way ways[kWays]{};
    };
    struct alignas(64) Shard {
        SRWLOCK mutex = SRWLOCK_INIT;
        Set sets[kSetsPerShard]{};
    };

    static size_t SetIndexForKey(uint64_t key) noexcept
    {
        return static_cast<size_t>((key ^ (key >> 33u)) & (kNumSets - 1u));
    }

    std::array<Shard, kShardCount> shards_{};
};
#pragma warning(pop)

void ResetComputeProbeParamsFast(ComputeRootProbeSlot& slot) noexcept
{
    for (auto& p : slot.params) {
        if (p.kind != ComputeRootProbeSlot::Kind::None) {
            p.kind = ComputeRootProbeSlot::Kind::None;
            p.value = 0ull;
            if (p.c32Count > 0u) {
                const size_t n = (std::min)(static_cast<size_t>(p.c32Count), p.c32Values.size());
                std::memset(p.c32Values.data(), 0, n * sizeof(UINT32));
                p.c32Count = 0u;
            }
        }
    }
}

} // namespace

void SetActiveComputeRefreshList(ScarlettCommandList* list, UINT64 listGeneration) noexcept
{
    g_activeComputeRefreshList.list = list;
    g_activeComputeRefreshList.listGeneration = listGeneration;
}

namespace {

// Thread-local 2-way set-associative cache shared by hot pointer/handle lookups.
template <typename Key, typename Value, size_t kSetCount = 64u>
class TlsTwoWayCache {
    static_assert(kSetCount == 64u);

public:
    template <typename AcceptFn>
    bool Lookup(uint64_t hashInput, const Key& key, AcceptFn&& accept) noexcept
    {
        auto& set = sets_[SetIndex(hashInput)];
        for (size_t w = 0u; w < 2u; ++w) {
            if (set.ways[w].valid && set.ways[w].key == key && accept(set.ways[w].value)) {
                set.nextVictim = static_cast<uint8_t>(w ^ 1u);
                return true;
            }
        }
        return false;
    }

    void Store(uint64_t hashInput, const Key& key, Value value) noexcept
    {
        auto& set = sets_[SetIndex(hashInput)];
        const size_t victim = set.nextVictim & 1u;
        set.nextVictim = static_cast<uint8_t>(victim ^ 1u);
        set.ways[victim] = Slot{key, std::move(value), true};
    }

private:
    struct Slot {
        Key key{};
        Value value{};
        bool valid = false;
    };

    struct Set {
        Slot ways[2]{};
        uint8_t nextVictim = 0u;
    };

    static size_t SetIndex(uint64_t hashInput) noexcept
    {
        return static_cast<size_t>((hashInput * 0x9E3779B97F4A7C15ull) >> 58u) & (kSetCount - 1u);
    }

    std::array<Set, kSetCount> sets_{};
};

} // namespace

// Self-invalidating 2-way set-associative thread-local L1 cache over RootSignatureCatalog::Find():
// eliminates direct-mapped conflict thrashing and RootSignatureCatalog mutex contention.
std::shared_ptr<const pc_compat::scarlett_compute::RootSignatureCatalog::Entry>
LookupCachedRootSignature(
    const pc_compat::scarlett_compute::RootSignatureCatalog* catalog,
    const void* root) noexcept
{
    if (!catalog || !root) {
        return nullptr;
    }
    using Entry = pc_compat::scarlett_compute::RootSignatureCatalog::Entry;
    using CacheKey = std::pair<const void*, const void*>;
    using CacheType = TlsTwoWayCache<CacheKey, std::weak_ptr<const Entry>>;
    static thread_local std::unique_ptr<CacheType> s_cache;
    if (!s_cache) [[unlikely]] {
        s_cache.reset(new (std::nothrow) CacheType{});
    }
    const uint64_t hashInput =
        (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(root)) >> 4u) ^
        (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(catalog)) >> 5u);
    const CacheKey key{catalog, root};
    std::shared_ptr<const Entry> hit;
    if (s_cache && s_cache->Lookup(hashInput, key, [&](const std::weak_ptr<const Entry>& wp) noexcept {
            hit = wp.lock();
            return hit != nullptr;
        })) {
        return hit;
    }
    auto found = catalog->Find(root);
    if (found && s_cache) {
        s_cache->Store(hashInput, key, found);
    }
    return found;
}

// Self-invalidating 2-way set-associative thread-local L1 cache over ComputePipelineRegistry::Find():
// eliminates direct-mapped conflict thrashing and ComputePipelineRegistry mutex contention.
std::shared_ptr<const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry>
LookupCachedComputePipeline(
    const pc_compat::scarlett_compute::ComputePipelineRegistry* registry,
    const void* titlePipeline) noexcept
{
    if (!registry || !titlePipeline) {
        return nullptr;
    }
    using Entry = pc_compat::scarlett_compute::ComputePipelineRegistry::Entry;
    using CacheKey = std::pair<const void*, const void*>;
    using CacheType = TlsTwoWayCache<CacheKey, std::weak_ptr<const Entry>>;
    static thread_local std::unique_ptr<CacheType> s_cache;
    if (!s_cache) [[unlikely]] {
        s_cache.reset(new (std::nothrow) CacheType{});
    }
    const uint64_t hashInput =
        (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(titlePipeline)) >> 4u) ^
        (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(registry)) >> 5u);
    const CacheKey key{registry, titlePipeline};
    std::shared_ptr<const Entry> hit;
    if (s_cache && s_cache->Lookup(hashInput, key, [&](const std::weak_ptr<const Entry>& wp) noexcept {
            auto sp = wp.lock();
            if (sp && !sp->pendingTranslation) {
                hit = std::move(sp);
                return true;
            }
            return false;
        })) {
        return hit;
    }
    auto found = registry->Find(titlePipeline);
    if (found && !found->pendingTranslation && s_cache) {
        s_cache->Store(hashInput, key, found);
    }
    return found;
}

// Two-level lock-free cache over ResolveCallerRva(caller):
// L1: thread-local 2-way set-associative cache;
// L2: process-wide lock-free BindingDecisionCache (eliminates cross-thread LdrpLoaderLock stalls).
UINT_PTR ResolveCallerRvaCached(void* caller) noexcept
{
    if (!caller) {
        return 0u;
    }
    using CacheType = TlsTwoWayCache<void*, UINT_PTR>;
    static thread_local std::unique_ptr<CacheType> s_cache;
    if (!s_cache) [[unlikely]] {
        s_cache.reset(new (std::nothrow) CacheType{});
    }
    const uint64_t hashInput = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(caller)) >> 2u;
    UINT_PTR hit = 0u;
    if (s_cache && s_cache->Lookup(hashInput, caller, [&](UINT_PTR cachedRva) noexcept {
            hit = cachedRva;
            return true;
        })) {
        return hit;
    }
    const uint64_t l2Key = MakeBindingDecisionKey(
        BindingDecisionDomain::CallerRva,
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(caller)));
    uint32_t cachedRva32 = 0u;
    UINT_PTR rva = 0u;
    if (BindingDecisionCache::Global().TryGet(l2Key, cachedRva32)) {
        rva = static_cast<UINT_PTR>(cachedRva32);
    } else {
        rva = ResolveCallerRva(caller);
        if (rva <= 0xFFFFFFFFull) {
            BindingDecisionCache::Global().Put(l2Key, static_cast<uint32_t>(rva), 1u);
        }
    }
    if (s_cache) {
        s_cache->Store(hashInput, caller, rva);
    }
    return rva;
}
bool CanSatisfyComputeBufferParam(
    D3D12_ROOT_PARAMETER_TYPE paramType,
    const D3D12_RESOURCE_DESC& desc,
    UINT64 offset,
    UINT64 backingBytes) noexcept
{
    // Compute CBVs can be staged from a short remaining source range.
    return binding_common::CanBindRootBuffer(paramType, desc, offset, backingBytes, 1ull);
}

bool ResolveComputeRootGpuVa(
    void* context,
    UINT64 titleVa,
    D3D12_ROOT_PARAMETER_TYPE paramType,
    pc_compat::scarlett_compute::ResolvedRootGpuVa& out) noexcept
{
    out = {};
    auto* ctx = static_cast<ComputeRootVaResolveContext*>(context);
    if (!ctx || titleVa == 0ull) {
        return false;
    }

    // 0. Fast path: 256-entry 2-way lock-free TLS range cache for UMA-backed compute scratch
    // buffers (validated against registry->MutationEpoch() so registered buffers always win).
    if (ctx->umaPool && ctx->desktopDevice &&
        (paramType == D3D12_ROOT_PARAMETER_TYPE_UAV ||
         paramType == D3D12_ROOT_PARAMETER_TYPE_SRV ||
         paramType == D3D12_ROOT_PARAMETER_TYPE_CBV)) {
        if (ctx->umaPool->TryFastLookupTls(
                ctx->registry, ctx->registryEpoch, ctx->desktopDevice,
                titleVa, paramType, 4ull, out)) {
            return true;
        }
    }

    // 1. Check per-dispatch micro-cache for registered native buffers.
    for (UINT mi = 0u; mi < ctx->nativeMicroCount; ++mi) {
        const auto& m = ctx->nativeMicroCache[mi];
        if (titleVa >= m.baseTitleVa && titleVa < m.baseTitleVa + m.validBytes) {
            const UINT64 off = titleVa - m.baseTitleVa;
            if (CanSatisfyComputeBufferParam(paramType, m.desc, off, m.validBytes)) {
                if (paramType == D3D12_ROOT_PARAMETER_TYPE_UAV && m.resource) {
                    if (ctx->registry) {
                        UmaBufferRefreshContext refreshCtx{};
                        FillComputeRootRefreshContext(ctx, refreshCtx);
                        (void)RefreshRegisteredUmaBufferAtVa(refreshCtx, m.resource.Get(), titleVa);
                    }
                    pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
                        m.resource.Get(), off, m.desc.Width);
                }
                out.resource = m.resource;
                out.gpuVirtualAddress = m.baseGpuVa + off;
                out.remainingBytes = m.validBytes - off;
                out.desc = m.desc;
                out.isUmaPoolBacked = false;
                if (paramType == D3D12_ROOT_PARAMETER_TYPE_CBV) {
                    (void)TryStageNativeRootCbv(ctx->desktopDevice, titleVa, paramType, out);
                } else if (paramType == D3D12_ROOT_PARAMETER_TYPE_SRV && out.resource && ctx->registry) {
                    UmaBufferRefreshContext refreshCtx{};
                    FillComputeRootRefreshContext(ctx, refreshCtx);
                    (void)RefreshRegisteredUmaBufferAtVa(refreshCtx, out.resource.Get(), titleVa);
                }
                return true;
            }
        }
    }

    auto tryUmaPoolFallback = [&]() noexcept -> bool {
        out = {};
        if (!ctx->umaPool ||
            (paramType != D3D12_ROOT_PARAMETER_TYPE_UAV &&
             paramType != D3D12_ROOT_PARAMETER_TYPE_SRV &&
             paramType != D3D12_ROOT_PARAMETER_TYPE_CBV)) {
            return false;
        }
        Microsoft::WRL::ComPtr<ID3D12Device> fallbackDevice;
        ID3D12Device* device = ctx->desktopDevice;
        if (!device && ctx->desktopList &&
            SUCCEEDED(ctx->desktopList->GetDevice(IID_PPV_ARGS(fallbackDevice.GetAddressOf())))) {
            device = fallbackDevice.Get();
        }
        if (!device) {
            return false;
        }
        bool createdNew = false;
        if (!ctx->umaPool->ResolveWithBounds(
                ctx->registry, ctx->registryEpoch, device,
                titleVa, paramType, 4ull, out, &createdNew)) {
            return false;
        }
        if (createdNew && pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> s_umaRootAllocCount{0ull};
            UINT64 sample = 0ull;
            if (ShouldSampleTrace(s_umaRootAllocCount, sample)) {
                const auto stats = ctx->umaPool->GetStats();
                pc_compat::Trace(
                    "[pc_compat][compute-uma-root] alloc sample=%llu titleVa=0x%llX ptype=%u "
                    "gpuVa=0x%llX width=%llu rem=%llu poolBufs=%llu poolBytes=%llu uploads=%llu "
                    "evictions=%llu vq=%llu retired=%llu boundsRec=%llu",
                    static_cast<unsigned long long>(sample),
                    static_cast<unsigned long long>(titleVa),
                    static_cast<UINT>(paramType),
                    static_cast<unsigned long long>(out.gpuVirtualAddress),
                    static_cast<unsigned long long>(out.desc.Width),
                    static_cast<unsigned long long>(out.remainingBytes),
                    static_cast<unsigned long long>(stats.activeBuffers),
                    static_cast<unsigned long long>(stats.activeBytes),
                    static_cast<unsigned long long>(stats.initialUploads),
                    static_cast<unsigned long long>(stats.evictions),
                    static_cast<unsigned long long>(stats.virtualQueries),
                    static_cast<unsigned long long>(stats.retiredBuffers),
                    static_cast<unsigned long long>(stats.boundsRecoveries));
            }
        }
        return true;
    };

    if (!ctx->registry) {
        return tryUmaPoolFallback();
    }

    // Lock-free cross-thread BindingDecisionCache check keyed by (registry, titleVa, paramType)
    // and validated against ctx->registryEpoch. Skips repeated TryPeekAnyMetadata + ResolveAny
    // misses on UMA scratch addresses and skips redundant pre-filter peeks on native hits.
    auto& optCache = BindingDecisionCache::Global();
    const uint32_t regEpochGen = BindingDecisionCache::EpochToGeneration(ctx->registryEpoch);
    const uint64_t vaOptKey = MakeBindingDecisionKey(
        BindingDecisionDomain::ComputeRootVaClass,
        titleVa,
        (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ctx->registry)) << 4u) ^
            static_cast<uint64_t>(static_cast<UINT>(paramType)));
    uint32_t cachedVaDecision = 0u;
    bool hasCachedVaDecision = optCache.TryGetWithGeneration(vaOptKey, regEpochGen, cachedVaDecision);
    if (hasCachedVaDecision && cachedVaDecision == kRootVaDecision_RouteToUmaPool) {
        return tryUmaPoolFallback();
    }

    pc_compat::ScarlettResourceAddressRegistry::ResolveOptions resolveOpts{};
    resolveOpts.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    resolveOpts.includeNative = true;
    if (hasCachedVaDecision &&
        (cachedVaDecision == kRootVaDecision_NativeDirect ||
         cachedVaDecision == kRootVaDecision_NativeProxy)) {
        resolveOpts.includeProxy = (cachedVaDecision == kRootVaDecision_NativeProxy);
    } else {
        // Zero-lock, zero-AddRef/Release TLS pre-filter before acquiring registry lock.
        pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
        if (!ctx->registry->TryPeekAnyMetadata(titleVa, meta, D3D12_RESOURCE_DIMENSION_BUFFER) ||
            !CanSatisfyComputeBufferParam(paramType, meta.desc, meta.offset, meta.backingBytes)) {
            optCache.Put(vaOptKey, kRootVaDecision_RouteToUmaPool, regEpochGen);
            return tryUmaPoolFallback();
        }
        resolveOpts.includeProxy = !meta.hasNative;
    }

    pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
    if (!ctx->registry->ResolveAny(titleVa, resolved, resolveOpts) ||
        !CanSatisfyComputeBufferParam(paramType, resolved.desc, resolved.offset, resolved.backingBytes)) {
        optCache.Put(vaOptKey, kRootVaDecision_RouteToUmaPool, regEpochGen);
        return tryUmaPoolFallback();
    }
    const bool usedProxy = (!resolved.native && resolved.proxy);
    if (!resolved.native && resolved.proxy &&
        resolved.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        // Materialize lazy CreateResourceFromAddressX (0x428) buffers on first real compute GPU use.
        if (ID3D12Resource* materialized = pc_compat::ScarlettResource::Unwrap(resolved.proxy.Get())) {
            resolved.native = materialized;
            resolved.desc = materialized->GetDesc();
        }
    }
    if (!resolved.native || resolved.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        optCache.Put(vaOptKey, kRootVaDecision_RouteToUmaPool, regEpochGen);
        return tryUmaPoolFallback();
    }
    if (!CanSatisfyComputeBufferParam(paramType, resolved.desc, resolved.offset, resolved.backingBytes)) {
        optCache.Put(vaOptKey, kRootVaDecision_RouteToUmaPool, regEpochGen);
        return tryUmaPoolFallback();
    }
    const D3D12_GPU_VIRTUAL_ADDRESS baseGpuVa = resolved.native->GetGPUVirtualAddress();
    if (baseGpuVa == 0ull || resolved.offset >= resolved.desc.Width) {
        optCache.Put(vaOptKey, kRootVaDecision_RouteToUmaPool, regEpochGen);
        return tryUmaPoolFallback();
    }
    const UINT64 remainingBytes = binding_common::RootBufferRemaining(
        resolved.desc, resolved.offset, resolved.backingBytes);
    if (remainingBytes == 0ull) {
        optCache.Put(vaOptKey, kRootVaDecision_RouteToUmaPool, regEpochGen);
        return tryUmaPoolFallback();
    }
    const uint32_t nativeDecision = usedProxy
        ? kRootVaDecision_NativeProxy
        : kRootVaDecision_NativeDirect;
    if (!hasCachedVaDecision || cachedVaDecision != nativeDecision) {
        optCache.Put(vaOptKey, nativeDecision, regEpochGen);
    }
    if (ctx->nativeMicroCount < ctx->nativeMicroCache.size() && resolved.baseAddress != 0ull) {
        bool alreadyPresent = false;
        for (UINT mi = 0u; mi < ctx->nativeMicroCount; ++mi) {
            if (ctx->nativeMicroCache[mi].baseTitleVa == resolved.baseAddress) {
                alreadyPresent = true;
                break;
            }
        }
        if (!alreadyPresent) {
            const UINT64 validSpan = (resolved.backingBytes > 0ull)
                ? (std::min)(resolved.desc.Width, resolved.backingBytes)
                : resolved.desc.Width;
            ctx->nativeMicroCache[ctx->nativeMicroCount++] = ComputeRootVaResolveContext::NativeSpanMicroEntry{
                resolved.baseAddress, validSpan, baseGpuVa, resolved.desc, resolved.native};
        }
    }
    if (paramType == D3D12_ROOT_PARAMETER_TYPE_UAV && resolved.native) {
        if (ctx->registry) {
            UmaBufferRefreshContext refreshCtx{};
            FillComputeRootRefreshContext(ctx, refreshCtx);
            (void)RefreshRegisteredUmaBufferAtVa(refreshCtx, resolved.native.Get(), titleVa);
        }
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
            resolved.native.Get(), resolved.offset, resolved.desc.Width);
    }
    out.resource = std::move(resolved.native);
    out.gpuVirtualAddress = baseGpuVa + resolved.offset;
    out.remainingBytes = remainingBytes;
    out.desc = resolved.desc;
    out.isUmaPoolBacked = false;
    if (paramType == D3D12_ROOT_PARAMETER_TYPE_CBV) {
        (void)TryStageNativeRootCbv(ctx->desktopDevice, titleVa, paramType, out);
    } else if (paramType == D3D12_ROOT_PARAMETER_TYPE_SRV && out.resource && ctx->registry) {
        UmaBufferRefreshContext refreshCtx{};
        FillComputeRootRefreshContext(ctx, refreshCtx);
        (void)RefreshRegisteredUmaBufferAtVa(refreshCtx, out.resource.Get(), titleVa);
    }
    return true;
}

void FormatComputeShaderHash32(
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry* pso,
    char (&outHex)[33]) noexcept
{
    static constexpr char kHex[] = "0123456789abcdef";
    if (!pso || !pso->hasHash) {
        std::memcpy(outHex, "none", 5u);
        return;
    }
    for (size_t i = 0u; i < 16u; ++i) {
        outHex[i * 2u] = kHex[(pso->shaderHash[i] >> 4u) & 0xFu];
        outHex[i * 2u + 1u] = kHex[pso->shaderHash[i] & 0xFu];
    }
    outHex[32] = '\0';
}

void TraceSampledComputeSkipDiagnostic(
    UINT slot,
    const ScarlettCommandList* self,
    const pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport& report,
    void* caller) noexcept
{
    if (!self || (!report.isSkipUnbound && !report.isSkipRootVa)) {
        return;
    }
    const auto& psoEntry = self->computeRecording.ActivePso();
    const auto& rootEntry = self->computeRecording.ActiveRoot();
    const UINT kernelId = 0u;
    const UINT paramCount = rootEntry ? static_cast<UINT>(rootEntry->params.size()) : 0u;
    char hashHex[33]{};
    FormatComputeShaderHash32(psoEntry.get(), hashHex);
    const UINT_PTR rva = ResolveCallerRvaCached(caller);

    if (report.isSkipUnbound) {
        static std::atomic<UINT> s_unboundDiagSamples{0u};
        const UINT sample = s_unboundDiagSamples.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (sample <= 16u) {
            pc_compat::Trace(
                "[pc_compat][compute-skip] unbound %u/16 slot=0x%X reason=%s pso=%p kernel=%u hash=%s "
                "root=%p params=%u p=%u ptype=%u rva=0x%llX",
                sample, slot, report.reason, self->computeRecording.ActiveTitlePso(),
                kernelId, hashHex, self->computeRecording.ActiveTitleRoot(), paramCount,
                report.failedParamIndex, static_cast<UINT>(report.failedParamType),
                static_cast<unsigned long long>(rva));
        }
        return;
    }

    static std::atomic<UINT> s_rootVaDiagSamples{0u};
    const UINT sample = s_rootVaDiagSamples.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (sample <= 16u) {
        pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry probe{};
        const bool regHit = self->resourceRegistry && report.failedTitleVa != 0ull &&
            self->resourceRegistry->ResolveAny(report.failedTitleVa, probe, D3D12_RESOURCE_DIMENSION_BUFFER);
        pc_compat::Trace(
            "[pc_compat][compute-skip] rootva %u/16 slot=0x%X reason=%s pso=%p kernel=%u hash=%s "
            "root=%p p=%u ptype=%u titleVa=0x%llX regHit=%u native=%u proxy=%u dim=%u flags=0x%X "
            "base=0x%llX off=0x%llX width=%llu rva=0x%llX",
            sample, slot, report.reason, self->computeRecording.ActiveTitlePso(),
            kernelId, hashHex, self->computeRecording.ActiveTitleRoot(),
            report.failedParamIndex, static_cast<UINT>(report.failedParamType),
            static_cast<unsigned long long>(report.failedTitleVa),
            regHit ? 1u : 0u,
            (regHit && probe.native != nullptr) ? 1u : 0u,
            (regHit && probe.proxy != nullptr) ? 1u : 0u,
            regHit ? static_cast<UINT>(probe.desc.Dimension) : 0u,
            regHit ? static_cast<UINT>(probe.desc.Flags) : 0u,
            regHit ? static_cast<unsigned long long>(probe.baseAddress) : 0ull,
            regHit ? static_cast<unsigned long long>(probe.offset) : 0ull,
            regHit ? static_cast<unsigned long long>(probe.desc.Width) : 0ull,
            static_cast<unsigned long long>(rva));
    }
}

void TraceComputeDispatchCountersSummary(const char* trigger, UINT64 sample) noexcept
{
    const auto snap = pc_compat::scarlett_compute::GetComputeDispatchCounters().Snapshot();
    pc_compat::Trace(
        "[pc_compat] Scarlett compute dispatch counters (%s sample=%llu): "
        "native=%llu skipMockPso=%llu skipRoot=%llu skipExtOff=%llu "
        "skipUnbound=%llu skipTable=%llu skipRootVa=%llu strictRejected=%llu",
        trigger,
        static_cast<unsigned long long>(sample),
        static_cast<unsigned long long>(snap.nativeDispatches),
        static_cast<unsigned long long>(snap.skippedMockPso),
        static_cast<unsigned long long>(snap.skippedMissingRootOrMismatch),
        static_cast<unsigned long long>(snap.skippedExtendedDisabled),
        static_cast<unsigned long long>(snap.skippedUnboundParam),
        static_cast<unsigned long long>(snap.skippedUnresolvedTable),
        static_cast<unsigned long long>(snap.skippedUnbackedRootVa),
        static_cast<unsigned long long>(snap.strictRejected));
}
ComputeRootProbeSlot& AcquireComputeProbeSlot(const ScarlettCommandList* self) noexcept
{
    using ProbeSlotArray = std::array<ComputeRootProbeSlot, 8>;
    static thread_local std::unique_ptr<ProbeSlotArray> s_slotsPtr;
    static thread_local UINT64 s_seq = 0ull;
    static thread_local size_t s_lastIdx = 0u;
    if (!s_slotsPtr) [[unlikely]] {
        s_slotsPtr.reset(new (std::nothrow) ProbeSlotArray{});
        if (!s_slotsPtr) [[unlikely]] {
            static ComputeRootProbeSlot s_oomFallback{};
            return s_oomFallback;
        }
    }
    auto& s_slots = *s_slotsPtr;

    auto& last = s_slots[s_lastIdx];
    if (last.list == self) {
        if (last.recordingGeneration != self->recordingGeneration) {
            last.recordingGeneration = self->recordingGeneration;
            last.root = nullptr;
            last.lastUnregisteredPso = nullptr;
            ResetComputeProbeParamsFast(last);
        }
        last.useSeq = ++s_seq;
        return last;
    }

    size_t lruIdx = 0u;
    UINT64 lruSeq = (std::numeric_limits<UINT64>::max)();
    for (size_t i = 0u; i < s_slots.size(); ++i) {
        auto& s = s_slots[i];
        if (s.list == self) {
            if (s.recordingGeneration != self->recordingGeneration) {
                s.recordingGeneration = self->recordingGeneration;
                s.root = nullptr;
                s.lastUnregisteredPso = nullptr;
                ResetComputeProbeParamsFast(s);
            }
            s.useSeq = ++s_seq;
            s_lastIdx = i;
            return s;
        }
        if (s.list == nullptr) {
            lruIdx = i;
            lruSeq = 0ull;
            break;
        }
        if (s.useSeq < lruSeq) {
            lruSeq = s.useSeq;
            lruIdx = i;
        }
    }
    auto& dst = s_slots[lruIdx];
    ResetComputeProbeParamsFast(dst);
    dst.root = nullptr;
    dst.lastUnregisteredPso = nullptr;
    dst.list = self;
    dst.recordingGeneration = self->recordingGeneration;
    dst.useSeq = ++s_seq;
    s_lastIdx = lruIdx;
    return dst;
}

void StageComputeProbeC32(
    const ScarlettCommandList* self,
    UINT rootParameterIndex,
    const UINT32* values,
    UINT count,
    UINT destOffset) noexcept
{
    auto& slot = AcquireComputeProbeSlot(self);
    if (rootParameterIndex >= slot.params.size()) {
        return;
    }
    auto& p = slot.params[rootParameterIndex];
    if (p.kind != ComputeRootProbeSlot::Kind::C32) {
        if (p.c32Count > 0u) {
            const size_t n = (std::min)(static_cast<size_t>(p.c32Count), p.c32Values.size());
            std::memset(p.c32Values.data(), 0, n * sizeof(UINT32));
            p.c32Count = 0u;
        }
        p.kind = ComputeRootProbeSlot::Kind::C32;
        p.value = 0ull;
    }
    if (values && count > 0u) {
        for (UINT i = 0u; i < count; ++i) {
            const UINT idx = destOffset + i;
            if (idx == 0u) {
                p.value = (p.value & 0xFFFFFFFF00000000ull) | static_cast<UINT64>(values[i]);
            } else if (idx == 1u) {
                p.value = (p.value & 0x00000000FFFFFFFFull) | (static_cast<UINT64>(values[i]) << 32u);
            }
            if (idx < p.c32Values.size()) {
                p.c32Values[idx] = values[i];
            }
        }
        p.c32Count = (std::max)(p.c32Count, destOffset + count);
    }
}

namespace {

UINT64 BufferViewElementBytesFromFormat(DXGI_FORMAT fmt, UINT stride, bool isRaw) noexcept
{
    if (stride != 0u) {
        return static_cast<UINT64>(stride);
    }
    if (isRaw || fmt == DXGI_FORMAT_R32_TYPELESS) {
        return 4ull;
    }
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return 16ull;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
        return 12ull;
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
        return 8ull;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
        return 2ull;
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
        return 1ull;
    default:
        return 4ull;
    }
}

} // namespace

bool ResolveTableViewTitleVaFromHandle(
    const ScarlettCommandList* self,
    UINT64 titleHandle,
    UINT32 dwordOffset,
    UINT64& outTitleVa, bool* outUav, UINT64* outSpanBytes) noexcept
{
    outTitleVa = 0ull;
    if (outUav) *outUav = false;
    if (outSpanBytes) *outSpanBytes = 0ull;
    if (!self || titleHandle < 0x10000ull || (dwordOffset & 7u) != 0u) {
        return false;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    const UINT64 descIdx = static_cast<UINT64>(dwordOffset / 8u);
    const Bridge* const descriptors = self->descriptors.get();

    Bridge::CpuMirrorToken tok{};
    if (CopyTitleTableBytes(
            &tok,
            reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle)) +
                static_cast<SIZE_T>(descIdx) * sizeof(Bridge::CpuMirrorToken),
            sizeof(tok))) {
        uint64_t q[4]{};
        std::memcpy(q, &tok, sizeof(q));
        if ((q[0] | q[1] | q[2] | q[3]) == 0ull) {
            outTitleVa = 0ull;
            return true;
        }
        if (tok.magic == Bridge::kCpuMirrorTokenMagic) {
            const uint8_t kind = static_cast<uint8_t>(tok.kindAndGen & 0xFu);
            if (outUav) *outUav = kind == Bridge::kCpuMirrorKindUav ||
                kind == Bridge::kCpuMirrorKindLazyUav;
            if (kind == Bridge::kCpuMirrorKindCbv) {
                // Native Desktop GPU-VA CBVs (non-UMA upload/default buffers) carry
                // titleAddr == 0 and store their live GPU VA/size in gpuVa/alignedSize.
                outTitleVa = (tok.cbv.titleAddr != 0ull) ? tok.cbv.titleAddr : tok.cbv.gpuVa;
                if (outSpanBytes) {
                    *outSpanBytes = (tok.cbv.titleSize != 0u) ? tok.cbv.titleSize : tok.cbv.alignedSize;
                }
                return true;
            }
            Bridge::CpuMirrorToken effectiveTok = tok;
            if (Bridge::IsPendingRawToken(tok) && descriptors) {
                Bridge::PendingRawMaterializeResult matRes{};
                if (descriptors->ResolvePendingRawTokenForExternal(tok, effectiveTok, &matRes) && matRes.ok) {
                    if (outUav) *outUav = matRes.isUav;
                    if (matRes.isNull) {
                        outTitleVa = 0ull;
                        return true;
                    }
                    if (matRes.isDeferredUmaTex && matRes.deferredUmaTex.titleAddr != 0ull) {
                        outTitleVa = matRes.deferredUmaTex.titleAddr;
                        return true;
                    }
                    if (matRes.resource && self->resourceRegistry) {
                        pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
                        if (self->resourceRegistry->TryPeekByNativeMetadata(matRes.resource.Get(), meta) &&
                            meta.baseAddress != 0ull) {
                            UINT64 byteOff = 0ull;
                            UINT64 viewBytes = 0ull;
                            if (matRes.isUav && !matRes.useDefaultDesc &&
                                matRes.uavDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
                                const bool isRaw = (matRes.uavDesc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
                                const UINT64 elemBytes = BufferViewElementBytesFromFormat(
                                    matRes.uavDesc.Format, matRes.uavDesc.Buffer.StructureByteStride, isRaw);
                                byteOff = matRes.uavDesc.Buffer.FirstElement * elemBytes;
                                viewBytes = static_cast<UINT64>(matRes.uavDesc.Buffer.NumElements) * elemBytes;
                            } else if (!matRes.isUav && !matRes.useDefaultDesc &&
                                       matRes.srvDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
                                const bool isRaw = (matRes.srvDesc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0;
                                const UINT64 elemBytes = BufferViewElementBytesFromFormat(
                                    matRes.srvDesc.Format, matRes.srvDesc.Buffer.StructureByteStride, isRaw);
                                byteOff = matRes.srvDesc.Buffer.FirstElement * elemBytes;
                                viewBytes = static_cast<UINT64>(matRes.srvDesc.Buffer.NumElements) * elemBytes;
                            }
                            outTitleVa = meta.baseAddress + byteOff;
                            if (outSpanBytes) {
                                const UINT64 remBytes = (meta.backingBytes > byteOff)
                                    ? (meta.backingBytes - byteOff) : 0ull;
                                *outSpanBytes = (viewBytes > 0ull && remBytes > 0ull)
                                    ? (std::min)(viewBytes, remBytes)
                                    : (viewBytes > 0ull ? viewBytes : remBytes);
                            }
                            return true;
                        }
                    }
                }
            }
            if (descriptors && self->resourceRegistry) {
                const uint8_t effectiveKind = static_cast<uint8_t>(effectiveTok.kindAndGen & 0xFu);
                const bool isUav = effectiveKind == Bridge::kCpuMirrorKindUav ||
                                   effectiveKind == Bridge::kCpuMirrorKindLazyUav;
                if (outUav) *outUav = isUav;
                D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
                D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
                ComPtr<ID3D12Resource> resource;
                if (isUav) {
                    descriptors->InspectCpuMirrorUav(effectiveTok, uavDesc, resource);
                } else {
                    descriptors->InspectCpuMirrorSrv(effectiveTok, srvDesc, resource);
                }
                if (resource) {
                    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
                    if (self->resourceRegistry->TryPeekByNativeMetadata(resource.Get(), meta) &&
                        meta.baseAddress != 0ull) {
                        UINT64 byteOff = 0ull;
                        UINT64 viewBytes = 0ull;
                        if (uavDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
                            const bool isRaw = (uavDesc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
                            const UINT64 elemBytes = BufferViewElementBytesFromFormat(
                                uavDesc.Format, uavDesc.Buffer.StructureByteStride, isRaw);
                            if (uavDesc.Buffer.FirstElement >= meta.backingBytes / elemBytes) {
                                return false;
                            }
                            byteOff = uavDesc.Buffer.FirstElement * elemBytes;
                            viewBytes = static_cast<UINT64>(uavDesc.Buffer.NumElements) * elemBytes;
                        } else if (srvDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
                            const bool isRaw = (srvDesc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0;
                            const UINT64 elemBytes = BufferViewElementBytesFromFormat(
                                srvDesc.Format, srvDesc.Buffer.StructureByteStride, isRaw);
                            byteOff = srvDesc.Buffer.FirstElement * elemBytes;
                            viewBytes = static_cast<UINT64>(srvDesc.Buffer.NumElements) * elemBytes;
                        }
                        outTitleVa = meta.baseAddress + byteOff;
                        if (outSpanBytes) {
                            const UINT64 remBytes = (meta.backingBytes > byteOff)
                                ? (meta.backingBytes - byteOff) : 0ull;
                            *outSpanBytes = (viewBytes > 0ull && remBytes > 0ull)
                                ? (std::min)(viewBytes, remBytes)
                                : (viewBytes > 0ull ? viewBytes : remBytes);
                        }
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

UINT64 ResolveWrittenAddressWindowBytes(
    const ScarlettCommandList* self, UINT64 titleVa, UINT64 viewSpanBytes) noexcept
{
    if (viewSpanBytes > 0ull) {
        return viewSpanBytes;
    }
    if (!self || titleVa < 0x10000ull) {
        return 0ull;
    }
    if (self->resourceRegistry) {
        pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
        if (self->resourceRegistry->TryPeekAnyMetadata(
                titleVa, meta, D3D12_RESOURCE_DIMENSION_BUFFER)) {
            const UINT64 totalBytes = (meta.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                                       meta.desc.Width > 0ull)
                ? (meta.backingBytes > 0ull ? (std::min)(meta.backingBytes, meta.desc.Width) : meta.desc.Width)
                : meta.backingBytes;
            if (totalBytes > meta.offset) {
                return totalBytes - meta.offset;
            }
        }
    }
    return 0ull;
}

void RefreshComputeTableUmaBuffersSmart(
    const UmaBufferRefreshContext& ctx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount) noexcept
{
    if (!ctx.resourceRegistry || !descriptors || !descriptors->CpuCopyMirrorEnabled() ||
        ctx.isInPlace || titleHandle < 0x10000ull || tableCount == 0u) {
        return;
    }
    // Trimming a bounded table's trailing empty entries cannot change which
    // SRVs are visited. Let the refresh path read it once and use its memo,
    // which also tracks writes, remaps, and storage notifications.
    if (tableCount <= 512u) {
        (void)RefreshTranslatedTableUmaBuffers(ctx, descriptors, titleHandle, tableCount);
        return;
    }
    UINT effectiveScan = tableCount;
    std::array<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken, 256u> scanPrefix{};
    const auto scan = cmdlist_binding_detail::ScanOptComputeTableTokens(
        titleHandle, tableCount, false, scanPrefix);
    if (scan.valid && !scan.hasNonTokenNonZero) {
        if (!scan.hasSrvOrLazySrvToken) {
            return;
        }
        effectiveScan = scan.populatedEnd;
        if (effectiveScan == 0u) {
            return;
        }
    }
    const auto preScanned = scan.valid
        ? std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken>(
              scanPrefix.data(), scan.prefixTokenCount)
        : std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken>{};
    PreScannedTableUmaHint umaHint{};
    const bool hasHint = cmdlist_binding_detail::BuildOptTableUmaHint(
        scan.valid ? &scan : nullptr, effectiveScan, preScanned, umaHint);
    (void)RefreshTranslatedTableUmaBuffers(
        ctx, descriptors, titleHandle, effectiveScan, preScanned, hasHint ? &umaHint : nullptr);
}

} // namespace pc_compat::d3d12_internal::binding_detail
