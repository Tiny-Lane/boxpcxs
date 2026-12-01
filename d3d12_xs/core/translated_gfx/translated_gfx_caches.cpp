#include "translated_gfx_internal.h"
#include "../uma/uma_budget_trim.h"
#include "../../scarlett_gpu_written_tracker.h"

#include <cstdio>
#include <limits>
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
        pc_compat::translated_shader_cache::LeftOutComputeFamily family =
            pc_compat::translated_shader_cache::LeftOutComputeFamily::None;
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
                   slot.creationSlot == entry->creationSlot && slot.family == entry->leftOutFamily)
                : (!slot.hasHash && slot.titlePso == titlePso &&
                   slot.creationSlot == entry->creationSlot && slot.family == entry->leftOutFamily &&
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
        slot.family = entry->leftOutFamily;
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

std::atomic<int> g_deferredOutputBarriersSetting{-1}; // -1=uninit, 0=off, 1=on

struct ThreadLocalRootCatalogCache {
    const scarlett_compute::RootSignatureCatalog* catalog = nullptr;
    const void* titleRoot = nullptr;
    std::weak_ptr<const scarlett_compute::RootSignatureCatalog::Entry> entry;
};
thread_local ThreadLocalRootCatalogCache g_rootCatalogCache{};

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

struct AttachmentMetaListCache {
    using Entry = translated_gfx_detail::AttachmentMetaCacheEntry;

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

} // namespace

namespace translated_gfx_detail {

gfx::TranslatedDrawCounters g_translatedGfxCounters{};
std::atomic<UINT64> g_translatedGfxNoOverlay{0ull};
std::atomic<UINT64> g_gfxTableResolveOom{0ull};
std::atomic<UINT64> g_gfxTableResolveInv{0ull};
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

size_t TranslatedTableLeaseListCache::SetIndex(const ScarlettCommandList* list, UINT64 gen, UINT64 handle, UINT count,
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

TranslatedTableLeaseListCache::Entry* TranslatedTableLeaseListCache::Find(const ScarlettCommandList* list, UINT64 gen, UINT64 copyEpoch,
            UINT64 handle, UINT count, uint64_t bridgeEpoch, uint64_t heapGen,
            uint64_t halfViewSig) noexcept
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

void TranslatedTableLeaseListCache::Insert(const ScarlettCommandList* list,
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
            UINT64 aliasTwinCreateSeq,
            UINT boundAliasTwinCount,
            const std::array<ID3D12Resource*, 8u>& boundAliasTwins,
            UINT writtenAliasSourceCount,
            const std::array<ID3D12Resource*, 8u>& writtenAliasSources,
            uint64_t bridgeEpoch,
            uint64_t heapGen,
            uint64_t halfViewSig) noexcept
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

TranslatedTableLeaseListCache& GetTranslatedTableLeaseListCache() noexcept
{
    thread_local TranslatedTableLeaseListCache s_translatedTableLeaseCache{};
    return s_translatedTableLeaseCache;
}

void TranslatedGfxBindFilterCache::ResetOmRsState() noexcept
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

void TranslatedGfxBindFilterCache::EnsureList(const ScarlettCommandList& cmdList) noexcept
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
        ResetOmRsState();
        return;
    }
    if (streakActive &&
        (!cmdList.desktopGraphicsRootClobbered ||
         cmdList.activeDesktopGraphicsRoot != lastTranslatedRoot)) {
        ResetOmRsState();
    }
}

void TranslatedGfxBindFilterCache::InvalidateStreak(const ScarlettCommandList* cmdList) noexcept
{
    if (list == cmdList) {
        ResetOmRsState();
    }
}

void TranslatedGfxBindFilterCache::InvalidateOm(const ScarlettCommandList* cmdList) noexcept
{
    if (list == cmdList) {
        omValid = false;
    }
}

void TranslatedGfxBindFilterCache::Invalidate(const ScarlettCommandList* cmdList) noexcept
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
        ResetOmRsState();
    }
}

void TranslatedGfxBindFilterCache::MarkStreakCommitted(const ScarlettCommandList& cmdList, ID3D12RootSignature* targetRoot) noexcept
{
    if (list == &cmdList && generation == cmdList.recordingGeneration &&
        desktop == cmdList.desktop.Get()) {
        lastTranslatedRoot = targetRoot;
        streakActive = true;
    }
}

TranslatedGfxBindFilterCache& GetTranslatedGfxBindFilterCache() noexcept
{
    thread_local TranslatedGfxBindFilterCache s_translatedGfxBindFilter{};
    return s_translatedGfxBindFilter;
}

BuiltinProviderScratch& GetBuiltinProviderScratch() noexcept
{
    thread_local BuiltinProviderScratch s_builtinScratch{};
    return s_builtinScratch;
}

const AttachmentMetaCacheEntry& QueryAttachmentMetaCached(
    const ScarlettCommandList& list, ID3D12Resource* res) noexcept
{
    return g_attachmentMetaCache.GetOrQuery(list, res);
}

bool LookupBoundedRootViewCached(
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
    return g_boundedRootViewCache.Lookup(
        curList, heap, resource, offset, bytes, isUav, allowUnalignedBias,
        outHandle, outByteBias);
}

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
    UINT byteBias) noexcept
{
    g_boundedRootViewCache.Store(
        curList, heap, resource, offset, bytes, isUav, allowUnalignedBias,
        handle, leaseIndex, leasePtr, byteBias);
}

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

TranslatedOutputBarrierTracker& TranslatedOutputBarrierTracker::Instance() noexcept
{
    static auto* s_inst = new TranslatedOutputBarrierTracker();
    return *s_inst;
}

// Updates tracked states for desktopList to desired[0..desiredCount-1], filling
// outBarriers with the minimal delta transitions (returning removed attachments
// to COMMON and transitioning new/changed attachments to their target states).
UINT TranslatedOutputBarrierTracker::UpdateAndComputeDeltaBarriers(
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
    return barrierCount;
}

void TranslatedOutputBarrierTracker::Flush(ID3D12GraphicsCommandList* desktopList) noexcept
{
    if (!desktopList) {
        return;
    }
    if (desktopList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return;
    }
    if (activeListCount_.load(std::memory_order_acquire) == 0u) {
        return;
    }
    auto& shard = shards_[ShardIndex(desktopList)];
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
        // Indirect compute checks this epoch between calls. An empty flush
        // cannot invalidate arguments or close the current clamp batch.
        shard.flushEpochs[BucketIndex(desktopList)].fetch_add(1ull, std::memory_order_release);
    }
}

UINT64 TranslatedOutputBarrierTracker::ShardEpoch(const ID3D12GraphicsCommandList* desktopList) const noexcept
{
    if (!desktopList) {
        return 0ull;
    }
    return shards_[ShardIndex(desktopList)].flushEpochs[BucketIndex(desktopList)].load(
        std::memory_order_acquire) + 1ull;
}

D3D12_RESOURCE_STATES TranslatedOutputBarrierTracker::LookupState(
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

uint64_t TranslatedOutputBarrierTracker::HashListPtr(const ID3D12GraphicsCommandList* list) noexcept
{
    uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(list));
    x ^= x >> 33u;
    x *= 0xFF51AFD7ED558CCDull;
    x ^= x >> 33u;
    return x;
}

size_t TranslatedOutputBarrierTracker::ShardIndex(const ID3D12GraphicsCommandList* list) noexcept
{
    return static_cast<size_t>(HashListPtr(list)) & (kShardCount - 1u);
}

size_t TranslatedOutputBarrierTracker::BucketIndex(const ID3D12GraphicsCommandList* list) noexcept
{
    return static_cast<size_t>(HashListPtr(list) >> 4u) & (kEpochBucketsPerShard - 1u);
}

UINT64 MakeIndirectClampBatchEpoch(const ScarlettCommandList& list) noexcept
{
    // Live batches belong to the command list, even when the recording thread
    // switches lists. The batch separately checks generation and thread ID.
    // Local UMA refreshes and graphics writes explicitly close the live batch.
    const UINT64 barrierEpoch =
        TranslatedOutputBarrierTracker::Instance().ShardEpoch(list.desktop.Get());
    const UINT64 writeEpoch =
        list.cpuCopyMutationEpoch ^
        (list.indirectClampBarrierEpoch * 0x2545F4914F6CDD1Dull) ^
        (static_cast<UINT64>(list.frameMarkerUploads.size()) * 0xBF58476D1CE4E5B9ull) ^
        (static_cast<UINT64>(list.deferredCompletionWrites.size()) * 0x94D049BB133111EBull);
    return barrierEpoch ^ writeEpoch;
}

UINT64 CurrentTranslatedFrameIndex(const ScarlettCommandList& list) noexcept
{
    if (list.activePassShared) {
        return list.activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull;
    }
    return 0ull;
}

SharedReadOnlyTableLeaseCache& SharedReadOnlyTableLeaseCache::Instance() noexcept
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

bool SharedReadOnlyTableLeaseCache::Lookup(const Bridge* bridgePtr,
            UINT64 titleHandle,
            UINT tableCount,
            uint64_t digestLo,
            uint64_t digestHi,
            uint64_t bridgeEpoch,
            uint64_t heapGen,
            UINT64 curFrame,
            gfx::ResolvedGraphicsTable& outResolved,
            ComPtr<Lease>& outLease,
            uint64_t halfViewSig) noexcept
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

void SharedReadOnlyTableLeaseCache::Insert(const std::shared_ptr<const Bridge>& bridge,
            UINT64 titleHandle,
            UINT tableCount,
            uint64_t digestLo,
            uint64_t digestHi,
            uint64_t bridgeEpoch,
            uint64_t heapGen,
            UINT64 curFrame,
            const gfx::ResolvedGraphicsTable& resolved,
            Lease* lease,
            uint64_t halfViewSig) noexcept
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

void SharedReadOnlyTableLeaseCache::EvictForBridge(const Bridge* bridgePtr) noexcept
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

size_t SharedReadOnlyTableLeaseCache::ShardIndex(const Bridge* bridgePtr, UINT64 handle, UINT count,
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
    UINT* outPopulatedEnd,
    bool* outScanCompletedNoCbv,
    bool* outHasCbvToken) noexcept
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
            GetTranslatedTableLeaseListCache().Insert(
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
        GetTranslatedTableLeaseListCache().Insert(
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

void ResolveBoundDescriptorHeapsCached(
    const ScarlettCommandList& list,
    ID3D12DescriptorHeap*& outViewHeap,
    ID3D12DescriptorHeap*& outSamplerHeap) noexcept
{
    outViewHeap = nullptr;
    outSamplerHeap = nullptr;
    GetTranslatedGfxBindFilterCache().EnsureList(list);
    auto& bf = GetTranslatedGfxBindFilterCache();
    const UINT count = (std::min)(
        list.activeDesktopDescriptorHeapCount,
        static_cast<UINT>(list.activeDesktopDescriptorHeaps.size()));
    ID3D12DescriptorHeap* const h0 = (count > 0u) ? list.activeDesktopDescriptorHeaps[0] : nullptr;
    ID3D12DescriptorHeap* const h1 = (count > 1u) ? list.activeDesktopDescriptorHeaps[1] : nullptr;
    if (bf.cachedHeapCount == count && bf.cachedHeaps[0] == h0 && bf.cachedHeaps[1] == h1 &&
        count > 0u) {
        outViewHeap = bf.cachedViewHeap;
        outSamplerHeap = bf.cachedSamplerHeap;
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
    GetTranslatedGfxBindFilterCache().EnsureList(list);
    auto& bf = GetTranslatedGfxBindFilterCache();
    if (bf.cachedStrideRes == strideBuffer) {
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

UINT64 GetNativeGraphicsIndirectChunkCount() noexcept
{
    return g_translatedGfxCounters.execExecuteIndirect.load(std::memory_order_relaxed);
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
            "%s(slot=0x%X hash=%s family=%u fmt=%u disp=%u direct=%llu indirect=%llu)",
            i == 0u ? "" : ",", slot.creationSlot, hashHex,
            static_cast<unsigned>(slot.family), static_cast<unsigned>(slot.format),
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

void InvalidateTranslatedGfxOmState(const ScarlettCommandList* list) noexcept
{
    GetTranslatedGfxBindFilterCache().InvalidateOm(list);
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
        "clampBatch(open=%llu add=%llu sng=%llu sng1=%llu csOpen=%llu csAdd=%llu) "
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
        static_cast<unsigned long long>(g_translatedIndirectCounters.batchOpens.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.batchAppends.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.singleClamps.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.singleFastClamps.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.computeBatchOpens.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_translatedIndirectCounters.computeBatchAppends.load(std::memory_order_relaxed)),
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

} // namespace pc_compat::d3d12_internal

namespace pc_compat {

void FlushTranslatedOutputBarriersForDesktopList(ID3D12GraphicsCommandList* desktopList) noexcept
{
    d3d12_internal::translated_gfx_detail::TranslatedOutputBarrierTracker::Instance().Flush(desktopList);
}

} // namespace pc_compat
