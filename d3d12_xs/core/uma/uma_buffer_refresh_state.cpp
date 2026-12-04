#include "uma_buffer_refresh_internal.h"
#include "uma_sync_shared.h"

#include "../../scarlett_resource_registry.h"
#include "../../memory/scarlett_resource_pool_core.h"
#include "../../srv_backing/srv_backing_xcrdapi_notify.h"
#include "../../uma_upload/uma_upload_memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#if defined(_M_X64) || defined(__x86_64__)
#include <nmmintrin.h>
#endif
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal {
namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT64 kSmallPageBufferCapBytes = 2ull * 1024ull * 1024ull;
constexpr UINT64 kDefaultRootSrvCapBytes = 16ull * 1024ull * 1024ull;
constexpr UINT64 kMinRootSrvCapBytes = 256ull * 1024ull;
constexpr UINT64 kMaxRootSrvCapBytes = 256ull * 1024ull * 1024ull;
constexpr UINT64 kInitialStagingBlockBytes = 1024ull * 1024ull;
constexpr UINT64 kMaxStagingBlockBytes = 4ull * 1024ull * 1024ull;
constexpr UINT64 kDedicatedStagingThresholdBytes = 2ull * 1024ull * 1024ull;
constexpr size_t kShardCount = 64u;
static_assert((kShardCount & (kShardCount - 1u)) == 0u);
constexpr UINT64 kMaxRemapPagesPerRange = 4096ull;

std::atomic<UINT64> g_nextStreamingPoolRemapEpoch{1ull};

void OnUnifiedXcrdapiRangeWritten(uint64_t va, uint64_t byteSize) noexcept
{
    MarkDirectStorageDirtyRange(static_cast<UINT64>(va), static_cast<UINT64>(byteSize));
}

void OnUnifiedXcrdapiOverflow() noexcept
{
    // Arena refresh also uses per-slot RO guard proofs (not the buffer-only
    // DirectStorage tracker). Lost notifications must invalidate both paths.
    pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().DisarmAll();
    uma_refresh_detail::GetDirectStorageDirtyTracker().InvalidateAll();
}

bool NativeResourceIsInPlace(ID3D12Resource* nativeBuffer) noexcept
{
    UINT32 tag = 0u;
    UINT bytes = sizeof(tag);
    return SUCCEEDED(nativeBuffer->GetPrivateData(kScarlettInPlaceBufferGuid, &bytes, &tag)) &&
           bytes == sizeof(tag) && tag == kScarlettInPlaceBufferTag;
}

bool IsCpuWritableHeap(const D3D12_HEAP_PROPERTIES& heap) noexcept
{
    if (heap.Type == D3D12_HEAP_TYPE_UPLOAD || heap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD) {
        return true;
    }
    if (heap.Type == D3D12_HEAP_TYPE_CUSTOM &&
        (heap.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE ||
         heap.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK)) {
        return true;
    }
    return false;
}

UINT64 CombineHashWords(const UINT64* words, size_t count, size_t byteLen) noexcept
{
    UINT64 h = 0xCBF29CE484222325ull ^ static_cast<UINT64>(byteLen);
    h *= 0x100000001B3ull;
    for (size_t i = 0u; i < count; ++i) {
        h ^= words[i] + 0x9E3779B97F4A7C15ull + (h << 6u) + (h >> 2u);
        h *= 0x100000001B3ull;
    }
    h ^= (h >> 33u);
    h *= 0xFF51AFD7ED558CCDull;
    h ^= (h >> 33u);
    return h;
}

UINT64 ComputePage64kHashOnly(const std::byte* data, size_t pageLen, bool& outHasNonZero) noexcept
{
    outHasNonZero = false;
    if (pageLen == 0u) {
        return CombineHashWords(nullptr, 0u, 0u);
    }
    const size_t pieceCount = (pageLen + static_cast<size_t>(uma_refresh_detail::kPiece16kBytes - 1ull)) >> 14u;
    UINT64 pieceHashes[4]{};
    bool anyNonZero = false;
    for (size_t q = 0u; q < pieceCount && q < 4u; ++q) {
        const size_t pieceOff = q << 14u;
        const size_t pieceLen = (std::min)(static_cast<size_t>(uma_refresh_detail::kPiece16kBytes), pageLen - pieceOff);
        const size_t subCount = (pieceLen + 4095u) >> 12u;
        UINT64 subHashes[4]{};
        for (size_t s = 0u; s < subCount && s < 4u; ++s) {
            const size_t subOff = pieceOff + (s << 12u);
            const size_t subLen = (std::min)(size_t{4096u}, pageLen - subOff);
            bool subNz = false;
            subHashes[s] = uma_refresh_detail::HashAndProbePage(data + subOff, subLen, subNz);
            anyNonZero = anyNonZero || subNz;
        }
        pieceHashes[q] = CombineHashWords(subHashes, subCount, pieceLen);
    }
    outHasNonZero = anyNonZero;
    return CombineHashWords(pieceHashes, (std::min)(pieceCount, size_t{4u}), pageLen);
}

__declspec(noinline) bool HashAndProbeCpuDirectSeh(
    UINT64 cpuVa, size_t bytes, bool isLargePage, UINT64& outHash, bool& outHasNonZero) noexcept
{
    if (cpuVa < 0x10000ull || bytes > UINTPTR_MAX - cpuVa) {
        return false;
    }
    if (bytes == 0u) {
        outHash = isLargePage
            ? ComputePage64kHashOnly(nullptr, 0u, outHasNonZero)
            : uma_refresh_detail::HashAndProbePage(nullptr, 0u, outHasNonZero);
        return true;
    }
    __try {
        const auto* ptr = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(cpuVa));
        outHash = isLargePage
            ? ComputePage64kHashOnly(ptr, bytes, outHasNonZero)
            : uma_refresh_detail::HashAndProbePage(ptr, bytes, outHasNonZero);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

__declspec(noinline) bool ReadCpuDirectSehImpl(UINT64 cpuVa, std::byte* dst, size_t bytes) noexcept
{
    if (!dst || cpuVa < 0x10000ull || bytes > UINTPTR_MAX - cpuVa) {
        return false;
    }
    if (bytes == 0u) {
        return true;
    }
    return pc_compat::uma_upload_detail::CopyUmaBytesGuarded(
        reinterpret_cast<const void*>(static_cast<uintptr_t>(cpuVa)),
        dst,
        bytes);
}

UINT64 BufferElementBytesForFormat(DXGI_FORMAT fmt) noexcept
{
    const UINT64 common = pc_compat::GpuWrittenResourceTracker::EstimateFormatElementBytes(fmt);
    if (common != 0ull) {
        return common;
    }
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
        return 12ull;
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return 4ull;
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        return 2ull;
    default:
        return 0ull;
    }
}

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
struct alignas(64) BufferShard {
    SRWLOCK lock = SRWLOCK_INIT;
    std::unordered_map<const ID3D12Resource*, std::shared_ptr<uma_refresh_detail::BufferState>> entries;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

size_t ShardIndexFor(const ID3D12Resource* res) noexcept
{
    uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res)) >> 4u;
    x ^= x >> 33u;
    x *= 0xFF51AFD7ED558CCDull;
    x ^= x >> 33u;
    return static_cast<size_t>(x) & (kShardCount - 1u);
}

std::array<BufferShard, kShardCount>& GetBufferShards() noexcept
{
    static auto* s_shards = new std::array<BufferShard, kShardCount>();
    return *s_shards;
}

} // namespace

namespace uma_refresh_detail {

RefreshStatsAtomics g_stats{};
std::atomic<UINT64> g_resetEpoch{1ull};
std::atomic<UINT64> g_streamingPoolRemapEpoch{1ull};

void RefreshStatsAtomics::Reset() noexcept
{
    calls.store(0ull, std::memory_order_relaxed);
    uploadHeapSyncs.store(0ull, std::memory_order_relaxed);
    defaultHeapSyncs.store(0ull, std::memory_order_relaxed);
    uploadHeapBytes.store(0ull, std::memory_order_relaxed);
    defaultHeapBytes.store(0ull, std::memory_order_relaxed);
    writeWatchSkips.store(0ull, std::memory_order_relaxed);
    writeWatchDirty.store(0ull, std::memory_order_relaxed);
    hashSkips.store(0ull, std::memory_order_relaxed);
    memoSkips.store(0ull, std::memory_order_relaxed);
    gpuWrittenSkips.store(0ull, std::memory_order_relaxed);
    zeroPageSkips.store(0ull, std::memory_order_relaxed);
    gpuOnlySkips.store(0ull, std::memory_order_relaxed);
    roGuardCleanSkips.store(0ull, std::memory_order_relaxed);
    directStorageDirtyMarks.store(0ull, std::memory_order_relaxed);
    tableScans.store(0ull, std::memory_order_relaxed);
    tableBufferSrvsSeen.store(0ull, std::memory_order_relaxed);
    tableMemoHits.store(0ull, std::memory_order_relaxed);
    tableSrvDedup.store(0ull, std::memory_order_relaxed);
    tableRefreshSpans.store(0ull, std::memory_order_relaxed);
    bindlessHeapScans.store(0ull, std::memory_order_relaxed);
    bindlessBufferSrvsSeen.store(0ull, std::memory_order_relaxed);
    errors.store(0ull, std::memory_order_relaxed);
    subPieceDiffUploads.store(0ull, std::memory_order_relaxed);
    subPieceSavedBytes.store(0ull, std::memory_order_relaxed);
    lazyLandDeferred.store(0ull, std::memory_order_relaxed);
    lazyLandedBuffers.store(0ull, std::memory_order_relaxed);
    tableLayer1Hits.store(0ull, std::memory_order_relaxed);
    tablePartialSpanSkips.store(0ull, std::memory_order_relaxed);
    sharedLockHits.store(0ull, std::memory_order_relaxed);
    hashHotSubPages.store(0ull, std::memory_order_relaxed);
    hashHotSubNoRoPages.store(0ull, std::memory_order_relaxed);
    hashHotSubArmFailPages.store(0ull, std::memory_order_relaxed);
    hashHotSubStreamPages.store(0ull, std::memory_order_relaxed);
    hashFullNonStreamPages.store(0ull, std::memory_order_relaxed);
    hashFullNonStreamNoRoPages.store(0ull, std::memory_order_relaxed);
    hashFullNonStreamArmFailPages.store(0ull, std::memory_order_relaxed);
    hashFullNonStreamCooldownPages.store(0ull, std::memory_order_relaxed);
    hashFullStreamPages.store(0ull, std::memory_order_relaxed);
    hashPartialGpuPages.store(0ull, std::memory_order_relaxed);
    hashBackedOffRoPages.store(0ull, std::memory_order_relaxed);
    profTblScanTicks.store(0ull, std::memory_order_relaxed);
    profRangeMemoTicks.store(0ull, std::memory_order_relaxed);
    profRangeLockTicks.store(0ull, std::memory_order_relaxed);
    profRangeSharedTicks.store(0ull, std::memory_order_relaxed);
    profRangeCleanTicks.store(0ull, std::memory_order_relaxed);
    profRangeWwTicks.store(0ull, std::memory_order_relaxed);
    profRangeLoopTicks.store(0ull, std::memory_order_relaxed);
    profRangeHashTicks.store(0ull, std::memory_order_relaxed);
    profRangeUploadTicks.store(0ull, std::memory_order_relaxed);
    profExclCalls.store(0ull, std::memory_order_relaxed);
    profWwCalls.store(0ull, std::memory_order_relaxed);
    profRoArmCalls.store(0ull, std::memory_order_relaxed);
    profRoLoopCleanPages.store(0ull, std::memory_order_relaxed);
    profRevalCalls.store(0ull, std::memory_order_relaxed);
    profTableMemoStores.store(0ull, std::memory_order_relaxed);
    profTableMemoSpanOvf.store(0ull, std::memory_order_relaxed);
}

void DirectStorageDirtyTracker::RecordRecentRange(
    UINT64 epoch,
    UINT64 firstPage,
    UINT64 lastPage,
    UINT64 altFirstPage,
    UINT64 altLastPage) noexcept
{
    if (epoch == 0ull) {
        return;
    }
    auto& slot = recent[static_cast<size_t>(epoch & (kRecentRingSize - 1u))];
    slot.seq.store((epoch << 1u) | 1ull);
    slot.firstPage.store(firstPage);
    slot.lastPage.store(lastPage);
    slot.altFirstPage.store(altFirstPage);
    slot.altLastPage.store(altLastPage);
    slot.seq.store(epoch << 1u);
}

void DirectStorageDirtyTracker::RecordNonStreamingRecentRange(
    UINT64 nsEpoch,
    UINT64 firstPage,
    UINT64 lastPage,
    UINT64 altFirstPage,
    UINT64 altLastPage) noexcept
{
    if (nsEpoch == 0ull) {
        return;
    }
    auto& slot = nonStreamRecent[static_cast<size_t>(nsEpoch & (kNonStreamRingSize - 1u))];
    slot.seq.store((nsEpoch << 1u) | 1ull);
    slot.firstPage.store(firstPage);
    slot.lastPage.store(lastPage);
    slot.altFirstPage.store(altFirstPage);
    slot.altLastPage.store(altLastPage);
    slot.seq.store(nsEpoch << 1u);
}

bool DirectStorageDirtyTracker::HasExactPageOverlapSinceGlobal(
    UINT64 sinceGlobalEpoch,
    UINT64 queryFirstPage,
    UINT64 queryLastPage) const noexcept
{
    if (queryFirstPage < 0x10000ull || queryFirstPage > queryLastPage) {
        return true;
    }
    const UINT64 spanPages = ((queryLastPage - queryFirstPage) >> 16u) + 1ull;
    if (spanPages > kMaxExactFallbackPages) {
        return true;
    }
    for (UINT64 page = queryFirstPage; ; ) {
        if (QueryPageEpoch(page) > sinceGlobalEpoch) {
            return true;
        }
        const UINT64 cpuAlias = pc_compat::TranslateScarlettUmaAlias(page);
        if (cpuAlias >= 0x10000ull) {
            const UINT64 aliasPage = cpuAlias & ~(kTitlePageBytes - 1ull);
            if (aliasPage != page && QueryPageEpoch(aliasPage) > sinceGlobalEpoch) {
                return true;
            }
        }
        if (page >= queryLastPage || page > UINT64_MAX - kTitlePageBytes) {
            break;
        }
        page += kTitlePageBytes;
    }
    return false;
}

bool DirectStorageDirtyTracker::HasRangeOverlapSince(
    UINT64 sinceEpoch,
    UINT64 curEpoch,
    UINT64 queryFirstPage,
    UINT64 queryLastPage) const noexcept
{
    if (curEpoch <= sinceEpoch) {
        return false;
    }
    if (queryFirstPage > queryLastPage) {
        return true;
    }
    if (bulkEpoch.load(std::memory_order_acquire) > sinceEpoch) {
        return true;
    }
    if ((curEpoch - sinceEpoch) > kRecentRingSize) {
        return HasExactPageOverlapSinceGlobal(sinceEpoch, queryFirstPage, queryLastPage);
    }
    for (UINT64 e = sinceEpoch + 1ull; e <= curEpoch; ++e) {
        const auto& slot = recent[static_cast<size_t>(e & (kRecentRingSize - 1u))];
        const UINT64 expected = (e << 1u);
        const UINT64 s1 = slot.seq.load();
        if (s1 != expected) {
            return HasExactPageOverlapSinceGlobal(sinceEpoch, queryFirstPage, queryLastPage);
        }
        const UINT64 f0 = slot.firstPage.load();
        const UINT64 l0 = slot.lastPage.load();
        const UINT64 f1 = slot.altFirstPage.load();
        const UINT64 l1 = slot.altLastPage.load();
        if (slot.seq.load() != s1) {
            return HasExactPageOverlapSinceGlobal(sinceEpoch, queryFirstPage, queryLastPage);
        }
        if (f0 <= l0 && !(queryLastPage < f0 || queryFirstPage > l0)) {
            return true;
        }
        if (f1 != 0ull && f1 <= l1 && !(queryLastPage < f1 || queryFirstPage > l1)) {
            return true;
        }
    }
    return false;
}

bool DirectStorageDirtyTracker::HasNonStreamingRangeOverlapSince(
    UINT64 sinceNsEpoch,
    UINT64 curNsEpoch,
    UINT64 sinceGlobalEpoch,
    UINT64 queryFirstPage,
    UINT64 queryLastPage) const noexcept
{
    if (curNsEpoch <= sinceNsEpoch) {
        return false;
    }
    if (queryFirstPage > queryLastPage) {
        return true;
    }
    if (bulkEpoch.load(std::memory_order_acquire) > sinceGlobalEpoch) {
        return true;
    }
    // The two epoch domains can be sampled at different times. If their
    // bounded history is unavailable, a global page epoch is not proof of
    // non-streaming cleanliness.
    if ((curNsEpoch - sinceNsEpoch) > kNonStreamRingSize) {
        return true;
    }
    for (UINT64 e = sinceNsEpoch + 1ull; e <= curNsEpoch; ++e) {
        const auto& slot = nonStreamRecent[static_cast<size_t>(e & (kNonStreamRingSize - 1u))];
        const UINT64 expected = (e << 1u);
        const UINT64 s1 = slot.seq.load();
        if (s1 != expected) {
            return true;
        }
        const UINT64 f0 = slot.firstPage.load();
        const UINT64 l0 = slot.lastPage.load();
        const UINT64 f1 = slot.altFirstPage.load();
        const UINT64 l1 = slot.altLastPage.load();
        if (slot.seq.load() != s1) {
            return true;
        }
        if (f0 <= l0 && !(queryLastPage < f0 || queryFirstPage > l0)) {
            return true;
        }
        if (f1 != 0ull && f1 <= l1 && !(queryLastPage < f1 || queryFirstPage > l1)) {
            return true;
        }
    }
    return false;
}

void DirectStorageDirtyTracker::PublishEpoch(UINT64 epoch) noexcept
{
    UINT64 cur = globalSeq.load(std::memory_order_relaxed);
    while (cur < epoch &&
           !globalSeq.compare_exchange_weak(cur, epoch, std::memory_order_release, std::memory_order_relaxed)) {
    }
}

void DirectStorageDirtyTracker::PublishNonStreamingEpoch(UINT64 epoch) noexcept
{
    UINT64 cur = nonStreamingSeq.load(std::memory_order_relaxed);
    while (cur < epoch &&
           !nonStreamingSeq.compare_exchange_weak(cur, epoch, std::memory_order_release, std::memory_order_relaxed)) {
    }
}

void DirectStorageDirtyTracker::InvalidateAll() noexcept
{
    AcquireSRWLockExclusive(&publicationLock);
    const UINT64 epoch = nextEpoch.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    const UINT64 nsEpoch = nonStreamNextEpoch.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    bulkEpoch.store(epoch, std::memory_order_release);
    RecordRecentRange(epoch, 0ull, UINT64_MAX, 0ull, 0ull);
    RecordNonStreamingRecentRange(nsEpoch, 0ull, UINT64_MAX, 0ull, 0ull);
    PublishEpoch(epoch);
    PublishNonStreamingEpoch(nsEpoch);
    ReleaseSRWLockExclusive(&publicationLock);
}

UINT64 DirectStorageDirtyTracker::HashKey(UINT64 pageKey) noexcept
{
    UINT64 x = (pageKey >> 16u) + 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30u)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27u)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31u);
}

void DirectStorageDirtyTracker::MarkPage(UINT64 pageKey, UINT64 epoch) noexcept
{
    if (pageKey < 0x10000ull) {
        return;
    }
    const UINT64 h = HashKey(pageKey);
    const size_t bitIdx = static_cast<size_t>(h & ((kDsBloomWords * 64u) - 1u));
    bloom[bitIdx >> 6u].fetch_or(1ull << (bitIdx & 63u), std::memory_order_release);

    auto& shard = shards[static_cast<size_t>((h >> 12u) & (kDsDirtyShardCount - 1u))];
    AcquireSRWLockExclusive(&shard.lock);
    try {
        auto& dst = shard.pageEpochs[pageKey];
        if (epoch > dst) {
            dst = epoch;
        }
    } catch (...) {
        // An allocation failure must not silently turn a dirty page clean.
        UINT64 previous = bulkEpoch.load(std::memory_order_relaxed);
        while (previous < epoch && !bulkEpoch.compare_exchange_weak(
            previous, epoch, std::memory_order_release, std::memory_order_relaxed)) {}
    }
    ReleaseSRWLockExclusive(&shard.lock);
}

UINT64 DirectStorageDirtyTracker::QueryPageEpoch(UINT64 pageKey) const noexcept
{
    if (pageKey < 0x10000ull || globalSeq.load(std::memory_order_acquire) == 0ull) {
        return 0ull;
    }
    const UINT64 bulk = bulkEpoch.load(std::memory_order_acquire);
    const UINT64 h = HashKey(pageKey);
    const size_t bitIdx = static_cast<size_t>(h & ((kDsBloomWords * 64u) - 1u));
    if ((bloom[bitIdx >> 6u].load(std::memory_order_acquire) & (1ull << (bitIdx & 63u))) == 0ull) {
        return bulk;
    }
    auto& shard = const_cast<DirectStorageDirtyShard&>(
        shards[static_cast<size_t>((h >> 12u) & (kDsDirtyShardCount - 1u))]);
    AcquireSRWLockShared(&shard.lock);
    UINT64 epoch = 0ull;
    if (const auto it = shard.pageEpochs.find(pageKey); it != shard.pageEpochs.end()) {
        epoch = it->second;
    }
    ReleaseSRWLockShared(&shard.lock);
    return (std::max)(epoch, bulk);
}

void DirectStorageDirtyTracker::Reset() noexcept
{
    for (auto& shard : shards) {
        AcquireSRWLockExclusive(&shard.lock);
        shard.pageEpochs.clear();
        ReleaseSRWLockExclusive(&shard.lock);
    }
    for (auto& w : bloom) {
        w.store(0ull, std::memory_order_relaxed);
    }
    for (auto& r : recent) {
        r.seq.store(0ull, std::memory_order_relaxed);
        r.firstPage = 0ull;
        r.lastPage = 0ull;
        r.altFirstPage = 0ull;
        r.altLastPage = 0ull;
    }
    for (auto& r : nonStreamRecent) {
        r.seq.store(0ull, std::memory_order_relaxed);
        r.firstPage = 0ull;
        r.lastPage = 0ull;
        r.altFirstPage = 0ull;
        r.altLastPage = 0ull;
    }
    bulkEpoch.store(0ull, std::memory_order_relaxed);
    nextEpoch.store(0ull, std::memory_order_relaxed);
    nonStreamNextEpoch.store(0ull, std::memory_order_relaxed);
    globalSeq.store(0ull, std::memory_order_release);
    nonStreamingSeq.store(0ull, std::memory_order_release);
}

DirectStorageDirtyTracker& GetDirectStorageDirtyTracker() noexcept
{
    static auto* s_tracker = new DirectStorageDirtyTracker();
    return *s_tracker;
}

void StreamingRemapTracker::RecordRecentRemap(UINT64 epoch, UINT64 firstPage, UINT64 lastPage) noexcept
{
    if (epoch == 0ull) {
        return;
    }
    auto& slot = recent[static_cast<size_t>(epoch & (kRecentRingSize - 1u))];
    slot.seq.store((epoch << 1u) | 1ull);
    slot.firstPage.store(firstPage);
    slot.lastPage.store(lastPage);
    slot.seq.store(epoch << 1u);
}

bool StreamingRemapTracker::HasExactRemapOverlapSince(
    UINT64 sinceEpoch,
    UINT64 queryFirstPage,
    UINT64 queryLastPage) const noexcept
{
    if (queryFirstPage < 0x10000ull || queryFirstPage > queryLastPage) {
        return true;
    }
    const UINT64 spanPages = ((queryLastPage - queryFirstPage) >> 16u) + 1ull;
    if (spanPages > kMaxExactFallbackPages) {
        return true;
    }
    for (UINT64 page = queryFirstPage; ; ) {
        if (pages.QueryPageEpoch(page) > sinceEpoch) {
            return true;
        }
        if (page >= queryLastPage || page > UINT64_MAX - kTitlePageBytes) {
            break;
        }
        page += kTitlePageBytes;
    }
    return false;
}

bool StreamingRemapTracker::HasRangeOverlapSince(
    UINT64 sinceEpoch,
    UINT64 curEpoch,
    UINT64 queryFirstPage,
    UINT64 queryLastPage) const noexcept
{
    if (curEpoch <= sinceEpoch) {
        return false;
    }
    if (bulkEpoch.load(std::memory_order_acquire) > sinceEpoch) {
        return true;
    }
    if (queryFirstPage > queryLastPage) {
        return true;
    }
    if ((curEpoch - sinceEpoch) > kRecentRingSize) {
        return HasExactRemapOverlapSince(sinceEpoch, queryFirstPage, queryLastPage);
    }
    for (UINT64 e = sinceEpoch + 1ull; e <= curEpoch; ++e) {
        const auto& slot = recent[static_cast<size_t>(e & (kRecentRingSize - 1u))];
        const UINT64 expected = (e << 1u);
        const UINT64 s1 = slot.seq.load();
        if (s1 != expected) {
            return HasExactRemapOverlapSince(sinceEpoch, queryFirstPage, queryLastPage);
        }
        const UINT64 f0 = slot.firstPage.load();
        const UINT64 l0 = slot.lastPage.load();
        if (slot.seq.load() != s1) {
            return HasExactRemapOverlapSince(sinceEpoch, queryFirstPage, queryLastPage);
        }
        if (f0 <= l0 && !(queryLastPage < f0 || queryFirstPage > l0)) {
            return true;
        }
    }
    return false;
}

void StreamingRemapTracker::MarkRanges(const std::pair<UINT64, UINT64>* ranges, size_t count, UINT64 epoch) noexcept
{
    if (!ranges || count == 0u) {
        return;
    }
    UINT64 minCanon = UINT64_MAX;
    UINT64 maxCanon = 0ull;
    UINT64 totalPages = 0ull;
    for (size_t i = 0u; i < count; ++i) {
        const UINT64 startVa = ranges[i].first;
        const UINT64 endVa = ranges[i].second;
        if (startVa >= endVa || endVa <= 0x10000ull) {
            continue;
        }
        const UINT64 clampedStart = (startVa < 0x10000ull) ? 0x10000ull : startVa;
        const UINT64 firstPage = clampedStart & ~(kTitlePageBytes - 1ull);
        const UINT64 lastPage = (endVa - 1ull) & ~(kTitlePageBytes - 1ull);
        const UINT64 spanPages = ((lastPage - firstPage) >> 16u) + 1ull;
        if (spanPages > kMaxRemapPagesPerRange || totalPages + spanPages > kMaxRemapPagesPerRange) {
            MarkBulk(epoch);
            return;
        }
        totalPages += spanPages;
        for (UINT64 page = firstPage; ; ) {
            const UINT64 canonicalKey = pc_compat::CanonicalizeStreamingPageAddress(page);
            pages.MarkPage(canonicalKey, epoch);
            if (canonicalKey < minCanon) {
                minCanon = canonicalKey;
            }
            if (canonicalKey > maxCanon) {
                maxCanon = canonicalKey;
            }
            if (page >= lastPage || page > UINT64_MAX - kTitlePageBytes) {
                break;
            }
            page += kTitlePageBytes;
        }
    }
    if (minCanon <= maxCanon) {
        RecordRecentRemap(epoch, minCanon, maxCanon);
    } else {
        RecordRecentRemap(epoch, 1ull, 0ull);
    }
    pages.PublishEpoch(epoch);
}

void StreamingRemapTracker::MarkBulk(UINT64 epoch) noexcept
{
    RecordRecentRemap(epoch, 0ull, UINT64_MAX);
    UINT64 cur = bulkEpoch.load(std::memory_order_relaxed);
    while (cur < epoch &&
           !bulkEpoch.compare_exchange_weak(cur, epoch, std::memory_order_release, std::memory_order_relaxed)) {
    }
}

UINT64 StreamingRemapTracker::QueryPageEpoch(UINT64 canonicalPageKey) const noexcept
{
    const UINT64 bulk = bulkEpoch.load(std::memory_order_acquire);
    const UINT64 exact = pages.QueryPageEpoch(canonicalPageKey);
    return (bulk > exact) ? bulk : exact;
}

void StreamingRemapTracker::Reset() noexcept
{
    pages.Reset();
    for (auto& r : recent) {
        r.seq.store(0ull, std::memory_order_relaxed);
        r.firstPage = 0ull;
        r.lastPage = 0ull;
    }
    bulkEpoch.store(0ull, std::memory_order_release);
}

StreamingRemapTracker& GetStreamingRemapTracker() noexcept
{
    static auto* s_remapTracker = new StreamingRemapTracker();
    return *s_remapTracker;
}

void RoDisarmTracker::RecordRange(
    UINT64 firstPage, UINT64 lastPage, UINT64 altFirstPage, UINT64 altLastPage) noexcept
{
    if (firstPage > lastPage) {
        return;
    }
    AcquireSRWLockExclusive(&publicationLock);
    const UINT64 epoch = nextEpoch.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    auto& slot = recent[static_cast<size_t>(epoch & (kRecentRingSize - 1u))];
    slot.seq.store((epoch << 1u) | 1ull);
    slot.firstPage.store(firstPage);
    slot.lastPage.store(lastPage);
    slot.altFirstPage.store(altFirstPage);
    slot.altLastPage.store(altLastPage);
    slot.seq.store(epoch << 1u);
    UINT64 cur = globalSeq.load(std::memory_order_relaxed);
    while (cur < epoch &&
           !globalSeq.compare_exchange_weak(cur, epoch, std::memory_order_release, std::memory_order_relaxed)) {
    }
    ReleaseSRWLockExclusive(&publicationLock);
}

void RoDisarmTracker::RecordRanges(const std::pair<UINT64, UINT64>* ranges, size_t count) noexcept
{
    if (!ranges || count == 0u) {
        return;
    }
    UINT64 minCanon = UINT64_MAX;
    UINT64 maxCanon = 0ull;
    UINT64 minAlt = UINT64_MAX;
    UINT64 maxAlt = 0ull;
    for (size_t i = 0u; i < count; ++i) {
        const UINT64 startVa = ranges[i].first;
        const UINT64 endVa = ranges[i].second;
        if (startVa >= endVa || endVa <= 0x10000ull) {
            continue;
        }
        const UINT64 clampedStart = (startVa < 0x10000ull) ? 0x10000ull : startVa;
        const UINT64 spanBytes = endVa - clampedStart;
        UINT64 cFirst = 0ull;
        UINT64 cLast = UINT64_MAX;
        CanonicalizeTitleRangePages(clampedStart, spanBytes, cFirst, cLast);
        if (cFirst < minCanon) {
            minCanon = cFirst;
        }
        if (cLast > maxCanon) {
            maxCanon = cLast;
        }
        const UINT64 rawFirst = clampedStart & ~(kTitlePageBytes - 1ull);
        const UINT64 rawLast = (endVa - 1ull) & ~(kTitlePageBytes - 1ull);
        const UINT64 aliasFirst = pc_compat::TranslateScarlettUmaAlias(rawFirst);
        const UINT64 aliasLast = (rawLast == rawFirst)
            ? aliasFirst
            : pc_compat::TranslateScarlettUmaAlias(rawLast);
        const UINT64 aliasFirstPage = (aliasFirst >= 0x10000ull) ? (aliasFirst & ~(kTitlePageBytes - 1ull)) : 0ull;
        const UINT64 aliasLastPage = (aliasLast >= 0x10000ull) ? (aliasLast & ~(kTitlePageBytes - 1ull)) : 0ull;
        if (rawFirst != rawLast &&
            !pc_compat::IsAddressInStreamingPagePool(clampedStart, spanBytes) &&
            (aliasFirstPage - rawFirst) != (aliasLastPage - rawLast)) {
            // Non-linear alias mapping across a multi-page non-streaming range: stay conservative.
            RecordBulk();
            return;
        }
        if (aliasFirstPage >= 0x10000ull && aliasFirstPage != cFirst) {
            if (aliasFirstPage < minAlt) {
                minAlt = aliasFirstPage;
            }
            if (aliasFirstPage > maxAlt) {
                maxAlt = aliasFirstPage;
            }
        }
        if (aliasLastPage >= 0x10000ull && aliasLastPage != cLast) {
            if (aliasLastPage < minAlt) {
                minAlt = aliasLastPage;
            }
            if (aliasLastPage > maxAlt) {
                maxAlt = aliasLastPage;
            }
        }
    }
    if (minCanon <= maxCanon) {
        RecordRange(
            minCanon, maxCanon,
            (minAlt <= maxAlt) ? minAlt : 0ull,
            (minAlt <= maxAlt) ? maxAlt : 0ull);
    }
}

void RoDisarmTracker::RecordBulk() noexcept
{
    AcquireSRWLockExclusive(&publicationLock);
    const UINT64 epoch = nextEpoch.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    bulkEpoch.store(epoch, std::memory_order_release);
    auto& slot = recent[static_cast<size_t>(epoch & (kRecentRingSize - 1u))];
    slot.seq.store((epoch << 1u) | 1ull);
    slot.firstPage.store(0ull);
    slot.lastPage.store(UINT64_MAX);
    slot.altFirstPage.store(0ull);
    slot.altLastPage.store(0ull);
    slot.seq.store(epoch << 1u);
    UINT64 cur = globalSeq.load(std::memory_order_relaxed);
    while (cur < epoch &&
           !globalSeq.compare_exchange_weak(cur, epoch, std::memory_order_release, std::memory_order_relaxed)) {
    }
    ReleaseSRWLockExclusive(&publicationLock);
}

bool RoDisarmTracker::HasRangeOverlapSince(
    UINT64 sinceSeq,
    UINT64 curSeq,
    UINT64 queryFirstPage,
    UINT64 queryLastPage) const noexcept
{
    if (curSeq <= sinceSeq) {
        return false;
    }
    if (queryFirstPage > queryLastPage) {
        return true;
    }
    if (bulkEpoch.load(std::memory_order_acquire) > sinceSeq) {
        return true;
    }
    if ((curSeq - sinceSeq) > kRecentRingSize) {
        return true;
    }
    for (UINT64 e = sinceSeq + 1ull; e <= curSeq; ++e) {
        const auto& slot = recent[static_cast<size_t>(e & (kRecentRingSize - 1u))];
        const UINT64 expected = (e << 1u);
        const UINT64 s1 = slot.seq.load();
        if (s1 != expected) {
            return true;
        }
        const UINT64 f0 = slot.firstPage.load();
        const UINT64 l0 = slot.lastPage.load();
        const UINT64 f1 = slot.altFirstPage.load();
        const UINT64 l1 = slot.altLastPage.load();
        if (slot.seq.load() != s1) {
            return true;
        }
        if (f0 <= l0 && !(queryLastPage < f0 || queryFirstPage > l0)) {
            return true;
        }
        if (f1 != 0ull && f1 <= l1 && !(queryLastPage < f1 || queryFirstPage > l1)) {
            return true;
        }
    }
    return false;
}

void RoDisarmTracker::Reset() noexcept
{
    AcquireSRWLockExclusive(&publicationLock);
    for (auto& r : recent) {
        r.seq.store(0ull, std::memory_order_relaxed);
        r.firstPage.store(0ull, std::memory_order_relaxed);
        r.lastPage.store(0ull, std::memory_order_relaxed);
        r.altFirstPage.store(0ull, std::memory_order_relaxed);
        r.altLastPage.store(0ull, std::memory_order_relaxed);
    }
    bulkEpoch.store(0ull, std::memory_order_relaxed);
    nextEpoch.store(0ull, std::memory_order_relaxed);
    globalSeq.store(0ull, std::memory_order_release);
    ReleaseSRWLockExclusive(&publicationLock);
}

RoDisarmTracker& GetRoDisarmTracker() noexcept
{
    static auto* s_roDisarmTracker = new RoDisarmTracker();
    return *s_roDisarmTracker;
}

void EnsureDirectStorageNotifyConnected() noexcept
{
    static std::atomic<bool> s_extraRegistered{false};
    auto& tracker = pc_compat::srv_backing::XcrdapiDirtyRangeTracker::Instance();
    if (s_extraRegistered.load(std::memory_order_acquire) && tracker.IsCallbackConnected()) {
        return;
    }
    if (!s_extraRegistered.load(std::memory_order_acquire)) {
        tracker.RegisterExtraListeners(&OnUnifiedXcrdapiRangeWritten, &OnUnifiedXcrdapiOverflow);
        s_extraRegistered.store(true, std::memory_order_release);
    }
    static_cast<void>(tracker.DrainThrottled(false));
}

pc_compat::ScarlettWriteWatchJournal& GetWriteWatchJournal() noexcept
{
    return pc_compat::ScarlettWriteWatchJournal::SharedInstance();
}

UINT64 QueryXMemMappingGenerationFast() noexcept
{
    return cmdlist3d::uma_internal::QueryXMemMappingGeneration();
}

// Use the shared range resolver for both contiguous and mixed direct/peer
// mappings. Never translate a guest VA and then resolve the resulting VA again.
bool ReadTitleUmaRange(UINT64 titleVa, std::byte* dst, size_t bytes) noexcept
{
    return pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(titleVa, dst, bytes);
}

// WriteWatch requires a single contiguous CPU view. The shared probe
// validates the complete range instead of walking every title page.
bool ResolveContiguousCpuRange(UINT64 titleStart, UINT64 bytes, UINT64& outCpuStart) noexcept
{
    outCpuStart = 0ull;
    return bytes && bytes <= SIZE_MAX &&
        pc_compat::uma_upload::FastIsUmaRangeReadableZeroExcept(
            titleStart, static_cast<size_t>(bytes), &outCpuStart);
}

// Single-pass 64-bit hash and non-zero probe over a page buffer.
UINT64 HashAndProbePage(const std::byte* data, size_t bytes, bool& outHasNonZero) noexcept
{
    UINT64 h0 = 0xCBF29CE484222325ull ^ static_cast<UINT64>(bytes);
    UINT64 h1 = 0x9E3779B97F4A7C15ull ^ static_cast<UINT64>(bytes);
    UINT64 h2 = 0x517CC1B727220A95ull ^ static_cast<UINT64>(bytes);
    UINT64 h3 = 0x94D049BB133111EBull ^ static_cast<UINT64>(bytes);
    UINT64 orAccum = 0ull;
    size_t offset = 0u;
#if defined(_M_X64) || defined(__x86_64__)
    __m128i vOr = _mm_setzero_si128();
    pc_compat::uma_upload_detail::ForEachWcStreamBlock(
        data,
        bytes,
        [&](SIZE_T /*blockOff*/, __m128i v0, __m128i v1, __m128i v2, __m128i v3) noexcept {
            vOr = _mm_or_si128(vOr, _mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3)));
            h0 = _mm_crc32_u64(h0, static_cast<UINT64>(_mm_cvtsi128_si64(v0)));
            h1 = _mm_crc32_u64(h1, static_cast<UINT64>(_mm_extract_epi64(v0, 1)));
            h2 = _mm_crc32_u64(h2, static_cast<UINT64>(_mm_cvtsi128_si64(v1)));
            h3 = _mm_crc32_u64(h3, static_cast<UINT64>(_mm_extract_epi64(v1, 1)));
            h0 = _mm_crc32_u64(h0, static_cast<UINT64>(_mm_cvtsi128_si64(v2)));
            h1 = _mm_crc32_u64(h1, static_cast<UINT64>(_mm_extract_epi64(v2, 1)));
            h2 = _mm_crc32_u64(h2, static_cast<UINT64>(_mm_cvtsi128_si64(v3)));
            h3 = _mm_crc32_u64(h3, static_cast<UINT64>(_mm_extract_epi64(v3, 1)));
            offset += 64u;
        },
        [&](SIZE_T /*blockOff*/, __m128i v0, __m128i v1) noexcept {
            vOr = _mm_or_si128(vOr, _mm_or_si128(v0, v1));
            h0 = _mm_crc32_u64(h0, static_cast<UINT64>(_mm_cvtsi128_si64(v0)));
            h1 = _mm_crc32_u64(h1, static_cast<UINT64>(_mm_extract_epi64(v0, 1)));
            h2 = _mm_crc32_u64(h2, static_cast<UINT64>(_mm_cvtsi128_si64(v1)));
            h3 = _mm_crc32_u64(h3, static_cast<UINT64>(_mm_extract_epi64(v1, 1)));
            offset += 32u;
        },
        [&](const std::byte* /*tailPtr*/, SIZE_T tailOff, SIZE_T /*tailBytes*/) noexcept {
            offset = tailOff;
        });
    orAccum |= static_cast<UINT64>(_mm_cvtsi128_si64(vOr)) |
               static_cast<UINT64>(_mm_extract_epi64(vOr, 1));
    for (; bytes - offset >= 32u; offset += 32u) {
        UINT64 w0 = 0ull;
        UINT64 w1 = 0ull;
        UINT64 w2 = 0ull;
        UINT64 w3 = 0ull;
        std::memcpy(&w0, data + offset, sizeof(w0));
        std::memcpy(&w1, data + offset + 8u, sizeof(w1));
        std::memcpy(&w2, data + offset + 16u, sizeof(w2));
        std::memcpy(&w3, data + offset + 24u, sizeof(w3));
        orAccum |= (w0 | w1 | w2 | w3);
        h0 = _mm_crc32_u64(h0, w0);
        h1 = _mm_crc32_u64(h1, w1);
        h2 = _mm_crc32_u64(h2, w2);
        h3 = _mm_crc32_u64(h3, w3);
    }
#else
    for (; bytes - offset >= 32u; offset += 32u) {
        UINT64 w0 = 0ull;
        UINT64 w1 = 0ull;
        UINT64 w2 = 0ull;
        UINT64 w3 = 0ull;
        std::memcpy(&w0, data + offset, sizeof(w0));
        std::memcpy(&w1, data + offset + 8u, sizeof(w1));
        std::memcpy(&w2, data + offset + 16u, sizeof(w2));
        std::memcpy(&w3, data + offset + 24u, sizeof(w3));
        orAccum |= (w0 | w1 | w2 | w3);
        h0 = (h0 ^ w0) * 0x100000001B3ull;
        h1 = (h1 ^ w1) * 0x100000001B3ull;
        h2 = (h2 ^ w2) * 0x100000001B3ull;
        h3 = (h3 ^ w3) * 0x100000001B3ull;
    }
#endif
    UINT64 h = h0 ^
               ((h1 << 13u) | (h1 >> 51u)) ^
               ((h2 << 29u) | (h2 >> 35u)) ^
               ((h3 << 47u) | (h3 >> 17u));
    for (; bytes - offset >= sizeof(UINT64); offset += sizeof(UINT64)) {
        UINT64 word = 0ull;
        std::memcpy(&word, data + offset, sizeof(word));
        orAccum |= word;
        h ^= word;
        h *= 0x100000001B3ull;
        h ^= (h >> 32u);
    }
    for (; offset < bytes; ++offset) {
        const UINT64 b = static_cast<UINT64>(std::to_integer<uint8_t>(data[offset]));
        orAccum |= b;
        h ^= b;
        h *= 0x100000001B3ull;
    }
    h ^= (h >> 33u);
    h *= 0xFF51AFD7ED558CCDull;
    h ^= (h >> 33u);
    outHasNonZero = (orAccum != 0ull);
    return h;
}

void ComputePage64kHashes(const std::byte* pageData, size_t pageLen, Page64kHashes& out) noexcept
{
    out.pieceHashes.fill(0ull);
    out.subHashes.fill(0ull);
    out.hasNonZero = false;
    if (!pageData || pageLen == 0u) {
        out.pageHash = CombineHashWords(nullptr, 0u, 0u);
        return;
    }
    const size_t pieceCount = (pageLen + static_cast<size_t>(kPiece16kBytes - 1ull)) >> 14u;
    bool anyNonZero = false;
    for (size_t q = 0u; q < pieceCount && q < 4u; ++q) {
        const size_t pieceOff = q << 14u;
        const size_t pieceLen = (std::min)(static_cast<size_t>(kPiece16kBytes), pageLen - pieceOff);
        const size_t subCount = (pieceLen + 4095u) >> 12u;
        for (size_t s = 0u; s < subCount && s < 4u; ++s) {
            const size_t globalSub = (q << 2u) + s;
            const size_t subOff = pieceOff + (s << 12u);
            const size_t subLen = (std::min)(size_t{4096u}, pageLen - subOff);
            bool subNz = false;
            out.subHashes[globalSub] = HashAndProbePage(pageData + subOff, subLen, subNz);
            anyNonZero = anyNonZero || subNz;
        }
        out.pieceHashes[q] = CombineHashWords(&out.subHashes[q << 2u], subCount, pieceLen);
    }
    out.hasNonZero = anyNonZero;
    out.pageHash = CombineHashWords(out.pieceHashes.data(), (std::min)(pieceCount, size_t{4u}), pageLen);
}

// Zero-copy in-place hash when [titleVa, titleVa + bytes) stays inside one 64 KiB title page;
// falls back to ReadTitleUmaRange + HashAndProbePage when crossing a 64 KiB alias boundary.
bool HashAndProbeTitleUmaPage(
    UINT64 titleVa,
    std::byte* scratchBuf,
    size_t bytes,
    UINT64& outHash,
    bool& outHasNonZero,
    bool& outCopiedToScratch,
    bool isLargePage,
    UINT64 knownCpuVa,
    bool* outKnownCpuFailed) noexcept
{
    outCopiedToScratch = false;
    if (outKnownCpuFailed) {
        *outKnownCpuFailed = false;
    }
    if (knownCpuVa >= 0x10000ull) {
        if (HashAndProbeCpuDirectSeh(knownCpuVa, bytes, isLargePage, outHash, outHasNonZero)) {
            return true;
        }
        if (outKnownCpuFailed) {
            *outKnownCpuFailed = true;
        }
    }
    if (titleVa < 0x10000ull || bytes > UINTPTR_MAX - titleVa) {
        return false;
    }
    const size_t pageRemain = static_cast<size_t>(kTitlePageBytes - (titleVa % kTitlePageBytes));
    if (bytes <= pageRemain) {
        UINT64 cpuVa = 0;
        if (!pc_compat::uma_upload::FastIsUmaRangeReadableZeroExcept(titleVa, bytes, &cpuVa)) {
            return false;
        }
        return HashAndProbeCpuDirectSeh(cpuVa, bytes, isLargePage, outHash, outHasNonZero);
    }
    if (!scratchBuf || !ReadTitleUmaRange(titleVa, scratchBuf, bytes)) {
        return false;
    }
    outHash = isLargePage
        ? ComputePage64kHashOnly(scratchBuf, bytes, outHasNonZero)
        : HashAndProbePage(scratchBuf, bytes, outHasNonZero);
    outCopiedToScratch = true;
    return true;
}

bool ReadCpuDirectSeh(UINT64 cpuVa, std::byte* dst, size_t bytes) noexcept
{
    return ReadCpuDirectSehImpl(cpuVa, dst, bytes);
}

UINT64 HashCpuSubSpansLayout(
    UINT64 pageOff,
    const std::vector<std::pair<UINT64, UINT64>>& cpuSubSpans) noexcept
{
    UINT64 h = 0xCBF29CE484222325ull ^ pageOff;
    h *= 0x100000001B3ull;
    for (const auto& sub : cpuSubSpans) {
        h ^= (sub.first - pageOff);
        h *= 0x100000001B3ull;
        h ^= sub.second;
        h *= 0x100000001B3ull;
    }
    h ^= (h >> 33u);
    h *= 0xFF51AFD7ED558CCDull;
    h ^= (h >> 33u);
    return h;
}

UINT64 HashAndProbeCpuSubSpans(
    const std::byte* pageData,
    UINT64 pageOff,
    UINT64 pageLen,
    const std::vector<std::pair<UINT64, UINT64>>& cpuSubSpans,
    bool& outHasNonZero) noexcept
{
    UINT64 h = 0xCBF29CE484222325ull;
    bool anyNonZero = false;
    for (const auto& sub : cpuSubSpans) {
        const UINT64 subOff = sub.first;
        const UINT64 subLen = sub.second;
        if (subLen == 0ull || subOff < pageOff || (subOff - pageOff) + subLen > pageLen) {
            continue;
        }
        const size_t relOff = static_cast<size_t>(subOff - pageOff);
        bool subNonZero = false;
        const UINT64 subHash = HashAndProbePage(
            pageData + relOff, static_cast<size_t>(subLen), subNonZero);
        if (subNonZero) {
            anyNonZero = true;
        }
        h ^= (subOff - pageOff);
        h *= 0x100000001B3ull;
        h ^= subLen;
        h *= 0x100000001B3ull;
        h ^= subHash;
        h *= 0x100000001B3ull;
    }
    h ^= (h >> 33u);
    h *= 0xFF51AFD7ED558CCDull;
    h ^= (h >> 33u);
    outHasNonZero = anyNonZero;
    return h;
}

void CanonicalizeTitleRangePages(
    UINT64 titleStart,
    UINT64 rangeBytes,
    UINT64& outFirstPage,
    UINT64& outLastPage) noexcept
{
    if (titleStart < 0x10000ull || rangeBytes == 0ull) {
        outFirstPage = 0ull;
        outLastPage = UINT64_MAX;
        return;
    }
    const UINT64 endVa = (rangeBytes <= UINT64_MAX - titleStart)
        ? (titleStart + rangeBytes)
        : UINT64_MAX;
    const UINT64 rawFirst = titleStart & ~(kTitlePageBytes - 1ull);
    const UINT64 rawLast = (endVa - 1ull) & ~(kTitlePageBytes - 1ull);
    const UINT64 cFirst = pc_compat::CanonicalizeStreamingPageAddress(rawFirst);
    const UINT64 cLast = pc_compat::CanonicalizeStreamingPageAddress(rawLast);
    if (cFirst <= cLast) {
        outFirstPage = cFirst;
        outLastPage = cLast;
    } else {
        outFirstPage = cLast;
        outLastPage = cFirst;
    }
}

void ComputeTitleRangeAltAliasPages(
    UINT64 titleStart,
    UINT64 rangeBytes,
    bool inStreamingPool,
    UINT64& outAltFirst,
    UINT64& outAltLast) noexcept
{
    outAltFirst = 0ull;
    outAltLast = 0ull;
    if (inStreamingPool || titleStart < 0x10000ull || rangeBytes == 0ull) {
        return;
    }
    const UINT64 endVa = (rangeBytes <= UINT64_MAX - titleStart)
        ? (titleStart + rangeBytes)
        : UINT64_MAX;
    const UINT64 rawFirst = titleStart & ~(kTitlePageBytes - 1ull);
    const UINT64 rawLast = (endVa - 1ull) & ~(kTitlePageBytes - 1ull);
    const UINT64 aliasFirst = pc_compat::TranslateScarlettUmaAlias(rawFirst);
    const UINT64 aliasLast = (rawLast == rawFirst)
        ? aliasFirst
        : pc_compat::TranslateScarlettUmaAlias(rawLast);
    const UINT64 aliasFirstPage = (aliasFirst >= 0x10000ull) ? (aliasFirst & ~(kTitlePageBytes - 1ull)) : 0ull;
    const UINT64 aliasLastPage = (aliasLast >= 0x10000ull) ? (aliasLast & ~(kTitlePageBytes - 1ull)) : 0ull;
    if (rawFirst != rawLast) {
        const bool firstHas = (aliasFirstPage >= 0x10000ull);
        const bool lastHas = (aliasLastPage >= 0x10000ull);
        if (firstHas != lastHas ||
            (firstHas && (aliasFirstPage - rawFirst) != (aliasLastPage - rawLast))) {
            // Non-linear alias mapping across a multi-page non-streaming span: stay conservative.
            outAltFirst = 1ull;
            outAltLast = UINT64_MAX;
            return;
        }
    }
    if (aliasFirstPage >= 0x10000ull && (aliasFirstPage != rawFirst || aliasLastPage != rawLast)) {
        outAltFirst = (std::min)(aliasFirstPage, aliasLastPage);
        outAltLast = (std::max)(aliasFirstPage, aliasLastPage);
    }
}

void BufferState::InvalidateCleanSpans() noexcept
{
    for (auto& e : cleanSpans) {
        e.valid = 0u;
    }
    nextCleanSpanVictim = 0u;
    wholeGpuRoVerifiedValid = false;
}

bool BufferState::ComputeRoBlockRange(
    size_t firstPage, size_t lastPage, size_t& outFirstBlock, size_t& outLastBlock) const noexcept
{
    outFirstBlock = 0u;
    outLastBlock = 0u;
    if (roBlocks.empty() || titleBaseAddr < 0x10000ull || firstPage > lastPage || lastPage >= pages.size()) {
        return false;
    }
    const UINT64 firstVa = titleBaseAddr + (static_cast<UINT64>(firstPage) << pageShift);
    const UINT64 lastVa = titleBaseAddr + (static_cast<UINT64>(lastPage) << pageShift);
    const UINT64 firstAligned = firstVa & ~(kTitlePageBytes - 1ull);
    const UINT64 lastAligned = lastVa & ~(kTitlePageBytes - 1ull);
    if (firstAligned < roBlockBasePage || lastAligned < firstAligned) {
        return false;
    }
    const size_t firstBlk = static_cast<size_t>((firstAligned - roBlockBasePage) >> 16u);
    const size_t lastBlk = static_cast<size_t>((lastAligned - roBlockBasePage) >> 16u);
    if (lastBlk >= roBlocks.size()) {
        return false;
    }
    outFirstBlock = firstBlk;
    outLastBlock = lastBlk;
    return true;
}

void BufferState::InvalidateCleanSpansCoveringBlock(size_t blockIdx) noexcept
{
    for (auto& cs : cleanSpans) {
        if (cs.valid == 0u) {
            continue;
        }
        size_t firstBlk = 0u;
        size_t lastBlk = 0u;
        if (!ComputeRoBlockRange(cs.firstPage, cs.lastPage, firstBlk, lastBlk) ||
            (blockIdx >= firstBlk && blockIdx <= lastBlk)) {
            cs.valid = 0u;
        }
    }
}

void BufferState::InvalidateCleanSpansCovering(size_t pageIdx) noexcept
{
    size_t pageBlk = 0u;
    size_t dummy = 0u;
    const bool hasBlk = ComputeRoBlockRange(pageIdx, pageIdx, pageBlk, dummy);
    for (auto& cs : cleanSpans) {
        if (cs.valid == 0u) {
            continue;
        }
        if (pageIdx >= cs.firstPage && pageIdx <= cs.lastPage) {
            cs.valid = 0u;
            continue;
        }
        if (hasBlk && cs.anyRoGuard != 0u) {
            size_t firstBlk = 0u;
            size_t lastBlk = 0u;
            if (!ComputeRoBlockRange(cs.firstPage, cs.lastPage, firstBlk, lastBlk) ||
                (pageBlk >= firstBlk && pageBlk <= lastBlk)) {
                cs.valid = 0u;
            }
        }
    }
}

void BufferState::InvalidateCleanSpansForCommittedPages(
    const std::vector<PageCommitRecord>& commits,
    bool anyArmedRoBlockChanged) noexcept
{
    if (commits.empty()) {
        return;
    }
    for (auto& cs : cleanSpans) {
        if (cs.valid == 0u) {
            continue;
        }
        size_t csFirstBlk = 0u;
        size_t csLastBlk = 0u;
        const bool hasCsBlks =
            (anyArmedRoBlockChanged && cs.anyRoGuard != 0u)
                ? ComputeRoBlockRange(cs.firstPage, cs.lastPage, csFirstBlk, csLastBlk)
                : false;
        if (anyArmedRoBlockChanged && cs.anyRoGuard != 0u && !hasCsBlks) {
            cs.valid = 0u;
            continue;
        }
        bool invalidate = false;
        for (const auto& c : commits) {
            if (anyArmedRoBlockChanged && cs.anyRoGuard != 0u) {
                size_t cBlk = 0u;
                size_t cDummy = 0u;
                if (!ComputeRoBlockRange(c.pageIndex, c.pageIndex, cBlk, cDummy) ||
                    (cBlk >= csFirstBlk && cBlk <= csLastBlk)) {
                    invalidate = true;
                    break;
                }
            }
            if (c.pageIndex < cs.firstPage || c.pageIndex > cs.lastPage) {
                continue;
            }
            if (c.roGuardArmed != 0u) {
                invalidate = true;
                break;
            }
            // Keep mixed CleanSpanEntry alive when every committed page in the span
            // was already tracked in cs.unprotectedPages and remained unprotected.
            bool inUnprotected = false;
            for (uint8_t ui = 0u; ui < cs.unprotectedCount; ++ui) {
                if (cs.unprotectedPages[ui] == static_cast<uint32_t>(c.pageIndex)) {
                    inUnprotected = true;
                    break;
                }
            }
            if (!inUnprotected) {
                invalidate = true;
                break;
            }
        }
        if (invalidate) {
            cs.valid = 0u;
        }
    }
}

const BufferState::RoBlockState* BufferState::FindRoBlockForPage(size_t pageIdx) const noexcept
{
    size_t blkIdx = 0u;
    size_t dummy = 0u;
    if (!ComputeRoBlockRange(pageIdx, pageIdx, blkIdx, dummy) || blkIdx >= roBlocks.size()) {
        return nullptr;
    }
    return &roBlocks[blkIdx];
}

bool BufferState::IsNonStreamRoBlockStillClean(
    size_t pageIdx,
    UINT64 fallbackAlignedRo,
    UINT32 pagePfnSlot,
    UINT64 pageRoEpoch,
    const pc_compat::ScarlettReadOnlyPageGuard& roGuard,
    bool* outIsXmemMapped,
    UINT64 hoistedXmemMapGen) const noexcept
{
    if (outIsXmemMapped) {
        *outIsXmemMapped = false;
    }
    const RoBlockState* blk = FindRoBlockForPage(pageIdx);
    if (blk && blk->armed == 1u) {
        if (blk->physicalId != 0ull) {
            if (outIsXmemMapped) {
                *outIsXmemMapped = true;
            }
            uint64_t obsGen = blk->observedGlobalMapGen.load(std::memory_order_acquire);
            if (hoistedXmemMapGen != 0ull && obsGen == hoistedXmemMapGen) {
                return roGuard.IsPageStillClean(blk->primaryPage, blk->pfnSlot, pageRoEpoch) &&
                    (blk->peerPage == 0ull ||
                     roGuard.IsPageStillClean(blk->peerPage, blk->pfnSlot, pageRoEpoch));
            }
            const bool clean = (blk->aliasCount != 0u && blk->aliasSetHash != 0ull)
                ? roGuard.IsXmemMappedPageStillClean(
                      blk->primaryPage, blk->pfnSlot, pageRoEpoch,
                      blk->physicalId, blk->sectionMapEpoch,
                      static_cast<uint32_t>(blk->aliasCount), blk->aliasSetHash, obsGen)
                : roGuard.IsXmemMappedPageStillClean(
                      blk->primaryPage, blk->pfnSlot, pageRoEpoch,
                      blk->physicalId, blk->sectionMapEpoch, blk->peerPage, obsGen);
            if (!clean) {
                return false;
            }
            AtomicAdvanceMax(blk->observedGlobalMapGen, obsGen);
            return true;
        }
        return roGuard.IsPageStillClean(blk->primaryPage, blk->pfnSlot, pageRoEpoch);
    }
    if (pagePfnSlot != pc_compat::ScarlettReadOnlyPageGuard::kUnknownPfnSlot) {
        // Non-streaming page carried a certified XMem PFN slot without an active
        // RoBlockState proof: fail closed so XMem sectionMapEpoch is re-verified.
        return false;
    }
    return roGuard.IsPageStillClean(fallbackAlignedRo, pagePfnSlot, pageRoEpoch);
}

bool BufferState::NoteRoBlockArmed(
    size_t pageIdx, UINT64 primaryPage, UINT32 pfnSlot, UINT64 roEpoch,
    UINT64 peerPage, UINT64 physicalId,
    UINT64 sectionMapEpoch, UINT64 observedGlobalMapGen,
    bool* outReplacedExisting,
    uint8_t aliasCount, UINT64 aliasSetHash) noexcept
{
    if (outReplacedExisting) {
        *outReplacedExisting = false;
    }
    if (primaryPage < 0x10000ull || roEpoch == 0ull || titleBaseAddr < 0x10000ull ||
        pageIdx >= pages.size()) {
        return false;
    }
    if (roBlocks.empty()) {
        const UINT64 effectiveSpan = (backingBytes > 0ull)
            ? (std::min)(bufferWidth, backingBytes)
            : bufferWidth;
        if (effectiveSpan == 0ull) {
            return false;
        }
        const UINT64 baseAligned = titleBaseAddr & ~(kTitlePageBytes - 1ull);
        const UINT64 endMinusOne = (effectiveSpan - 1ull <= UINT64_MAX - titleBaseAddr)
            ? (titleBaseAddr + effectiveSpan - 1ull)
            : UINT64_MAX;
        const UINT64 lastAligned = endMinusOne & ~(kTitlePageBytes - 1ull);
        const UINT64 blockCount64 = ((lastAligned - baseAligned) >> 16u) + 1ull;
        if (blockCount64 == 0ull || blockCount64 > 262144ull) {
            return false;
        }
        try {
            roBlocks.assign(static_cast<size_t>(blockCount64), RoBlockState{});
            roBlockBasePage = baseAligned;
        } catch (...) {
            roBlocks.clear();
            roBlockBasePage = 0ull;
            return false;
        }
    }
    size_t blkIdx = 0u;
    size_t dummy = 0u;
    if (!ComputeRoBlockRange(pageIdx, pageIdx, blkIdx, dummy)) {
        return false;
    }
    auto& blk = roBlocks[blkIdx];
    const auto storeBlock = [&]() noexcept {
        blk.primaryPage = primaryPage;
        blk.peerPage = peerPage;
        blk.aliasSetHash = aliasSetHash;
        blk.physicalId = physicalId;
        blk.sectionMapEpoch = sectionMapEpoch;
        blk.observedGlobalMapGen.store(observedGlobalMapGen, std::memory_order_release);
        blk.roEpoch = roEpoch;
        blk.pfnSlot = pfnSlot;
        blk.aliasCount = aliasCount;
        blk.armed = 1u;
    };
    if (blk.armed == 0u) {
        storeBlock();
        return true;
    }
    if (blk.armed == 1u &&
        blk.primaryPage == primaryPage &&
        blk.peerPage == peerPage &&
        blk.aliasCount == aliasCount &&
        blk.aliasSetHash == aliasSetHash &&
        blk.physicalId == physicalId &&
        blk.sectionMapEpoch == sectionMapEpoch &&
        blk.pfnSlot == pfnSlot &&
        blk.roEpoch == roEpoch) {
        if (observedGlobalMapGen != 0ull) {
            AtomicAdvanceMax(blk.observedGlobalMapGen, observedGlobalMapGen);
        }
        return false;
    }
    // Replace with the new live epoch instead of permanently poisoning blk.armed = 2u
    // on 4 KiB-paged buffers after a mid-block fault/re-arm. Stale sibling 4 KiB pages
    // still fail IsNonStreamRoBlockStillClean (which verifies per-page roGuardEpoch),
    // and outReplacedExisting suppresses CleanSpanEntry installation on the torn pass.
    storeBlock();
    InvalidateCleanSpansCoveringBlock(blkIdx);
    if (outReplacedExisting) {
        *outReplacedExisting = true;
    }
    return true;
}

void BufferState::ClearRoBlockForPage(size_t pageIdx) noexcept
{
    size_t blkIdx = 0u;
    size_t dummy = 0u;
    if (!ComputeRoBlockRange(pageIdx, pageIdx, blkIdx, dummy)) {
        return;
    }
    auto& blk = roBlocks[blkIdx];
    if (blk.armed != 0u) {
        blk = RoBlockState{};
    }
}

bool BufferState::BuildCleanSpanRoSignature(
    size_t firstPage, size_t lastPage, UINT32& outArmedBlocks, UINT64& outHash,
    bool* outAnyXmemRo) const noexcept
{
    outArmedBlocks = 0u;
    outHash = 0ull;
    if (outAnyXmemRo) {
        *outAnyXmemRo = false;
    }
    size_t firstBlk = 0u;
    size_t lastBlk = 0u;
    if (!ComputeRoBlockRange(firstPage, lastPage, firstBlk, lastBlk)) {
        return false;
    }
    if ((lastBlk - firstBlk + 1u) > CleanSpanEntry::kMaxFastRevalidateRoBlocks) {
        return false;
    }
    UINT64 h = 0xCBF29CE484222325ull;
    UINT32 count = 0u;
    bool anyXmem = false;
    for (size_t b = firstBlk; b <= lastBlk; ++b) {
        const auto& blk = roBlocks[b];
        if (blk.armed == 2u) {
            return false;
        }
        if (blk.armed == 1u) {
            if (blk.primaryPage < 0x10000ull || blk.roEpoch == 0ull) {
                return false;
            }
            if (blk.physicalId != 0ull) {
                anyXmem = true;
            }
            ++count;
            h = (h ^ static_cast<UINT64>(b)) * 0x100000001B3ull;
            h = (h ^ blk.primaryPage) * 0x100000001B3ull;
            h = (h ^ ((static_cast<UINT64>(blk.pfnSlot) << 40u) ^ blk.roEpoch)) * 0x100000001B3ull;
            if (blk.physicalId != 0ull) {
                h = (h ^ blk.physicalId) * 0x100000001B3ull;
                h = (h ^ blk.sectionMapEpoch) * 0x100000001B3ull;
                h = (h ^ (blk.aliasSetHash ^ static_cast<UINT64>(blk.aliasCount))) * 0x100000001B3ull;
            }
        }
    }
    h ^= (h >> 33u);
    h *= 0xFF51AFD7ED558CCDull;
    h ^= (h >> 33u);
    outArmedBlocks = count;
    outHash = h;
    if (outAnyXmemRo) {
        *outAnyXmemRo = anyXmem;
    }
    return count > 0u;
}

bool BufferState::RevalidateCleanSpanRoBlocks(
    const CleanSpanEntry& cs,
    const pc_compat::ScarlettReadOnlyPageGuard& roGuard) const noexcept
{
    if (cs.roBlockRevalidatable == 0u || cs.expectedArmedBlocks == 0u) {
        return false;
    }
    size_t firstBlk = 0u;
    size_t lastBlk = 0u;
    if (!ComputeRoBlockRange(cs.firstPage, cs.lastPage, firstBlk, lastBlk)) {
        return false;
    }
    if ((lastBlk - firstBlk + 1u) > CleanSpanEntry::kMaxFastRevalidateRoBlocks) {
        return false;
    }
    UINT64 h = 0xCBF29CE484222325ull;
    UINT32 count = 0u;
    const UINT64 revalXmemGen = QueryXMemMappingGenerationFast();
    for (size_t b = firstBlk; b <= lastBlk; ++b) {
        const auto& blk = roBlocks[b];
        if (blk.armed == 2u) {
            return false;
        }
        if (blk.armed == 1u) {
            if (blk.primaryPage < 0x10000ull || blk.roEpoch == 0ull) {
                return false;
            }
            if (blk.physicalId != 0ull) {
                uint64_t obsGen = blk.observedGlobalMapGen.load(std::memory_order_acquire);
                bool clean = false;
                if (revalXmemGen != 0ull && obsGen == revalXmemGen) {
                    clean = roGuard.IsPageStillClean(blk.primaryPage, blk.pfnSlot, blk.roEpoch) &&
                        (blk.peerPage == 0ull ||
                         roGuard.IsPageStillClean(blk.peerPage, blk.pfnSlot, blk.roEpoch));
                } else {
                    clean = (blk.aliasCount != 0u && blk.aliasSetHash != 0ull)
                        ? roGuard.IsXmemMappedPageStillClean(
                              blk.primaryPage, blk.pfnSlot, blk.roEpoch,
                              blk.physicalId, blk.sectionMapEpoch,
                              static_cast<uint32_t>(blk.aliasCount), blk.aliasSetHash, obsGen)
                        : roGuard.IsXmemMappedPageStillClean(
                              blk.primaryPage, blk.pfnSlot, blk.roEpoch,
                              blk.physicalId, blk.sectionMapEpoch, blk.peerPage, obsGen);
                    if (clean) {
                        AtomicAdvanceMax(blk.observedGlobalMapGen, obsGen);
                    }
                }
                if (!clean) {
                    return false;
                }
            } else if (!roGuard.IsPageStillClean(blk.primaryPage, blk.pfnSlot, blk.roEpoch)) {
                return false;
            }
            ++count;
            h = (h ^ static_cast<UINT64>(b)) * 0x100000001B3ull;
            h = (h ^ blk.primaryPage) * 0x100000001B3ull;
            h = (h ^ ((static_cast<UINT64>(blk.pfnSlot) << 40u) ^ blk.roEpoch)) * 0x100000001B3ull;
            if (blk.physicalId != 0ull) {
                h = (h ^ blk.physicalId) * 0x100000001B3ull;
                h = (h ^ blk.sectionMapEpoch) * 0x100000001B3ull;
                h = (h ^ (blk.aliasSetHash ^ static_cast<UINT64>(blk.aliasCount))) * 0x100000001B3ull;
            }
        }
    }
    h ^= (h >> 33u);
    h *= 0xFF51AFD7ED558CCDull;
    h ^= (h >> 33u);
    return count == cs.expectedArmedBlocks && h == cs.roBlockHash;
}

void BufferState::MaterializeUniformWwEpoch() noexcept
{
    if (!wholeBufferUniformWw) {
        return;
    }
    const UINT64 uniformEpoch = wholeBufferWwEpoch.load(std::memory_order_acquire);
    for (auto& ps : pages) {
        if (ps.wwTracked == 1u && ps.wwEpoch < uniformEpoch) {
            ps.wwEpoch = uniformEpoch;
        }
    }
    wholeBufferUniformWw = false;
    wholeBufferSubRangeAdvanced = false;
    wholeBufferWwJournal = nullptr;
}

std::shared_ptr<BufferState> AcquireBufferState(ID3D12Resource* nativeBuffer) noexcept
{
    auto& shard = GetBufferShards()[ShardIndexFor(nativeBuffer)];
    AcquireSRWLockShared(&shard.lock);
    const auto it = shard.entries.find(nativeBuffer);
    if (it != shard.entries.end()) {
        std::shared_ptr<BufferState> found = it->second;
        ReleaseSRWLockShared(&shard.lock);
        return found;
    }
    ReleaseSRWLockShared(&shard.lock);

    std::shared_ptr<BufferState> created;
    try {
        created = std::make_shared<BufferState>();
    } catch (...) {
        return nullptr;
    }

    AcquireSRWLockExclusive(&shard.lock);
    try {
        auto [insIt, inserted] = shard.entries.try_emplace(nativeBuffer, created);
        std::shared_ptr<BufferState> result = inserted ? std::move(created) : insIt->second;
        ReleaseSRWLockExclusive(&shard.lock);
        return result;
    } catch (...) {
        ReleaseSRWLockExclusive(&shard.lock);
        return nullptr;
    }
}

size_t ListRefreshMemo::SetFor(const ID3D12Resource* res) noexcept
{
    uint64_t h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res)) >> 4u;
    h ^= h >> 33u;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33u;
    return static_cast<size_t>(h) & (kSets - 1u);
}

bool ListRefreshMemo::Contains(const ID3D12Resource* res,
              UINT64 titleBase, UINT64 offsetBytes, UINT64 rangeBytes,
              UINT64 curEpoch,
              UINT64 curDsGlobalSeq, UINT64 curDsNonStreamSeq,
              UINT64 curPoolRemapEpoch, UINT64& ioXmemMapGen,
              UINT64 curRoDisarmSeq, UINT64 curGpuOwnershipEpoch,
              const pc_compat::ScarlettReadOnlyPageGuard& roGuard,
              const DirectStorageDirtyTracker& dsTracker,
              const StreamingRemapTracker& remapTracker,
              const RoDisarmTracker& roDisarmTracker,
              bool* outInStreamingPool,
              bool* outUsesRoGuard,
              bool* outEventProtected,
              bool* outHasGpuWritten,
              std::shared_ptr<BufferState>* outBufferState,
              bool* outUsesXmemRoGuard) noexcept
{
    if (!res) {
        return false;
    }
    const UINT64 reqEnd = (rangeBytes <= UINT64_MAX - offsetBytes)
        ? (offsetBytes + rangeBytes)
        : UINT64_MAX;
    const size_t base = SetFor(res) * kWays;
    for (size_t w = 0u; w < kWays; ++w) {
        auto& e = slots[base + w];
        const UINT64 eEnd = (e.rangeBytes <= UINT64_MAX - e.offsetBytes)
            ? (e.offsetBytes + e.rangeBytes)
            : UINT64_MAX;
        // Never bypass WriteWatch or CPU hash checks for unmonitored / WriteWatch-only spans,
        // even within the same command list: CPU memory mutations can occur between dispatches
        // without changing descriptors. Only hardware/event-protected spans may skip refreshes.
        if (e.resetEpoch == curEpoch &&
            e.eventProtected != 0u &&
            e.nativeBuffer == res &&
            e.titleBaseAddr == titleBase) {
            const bool rangeCovered = (offsetBytes >= e.offsetBytes && reqEnd <= eEnd);
            if (!rangeCovered) {
                continue;
            }
            if (e.hasGpuWritten != 0u && e.gpuOwnershipEpoch != curGpuOwnershipEpoch) {
                continue;
            }
            auto liveState = e.stateLifetime.lock();
            if (!liveState || !liveState->alive.load(std::memory_order_acquire)) {
                e.nativeBuffer = nullptr;
                e.resetEpoch = 0ull;
                e.stateLifetime.reset();
                continue;
            }
            if (e.inStreamingPool != 0u || e.usesXmemRoGuard != 0u) {
                if (ioXmemMapGen == UINT64_MAX) {
                    ioXmemMapGen = QueryXMemMappingGenerationFast();
                }
                if (ioXmemMapGen == 0ull || e.xmemMapGen != ioXmemMapGen) {
                    continue;
                }
            }
            const UINT64 expectedDsSeq = (e.inStreamingPool != 0u)
                ? curDsGlobalSeq
                : curDsNonStreamSeq;
            const bool dsChanged = (e.dsSeq != expectedDsSeq);
            const bool remapChanged = (e.inStreamingPool != 0u && e.poolRemapEpoch != curPoolRemapEpoch);
            const bool roDisarmChanged = (e.usesRoGuard != 0u && e.roDisarmSeq != curRoDisarmSeq);
            const bool exactRange = (e.offsetBytes == offsetBytes && e.rangeBytes == rangeBytes);
            const bool roFaultCheckNeeded = (e.usesRoGuard != 0u);
            UINT64 obsRoFaultSeq = e.roFaultLogSeq;
            bool roFaultChanged = false;
            if (dsChanged || remapChanged || roDisarmChanged || roFaultCheckNeeded) {
                UINT64 canonFirst = e.canonFirst;
                UINT64 canonLast = e.canonLast;
                UINT64 altFirst = e.altFirst;
                UINT64 altLast = e.altLast;
                if (!exactRange) {
                    const UINT64 checkStart = (offsetBytes <= UINT64_MAX - titleBase)
                        ? (titleBase + offsetBytes)
                        : UINT64_MAX;
                    CanonicalizeTitleRangePages(checkStart, rangeBytes, canonFirst, canonLast);
                    ComputeTitleRangeAltAliasPages(
                        checkStart, rangeBytes, e.inStreamingPool != 0u, altFirst, altLast);
                }
                if (roFaultCheckNeeded) {
                    if (roGuard.HasFaultOverlapRangesSince(
                            e.roFaultLogSeq, canonFirst, canonLast, altFirst, altLast, &obsRoFaultSeq)) {
                        continue;
                    }
                    roFaultChanged = (obsRoFaultSeq > e.roFaultLogSeq);
                }
                if (dsChanged) {
                    const bool dsOverlap = (e.inStreamingPool != 0u)
                        ? dsTracker.HasRangeOverlapSince(e.dsSeq, expectedDsSeq, canonFirst, canonLast)
                        : dsTracker.HasNonStreamingRangeOverlapSince(
                              e.dsSeq, expectedDsSeq, e.dsGlobalSeq, canonFirst, canonLast);
                    if (dsOverlap) {
                        continue;
                    }
                }
                if (remapChanged &&
                    remapTracker.HasRangeOverlapSince(e.poolRemapEpoch, curPoolRemapEpoch, canonFirst, canonLast)) {
                    continue;
                }
                if (roDisarmChanged &&
                    roDisarmTracker.HasRangeOverlapSince(e.roDisarmSeq, curRoDisarmSeq, canonFirst, canonLast)) {
                    continue;
                }
                // Proven no overlap with [canonFirst, canonLast]; advance memo epochs for future hits.
                if (exactRange) {
                    if (dsChanged) {
                        e.dsSeq = expectedDsSeq;
                        e.dsGlobalSeq = curDsGlobalSeq;
                    }
                    if (remapChanged) {
                        e.poolRemapEpoch = curPoolRemapEpoch;
                    }
                    if (roDisarmChanged) {
                        e.roDisarmSeq = curRoDisarmSeq;
                    }
                    if (roFaultChanged) {
                        e.roFaultLogSeq = obsRoFaultSeq;
                    }
                }
            }
            if (outInStreamingPool) {
                *outInStreamingPool = (e.inStreamingPool != 0u);
            }
            if (outUsesRoGuard) {
                *outUsesRoGuard = (e.usesRoGuard != 0u);
            }
            if (outEventProtected) {
                *outEventProtected = (e.eventProtected != 0u);
            }
            if (outHasGpuWritten) {
                *outHasGpuWritten = (e.hasGpuWritten != 0u);
            }
            if (outUsesXmemRoGuard) {
                *outUsesXmemRoGuard = (e.usesXmemRoGuard != 0u);
            }
            if (outBufferState) {
                *outBufferState = std::move(liveState);
            }
            return true;
        }
    }
    return false;
}

void ListRefreshMemo::Record(const std::shared_ptr<BufferState>& stateLifetime,
            const ID3D12Resource* res,
            UINT64 titleBase, UINT64 offsetBytes, UINT64 rangeBytes,
            UINT64 curEpoch,
            UINT64 curDsGlobalSeq, UINT64 curDsNonStreamSeq,
            UINT64 curPoolRemapEpoch, UINT64 curXmemMapGen,
            UINT64 roFaultLogSeq, UINT64 curRoDisarmSeq,
            UINT64 gpuOwnershipEpoch,
            bool inStreamingPool, bool usesRoGuard,
            bool eventProtected, bool hasGpuWritten,
            bool usesXmemRoGuard) noexcept
{
    if (!res || !stateLifetime || !eventProtected ||
        !stateLifetime->alive.load(std::memory_order_acquire) ||
        ((inStreamingPool || usesXmemRoGuard) && curXmemMapGen == 0ull)) {
        return;
    }
    const uint8_t streamFlag = inStreamingPool ? uint8_t{1u} : uint8_t{0u};
    const uint8_t roFlag = usesRoGuard ? uint8_t{1u} : uint8_t{0u};
    const uint8_t xmemRoFlag = usesXmemRoGuard ? uint8_t{1u} : uint8_t{0u};
    const uint8_t eventProtFlag = eventProtected ? uint8_t{1u} : uint8_t{0u};
    const uint8_t gpuWrFlag = hasGpuWritten ? uint8_t{1u} : uint8_t{0u};
    const UINT64 scopedDsSeq = inStreamingPool ? curDsGlobalSeq : curDsNonStreamSeq;
    const UINT64 reqEnd = (rangeBytes <= UINT64_MAX - offsetBytes)
        ? (offsetBytes + rangeBytes)
        : UINT64_MAX;
    const UINT64 spanVa = (offsetBytes <= UINT64_MAX - titleBase)
        ? (titleBase + offsetBytes)
        : UINT64_MAX;
    UINT64 canonFirst = 0ull;
    UINT64 canonLast = UINT64_MAX;
    CanonicalizeTitleRangePages(spanVa, rangeBytes, canonFirst, canonLast);
    UINT64 altFirst = 0ull;
    UINT64 altLast = 0ull;
    ComputeTitleRangeAltAliasPages(spanVa, rangeBytes, inStreamingPool, altFirst, altLast);
    const size_t setIdx = SetFor(res);
    const size_t base = setIdx * kWays;
    size_t freeWay = kWays;
    for (size_t w = 0u; w < kWays; ++w) {
        auto& e = slots[base + w];
        const auto existingState = (e.nativeBuffer != nullptr) ? e.stateLifetime.lock() : std::shared_ptr<BufferState>{};
        const bool existingAlive = (existingState != nullptr && existingState->alive.load(std::memory_order_acquire));
        if (e.resetEpoch == curEpoch &&
            existingAlive &&
            existingState.get() == stateLifetime.get() &&
            e.nativeBuffer == res &&
            e.titleBaseAddr == titleBase) {
            const UINT64 eEnd = (e.rangeBytes <= UINT64_MAX - e.offsetBytes)
                ? (e.offsetBytes + e.rangeBytes)
                : UINT64_MAX;
            const bool epochsMatch =
                (e.inStreamingPool == streamFlag) &&
                (e.usesRoGuard == roFlag) &&
                (e.usesXmemRoGuard == xmemRoFlag) &&
                (e.eventProtected == eventProtFlag) &&
                (e.hasGpuWritten == gpuWrFlag) &&
                (gpuWrFlag == 0u || e.gpuOwnershipEpoch == gpuOwnershipEpoch) &&
                (e.dsSeq == scopedDsSeq) &&
                (streamFlag == 0u || e.poolRemapEpoch == curPoolRemapEpoch) &&
                ((streamFlag == 0u && xmemRoFlag == 0u) || e.xmemMapGen == curXmemMapGen) &&
                (roFlag == 0u ||
                 (e.roFaultLogSeq == roFaultLogSeq &&
                  e.roDisarmSeq == curRoDisarmSeq));
            if (epochsMatch && offsetBytes <= eEnd && reqEnd >= e.offsetBytes) {
                const UINT64 mergedStart = (std::min)(e.offsetBytes, offsetBytes);
                const UINT64 mergedEnd = (std::max)(eEnd, reqEnd);
                e.offsetBytes = mergedStart;
                e.rangeBytes = mergedEnd - mergedStart;
                const UINT64 mergedVa = (mergedStart <= UINT64_MAX - titleBase)
                    ? (titleBase + mergedStart)
                    : UINT64_MAX;
                CanonicalizeTitleRangePages(mergedVa, e.rangeBytes, e.canonFirst, e.canonLast);
                ComputeTitleRangeAltAliasPages(mergedVa, e.rangeBytes, inStreamingPool, e.altFirst, e.altLast);
                e.dsGlobalSeq = curDsGlobalSeq;
                return;
            }
            if (e.offsetBytes == offsetBytes) {
                e.rangeBytes = epochsMatch ? (std::max)(e.rangeBytes, rangeBytes) : rangeBytes;
                CanonicalizeTitleRangePages(spanVa, e.rangeBytes, e.canonFirst, e.canonLast);
                ComputeTitleRangeAltAliasPages(spanVa, e.rangeBytes, inStreamingPool, e.altFirst, e.altLast);
                e.dsSeq = scopedDsSeq;
                e.dsGlobalSeq = curDsGlobalSeq;
                e.poolRemapEpoch = curPoolRemapEpoch;
                e.xmemMapGen = curXmemMapGen;
                e.roFaultLogSeq = roFaultLogSeq;
                e.roDisarmSeq = curRoDisarmSeq;
                e.gpuOwnershipEpoch = gpuOwnershipEpoch;
                e.inStreamingPool = streamFlag;
                e.usesRoGuard = roFlag;
                e.usesXmemRoGuard = xmemRoFlag;
                e.eventProtected = eventProtFlag;
                e.hasGpuWritten = gpuWrFlag;
                return;
            }
        }
        if (freeWay == kWays &&
            (e.nativeBuffer == nullptr || e.resetEpoch != curEpoch || !existingAlive)) {
            freeWay = w;
        }
    }
    const size_t targetWay = (freeWay < kWays)
        ? freeWay
        : static_cast<size_t>(nextVictim[setIdx]++ & (kWays - 1u));
    Entry& dst = slots[base + targetWay];
    dst.resetEpoch = curEpoch;
    dst.stateLifetime = stateLifetime;
    dst.nativeBuffer = res;
    dst.titleBaseAddr = titleBase;
    dst.offsetBytes = offsetBytes;
    dst.rangeBytes = rangeBytes;
    dst.canonFirst = canonFirst;
    dst.canonLast = canonLast;
    dst.altFirst = altFirst;
    dst.altLast = altLast;
    dst.dsSeq = scopedDsSeq;
    dst.dsGlobalSeq = curDsGlobalSeq;
    dst.poolRemapEpoch = curPoolRemapEpoch;
    dst.xmemMapGen = curXmemMapGen;
    dst.roFaultLogSeq = roFaultLogSeq;
    dst.roDisarmSeq = curRoDisarmSeq;
    dst.gpuOwnershipEpoch = gpuOwnershipEpoch;
    dst.inStreamingPool = streamFlag;
    dst.usesRoGuard = roFlag;
    dst.usesXmemRoGuard = xmemRoFlag;
    dst.eventProtected = eventProtFlag;
    dst.hasGpuWritten = gpuWrFlag;
}

void ListRefreshMemo::InvalidateResource(const ID3D12Resource* res) noexcept
{
    if (!res) {
        return;
    }
    const size_t base = SetFor(res) * kWays;
    for (size_t w = 0u; w < kWays; ++w) {
        auto& e = slots[base + w];
        if (e.nativeBuffer == res) {
            e.nativeBuffer = nullptr;
            e.resetEpoch = 0ull;
            e.stateLifetime.reset();
        }
    }
}

class LiveStagingBlockRegistry final {
public:
    static LiveStagingBlockRegistry& Instance() noexcept
    {
        static LiveStagingBlockRegistry* s_reg = new LiveStagingBlockRegistry();
        return *s_reg;
    }

    bool Register(ThreadStagingBlock* block) noexcept
    {
        if (!block || pc_compat::pool_core::IsProcessShuttingDown()) {
            return false;
        }
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            blocks_.push_back(block);
            return true;
        } catch (...) {
            return false;
        }
    }

    void Unregister(ThreadStagingBlock* block) noexcept
    {
        if (!block || pc_compat::pool_core::IsProcessShuttingDown()) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t i = 0u; i < blocks_.size(); ++i) {
            if (blocks_[i] == block) {
                blocks_[i] = blocks_.back();
                blocks_.pop_back();
                return;
            }
        }
    }

    void ForgetDevice(ID3D12Device* targetDevice) noexcept
    {
        if (!targetDevice || pc_compat::pool_core::IsProcessShuttingDown()) {
            return;
        }
        struct RetiredBlock {
            ComPtr<ID3D12Resource> resource;
            std::byte* mapped = nullptr;
        };
        std::vector<RetiredBlock> retired;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (ThreadStagingBlock* block : blocks_) {
                if (!block) {
                    continue;
                }
                std::lock_guard<std::mutex> blockLock(block->stateMutex);
                if (block->device == targetDevice) {
                    if (block->resource) {
                        try {
                            retired.reserve(retired.size() + 1u);
                            retired.push_back({std::move(block->resource), block->mapped});
                        } catch (...) {
                            if (block->mapped) {
                                pc_compat::pool_core::SafeUnmapIfSoleOwner(
                                    block->resource.Get(), block->mapped);
                            }
                            block->resource.Reset();
                        }
                    }
                    block->mapped = nullptr;
                    block->device = nullptr;
                    block->capacity = 0ull;
                    block->used = 0ull;
                    block->resetEpoch = 0ull;
                    block->nextBlockBytes = 0ull;
                }
            }
        }
        for (auto& r : retired) {
            if (r.resource && r.mapped) {
                pc_compat::pool_core::SafeUnmapIfSoleOwner(r.resource.Get(), r.mapped);
            }
            r.resource.Reset();
        }
    }

private:
    std::mutex mutex_;
    std::vector<ThreadStagingBlock*> blocks_;
};

ThreadStagingBlock::~ThreadStagingBlock() noexcept
{
    if (pc_compat::pool_core::IsProcessShuttingDown()) {
        static_cast<void>(resource.Detach());
        mapped = nullptr;
        device = nullptr;
        capacity = 0ull;
        used = 0ull;
        resetEpoch = 0ull;
        nextBlockBytes = 0ull;
        registered = false;
        return;
    }
    if (registered) {
        LiveStagingBlockRegistry::Instance().Unregister(this);
        registered = false;
    }
    Reset();
}

void ThreadStagingBlock::Reset() noexcept
{
    if (pc_compat::pool_core::IsProcessShuttingDown()) {
        static_cast<void>(resource.Detach());
    } else {
        if (resource && mapped) {
            pc_compat::pool_core::SafeUnmapIfSoleOwner(resource.Get(), mapped);
        }
        resource.Reset();
    }
    mapped = nullptr;
    device = nullptr;
    capacity = 0ull;
    used = 0ull;
    resetEpoch = 0ull;
}

bool ThreadStagingBlock::Allocate(ID3D12Device& reqDevice, UINT64 bytes,
              ComPtr<ID3D12Resource>& outResource, std::byte*& outPtr,
              UINT64& outOffset, bool& outNeedsUnmap) noexcept
{
    outResource.Reset();
    outPtr = nullptr;
    outOffset = 0ull;
    outNeedsUnmap = false;
    if (bytes == 0ull) {
        return false;
    }
    const UINT64 alignedBytes = (bytes + 15ull) & ~15ull;
    if (alignedBytes == 0ull) {
        return false;
    }

    D3D12_HEAP_PROPERTIES uploadHeap{};
    uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    uploadHeap.CreationNodeMask = 1u;
    uploadHeap.VisibleNodeMask = 1u;

    auto makeDesc = [](UINT64 width) noexcept -> D3D12_RESOURCE_DESC {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = width;
        d.Height = 1u;
        d.DepthOrArraySize = 1u;
        d.MipLevels = 1u;
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.SampleDesc = {1u, 0u};
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = D3D12_RESOURCE_FLAG_NONE;
        return d;
    };

    if (alignedBytes > kDedicatedStagingThresholdBytes) {
        const D3D12_RESOURCE_DESC desc = makeDesc(alignedBytes);
        ComPtr<ID3D12Resource> dedicated;
        if (FAILED(reqDevice.CreateCommittedResource(
                &uploadHeap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                IID_PPV_ARGS(dedicated.GetAddressOf()))) || !dedicated) {
            return false;
        }
        constexpr D3D12_RANGE kNoRead{0u, 0u};
        void* ptr = nullptr;
        if (FAILED(dedicated->Map(0u, &kNoRead, &ptr)) || !ptr) {
            return false;
        }
        outResource = std::move(dedicated);
        outPtr = static_cast<std::byte*>(ptr);
        outOffset = 0ull;
        outNeedsUnmap = true;
        return true;
    }

    // Register before locking stateMutex so lock ordering is strictly
    // LiveStagingBlockRegistry::mutex_ -> ThreadStagingBlock::stateMutex.
    if (!registered) {
        registered = LiveStagingBlockRegistry::Instance().Register(this);
    }
    std::lock_guard<std::mutex> blockLock(stateMutex);

    const UINT64 curEpoch = g_resetEpoch.load(std::memory_order_acquire);
    const bool epochOrDeviceChanged = (resetEpoch != curEpoch || device != &reqDevice);
    if (epochOrDeviceChanged || !resource || !mapped || alignedBytes > capacity - used) {
        UINT64 allocBytes = kInitialStagingBlockBytes;
        if (epochOrDeviceChanged || nextBlockBytes == 0ull) {
            nextBlockBytes = kInitialStagingBlockBytes;
        } else {
            const UINT64 grown = (nextBlockBytes <= kMaxStagingBlockBytes / 2ull)
                ? (nextBlockBytes * 2ull)
                : kMaxStagingBlockBytes;
            nextBlockBytes = grown;
        }
        allocBytes = nextBlockBytes;
        if (alignedBytes > allocBytes) {
            const UINT64 rounded = (alignedBytes + 65535ull) & ~65535ull;
            allocBytes = (std::min)(kMaxStagingBlockBytes, (std::max)(allocBytes, rounded));
            if (allocBytes < alignedBytes) {
                allocBytes = alignedBytes;
            }
        }
        Reset();
        const D3D12_RESOURCE_DESC desc = makeDesc(allocBytes);
        ComPtr<ID3D12Resource> block;
        if (FAILED(reqDevice.CreateCommittedResource(
                &uploadHeap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                IID_PPV_ARGS(block.GetAddressOf()))) || !block) {
            return false;
        }
        constexpr D3D12_RANGE kNoRead{0u, 0u};
        void* ptr = nullptr;
        if (FAILED(block->Map(0u, &kNoRead, &ptr)) || !ptr) {
            return false;
        }
        resetEpoch = curEpoch;
        device = &reqDevice;
        resource = std::move(block);
        mapped = static_cast<std::byte*>(ptr);
        capacity = allocBytes;
        used = 0ull;
    }

    outResource = resource;
    outPtr = mapped + used;
    outOffset = used;
    outNeedsUnmap = false;
    used += alignedBytes;
    return true;
}

ListRefreshMemo* ThreadLocalScratch::EnsureMemo() noexcept
{
    if (!memoPtr) {
        memoPtr.reset(new (std::nothrow) ListRefreshMemo());
    }
    return memoPtr.get();
}

ThreadLocalScratch::TableMemoStorage* ThreadLocalScratch::EnsureTableMemo() noexcept
{
    if (!tableMemoPtr) {
        tableMemoPtr.reset(new (std::nothrow) TableMemoStorage());
    }
    return tableMemoPtr.get();
}

uint32_t ThreadLocalScratch::NextFastResMapGen() noexcept
{
    if (!fastResMapPtr) {
        fastResMapPtr.reset(new (std::nothrow) std::array<FastResAccumSlot, kFastResMapSlots>{});
        if (!fastResMapPtr) {
            return 0u;
        }
    }
    ++fastResMapGen;
    if (fastResMapGen == 0u) {
        for (auto& s : *fastResMapPtr) {
            s.gen = 0u;
        }
        fastResMapGen = 1u;
    }
    return fastResMapGen;
}

ThreadLocalScratch::FastResAccumSlot* ThreadLocalScratch::FindOrInsertFastResSlot(
    ID3D12Resource* res, uint32_t gen, bool& outInserted) noexcept
{
    outInserted = false;
    if (gen == 0u || !fastResMapPtr) {
        return nullptr;
    }
    uint64_t h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res)) >> 4u;
    h ^= h >> 33u;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33u;
    const size_t mask = kFastResMapSlots - 1u;
    const size_t start = static_cast<size_t>(h) & mask;
    auto& map = *fastResMapPtr;
    for (size_t probe = 0u; probe < 16u; ++probe) {
        auto& slot = map[(start + probe) & mask];
        if (slot.gen != gen) {
            slot.gen = gen;
            slot.res = res;
            slot.baseAddress = 0ull;
            slot.backingBytes = 0ull;
            slot.width = 0ull;
            slot.firstSpanIdx = 0u;
            slot.lastSpanIdx = 0u;
            slot.spanCount = 0u;
            slot.valid = 0u;
            slot.coversFullBuffer = 0u;
            slot.registryMiss = false;
            outInserted = true;
            return &slot;
        }
        if (slot.res == res) {
            return &slot;
        }
    }
    return nullptr;
}

namespace {
std::unique_ptr<ThreadLocalScratch>& TlsScratchStorage() noexcept
{
    static thread_local std::unique_ptr<ThreadLocalScratch> s_tls;
    return s_tls;
}
} // namespace

ThreadLocalScratch* TryGetTlsScratch() noexcept
{
    auto& slot = TlsScratchStorage();
    if (!slot) {
        slot.reset(new (std::nothrow) ThreadLocalScratch());
    }
    return slot.get();
}

ThreadLocalScratch* PeekTlsScratch() noexcept
{
    return TlsScratchStorage().get();
}

bool RetainTransferResourceUnique(
    std::vector<ComPtr<ID3D12Resource>>& transferResources,
    ID3D12Resource* resource) noexcept
{
    if (!resource) {
        return false;
    }
    const size_t n = transferResources.size();
    const size_t scanStart = (n > 16u) ? (n - 16u) : 0u;
    for (size_t i = n; i > scanStart; --i) {
        if (transferResources[i - 1u].Get() == resource) {
            return true;
        }
    }
    try {
        transferResources.emplace_back(resource);
        return true;
    } catch (...) {
        return false;
    }
}

bool EnsureStateInitializedLocked(
    BufferState& state,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    const UmaBufferRefreshContext& ctx,
    bool& outDeferredLazy,
    bool& outWholeGpuWrittenSkip) noexcept
{
    outDeferredLazy = false;
    outWholeGpuWrittenSkip = false;
    const bool identityMatches =
        state.initialized &&
        state.titleBaseAddr == titleBaseAddr &&
        state.backingBytes == backingBytes;
    if (identityMatches) {
        if (ctx.isInPlace) {
            state.isInPlace = true;
        }
        if (state.isInPlace || state.isReadbackHeap || state.landed) {
            return true;
        }
    }

    if (!identityMatches) {
        bool detectedInPlace = ctx.isInPlace || NativeResourceIsInPlace(nativeBuffer);
        if (detectedInPlace) {
            state.titleBaseAddr = titleBaseAddr;
            state.backingBytes = backingBytes;
            state.isInPlace = true;
            state.isReadbackHeap = false;
            state.bindlessSkipKind.store(1u, std::memory_order_release);
            state.wwUnsupported = false;
            state.anyRoArmed = false;
            state.anyWwTracked = false;
            state.landed = true;
            state.lazyRegistered = false;
            state.pages.clear();
            state.roBlocks.clear();
            state.roBlockBasePage = 0ull;
            state.hotSubPageHashes.clear();
            state.piece16kHashes.clear();
            state.partialMeta.clear();
            state.streamingPoolRemapEpoch = g_streamingPoolRemapEpoch.load(std::memory_order_acquire);
            state.cachedContigValid = false;
            state.cachedContigXmemGen.store(0ull, std::memory_order_relaxed);
            state.cachedContigCpuBase = 0ull;
            state.cachedNoGpuWriteEpoch.store(UINT64_MAX, std::memory_order_relaxed);
            state.verifiedNonStreamDsSeq.store(0ull, std::memory_order_relaxed);
            state.verifiedNonStreamDsGlobalSeq.store(0ull, std::memory_order_relaxed);
            state.wholeBufferUniformWw = false;
            state.wholeBufferSubRangeAdvanced = false;
            state.wholeBufferWwJournal = nullptr;
            state.wholeBufferWwEpoch.store(0ull, std::memory_order_relaxed);
            state.InvalidateCleanSpans();
            state.initialized = true;
            return true;
        }

        const D3D12_RESOURCE_DESC desc = nativeBuffer->GetDesc();
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || desc.Width == 0ull) {
            return false;
        }
        D3D12_HEAP_PROPERTIES heap{};
        D3D12_HEAP_FLAGS heapFlags{};
        if (FAILED(nativeBuffer->GetHeapProperties(&heap, &heapFlags))) {
            return false;
        }

        const UINT64 effectiveSpan = (backingBytes > 0ull) ? (std::min)(desc.Width, backingBytes) : desc.Width;
        if (effectiveSpan == 0ull) {
            return false;
        }
        const UINT32 pageShift = (effectiveSpan <= kSmallPageBufferCapBytes) ? kSmallPageShift : kLargePageShift;
        const UINT64 pageSize = 1ull << pageShift;
        const UINT64 numPages64 = (effectiveSpan + pageSize - 1ull) >> pageShift;
        if (numPages64 == 0ull || numPages64 > 262144ull) {
            return false;
        }

        state.titleBaseAddr = titleBaseAddr;
        state.backingBytes = backingBytes;
        state.bufferWidth = desc.Width;
        pc_compat::GpuWrittenResourceTracker::Instance().RegisterNativeTitleSpan(
            nativeBuffer, titleBaseAddr, effectiveSpan);
        state.heapType = heap.Type;
        state.isCpuWritableHeap = IsCpuWritableHeap(heap);
        state.isReadbackHeap = (heap.Type == D3D12_HEAP_TYPE_READBACK);
        state.isInPlace = false;
        state.bindlessSkipKind.store(state.isReadbackHeap ? uint8_t{1u} : uint8_t{0u}, std::memory_order_release);
        state.wwUnsupported = false;
        state.preferWriteWatchOverRo = false;
        state.anyRoArmed = false;
        state.anyWwTracked = false;
        state.pageShift = pageShift;
        state.landed = false;
        state.pages.clear();
        state.roBlocks.clear();
        state.roBlockBasePage = 0ull;
        state.hotSubPageHashes.clear();
        state.piece16kHashes.clear();
        state.partialMeta.clear();
        state.streamingPoolRemapEpoch = g_streamingPoolRemapEpoch.load(std::memory_order_acquire);
        state.cachedContigValid = false;
        state.cachedContigXmemGen.store(0ull, std::memory_order_relaxed);
        state.cachedContigCpuBase = 0ull;
        state.cachedNoGpuWriteEpoch.store(UINT64_MAX, std::memory_order_relaxed);
        state.verifiedNonStreamDsSeq.store(0ull, std::memory_order_relaxed);
        state.verifiedNonStreamDsGlobalSeq.store(0ull, std::memory_order_relaxed);
        state.wholeBufferUniformWw = false;
        state.wholeBufferSubRangeAdvanced = false;
        state.wholeBufferWwJournal = nullptr;
        state.wholeBufferWwEpoch.store(0ull, std::memory_order_relaxed);
        state.wholeGpuRoVerifiedValid = false;
        state.wholeGpuRoVerifiedFirst = 0u;
        state.wholeGpuRoVerifiedLast = 0u;
        state.wholeGpuRoVerifiedCanonFirst = 0ull;
        state.wholeGpuRoVerifiedCanonLast = 0ull;
        state.wholeGpuRoVerifiedAltFirst = 0ull;
        state.wholeGpuRoVerifiedAltLast = 0ull;
        state.wholeGpuRoVerifiedFaultLogSeq.store(0ull, std::memory_order_relaxed);
        state.wholeGpuRoVerifiedDisarmSeq.store(0ull, std::memory_order_relaxed);
        state.InvalidateCleanSpans();

        state.initialized = true;

        if (state.isReadbackHeap) {
            return true;
        }
    }

    // Lazy GPU landing (LAND_LAZY): avoid allocating page-tracking tables or staging
    // uploads until the buffer is actually referenced by a command list.
    const bool hasValidCmdListForDefault =
        (ctx.cmdList != nullptr && (ctx.deferGpuCopyToPrologue || ctx.transferResources != nullptr) &&
         ctx.cmdList->GetType() != D3D12_COMMAND_LIST_TYPE_BUNDLE);
    const bool shouldDeferLazy =
        UmaBufferLazyLandingEnabled() &&
        !ctx.forceRescan &&
        !state.landed &&
        ((ctx.deferUntilReferenced && ctx.cmdList == nullptr) ||
         (!state.isCpuWritableHeap && ctx.cmdList == nullptr && ctx.transferResources == nullptr));
    if (shouldDeferLazy) {
        state.lazyRegistered = true;
        outDeferredLazy = true;
        return true;
    }
    if (!state.isCpuWritableHeap && !hasValidCmdListForDefault) {
        return true;
    }
    if (!state.isCpuWritableHeap && !state.landed) {
        if (pc_compat::GpuWrittenResourceTracker::Instance().IsWholeResourceWritten(nativeBuffer)) {
            outWholeGpuWrittenSkip = true;
            return true;
        }
    }

    const UINT64 effectiveSpan = (state.backingBytes > 0ull)
        ? (std::min)(state.bufferWidth, state.backingBytes)
        : state.bufferWidth;
    if (effectiveSpan == 0ull) {
        return false;
    }
    const UINT64 pageSize = 1ull << state.pageShift;
    const UINT64 numPages64 = (effectiveSpan + pageSize - 1ull) >> state.pageShift;
    if (numPages64 == 0ull || numPages64 > 262144ull) {
        return false;
    }

    const UINT64 initialRemapEpoch = g_streamingPoolRemapEpoch.load(std::memory_order_acquire);
    try {
        PageState initPage{};
        initPage.remapEpoch = initialRemapEpoch;
        state.pages.assign(static_cast<size_t>(numPages64), initPage);
    } catch (...) {
        return false;
    }
    state.hotSubPageHashes.clear();
    state.roBlocks.clear();
    state.roBlockBasePage = 0ull;
    state.piece16kHashes.clear();
    state.partialMeta.clear();
    state.streamingPoolRemapEpoch = initialRemapEpoch;
    state.cachedNoGpuWriteEpoch.store(UINT64_MAX, std::memory_order_relaxed);
    state.verifiedNonStreamDsSeq.store(0ull, std::memory_order_relaxed);
    state.verifiedNonStreamDsGlobalSeq.store(0ull, std::memory_order_relaxed);
    state.wholeBufferUniformWw = false;
    state.wholeBufferSubRangeAdvanced = false;
    state.wholeBufferWwJournal = nullptr;
    state.wholeBufferWwEpoch.store(0ull, std::memory_order_relaxed);
    state.InvalidateCleanSpans();
    state.landed = true;
    if (state.lazyRegistered) {
        g_stats.lazyLandedBuffers.fetch_add(1ull, std::memory_order_relaxed);
        state.lazyRegistered = false;
    }
    return true;
}

} // namespace uma_refresh_detail

using namespace uma_refresh_detail;

bool UmaBufferRefreshEnabled() noexcept
{
    static const bool s_enabled = []() noexcept -> bool {
        char val[16]{};
        const DWORD len = GetEnvironmentVariableA("PC_COMPAT_UMA_BUFFER_REFRESH", val, static_cast<DWORD>(sizeof(val)));
        if (len == 1u && val[0] == '0') {
            return false;
        }
        return true;
    }();
    return s_enabled;
}

bool UmaBufferLazyLandingEnabled() noexcept
{
    return pc_compat::IsLazyGpuLandingEnabled();
}

UINT64 UmaBufferRefreshRootSrvCapBytes() noexcept
{
    static const UINT64 s_cap = []() noexcept -> UINT64 {
        char val[32]{};
        const DWORD len = GetEnvironmentVariableA("PC_COMPAT_UMA_BUF_ROOT_SRV_MB", val, static_cast<DWORD>(sizeof(val)));
        if (len == 0u || len >= sizeof(val)) {
            return kDefaultRootSrvCapBytes;
        }
        char* endPtr = nullptr;
        const unsigned long long mb = std::strtoull(val, &endPtr, 10);
        if (endPtr == val || mb == 0ull) {
            return kDefaultRootSrvCapBytes;
        }
        if (mb > (kMaxRootSrvCapBytes >> 20u)) {
            return kMaxRootSrvCapBytes;
        }
        const UINT64 bytes = static_cast<UINT64>(mb) << 20u;
        return (std::max)(bytes, kMinRootSrvCapBytes);
    }();
    return s_cap;
}

bool ComputeBufferSrvByteRange(
    const D3D12_SHADER_RESOURCE_VIEW_DESC& srvDesc,
    UINT64 bufferWidth,
    UINT64& outOffset,
    UINT64& outBytes) noexcept
{
    outOffset = 0ull;
    outBytes = 0ull;
    if (srvDesc.ViewDimension != D3D12_SRV_DIMENSION_BUFFER || bufferWidth == 0ull) {
        return false;
    }
    const auto& buf = srvDesc.Buffer;
    UINT64 elemBytes = 0ull;
    if ((buf.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0) {
        elemBytes = 4ull;
    } else if (buf.StructureByteStride > 0u) {
        elemBytes = static_cast<UINT64>(buf.StructureByteStride);
    } else {
        elemBytes = BufferElementBytesForFormat(srvDesc.Format);
    }
    if (elemBytes == 0ull) {
        // Unknown format or default view: fall back to full buffer span.
        outOffset = 0ull;
        outBytes = bufferWidth;
        return true;
    }
    if (buf.FirstElement > UINT64_MAX / elemBytes) {
        return false;
    }
    const UINT64 byteOffset = buf.FirstElement * elemBytes;
    if (byteOffset >= bufferWidth) {
        return false;
    }
    const UINT64 avail = bufferWidth - byteOffset;
    UINT64 byteLen = avail;
    if (buf.NumElements > 0u) {
        const UINT64 requested = static_cast<UINT64>(buf.NumElements) * elemBytes;
        byteLen = (std::min)(avail, requested);
    }
    if (byteLen == 0ull) {
        return false;
    }
    outOffset = byteOffset;
    outBytes = byteLen;
    return true;
}

void ForgetUmaRefreshedBuffer(ID3D12Resource* nativeBuffer) noexcept
{
    if (!nativeBuffer) {
        return;
    }
    auto& shard = GetBufferShards()[ShardIndexFor(nativeBuffer)];
    // Fast shared-lock existence check: skip exclusive locking when retiring
    // buffers that were never tracked by UMA refresh.
    AcquireSRWLockShared(&shard.lock);
    const bool exists = (shard.entries.find(nativeBuffer) != shard.entries.end());
    ReleaseSRWLockShared(&shard.lock);
    if (!exists) {
        if (auto* tls = PeekTlsScratch(); tls != nullptr && tls->memoPtr != nullptr) {
            tls->memoPtr->InvalidateResource(nativeBuffer);
        }
        return;
    }

    std::shared_ptr<BufferState> removed;
    AcquireSRWLockExclusive(&shard.lock);
    if (const auto it = shard.entries.find(nativeBuffer); it != shard.entries.end()) {
        removed = std::move(it->second);
        if (removed) {
            // Mark state dead immediately while holding shard.lock so per-entry
            // weak_ptr caches (ListRefreshMemo / TableMemo) reject it without
            // triggering a global forget-epoch wipe of unrelated buffers.
            removed->alive.store(false, std::memory_order_release);
        }
        shard.entries.erase(it);
    }
    ReleaseSRWLockExclusive(&shard.lock);

    if (removed) {
        std::unique_lock<std::shared_mutex> stateLock(removed->syncMutex);
        if (removed->anyRoArmed && removed->titleBaseAddr >= 0x10000ull && !removed->pages.empty()) {
            auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
            UINT64 minCanon = UINT64_MAX;
            UINT64 maxCanon = 0ull;
            UINT64 minAlt = UINT64_MAX;
            UINT64 maxAlt = 0ull;
            auto disarmOneTitlePage = [&](UINT64 titlePage) noexcept {
                roGuard.DisarmRange(titlePage, kTitlePageBytes);
                const UINT64 canonPage = pc_compat::CanonicalizeStreamingPageAddress(titlePage);
                if (canonPage < minCanon) {
                    minCanon = canonPage;
                }
                if (canonPage > maxCanon) {
                    maxCanon = canonPage;
                }
                const UINT64 cpuAlias = pc_compat::TranslateScarlettUmaAlias(titlePage);
                if (cpuAlias >= 0x10000ull) {
                    const UINT64 aliasPage = cpuAlias & ~(kTitlePageBytes - 1ull);
                    if (aliasPage != titlePage) {
                        roGuard.DisarmRange(aliasPage, kTitlePageBytes);
                    }
                    if (aliasPage != canonPage) {
                        if (aliasPage < minAlt) {
                            minAlt = aliasPage;
                        }
                        if (aliasPage > maxAlt) {
                            maxAlt = aliasPage;
                        }
                    }
                }
            };
            if (!removed->roBlocks.empty()) {
                for (size_t b = 0u; b < removed->roBlocks.size(); ++b) {
                    if (removed->roBlocks[b].armed == 0u) {
                        continue;
                    }
                    const UINT64 titlePage = removed->roBlockBasePage + (static_cast<UINT64>(b) << 16u);
                    if (titlePage >= 0x10000ull) {
                        disarmOneTitlePage(titlePage);
                    }
                }
            } else {
                const UINT32 pageShift = removed->pageShift;
                UINT64 lastDisarmedPage = 0ull;
                for (size_t p = 0u; p < removed->pages.size(); ++p) {
                    if (!removed->pages[p].RoGuardTracked()) {
                        continue;
                    }
                    const UINT64 titlePage =
                        (removed->titleBaseAddr + (static_cast<UINT64>(p) << pageShift)) &
                        ~(kTitlePageBytes - 1ull);
                    if (titlePage >= 0x10000ull && titlePage != lastDisarmedPage) {
                        lastDisarmedPage = titlePage;
                        disarmOneTitlePage(titlePage);
                    }
                }
            }
            if (minCanon <= maxCanon) {
                GetRoDisarmTracker().RecordRange(
                    minCanon, maxCanon,
                    (minAlt <= maxAlt) ? minAlt : 0ull,
                    (minAlt <= maxAlt) ? maxAlt : 0ull);
            }
        }
    }

    if (auto* tls = PeekTlsScratch(); tls != nullptr && tls->memoPtr != nullptr) {
        tls->memoPtr->InvalidateResource(nativeBuffer);
    }
    // Drop any unsubmitted deferred prologue copies targeting the destroyed buffer.
    if (HasPendingUmaBufferPrologueUploads()) {
        // Forwarded to PendingUmaBufferUploadHub via internal helper below.
        extern void ForgetUmaBufferPrologueBuffer(ID3D12Resource* nativeBuffer) noexcept;
        ForgetUmaBufferPrologueBuffer(nativeBuffer);
    }
}

bool IsUmaBufferKnownSkipForBindless(const ID3D12Resource* nativeBuffer) noexcept
{
    if (!nativeBuffer) {
        return true;
    }
    auto& shard = GetBufferShards()[ShardIndexFor(nativeBuffer)];
    AcquireSRWLockShared(&shard.lock);
    uint8_t skipKind = 0u;
    if (const auto it = shard.entries.find(nativeBuffer); it != shard.entries.end() && it->second) {
        skipKind = it->second->bindlessSkipKind.load(std::memory_order_acquire);
    }
    ReleaseSRWLockShared(&shard.lock);
    return skipKind != 0u;
}

namespace {

void MarkCardDirtyRangeInternal(UINT64 titleOrCpuVa, UINT64 sizeBytes, bool countDirectStorageStat) noexcept
{
    if (titleOrCpuVa < 0x10000ull || sizeBytes == 0ull) {
        return;
    }
    const UINT64 end = (sizeBytes <= UINT64_MAX - titleOrCpuVa)
        ? (titleOrCpuVa + sizeBytes)
        : UINT64_MAX;
    const UINT64 firstPage = titleOrCpuVa & ~(kTitlePageBytes - 1ull);
    const UINT64 lastPage = (end - 1ull) & ~(kTitlePageBytes - 1ull);

    auto& tracker = GetDirectStorageDirtyTracker();
    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    // Serialize allocation and publication of epochs, not the GPU readers.
    // Otherwise a later writer can publish before an older writer marks its pages.
    AcquireSRWLockExclusive(&tracker.publicationLock);
    const UINT64 epoch = tracker.nextEpoch.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    bool anyNonStreaming = false;
    UINT64 minCanon = UINT64_MAX;
    UINT64 maxCanon = 0ull;
    UINT64 minAlt = UINT64_MAX;
    UINT64 maxAlt = 0ull;
    for (UINT64 page = firstPage; ; ) {
        // The guard resolves both streaming peers; do this once per page.
        roGuard.DisarmRange(page, kTitlePageBytes);
        const UINT64 canonicalKey = pc_compat::CanonicalizeStreamingPageAddress(page);
        tracker.MarkPage(canonicalKey, epoch);
        if (canonicalKey < minCanon) {
            minCanon = canonicalKey;
        }
        if (canonicalKey > maxCanon) {
            maxCanon = canonicalKey;
        }
        uint64_t poolAPage = 0ull;
        uint64_t poolBPage = 0ull;
        // DisarmRange above already disarms both streaming peers for each
        // page. Resolve only to classify the event and avoid disarming the
        // same alias again below.
        if (!pc_compat::ResolveStreamingPoolPeerPages(page, poolAPage, poolBPage)) {
            anyNonStreaming = true;
        }
        const UINT64 cpuAlias = pc_compat::TranslateScarlettUmaAlias(page);
        if (cpuAlias >= 0x10000ull) {
            const UINT64 cpuAliasPage = cpuAlias & ~(kTitlePageBytes - 1ull);
            if (cpuAliasPage != canonicalKey) {
                tracker.MarkPage(cpuAliasPage, epoch);
                if (!anyNonStreaming && !pc_compat::IsAddressInStreamingPagePool(cpuAliasPage, kTitlePageBytes)) {
                    anyNonStreaming = true;
                }
                if (cpuAliasPage < minAlt) {
                    minAlt = cpuAliasPage;
                }
                if (cpuAliasPage > maxAlt) {
                    maxAlt = cpuAliasPage;
                }
            }
            if (cpuAliasPage != page) {
                // Avoid duplicate RO-guard disarm when cpuAliasPage is already Pool A/B peer.
                if (cpuAliasPage != poolAPage && cpuAliasPage != poolBPage) {
                    roGuard.DisarmRange(cpuAliasPage, kTitlePageBytes);
                }
            }
        }
        if (page >= lastPage || page > UINT64_MAX - kTitlePageBytes) {
            break;
        }
        page += kTitlePageBytes;
    }
    if (minCanon <= maxCanon) {
        tracker.RecordRecentRange(
            epoch,
            minCanon,
            maxCanon,
            (minAlt <= maxAlt) ? minAlt : 0ull,
            (minAlt <= maxAlt) ? maxAlt : 0ull);
    } else {
        tracker.RecordRecentRange(epoch, 0ull, UINT64_MAX, 0ull, 0ull);
    }
    tracker.PublishEpoch(epoch);
    if (anyNonStreaming) {
        const UINT64 nsEpoch =
            tracker.nonStreamNextEpoch.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
        if (minCanon <= maxCanon) {
            tracker.RecordNonStreamingRecentRange(
                nsEpoch,
                minCanon,
                maxCanon,
                (minAlt <= maxAlt) ? minAlt : 0ull,
                (minAlt <= maxAlt) ? maxAlt : 0ull);
        } else {
            tracker.RecordNonStreamingRecentRange(nsEpoch, 0ull, UINT64_MAX, 0ull, 0ull);
        }
        tracker.PublishNonStreamingEpoch(nsEpoch);
    }
    ReleaseSRWLockExclusive(&tracker.publicationLock);
    if (countDirectStorageStat) {
        g_stats.directStorageDirtyMarks.fetch_add(1ull, std::memory_order_relaxed);
    }
}

} // namespace

void MarkDirectStorageDirtyRange(UINT64 titleOrCpuVa, UINT64 sizeBytes) noexcept
{
    MarkCardDirtyRangeInternal(titleOrCpuVa, sizeBytes, /*countDirectStorageStat=*/true);
}

void EnsureDirectStorageWriteNotifyHooked() noexcept
{
    EnsureDirectStorageNotifyConnected();
}

void InvalidateUmaBufferPoolRanges(
    const std::pair<UINT64, UINT64>* ranges,
    size_t count) noexcept
{
    if (count == 0u) {
        return;
    }
    auto& tracker = GetStreamingRemapTracker();
    AcquireSRWLockExclusive(&tracker.publicationLock);
    const UINT64 remapEpoch = g_nextStreamingPoolRemapEpoch.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    if (!ranges) {
        tracker.MarkBulk(remapEpoch);
    } else {
        tracker.MarkRanges(ranges, count, remapEpoch);
    }
    UINT64 cur = g_streamingPoolRemapEpoch.load(std::memory_order_relaxed);
    while (cur < remapEpoch &&
           !g_streamingPoolRemapEpoch.compare_exchange_weak(
               cur, remapEpoch, std::memory_order_release, std::memory_order_relaxed)) {
    }
    ReleaseSRWLockExclusive(&tracker.publicationLock);

    // Also record disarmed ranges in RoDisarmTracker so non-streaming RO-guarded spans
    // (which do not consult StreamingRemapTracker) immediately observe unmap disarms.
    auto& roDisarm = GetRoDisarmTracker();
    if (!ranges) {
        roDisarm.RecordBulk();
    } else {
        roDisarm.RecordRanges(ranges, count);
    }
}

UmaBufferRefreshStats SnapshotUmaBufferRefreshStats() noexcept
{
    UmaBufferRefreshStats s{};
    s.calls = g_stats.calls.load(std::memory_order_relaxed);
    s.uploadHeapSyncs = g_stats.uploadHeapSyncs.load(std::memory_order_relaxed);
    s.defaultHeapSyncs = g_stats.defaultHeapSyncs.load(std::memory_order_relaxed);
    s.uploadHeapBytes = g_stats.uploadHeapBytes.load(std::memory_order_relaxed);
    s.defaultHeapBytes = g_stats.defaultHeapBytes.load(std::memory_order_relaxed);
    s.writeWatchSkips = g_stats.writeWatchSkips.load(std::memory_order_relaxed);
    s.writeWatchDirty = g_stats.writeWatchDirty.load(std::memory_order_relaxed);
    s.hashSkips = g_stats.hashSkips.load(std::memory_order_relaxed);
    s.memoSkips = g_stats.memoSkips.load(std::memory_order_relaxed);
    s.gpuWrittenSkips = g_stats.gpuWrittenSkips.load(std::memory_order_relaxed);
    s.zeroPageSkips = g_stats.zeroPageSkips.load(std::memory_order_relaxed);
    s.gpuOnlySkips = g_stats.gpuOnlySkips.load(std::memory_order_relaxed);
    s.roGuardCleanSkips = g_stats.roGuardCleanSkips.load(std::memory_order_relaxed);
    s.roGuardFaults = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().FaultCount();
    s.directStorageDirtyMarks = g_stats.directStorageDirtyMarks.load(std::memory_order_relaxed);
    s.tableScans = g_stats.tableScans.load(std::memory_order_relaxed);
    s.tableBufferSrvsSeen = g_stats.tableBufferSrvsSeen.load(std::memory_order_relaxed);
    s.tableMemoHits = g_stats.tableMemoHits.load(std::memory_order_relaxed);
    s.tableSrvDedup = g_stats.tableSrvDedup.load(std::memory_order_relaxed);
    s.tableRefreshSpans = g_stats.tableRefreshSpans.load(std::memory_order_relaxed);
    s.bindlessHeapScans = g_stats.bindlessHeapScans.load(std::memory_order_relaxed);
    s.bindlessBufferSrvsSeen = g_stats.bindlessBufferSrvsSeen.load(std::memory_order_relaxed);
    s.errors = g_stats.errors.load(std::memory_order_relaxed);
    s.subPieceDiffUploads = g_stats.subPieceDiffUploads.load(std::memory_order_relaxed);
    s.subPieceSavedBytes = g_stats.subPieceSavedBytes.load(std::memory_order_relaxed);
    s.lazyLandDeferred = g_stats.lazyLandDeferred.load(std::memory_order_relaxed);
    s.lazyLandedBuffers = g_stats.lazyLandedBuffers.load(std::memory_order_relaxed);
    s.tableLayer1Hits = g_stats.tableLayer1Hits.load(std::memory_order_relaxed);
    s.tablePartialSpanSkips = g_stats.tablePartialSpanSkips.load(std::memory_order_relaxed);
    s.sharedLockHits = g_stats.sharedLockHits.load(std::memory_order_relaxed);
    s.hashHotSubPages = g_stats.hashHotSubPages.load(std::memory_order_relaxed);
    s.hashHotSubNoRoPages = g_stats.hashHotSubNoRoPages.load(std::memory_order_relaxed);
    s.hashHotSubArmFailPages = g_stats.hashHotSubArmFailPages.load(std::memory_order_relaxed);
    s.hashHotSubStreamPages = g_stats.hashHotSubStreamPages.load(std::memory_order_relaxed);
    s.hashFullNonStreamPages = g_stats.hashFullNonStreamPages.load(std::memory_order_relaxed);
    s.hashFullNonStreamNoRoPages = g_stats.hashFullNonStreamNoRoPages.load(std::memory_order_relaxed);
    s.hashFullNonStreamArmFailPages = g_stats.hashFullNonStreamArmFailPages.load(std::memory_order_relaxed);
    s.hashFullNonStreamCooldownPages = g_stats.hashFullNonStreamCooldownPages.load(std::memory_order_relaxed);
    s.hashFullStreamPages = g_stats.hashFullStreamPages.load(std::memory_order_relaxed);
    s.hashPartialGpuPages = g_stats.hashPartialGpuPages.load(std::memory_order_relaxed);
    s.hashBackedOffRoPages = g_stats.hashBackedOffRoPages.load(std::memory_order_relaxed);
    s.profTblScanTicks = g_stats.profTblScanTicks.load(std::memory_order_relaxed);
    s.profRangeMemoTicks = g_stats.profRangeMemoTicks.load(std::memory_order_relaxed);
    s.profRangeLockTicks = g_stats.profRangeLockTicks.load(std::memory_order_relaxed);
    s.profRangeSharedTicks = g_stats.profRangeSharedTicks.load(std::memory_order_relaxed);
    s.profRangeCleanTicks = g_stats.profRangeCleanTicks.load(std::memory_order_relaxed);
    s.profRangeWwTicks = g_stats.profRangeWwTicks.load(std::memory_order_relaxed);
    s.profRangeLoopTicks = g_stats.profRangeLoopTicks.load(std::memory_order_relaxed);
    s.profRangeHashTicks = g_stats.profRangeHashTicks.load(std::memory_order_relaxed);
    s.profRangeUploadTicks = g_stats.profRangeUploadTicks.load(std::memory_order_relaxed);
    s.profExclCalls = g_stats.profExclCalls.load(std::memory_order_relaxed);
    s.profWwCalls = g_stats.profWwCalls.load(std::memory_order_relaxed);
    s.profRoArmCalls = g_stats.profRoArmCalls.load(std::memory_order_relaxed);
    s.profRoLoopCleanPages = g_stats.profRoLoopCleanPages.load(std::memory_order_relaxed);
    s.profRevalCalls = g_stats.profRevalCalls.load(std::memory_order_relaxed);
    s.profTableMemoStores = g_stats.profTableMemoStores.load(std::memory_order_relaxed);
    s.profTableMemoSpanOvf = g_stats.profTableMemoSpanOvf.load(std::memory_order_relaxed);
    return s;
}

bool FormatUmaBufferRefreshTelemetry(char* outBuf, size_t outBufBytes) noexcept
{
    if (!outBuf || outBufBytes == 0u) {
        return false;
    }
    const UmaBufferRefreshStats s = SnapshotUmaBufferRefreshStats();
    constexpr double kMiB = 1024.0 * 1024.0;
    const int n = std::snprintf(
        outBuf, outBufBytes,
        "calls=%llu upSync=%llu(%.2fMB) defSync=%llu(%.2fMB) "
        "skip(ww=%llu wwDirty=%llu gpuOnly=%llu roClean=%llu roFault=%llu hash=%llu memo=%llu gpuWr=%llu zero=%llu) "
        "opt(pieceDiff=%llu(%.2fMB) lazy=%llu/%llu) "
        "dsMarks=%llu tbl(scans=%llu bufSrvs=%llu) bindless(scans=%llu bufSrvs=%llu) err=%llu "
        "tableOpt(memo=%llu dedup=%llu spans=%llu) "
        "umaDiag(l1=%llu part=%llu sh=%llu hSub=%llu[noRo=%llu fail=%llu str=%llu] "
        "hNonS=%llu[noRo=%llu fail=%llu cool=%llu] hStr=%llu hPart=%llu hBack=%llu)",
        static_cast<unsigned long long>(s.calls),
        static_cast<unsigned long long>(s.uploadHeapSyncs),
        static_cast<double>(s.uploadHeapBytes) / kMiB,
        static_cast<unsigned long long>(s.defaultHeapSyncs),
        static_cast<double>(s.defaultHeapBytes) / kMiB,
        static_cast<unsigned long long>(s.writeWatchSkips),
        static_cast<unsigned long long>(s.writeWatchDirty),
        static_cast<unsigned long long>(s.gpuOnlySkips),
        static_cast<unsigned long long>(s.roGuardCleanSkips),
        static_cast<unsigned long long>(s.roGuardFaults),
        static_cast<unsigned long long>(s.hashSkips),
        static_cast<unsigned long long>(s.memoSkips),
        static_cast<unsigned long long>(s.gpuWrittenSkips),
        static_cast<unsigned long long>(s.zeroPageSkips),
        static_cast<unsigned long long>(s.subPieceDiffUploads),
        static_cast<double>(s.subPieceSavedBytes) / kMiB,
        static_cast<unsigned long long>(s.lazyLandedBuffers),
        static_cast<unsigned long long>(s.lazyLandDeferred),
        static_cast<unsigned long long>(s.directStorageDirtyMarks),
        static_cast<unsigned long long>(s.tableScans),
        static_cast<unsigned long long>(s.tableBufferSrvsSeen),
        static_cast<unsigned long long>(s.bindlessHeapScans),
        static_cast<unsigned long long>(s.bindlessBufferSrvsSeen),
        static_cast<unsigned long long>(s.errors),
        static_cast<unsigned long long>(s.tableMemoHits),
        static_cast<unsigned long long>(s.tableSrvDedup),
        static_cast<unsigned long long>(s.tableRefreshSpans),
        static_cast<unsigned long long>(s.tableLayer1Hits),
        static_cast<unsigned long long>(s.tablePartialSpanSkips),
        static_cast<unsigned long long>(s.sharedLockHits),
        static_cast<unsigned long long>(s.hashHotSubPages),
        static_cast<unsigned long long>(s.hashHotSubNoRoPages),
        static_cast<unsigned long long>(s.hashHotSubArmFailPages),
        static_cast<unsigned long long>(s.hashHotSubStreamPages),
        static_cast<unsigned long long>(s.hashFullNonStreamPages),
        static_cast<unsigned long long>(s.hashFullNonStreamNoRoPages),
        static_cast<unsigned long long>(s.hashFullNonStreamArmFailPages),
        static_cast<unsigned long long>(s.hashFullNonStreamCooldownPages),
        static_cast<unsigned long long>(s.hashFullStreamPages),
        static_cast<unsigned long long>(s.hashPartialGpuPages),
        static_cast<unsigned long long>(s.hashBackedOffRoPages));
    if (n < 0 || static_cast<size_t>(n) >= outBufBytes) {
        outBuf[0] = 0;
        return false;
    }
    return true;
}

bool FormatUmaBufferRefreshProfTelemetry(char* outBuf, size_t outBufBytes, double msPerTick) noexcept
{
    if (!outBuf || outBufBytes == 0u) {
        return false;
    }
    const UmaBufferRefreshStats s = SnapshotUmaBufferRefreshStats();
    const auto xr = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().SnapshotXmemRoDiagStats();
    const int n = std::snprintf(
        outBuf, outBufBytes,
        "tblScan=%.2fms memo=%.2fms lock=%.2fms sh=%.2fms clean=%.2fms ww=%.2fms loop=%.2fms hash=%.2fms up=%.2fms "
        "cnt(excl=%llu wwCall=%llu roArm=%llu roLoop=%llu reval=%llu tmStore=%llu tmOvf=%llu) "
        "xRoOk(a1=%llu a2=%llu a3p=%llu) "
        "xRoFail(api=%llu map=%llu sz=%llu def=%llu unc=%llu chk=%llu inv=%llu ovr=%llu cap=%llu slt=%llu cld=%llu nrw=%llu vp=%llu flt=%llu gen=%llu)",
        static_cast<double>(s.profTblScanTicks) * msPerTick,
        static_cast<double>(s.profRangeMemoTicks) * msPerTick,
        static_cast<double>(s.profRangeLockTicks) * msPerTick,
        static_cast<double>(s.profRangeSharedTicks) * msPerTick,
        static_cast<double>(s.profRangeCleanTicks) * msPerTick,
        static_cast<double>(s.profRangeWwTicks) * msPerTick,
        static_cast<double>(s.profRangeLoopTicks) * msPerTick,
        static_cast<double>(s.profRangeHashTicks) * msPerTick,
        static_cast<double>(s.profRangeUploadTicks) * msPerTick,
        static_cast<unsigned long long>(s.profExclCalls),
        static_cast<unsigned long long>(s.profWwCalls),
        static_cast<unsigned long long>(s.profRoArmCalls),
        static_cast<unsigned long long>(s.profRoLoopCleanPages),
        static_cast<unsigned long long>(s.profRevalCalls),
        static_cast<unsigned long long>(s.profTableMemoStores),
        static_cast<unsigned long long>(s.profTableMemoSpanOvf),
        static_cast<unsigned long long>(xr.okAlias1),
        static_cast<unsigned long long>(xr.okAlias2),
        static_cast<unsigned long long>(xr.okAlias3Plus),
        static_cast<unsigned long long>(xr.failNoApi),
        static_cast<unsigned long long>(xr.failNoMap),
        static_cast<unsigned long long>(xr.failViewSz),
        static_cast<unsigned long long>(xr.failDefer),
        static_cast<unsigned long long>(xr.failUncomm),
        static_cast<unsigned long long>(xr.failChunk),
        static_cast<unsigned long long>(xr.failInvAlias),
        static_cast<unsigned long long>(xr.failOverAlias),
        static_cast<unsigned long long>(xr.failMaxArmed),
        static_cast<unsigned long long>(xr.failSlotFull),
        static_cast<unsigned long long>(xr.failCooldown),
        static_cast<unsigned long long>(xr.failNotRw),
        static_cast<unsigned long long>(xr.failVprot),
        static_cast<unsigned long long>(xr.failFaultedMid),
        static_cast<unsigned long long>(xr.failPostGen));
    if (n < 0 || static_cast<size_t>(n) >= outBufBytes) {
        outBuf[0] = 0;
        return false;
    }
    return true;
}

namespace {

class PendingUmaBufferUploadHub final {
public:
    static PendingUmaBufferUploadHub& Instance() noexcept
    {
        static PendingUmaBufferUploadHub* s_hub = new PendingUmaBufferUploadHub();
        return *s_hub;
    }

    bool HasPending() const noexcept
    {
        return pendingCount_.load(std::memory_order_acquire) != 0u;
    }

    bool Enqueue(
        ID3D12Device* device,
        ID3D12Resource* dstBuffer,
        ID3D12Resource* srcStaging,
        UINT64 stagingOffset,
        std::span<const uma_refresh_detail::DirtySlice> slices) noexcept
    {
        if (!device || !dstBuffer || !srcStaging || slices.empty()) {
            return false;
        }
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            pending_.reserve(pending_.size() + slices.size());
            for (const auto& s : slices) {
                if (s.bytes == 0ull) {
                    continue;
                }
                PendingCopy copy{};
                copy.device = device;
                copy.dst = dstBuffer;
                copy.src = srcStaging;
                copy.dstOffset = s.dstOffset;
                copy.srcOffset = stagingOffset + static_cast<UINT64>(s.payloadOffset);
                copy.bytes = s.bytes;
                pending_.push_back(std::move(copy));
            }
            pendingCount_.store(static_cast<uint32_t>(pending_.size()), std::memory_order_release);
            return true;
        } catch (...) {
            return false;
        }
    }

    void ForgetBuffer(ID3D12Resource* dstBuffer) noexcept
    {
        if (!dstBuffer || pendingCount_.load(std::memory_order_acquire) == 0u) {
            return;
        }
        std::vector<PendingCopy> dropped;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            size_t writeIdx = 0u;
            for (size_t i = 0u; i < pending_.size(); ++i) {
                if (pending_[i].dst.Get() == dstBuffer) {
                    try {
                        dropped.push_back(std::move(pending_[i]));
                    } catch (...) {
                    }
                } else {
                    if (writeIdx != i) {
                        pending_[writeIdx] = std::move(pending_[i]);
                    }
                    ++writeIdx;
                }
            }
            pending_.resize(writeIdx);
            pendingCount_.store(static_cast<uint32_t>(pending_.size()), std::memory_order_release);
        }
        // Release dropped ComPtrs outside mutex_.
        dropped.clear();
    }

    HRESULT PrepareUpload(
        ID3D12Device* desktopDevice,
        D3D12_COMMAND_LIST_TYPE queueType,
        UmaBufferPrologueUpload& outUpload) noexcept
    {
        outUpload = {};
        if (!desktopDevice) {
            return E_INVALIDARG;
        }
        if (pendingCount_.load(std::memory_order_acquire) == 0u) {
            return S_FALSE;
        }
        if (queueType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
            queueType != D3D12_COMMAND_LIST_TYPE_COMPUTE &&
            queueType != D3D12_COMMAND_LIST_TYPE_COPY) {
            return E_INVALIDARG;
        }

        std::vector<PendingCopy> drained;
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            if (pending_.empty()) {
                pendingCount_.store(0u, std::memory_order_release);
                return S_FALSE;
            }
            drained.reserve(pending_.size());
            size_t keepIdx = 0u;
            for (size_t i = 0u; i < pending_.size(); ++i) {
                if (pending_[i].device == desktopDevice) {
                    drained.push_back(std::move(pending_[i]));
                } else {
                    if (keepIdx != i) {
                        pending_[keepIdx] = std::move(pending_[i]);
                    }
                    ++keepIdx;
                }
            }
            pending_.resize(keepIdx);
            pendingCount_.store(static_cast<uint32_t>(pending_.size()), std::memory_order_release);
        } catch (...) {
            return E_OUTOFMEMORY;
        }
        if (drained.empty()) {
            return S_FALSE;
        }

        const auto requeueDrained = [&]() noexcept {
            try {
                std::lock_guard<std::mutex> lock(mutex_);
                if (pending_.empty()) {
                    pending_.swap(drained);
                } else {
                    drained.reserve(drained.size() + pending_.size());
                    for (auto& existing : pending_) {
                        drained.push_back(std::move(existing));
                    }
                    pending_.swap(drained);
                }
                pendingCount_.store(static_cast<uint32_t>(pending_.size()), std::memory_order_release);
            } catch (...) {
            }
        };

        ComPtr<pc_compat::pool_core::ResourcePoolLeaseToken> recorderLease;
        HRESULT hr = recorderPool_.Acquire(
            desktopDevice, queueType, outUpload.allocator, outUpload.list, recorderLease);
        if (FAILED(hr) || !outUpload.list || !outUpload.allocator) {
            outUpload = {};
            requeueDrained();
            return FAILED(hr) ? hr : E_FAIL;
        }

        try {
            std::vector<ID3D12Resource*> uniqueDsts;
            uniqueDsts.reserve(drained.size());
            std::vector<IUnknown*> keepRaw;
            keepRaw.reserve(drained.size() * 2u + 2u);
            outUpload.keepAliveRefs.reserve(drained.size() * 2u + 2u);

            const auto retainUnique = [&](IUnknown* obj) {
                if (!obj) {
                    return;
                }
                if (std::find(keepRaw.begin(), keepRaw.end(), obj) != keepRaw.end()) {
                    return;
                }
                keepRaw.push_back(obj);
                outUpload.keepAliveRefs.emplace_back(obj);
            };

            retainUnique(outUpload.allocator.Get());
            if (recorderLease) {
                retainUnique(recorderLease.Get());
            }
            for (const auto& c : drained) {
                if (!c.dst || !c.src || c.bytes == 0ull) {
                    continue;
                }
                outUpload.list->CopyBufferRegion(
                    c.dst.Get(), c.dstOffset, c.src.Get(), c.srcOffset, c.bytes);
                if (std::find(uniqueDsts.begin(), uniqueDsts.end(), c.dst.Get()) == uniqueDsts.end()) {
                    uniqueDsts.push_back(c.dst.Get());
                }
                retainUnique(c.dst.Get());
                retainUnique(c.src.Get());
            }
            // Buffers implicitly promote from COMMON -> COPY_DEST on first CopyBufferRegion.
            // Explicitly transition COPY_DEST -> COMMON before Close() so subsequent command
            // lists in the same ExecuteCommandLists batch observe the COMMON invariant.
            if (!uniqueDsts.empty()) {
                std::vector<D3D12_RESOURCE_BARRIER> barriers;
                barriers.reserve(uniqueDsts.size());
                for (ID3D12Resource* dst : uniqueDsts) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                    b.Transition.pResource = dst;
                    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                    barriers.push_back(b);
                }
                outUpload.list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
            }
            hr = outUpload.list->Close();
            if (FAILED(hr)) {
                outUpload = {};
                requeueDrained();
                return hr;
            }
            if (recorderLease) {
                recorderLease->MarkClosed(true);
            }
            outUpload.keepAlive = std::move(keepRaw);
            outUpload.copyCount = static_cast<UINT>(drained.size());
            return S_OK;
        } catch (...) {
            outUpload = {};
            requeueDrained();
            return E_OUTOFMEMORY;
        }
    }

    void NoteSubmitted(
        ID3D12Device* desktopDevice,
        ID3D12CommandQueue* submitQueue,
        ID3D12Fence* fence,
        UINT64 fenceValue) noexcept
    {
        if (!desktopDevice || !submitQueue || !fence || fenceValue == 0ull) {
            return;
        }
        std::vector<ComPtr<ID3D12Fence>> retiredFences;
        {
            std::lock_guard<std::mutex> lock(fenceMutex_);
            bool updated = false;
            for (size_t i = 0u; i < lastSubmits_.size();) {
                auto& entry = lastSubmits_[i];
                if (entry.device == desktopDevice && entry.queue == submitQueue) {
                    if (entry.fence.Get() != fence) {
                        try { retiredFences.push_back(std::move(entry.fence)); } catch (...) {}
                        entry.fence = fence;
                    }
                    if (fenceValue > entry.value) {
                        entry.value = fenceValue;
                    }
                    updated = true;
                    ++i;
                    continue;
                }
                const UINT64 completed = entry.fence ? entry.fence->GetCompletedValue() : UINT64_MAX;
                if (completed != UINT64_MAX && completed >= entry.value) {
                    try { retiredFences.push_back(std::move(entry.fence)); } catch (...) {}
                    lastSubmits_.erase(lastSubmits_.begin() + static_cast<std::ptrdiff_t>(i));
                    continue;
                }
                ++i;
            }
            if (!updated) {
                try {
                    LastSubmitFence next{};
                    next.device = desktopDevice;
                    next.queue = submitQueue;
                    next.fence = fence;
                    next.value = fenceValue;
                    lastSubmits_.push_back(std::move(next));
                } catch (...) {
                }
            }
            activeFenceCount_.store(static_cast<uint32_t>(lastSubmits_.size()), std::memory_order_release);
        }
    }

    HRESULT WaitCrossQueue(
        ID3D12Device* desktopDevice,
        ID3D12CommandQueue* submitQueue) noexcept
    {
        if (!desktopDevice || !submitQueue ||
            activeFenceCount_.load(std::memory_order_acquire) == 0u) {
            return S_OK;
        }
        std::vector<std::pair<ComPtr<ID3D12Fence>, UINT64>> waits;
        std::vector<ComPtr<ID3D12Fence>> retiredFences;
        {
            std::lock_guard<std::mutex> lock(fenceMutex_);
            for (size_t i = 0u; i < lastSubmits_.size();) {
                auto& entry = lastSubmits_[i];
                const UINT64 completed = entry.fence ? entry.fence->GetCompletedValue() : UINT64_MAX;
                if (completed != UINT64_MAX && completed >= entry.value) {
                    try { retiredFences.push_back(std::move(entry.fence)); } catch (...) {}
                    lastSubmits_.erase(lastSubmits_.begin() + static_cast<std::ptrdiff_t>(i));
                    continue;
                }
                if (entry.device == desktopDevice && entry.queue != submitQueue && entry.fence) {
                    try {
                        waits.emplace_back(entry.fence, entry.value);
                    } catch (...) {
                        return E_OUTOFMEMORY;
                    }
                }
                ++i;
            }
            activeFenceCount_.store(static_cast<uint32_t>(lastSubmits_.size()), std::memory_order_release);
        }
        HRESULT hr = S_OK;
        for (const auto& [fence, value] : waits) {
            const HRESULT waitHr = submitQueue->Wait(fence.Get(), value);
            if (FAILED(waitHr) && SUCCEEDED(hr)) {
                hr = waitHr;
            }
        }
        return hr;
    }

    void ForgetQueue(ID3D12CommandQueue* queue) noexcept
    {
        if (!queue || activeFenceCount_.load(std::memory_order_acquire) == 0u) {
            return;
        }
        std::vector<ComPtr<ID3D12Fence>> retiredFences;
        {
            std::lock_guard<std::mutex> lock(fenceMutex_);
            for (size_t i = 0u; i < lastSubmits_.size();) {
                if (lastSubmits_[i].queue == queue) {
                    try { retiredFences.push_back(std::move(lastSubmits_[i].fence)); } catch (...) {}
                    lastSubmits_.erase(lastSubmits_.begin() + static_cast<std::ptrdiff_t>(i));
                } else {
                    ++i;
                }
            }
            activeFenceCount_.store(static_cast<uint32_t>(lastSubmits_.size()), std::memory_order_release);
        }
    }

    void ForgetDevice(ID3D12Device* device) noexcept
    {
        if (!device) {
            return;
        }
        std::vector<PendingCopy> droppedCopies;
        bool remainingEmpty = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            size_t writeIdx = 0u;
            for (size_t i = 0u; i < pending_.size(); ++i) {
                if (pending_[i].device == device) {
                    try { droppedCopies.push_back(std::move(pending_[i])); } catch (...) {}
                } else {
                    if (writeIdx != i) {
                        pending_[writeIdx] = std::move(pending_[i]);
                    }
                    ++writeIdx;
                }
            }
            pending_.resize(writeIdx);
            remainingEmpty = pending_.empty();
            pendingCount_.store(static_cast<uint32_t>(pending_.size()), std::memory_order_release);
        }
        droppedCopies.clear();

        std::vector<ComPtr<ID3D12Fence>> retiredFences;
        {
            std::lock_guard<std::mutex> lock(fenceMutex_);
            for (size_t i = 0u; i < lastSubmits_.size();) {
                if (lastSubmits_[i].device == device) {
                    try { retiredFences.push_back(std::move(lastSubmits_[i].fence)); } catch (...) {}
                    lastSubmits_.erase(lastSubmits_.begin() + static_cast<std::ptrdiff_t>(i));
                } else {
                    ++i;
                }
            }
            activeFenceCount_.store(static_cast<uint32_t>(lastSubmits_.size()), std::memory_order_release);
        }
        retiredFences.clear();
        if (remainingEmpty) {
            recorderPool_.Clear();
        }
    }

private:
    struct PendingCopy {
        ID3D12Device* device = nullptr;
        ComPtr<ID3D12Resource> dst;
        ComPtr<ID3D12Resource> src;
        UINT64 dstOffset = 0ull;
        UINT64 srcOffset = 0ull;
        UINT64 bytes = 0ull;
    };

    struct LastSubmitFence {
        ID3D12Device* device = nullptr;
        ID3D12CommandQueue* queue = nullptr;
        ComPtr<ID3D12Fence> fence;
        UINT64 value = 0ull;
    };

    std::mutex mutex_;
    std::vector<PendingCopy> pending_;
    std::atomic<uint32_t> pendingCount_{0u};

    std::mutex fenceMutex_;
    std::vector<LastSubmitFence> lastSubmits_;
    std::atomic<uint32_t> activeFenceCount_{0u};

    pc_compat::pool_core::CommandRecorderPool recorderPool_{16u};
};

} // namespace

void ForgetUmaBufferPrologueBuffer(ID3D12Resource* nativeBuffer) noexcept
{
    PendingUmaBufferUploadHub::Instance().ForgetBuffer(nativeBuffer);
}

namespace uma_refresh_detail {

bool EnqueueUmaBufferPrologueCopies(
    ID3D12Device* device,
    ID3D12Resource* dstBuffer,
    ID3D12Resource* srcStaging,
    UINT64 stagingOffset,
    std::span<const DirtySlice> slices) noexcept
{
    return PendingUmaBufferUploadHub::Instance().Enqueue(
        device, dstBuffer, srcStaging, stagingOffset, slices);
}

} // namespace uma_refresh_detail

bool HasPendingUmaBufferPrologueUploads() noexcept
{
    return PendingUmaBufferUploadHub::Instance().HasPending();
}

HRESULT PrepareUmaBufferPrologueUpload(
    ID3D12Device* desktopDevice,
    D3D12_COMMAND_LIST_TYPE queueType,
    UmaBufferPrologueUpload& outUpload) noexcept
{
    return PendingUmaBufferUploadHub::Instance().PrepareUpload(desktopDevice, queueType, outUpload);
}

void NoteUmaBufferPrologueSubmitted(
    ID3D12Device* desktopDevice,
    ID3D12CommandQueue* submitQueue,
    ID3D12Fence* fence,
    UINT64 fenceValue) noexcept
{
    PendingUmaBufferUploadHub::Instance().NoteSubmitted(desktopDevice, submitQueue, fence, fenceValue);
}

HRESULT WaitForCrossQueueUmaBufferUploads(
    ID3D12Device* desktopDevice,
    ID3D12CommandQueue* submitQueue) noexcept
{
    return PendingUmaBufferUploadHub::Instance().WaitCrossQueue(desktopDevice, submitQueue);
}

void ForgetUmaBufferPrologueQueue(ID3D12CommandQueue* queue) noexcept
{
    PendingUmaBufferUploadHub::Instance().ForgetQueue(queue);
}

void ForgetUmaBufferPrologueDevice(ID3D12Device* device) noexcept
{
    PendingUmaBufferUploadHub::Instance().ForgetDevice(device);
    uma_refresh_detail::LiveStagingBlockRegistry::Instance().ForgetDevice(device);
    if (device) {
        uma_refresh_detail::g_resetEpoch.fetch_add(1ull, std::memory_order_acq_rel);
    }
}

} // namespace pc_compat::d3d12_internal
