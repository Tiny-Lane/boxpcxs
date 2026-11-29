#include "binding_internal.h"
#include "../uma/uma_buffer_refresh.h"
#include "../uma/uma_native_root_cbv.h"
#include "../../scarlett_gpu_written_tracker.h"
#include "../../memory/scarlett_memory_domains.h"
#include "../../memory/scarlett_translated_page_directory.h"
#include "../../srv_backing/srv_backing_formats.h"

#include <bit>
#include <shared_mutex>

namespace pc_compat::d3d12_internal::binding_detail {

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
        out.transferResources = &g_activeComputeRefreshList.list->transferResources;
        out.listKey = g_activeComputeRefreshList.list;
        out.computeRecording = &g_activeComputeRefreshList.list->computeRecording;
        out.listGeneration = g_activeComputeRefreshList.listGeneration;
    } else if (ctx->desktopList != nullptr) {
        out.listKey = ctx->desktopList;
        out.listGeneration = ctx->registryEpoch;
    }
}

// Tracks the live unified UmaRootBufferPool owned by ComputePipelineRegistry so compute
// dispatches and translated graphics draws share the exact same GPU backing buffers.
class UnifiedUmaPoolTracker {
public:
    static UnifiedUmaPoolTracker& Instance() noexcept
    {
        static UnifiedUmaPoolTracker s_tracker;
        return s_tracker;
    }

    void NoteActivePool(
        const std::shared_ptr<const void>& ownerToken,
        pc_compat::scarlett_compute::UmaRootBufferPool* pool) noexcept
    {
        if (!pool) {
            return;
        }
        const void* const key = ownerToken.get();
        if (lastOwnerKey_.load(std::memory_order_acquire) == key &&
            lastPool_.load(std::memory_order_acquire) == pool) {
            return;
        }
        std::unique_lock<std::shared_mutex> lock(mutex_);
        lastOwnerToken_ = ownerToken;
        lastOwnerKey_.store(key, std::memory_order_release);
        lastPool_.store(pool, std::memory_order_release);
    }

    pc_compat::scarlett_compute::UmaRootBufferPool* AcquirePoolForOwner(
        const void* ownerKey,
        std::shared_ptr<const void>& outPin) noexcept
    {
        outPin.reset();
        if (ownerKey != nullptr) {
            // Fast thread-local weak pin avoids shared_mutex acquisition on steady-state calls.
            struct TlPin {
                const void* ownerKey = nullptr;
                pc_compat::scarlett_compute::UmaRootBufferPool* pool = nullptr;
                std::weak_ptr<const void> token;
            };
            static thread_local TlPin s_tlPin{};
            if (s_tlPin.ownerKey == ownerKey &&
                lastOwnerKey_.load(std::memory_order_acquire) == ownerKey) {
                auto* const activePool = lastPool_.load(std::memory_order_acquire);
                if (activePool != nullptr && s_tlPin.pool == activePool) {
                    if (auto pinned = s_tlPin.token.lock()) {
                        outPin = std::move(pinned);
                        return activePool;
                    }
                }
            }
            std::shared_lock<std::shared_mutex> lock(mutex_);
            if (lastOwnerKey_.load(std::memory_order_relaxed) == ownerKey) {
                if (auto pinned = lastOwnerToken_.lock()) {
                    auto* const pool = lastPool_.load(std::memory_order_relaxed);
                    s_tlPin.ownerKey = ownerKey;
                    s_tlPin.pool = pool;
                    s_tlPin.token = pinned;
                    outPin = std::move(pinned);
                    return pool;
                }
            }
        }
        return &FallbackPool();
    }

private:
    static pc_compat::scarlett_compute::UmaRootBufferPool& FallbackPool() noexcept
    {
        static pc_compat::scarlett_compute::UmaRootBufferPool s_fallback;
        return s_fallback;
    }

    mutable std::shared_mutex mutex_;
    std::weak_ptr<const void> lastOwnerToken_;
    std::atomic<const void*> lastOwnerKey_{nullptr};
    std::atomic<pc_compat::scarlett_compute::UmaRootBufferPool*> lastPool_{nullptr};
};

constexpr uint32_t kRootVaDecision_RouteToUmaPool = 1u;
constexpr uint32_t kRootVaDecision_NativeDirect = 2u;
constexpr uint32_t kRootVaDecision_NativeProxy = 3u;

enum class BindingDecisionDomain : uint16_t {
    ComputeRootKernel = 2u,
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

enum class KnownKernelClass : uint32_t {
    Unknown = 0u,
    PrefixSum = 1u,
    BvhDecompressHeader = 2u,
    ResetCounterOrIndex = 3u,
    CopyCounters = 4u,
    CopyBvh = 5u,
    RadixReset = 6u,
    RadixCount = 7u,
    RadixAlloc = 8u,
    ResetKdop = 9u,
    BuildApexPointMap = 10u,
    PtConstructBvh4 = 11u,
    ConstructBvh4 = 12u,
};

} // namespace

void SetActiveComputeRefreshList(ScarlettCommandList* list, UINT64 listGeneration) noexcept
{
    g_activeComputeRefreshList.list = list;
    g_activeComputeRefreshList.listGeneration = listGeneration;
}

bool IsBvhEmptyForActiveComputeList(ID3D12GraphicsCommandList* desktop) noexcept
{
    const auto* list = g_activeComputeRefreshList.list;
    return !list || list->desktop.Get() != desktop ||
           !list->bvhRaytracingActive || !list->translatedPageDirectory ||
           !list->translatedPageDirectory->HasCompletedBvhBuild();
}

namespace {

struct ComputeTableScanResult {
    bool valid = false;
    bool cacheable = false;
    bool allTokensMirrored = false;
    bool hasNonTokenNonZero = false;
    bool readOnlyCrossListSafe = false;
    bool hasAnyToken = false;
    bool hasCbvToken = false;
    bool cbvPayloadsHashed = false;
    bool hasUavToken = false;
    bool hasSrvOrLazySrvToken = false;
    bool hasDeferredUmaTexToken = false;
    bool uavSlotsOverflow = false;
    bool earlyStopped = false;
    UINT populatedEnd = 0u;
    UINT uavSlotCount = 0u;
    std::array<UINT, 8u> uavSlots{};
    uint64_t digestLo = 0ull;
    uint64_t digestHi = 0ull;
};

bool CopyComputeTableTokensFast(void* dst, const void* src, SIZE_T bytes) noexcept
{
    if (!dst || !src || bytes == 0u) {
        return false;
    }
    const uint64_t addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(src));
    if (pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(addr, dst, static_cast<size_t>(bytes))) {
        return true;
    }
    return pc_compat::detail::SehCopyCurrentProcessMemory(dst, src, bytes);
}

bool HashComputeCbvPayloadBytes(UINT64 titleAddr, UINT byteCount, uint64_t& h0, uint64_t& h1) noexcept
{
    constexpr UINT kMaxSingleCbvBytes = 16384u;
    constexpr UINT kChunkBytes = 512u;
    const UINT64 cpuAddr = pc_compat::TranslateScarlettUmaAlias(titleAddr);
    if (cpuAddr < 0x10000ull || byteCount == 0u || byteCount > kMaxSingleCbvBytes ||
        static_cast<UINT64>(byteCount) > UINT64_MAX - cpuAddr) {
        return false;
    }
    alignas(8) uint64_t buf[kChunkBytes / sizeof(uint64_t)]{};
    const auto* const srcBase = reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(cpuAddr));
    for (UINT off = 0u; off < byteCount; off += kChunkBytes) {
        const UINT len = (std::min)(kChunkBytes, byteCount - off);
        if (!CopyComputeTableTokensFast(buf, srcBase + off, len)) {
            return false;
        }
        const UINT fullQwords = len >> 3u;
        for (UINT k = 0u; k < fullQwords; ++k) {
            const uint64_t v = buf[k];
            h0 ^= v;
            h0 *= 0x100000001B3ull;
            h1 ^= v + 0x9E3779B97F4A7C15ull + (h1 << 6u) + (h1 >> 2u);
        }
        const UINT remBytes = len & 7u;
        if (remBytes != 0u) {
            uint64_t tail = 0ull;
            std::memcpy(&tail, reinterpret_cast<const uint8_t*>(buf) + (fullQwords << 3u), remBytes);
            h0 ^= tail;
            h0 *= 0x100000001B3ull;
            h1 ^= tail + 0x9E3779B97F4A7C15ull + (h1 << 6u) + (h1 >> 2u);
        }
    }
    return true;
}

ComputeTableScanResult ScanComputeCpuMirrorTableTokens(
    UINT64 titleHandle,
    UINT tableCount,
    bool hashCbvPayloads = true,
    bool allowEarlyStop = false) noexcept
{
    ComputeTableScanResult res{};
    if (titleHandle < 0x10000ull || tableCount == 0u || tableCount > 4096u) {
        return res;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    constexpr UINT kChunkTokens = 256u;
    constexpr UINT kMaxTrackedCbvSlots = 8u;
    constexpr UINT kMaxTotalCbvHashBytes = 32768u;
    constexpr size_t kQwordsPerToken = sizeof(Bridge::CpuMirrorToken) / sizeof(uint64_t);
    static_assert((sizeof(Bridge::CpuMirrorToken) % sizeof(uint64_t)) == 0u);
    Bridge::CpuMirrorToken chunk[kChunkTokens];
    const auto* const srcBase =
        reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle));

    bool allTokensMirrored = true;
    bool hasNonTokenNonZero = false;
    uint64_t h0 = 0xCBF29CE484222325ull ^ static_cast<uint64_t>(tableCount);
    uint64_t h1 = 0x9E3779B97F4A7C15ull ^ titleHandle;
    UINT populatedEnd = 0u;
    struct TrackedCbvSlice {
        UINT64 titleAddr = 0ull;
        UINT bytes = 0u;
    };
    std::array<TrackedCbvSlice, kMaxTrackedCbvSlots> cbvSlices{};
    UINT cbvSliceCount = 0u;
    UINT totalCbvBytes = 0u;
    bool cbvHashEligible = true;
    UINT consecutiveZeroSlots = 0u;
    bool earlyStopped = false;
    UINT scannedSlots = 0u;

    for (UINT offset = 0u; offset < tableCount && !earlyStopped; offset += kChunkTokens) {
        const UINT chunkCount = (std::min)(kChunkTokens, tableCount - offset);
        const SIZE_T byteCount = static_cast<SIZE_T>(chunkCount) * sizeof(Bridge::CpuMirrorToken);
        if (!CopyComputeTableTokensFast(
                chunk, srcBase + static_cast<SIZE_T>(offset) * sizeof(Bridge::CpuMirrorToken), byteCount)) {
            return ComputeTableScanResult{};
        }
        for (UINT i = 0u; i < chunkCount; ++i) {
            const auto& tok = chunk[i];
            const UINT slotIdx = offset + i;
            scannedSlots = slotIdx + 1u;
            uint64_t q[kQwordsPerToken];
            std::memcpy(q, &tok, sizeof(q));
            const uint64_t anyBits = q[0] | q[1] | q[2] | q[3];
            for (size_t k = 0u; k < kQwordsPerToken; ++k) {
                h0 ^= q[k];
                h0 *= 0x100000001B3ull;
                h1 ^= q[k] + 0x9E3779B97F4A7C15ull + (h1 << 6u) + (h1 >> 2u);
            }
            if (tok.magic == Bridge::kCpuMirrorTokenMagic) {
                consecutiveZeroSlots = 0u;
                const uint8_t kind = static_cast<uint8_t>(tok.kindAndGen & 0xFu);
                res.hasAnyToken = true;
                populatedEnd = slotIdx + 1u;
                if (kind == Bridge::kCpuMirrorKindCbv && tok.cbv.titleAddr != 0ull) {
                    res.hasCbvToken = true;
                    if (hashCbvPayloads && cbvHashEligible) {
                        const UINT cbvBytes = (tok.cbv.titleSize != 0u)
                            ? tok.cbv.titleSize
                            : tok.cbv.alignedSize;
                        if (cbvSliceCount < kMaxTrackedCbvSlots &&
                            cbvBytes > 0u && cbvBytes <= 16384u &&
                            totalCbvBytes + cbvBytes <= kMaxTotalCbvHashBytes) {
                            cbvSlices[cbvSliceCount++] = TrackedCbvSlice{tok.cbv.titleAddr, cbvBytes};
                            totalCbvBytes += cbvBytes;
                        } else {
                            cbvHashEligible = false;
                        }
                    }
                } else if (kind == Bridge::kCpuMirrorKindUav || kind == Bridge::kCpuMirrorKindLazyUav) {
                    res.hasUavToken = true;
                    if (res.uavSlotCount < res.uavSlots.size()) {
                        res.uavSlots[res.uavSlotCount++] = slotIdx;
                    } else {
                        res.uavSlotsOverflow = true;
                    }
                } else if (kind == Bridge::kCpuMirrorKindSrv || kind == Bridge::kCpuMirrorKindLazySrv) {
                    res.hasSrvOrLazySrvToken = true;
                } else if (kind == Bridge::kCpuMirrorKindDeferredUmaTex) {
                    res.hasDeferredUmaTexToken = true;
                }
            } else {
                allTokensMirrored = false;
                if (anyBits != 0ull) {
                    consecutiveZeroSlots = 0u;
                    hasNonTokenNonZero = true;
                    populatedEnd = slotIdx + 1u;
                } else if (allowEarlyStop) {
                    ++consecutiveZeroSlots;
                    if (scannedSlots >= 64u && consecutiveZeroSlots >= 64u) {
                        earlyStopped = true;
                        break;
                    }
                }
            }
        }
    }

    if (earlyStopped) {
        h0 ^= static_cast<uint64_t>(scannedSlots) ^ 0x517CC1B727220A95ull;
        h0 *= 0x100000001B3ull;
    }

    bool cbvPayloadsHashed = false;
    if (hashCbvPayloads && res.hasCbvToken && cbvHashEligible && cbvSliceCount > 0u && !hasNonTokenNonZero) {
        cbvPayloadsHashed = true;
        for (UINT ci = 0u; ci < cbvSliceCount; ++ci) {
            if (!HashComputeCbvPayloadBytes(cbvSlices[ci].titleAddr, cbvSlices[ci].bytes, h0, h1)) {
                cbvPayloadsHashed = false;
                break;
            }
        }
    }

    res.valid = true;
    res.allTokensMirrored = allTokensMirrored;
    res.hasNonTokenNonZero = hasNonTokenNonZero;
    res.earlyStopped = earlyStopped;
    res.populatedEnd = populatedEnd;
    res.cbvPayloadsHashed = cbvPayloadsHashed;
    res.digestLo = h0;
    res.digestHi = h1;
    res.cacheable =
        res.hasAnyToken && !hasNonTokenNonZero &&
        (!hashCbvPayloads || !res.hasCbvToken || cbvPayloadsHashed);
    res.readOnlyCrossListSafe = res.cacheable && !res.hasCbvToken && !res.hasUavToken && !res.hasDeferredUmaTexToken;
    return res;
}

struct ComputeTableLeaseListCache {
    using Lease = pc_compat::ScarlettDescriptorBridge::DynamicTableLease;
    static constexpr size_t kSets = 128u;
    static constexpr size_t kWays = 4u;

    struct Entry {
        const ScarlettCommandList* list = nullptr;
        UINT64 gen = 0ull;
        UINT64 copyEpoch = 0ull;
        uint64_t bridgeEpoch = 0ull;
        uint64_t heapGen = 0ull;
        UINT64 handle = 0ull;
        UINT tableCount = 0u;
        UINT resolvedCount = 0u;
        uint64_t digestLo = 0ull;
        uint64_t digestHi = 0ull;
        uint64_t halfViewSig = 0ull;
        size_t leaseIndex = SIZE_MAX;
        const Lease* leasePtr = nullptr;
        ID3D12DescriptorHeap* heap = nullptr;
        UINT heapIndex = 0u;
        bool isSampler = false;
        bool isDirectVisible = false;
        bool cbvVerified = false;
        bool hasUavToken = false;
        bool hasSrvOrLazySrvToken = false;
        UINT populatedEnd = 0u;
        bool uavResourcesValid = false;
        bool uavResourcesOverflow = false;
        UINT uavResCount = 0u;
        std::array<ID3D12Resource*, 8u> uavRes{};
        bool hasNonTokenNonZero = false;
    };

    std::array<std::array<Entry, kWays>, kSets> sets{};
    std::array<uint8_t, kSets> nextWay{};

    static size_t SetIndex(const ScarlettCommandList* list, UINT64 handle, UINT count,
                           uint64_t halfViewSig) noexcept
    {
        uint64_t x = (handle >> 5u) ^
            (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(list)) * 0x9E3779B185EBCA87ull) ^
            (static_cast<uint64_t>(count) * 0x94D049BB133111EBull) ^
            (halfViewSig * 0x517CC1B727220A95ull);
        x ^= x >> 33u;
        x *= 0xFF51AFD7ED558CCDull;
        x ^= x >> 33u;
        return static_cast<size_t>(x) & (kSets - 1u);
    }

    const Entry* Find(const ScarlettCommandList* list, UINT64 gen, UINT64 copyEpoch,
                      UINT64 handle, UINT count, uint64_t halfViewSig = 0ull) const noexcept
    {
        const auto& ways = sets[SetIndex(list, handle, count, halfViewSig)];
        for (const auto& e : ways) {
            if (e.list == list && e.gen == gen && e.handle == handle && e.tableCount == count &&
                e.halfViewSig == halfViewSig &&
                (e.isSampler || e.copyEpoch == copyEpoch)) {
                return &e;
            }
        }
        return nullptr;
    }

    void Insert(const Entry& entry) noexcept
    {
        const size_t setIdx = SetIndex(entry.list, entry.handle, entry.tableCount, entry.halfViewSig);
        auto& ways = sets[setIdx];
        for (auto& e : ways) {
            if (e.list == entry.list && e.gen == entry.gen &&
                e.handle == entry.handle && e.tableCount == entry.tableCount &&
                e.halfViewSig == entry.halfViewSig) {
                e = entry;
                return;
            }
        }
        const size_t victim = static_cast<size_t>(nextWay[setIdx]++ & (kWays - 1u));
        ways[victim] = entry;
    }
};

thread_local ComputeTableLeaseListCache g_computeTableLeaseListCache{};

// Cross-list same-frame direct-visible table dedup cache (DIRECT_ONCE):
// avoids re-entering ResolveGpuTableForTranslated / BridgeSharedLockGuard when
// multiple command lists in the same frame bind the exact same unchanged direct-visible table.
struct FrameDirectComputeTableCache {
    static constexpr size_t kSets = 64u;
    static constexpr size_t kWays = 4u;

    struct Entry {
        const pc_compat::ScarlettDescriptorBridge* bridge = nullptr;
        uint64_t bridgeEpoch = 0ull;
        uint64_t heapGen = 0ull;
        UINT64 frame = 0ull;
        UINT64 handle = 0ull;
        UINT tableCount = 0u;
        uint64_t digestLo = 0ull;
        uint64_t digestHi = 0ull;
        uint64_t halfViewSig = 0ull;
        ID3D12DescriptorHeap* heap = nullptr;
        UINT heapIndex = 0u;
        bool hasUavToken = false;
        bool hasSrvOrLazySrvToken = false;
        bool cbvVerified = false;
        UINT populatedEnd = 0u;
        bool uavResourcesValid = false;
        bool uavResourcesOverflow = false;
        UINT uavResCount = 0u;
        std::array<ID3D12Resource*, 8u> uavRes{};
    };

    std::array<std::array<Entry, kWays>, kSets> sets{};
    std::array<uint8_t, kSets> nextWay{};

    static size_t SetIndex(UINT64 handle, UINT count, uint64_t halfViewSig) noexcept
    {
        uint64_t x = (handle >> 5u) ^
            (static_cast<uint64_t>(count) * 0x94D049BB133111EBull) ^
            (halfViewSig * 0x517CC1B727220A95ull);
        x ^= x >> 33u;
        x *= 0xFF51AFD7ED558CCDull;
        x ^= x >> 33u;
        return static_cast<size_t>(x) & (kSets - 1u);
    }

    const Entry* Find(const pc_compat::ScarlettDescriptorBridge* bridge,
                      uint64_t bridgeEpoch,
                      uint64_t heapGen,
                      UINT64 frame,
                      UINT64 handle,
                      UINT count,
                      uint64_t digestLo,
                      uint64_t digestHi,
                      bool requireCbvVerified = true,
                      uint64_t halfViewSig = 0ull) const noexcept
    {
        const auto& ways = sets[SetIndex(handle, count, halfViewSig)];
        for (const auto& e : ways) {
            if (e.bridge == bridge &&
                e.bridgeEpoch == bridgeEpoch &&
                e.heapGen == heapGen &&
                e.frame == frame &&
                e.handle == handle &&
                e.tableCount == count &&
                e.digestLo == digestLo &&
                e.digestHi == digestHi &&
                e.halfViewSig == halfViewSig &&
                (!requireCbvVerified || e.cbvVerified)) {
                return &e;
            }
        }
        return nullptr;
    }

    void Insert(const Entry& entry) noexcept
    {
        const size_t setIdx = SetIndex(entry.handle, entry.tableCount, entry.halfViewSig);
        auto& ways = sets[setIdx];
        for (auto& e : ways) {
            if (e.bridge == entry.bridge && e.handle == entry.handle &&
                e.tableCount == entry.tableCount && e.halfViewSig == entry.halfViewSig) {
                e = entry;
                return;
            }
        }
        const size_t victim = static_cast<size_t>(nextWay[setIdx]++ & (kWays - 1u));
        ways[victim] = entry;
    }
};

thread_local FrameDirectComputeTableCache g_frameDirectComputeTableCache{};

struct ComputeUmaRefreshMemo {
    static constexpr size_t kSets = 64u;
    struct Entry {
        const ScarlettCommandList* list = nullptr;
        UINT64 gen = 0ull;
        UINT64 copyEpoch = 0ull;
        UINT64 handle = 0ull;
        UINT scanCount = 0u;
        uint64_t digestLo = 0ull;
        uint64_t digestHi = 0ull;
    };
    std::array<std::array<Entry, 2u>, kSets> sets{};
    std::array<uint8_t, kSets> nextWay{};

    static size_t SetIndex(const ScarlettCommandList* list, UINT64 handle) noexcept
    {
        uint64_t x = (handle >> 5u) ^
            (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(list)) * 0x9E3779B185EBCA87ull);
        x ^= x >> 33u;
        return static_cast<size_t>(x) & (kSets - 1u);
    }

    bool AlreadyRefreshed(const ScarlettCommandList* list, UINT64 gen, UINT64 copyEpoch,
                          UINT64 handle, UINT scanCount, uint64_t dLo, uint64_t dHi) const noexcept
    {
        const auto& ways = sets[SetIndex(list, handle)];
        for (const auto& e : ways) {
            if (e.list == list && e.gen == gen && e.copyEpoch == copyEpoch &&
                e.handle == handle && e.scanCount >= scanCount &&
                e.digestLo == dLo && e.digestHi == dHi) {
                return true;
            }
        }
        return false;
    }

    void Record(const ScarlettCommandList* list, UINT64 gen, UINT64 copyEpoch,
                UINT64 handle, UINT scanCount, uint64_t dLo, uint64_t dHi) noexcept
    {
        const size_t setIdx = SetIndex(list, handle);
        auto& ways = sets[setIdx];
        for (auto& e : ways) {
            if (e.list == list && e.gen == gen && e.handle == handle) {
                e = Entry{list, gen, copyEpoch, handle, scanCount, dLo, dHi};
                return;
            }
        }
        const size_t victim = static_cast<size_t>(nextWay[setIdx]++ & 1u);
        ways[victim] = Entry{list, gen, copyEpoch, handle, scanCount, dLo, dHi};
    }
};

thread_local ComputeUmaRefreshMemo g_computeUmaRefreshMemo{};

class SharedComputeReadOnlyTableLeaseCache final {
public:
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    using Lease = Bridge::DynamicTableLease;

    static constexpr size_t kShardCount = 16u;
    static constexpr size_t kMaxEntriesPerShard = 8u;
    static constexpr UINT kMaxCachedTableCount = 512u;
    static constexpr UINT kMaxTotalCachedSlots = 16384u;
    static constexpr UINT64 kMaxFrameAge = 2ull;
    static_assert((kShardCount & (kShardCount - 1u)) == 0u);

    static SharedComputeReadOnlyTableLeaseCache& Instance() noexcept
    {
        static auto* s_instance = []() noexcept {
            auto* inst = new SharedComputeReadOnlyTableLeaseCache();
            pc_compat::scarlett_compute::RegisterBridgeLeaseEvictHook(
                [](const Bridge* bridge) noexcept {
                    SharedComputeReadOnlyTableLeaseCache::Instance().EvictForBridge(bridge);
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
                UINT64 curFrame,
                ID3D12DescriptorHeap*& outHeap,
                UINT& outHeapIndex,
                ComPtr<Lease>& outLease,
                uint64_t halfViewSig = 0ull) noexcept
    {
        outHeap = nullptr;
        outHeapIndex = 0u;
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
            outHeap = e.heap;
            outHeapIndex = e.heapIndex;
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
                UINT64 curFrame,
                ID3D12DescriptorHeap* heap,
                UINT heapIndex,
                Lease* lease,
                uint64_t halfViewSig = 0ull) noexcept
    {
        if (!bridge || !lease || !heap || titleHandle == 0ull || tableCount == 0u ||
            tableCount > kMaxCachedTableCount || lease->Count() != tableCount) {
            return;
        }
        const Bridge* const bridgePtr = bridge.get();
        auto& shard = shards_[ShardIndex(bridgePtr, titleHandle, tableCount, halfViewSig)];
        std::array<ComPtr<Lease>, kMaxEntriesPerShard> evicted{};
        size_t evictedCount = 0u;
        AcquireSRWLockExclusive(&shard.lock);
        size_t writeIdx = 0u;
        for (size_t i = 0u; i < shard.count; ++i) {
            auto& e = shard.entries[i];
            const bool stale = !e.lease || e.bridgeWeak.expired() ||
                (curFrame != 0ull && e.lastUsedFrame != 0ull && curFrame > e.lastUsedFrame + kMaxFrameAge);
            if (stale) {
                if (e.lease) {
                    totalSlots_.fetch_sub(e.tableCount, std::memory_order_relaxed);
                    if (evictedCount < evicted.size()) {
                        evicted[evictedCount++] = std::move(e.lease);
                    }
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
                e.halfViewSig = halfViewSig;
                e.heap = heap;
                e.heapIndex = heapIndex;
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
            dst.halfViewSig = halfViewSig;
            dst.heap = heap;
            dst.heapIndex = heapIndex;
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
                victim.halfViewSig = halfViewSig;
                victim.heap = heap;
                victim.heapIndex = heapIndex;
                victim.lease = lease;
                victim.lastUsedFrame = curFrame;
                victim.lruSeq = seq;
                totalSlots_.fetch_add(tableCount, std::memory_order_relaxed);
            }
        }
        ReleaseSRWLockExclusive(&shard.lock);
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
                        if (evictedCount < evicted.size()) {
                            evicted[evictedCount++] = std::move(e.lease);
                        }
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
        uint64_t halfViewSig = 0ull;
        ID3D12DescriptorHeap* heap = nullptr;
        UINT heapIndex = 0u;
        ComPtr<Lease> lease;
        UINT64 lastUsedFrame = 0ull;
        uint64_t lruSeq = 0ull;
    };

    static size_t ShardIndex(const Bridge* bridgePtr, UINT64 handle, UINT count,
                             uint64_t halfViewSig) noexcept
    {
        uint64_t x = (handle >> 5u) ^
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

} // namespace

bool TryFastLookupComputeRootUmaTls(
    const void* registryKey,
    UINT64 registryEpoch,
    ID3D12Device* device,
    const void* ownerKey,
    UINT64 titleVa,
    D3D12_ROOT_PARAMETER_TYPE paramType,
    UINT64 minRequiredBytes,
    pc_compat::scarlett_compute::ResolvedRootGpuVa& out) noexcept
{
    std::shared_ptr<const void> pin;
    auto* pool = UnifiedUmaPoolTracker::Instance().AcquirePoolForOwner(ownerKey, pin);
    return pool && pool->TryFastLookupTls(
        registryKey, registryEpoch, device, titleVa, paramType, minRequiredBytes, out);
}

bool ResolveComputeRootUma(
    const void* registryKey,
    UINT64 registryEpoch,
    ID3D12Device* device,
    const std::shared_ptr<const void>& ownerShared,
    UINT64 titleVa,
    D3D12_ROOT_PARAMETER_TYPE paramType,
    UINT64 minRequiredBytes,
    pc_compat::scarlett_compute::ResolvedRootGpuVa& out,
    bool* outCreatedNew,
    bool* outBoundsRecovered) noexcept
{
    std::shared_ptr<const void> pin;
    auto* pool = UnifiedUmaPoolTracker::Instance().AcquirePoolForOwner(ownerShared.get(), pin);
    return pool && pool->ResolveWithBounds(
        registryKey, registryEpoch, device, titleVa, paramType, minRequiredBytes,
        out, outCreatedNew, outBoundsRecovered);
}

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
    constexpr size_t kSetCount = 64u;
    struct CacheEntry {
        const void* catalog = nullptr;
        const void* root = nullptr;
        std::weak_ptr<const pc_compat::scarlett_compute::RootSignatureCatalog::Entry> entry;
    };
    struct CacheSet {
        CacheEntry ways[2]{};
        uint8_t nextVictim = 0u;
    };
    static thread_local std::array<CacheSet, kSetCount> s_cache{};
    const uint64_t key =
        (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(root)) >> 4u) ^
        (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(catalog)) >> 5u);
    const size_t idx = static_cast<size_t>((key * 0x9E3779B97F4A7C15ull) >> 58u) & (kSetCount - 1u);
    auto& set = s_cache[idx];
    if (set.ways[0].catalog == catalog && set.ways[0].root == root) {
        if (auto sp = set.ways[0].entry.lock()) {
            set.nextVictim = 1u;
            return sp;
        }
    }
    if (set.ways[1].catalog == catalog && set.ways[1].root == root) {
        if (auto sp = set.ways[1].entry.lock()) {
            set.nextVictim = 0u;
            return sp;
        }
    }
    auto found = catalog->Find(root);
    if (found) {
        const size_t victim = set.nextVictim & 1u;
        set.nextVictim = static_cast<uint8_t>(victim ^ 1u);
        auto& slot = set.ways[victim];
        slot.catalog = catalog;
        slot.root = root;
        slot.entry = found;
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
    constexpr size_t kSetCount = 64u;
    struct CacheEntry {
        const void* registry = nullptr;
        const void* titlePipeline = nullptr;
        std::weak_ptr<const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry> entry;
    };
    struct CacheSet {
        CacheEntry ways[2]{};
        uint8_t nextVictim = 0u;
    };
    static thread_local std::array<CacheSet, kSetCount> s_cache{};
    const uint64_t key =
        (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(titlePipeline)) >> 4u) ^
        (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(registry)) >> 5u);
    const size_t idx = static_cast<size_t>((key * 0x9E3779B97F4A7C15ull) >> 58u) & (kSetCount - 1u);
    auto& set = s_cache[idx];
    if (set.ways[0].registry == registry && set.ways[0].titlePipeline == titlePipeline) {
        if (auto sp = set.ways[0].entry.lock()) {
            if (!sp->pendingTranslation) {
                set.nextVictim = 1u;
                return sp;
            }
        }
    }
    if (set.ways[1].registry == registry && set.ways[1].titlePipeline == titlePipeline) {
        if (auto sp = set.ways[1].entry.lock()) {
            if (!sp->pendingTranslation) {
                set.nextVictim = 0u;
                return sp;
            }
        }
    }
    auto found = registry->Find(titlePipeline);
    if (found && !found->pendingTranslation) {
        const size_t victim = set.nextVictim & 1u;
        set.nextVictim = static_cast<uint8_t>(victim ^ 1u);
        auto& slot = set.ways[victim];
        slot.registry = registry;
        slot.titlePipeline = titlePipeline;
        slot.entry = found;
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
    constexpr size_t kSetCount = 64u;
    struct Entry {
        void* caller = nullptr;
        UINT_PTR rva = 0u;
        bool valid = false;
    };
    struct Set {
        Entry ways[2]{};
        uint8_t nextVictim = 0u;
    };
    static thread_local std::array<Set, kSetCount> s_cache{};
    const uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(caller)) >> 2u;
    const size_t idx = static_cast<size_t>((key * 0x9E3779B97F4A7C15ull) >> 58u) & (kSetCount - 1u);
    auto& set = s_cache[idx];
    if (set.ways[0].valid && set.ways[0].caller == caller) {
        set.nextVictim = 1u;
        return set.ways[0].rva;
    }
    if (set.ways[1].valid && set.ways[1].caller == caller) {
        set.nextVictim = 0u;
        return set.ways[1].rva;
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
    const size_t victim = set.nextVictim & 1u;
    set.nextVictim = static_cast<uint8_t>(victim ^ 1u);
    auto& slot = set.ways[victim];
    slot.caller = caller;
    slot.rva = rva;
    slot.valid = true;
    return rva;
}
bool CanSatisfyComputeBufferParam(
    D3D12_ROOT_PARAMETER_TYPE paramType,
    const D3D12_RESOURCE_DESC& desc,
    UINT64 offset,
    UINT64 backingBytes) noexcept
{
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || offset >= desc.Width) {
        return false;
    }
    const UINT64 nativeRemaining = desc.Width - offset;
    const UINT64 backingRemaining = (backingBytes > offset)
        ? (backingBytes - offset)
        : nativeRemaining;
    const UINT64 avail = (std::min)(nativeRemaining, backingRemaining);
    if (avail == 0ull) {
        return false;
    }
    if (paramType == D3D12_ROOT_PARAMETER_TYPE_CBV) {
        return (offset & 255ull) == 0ull;
    }
    if (paramType == D3D12_ROOT_PARAMETER_TYPE_SRV) {
        return (offset & 3ull) == 0ull &&
               (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0 &&
               avail >= 4ull;
    }
    if (paramType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
        return (offset & 3ull) == 0ull &&
               (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 &&
               avail >= 4ull;
    }
    return true;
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
        UnifiedUmaPoolTracker::Instance().NoteActivePool(ctx->ownerToken, ctx->umaPool);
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
        UnifiedUmaPoolTracker::Instance().NoteActivePool(ctx->ownerToken, ctx->umaPool);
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
    const UINT64 nativeRemaining = resolved.desc.Width - resolved.offset;
    const UINT64 backingRemaining = (resolved.backingBytes > resolved.offset)
        ? (resolved.backingBytes - resolved.offset)
        : nativeRemaining;
    const UINT64 remainingBytes = (std::min)(nativeRemaining, backingRemaining);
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
    static thread_local std::array<ComputeRootProbeSlot, 8> s_slots{};
    static thread_local UINT64 s_seq = 0ull;
    static thread_local size_t s_lastIdx = 0u;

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

bool MatchesComputeShaderHash16(
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry& pso,
    const std::array<unsigned char, 16>& expected) noexcept
{
    return pso.hasHash && std::memcmp(pso.shaderHash.data(), expected.data(), expected.size()) == 0;
}

KnownKernelClass ClassifyKnownKernelCached(
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry& pso) noexcept
{
    if (!pso.hasHash) {
        return KnownKernelClass::Unknown;
    }

    uint64_t hashLo = 0ull;
    uint64_t hashHi = 0ull;
    std::memcpy(&hashLo, pso.shaderHash.data(), 8u);
    std::memcpy(&hashHi, pso.shaderHash.data() + 8u, 8u);
    const uint64_t optKey = MakeBindingDecisionKey(
        BindingDecisionDomain::ComputeRootKernel, hashLo, hashHi);
    uint32_t cached = 0u;
    if (BindingDecisionCache::Global().TryGet(optKey, cached)) {
        return static_cast<KnownKernelClass>(cached);
    }

    KnownKernelClass klass = KnownKernelClass::Unknown;
    static constexpr std::array<unsigned char, 16> kHashBvhDecompressHeader = {
        0x8D, 0x09, 0x4A, 0x0C, 0x69, 0x88, 0xEB, 0x70, 0x94, 0x4D, 0x24, 0x09, 0x03, 0xA2, 0x01, 0x59};
    static constexpr std::array<unsigned char, 16> kHashResetCounterValues = {
        0x17, 0xC0, 0x2F, 0xF5, 0x78, 0x7F, 0x24, 0x0B, 0xA5, 0x73, 0x2D, 0xA5, 0x59, 0x61, 0x9E, 0x5E};
    static constexpr std::array<unsigned char, 16> kHashResetToIndexBuffer = {
        0x96, 0xB4, 0x67, 0x39, 0xD7, 0x74, 0xB1, 0x74, 0xA2, 0x68, 0xB1, 0xF5, 0x2D, 0x1C, 0xA4, 0x98};
    static constexpr std::array<unsigned char, 16> kHashCopyCounters = {
        0xB2, 0x34, 0xDF, 0x8A, 0x04, 0x94, 0x52, 0x4A, 0xDF, 0x3D, 0x1B, 0xD0, 0x5E, 0x9D, 0x88, 0x77};
    static constexpr std::array<unsigned char, 16> kHashCopyForBvhUpdate = {
        0x12, 0x8F, 0x28, 0x02, 0xE5, 0xEF, 0x65, 0x89, 0x46, 0x50, 0x6E, 0x74, 0xF1, 0x21, 0xD2, 0xAA};
    static constexpr std::array<unsigned char, 16> kHashCopyAndCompactBvh = {
        0xE5, 0x08, 0x6C, 0xC4, 0x3E, 0x9E, 0x0C, 0x82, 0x6A, 0xCA, 0xE2, 0xDD, 0xF4, 0x8C, 0x53, 0x16};
    static constexpr std::array<unsigned char, 16> kHashRadixReset = {
        0xCC, 0xAD, 0x53, 0x70, 0x5E, 0x37, 0x2C, 0x25, 0x65, 0x68, 0x15, 0x4E, 0x6F, 0xF1, 0xF2, 0xD9};
    static constexpr std::array<unsigned char, 16> kHashRadixCount = {
        0xC3, 0x35, 0xC0, 0x6B, 0xA2, 0x88, 0xF4, 0x7D, 0xE7, 0x8E, 0x97, 0xB9, 0x1F, 0x42, 0xFB, 0x50};
    static constexpr std::array<unsigned char, 16> kHashRadixAlloc = {
        0x39, 0x58, 0x7B, 0xF6, 0xEC, 0x10, 0x9D, 0x3A, 0xCF, 0xDF, 0x21, 0xF7, 0xC5, 0xAB, 0xC9, 0x85};
    static constexpr std::array<unsigned char, 16> kHashResetKdop = {
        0x22, 0x2E, 0x9B, 0xAF, 0xAA, 0xA4, 0xCD, 0x58, 0x99, 0x98, 0xA7, 0xCA, 0x36, 0xA0, 0x25, 0xBD};
    static constexpr std::array<unsigned char, 16> kHashBuildApexPointMap = {
        0x09, 0x5C, 0x79, 0xBD, 0x1B, 0x46, 0x43, 0xC8, 0x4B, 0xE9, 0xD7, 0x09, 0x46, 0xEC, 0x6D, 0xE3};
    static constexpr std::array<unsigned char, 16> kHashPtConstructBvh4 = {
        0xA7, 0xC7, 0xC9, 0xF8, 0xFD, 0xD4, 0x7D, 0x2B, 0x05, 0x21, 0x08, 0xF0, 0x8F, 0x19, 0xA9, 0xD0};
    static constexpr std::array<unsigned char, 16> kHashConstructBvh4 = {
        0x91, 0xCC, 0xA6, 0x4E, 0x97, 0x2B, 0xA7, 0xB9, 0xEB, 0x12, 0x6E, 0x12, 0xF3, 0x80, 0x66, 0xDC};

    if (MatchesComputeShaderHash16(pso, kHashBvhDecompressHeader)) {
        klass = KnownKernelClass::BvhDecompressHeader;
    } else if (MatchesComputeShaderHash16(pso, kHashResetCounterValues) ||
               MatchesComputeShaderHash16(pso, kHashResetToIndexBuffer)) {
        klass = KnownKernelClass::ResetCounterOrIndex;
    } else if (MatchesComputeShaderHash16(pso, kHashCopyCounters)) {
        klass = KnownKernelClass::CopyCounters;
    } else if (MatchesComputeShaderHash16(pso, kHashCopyForBvhUpdate) ||
               MatchesComputeShaderHash16(pso, kHashCopyAndCompactBvh)) {
        klass = KnownKernelClass::CopyBvh;
    } else if (MatchesComputeShaderHash16(pso, kHashRadixReset)) {
        klass = KnownKernelClass::RadixReset;
    } else if (MatchesComputeShaderHash16(pso, kHashRadixCount)) {
        klass = KnownKernelClass::RadixCount;
    } else if (MatchesComputeShaderHash16(pso, kHashRadixAlloc)) {
        klass = KnownKernelClass::RadixAlloc;
    } else if (MatchesComputeShaderHash16(pso, kHashResetKdop)) {
        klass = KnownKernelClass::ResetKdop;
    } else if (MatchesComputeShaderHash16(pso, kHashBuildApexPointMap)) {
        klass = KnownKernelClass::BuildApexPointMap;
    } else if (MatchesComputeShaderHash16(pso, kHashPtConstructBvh4)) {
        klass = KnownKernelClass::PtConstructBvh4;
    } else if (MatchesComputeShaderHash16(pso, kHashConstructBvh4)) {
        klass = KnownKernelClass::ConstructBvh4;
    }

    BindingDecisionCache::Global().Put(optKey, static_cast<uint32_t>(klass), 1u);
    return klass;
}

// Computes the exact minimum byte span required by ValidateKnownKernelRootBufferBounds()
// for a failed root parameter so ComputeRootUmaFastPool can safely coalesce/expand
// fragmented UMA scratch backing without fabricating oversized buffers.
UINT64 EstimateKnownKernelMinRootBytes(
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry* pso,
    UINT failedParamIndex,
    UINT gx,
    const ComputeRootProbeSlot& probeSlot) noexcept
{
    if (!pso || gx == 0u) {
        return 0ull;
    }
    auto getC32 = [&](UINT paramIdx, UINT dwordIdx, UINT32& outVal) noexcept -> bool {
        if (paramIdx >= probeSlot.params.size()) {
            return false;
        }
        const auto& p = probeSlot.params[paramIdx];
        if (p.kind != ComputeRootProbeSlot::Kind::C32 || dwordIdx >= p.c32Values.size()) {
            return false;
        }
        outVal = p.c32Values[dwordIdx];
        return true;
    };

    const KnownKernelClass klass = ClassifyKnownKernelCached(*pso);
    switch (klass) {
    case KnownKernelClass::BvhDecompressHeader: {
        // 2. BvhDecompressHeader: [0]C32(b0x1) [1]UAV(u0) [2]UAV(u1)
        if (failedParamIndex == 1u || failedParamIndex == 2u) {
            UINT32 d0 = 0u;
            UINT64 minBytes = 64ull;
            if (getC32(0u, 0u, d0)) {
                const UINT64 copyBytes = static_cast<UINT64>(d0) * 16ull;
                if (copyBytes > minBytes) {
                    minBytes = copyBytes;
                }
            }
            return minBytes;
        }
        return 0ull;
    }
    case KnownKernelClass::ResetCounterOrIndex: {
        // 3. 46_ResetCounterValues & 43_ResetToIndexBuffer: [1]UAV(u0) [2]C32(b0x16)
        if (failedParamIndex == 1u) {
            UINT32 d1 = 0u;
            const UINT64 active = getC32(2u, 1u, d1)
                ? (std::min)(static_cast<UINT64>(gx) * 32ull, static_cast<UINT64>(d1))
                : (static_cast<UINT64>(gx) * 32ull);
            return active * 16ull;
        }
        return 0ull;
    }
    case KnownKernelClass::CopyCounters: {
        // 4. 42_CopyCounters: [0]SRV(t0) [1]UAV(u0) [2]C32(b0x16)
        if (failedParamIndex == 0u || failedParamIndex == 1u) {
            UINT32 d1 = 0u;
            const UINT64 active = getC32(2u, 1u, d1)
                ? (std::min)(static_cast<UINT64>(gx) * 32ull, static_cast<UINT64>(d1))
                : (static_cast<UINT64>(gx) * 32ull);
            return active * 16ull;
        }
        return 0ull;
    }
    case KnownKernelClass::CopyBvh: {
        // 5. 44_CopyForBVHUpdate & 01_CopyAndCompactBVH
        return (failedParamIndex == 0u || failedParamIndex == 1u) ? 64ull : 0ull;
    }
    case KnownKernelClass::RadixReset: {
        // 6. 28_RadixReset: [0]UAV(u0) [6]C32(b0x3)
        if (failedParamIndex == 0u) {
            UINT32 d0 = 0u;
            const UINT64 active = getC32(6u, 0u, d0)
                ? (std::min)(static_cast<UINT64>(gx) * 32ull, static_cast<UINT64>(d0))
                : (static_cast<UINT64>(gx) * 32ull);
            return active * 16ull;
        }
        return 0ull;
    }
    case KnownKernelClass::RadixCount: {
        // 7. 29_RadixCount: [0]UAV(InSubKeys) [1]UAV(OutPrefix) [6]C32(b0x3)
        if (failedParamIndex == 0u) {
            return static_cast<UINT64>(gx) * 2048ull * 4ull;
        }
        if (failedParamIndex == 1u) {
            UINT32 d0 = 0u;
            if (getC32(6u, 0u, d0)) {
                const UINT64 outElems = static_cast<UINT64>(d0) * 255ull + static_cast<UINT64>(gx);
                return outElems * 4ull;
            }
            return 256ull * 1024ull;
        }
        return 0ull;
    }
    case KnownKernelClass::RadixAlloc: {
        // 8. 30_RadixAlloc: [0..5]UAV [6]C32(b0x3)
        if (failedParamIndex == 0u || failedParamIndex == 1u ||
            failedParamIndex == 4u || failedParamIndex == 5u) {
            return static_cast<UINT64>(gx) * 2048ull * 4ull;
        }
        UINT32 d0 = 0u;
        UINT32 d2 = 0u;
        if (getC32(6u, 0u, d0)) {
            const UINT64 l1Elems = static_cast<UINT64>(d0) * 255ull + static_cast<UINT64>(gx);
            if (failedParamIndex == 2u) {
                return l1Elems * 4ull;
            }
            if (failedParamIndex == 3u) {
                const UINT l2Shift = getC32(6u, 2u, d2) ? (d2 & 31u) : 0u;
                const UINT64 l2Elems = (l1Elems > 0ull ? ((l1Elems - 1ull) >> l2Shift) + 1ull : 1ull);
                return l2Elems * 4ull;
            }
        }
        return (failedParamIndex == 2u || failedParamIndex == 3u) ? (256ull * 1024ull) : 0ull;
    }
    case KnownKernelClass::ResetKdop: {
        // 9. 08_ResetKDOP: [0]UAV [2]C32(b0x6)
        if (failedParamIndex == 0u) {
            UINT32 d3 = 0u;
            const UINT64 active = getC32(2u, 3u, d3)
                ? (std::min)(static_cast<UINT64>(gx) * 32ull, static_cast<UINT64>(d3))
                : (static_cast<UINT64>(gx) * 32ull);
            return active * 8ull;
        }
        return 0ull;
    }
    case KnownKernelClass::BuildApexPointMap: {
        // 10. 07_BuildApexPointMap: [0]UAV(kdop) [1]UAV(apexPointMap) [2]C32(b0x6)
        UINT32 d2 = 0u;
        UINT32 d3 = 0u;
        if (getC32(2u, 2u, d2) && getC32(2u, 3u, d3) && d2 > 0u && d2 <= 1024u) {
            const UINT64 t = static_cast<UINT64>(d2);
            if (failedParamIndex == 0u) {
                return 3ull * (t + 1ull) * (t + 1ull) * 8ull;
            }
            if (failedParamIndex == 1u) {
                const UINT64 active = (std::min)(static_cast<UINT64>(gx) * 32ull, static_cast<UINT64>(d3));
                const UINT64 apexElems = (active > 0ull) ? (t * t * 6ull + active * 2ull) : 0ull;
                return apexElems * 12ull;
            }
        }
        return 0ull;
    }
    case KnownKernelClass::PtConstructBvh4:
    case KnownKernelClass::ConstructBvh4: {
        // 11. 15_PT_ConstructBVH4 & 17_ConstructBVH4
        static constexpr UINT64 kConstructMins[8] = {128ull, 4ull, 4ull, 8ull, 16ull, 48ull, 8ull, 4ull};
        if (failedParamIndex < 8u) {
            return (failedParamIndex == 0u && klass == KnownKernelClass::ConstructBvh4)
                ? 64ull
                : kConstructMins[failedParamIndex];
        }
        return 0ull;
    }
    case KnownKernelClass::Unknown:
    default:
        return 0ull;
    }
}

void FormatSha256Hex64(const uint8_t digest[32], char (&outHex)[65]) noexcept
{
    static constexpr char kHex[] = "0123456789abcdef";
    for (size_t i = 0u; i < 32u; ++i) {
        outHex[i * 2u] = kHex[(digest[i] >> 4u) & 0xFu];
        outHex[i * 2u + 1u] = kHex[digest[i] & 0xFu];
    }
    outHex[64] = '\0';
}

void TraceSampledPedSkinningComputeProbe(
    UINT slot,
    const ScarlettCommandList* self,
    const pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport& report,
    UINT gx,
    UINT gy,
    UINT gz,
    void* caller) noexcept
{
    if (!self || !pc_compat::TraceEnabled()) {
        return;
    }
    const UINT_PTR rva = ResolveCallerRvaCached(caller);
    const bool isTargetRva = (rva >= 0x4E30000ull && rva <= 0x4E4FFFFull);
    // General strand-mesh hair (smh_*) compute dispatch caller RVA windows covering
    // 0xCCDE00 and 0x570B040 / 0x570B0D0 / 0x570B5F0 / 0x570B840.
    const bool isSmhHairRva =
        (rva >= 0xCCDE00ull && rva < 0xCCE800ull) ||
        (rva >= 0x570B040ull && rva < 0x570C400ull);
    const bool is1DShape = (gy == 1u && gz == 1u && gx >= 2u && gx <= 512u);
    if (!is1DShape && !isTargetRva && !isSmhHairRva) {
        return;
    }

    static constexpr size_t kMaxGeneralProbes = 8u;
    static constexpr size_t kMaxTargetProbes = 4u;
    static constexpr size_t kMaxSmhHairProbes = 4u;
    static std::atomic<size_t> s_generalCountAtomic{0u};
    static std::atomic<size_t> s_targetCountAtomic{0u};
    static std::atomic<size_t> s_smhHairCountAtomic{0u};
    const bool generalHasRoom = is1DShape && (s_generalCountAtomic.load(std::memory_order_relaxed) < kMaxGeneralProbes);
    const bool targetHasRoom = isTargetRva && (s_targetCountAtomic.load(std::memory_order_relaxed) < kMaxTargetProbes);
    const bool smhHairHasRoom = isSmhHairRva && (s_smhHairCountAtomic.load(std::memory_order_relaxed) < kMaxSmhHairProbes);
    if (!generalHasRoom && !targetHasRoom && !smhHairHasRoom) {
        return;
    }

    const auto& probeSlot = AcquireComputeProbeSlot(self);
    const void* psoPtr = self->computeRecording.ActiveTitlePso();
    if (!psoPtr) {
        psoPtr = probeSlot.lastUnregisteredPso;
    }
    const uintptr_t psoKey = psoPtr ? reinterpret_cast<uintptr_t>(psoPtr) : (static_cast<uintptr_t>(rva) | 1u);

    static std::mutex s_probeMutex;
    static std::array<uintptr_t, kMaxGeneralProbes> s_generalSeen{};
    static size_t s_generalCount = 0u;
    static std::array<std::pair<uintptr_t, UINT_PTR>, kMaxTargetProbes> s_targetSeen{};
    static size_t s_targetCount = 0u;
    static std::array<std::pair<uintptr_t, UINT_PTR>, kMaxSmhHairProbes> s_smhHairSeen{};
    static size_t s_smhHairCount = 0u;

    const char* bucketTag = nullptr;
    UINT sampleIdx = 0u;
    UINT sampleMax = 0u;
    {
        std::lock_guard<std::mutex> lock(s_probeMutex);
        if (isTargetRva && s_targetCount < kMaxTargetProbes) {
            const std::pair<uintptr_t, UINT_PTR> key{psoKey, rva};
            bool seen = false;
            for (size_t i = 0u; i < s_targetCount; ++i) {
                if (s_targetSeen[i] == key) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                s_targetSeen[s_targetCount++] = key;
                s_targetCountAtomic.store(s_targetCount, std::memory_order_relaxed);
                bucketTag = "ped_skinning";
                sampleIdx = static_cast<UINT>(s_targetCount);
                sampleMax = static_cast<UINT>(kMaxTargetProbes);
            }
        }
        if (!bucketTag && isSmhHairRva && s_smhHairCount < kMaxSmhHairProbes) {
            const std::pair<uintptr_t, UINT_PTR> key{psoKey, rva};
            bool seen = false;
            for (size_t i = 0u; i < s_smhHairCount; ++i) {
                if (s_smhHairSeen[i] == key) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                s_smhHairSeen[s_smhHairCount++] = key;
                s_smhHairCountAtomic.store(s_smhHairCount, std::memory_order_relaxed);
                bucketTag = "smh_hair";
                sampleIdx = static_cast<UINT>(s_smhHairCount);
                sampleMax = static_cast<UINT>(kMaxSmhHairProbes);
            }
        }
        if (!bucketTag && is1DShape && s_generalCount < kMaxGeneralProbes) {
            bool seen = false;
            for (size_t i = 0u; i < s_generalCount; ++i) {
                if (s_generalSeen[i] == psoKey) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                s_generalSeen[s_generalCount++] = psoKey;
                s_generalCountAtomic.store(s_generalCount, std::memory_order_relaxed);
                bucketTag = "1d_cs";
                sampleIdx = static_cast<UINT>(s_generalCount);
                sampleMax = static_cast<UINT>(kMaxGeneralProbes);
            }
        }
    }
    if (!bucketTag) {
        return;
    }

    const auto& psoEntry = self->computeRecording.ActivePso();
    const auto& rootEntry = self->computeRecording.ActiveRoot();
    const void* titleRoot = self->computeRecording.ActiveTitleRoot();
    const UINT rsParamCount = rootEntry ? static_cast<UINT>(rootEntry->params.size()) : 0u;

    char csHashHex[33]{};
    FormatComputeShaderHash32(psoEntry.get(), csHashHex);

    char rsShaHex[65]{};
    std::memcpy(rsShaHex, "none", 5u);

    pc_compat::Trace(
        "[pc_compat][compute-probe] %s %u/%u slot=0x%X pso=%p rva=0x%llX groups=(%u,%u,%u) "
        "reason=%s csHash=%s root=%p rs_params=%u rs_sha256=%s",
        bucketTag, sampleIdx, sampleMax, slot, psoPtr,
        static_cast<unsigned long long>(rva), gx, gy, gz,
        report.reason ? report.reason : "unknown",
        csHashHex, titleRoot, rsParamCount, rsShaHex);

    char bindBuf[480]{};
    size_t pos = 0u;
    for (size_t i = 0u; i < probeSlot.params.size() && pos + 32u < sizeof(bindBuf); ++i) {
        const auto& p = probeSlot.params[i];
        int n = 0;
        switch (p.kind) {
        case ComputeRootProbeSlot::Kind::Table:
            n = std::snprintf(bindBuf + pos, sizeof(bindBuf) - pos, "%sp%zu:TBL=0x%llX",
                              pos ? " " : "", i, static_cast<unsigned long long>(p.value));
            break;
        case ComputeRootProbeSlot::Kind::Cbv:
            n = std::snprintf(bindBuf + pos, sizeof(bindBuf) - pos, "%sp%zu:CBV=0x%llX",
                              pos ? " " : "", i, static_cast<unsigned long long>(p.value));
            break;
        case ComputeRootProbeSlot::Kind::Srv:
            n = std::snprintf(bindBuf + pos, sizeof(bindBuf) - pos, "%sp%zu:SRV=0x%llX",
                              pos ? " " : "", i, static_cast<unsigned long long>(p.value));
            break;
        case ComputeRootProbeSlot::Kind::Uav:
            n = std::snprintf(bindBuf + pos, sizeof(bindBuf) - pos, "%sp%zu:UAV=0x%llX",
                              pos ? " " : "", i, static_cast<unsigned long long>(p.value));
            break;
        case ComputeRootProbeSlot::Kind::C32:
            n = std::snprintf(bindBuf + pos, sizeof(bindBuf) - pos, "%sp%zu:C32(n=%u,0x%08X,0x%08X)",
                              pos ? " " : "", i, p.c32Count,
                              static_cast<UINT32>(p.value & 0xFFFFFFFFull),
                              static_cast<UINT32>(p.value >> 32u));
            break;
        case ComputeRootProbeSlot::Kind::None:
        default:
            break;
        }
        if (n > 0) {
            const size_t wrote = static_cast<size_t>(n);
            pos += (wrote < sizeof(bindBuf) - pos) ? wrote : (sizeof(bindBuf) - pos - 1u);
        }
    }
    pc_compat::Trace(
        "[pc_compat][compute-probe] bindings pso=%p rva=0x%llX [%s]",
        psoPtr, static_cast<unsigned long long>(rva), pos > 0u ? bindBuf : "none");

    if (rootEntry && !rootEntry->params.empty()) {
        char layoutBuf[480]{};
        size_t lpos = 0u;
        for (size_t i = 0u; i < rootEntry->params.size() && lpos + 32u < sizeof(layoutBuf); ++i) {
            const auto& rp = rootEntry->params[i];
            int n = 0;
            switch (rp.type) {
            case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
                n = std::snprintf(layoutBuf + lpos, sizeof(layoutBuf) - lpos, "%sp%zu:TBL(r=%u)",
                                  lpos ? " " : "", i, rp.numRanges);
                break;
            case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
                n = std::snprintf(layoutBuf + lpos, sizeof(layoutBuf) - lpos, "%sp%zu:C32(b%u,s%u,n=%u)",
                                  lpos ? " " : "", i, rp.shaderRegister, rp.registerSpace, rp.num32BitValues);
                break;
            case D3D12_ROOT_PARAMETER_TYPE_CBV:
                n = std::snprintf(layoutBuf + lpos, sizeof(layoutBuf) - lpos, "%sp%zu:CBV(b%u,s%u)",
                                  lpos ? " " : "", i, rp.shaderRegister, rp.registerSpace);
                break;
            case D3D12_ROOT_PARAMETER_TYPE_SRV:
                n = std::snprintf(layoutBuf + lpos, sizeof(layoutBuf) - lpos, "%sp%zu:SRV(t%u,s%u)",
                                  lpos ? " " : "", i, rp.shaderRegister, rp.registerSpace);
                break;
            case D3D12_ROOT_PARAMETER_TYPE_UAV:
                n = std::snprintf(layoutBuf + lpos, sizeof(layoutBuf) - lpos, "%sp%zu:UAV(u%u,s%u)",
                                  lpos ? " " : "", i, rp.shaderRegister, rp.registerSpace);
                break;
            default:
                n = std::snprintf(layoutBuf + lpos, sizeof(layoutBuf) - lpos, "%sp%zu:TYPE(%u)",
                                  lpos ? " " : "", i, static_cast<UINT>(rp.type));
                break;
            }
            if (n > 0) {
                const size_t wrote = static_cast<size_t>(n);
                lpos += (wrote < sizeof(layoutBuf) - lpos) ? wrote : (sizeof(layoutBuf) - lpos - 1u);
            }
        }
        pc_compat::Trace(
            "[pc_compat][compute-probe] rs_layout pso=%p root=%p [%s]",
            psoPtr, titleRoot, lpos > 0u ? layoutBuf : "none");
    }
}

struct TranslatedComputeFastExec {
    bool isIndirect = false;
    UINT groupsX = 0u;
    UINT groupsY = 0u;
    UINT groupsZ = 0u;
    UINT dispatchFlags = 0u;
    ID3D12CommandSignature* cmdSig = nullptr;
    UINT maxCount = 0u;
    ID3D12Resource* argBuffer = nullptr;
    UINT64 argOffset = 0ull;
    ID3D12Resource* countBuffer = nullptr;
    UINT64 countOffset = 0ull;
};

namespace {

struct ComputeBindingShadow {
    static constexpr UINT kMaxSlots = pc_compat::scarlett_compute::ComputeCommandRecording::kMaxRootTables;
    struct StagedTable {
        bool bound = false;
        UINT64 titleHandle = 0ull;
    };
    struct StagedRootDesc {
        bool bound = false;
        D3D12_ROOT_PARAMETER_TYPE type = D3D12_ROOT_PARAMETER_TYPE_CBV;
        UINT64 titleVa = 0ull;
    };

    const ScarlettCommandList* list = nullptr;
    const ID3D12GraphicsCommandList* desktopList = nullptr;
    UINT64 recordingGeneration = 0ull;
    uint64_t lruSeq = 0ull;
    const void* activeTitleRoot = nullptr;
    std::array<StagedTable, kMaxSlots> stagedTables{};
    pc_compat::scarlett_compute::StagedRootConstants stagedConstants{};
    std::array<StagedRootDesc, kMaxSlots> stagedRootDescs{};

    // Cached active heap classification for this command list.
    ID3D12DescriptorHeap* cachedHeap0 = nullptr;
    ID3D12DescriptorHeap* cachedHeap1 = nullptr;
    UINT cachedHeapCount = 0u;
    ID3D12DescriptorHeap* cachedViewHeap = nullptr;
    UINT cachedViewHeapNumDescriptors = 0u;
    ID3D12DescriptorHeap* cachedSamplerHeap = nullptr;
    std::shared_ptr<const pc_compat::translated_gfx::SamplerHeapHandle> fallbackSamplerHold;
    ID3D12Device* fallbackSamplerDevice = nullptr;
    const pc_compat::ScarlettDescriptorBridge* cachedStrideBridge = nullptr;
    ID3D12Resource* cachedLiveStride = nullptr;

    // Per-list deduplication ring for ID3D12Resource* pushed to self->transferResources.
    std::array<const ID3D12Resource*, 32u> retainedResRing{};
    UINT retainedResCount = 0u;
    UINT retainedResCursor = 0u;

    // Deduplicated non-resource COM objects (PSO, RootSig, CmdSig) kept alive through submission.
    std::vector<ComPtr<IUnknown>> retainedNonResources;

    // Per-command-list desktop compute bind filter (invalidated on graphics/external/indirect/heap changes).
    UINT64 bindFilterEpoch = UINT64_MAX;
    ID3D12RootSignature* lastDesktopRoot = nullptr;
    ID3D12PipelineState* lastDesktopPso = nullptr;
    UINT lastUdParam = UINT_MAX;
    UINT lastUdCount = 0u;
    std::array<uint32_t, pc_compat::translated_shader_cache::kMaxUserDataDwords> lastUdDwords{};
    uint64_t lastRootVaValidMask = 0ull;
    std::array<D3D12_GPU_VIRTUAL_ADDRESS, 64u> lastRootVas{};

    void InvalidateDesktopBindFilter() noexcept
    {
        bindFilterEpoch = UINT64_MAX;
        lastDesktopRoot = nullptr;
        lastDesktopPso = nullptr;
        lastUdParam = UINT_MAX;
        lastUdCount = 0u;
        lastRootVaValidMask = 0ull;
    }

    void ResetForGeneration(const ScarlettCommandList* l, const ID3D12GraphicsCommandList* dl, UINT64 gen) noexcept
    {
        list = l;
        desktopList = dl;
        recordingGeneration = gen;
        activeTitleRoot = nullptr;
        stagedTables = {};
        stagedConstants.Reset();
        stagedRootDescs = {};
        cachedHeap0 = nullptr;
        cachedHeap1 = nullptr;
        cachedHeapCount = 0u;
        cachedViewHeap = nullptr;
        cachedViewHeapNumDescriptors = 0u;
        cachedSamplerHeap = nullptr;
        fallbackSamplerHold.reset();
        fallbackSamplerDevice = nullptr;
        cachedStrideBridge = nullptr;
        cachedLiveStride = nullptr;
        retainedResCount = 0u;
        retainedResCursor = 0u;
        retainedNonResources.clear();
        InvalidateDesktopBindFilter();
    }

    void ResetRootArgs(const void* titleRoot) noexcept
    {
        activeTitleRoot = titleRoot;
        stagedTables = {};
        stagedConstants.Reset();
        stagedRootDescs = {};
    }

    bool RetainResourceDedup(ScarlettCommandList* self, ID3D12Resource* res) noexcept
    {
        if (!self || !res) {
            return true;
        }
        for (UINT i = 0u; i < retainedResCount; ++i) {
            if (retainedResRing[i] == res) {
                return true;
            }
        }
        try {
            self->transferResources.emplace_back(res);
        } catch (...) {
            return false;
        }
        retainedResRing[retainedResCursor] = res;
        retainedResCursor = (retainedResCursor + 1u) & 31u;
        if (retainedResCount < 32u) {
            ++retainedResCount;
        }
        return true;
    }

    bool RetainNonResourceDedup(IUnknown* obj) noexcept
    {
        if (!obj) {
            return true;
        }
        for (const auto& existing : retainedNonResources) {
            if (existing.Get() == obj) {
                return true;
            }
        }
        try {
            retainedNonResources.emplace_back(obj);
            return true;
        } catch (...) {
            return false;
        }
    }
};

class ComputeBindingShadowRegistry final {
public:
    static constexpr size_t kShardCount = 16u;
    static constexpr size_t kMaxEntriesPerShard = 64u;
    static_assert((kShardCount & (kShardCount - 1u)) == 0u);

    static ComputeBindingShadowRegistry& Instance() noexcept
    {
        static auto* s_reg = new ComputeBindingShadowRegistry();
        return *s_reg;
    }

    std::shared_ptr<ComputeBindingShadow> Acquire(const ScarlettCommandList* list, bool createIfMissing) noexcept
    {
        if (!list) {
            return nullptr;
        }
        struct TlEntry {
            const ScarlettCommandList* list = nullptr;
            std::weak_ptr<ComputeBindingShadow> shadow;
        };
        static thread_local std::array<TlEntry, 16u> s_tl{};
        static thread_local size_t s_tlNext = 0u;
        for (auto& e : s_tl) {
            if (e.list == list) {
                if (auto sp = e.shadow.lock()) {
                    if (sp->recordingGeneration != list->recordingGeneration ||
                        sp->desktopList != list->desktop.Get()) {
                        if (!createIfMissing) {
                            return nullptr;
                        }
                        sp->ResetForGeneration(list, list->desktop.Get(), list->recordingGeneration);
                    }
                    return sp;
                }
                e.list = nullptr;
                break;
            }
        }

        auto& shard = shards_[ShardIndex(list)];
        {
            AcquireSRWLockShared(&shard.lock);
            for (const auto& sp : shard.entries) {
                if (sp && sp->list == list) {
                    auto found = sp;
                    ReleaseSRWLockShared(&shard.lock);
                    if (found->recordingGeneration != list->recordingGeneration ||
                        found->desktopList != list->desktop.Get()) {
                        if (!createIfMissing) {
                            return nullptr;
                        }
                        found->ResetForGeneration(list, list->desktop.Get(), list->recordingGeneration);
                    }
                    s_tl[s_tlNext & 15u] = TlEntry{list, found};
                    ++s_tlNext;
                    return found;
                }
            }
            ReleaseSRWLockShared(&shard.lock);
        }
        if (!createIfMissing) {
            return nullptr;
        }

        std::shared_ptr<ComputeBindingShadow> evicted;
        std::shared_ptr<ComputeBindingShadow> result;
        {
            AcquireSRWLockExclusive(&shard.lock);
            const uint64_t seq = ++shard.seq;
            for (auto& sp : shard.entries) {
                if (sp && sp->list == list) {
                    sp->lruSeq = seq;
                    result = sp;
                    break;
                }
            }
            if (!result) {
                try {
                    auto created = std::make_shared<ComputeBindingShadow>();
                    created->ResetForGeneration(list, list->desktop.Get(), list->recordingGeneration);
                    created->lruSeq = seq;
                    if (shard.entries.size() >= kMaxEntriesPerShard) {
                        size_t victimIdx = 0u;
                        for (size_t i = 1u; i < shard.entries.size(); ++i) {
                            if (!shard.entries[i] ||
                                (shard.entries[victimIdx] && shard.entries[i]->lruSeq < shard.entries[victimIdx]->lruSeq)) {
                                victimIdx = i;
                            }
                        }
                        evicted = std::move(shard.entries[victimIdx]);
                        shard.entries[victimIdx] = created;
                    } else {
                        shard.entries.push_back(created);
                    }
                    result = std::move(created);
                } catch (...) {
                }
            }
            ReleaseSRWLockExclusive(&shard.lock);
        }
        if (result) {
            if (result->recordingGeneration != list->recordingGeneration ||
                result->desktopList != list->desktop.Get()) {
                result->ResetForGeneration(list, list->desktop.Get(), list->recordingGeneration);
            }
            s_tl[s_tlNext & 15u] = TlEntry{list, result};
            ++s_tlNext;
        }
        return result;
    }

private:
    static size_t ShardIndex(const ScarlettCommandList* list) noexcept
    {
        uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(list)) >> 4u;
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
        std::vector<std::shared_ptr<ComputeBindingShadow>> entries;
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    std::array<Shard, kShardCount> shards_{};
};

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

bool ResolveTableSlotUavResource(
    const ScarlettCommandList* self,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT slotIdx,
    ComPtr<ID3D12Resource>& outResource,
    bool& outIsNull) noexcept
{
    outResource.Reset();
    outIsNull = false;
    if (!self || titleHandle < 0x10000ull) {
        return false;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    Bridge::CpuMirrorToken tok{};
    if (!CopyComputeTableTokensFast(
            &tok,
            reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle)) +
                static_cast<SIZE_T>(slotIdx) * sizeof(Bridge::CpuMirrorToken),
            sizeof(tok))) {
        return false;
    }
    return pc_compat::scarlett_compute::ResolveComputeUavTokenResource(descriptors, tok, outResource, outIsNull);
}

} // namespace

bool ResolveTableViewTitleVaFromHandle(
    const ScarlettCommandList* self,
    UINT64 titleHandle,
    UINT32 dwordOffset,
    UINT64& outTitleVa) noexcept
{
    outTitleVa = 0ull;
    if (!self || titleHandle < 0x10000ull || (dwordOffset & 7u) != 0u) {
        return false;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    const UINT64 descIdx = static_cast<UINT64>(dwordOffset / 8u);
    const Bridge* const descriptors = self->descriptors.get();

    Bridge::CpuMirrorToken tok{};
    if (CopyComputeTableTokensFast(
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
            if (kind == Bridge::kCpuMirrorKindCbv) {
                outTitleVa = tok.cbv.titleAddr;
                return true;
            }
            Bridge::CpuMirrorToken effectiveTok = tok;
            if (Bridge::IsPendingRawToken(tok) && descriptors) {
                Bridge::PendingRawMaterializeResult matRes{};
                if (descriptors->ResolvePendingRawTokenForExternal(tok, effectiveTok, &matRes) && matRes.ok) {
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
                            if (matRes.isUav && !matRes.useDefaultDesc &&
                                matRes.uavDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
                                const bool isRaw = (matRes.uavDesc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
                                const UINT64 elemBytes = BufferViewElementBytesFromFormat(
                                    matRes.uavDesc.Format, matRes.uavDesc.Buffer.StructureByteStride, isRaw);
                                byteOff = matRes.uavDesc.Buffer.FirstElement * elemBytes;
                            } else if (!matRes.isUav && !matRes.useDefaultDesc &&
                                       matRes.srvDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
                                const bool isRaw = (matRes.srvDesc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0;
                                const UINT64 elemBytes = BufferViewElementBytesFromFormat(
                                    matRes.srvDesc.Format, matRes.srvDesc.Buffer.StructureByteStride, isRaw);
                                byteOff = matRes.srvDesc.Buffer.FirstElement * elemBytes;
                            }
                            outTitleVa = meta.baseAddress + byteOff;
                            return true;
                        }
                    }
                }
            }
            if (descriptors && self->resourceRegistry) {
                const uint8_t effectiveKind = static_cast<uint8_t>(effectiveTok.kindAndGen & 0xFu);
                const bool isUav = effectiveKind == Bridge::kCpuMirrorKindUav ||
                                   effectiveKind == Bridge::kCpuMirrorKindLazyUav;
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
                        if (uavDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
                            const bool isRaw = (uavDesc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
                            const UINT64 elemBytes = BufferViewElementBytesFromFormat(
                                uavDesc.Format, uavDesc.Buffer.StructureByteStride, isRaw);
                            if (uavDesc.Buffer.FirstElement >= meta.backingBytes / elemBytes) {
                                return false;
                            }
                            byteOff = uavDesc.Buffer.FirstElement * elemBytes;
                        } else if (srvDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
                            const bool isRaw = (srvDesc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0;
                            const UINT64 elemBytes = BufferViewElementBytesFromFormat(
                                srvDesc.Format, srvDesc.Buffer.StructureByteStride, isRaw);
                            byteOff = srvDesc.Buffer.FirstElement * elemBytes;
                        }
                        outTitleVa = meta.baseAddress + byteOff;
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

void ShadowSetComputeRootSignature(const ScarlettCommandList* self, const void* titleRoot) noexcept
{
    if (!self) {
        return;
    }
    if (auto shadow = ComputeBindingShadowRegistry::Instance().Acquire(self, true)) {
        if (titleRoot != nullptr && shadow->activeTitleRoot == titleRoot) {
            return;
        }
        shadow->ResetRootArgs(titleRoot);
    }
}

void ShadowStageComputeTable(const ScarlettCommandList* self, UINT rootParamIndex, UINT64 baseDescriptor) noexcept
{
    if (!self || rootParamIndex >= ComputeBindingShadow::kMaxSlots) {
        return;
    }
    if (auto shadow = ComputeBindingShadowRegistry::Instance().Acquire(self, true)) {
        shadow->stagedTables[rootParamIndex] = {true, baseDescriptor};
    }
}

void ShadowStageComputeConstants(
    const ScarlettCommandList* self, UINT rootParamIndex, const UINT32* values, UINT count, UINT destOffset) noexcept
{
    if (!self || rootParamIndex >= ComputeBindingShadow::kMaxSlots) {
        return;
    }
    if (auto shadow = ComputeBindingShadowRegistry::Instance().Acquire(self, true)) {
        shadow->stagedConstants.Stage(rootParamIndex, std::span<const UINT32>(values, count), destOffset);
    }
}

void ShadowStageComputeRootDesc(
    const ScarlettCommandList* self, UINT rootParamIndex, D3D12_ROOT_PARAMETER_TYPE type, UINT64 titleVa) noexcept
{
    if (!self || rootParamIndex >= ComputeBindingShadow::kMaxSlots) {
        return;
    }
    if (auto shadow = ComputeBindingShadowRegistry::Instance().Acquire(self, true)) {
        shadow->stagedRootDescs[rootParamIndex] = {true, type, titleVa};
    }
}

void AppendFastComputeSubmissionObjects(const ScarlettCommandList* list, std::vector<IUnknown*>& out) noexcept
{
    if (!list) {
        return;
    }
    if (auto shadow = ComputeBindingShadowRegistry::Instance().Acquire(list, false)) {
        for (const auto& obj : shadow->retainedNonResources) {
            if (obj) {
                try {
                    out.push_back(obj.Get());
                } catch (...) {
                    break;
                }
            }
        }
    }
}

void RefreshComputeTableUmaBuffersSmart(
    const UmaBufferRefreshContext& ctx,
    const ScarlettCommandList* list,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount) noexcept
{
    if (!ctx.resourceRegistry || !descriptors || titleHandle < 0x10000ull || tableCount == 0u) {
        return;
    }
    UINT effectiveScan = tableCount;
    uint64_t digestLo = 0ull;
    uint64_t digestHi = 0ull;
    if (descriptors->CpuCopyMirrorEnabled() && tableCount <= 4096u) {
        const auto scan = ScanComputeCpuMirrorTableTokens(titleHandle, tableCount);
        if (scan.valid) {
            if (!scan.hasSrvOrLazySrvToken) {
                return;
            }
            effectiveScan = (scan.populatedEnd > 0u) ? scan.populatedEnd : tableCount;
            digestLo = scan.digestLo;
            digestHi = scan.digestHi;
        }
    }
    const bool canMemoize = list && (digestLo != 0ull || digestHi != 0ull);
    if (canMemoize && g_computeUmaRefreshMemo.AlreadyRefreshed(
                    list, list->recordingGeneration, list->cpuCopyMutationEpoch,
                    titleHandle, effectiveScan, digestLo, digestHi)) {
        return;
    }
    (void)RefreshTranslatedTableUmaBuffers(ctx, descriptors, titleHandle, effectiveScan);
    if (canMemoize) {
        g_computeUmaRefreshMemo.Record(
            list, list->recordingGeneration, list->cpuCopyMutationEpoch,
            titleHandle, effectiveScan, digestLo, digestHi);
    }
}

bool TryRecordTranslatedComputeFast(
    ScarlettCommandList* self,
    std::span<ID3D12DescriptorHeap* const> activeDesktopHeaps,
    const TranslatedComputeFastExec& execIn,
    bool mockEnabled,
    ComputeRootVaResolveContext& resolveCtx,
    const UmaBufferRefreshContext& tableRefreshCtx,
    pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport& outReport) noexcept
{
    using Rec = pc_compat::scarlett_compute::ComputeCommandRecording;
    using Outcome = Rec::DispatchOutcome;
    if (!self || !self->desktop) {
        return false;
    }
    const auto& activePso = self->computeRecording.ActivePso();
    const auto& activeRoot = self->computeRecording.ActiveRoot();
    if (!activePso || activePso->pendingTranslation || !activePso->pipeline ||
        !activePso->translatedPlan || !activePso->translatedRoot ||
        !activeRoot || !activeRoot->root ||
        !activePso->root || activePso->root.Get() != activeRoot->root.Get()) {
        return false;
    }
    auto shadow = ComputeBindingShadowRegistry::Instance().Acquire(self, false);
    if (!shadow || shadow->activeTitleRoot != self->computeRecording.ActiveTitleRoot()) {
        return false;
    }

    ID3D12GraphicsCommandList* const desktop = self->desktop.Get();
    const pc_compat::ScarlettDescriptorBridge* const descriptors = self->descriptors.get();
    const auto& plan = *activePso->translatedPlan;
    auto& counters = pc_compat::scarlett_compute::GetComputeDispatchCounters();
    auto& translatedCounters = pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters();

    auto traceEvent = [&plan, &translatedCounters](bool recorded, const char* reason) noexcept {
        auto& count = recorded ? translatedCounters.recorded : translatedCounters.skipped;
        const auto n = count.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
        if ((n <= 16ull || std::has_single_bit(n)) && pc_compat::TraceEnabled()) {
            const auto& hash = plan.sourceSha256;
            pc_compat::Trace(
                "[pc_compat][translated-compute] %s reason=%s sha256=%02X%02X%02X%02X%02X%02X%02X%02X",
                recorded ? "exec" : "skip", reason,
                unsigned(hash[0]), unsigned(hash[1]), unsigned(hash[2]), unsigned(hash[3]),
                unsigned(hash[4]), unsigned(hash[5]), unsigned(hash[6]), unsigned(hash[7]));
        }
    };
    auto rejectOrMock = [&](
        const char* reason,
        std::atomic<UINT64>* skipCounter = nullptr,
        UINT failedParamIndex = UINT_MAX,
        D3D12_ROOT_PARAMETER_TYPE failedParamType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
        UINT64 failedTitleVa = 0ull) noexcept -> bool {
        traceEvent(false, reason);
        const bool isUnbound = (skipCounter == &counters.skippedUnboundParam);
        const bool isRootVa = (skipCounter == &counters.skippedUnbackedRootVa);
        if (mockEnabled) {
            if (skipCounter) {
                skipCounter->fetch_add(1ull, std::memory_order_relaxed);
            }
            outReport = Rec::DispatchReport{
                Outcome::DiagnosticMock, S_OK, reason,
                failedParamIndex, failedParamType, failedTitleVa, isUnbound, isRootVa};
            return true;
        }
        counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
        outReport = Rec::DispatchReport{
            Outcome::StrictRejected, E_NOTIMPL, reason,
            failedParamIndex, failedParamType, failedTitleVa, isUnbound, isRootVa};
        return true;
    };

    UINT groupsX = execIn.groupsX;
    UINT groupsY = execIn.groupsY;
    UINT groupsZ = execIn.groupsZ;
    bool convertedThreadDims = false;
    if (execIn.isIndirect) {
        if (!execIn.cmdSig || !execIn.argBuffer || execIn.maxCount == 0u) {
            return rejectOrMock("translated-invalid-indirect-args", &counters.skippedUnbackedRootVa);
        }
    } else {
        if ((execIn.dispatchFlags & pc_compat::scarlett_compute::kScarlettDispatchFlagThreadDimensions) != 0u &&
            pc_compat::scarlett_compute::DispatchThreadDimensionsEnabled()) {
            const auto dims = pc_compat::scarlett_compute::ResolveTranslatedComputeThreadGroupDimensions(plan);
            if (dims[0] > 0u && dims[1] > 0u && dims[2] > 0u) {
                groupsX = pc_compat::scarlett_compute::DivideRoundUpU32(execIn.groupsX, dims[0]);
                groupsY = pc_compat::scarlett_compute::DivideRoundUpU32(execIn.groupsY, dims[1]);
                groupsZ = pc_compat::scarlett_compute::DivideRoundUpU32(execIn.groupsZ, dims[2]);
                convertedThreadDims = true;
                translatedCounters.threadDimensionsConverted.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                translatedCounters.threadDimensionsMissing.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        if (groupsX == 0u || groupsY == 0u || groupsZ == 0u) {
            return rejectOrMock("translated-zero-thread-groups", &counters.skippedUnbackedRootVa);
        }
        if (groupsX > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION &&
            groupsY == 1u && groupsZ == 1u) {
            static std::atomic<bool> s_loggedOversized1d{false};
            if (!s_loggedOversized1d.exchange(true, std::memory_order_relaxed) &&
                pc_compat::TraceEnabled()) {
                const auto& hash = plan.sourceSha256;
                pc_compat::Trace(
                    "[pc_compat][translated-compute] clamped oversized 1D dispatch groupsX=%u -> %u "
                    "sha256=%02X%02X%02X%02X%02X%02X%02X%02X",
                    groupsX, D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION,
                    unsigned(hash[0]), unsigned(hash[1]), unsigned(hash[2]), unsigned(hash[3]),
                    unsigned(hash[4]), unsigned(hash[5]), unsigned(hash[6]), unsigned(hash[7]));
            }
            groupsX = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
        }
        if (groupsX > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION ||
            groupsY > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION ||
            groupsZ > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION) {
            return rejectOrMock("translated-group-dimension-limit", &counters.skippedUnbackedRootVa);
        }
        const UINT64 totalGroups =
            static_cast<UINT64>(groupsX) * static_cast<UINT64>(groupsY) * static_cast<UINT64>(groupsZ);
        if (totalGroups > 0x01000000ull) {
            return rejectOrMock("translated-excessive-thread-groups", &counters.skippedUnbackedRootVa);
        }
    }

    // Cached active heap classification avoids 2x heap->GetDesc() COM vcalls per dispatch.
    const UINT heapCount = static_cast<UINT>(activeDesktopHeaps.size());
    ID3D12DescriptorHeap* const h0 = heapCount > 0u ? activeDesktopHeaps[0] : nullptr;
    ID3D12DescriptorHeap* const h1 = heapCount > 1u ? activeDesktopHeaps[1] : nullptr;
    if (shadow->cachedHeapCount != heapCount || shadow->cachedHeap0 != h0 || shadow->cachedHeap1 != h1) {
        shadow->InvalidateDesktopBindFilter();
        shadow->cachedHeapCount = heapCount;
        shadow->cachedHeap0 = h0;
        shadow->cachedHeap1 = h1;
        shadow->cachedViewHeap = nullptr;
        shadow->cachedViewHeapNumDescriptors = 0u;
        shadow->cachedSamplerHeap = nullptr;
        shadow->cachedStrideBridge = nullptr;
        shadow->cachedLiveStride = nullptr;
        for (auto* heap : activeDesktopHeaps) {
            if (!heap) {
                continue;
            }
            const auto desc = heap->GetDesc();
            if ((desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0) {
                if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                    shadow->cachedViewHeap = heap;
                    shadow->cachedViewHeapNumDescriptors = desc.NumDescriptors;
                } else if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
                    shadow->cachedSamplerHeap = heap;
                }
            }
        }
    }
    if (!shadow->cachedViewHeap) {
        translatedCounters.skipHeap.fetch_add(1ull, std::memory_order_relaxed);
        return rejectOrMock("translated-missing-bindless-heap", &counters.skippedUnresolvedTable);
    }
    if ((plan.viewHeapLimit != 0u && plan.viewHeapLimit >= shadow->cachedViewHeapNumDescriptors) ||
        (plan.rawViewsBase != 0u &&
         (plan.rawViewsBase <= (plan.viewHeapLimit != 0u ? plan.viewHeapLimit : (plan.rawViewsBase - 1u)) ||
          UINT64{plan.rawViewsBase} + UINT64{plan.viewHeapLimit != 0u ? plan.viewHeapLimit : (plan.rawViewsBase - 1u)} >=
              UINT64{shadow->cachedViewHeapNumDescriptors}))) {
        translatedCounters.skipHeap.fetch_add(1ull, std::memory_order_relaxed);
        return rejectOrMock("translated-incompatible-view-heap", &counters.skippedUnresolvedTable);
    }
    ID3D12DescriptorHeap* fallbackSamplerHeap = nullptr;
    if (!shadow->cachedSamplerHeap) {
        ComPtr<ID3D12Device> devHold;
        ID3D12Device* dev = self->cachedDesktopDevice.Get();
        if (!dev && SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(devHold.GetAddressOf())))) {
            dev = devHold.Get();
        }
        if (dev) {
            if (!shadow->fallbackSamplerHold || shadow->fallbackSamplerDevice != dev) {
                shadow->fallbackSamplerHold = pc_compat::translated_gfx::AcquireFallbackSamplerHeap(dev);
                shadow->fallbackSamplerDevice = dev;
            }
            if (shadow->fallbackSamplerHold && *shadow->fallbackSamplerHold) {
                fallbackSamplerHeap = shadow->fallbackSamplerHold->Get();
            }
        }
        if (!fallbackSamplerHeap) {
            translatedCounters.skipHeap.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-missing-bindless-heap", &counters.skippedUnresolvedTable);
        }
    }

    bool anyRootBindingStaged = false;
    for (const auto& t : shadow->stagedTables) {
        if (t.bound) {
            anyRootBindingStaged = true;
            break;
        }
    }
    if (!anyRootBindingStaged) {
        for (const auto& rd : shadow->stagedRootDescs) {
            if (rd.bound) {
                anyRootBindingStaged = true;
                break;
            }
        }
    }
    if (!anyRootBindingStaged) {
        for (UINT p = 0u; p < pc_compat::scarlett_compute::StagedRootConstants::kMaxParams; ++p) {
            const UINT32* ptr = nullptr;
            UINT cnt = 0u;
            if (shadow->stagedConstants.TryGetPadded(p, ptr, cnt)) {
                anyRootBindingStaged = true;
                break;
            }
        }
    }

    enum class UdFailSubcase : UINT8 {
        None = 0u,
        Const,
        TableUnbound,
        TableResolve,
        TableHeapBound,
        TableLimit,
    };
    UdFailSubcase udFailSubcase = UdFailSubcase::None;
    std::array<uint32_t, pc_compat::translated_shader_cache::kMaxUserDataDwords> udDwords{};
    uint32_t udCount = 0u;
    uint8_t failedUdSlot = 0u;
    const char* udFailReason = "translated-userdata-failed";
    HRESULT udTableResolveHr = S_OK;

    struct CachedDispatchTable {
        UINT64 titleHandle = 0ull;
        UINT tableCount = 0u;
        UINT heapIndex = 0u;
        bool isSampler = false;
        bool cbvVerified = false;
        uint64_t halfViewSig = 0ull;
    };
    std::array<CachedDispatchTable, 16u> dispatchTables{};
    UINT dispatchTableCount = 0u;
    std::array<const pc_compat::ScarlettDescriptorBridge::DynamicTableLease*, 16u> uavShadowLeases{};
    UINT uavShadowLeaseCount = 0u;
    auto addUavShadowLease = [&](const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* leasePtr) noexcept {
        if (!leasePtr || leasePtr->UavShadows().empty()) {
            return;
        }
        for (UINT k = 0u; k < uavShadowLeaseCount; ++k) {
            if (uavShadowLeases[k] == leasePtr) {
                return;
            }
        }
        if (uavShadowLeaseCount < uavShadowLeases.size()) {
            uavShadowLeases[uavShadowLeaseCount++] = leasePtr;
        }
    };
    struct DirectUavShadowTable {
        UINT64 titleHandle = 0ull;
        UINT count = 0u;
    };
    std::array<DirectUavShadowTable, 16u> directUavShadowTables{};
    UINT directUavShadowTableCount = 0u;
    auto addDirectUavShadowTable = [&](UINT64 titleHandle, UINT count) noexcept {
        if (titleHandle < 0x10000ull || count == 0u) {
            return;
        }
        for (UINT k = 0u; k < directUavShadowTableCount; ++k) {
            if (directUavShadowTables[k].titleHandle == titleHandle) {
                if (count > directUavShadowTables[k].count) {
                    directUavShadowTables[k].count = count;
                }
                return;
            }
        }
        if (directUavShadowTableCount < directUavShadowTables.size()) {
            directUavShadowTables[directUavShadowTableCount++] = DirectUavShadowTable{titleHandle, count};
        }
    };
    bool anyUnscannedViewTable = false;
    bool hasUnresolvedTableUav = false;
    bool uavResOverflow = false;
    std::array<ID3D12Resource*, 32u> uavBarrierResources{};
    UINT uavBarrierResCount = 0u;
    auto addUavBarrierResource = [&](ID3D12Resource* res) noexcept {
        if (!res) {
            return;
        }
        for (UINT k = 0u; k < uavBarrierResCount; ++k) {
            if (uavBarrierResources[k] == res) {
                return;
            }
        }
        if (uavBarrierResCount < uavBarrierResources.size()) {
            uavBarrierResources[uavBarrierResCount++] = res;
        } else {
            uavResOverflow = true;
        }
    };
    auto recordTableScanUavs = [&](UINT64 titleHandle, const ComputeTableScanResult& s,
                                   std::array<ID3D12Resource*, 8u>* outCachedRes = nullptr,
                                   UINT* outCachedCount = nullptr,
                                   bool* outCachedOverflow = nullptr,
                                   bool* outCachedValid = nullptr) noexcept {
        if (outCachedCount) {
            *outCachedCount = 0u;
        }
        if (outCachedOverflow) {
            *outCachedOverflow = false;
        }
        if (outCachedValid) {
            *outCachedValid = false;
        }
        if (!s.hasUavToken) {
            if (outCachedValid) {
                *outCachedValid = true;
            }
            return;
        }
        bool allResolved = !s.uavSlotsOverflow;
        if (s.uavSlotsOverflow) {
            hasUnresolvedTableUav = true;
            if (outCachedOverflow) {
                *outCachedOverflow = true;
            }
        }
        UINT cachedCount = 0u;
        for (UINT u = 0u; u < s.uavSlotCount; ++u) {
            ComPtr<ID3D12Resource> uavRes;
            bool isNull = false;
            if (!ResolveTableSlotUavResource(self, descriptors, titleHandle, s.uavSlots[u], uavRes, isNull)) {
                hasUnresolvedTableUav = true;
                allResolved = false;
                continue;
            }
            if (!isNull && uavRes) {
                if (!shadow->RetainResourceDedup(self, uavRes.Get())) {
                    hasUnresolvedTableUav = true;
                    allResolved = false;
                    continue;
                }
                addUavBarrierResource(uavRes.Get());
                if (outCachedRes && cachedCount < outCachedRes->size()) {
                    (*outCachedRes)[cachedCount++] = uavRes.Get();
                }
            }
        }
        if (outCachedCount) {
            *outCachedCount = cachedCount;
        }
        if (outCachedValid) {
            *outCachedValid = allResolved;
        }
    };

    if (self->dynamicTableLeasesGeneration != self->recordingGeneration) {
        self->dynamicTableLeases.clear();
        self->dynamicTableLeasesGeneration = self->recordingGeneration;
    }
    const size_t leasesBefore = self->dynamicTableLeases.size();
    const UINT64 curFrame = self->activePassShared
        ? (self->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
        : 0ull;

    const auto maybeRefreshTableUma = [&](UINT64 titleHandle, UINT tableCount,
                                          const ComputeTableScanResult* scan) noexcept {
        if (!tableRefreshCtx.resourceRegistry || !descriptors) {
            return;
        }
        UINT scanCount = tableCount;
        uint64_t dLo = 0ull;
        uint64_t dHi = 0ull;
        if (scan && scan->valid) {
            if (!scan->hasSrvOrLazySrvToken) {
                return;
            }
            scanCount = (scan->populatedEnd > 0u) ? scan->populatedEnd : tableCount;
            dLo = scan->digestLo;
            dHi = scan->digestHi;
        }
        const bool canMemoize = scan && scan->valid;
        if (canMemoize && g_computeUmaRefreshMemo.AlreadyRefreshed(
                self, self->recordingGeneration, self->cpuCopyMutationEpoch,
                titleHandle, scanCount, dLo, dHi)) {
            return;
        }
        (void)RefreshTranslatedTableUmaBuffers(tableRefreshCtx, descriptors, titleHandle, scanCount);
        if (canMemoize) {
            g_computeUmaRefreshMemo.Record(
                self, self->recordingGeneration, self->cpuCopyMutationEpoch,
                titleHandle, scanCount, dLo, dHi);
        }
    };

    struct FastSpecialUdHelper {
        const ScarlettCommandList* self = nullptr;
        const ComputeBindingShadow* shadow = nullptr;
        bool hasCachedViewAddr = false;
        uint8_t cachedTableSlot = 0u;
        uint32_t cachedDwordOffset = 0u;
        bool cachedViewOk = false;
        uint64_t cachedViewTitleVa = 0ull;

        static bool ResolveViewAddress(
            void* raw, uint8_t tableSlot, uint32_t dwordOffset, uint64_t& outTitleVa) noexcept
        {
            outTitleVa = 0ull;
            auto* h = static_cast<FastSpecialUdHelper*>(raw);
            if (!h || !h->self || !h->shadow || tableSlot >= h->shadow->stagedTables.size() ||
                !h->shadow->stagedTables[tableSlot].bound) {
                return false;
            }
            if (h->hasCachedViewAddr &&
                h->cachedTableSlot == tableSlot &&
                h->cachedDwordOffset == dwordOffset) {
                outTitleVa = h->cachedViewTitleVa;
                return h->cachedViewOk;
            }
            UINT64 resolvedVa = 0ull;
            const UINT64 titleHandle = h->shadow->stagedTables[tableSlot].titleHandle;
            const bool ok = ResolveTableViewTitleVaFromHandle(
                h->self, titleHandle, dwordOffset, resolvedVa);
            h->hasCachedViewAddr = true;
            h->cachedTableSlot = tableSlot;
            h->cachedDwordOffset = dwordOffset;
            h->cachedViewOk = ok;
            h->cachedViewTitleVa = ok ? resolvedVa : 0ull;
            if (!ok) {
                static std::atomic<UINT64> s_unresolvedViewAddrLogs{0ull};
                const UINT64 seq = s_unresolvedViewAddrLogs.fetch_add(1ull, std::memory_order_relaxed);
                if (seq < 8ull && pc_compat::TraceEnabled()) {
                    pc_compat::Trace(
                        "[pc_compat][special-ud] unresolved view addr #%llu slot=%u dword=%u handle=0x%llX",
                        static_cast<unsigned long long>(seq + 1ull),
                        static_cast<unsigned>(tableSlot),
                        static_cast<unsigned>(dwordOffset),
                        static_cast<unsigned long long>(titleHandle));
                }
                return false;
            }
            outTitleVa = resolvedVa;
            return true;
        }

        static bool ResolveViewBias(
            void* raw, uint8_t rootSlot, uint32_t& outBiasBytes) noexcept
        {
            // Desktop root SRV/UAV descriptors bind the exact unfloored GPU VA
            // (not 16-byte floored down), so shader view-bias is 0.
            outBiasBytes = 0u;
            static_cast<void>(raw);
            static_cast<void>(rootSlot);
            return true;
        }

        static bool ResolveRootAddress(
            void* raw, uint8_t rootSlot, uint64_t& outTitleVa) noexcept
        {
            outTitleVa = 0ull;
            auto* h = static_cast<FastSpecialUdHelper*>(raw);
            if (!h || !h->shadow || rootSlot >= h->shadow->stagedRootDescs.size() ||
                !h->shadow->stagedRootDescs[rootSlot].bound) {
                return false;
            }
            outTitleVa = h->shadow->stagedRootDescs[rootSlot].titleVa;
            return true;
        }
    };
    FastSpecialUdHelper specialHelper{self, shadow.get()};
    pc_compat::translated_shader_cache::SpecialUserDataContext specialCtx{};
    specialCtx.context = &specialHelper;
    specialCtx.resolveViewAddress = &FastSpecialUdHelper::ResolveViewAddress;
    specialCtx.resolveViewBias = &FastSpecialUdHelper::ResolveViewBias;
    specialCtx.resolveRootAddress = &FastSpecialUdHelper::ResolveRootAddress;
    specialCtx.dispatchThreadsX =
        (!execIn.isIndirect && convertedThreadDims) ? execIn.groupsX : 0u;
    specialCtx.bvhEmpty =
        !(self->bvhRaytracingActive && self->translatedPageDirectory &&
          self->translatedPageDirectory->HasCompletedBvhBuild());

    const bool planHasHalfViews =
        (((plan.featureMask | plan.cs.featureMask) & pc_compat::translated_shader_cache::kFeatHalfViews) != 0u) ||
        plan.cs.HasHalfViews();
    bool halfViewsPreValid = true;
    if (planHasHalfViews) {
        if (!plan.cs.HasHalfViews()) {
            halfViewsPreValid = false;
            udFailSubcase = UdFailSubcase::TableResolve;
            udTableResolveHr = E_INVALIDARG;
            udFailReason = "translated-half-views-missing-metadata";
        } else {
            constexpr UINT kMaxHalfViewSpan = 4096u;
            for (const auto& place : plan.cs.halfViews) {
                if (!place.IsDescriptorSlotAligned()) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    udFailReason = "translated-half-views-unaligned-place";
                    failedUdSlot = place.rootSlot;
                    break;
                }
                bool inUserDataTable = false;
                for (const auto& u : plan.cs.userData) {
                    if (u.rootKind == pc_compat::translated_shader_cache::kRootKindTable &&
                        u.slot == place.rootSlot) {
                        inUserDataTable = true;
                        break;
                    }
                }
                bool isRootDesc = false;
                for (const auto& rd : plan.rootDescriptors) {
                    if (rd.titleSlot == place.rootSlot) {
                        isRootDesc = true;
                        break;
                    }
                }
                const uint32_t relIdx = place.DescriptorIndex();
                if (place.rootSlot >= pc_compat::translated_shader_cache::kMinSyntheticRootSlot ||
                    place.rootSlot >= shadow->stagedTables.size() ||
                    !inUserDataTable || isRootDesc ||
                    !activeRoot->AcceptsDescriptorTable(place.rootSlot)) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    udFailReason = "translated-half-views-unsupported-slot";
                    failedUdSlot = place.rootSlot;
                    break;
                }
                if (relIdx == UINT32_MAX || relIdx + 1u > kMaxHalfViewSpan ||
                    (plan.viewHeapLimit != 0u && relIdx >= plan.viewHeapLimit)) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableLimit;
                    udFailReason = "translated-half-views-slot-oob";
                    failedUdSlot = place.rootSlot;
                    break;
                }
                if (!shadow->stagedTables[place.rootSlot].bound ||
                    shadow->stagedTables[place.rootSlot].titleHandle == 0ull) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableUnbound;
                    udFailReason = "translated-half-views-table-unbound";
                    failedUdSlot = place.rootSlot;
                    break;
                }
            }
        }
    }

    const bool udOk = halfViewsPreValid && pc_compat::translated_shader_cache::FillTranslatedUserDataDwords(
        plan.cs,
        [&](uint8_t titleSlot, uint32_t dwordIdx, uint32_t& outVal) noexcept -> bool {
            if (dwordIdx >= pc_compat::scarlett_compute::StagedRootConstants::kMaxDwordsPerParam) {
                udFailSubcase = UdFailSubcase::Const;
                return false;
            }
            const UINT32* ptr = nullptr;
            UINT stagedCount = 0u;
            if (shadow->stagedConstants.TryGetPadded(titleSlot, ptr, stagedCount) && ptr) {
                outVal = (dwordIdx < stagedCount) ? ptr[dwordIdx] : 0u;
                return true;
            }
            if (anyRootBindingStaged &&
                titleSlot < activeRoot->params.size() &&
                activeRoot->params[titleSlot].type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
                dwordIdx < activeRoot->params[titleSlot].num32BitValues) {
                outVal = 0u;
                return true;
            }
            udFailSubcase = UdFailSubcase::Const;
            return false;
        },
        [&](uint8_t titleSlot, uint32_t& outHeapIndex, bool& outIsSampler) noexcept -> bool {
            if (titleSlot >= shadow->stagedTables.size() || !shadow->stagedTables[titleSlot].bound || !descriptors) {
                udFailSubcase = UdFailSubcase::TableUnbound;
                return false;
            }
            const UINT64 titleHandle = shadow->stagedTables[titleSlot].titleHandle;
            const bool acceptsTable = activeRoot->AcceptsDescriptorTable(titleSlot);
            const bool boundedTable =
                acceptsTable &&
                !activeRoot->params[titleSlot].tableHasUnboundedRange &&
                activeRoot->params[titleSlot].tableDescriptorCount != 0u;
            const auto shaderSpan = plan.cs.TableSpan(titleSlot);
            bool slotHasRootIndexedView = false;
            if ((plan.cs.featureMask & pc_compat::translated_shader_cache::kFeatRootIndexedViews) != 0u) {
                for (const auto& riv : plan.cs.rootIndexedViews) {
                    if (riv.tableSlot == titleSlot) {
                        slotHasRootIndexedView = true;
                        break;
                    }
                }
            }
            const bool shaderBoundExact = (shaderSpan.descriptors != 0u && !slotHasRootIndexedView);
            constexpr UINT kMaxBoundedFullSpan = 4096u;
            const UINT rawBoundedCount = boundedTable
                ? activeRoot->params[titleSlot].tableDescriptorCount
                : 0u;
            std::array<uint32_t, 64u> halfViewSlots{};
            uint32_t halfViewCount = 0u;
            uint32_t halfRequiredSpan = 0u;
            uint32_t halfUnalignedCount = 0u;
            if (planHasHalfViews) {
                if (!pc_compat::CollectHalfViewRelativeSlotsForTable(
                        plan.cs.halfViews, titleSlot, 0u,
                        halfViewSlots.data(), static_cast<uint32_t>(halfViewSlots.size()),
                        halfViewCount, &halfRequiredSpan, &halfUnalignedCount) ||
                    halfUnalignedCount != 0u) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    return false;
                }
            }
            const std::span<const uint32_t> halfViewRelSlots(halfViewSlots.data(), halfViewCount);
            const bool slotHasHalfViews = !halfViewRelSlots.empty();
            if (slotHasHalfViews && (halfRequiredSpan == 0u || halfRequiredSpan > kMaxBoundedFullSpan)) {
                udFailSubcase = UdFailSubcase::TableResolve;
                udTableResolveHr = E_INVALIDARG;
                return false;
            }
            const uint64_t halfViewSig = pc_compat::ComputeHalfViewOverrideSignature(halfViewRelSlots);
            UINT tableCount = 0u;
            if (shaderBoundExact) {
                tableCount = (std::min)(shaderSpan.descriptors, kMaxBoundedFullSpan);
            } else if (boundedTable) {
                tableCount = (std::min)(rawBoundedCount, kMaxBoundedFullSpan);
            } else {
                tableCount = activeRoot->EstimateTableDescriptorCount(titleSlot, 64u, kMaxBoundedFullSpan);
            }
            if (slotHasHalfViews) {
                tableCount = (std::max)(tableCount, halfRequiredSpan);
            }
            const bool rootHasCbv = acceptsTable ? activeRoot->TableHasCbvRange(titleSlot) : true;
            const bool shaderMayReadCbv = shaderBoundExact
                ? shaderSpan.hasCbv
                : (boundedTable ? rootHasCbv : (shaderSpan.hasCbv || rootHasCbv));
            for (UINT c = 0u; c < dispatchTableCount; ++c) {
                if (dispatchTables[c].titleHandle == titleHandle &&
                    dispatchTables[c].tableCount == tableCount &&
                    dispatchTables[c].halfViewSig == halfViewSig &&
                    (dispatchTables[c].isSampler || !shaderMayReadCbv || dispatchTables[c].cbvVerified)) {
                    outHeapIndex = dispatchTables[c].heapIndex;
                    outIsSampler = dispatchTables[c].isSampler;
                    return true;
                }
            }

            const bool cpuMirrorOn = descriptors->CpuCopyMirrorEnabled();
            const bool reqFullSpan =
                slotHasHalfViews ||
                (shaderBoundExact && shaderSpan.descriptors <= kMaxBoundedFullSpan) ||
                (boundedTable && rawBoundedCount <= kMaxBoundedFullSpan);
            const uint64_t curBridgeEpoch = descriptors->DirectMirrorCacheEpoch();
            const uint64_t curHeapGen = pc_compat::descriptor_bridge_detail::HeapGeneration();

            // L1 fast path for Sampler tables (direct-visible, immutable slot mapping per list).
            if (!slotHasHalfViews) {
                if (const auto* l1Sampler = g_computeTableLeaseListCache.Find(
                        self, self->recordingGeneration, self->cpuCopyMutationEpoch, titleHandle, tableCount, 0ull)) {
                if (l1Sampler->isSampler &&
                    l1Sampler->heap == shadow->cachedSamplerHeap &&
                    l1Sampler->heapGen == curHeapGen) {
                    outHeapIndex = l1Sampler->heapIndex;
                    outIsSampler = true;
                    if (dispatchTableCount < dispatchTables.size()) {
                        dispatchTables[dispatchTableCount++] =
                            CachedDispatchTable{titleHandle, tableCount, l1Sampler->heapIndex, true, true, 0ull};
                    }
                    return true;
                }
                }
            }

            ComputeTableScanResult scan{};
            bool cbvsAbsent = false;
            if (cpuMirrorOn && tableCount <= 4096u) {
                scan = ScanComputeCpuMirrorTableTokens(
                    titleHandle, tableCount, shaderMayReadCbv, !reqFullSpan && !shaderMayReadCbv);
                cbvsAbsent = scan.valid && !scan.earlyStopped &&
                    !scan.hasCbvToken && !scan.hasNonTokenNonZero;
                const bool needCbvForCache = shaderMayReadCbv && !cbvsAbsent;
                const bool listCacheEligible =
                    scan.valid && (scan.cacheable || (scan.hasAnyToken && !scan.hasCbvToken));
                if (listCacheEligible) {
                    if (const auto* cached = g_computeTableLeaseListCache.Find(
                            self, self->recordingGeneration, self->cpuCopyMutationEpoch,
                            titleHandle, tableCount, halfViewSig)) {
                        if (!cached->isSampler &&
                            cached->digestLo == scan.digestLo &&
                            cached->digestHi == scan.digestHi &&
                            cached->heap == shadow->cachedViewHeap &&
                            (!needCbvForCache || cached->cbvVerified)) {
                            const bool directHit = cached->isDirectVisible &&
                                cached->bridgeEpoch == curBridgeEpoch &&
                                cached->heapGen == curHeapGen;
                            const bool leaseHit = !cached->isDirectVisible &&
                                cached->leaseIndex < self->dynamicTableLeases.size() &&
                                self->dynamicTableLeases[cached->leaseIndex].Get() == cached->leasePtr;
                            const UINT cachedResolveCountCheck =
                                (cached->resolvedCount != 0u) ? cached->resolvedCount : tableCount;
                            const bool halfSpanOk = !slotHasHalfViews ||
                                (cachedResolveCountCheck >= halfRequiredSpan &&
                                 (plan.viewHeapLimit == 0u ||
                                  UINT64{cached->heapIndex} + UINT64{halfRequiredSpan} <= UINT64{plan.viewHeapLimit}));
                            if ((directHit || leaseHit) && halfSpanOk &&
                                (!reqFullSpan || cachedResolveCountCheck >= tableCount) &&
                                (plan.viewHeapLimit == 0u || cached->heapIndex < plan.viewHeapLimit)) {
                                const UINT cachedResolveCount =
                                    (cached->resolvedCount != 0u) ? cached->resolvedCount : tableCount;
                                if (cached->hasNonTokenNonZero) {
                                    anyUnscannedViewTable = true;
                                }
                                if (cached->uavResourcesValid) {
                                    if (cached->uavResourcesOverflow) {
                                        hasUnresolvedTableUav = true;
                                    } else {
                                        for (UINT u = 0u; u < cached->uavResCount; ++u) {
                                            addUavBarrierResource(cached->uavRes[u]);
                                        }
                                    }
                                } else if (scan.hasUavToken) {
                                    recordTableScanUavs(titleHandle, scan);
                                }
                                if (leaseHit) {
                                    addUavShadowLease(self->dynamicTableLeases[cached->leaseIndex].Get());
                                } else if (directHit) {
                                    if (descriptors->HasAnyShaderVisiblePendingRawDirty()) {
                                        (void)descriptors->EnsureGpuRangeMaterialized(titleHandle, cachedResolveCount);
                                    }
                                    if (cached->hasUavToken || scan.hasUavToken ||
                                        scan.hasSrvOrLazySrvToken || cached->hasNonTokenNonZero) {
                                        addDirectUavShadowTable(titleHandle, cachedResolveCount);
                                    }
                                }
                                maybeRefreshTableUma(titleHandle, cachedResolveCount, &scan);
                                outHeapIndex = cached->heapIndex;
                                outIsSampler = false;
                                if (dispatchTableCount < dispatchTables.size()) {
                                    dispatchTables[dispatchTableCount++] =
                                        CachedDispatchTable{
                                            titleHandle, tableCount, cached->heapIndex, false,
                                            cached->cbvVerified, halfViewSig};
                                }
                                return true;
                            }
                        }
                    }
                    if (scan.cacheable && !scan.hasNonTokenNonZero &&
                        (!scan.hasCbvToken || !shaderMayReadCbv)) {
                        if (const auto* fHit = g_frameDirectComputeTableCache.Find(
                                descriptors, curBridgeEpoch, curHeapGen, curFrame,
                                titleHandle, tableCount, scan.digestLo, scan.digestHi,
                                needCbvForCache, halfViewSig)) {
                            if (fHit->heap == shadow->cachedViewHeap &&
                                (!slotHasHalfViews ||
                                 (tableCount >= halfRequiredSpan &&
                                  (plan.viewHeapLimit == 0u ||
                                   UINT64{fHit->heapIndex} + UINT64{halfRequiredSpan} <= UINT64{plan.viewHeapLimit}))) &&
                                (plan.viewHeapLimit == 0u || fHit->heapIndex < plan.viewHeapLimit)) {
                                if (descriptors->HasAnyShaderVisiblePendingRawDirty()) {
                                    (void)descriptors->EnsureGpuRangeMaterialized(titleHandle, tableCount);
                                }
                                if (fHit->uavResourcesValid) {
                                    if (fHit->uavResourcesOverflow) {
                                        hasUnresolvedTableUav = true;
                                    } else {
                                        for (UINT u = 0u; u < fHit->uavResCount; ++u) {
                                            addUavBarrierResource(fHit->uavRes[u]);
                                        }
                                    }
                                } else if (scan.hasUavToken) {
                                    recordTableScanUavs(titleHandle, scan);
                                }
                                if (fHit->hasUavToken || scan.hasUavToken || scan.hasSrvOrLazySrvToken) {
                                    addDirectUavShadowTable(titleHandle, tableCount);
                                }
                                ComputeTableLeaseListCache::Entry l1Entry{};
                                l1Entry.list = self;
                                l1Entry.gen = self->recordingGeneration;
                                l1Entry.copyEpoch = self->cpuCopyMutationEpoch;
                                l1Entry.bridgeEpoch = curBridgeEpoch;
                                l1Entry.heapGen = curHeapGen;
                                l1Entry.handle = titleHandle;
                                l1Entry.tableCount = tableCount;
                                l1Entry.resolvedCount = tableCount;
                                l1Entry.digestLo = scan.digestLo;
                                l1Entry.digestHi = scan.digestHi;
                                l1Entry.halfViewSig = halfViewSig;
                                l1Entry.heap = fHit->heap;
                                l1Entry.heapIndex = fHit->heapIndex;
                                l1Entry.isDirectVisible = true;
                                l1Entry.cbvVerified = fHit->cbvVerified;
                                l1Entry.hasUavToken = fHit->hasUavToken;
                                l1Entry.hasSrvOrLazySrvToken = fHit->hasSrvOrLazySrvToken;
                                l1Entry.populatedEnd = fHit->populatedEnd;
                                l1Entry.uavResourcesValid = fHit->uavResourcesValid;
                                l1Entry.uavResourcesOverflow = fHit->uavResourcesOverflow;
                                l1Entry.uavResCount = fHit->uavResCount;
                                l1Entry.uavRes = fHit->uavRes;
                                g_computeTableLeaseListCache.Insert(l1Entry);
                                maybeRefreshTableUma(titleHandle, tableCount, &scan);
                                outHeapIndex = fHit->heapIndex;
                                outIsSampler = false;
                                if (dispatchTableCount < dispatchTables.size()) {
                                    dispatchTables[dispatchTableCount++] =
                                        CachedDispatchTable{
                                            titleHandle, tableCount, fHit->heapIndex, false,
                                            fHit->cbvVerified, halfViewSig};
                                }
                                return true;
                            }
                        }
                    }
                    if (scan.cacheable && scan.readOnlyCrossListSafe &&
                        tableCount <= SharedComputeReadOnlyTableLeaseCache::kMaxCachedTableCount) {
                        ID3D12DescriptorHeap* sharedHeap = nullptr;
                        UINT sharedIdx = 0u;
                        ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> sharedLease;
                        if (SharedComputeReadOnlyTableLeaseCache::Instance().Lookup(
                                descriptors, titleHandle, tableCount,
                                scan.digestLo, scan.digestHi, curFrame,
                                sharedHeap, sharedIdx, sharedLease, halfViewSig) &&
                            sharedLease && sharedHeap == shadow->cachedViewHeap &&
                            (!slotHasHalfViews ||
                             (sharedLease->Count() >= halfRequiredSpan &&
                              (plan.viewHeapLimit == 0u ||
                               UINT64{sharedIdx} + UINT64{halfRequiredSpan} <= UINT64{plan.viewHeapLimit}))) &&
                            (plan.viewHeapLimit == 0u || sharedIdx < plan.viewHeapLimit)) {
                            try {
                                const size_t leaseIndex = self->dynamicTableLeases.size();
                                const auto* const leaseRaw = sharedLease.Get();
                                self->dynamicTableLeases.push_back(std::move(sharedLease));
                                ComputeTableLeaseListCache::Entry l1Entry{};
                                l1Entry.list = self;
                                l1Entry.gen = self->recordingGeneration;
                                l1Entry.copyEpoch = self->cpuCopyMutationEpoch;
                                l1Entry.bridgeEpoch = curBridgeEpoch;
                                l1Entry.heapGen = curHeapGen;
                                l1Entry.handle = titleHandle;
                                l1Entry.tableCount = tableCount;
                                l1Entry.resolvedCount = tableCount;
                                l1Entry.digestLo = scan.digestLo;
                                l1Entry.digestHi = scan.digestHi;
                                l1Entry.halfViewSig = halfViewSig;
                                l1Entry.leaseIndex = leaseIndex;
                                l1Entry.leasePtr = leaseRaw;
                                l1Entry.heap = sharedHeap;
                                l1Entry.heapIndex = sharedIdx;
                                l1Entry.cbvVerified = true;
                                l1Entry.hasSrvOrLazySrvToken = scan.hasSrvOrLazySrvToken;
                                l1Entry.populatedEnd = scan.populatedEnd;
                                g_computeTableLeaseListCache.Insert(l1Entry);
                                addUavShadowLease(leaseRaw);
                            } catch (...) {
                                udFailSubcase = UdFailSubcase::TableResolve;
                                udTableResolveHr = E_OUTOFMEMORY;
                                return false;
                            }
                            maybeRefreshTableUma(titleHandle, tableCount, &scan);
                            outHeapIndex = sharedIdx;
                            outIsSampler = false;
                            if (dispatchTableCount < dispatchTables.size()) {
                                dispatchTables[dispatchTableCount++] =
                                    CachedDispatchTable{titleHandle, tableCount, sharedIdx, false, true, halfViewSig};
                            }
                            return true;
                        }
                    }
                }
            }

            D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle{};
            ID3D12DescriptorHeap* visibleHeap = nullptr;
            UINT heapIdx = 0u;
            D3D12_DESCRIPTOR_HEAP_TYPE heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease;
            // Only request CBV restaging/snapshotting when the shader/root may actually read a CBV
            // from this table AND the mirrored table scan did not prove CBVs absent.
            const bool effectiveRequireCbvSnapshot = shaderMayReadCbv && !cbvsAbsent;
            const bool cbvVerified = cbvsAbsent || effectiveRequireCbvSnapshot;
            UINT resolvedCount = tableCount;
            if (!reqFullSpan && scan.valid && scan.earlyStopped) {
                resolvedCount = (std::min)(tableCount, (std::max)(scan.populatedEnd, 64u));
            }
            udTableResolveHr = descriptors->ResolveGpuTableForTranslated(
                titleHandle, resolvedCount, gpuHandle,
                &visibleHeap, &heapIdx, &heapType, &lease,
                reqFullSpan, effectiveRequireCbvSnapshot, halfViewRelSlots);
            if (udTableResolveHr == E_OUTOFMEMORY) {
                SharedComputeReadOnlyTableLeaseCache::Instance().EvictForBridge(descriptors);
                pc_compat::scarlett_compute::NotifyBridgeLeaseOom(descriptors);
                udTableResolveHr = descriptors->ResolveGpuTableForTranslated(
                    titleHandle, resolvedCount, gpuHandle,
                    &visibleHeap, &heapIdx, &heapType, &lease,
                    reqFullSpan, effectiveRequireCbvSnapshot, halfViewRelSlots);
            }
            if (!reqFullSpan) {
                if (udTableResolveHr == E_OUTOFMEMORY &&
                    scan.valid && scan.populatedEnd > 0u && scan.populatedEnd < resolvedCount) {
                    const HRESULT popHr = descriptors->ResolveGpuTableForTranslated(
                        titleHandle, scan.populatedEnd, gpuHandle,
                        &visibleHeap, &heapIdx, &heapType, &lease,
                        false, effectiveRequireCbvSnapshot);
                    if (SUCCEEDED(popHr) && visibleHeap) {
                        udTableResolveHr = popHr;
                        resolvedCount = scan.populatedEnd;
                    } else {
                        udTableResolveHr = popHr;
                    }
                }
                if (udTableResolveHr == E_OUTOFMEMORY) {
                    static constexpr UINT kStepDownCounts[] = {256u, 64u, 32u};
                    for (const UINT stepCount : kStepDownCounts) {
                        if (stepCount >= resolvedCount) {
                            continue;
                        }
                        const HRESULT retryHr = descriptors->ResolveGpuTableForTranslated(
                            titleHandle, stepCount, gpuHandle,
                            &visibleHeap, &heapIdx, &heapType, &lease,
                            false, effectiveRequireCbvSnapshot);
                        if (SUCCEEDED(retryHr) && visibleHeap) {
                            udTableResolveHr = retryHr;
                            resolvedCount = stepCount;
                            break;
                        }
                        udTableResolveHr = retryHr;
                        if (retryHr != E_OUTOFMEMORY) {
                            break;
                        }
                    }
                }
            }
            if (FAILED(udTableResolveHr) || !visibleHeap) {
                udFailSubcase = UdFailSubcase::TableResolve;
                return false;
            }
            if (visibleHeap != shadow->cachedViewHeap && visibleHeap != shadow->cachedSamplerHeap) {
                udFailSubcase = UdFailSubcase::TableHeapBound;
                return false;
            }
            if ((heapType != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                 heapType != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) ||
                (heapType == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                 plan.viewHeapLimit != 0u && heapIdx >= plan.viewHeapLimit)) {
                udFailSubcase = UdFailSubcase::TableLimit;
                return false;
            }
            const bool isSampler = (heapType == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            if (slotHasHalfViews) {
                if (isSampler) {
                    udFailSubcase = UdFailSubcase::TableLimit;
                    return false;
                }
                D3D12_CPU_DESCRIPTOR_HANDLE staging{};
                const bool coversHalfViews = lease ? lease->Count() >= halfRequiredSpan :
                    descriptors->TryResolveGpuToStagingCpu(titleHandle, halfRequiredSpan, staging);
                if (resolvedCount < halfRequiredSpan || !coversHalfViews) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    return false;
                }
                if (plan.viewHeapLimit != 0u &&
                    UINT64{heapIdx} + UINT64{halfRequiredSpan} > UINT64{plan.viewHeapLimit}) {
                    udFailSubcase = UdFailSubcase::TableLimit;
                    return false;
                }
            }
            size_t storedLeaseIdx = SIZE_MAX;
            const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* storedLeasePtr = nullptr;
            if (lease) {
                try {
                    storedLeaseIdx = self->dynamicTableLeases.size();
                    storedLeasePtr = lease.Get();
                    self->dynamicTableLeases.push_back(std::move(lease));
                    addUavShadowLease(storedLeasePtr);
                } catch (...) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_OUTOFMEMORY;
                    return false;
                }
            }
            if (isSampler) {
                ComputeTableLeaseListCache::Entry samplerEntry{};
                samplerEntry.list = self;
                samplerEntry.gen = self->recordingGeneration;
                samplerEntry.copyEpoch = self->cpuCopyMutationEpoch;
                samplerEntry.bridgeEpoch = curBridgeEpoch;
                samplerEntry.heapGen = curHeapGen;
                samplerEntry.handle = titleHandle;
                samplerEntry.tableCount = tableCount;
                samplerEntry.resolvedCount = resolvedCount;
                samplerEntry.heap = visibleHeap;
                samplerEntry.heapIndex = heapIdx;
                samplerEntry.isSampler = true;
                samplerEntry.isDirectVisible = true;
                samplerEntry.cbvVerified = true;
                g_computeTableLeaseListCache.Insert(samplerEntry);
            } else {
                const bool isDirectVis = (storedLeasePtr == nullptr);
                if (isDirectVis && (!scan.valid || scan.hasUavToken ||
                                    scan.hasSrvOrLazySrvToken || scan.hasNonTokenNonZero)) {
                    addDirectUavShadowTable(titleHandle, resolvedCount);
                }
                const bool canCacheResult =
                    scan.valid && (scan.cacheable || (isDirectVis && scan.hasAnyToken && !scan.hasCbvToken));
                if (canCacheResult) {
                    std::array<ID3D12Resource*, 8u> cachedUavRes{};
                    UINT cachedUavCount = 0u;
                    bool cachedUavOverflow = false;
                    bool cachedUavValid = false;
                    if (scan.hasUavToken) {
                        recordTableScanUavs(
                            titleHandle, scan,
                            &cachedUavRes, &cachedUavCount, &cachedUavOverflow, &cachedUavValid);
                    } else {
                        cachedUavValid = true;
                    }
                    if (scan.hasNonTokenNonZero) {
                        anyUnscannedViewTable = true;
                    }
                    // Cache CBV-bearing tables per-list when backed by a DynamicTableLease or when
                    // direct-visible with full CBV payload hashing (digest detects any CPU mutation),
                    // or when this shader does not read CBVs (tagged cbvVerified=false).
                    const bool spanCoversScan =
                        (resolvedCount == tableCount) ||
                        (!reqFullSpan && scan.earlyStopped && resolvedCount >= scan.populatedEnd);
                    if (spanCoversScan &&
                        (!isDirectVis || !effectiveRequireCbvSnapshot || !scan.hasCbvToken || scan.cbvPayloadsHashed)) {
                        ComputeTableLeaseListCache::Entry cacheEntry{};
                        cacheEntry.list = self;
                        cacheEntry.gen = self->recordingGeneration;
                        cacheEntry.copyEpoch = self->cpuCopyMutationEpoch;
                        cacheEntry.bridgeEpoch = descriptors->DirectMirrorCacheEpoch();
                        cacheEntry.heapGen = pc_compat::descriptor_bridge_detail::HeapGeneration();
                        cacheEntry.handle = titleHandle;
                        cacheEntry.tableCount = tableCount;
                        cacheEntry.resolvedCount = resolvedCount;
                        cacheEntry.digestLo = scan.digestLo;
                        cacheEntry.digestHi = scan.digestHi;
                        cacheEntry.halfViewSig = halfViewSig;
                        cacheEntry.leaseIndex = storedLeaseIdx;
                        cacheEntry.leasePtr = storedLeasePtr;
                        cacheEntry.heap = visibleHeap;
                        cacheEntry.heapIndex = heapIdx;
                        cacheEntry.isDirectVisible = isDirectVis;
                        cacheEntry.cbvVerified = cbvVerified;
                        cacheEntry.hasUavToken = scan.hasUavToken;
                        cacheEntry.hasSrvOrLazySrvToken = scan.hasSrvOrLazySrvToken;
                        cacheEntry.populatedEnd = scan.populatedEnd;
                        cacheEntry.uavResourcesValid = cachedUavValid;
                        cacheEntry.uavResourcesOverflow = cachedUavOverflow;
                        cacheEntry.uavResCount = cachedUavCount;
                        cacheEntry.uavRes = cachedUavRes;
                        cacheEntry.hasNonTokenNonZero = scan.hasNonTokenNonZero;
                        g_computeTableLeaseListCache.Insert(cacheEntry);
                        if (isDirectVis && resolvedCount == tableCount &&
                            scan.cacheable && !scan.hasNonTokenNonZero &&
                            (!scan.hasCbvToken || !shaderMayReadCbv)) {
                            FrameDirectComputeTableCache::Entry frameEntry{};
                            frameEntry.bridge = descriptors;
                            frameEntry.bridgeEpoch = cacheEntry.bridgeEpoch;
                            frameEntry.heapGen = cacheEntry.heapGen;
                            frameEntry.frame = curFrame;
                            frameEntry.handle = titleHandle;
                            frameEntry.tableCount = tableCount;
                            frameEntry.digestLo = scan.digestLo;
                            frameEntry.digestHi = scan.digestHi;
                            frameEntry.halfViewSig = halfViewSig;
                            frameEntry.heap = visibleHeap;
                            frameEntry.heapIndex = heapIdx;
                            frameEntry.hasUavToken = scan.hasUavToken;
                            frameEntry.hasSrvOrLazySrvToken = scan.hasSrvOrLazySrvToken;
                            frameEntry.cbvVerified = cbvVerified;
                            frameEntry.populatedEnd = scan.populatedEnd;
                            frameEntry.uavResourcesValid = cachedUavValid;
                            frameEntry.uavResourcesOverflow = cachedUavOverflow;
                            frameEntry.uavResCount = cachedUavCount;
                            frameEntry.uavRes = cachedUavRes;
                            g_frameDirectComputeTableCache.Insert(frameEntry);
                        }
                        if (!isDirectVis && resolvedCount == tableCount &&
                            scan.readOnlyCrossListSafe && self->descriptors &&
                            storedLeaseIdx < self->dynamicTableLeases.size()) {
                            SharedComputeReadOnlyTableLeaseCache::Instance().Insert(
                                self->descriptors, titleHandle, tableCount,
                                scan.digestLo, scan.digestHi, curFrame,
                                visibleHeap, heapIdx, self->dynamicTableLeases[storedLeaseIdx].Get(),
                                halfViewSig);
                        }
                    }
                } else {
                    if (scan.valid && !scan.hasNonTokenNonZero) {
                        if (scan.hasUavToken) {
                            recordTableScanUavs(titleHandle, scan);
                        }
                    } else {
                        anyUnscannedViewTable = true;
                        if (scan.valid && scan.hasUavToken) {
                            recordTableScanUavs(titleHandle, scan);
                        }
                    }
                }
                maybeRefreshTableUma(
                    titleHandle, resolvedCount,
                    (scan.valid && resolvedCount == tableCount) ? &scan : nullptr);
            }
            outHeapIndex = heapIdx;
            outIsSampler = isSampler;
            if (dispatchTableCount < dispatchTables.size()) {
                dispatchTables[dispatchTableCount++] =
                    CachedDispatchTable{titleHandle, tableCount, heapIdx, isSampler,
                                        isSampler || cbvVerified, halfViewSig};
            }
            return true;
        },
        udDwords, udCount, &failedUdSlot, &udFailReason, &specialCtx);

    if (!udOk) {
        self->dynamicTableLeases.resize(leasesBefore);
        translatedCounters.skipUserData.fetch_add(1ull, std::memory_order_relaxed);
        switch (udFailSubcase) {
        case UdFailSubcase::Const:
            translatedCounters.skipUdConst.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableUnbound:
            translatedCounters.skipUdTableUnbound.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableResolve:
            translatedCounters.skipUdTableResolve.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableHeapBound:
            translatedCounters.skipUdTableHeapBound.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableLimit:
            translatedCounters.skipUdTableLimit.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::None:
            break;
        }
        return rejectOrMock(udFailReason, &counters.skippedUnresolvedTable, failedUdSlot);
    }

    if (plan.rootDescriptors.size() > ComputeBindingShadow::kMaxSlots) {
        self->dynamicTableLeases.resize(leasesBefore);
        return rejectOrMock("translated-too-many-root-descs", &counters.skippedMissingRootOrMismatch);
    }
    std::array<pc_compat::scarlett_compute::ResolvedRootGpuVa, ComputeBindingShadow::kMaxSlots> resolvedVas{};
    for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
        const auto& rd = plan.rootDescriptors[i];
        if (rd.titleSlot >= pc_compat::translated_shader_cache::kMinSyntheticRootSlot ||
            rd.titleSlot >= shadow->stagedRootDescs.size()) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipRootDesc.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-unsupported-root-slot", &counters.skippedExtendedDisabled,
                                rd.titleSlot, rd.paramType, 0ull);
        }
        const auto& staged = shadow->stagedRootDescs[rd.titleSlot];
        if (!staged.bound || staged.type != rd.paramType) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipRootDesc.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-unbound-root-desc", &counters.skippedUnboundParam,
                                rd.titleSlot, rd.paramType, 0ull);
        }
        if (staged.titleVa == 0ull) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipRootVa.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-null-root-va", &counters.skippedUnbackedRootVa,
                                rd.titleSlot, rd.paramType, 0ull);
        }
        pc_compat::scarlett_compute::ResolvedRootGpuVa resolved{};
        const bool ok = ResolveComputeRootGpuVa(&resolveCtx, staged.titleVa, rd.paramType, resolved);
        auto isCompat = [](const pc_compat::scarlett_compute::ResolvedRootGpuVa& r,
                           D3D12_ROOT_PARAMETER_TYPE ptype) noexcept -> bool {
            if (!r.resource || r.gpuVirtualAddress == 0ull ||
                r.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || r.remainingBytes == 0ull) {
                return false;
            }
            if (ptype == D3D12_ROOT_PARAMETER_TYPE_CBV) {
                return (r.gpuVirtualAddress & 255ull) == 0ull;
            }
            if (ptype == D3D12_ROOT_PARAMETER_TYPE_SRV) {
                return (r.gpuVirtualAddress & 3ull) == 0ull &&
                       (r.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0 &&
                       r.remainingBytes >= 4ull;
            }
            return (r.gpuVirtualAddress & 3ull) == 0ull &&
                   (r.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 &&
                   r.remainingBytes >= 4ull;
        };
        if (!ok || !isCompat(resolved, rd.paramType)) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipRootVa.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-unbacked-root-va", &counters.skippedUnbackedRootVa,
                                rd.titleSlot, rd.paramType, staged.titleVa);
        }
        if (resolved.isUmaPoolBacked) {
            // Delegate UMA-pool-backed root descriptors to ComputeCommandRecording so
            // its trackedUmaPoolStates_ state machine remains single source of truth.
            self->dynamicTableLeases.resize(leasesBefore);
            return false;
        }
        if (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            addUavBarrierResource(resolved.resource.Get());
        }
        resolvedVas[i] = std::move(resolved);
    }

    if (descriptors && shadow->cachedViewHeap &&
        (plan.cs.featureMask & (pc_compat::translated_shader_cache::kFeatDirectHeap |
                                pc_compat::translated_shader_cache::kFeatSlotStrides)) != 0u) {
        if ((plan.cs.featureMask & pc_compat::translated_shader_cache::kFeatDirectHeap) != 0u &&
            descriptors->HasAnyShaderVisiblePendingRawDirty()) {
            (void)descriptors->MaterializeDirtyForVisibleHeap(shadow->cachedViewHeap);
        }
        if ((plan.cs.featureMask & pc_compat::translated_shader_cache::kFeatSlotStrides) != 0u) {
            (void)RefreshBindlessHeapUmaBuffers(
                tableRefreshCtx, descriptors, shadow->cachedViewHeap, curFrame);
        }
    }

    D3D12_GPU_VIRTUAL_ADDRESS strideVa = 0ull;
    ID3D12Resource* chosenStride = nullptr;
    if (plan.strides.Required()) {
        ID3D12Resource* liveStride = nullptr;
        if (descriptors && shadow->cachedViewHeap) {
            if (shadow->cachedStrideBridge == descriptors && shadow->cachedLiveStride != nullptr) {
                liveStride = shadow->cachedLiveStride;
            } else {
                liveStride = descriptors->AcquireLiveStrideBufferForNativeHeap(shadow->cachedViewHeap);
                if (liveStride) {
                    shadow->cachedStrideBridge = descriptors;
                    shadow->cachedLiveStride = liveStride;
                }
            }
        }
        chosenStride = liveStride
            ? liveStride
            : (plan.zeroStrideBuffer ? plan.zeroStrideBuffer->Get() : nullptr);
        if (!chosenStride) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipStride.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-stride-buffer-unavailable", &counters.skippedUnbackedRootVa);
        }
        strideVa = chosenStride->GetGPUVirtualAddress();
        if (!strideVa || !shadow->RetainResourceDedup(self, chosenStride)) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipStride.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-stride-buffer-unavailable", &counters.skippedUnbackedRootVa);
        }
    }

    if (!shadow->RetainNonResourceDedup(activePso->pipeline.Get()) ||
        !shadow->RetainNonResourceDedup(activePso->translatedRoot.Get()) ||
        (fallbackSamplerHeap && !shadow->RetainNonResourceDedup(fallbackSamplerHeap)) ||
        (execIn.isIndirect && !shadow->RetainNonResourceDedup(execIn.cmdSig))) {
        self->dynamicTableLeases.resize(leasesBefore);
        counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
        outReport = {Outcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
        return true;
    }
    if (execIn.isIndirect) {
        if (!shadow->RetainResourceDedup(self, execIn.argBuffer) ||
            (execIn.countBuffer && !shadow->RetainResourceDedup(self, execIn.countBuffer))) {
            self->dynamicTableLeases.resize(leasesBefore);
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            outReport = {Outcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
            return true;
        }
    }
    for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
        if (resolvedVas[i].resource && !shadow->RetainResourceDedup(self, resolvedVas[i].resource.Get())) {
            self->dynamicTableLeases.resize(leasesBefore);
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            outReport = {Outcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
            return true;
        }
    }

    std::array<const pc_compat::ScarlettDescriptorBridge::UavShadowEntry*, 32u> syncedUavShadows{};
    UINT syncedUavShadowCount = 0u;
    const bool isComputeQueueList = (desktop->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE);
    static thread_local std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry> s_directUavShadowScratch;
    static thread_local std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry> s_directUavShadowTmp;
    s_directUavShadowScratch.clear();
    s_directUavShadowTmp.clear();
    if (directUavShadowTableCount > 0u && descriptors) {
        for (UINT di = 0u; di < directUavShadowTableCount; ++di) {
            if (di == 0u) {
                (void)descriptors->CollectUavShadowsForGpuRange(
                    D3D12_GPU_DESCRIPTOR_HANDLE{directUavShadowTables[di].titleHandle},
                    directUavShadowTables[di].count,
                    s_directUavShadowScratch);
            } else if (descriptors->CollectUavShadowsForGpuRange(
                           D3D12_GPU_DESCRIPTOR_HANDLE{directUavShadowTables[di].titleHandle},
                           directUavShadowTables[di].count,
                           s_directUavShadowTmp) > 0u) {
                try {
                    for (auto& item : s_directUavShadowTmp) {
                        s_directUavShadowScratch.push_back(std::move(item));
                    }
                } catch (...) {
                }
                s_directUavShadowTmp.clear();
            }
        }
    }
    auto tryPreSyncUavShadowEntry = [&](const pc_compat::ScarlettDescriptorBridge::UavShadowEntry& entry) noexcept {
        ID3D12Resource* const shadowRes = entry.shadowResource.Get();
        ID3D12Resource* const srcRes = entry.sourceNativeResource.Get();
        if (!shadowRes || !srcRes || shadowRes == srcRes) {
            return;
        }
        if (isComputeQueueList) {
            if (entry.isDepthStencil) {
                return;
            }
            const D3D12_RESOURCE_DESC srcDesc = srcRes->GetDesc();
            if ((srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
                srcDesc.SampleDesc.Count > 1u) {
                return;
            }
        }
        for (UINT k = 0u; k < syncedUavShadowCount; ++k) {
            if (pc_compat::scarlett_compute::IsSameComputeShadowCopy(*syncedUavShadows[k], entry)) {
                return;
            }
        }
        if (syncedUavShadowCount >= syncedUavShadows.size()) {
            return;
        }
        const bool isBufShadow =
            (shadowRes->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
        if (isBufShadow && self && self->resourceRegistry) {
            pc_compat::ScarlettResourceAddressRegistry::SpanMetadata srcMeta{};
            if (self->resourceRegistry->TryPeekByNativeMetadata(srcRes, srcMeta) &&
                srcMeta.baseAddress != 0ull && srcMeta.backingBytes != 0ull) {
                const UINT64 refreshLen = (entry.copyByteSize != 0ull)
                    ? entry.copyByteSize
                    : ((srcMeta.backingBytes > entry.srcByteOffset)
                           ? (srcMeta.backingBytes - entry.srcByteOffset)
                           : 0ull);
                // Guard against overwriting GPU-written bytes (culling/indirect/BVH/UAV)
                // with stale CPU RAM before copying source -> shadow.
                constexpr UINT64 kGiantSharedPoolBytes = 64ull * 1024ull * 1024ull;
                bool allowCpuRefresh = (refreshLen > 0ull) &&
                    (entry.srcByteOffset < srcMeta.backingBytes);
                if (allowCpuRefresh && !entry.readOnly &&
                    (self->slotMemoryUsedInList || srcMeta.backingBytes >= kGiantSharedPoolBytes)) {
                    allowCpuRefresh = false;
                }
                if (allowCpuRefresh && entry.srcByteOffset <= UINT64_MAX - srcMeta.baseAddress) {
                    const UINT64 titleVa = srcMeta.baseAddress + entry.srcByteOffset;
                    if (pc_compat::IsAddressInStreamingPagePool(titleVa, refreshLen)) {
                        const auto headInfo = pc_compat::QueryStreamingPageInfo(titleVa);
                        if (headInfo.kind == pc_compat::StreamingPageKind::GpuOnly) {
                            allowCpuRefresh = false;
                        } else if (refreshLen > 1ull && (refreshLen - 1ull) <= UINT64_MAX - titleVa) {
                            const auto tailInfo = pc_compat::QueryStreamingPageInfo(titleVa + refreshLen - 1ull);
                            if (tailInfo.kind == pc_compat::StreamingPageKind::GpuOnly) {
                                allowCpuRefresh = false;
                            }
                        }
                    }
                }
                if (allowCpuRefresh) {
                    (void)RefreshUmaBufferRange(
                        tableRefreshCtx, srcRes, srcMeta.baseAddress, srcMeta.backingBytes,
                        entry.srcByteOffset, refreshLen);
                }
            }
        }
        if (pc_compat::scarlett_compute::RecordComputeShadowCopy(
                *descriptors, desktop, entry, self->computeRecording.UmaPoolStateBeforeCopy(srcRes),
                true, self->transferResources)) {
            syncedUavShadows[syncedUavShadowCount++] = &entry;
        }
    };
    if (descriptors && (uavShadowLeaseCount > 0u || !s_directUavShadowScratch.empty())) {
        for (UINT li = 0u; li < uavShadowLeaseCount; ++li) {
            const auto& shadows = uavShadowLeases[li]->UavShadows();
            for (const auto& entry : shadows) {
                tryPreSyncUavShadowEntry(entry);
            }
        }
        for (const auto& entry : s_directUavShadowScratch) {
            tryPreSyncUavShadowEntry(entry);
        }
    }

    const UINT64 curDesktopEpoch = self->computeRecording.DesktopStateEpoch();
    if (execIn.isIndirect || shadow->bindFilterEpoch != curDesktopEpoch) {
        shadow->InvalidateDesktopBindFilter();
    }
    if (fallbackSamplerHeap) {
        ID3D12DescriptorHeap* const bindHeaps[2] = {shadow->cachedViewHeap, fallbackSamplerHeap};
        desktop->SetDescriptorHeaps(2u, bindHeaps);
        shadow->InvalidateDesktopBindFilter();
    }
    ID3D12RootSignature* const targetRoot = activePso->translatedRoot.Get();
    ID3D12PipelineState* const targetPso = activePso->pipeline.Get();
    if (shadow->lastDesktopRoot != targetRoot) {
        desktop->SetComputeRootSignature(targetRoot);
        shadow->lastDesktopRoot = targetRoot;
        shadow->lastUdParam = UINT_MAX;
        shadow->lastUdCount = 0u;
        shadow->lastRootVaValidMask = 0ull;
    }
    if (shadow->lastDesktopPso != targetPso) {
        desktop->SetPipelineState(targetPso);
        shadow->lastDesktopPso = targetPso;
    }
    if (shadow->lastUdParam != plan.cs.desktopUserDataParamIndex ||
        shadow->lastUdCount != udCount ||
        (udCount > 0u &&
         std::memcmp(shadow->lastUdDwords.data(), udDwords.data(),
                     static_cast<size_t>(udCount) * sizeof(uint32_t)) != 0)) {
        desktop->SetComputeRoot32BitConstants(plan.cs.desktopUserDataParamIndex, udCount, udDwords.data(), 0u);
        shadow->lastUdParam = plan.cs.desktopUserDataParamIndex;
        shadow->lastUdCount = udCount;
        if (udCount > 0u) {
            std::memcpy(shadow->lastUdDwords.data(), udDwords.data(),
                        static_cast<size_t>(udCount) * sizeof(uint32_t));
        }
    }
    auto bindRootVaIfChanged = [&](UINT paramIdx, D3D12_ROOT_PARAMETER_TYPE ptype,
                                   D3D12_GPU_VIRTUAL_ADDRESS gpuVa) noexcept {
        const bool canFilter = (paramIdx < shadow->lastRootVas.size());
        const uint64_t bit = canFilter ? (1ull << paramIdx) : 0ull;
        if (canFilter && (shadow->lastRootVaValidMask & bit) != 0ull &&
            shadow->lastRootVas[paramIdx] == gpuVa) {
            return;
        }
        if (ptype == D3D12_ROOT_PARAMETER_TYPE_CBV) {
            desktop->SetComputeRootConstantBufferView(paramIdx, gpuVa);
        } else if (ptype == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            desktop->SetComputeRootShaderResourceView(paramIdx, gpuVa);
        } else if (ptype == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            desktop->SetComputeRootUnorderedAccessView(paramIdx, gpuVa);
        }
        if (canFilter) {
            shadow->lastRootVas[paramIdx] = gpuVa;
            shadow->lastRootVaValidMask |= bit;
        }
    };
    if (plan.strides.slotStridesParamIndex != UINT_MAX) {
        bindRootVaIfChanged(plan.strides.slotStridesParamIndex, D3D12_ROOT_PARAMETER_TYPE_SRV, strideVa);
    }
    if (plan.strides.slotTableStridesParamIndex != UINT_MAX) {
        bindRootVaIfChanged(plan.strides.slotTableStridesParamIndex, D3D12_ROOT_PARAMETER_TYPE_SRV, strideVa);
    }
    for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
        const auto& rd = plan.rootDescriptors[i];
        bindRootVaIfChanged(rd.desktopParamIndex, rd.paramType, resolvedVas[i].gpuVirtualAddress);
    }
    if (execIn.isIndirect) {
        desktop->ExecuteIndirect(
            execIn.cmdSig, execIn.maxCount,
            execIn.argBuffer, execIn.argOffset,
            execIn.countBuffer, execIn.countOffset);
    } else {
        desktop->Dispatch(groupsX, groupsY, groupsZ);
    }

    const bool psvHasUav =
        (activePso->psv0.parsed && activePso->psv0.uavCount > 0u) ||
        pc_compat::scarlett_compute::ComputePipelineRegistry::TranslatedPlanMayWriteUav(plan);
    const bool indexesGlobalHeap =
        (plan.cs.featureMask & pc_compat::translated_shader_cache::kFeatDirectHeap) != 0u;
    const bool needsGlobalUavBarrier =
        uavResOverflow || hasUnresolvedTableUav ||
        (psvHasUav && (execIn.isIndirect || indexesGlobalHeap || anyUnscannedViewTable));
    if (needsGlobalUavBarrier) {
        D3D12_RESOURCE_BARRIER uavBarrier{};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.UAV.pResource = nullptr;
        desktop->ResourceBarrier(1u, &uavBarrier);
    } else if (uavBarrierResCount > 0u) {
        std::array<D3D12_RESOURCE_BARRIER, 32u> uavBarriers{};
        for (UINT k = 0u; k < uavBarrierResCount; ++k) {
            uavBarriers[k].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavBarriers[k].UAV.pResource = uavBarrierResources[k];
        }
        desktop->ResourceBarrier(uavBarrierResCount, uavBarriers.data());
    }
    if (syncedUavShadowCount > 0u && descriptors) {
        bool anyDepthBlitClobbered = false;
        for (UINT k = 0u; k < syncedUavShadowCount; ++k) {
            const auto& entry = *syncedUavShadows[k];
            if (entry.readOnly) {
                continue;
            }
            if (entry.isDepthStencil && !isComputeQueueList) {
                pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop);
            }
            auto* const source = entry.sourceNativeResource.Get();
            if (pc_compat::scarlett_compute::RecordComputeShadowCopy(
                    *descriptors, desktop, entry, self->computeRecording.UmaPoolStateBeforeCopy(source),
                    false, self->transferResources, &anyDepthBlitClobbered)) {
                pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(source);
                if (source->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                    self->NotifyIndirectClampBarrierOrWrite(source);
                }
            }
        }
        if (anyDepthBlitClobbered) {
            self->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
            shadow->InvalidateDesktopBindFilter();
        }
    }
    s_directUavShadowScratch.clear();
    s_directUavShadowTmp.clear();
    // Invalidate any cached indirect clamp windows when compute writes UAVs
    // or executes indirectly (also ensures any deferred RT/DS barriers are flushed).
    if (!isComputeQueueList && (needsGlobalUavBarrier || uavBarrierResCount > 0u || execIn.isIndirect)) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop);
    }

    shadow->bindFilterEpoch = curDesktopEpoch;
    self->computeRecording.NotifyFastTranslatedDesktopBind();
    counters.nativeDispatches.fetch_add(1ull, std::memory_order_relaxed);
    const char* const okReason = execIn.isIndirect
        ? "translated-indirect-dispatch"
        : (plan.strides.Required() ? "zero-stride-fallback" : "translated-cache-dispatch");
    traceEvent(true, okReason);
    outReport = Rec::DispatchReport{
        Outcome::RecordedNative, S_OK, okReason,
        UINT_MAX, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, 0ull, false, false,
        groupsX, groupsY, groupsZ, convertedThreadDims};
    return true;
}

} // namespace pc_compat::d3d12_internal::binding_detail
