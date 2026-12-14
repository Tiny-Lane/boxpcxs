#include "uma_buffer_refresh_internal.h"
#include "uma_sync_shared.h"

#include "../../../common/phase_profile_clock.h"
#include "../../../common/scarlett_native_unwrap.h"
#include "../../../xmem/xmem_region_metadata.h"
#include "../../scarlett_resource_proxy.h"
#include "../../scarlett_resource_registry.h"
#include "../../scarlett_sync_diagnostics.h"
#include "../../memory/scarlett_mapped_identity.h"
#include "../../memory/scarlett_memory_domains.h"
#include "../../memory/scarlett_resource_pool_core.h"
#include "../../memory/scarlett_texture_readback.h"
#include "../../memory/scarlett_writable_buffer_tiles.h"
#include "../../memory/scarlett_writable_buffer_use.h"
#include "../../srv_backing/srv_backing_xcrdapi_notify.h"
#include "../../uma_upload/uma_auxiliary_queue_wait.h"
#include "../../uma_upload/uma_upload_memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <forward_list>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#include <intrin.h>
#endif
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal {
namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT64 kDefaultRootSrvCapBytes = 16ull * 1024ull * 1024ull;
constexpr UINT64 kMinRootSrvCapBytes = 256ull * 1024ull;
constexpr UINT64 kMaxRootSrvCapBytes = 256ull * 1024ull * 1024ull;
constexpr UINT64 kInitialStagingBlockBytes = 1024ull * 1024ull;
constexpr UINT64 kMaxStagingBlockBytes = 4ull * 1024ull * 1024ull;
constexpr UINT64 kDedicatedStagingThresholdBytes = 2ull * 1024ull * 1024ull;
constexpr size_t kShardCount = 64u;
static_assert((kShardCount & (kShardCount - 1u)) == 0u);
constexpr UINT64 kMaxRadixWalkPages = 4096ull;

void StampResolvedDirectStorageSpan(UINT64 va, UINT64 bytes, bool includeAliases) noexcept;

#if defined(BOXPCXS_TEST_FAULT_INJECTION)
thread_local int g_submissionCollectBucketsBeforeFailure = -1;
#endif

void OnUnifiedXcrdapiRangeWritten(uint64_t va, uint64_t byteSize) noexcept
{
    // The shared push consumer has already resolved the alias spans.
    StampResolvedDirectStorageSpan(va, byteSize, false);
}

void OnUnifiedXcrdapiOverflow() noexcept
{
    pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().DisarmAll();
    auto& radix = pc_compat::UmaPageEpochRadix::SharedInstance();
    pc_compat::UmaPageEpochRadix::ScopedStamp stamp(radix);
    radix.StampGlobal(stamp.Epoch());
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
    std::unordered_map<const ID3D12Resource*, std::shared_ptr<uma_refresh_detail::BufferSyncRecord>> entries;
    // Multiple title windows can be live on the same native backing. Each
    // projection tracks its own dirty pages and submission state.
    std::unordered_multimap<const ID3D12Resource*, std::shared_ptr<uma_refresh_detail::BufferSyncRecord>> projected;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

size_t ShardIndexFor(const void* ptr) noexcept
{
    uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr)) >> 4u;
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

// Per-command-list deferred buffer reference bucket.
// Keeps recording O(1) via a tiny open-addressed index table while retaining references
// across submissions so command-list replay remains coherent.
struct ListDeferredBucket {
    static constexpr size_t kIndexSlots = 128u;
    static constexpr size_t kGpuWriteIndexSlots = 64u;
    static_assert((kIndexSlots & (kIndexSlots - 1u)) == 0u);
    static_assert((kGpuWriteIndexSlots & (kGpuWriteIndexSlots - 1u)) == 0u);

    SRWLOCK lock = SRWLOCK_INIT;
    ID3D12Device* device = nullptr;
    // The recorder's weak cache can read this immutable key without the
    // bucket lock. A sealed segment has a new map key and rejects recording.
    const void* recordingListKey = nullptr;
    UINT64 listIdentity = 0ull;
    UINT64 listGeneration = 0ull;
    // Age hint read only by capacity governance and written by collection paths: writes hold the bucket shared lock while reads hold the registry
    // exclusive lock, so access crosses synchronization domains; use relaxed atomics (ordering hint only, no ordering guarantee needed).
    std::atomic<UINT64> lastTouchSeq{0ull};
    // Set under the exclusive lock when reclaiming a bucket or sealing one
    // for a different command list. Borrowed recording caches must resolve again.
    std::atomic<bool> detached{false};
    uint32_t indexGen = 1u;
    struct IndexSlot {
        const ID3D12Resource* res = nullptr;
        uint32_t refIdx = 0u;
        uint32_t gen = 0u;
    };
    std::array<IndexSlot, kIndexSlots> index{};
    std::array<IndexSlot, kGpuWriteIndexSlots> gpuWriteIndex{};
    std::vector<uma_refresh_detail::DeferredBufferRef> refs;
    std::vector<std::shared_ptr<const uma_refresh_detail::BindlessDeferredAccessPlan>> bindlessPlans;
    std::vector<DeferredGpuWriteRange> gpuWrites;

    void ClearRefsLocked(ID3D12Device* newDevice, UINT64 newIdentity, UINT64 newGen) noexcept
    {
        device = newDevice;
        listIdentity = newIdentity;
        listGeneration = newGen;
        refs.clear();
        bindlessPlans.clear();
        gpuWrites.clear();
        ++indexGen;
        if (indexGen == 0u) {
            for (auto& s : index) {
                s.gen = 0u;
            }
            for (auto& s : gpuWriteIndex) {
                s.gen = 0u;
            }
            indexGen = 1u;
        }
    }

    // Whether replayable authoritative refs or GPU writes are still held: true when any live record has a valid ref,
    // or any gpuWrite is valid. Capacity governance may only reclaim buckets for which this predicate is false.
    [[nodiscard]] bool HasAuthoritativeContentLocked() const noexcept
    {
        for (const auto& r : refs) {
            if (r.nativeBuffer && r.end > r.begin && !r.record.expired()) {
                return true;
            }
        }
        for (const auto& plan : bindlessPlans) {
            for (const auto& r : plan->refs) {
                if (!r.record.expired()) return true;
            }
        }
        for (const auto& w : gpuWrites) {
            if (w.resource && w.end > w.begin) {
                return true;
            }
        }
        return false;
    }

    bool AddGpuWriteLocked(ID3D12Resource* resource, UINT64 begin, UINT64 end) noexcept
    {
        if (!resource || end <= begin) {
            return true;
        }
        uint64_t h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(resource)) >> 4u;
        h ^= h >> 33u;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33u;
        const size_t mask = kGpuWriteIndexSlots - 1u;
        const size_t start = static_cast<size_t>(h) & mask;
        size_t emptySlot = kGpuWriteIndexSlots;
        for (size_t probe = 0u; probe < 8u; ++probe) {
            auto& slot = gpuWriteIndex[(start + probe) & mask];
            if (slot.gen != indexGen) {
                if (emptySlot == kGpuWriteIndexSlots) {
                    emptySlot = (start + probe) & mask;
                }
                break;
            }
            if (slot.res == resource && slot.refIdx < gpuWrites.size()) {
                auto& existing = gpuWrites[slot.refIdx];
                if (existing.resource == resource && begin <= existing.end && end >= existing.begin) {
                    existing.begin = (std::min)(existing.begin, begin);
                    existing.end = (std::max)(existing.end, end);
                    return true;
                }
            }
        }
        const size_t scanBack = (gpuWrites.size() > 16u) ? (gpuWrites.size() - 16u) : 0u;
        for (size_t i = gpuWrites.size(); i > scanBack; --i) {
            auto& existing = gpuWrites[i - 1u];
            if (existing.resource == resource && begin <= existing.end && end >= existing.begin) {
                existing.begin = (std::min)(existing.begin, begin);
                existing.end = (std::max)(existing.end, end);
                return true;
            }
        }
        try {
            const uint32_t newIdx = static_cast<uint32_t>(gpuWrites.size());
            gpuWrites.push_back(DeferredGpuWriteRange{resource, begin, end});
            if (emptySlot < kGpuWriteIndexSlots) {
                gpuWriteIndex[emptySlot] = IndexSlot{resource, newIdx, indexGen};
            }
        } catch (...) {
            return false;
        }
        return true;
    }

    [[nodiscard]] bool HasGpuWriteOverlapLocked(
        const ID3D12Resource* resource,
        UINT64 begin,
        UINT64 end,
        const pc_compat::WritableBufferTileLayout* tiles = nullptr) const noexcept
    {
        if (!resource || end <= begin) {
            return false;
        }
        for (const auto& w : gpuWrites) {
            if (w.resource != resource) {
                continue;
            }
            if (begin < w.end && w.begin < end) {
                return true;
            }
            if (tiles && tiles->OverlapsStorage(begin, end, w.begin, w.end)) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool AppendGpuWriteRangesLocked(
        const ID3D12Resource* resource,
        UINT64 baseOffset,
        UINT64 spanBytes,
        const pc_compat::WritableBufferTileLayout* tiles,
        std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange>& outRanges,
        bool& outWhole) const noexcept
    {
        if (!resource || spanBytes == 0ull || outWhole) {
            return false;
        }
        const UINT64 viewEnd = (spanBytes <= UINT64_MAX - baseOffset)
            ? (baseOffset + spanBytes)
            : UINT64_MAX;
        bool added = false;
        const auto appendRebased = [&](UINT64 nativeBegin, UINT64 nativeEnd) noexcept {
            if (outWhole || nativeEnd <= nativeBegin) {
                return;
            }
            const UINT64 ovBegin = (std::max)(nativeBegin, baseOffset);
            const UINT64 ovEnd = (std::min)(nativeEnd, viewEnd);
            if (ovEnd <= ovBegin) {
                return;
            }
            added = true;
            const UINT64 relBegin = ovBegin - baseOffset;
            const UINT64 relEnd = ovEnd - baseOffset;
            if (relBegin == 0ull && relEnd >= spanBytes) {
                outWhole = true;
                outRanges.clear();
                return;
            }
            try {
                outRanges.push_back(pc_compat::GpuWrittenResourceTracker::ByteRange{relBegin, relEnd});
            } catch (...) {
                outWhole = true;
                outRanges.clear();
            }
        };
        for (const auto& w : gpuWrites) {
            if (w.resource != resource || w.end <= w.begin) {
                continue;
            }
            if (w.begin == 0ull && w.end == UINT64_MAX) {
                outWhole = true;
                outRanges.clear();
                return true;
            }
            if (tiles && tiles->NativeBytes() > 0ull) {
                const UINT64 clippedEnd = (std::min)(w.end, tiles->NativeBytes());
                if (w.begin < clippedEnd) {
                    tiles->VisitAliasedRanges(w.begin, clippedEnd, [&](UINT64 aBegin, UINT64 aEnd) noexcept {
                        appendRebased(aBegin, aEnd);
                    });
                }
                if (w.end > clippedEnd) {
                    appendRebased((std::max)(w.begin, clippedEnd), w.end);
                }
            } else {
                appendRebased(w.begin, w.end);
            }
            if (outWhole) {
                return true;
            }
        }
        if (added && !outWhole && outRanges.size() > 1u) {
            std::sort(outRanges.begin(), outRanges.end(),
                [](const auto& a, const auto& b) noexcept {
                    return a.begin < b.begin;
                });
            size_t writeIdx = 0u;
            for (const auto& r : outRanges) {
                if (writeIdx > 0u && r.begin <= outRanges[writeIdx - 1u].end) {
                    outRanges[writeIdx - 1u].end = (std::max)(outRanges[writeIdx - 1u].end, r.end);
                } else {
                    outRanges[writeIdx++] = r;
                }
            }
            outRanges.resize(writeIdx);
            if (outRanges.size() == 1u &&
                outRanges[0].begin == 0ull && outRanges[0].end >= spanBytes) {
                outWhole = true;
                outRanges.clear();
            }
        }
        return added;
    }

    bool AddOrMergeLocked(
        const std::shared_ptr<uma_refresh_detail::BufferSyncRecord>& record,
        ID3D12Resource* nativeBuffer,
        UINT64 titleBaseAddr,
        UINT64 backingBytes,
        UINT64 begin,
        UINT64 end,
        bool requireGpuReadOnlyUpload,
        const uma_refresh_detail::UmaBufferBinding& binding) noexcept
    {
        if (!nativeBuffer || end <= begin) {
            return true;
        }
        uint64_t h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(nativeBuffer)) >> 4u;
        h ^= h >> 33u;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33u;
        const size_t mask = kIndexSlots - 1u;
        const size_t start = static_cast<size_t>(h) & mask;
        size_t emptySlot = kIndexSlots;
        // Only gap-merge disjoint spans for WriteWatch domains (where whole-buffer
        // radix check is O(1)) or <= 64 KiB buffers. SectionOrNoWw / StreamingPool
        // buffers (> 64 KiB) hash unarmed blocks, so gap-merging disjoint sub-ranges
        // would falsely scan hundreds of unreferenced gap pages.
        const uint8_t domSnap = record
            ? record->domainSnapshot.load(std::memory_order_acquire)
            : 0u;
        const bool allowGapMerge = !requireGpuReadOnlyUpload &&
            ((backingBytes <= uma_refresh_detail::kTitlePageBytes) ||
            (backingBytes <= uma_refresh_detail::kWholeBufferSyncCapBytes &&
             (domSnap == static_cast<uint8_t>(uma_refresh_detail::SyncDomain::XmemWriteWatch) ||
              domSnap == static_cast<uint8_t>(uma_refresh_detail::SyncDomain::NativeWriteWatch))));
        const uma_refresh_detail::BufferSyncRecord* const recRaw = record.get();
        for (size_t probe = 0u; probe < 8u; ++probe) {
            auto& slot = index[(start + probe) & mask];
            if (slot.gen != indexGen) {
                if (emptySlot == kIndexSlots) {
                    emptySlot = (start + probe) & mask;
                }
                break;
            }
            if (slot.res == nativeBuffer && slot.refIdx < refs.size()) {
                auto& existing = refs[slot.refIdx];
                if (existing.nativeBuffer == nativeBuffer &&
                    existing.titleBaseAddr == titleBaseAddr &&
                    existing.backingBytes == backingBytes &&
                    existing.requireGpuReadOnlyUpload == requireGpuReadOnlyUpload &&
                    existing.binding == binding &&
                    existing.recordRaw == recRaw &&
                    !existing.record.expired()) {
                    if (allowGapMerge || (begin <= existing.end && end >= existing.begin)) {
                        existing.begin = (std::min)(existing.begin, begin);
                        existing.end = (std::max)(existing.end, end);
                        return true;
                    }
                    // Disjoint slice on a >4 MiB ring or >64 KiB RO-hashed buffer:
                    // fall through to append without spanning untouched gap pages.
                    break;
                }
            }
        }
        // Check tail for overlapping/adjacent merges when disjoint gap-merging is off.
        if (!allowGapMerge) {
            const size_t scanBack = (refs.size() > 16u) ? (refs.size() - 16u) : 0u;
            for (size_t i = refs.size(); i > scanBack; --i) {
                auto& existing = refs[i - 1u];
                if (existing.nativeBuffer == nativeBuffer &&
                    existing.titleBaseAddr == titleBaseAddr &&
                    existing.backingBytes == backingBytes &&
                    existing.requireGpuReadOnlyUpload == requireGpuReadOnlyUpload &&
                    existing.binding == binding &&
                    existing.recordRaw == recRaw &&
                    !existing.record.expired() &&
                    begin <= existing.end && end >= existing.begin) {
                    existing.begin = (std::min)(existing.begin, begin);
                    existing.end = (std::max)(existing.end, end);
                    return true;
                }
            }
        }
        try {
            const uint32_t newIdx = static_cast<uint32_t>(refs.size());
            refs.push_back(uma_refresh_detail::DeferredBufferRef{
                record, recRaw, nativeBuffer, titleBaseAddr, backingBytes, begin, end,
                requireGpuReadOnlyUpload, binding});
            if (emptySlot < kIndexSlots) {
                index[emptySlot] = IndexSlot{nativeBuffer, newIdx, indexGen};
            }
        } catch (...) {
            return false;
        }
        return true;
    }
};

class ListDeferredRefRegistry final {
public:
    static constexpr size_t kMaxCachedLists = 1024u;

    static ListDeferredRefRegistry& Instance() noexcept
    {
        static auto* s_reg = new ListDeferredRefRegistry();
        return *s_reg;
    }

    std::shared_ptr<ListDeferredBucket> GetOrCreateBucket(
        ID3D12Device* device,
        const void* listKey,
        UINT64 listIdentity) noexcept
    {
        if (!listKey) {
            return nullptr;
        }
        // Fast 4-slot TLS cache avoids the global lock on 99.9% of draws/dispatches.
        struct TlsBucketCache {
            struct Entry {
                const void* key = nullptr;
                UINT64 identity = 0ull;
                std::weak_ptr<ListDeferredBucket> bucket;
            };
            std::array<Entry, 4u> entries{};
            size_t nextVictim = 0u;
        };
        static thread_local TlsBucketCache s_tlsCache{};
        for (const auto& e : s_tlsCache.entries) {
            if (e.key == listKey && e.identity == listIdentity) {
                if (auto live = e.bucket.lock()) {
                    if (!live->detached.load(std::memory_order_relaxed)) {
                        return live;
                    }
                }
            }
        }

        std::shared_ptr<ListDeferredBucket> found;
        {
            AcquireSRWLockShared(&lock_);
            if (const auto it = buckets_.find(listKey); it != buckets_.end()) {
                found = it->second;
            }
            ReleaseSRWLockShared(&lock_);
        }
        if (!found) {
            std::shared_ptr<ListDeferredBucket> created;
            try {
                created = std::make_shared<ListDeferredBucket>();
            } catch (const std::bad_alloc&) {
                return nullptr;
            }
            created->device = device;
            created->recordingListKey = listKey;
            created->listIdentity = listIdentity;
            created->lastTouchSeq.store(
                touchSeq_.fetch_add(1ull, std::memory_order_relaxed) + 1ull,
                std::memory_order_relaxed);

            std::vector<std::shared_ptr<ListDeferredBucket>> evicted;
            AcquireSRWLockExclusive(&lock_);
            try {
                // Insert first: a concurrent creator for the same key may
                // already have inserted it, and the capacity scan below is
                // only needed when this call actually grew the registry.
                auto [insIt, inserted] = buckets_.try_emplace(listKey, created);
                found = inserted ? std::move(created) : insIt->second;
                if (inserted && buckets_.size() > kMaxCachedLists) {
                    // Capacity governance only reclaims buckets that are truly ownerless and hold no authoritative content: no strong reference
                    // beyond the registry itself, and refs are all stale or empty with no valid gpuWrites. Buckets still holding replayable
                    // refs/gpuWrites stay alive with the recording/list lifetime and are reclaimed by
                    // ForgetList/ForgetDevice; when nothing is reclaimable the registry may grow past the cap.
                    // Selected items are re-verified and marked detached under the bucket exclusive lock before registry removal.
                    std::vector<std::pair<UINT64, const void*>> evictable;
                    evictable.reserve(buckets_.size());
                    for (const auto& kv : buckets_) {
                        if (!kv.second || kv.second.use_count() != 1) {
                            continue;
                        }
                        const UINT64 seq = kv.second->lastTouchSeq.load(std::memory_order_relaxed);
                        AcquireSRWLockExclusive(&kv.second->lock);
                        const bool disposable =
                            kv.second.use_count() == 1 && !kv.second->HasAuthoritativeContentLocked();
                        ReleaseSRWLockExclusive(&kv.second->lock);
                        if (disposable) {
                            evictable.emplace_back(seq, kv.first);
                        }
                    }
                    std::sort(
                        evictable.begin(), evictable.end(),
                        [](const std::pair<UINT64, const void*>& a,
                           const std::pair<UINT64, const void*>& b) noexcept {
                            return a.first < b.first;
                        });
                    const size_t evictCount = (std::min)(size_t{64u}, evictable.size());
                    for (size_t i = 0u; i < evictCount; ++i) {
                        const auto eit = buckets_.find(evictable[i].second);
                        if (eit == buckets_.end() || !eit->second) {
                            continue;
                        }
                        std::shared_ptr<ListDeferredBucket> removedBucket;
                        ListDeferredBucket* candPtr = eit->second.get();
                        AcquireSRWLockExclusive(&candPtr->lock);
                        if (eit->second.use_count() == 1 &&
                            !candPtr->HasAuthoritativeContentLocked()) {
                            candPtr->detached.store(true, std::memory_order_relaxed);
                            removedBucket = std::move(eit->second);
                            buckets_.erase(eit);
                        }
                        ReleaseSRWLockExclusive(&candPtr->lock);
                        if (removedBucket) {
                            evicted.push_back(std::move(removedBucket));
                        }
                    }
                }
            } catch (...) {
                found.reset();
            }
            ReleaseSRWLockExclusive(&lock_);
            if (!evicted.empty()) {
                uma_refresh_detail::g_listForgetEpoch.fetch_add(1ull, std::memory_order_acq_rel);
                evicted.clear();
            }
        }
        if (!found || found->recordingListKey != listKey) return nullptr;
        const size_t slot = s_tlsCache.nextVictim++ & 3u;
        s_tlsCache.entries[slot] = {listKey, listIdentity, found};
        return found;
    }

    // Returns a writable bucket with its exclusive lock held. Re-resolve a
    // borrowed bucket that has since been sealed or retired.
    std::shared_ptr<ListDeferredBucket> AcquireExclusiveBucketForRecording(
        ID3D12Device* device,
        const void* listKey,
        UINT64 listIdentity,
        std::shared_ptr<ListDeferredBucket> candidate) noexcept
    {
        for (;;) {
            if (!candidate) {
                candidate = GetOrCreateBucket(device, listKey, listIdentity);
                if (!candidate) {
                    return nullptr;
                }
            }
            AcquireSRWLockExclusive(&candidate->lock);
            if (!candidate->detached.load(std::memory_order_relaxed)) {
                return candidate;
            }
            ReleaseSRWLockExclusive(&candidate->lock);
            candidate.reset();
        }
    }

    HRESULT SealPrefix(ID3D12Device* device, const UmaSubmittedListKey& from,
                       const UmaSubmittedListKey& to) noexcept
    {
        if (!from.listKey || !to.listKey || from.listKey == to.listKey ||
            from.listGeneration != to.listGeneration) return E_INVALIDARG;

        AcquireSRWLockExclusive(&lock_);
        const auto it = buckets_.find(from.listKey);
        if (it == buckets_.end() || !it->second) {
            ReleaseSRWLockExclusive(&lock_);
            return S_OK;
        }
        auto bucket = it->second;
        AcquireSRWLockExclusive(&bucket->lock);
        HRESULT hr = S_OK;
        if (bucket->listIdentity == from.listIdentity && bucket->listGeneration == from.listGeneration) {
            if (bucket->detached.load(std::memory_order_relaxed) ||
                (device && bucket->device && bucket->device != device) || buckets_.contains(to.listKey)) {
                hr = E_UNEXPECTED;
            } else {
                // Reuse the map node and the entire existing payload. Size
                // returns to its previous value, so no rehash is needed.
                auto node = buckets_.extract(it);
                node.key() = to.listKey;
                bucket->listIdentity = to.listIdentity;
                bucket->detached.store(true, std::memory_order_relaxed);
                try {
                    if (!buckets_.insert(std::move(node)).inserted) hr = E_UNEXPECTED;
                } catch (const std::bad_alloc&) {
                    hr = E_OUTOFMEMORY;
                }
                // The suffix keeps the same list identity and generation.
                // Its cached range/lease proofs predating the cut must miss.
                uma_refresh_detail::g_listForgetEpoch.fetch_add(1ull, std::memory_order_acq_rel);
            }
        }
        ReleaseSRWLockExclusive(&bucket->lock);
        ReleaseSRWLockExclusive(&lock_);
        return hr;
    }

    HRESULT CollectBatchForLists(
        ID3D12Device* device,
        std::span<const UmaSubmittedListKey> submittedLists,
        uma_refresh_detail::SubmissionUmaAccessRefs* outAccess,
        std::vector<DeferredGpuWriteRange>* outGpuWrites) noexcept
    {
        if (outAccess) {
            outAccess->Clear();
        }
        if (outGpuWrites) {
            outGpuWrites->clear();
        }
        if (submittedLists.empty() || (!outAccess && !outGpuWrites)) {
            return S_OK;
        }
        const UINT64 seq = touchSeq_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
        for (const auto& req : submittedLists) {
            if (!req.listKey) {
                continue;
            }
            std::shared_ptr<ListDeferredBucket> bucket;
            AcquireSRWLockShared(&lock_);
            if (const auto it = buckets_.find(req.listKey); it != buckets_.end()) {
                bucket = it->second;
            }
            ReleaseSRWLockShared(&lock_);
            if (!bucket) {
                continue;
            }
            AcquireSRWLockShared(&bucket->lock);
            const bool identityOk =
                (req.listIdentity == 0ull || bucket->listIdentity == req.listIdentity);
            const bool genOk =
                (req.listGeneration == 0ull || bucket->listGeneration == req.listGeneration);
            const bool deviceOk = (!device || !bucket->device || bucket->device == device);
            if (identityOk && genOk && deviceOk) {
                const bool readRefs = outAccess && (!bucket->refs.empty() || !bucket->bindlessPlans.empty());
                const bool readWrites = outGpuWrites && !bucket->gpuWrites.empty();
                try {
#if defined(BOXPCXS_TEST_FAULT_INJECTION)
                    if ((readRefs || readWrites) && g_submissionCollectBucketsBeforeFailure >= 0) {
                        if (g_submissionCollectBucketsBeforeFailure-- == 0) throw std::bad_alloc{};
                    }
#endif
                    if (readRefs) {
                        auto& ranges = outAccess->ranges;
                        ranges.reserve(ranges.size() + bucket->refs.size());
                        for (const auto& r : bucket->refs) {
                            if (!r.record.expired()) {
                                ranges.push_back(r);
                            }
                        }
                        // Retain each immutable plan once. Visit its ranges after
                        // releasing the bucket, even if another list drops it.
                        auto& bindlessPlans = outAccess->bindlessPlans;
                        for (const auto& plan : bucket->bindlessPlans) {
                            if (std::find(bindlessPlans.begin(), bindlessPlans.end(), plan) == bindlessPlans.end()) {
                                bindlessPlans.push_back(plan);
                            }
                        }
                    }
                    if (readWrites) {
                        outGpuWrites->insert(
                            outGpuWrites->end(), bucket->gpuWrites.begin(), bucket->gpuWrites.end());
                    }
                } catch (...) {
                    ReleaseSRWLockShared(&bucket->lock);
                    // A partial batch cannot prove upload and producer coverage.
                    if (outAccess) outAccess->Clear();
                    if (outGpuWrites) outGpuWrites->clear();
                    return E_OUTOFMEMORY;
                }
                if (readRefs || readWrites) {
                    // The bucket shared lock admits multiple concurrent collectors, so update the age hint with an atomic store.
                    bucket->lastTouchSeq.store(seq, std::memory_order_relaxed);
                }
            } else {
                // Bucket exists for this list key but belongs to another
                // identity/generation/device: its content is correctly not
                // collected, and the mismatch is counted for visibility.
                // (No bucket at all is the expected case for lists that
                // never recorded deferred refs and is not counted.)
                uma_refresh_detail::g_stats.deferredRegistryCollectMismatches.fetch_add(1ull, std::memory_order_relaxed);
            }
            ReleaseSRWLockShared(&bucket->lock);
        }
        return S_OK;
    }

    [[nodiscard]] bool HasGpuWriteOverlap(
        const void* listKey,
        UINT64 listIdentity,
        UINT64 listGeneration,
        const ID3D12Resource* resource,
        UINT64 begin,
        UINT64 end,
        const pc_compat::WritableBufferTileLayout* tiles = nullptr) noexcept
    {
        if (!listKey || !resource || end <= begin) {
            return false;
        }
        std::shared_ptr<ListDeferredBucket> bucket;
        AcquireSRWLockShared(&lock_);
        if (const auto it = buckets_.find(listKey); it != buckets_.end()) {
            bucket = it->second;
        }
        ReleaseSRWLockShared(&lock_);
        if (!bucket) {
            return false;
        }
        AcquireSRWLockShared(&bucket->lock);
        const bool match =
            (listIdentity == 0ull || bucket->listIdentity == listIdentity) &&
            (listGeneration == 0ull || bucket->listGeneration == listGeneration);
        const bool hit = match && bucket->HasGpuWriteOverlapLocked(resource, begin, end, tiles);
        ReleaseSRWLockShared(&bucket->lock);
        return hit;
    }

    [[nodiscard]] bool AppendGpuWriteRanges(
        const void* listKey,
        UINT64 listIdentity,
        UINT64 listGeneration,
        const ID3D12Resource* resource,
        UINT64 baseOffset,
        UINT64 spanBytes,
        const pc_compat::WritableBufferTileLayout* tiles,
        std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange>& outRanges,
        bool& outWhole) noexcept
    {
        if (!listKey || !resource || spanBytes == 0ull || outWhole) {
            return false;
        }
        std::shared_ptr<ListDeferredBucket> bucket;
        AcquireSRWLockShared(&lock_);
        if (const auto it = buckets_.find(listKey); it != buckets_.end()) {
            bucket = it->second;
        }
        ReleaseSRWLockShared(&lock_);
        if (!bucket) {
            return false;
        }
        AcquireSRWLockShared(&bucket->lock);
        const bool match =
            (listIdentity == 0ull || bucket->listIdentity == listIdentity) &&
            (listGeneration == 0ull || bucket->listGeneration == listGeneration);
        const bool added = match && bucket->AppendGpuWriteRangesLocked(
            resource, baseOffset, spanBytes, tiles, outRanges, outWhole);
        ReleaseSRWLockShared(&bucket->lock);
        return added;
    }

    void ForgetList(const void* listKey) noexcept
    {
        if (!listKey) {
            return;
        }
        std::shared_ptr<ListDeferredBucket> removed;
        AcquireSRWLockExclusive(&lock_);
        if (const auto it = buckets_.find(listKey); it != buckets_.end()) {
            removed = std::move(it->second);
            buckets_.erase(it);
        }
        ReleaseSRWLockExclusive(&lock_);
        removed.reset();
    }

    void ForgetDevice(ID3D12Device* device) noexcept
    {
        if (!device) {
            return;
        }
        std::vector<std::shared_ptr<ListDeferredBucket>> removed;
        AcquireSRWLockExclusive(&lock_);
        for (auto it = buckets_.begin(); it != buckets_.end(); ) {
            if (!it->second) {
                ++it;
                continue;
            }
            ListDeferredBucket* candPtr = it->second.get();
            std::shared_ptr<ListDeferredBucket> removedBucket;
            // device is still written by recording paths under the bucket exclusive domain after publication, so
            // read and decide removal under the bucket shared domain; acquisition order is registry domain then bucket
            // domain, matching the capacity-governance path.
            AcquireSRWLockShared(&candPtr->lock);
            if (candPtr->device == device) {
                removedBucket = std::move(it->second);
                it = buckets_.erase(it);
            } else {
                ++it;
            }
            ReleaseSRWLockShared(&candPtr->lock);
            if (removedBucket) {
                try {
                    removed.push_back(std::move(removedBucket));
                } catch (...) {
                }
            }
        }
        ReleaseSRWLockExclusive(&lock_);
        removed.clear();
    }

private:
    SRWLOCK lock_ = SRWLOCK_INIT;
    std::atomic<UINT64> touchSeq_{1ull};
    std::unordered_map<const void*, std::shared_ptr<ListDeferredBucket>> buckets_;
};

} // namespace

#if defined(BOXPCXS_TEST_FAULT_INJECTION)
void FailUmaSubmissionCollectionAfterBucketsForTest(int buckets) noexcept
{
    g_submissionCollectBucketsBeforeFailure = buckets;
}
#endif

namespace uma_refresh_detail {

RefreshStatsAtomics g_stats{};
std::atomic<UINT64> g_resetEpoch{1ull};
std::atomic<UINT64> g_streamingPoolRemapEpoch{1ull};
std::atomic<UINT64> g_listForgetEpoch{1ull};
std::atomic<UINT64> g_bindlessRefLossEpoch{1ull};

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

namespace {

using PfnQueryXMemSectionRangeEpoch = decltype(&XMemCompatQuerySectionRangeEpoch);
using PfnIsXMemSectionRangeUnchanged = decltype(&XMemCompatIsSectionRangeUnchanged);
using PfnQueryXMemRegionMetadata = decltype(&XMemCompatQueryRegionMetadata);

struct XMemSectionEpochApi {
    PfnQueryXMemSectionRangeEpoch query = nullptr;
    PfnIsXMemSectionRangeUnchanged isUnchanged = nullptr;
    PfnQueryXMemRegionMetadata queryMeta = nullptr;
};

XMemSectionEpochApi ResolveXMemSectionEpochApi() noexcept
{
    static std::atomic<PfnQueryXMemSectionRangeEpoch> s_query{nullptr};
    static std::atomic<PfnIsXMemSectionRangeUnchanged> s_isUnchanged{nullptr};
    static std::atomic<PfnQueryXMemRegionMetadata> s_queryMeta{nullptr};
    static std::atomic<HMODULE> s_checkedMod{nullptr};
    auto q = s_query.load(std::memory_order_acquire);
    auto u = s_isUnchanged.load(std::memory_order_acquire);
    auto m = s_queryMeta.load(std::memory_order_acquire);
    if (!q || !u || !m) {
        if (const HMODULE mod = ::GetModuleHandleW(L"xmem.dll")) {
            if (mod != s_checkedMod.load(std::memory_order_acquire)) {
                if (!q) {
                    q = reinterpret_cast<PfnQueryXMemSectionRangeEpoch>(
                        ::GetProcAddress(mod, "XMemCompatQuerySectionRangeEpoch"));
                    if (q) {
                        s_query.store(q, std::memory_order_release);
                    }
                }
                if (!u) {
                    u = reinterpret_cast<PfnIsXMemSectionRangeUnchanged>(
                        ::GetProcAddress(mod, "XMemCompatIsSectionRangeUnchanged"));
                    if (u) {
                        s_isUnchanged.store(u, std::memory_order_release);
                    }
                }
                if (!m) {
                    m = reinterpret_cast<PfnQueryXMemRegionMetadata>(
                        ::GetProcAddress(mod, "XMemCompatQueryRegionMetadata"));
                    if (m) {
                        s_queryMeta.store(m, std::memory_order_release);
                    }
                }
                s_checkedMod.store(mod, std::memory_order_release);
            } else {
                q = s_query.load(std::memory_order_acquire);
                u = s_isUnchanged.load(std::memory_order_acquire);
                m = s_queryMeta.load(std::memory_order_acquire);
            }
        }
    }
    return {q, u, m};
}

} // namespace

bool QueryXMemSectionRangeEpochFast(
    UINT64 startVa, UINT64 byteSize, XmemMultiSectionRangeEpochToken& outToken) noexcept
{
    outToken = {};
    if (startVa < 0x10000ull || byteSize == 0ull || byteSize > SIZE_MAX) {
        return false;
    }
    const auto api = ResolveXMemSectionEpochApi();
    if (!api.query) {
        return false;
    }
    constexpr UINT64 kSpanMax = XmemMultiSectionRangeEpochToken::kMaxSpanBytes;
    if (byteSize <= kSpanMax) {
        if (api.query(startVa, static_cast<SIZE_T>(byteSize), &outToken.spans[0]) != FALSE) {
            outToken.count = 1u;
            return true;
        }
        return false;
    }
    if (byteSize > kSpanMax * XmemMultiSectionRangeEpochToken::kMaxSpans) {
        return false;
    }
    UINT64 offset = 0ull;
    UINT32 count = 0u;
    while (offset < byteSize && count < XmemMultiSectionRangeEpochToken::kMaxSpans) {
        const UINT64 chunk = (std::min)(kSpanMax, byteSize - offset);
        if (offset > UINT64_MAX - startVa ||
            api.query(startVa + offset, static_cast<SIZE_T>(chunk), &outToken.spans[count]) == FALSE) {
            outToken = {};
            return false;
        }
        offset += chunk;
        ++count;
    }
    if (offset < byteSize || count == 0u) {
        outToken = {};
        return false;
    }
    outToken.count = count;
    return true;
}

bool QueryXMemBufferSectionRangeEpochFast(
    UINT64 titleBaseAddr, UINT64 cpuBaseAddr, UINT64 byteSize,
    XmemMultiSectionRangeEpochToken& outToken) noexcept
{
    outToken = {};
    if (titleBaseAddr < 0x10000ull || byteSize == 0ull || byteSize > SIZE_MAX) {
        return false;
    }
    if (cpuBaseAddr == 0ull || cpuBaseAddr == titleBaseAddr) {
        return QueryXMemSectionRangeEpochFast(titleBaseAddr, byteSize, outToken);
    }
    if (cpuBaseAddr < 0x10000ull) {
        return false;
    }
    // GPU-aliased ManagedPoolAlias <-> ManagedPoolDirect buffer: certify the direct
    // backing section chunks plus mutual same-size peer-pool guards on both pools so
    // any remap, unmap, or new peer alias in either pool invalidates lock-free.
    const auto api = ResolveXMemSectionEpochApi();
    if (!api.query || !api.isUnchanged || !api.queryMeta) {
        return false;
    }
    XMEM_COMPAT_REGION_METADATA titleMeta{};
    XMEM_COMPAT_REGION_METADATA cpuMeta{};
    titleMeta.structSize = sizeof(titleMeta);
    cpuMeta.structSize = sizeof(cpuMeta);
    if (!api.queryMeta(titleBaseAddr, &titleMeta) || !api.queryMeta(cpuBaseAddr, &cpuMeta)) {
        return false;
    }
    const auto coversFull = [&](const XMEM_COMPAT_REGION_METADATA& meta, UINT64 addr) noexcept -> bool {
        return meta.regionBase <= addr &&
            meta.regionSize > (addr - meta.regionBase) &&
            byteSize <= (meta.regionSize - (addr - meta.regionBase));
    };
    if (titleMeta.mappingCategory != XMEM_COMPAT_MAPPING_MANAGED_POOL_ALIAS ||
        cpuMeta.mappingCategory != XMEM_COMPAT_MAPPING_MANAGED_POOL_DIRECT ||
        titleMeta.regionBase == cpuMeta.regionBase ||
        titleMeta.regionSize != cpuMeta.regionSize ||
        !coversFull(titleMeta, titleBaseAddr) ||
        !coversFull(cpuMeta, cpuBaseAddr)) {
        return false;
    }
    const UINT64 preGen0 = pc_compat::mapped_identity::LogicalPoolPeerGeneration(titleMeta.regionBase);
    const UINT64 preGen1 = pc_compat::mapped_identity::LogicalPoolPeerGeneration(cpuMeta.regionBase);
    if (preGen0 == 0ull || (preGen0 & 0x8000000000000000ull) != 0ull ||
        preGen1 == 0ull || (preGen1 & 0x8000000000000000ull) != 0ull) {
        return false;
    }
    if (!QueryXMemSectionRangeEpochFast(cpuBaseAddr, byteSize, outToken)) {
        outToken = {};
        return false;
    }
    outToken.peerGuardAddr0 = titleMeta.regionBase;
    outToken.peerGuardGen0 = preGen0;
    outToken.peerGuardAddr1 = cpuMeta.regionBase;
    outToken.peerGuardGen1 = preGen1;
    if (!IsXMemSectionRangeUnchangedFast(outToken)) {
        outToken = {};
        return false;
    }
    return true;
}

bool IsXMemSectionRangeUnchangedFast(const XmemMultiSectionRangeEpochToken& token) noexcept
{
    if (token.count == 0u || token.count > XmemMultiSectionRangeEpochToken::kMaxSpans) {
        return false;
    }
    const auto api = ResolveXMemSectionEpochApi();
    if (!api.isUnchanged) {
        return false;
    }
    for (UINT32 i = 0u; i < token.count; ++i) {
        if (token.spans[i].sectionSlotId == 0u || token.spans[i].chunkCount == 0u ||
            api.isUnchanged(&token.spans[i]) == FALSE) {
            return false;
        }
    }
    if (token.peerGuardAddr0 != 0ull) {
        const UINT64 curGen0 = pc_compat::mapped_identity::LogicalPoolPeerGeneration(token.peerGuardAddr0);
        if (curGen0 == 0ull || curGen0 != token.peerGuardGen0) {
            return false;
        }
    }
    if (token.peerGuardAddr1 != 0ull) {
        const UINT64 curGen1 = pc_compat::mapped_identity::LogicalPoolPeerGeneration(token.peerGuardAddr1);
        if (curGen1 == 0ull || curGen1 != token.peerGuardGen1) {
            return false;
        }
    }
    return true;
}

bool ReadTitleUmaRange(UINT64 titleVa, std::byte* dst, size_t bytes) noexcept
{
    return pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(titleVa, dst, bytes);
}

bool ResolveContiguousCpuRange(UINT64 titleStart, UINT64 bytes, UINT64& outCpuStart) noexcept
{
    outCpuStart = 0ull;
    return bytes && bytes <= SIZE_MAX &&
        pc_compat::uma_upload::FastIsUmaRangeReadableZeroExcept(
            titleStart, static_cast<size_t>(bytes), &outCpuStart);
}

// Fast SSE2 short-circuiting non-zero probe for normal cached Write-Back memory
// (e.g. tls.pageReadBuf). Returns true on the first non-zero 64-byte line (~3 ns).
bool HasNonZeroBytes(const std::byte* data, size_t bytes) noexcept
{
    if (!data || bytes == 0u) {
        return false;
    }
    size_t offset = 0u;
#if defined(_M_X64) || defined(__x86_64__)
    const __m128i zero = _mm_setzero_si128();
    while (bytes - offset >= 64u) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + offset));
        const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + offset + 16u));
        const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + offset + 32u));
        const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + offset + 48u));
        const __m128i combined = _mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3));
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(combined, zero)) != 0xFFFF) {
            return true;
        }
        offset += 64u;
    }
    while (bytes - offset >= 16u) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + offset));
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(v, zero)) != 0xFFFF) {
            return true;
        }
        offset += 16u;
    }
#endif
    while (bytes - offset >= sizeof(UINT64)) {
        UINT64 w = 0ull;
        std::memcpy(&w, data + offset, sizeof(w));
        if (w != 0ull) {
            return true;
        }
        offset += sizeof(UINT64);
    }
    for (; offset < bytes; ++offset) {
        if (data[offset] != std::byte{0}) {
            return true;
        }
    }
    return false;
}

#if defined(_M_X64) || defined(__x86_64__)
namespace {

__declspec(noinline) void ZeroUpperAvx2NoInline() noexcept
{
    _mm256_zeroupper();
}

// 256-bit VMOVNTDQA streaming loop for 32B-aligned Write-Combined pages (>= 64B).
// Bit-exact with the 4-lane SSE4.2 CRC32C schedule of HashAndProbePage / FastWb.
__declspec(noinline) size_t HashAndProbeWcAvx2Loop(
    const std::byte* data,
    size_t bytes,
    UINT64& h0,
    UINT64& h1,
    UINT64& h2,
    UINT64& h3,
    UINT64& orAccum) noexcept
{
    __m256i vOr256 = _mm256_setzero_si256();
    size_t offset = 0u;
    for (; bytes - offset >= 64u; offset += 64u) {
        const __m256i y0 = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(data + offset));
        const __m256i y1 = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(data + offset + 32u));
        vOr256 = _mm256_or_si256(vOr256, _mm256_or_si256(y0, y1));
        const __m128i v0 = _mm256_castsi256_si128(y0);
        const __m128i v1 = _mm256_extracti128_si256(y0, 1);
        const __m128i v2 = _mm256_castsi256_si128(y1);
        const __m128i v3 = _mm256_extracti128_si256(y1, 1);
        h0 = _mm_crc32_u64(h0, static_cast<UINT64>(_mm_cvtsi128_si64(v0)));
        h1 = _mm_crc32_u64(h1, static_cast<UINT64>(_mm_extract_epi64(v0, 1)));
        h2 = _mm_crc32_u64(h2, static_cast<UINT64>(_mm_cvtsi128_si64(v1)));
        h3 = _mm_crc32_u64(h3, static_cast<UINT64>(_mm_extract_epi64(v1, 1)));
        h0 = _mm_crc32_u64(h0, static_cast<UINT64>(_mm_cvtsi128_si64(v2)));
        h1 = _mm_crc32_u64(h1, static_cast<UINT64>(_mm_extract_epi64(v2, 1)));
        h2 = _mm_crc32_u64(h2, static_cast<UINT64>(_mm_cvtsi128_si64(v3)));
        h3 = _mm_crc32_u64(h3, static_cast<UINT64>(_mm_extract_epi64(v3, 1)));
    }
    if (bytes - offset >= 32u) {
        const __m256i y0 = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(data + offset));
        vOr256 = _mm256_or_si256(vOr256, y0);
        const __m128i v0 = _mm256_castsi256_si128(y0);
        const __m128i v1 = _mm256_extracti128_si256(y0, 1);
        h0 = _mm_crc32_u64(h0, static_cast<UINT64>(_mm_cvtsi128_si64(v0)));
        h1 = _mm_crc32_u64(h1, static_cast<UINT64>(_mm_extract_epi64(v0, 1)));
        h2 = _mm_crc32_u64(h2, static_cast<UINT64>(_mm_cvtsi128_si64(v1)));
        h3 = _mm_crc32_u64(h3, static_cast<UINT64>(_mm_extract_epi64(v1, 1)));
        offset += 32u;
    }
    const __m128i orLo = _mm256_castsi256_si128(vOr256);
    const __m128i orHi = _mm256_extracti128_si256(vOr256, 1);
    const __m128i orFold = _mm_or_si128(orLo, orHi);
    orAccum |= static_cast<UINT64>(_mm_cvtsi128_si64(orFold)) |
               static_cast<UINT64>(_mm_extract_epi64(orFold, 1));
    _mm256_zeroupper();
    return offset;
}

} // namespace
#endif

namespace {

// Shared tail of HashAndProbePage / HashAndProbePageFastWb: the 32B chunk loop,
// lane mixing, 8B and byte tails, and final mix. Callers keep their own main loops.
UINT64 FinishHashAndProbeTail(
    const std::byte* tailData, size_t tailBytes,
    UINT64 h0, UINT64 h1, UINT64 h2, UINT64 h3,
    UINT64 orAccum, bool& outHasNonZero) noexcept
{
    size_t offset = 0u;
#if defined(_M_X64) || defined(__x86_64__)
    for (; tailBytes - offset >= 32u; offset += 32u) {
        UINT64 w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
        std::memcpy(&w0, tailData + offset, sizeof(w0));
        std::memcpy(&w1, tailData + offset + 8u, sizeof(w1));
        std::memcpy(&w2, tailData + offset + 16u, sizeof(w2));
        std::memcpy(&w3, tailData + offset + 24u, sizeof(w3));
        orAccum |= (w0 | w1 | w2 | w3);
        h0 = _mm_crc32_u64(h0, w0);
        h1 = _mm_crc32_u64(h1, w1);
        h2 = _mm_crc32_u64(h2, w2);
        h3 = _mm_crc32_u64(h3, w3);
    }
#else
    for (; tailBytes - offset >= 32u; offset += 32u) {
        UINT64 w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
        std::memcpy(&w0, tailData + offset, sizeof(w0));
        std::memcpy(&w1, tailData + offset + 8u, sizeof(w1));
        std::memcpy(&w2, tailData + offset + 16u, sizeof(w2));
        std::memcpy(&w3, tailData + offset + 24u, sizeof(w3));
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
    for (; tailBytes - offset >= sizeof(UINT64); offset += sizeof(UINT64)) {
        UINT64 word = 0ull;
        std::memcpy(&word, tailData + offset, sizeof(word));
        orAccum |= word;
        h ^= word;
        h *= 0x100000001B3ull;
        h ^= (h >> 32u);
    }
    for (; offset < tailBytes; ++offset) {
        const UINT64 b = static_cast<UINT64>(std::to_integer<uint8_t>(tailData[offset]));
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

} // namespace

// Single-pass 64-bit hash and non-zero probe over a page buffer (WC streaming friendly).
UINT64 HashAndProbePage(const std::byte* data, size_t bytes, bool& outHasNonZero) noexcept
{
    UINT64 h0 = 0xCBF29CE484222325ull ^ static_cast<UINT64>(bytes);
    UINT64 h1 = 0x9E3779B97F4A7C15ull ^ static_cast<UINT64>(bytes);
    UINT64 h2 = 0x517CC1B727220A95ull ^ static_cast<UINT64>(bytes);
    UINT64 h3 = 0x94D049BB133111EBull ^ static_cast<UINT64>(bytes);
    UINT64 orAccum = 0ull;
    size_t offset = 0u;
#if defined(_M_X64) || defined(__x86_64__)
    if (bytes >= 64u && ((reinterpret_cast<uintptr_t>(data) & 31u) == 0u) && cmdlist3d::uma_internal::HasAvx2Runtime()) {
        offset = HashAndProbeWcAvx2Loop(data, bytes, h0, h1, h2, h3, orAccum);
    } else {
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
    }
#endif
    return FinishHashAndProbeTail(data + offset, bytes - offset, h0, h1, h2, h3, orAccum, outHasNonZero);
}

// Bit-exact Write-Back counterpart of HashAndProbePage using direct 64-bit loads +
// 4-lane hardware CRC32C (no MOVNTDQA / PEXTRQ port bottleneck on normal cached RAM).
UINT64 HashAndProbePageFastWb(const std::byte* data, size_t bytes, bool& outHasNonZero) noexcept
{
    UINT64 h0 = 0xCBF29CE484222325ull ^ static_cast<UINT64>(bytes);
    UINT64 h1 = 0x9E3779B97F4A7C15ull ^ static_cast<UINT64>(bytes);
    UINT64 h2 = 0x517CC1B727220A95ull ^ static_cast<UINT64>(bytes);
    UINT64 h3 = 0x94D049BB133111EBull ^ static_cast<UINT64>(bytes);
    UINT64 orAccum = 0ull;
    size_t offset = 0u;
#if defined(_M_X64) || defined(__x86_64__)
    for (; bytes - offset >= 64u; offset += 64u) {
        UINT64 w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
        UINT64 w4 = 0ull, w5 = 0ull, w6 = 0ull, w7 = 0ull;
        std::memcpy(&w0, data + offset, sizeof(w0));
        std::memcpy(&w1, data + offset + 8u, sizeof(w1));
        std::memcpy(&w2, data + offset + 16u, sizeof(w2));
        std::memcpy(&w3, data + offset + 24u, sizeof(w3));
        std::memcpy(&w4, data + offset + 32u, sizeof(w4));
        std::memcpy(&w5, data + offset + 40u, sizeof(w5));
        std::memcpy(&w6, data + offset + 48u, sizeof(w6));
        std::memcpy(&w7, data + offset + 56u, sizeof(w7));
        orAccum |= (w0 | w1 | w2 | w3 | w4 | w5 | w6 | w7);
        h0 = _mm_crc32_u64(h0, w0);
        h1 = _mm_crc32_u64(h1, w1);
        h2 = _mm_crc32_u64(h2, w2);
        h3 = _mm_crc32_u64(h3, w3);
        h0 = _mm_crc32_u64(h0, w4);
        h1 = _mm_crc32_u64(h1, w5);
        h2 = _mm_crc32_u64(h2, w6);
        h3 = _mm_crc32_u64(h3, w7);
    }
#endif
    return FinishHashAndProbeTail(data + offset, bytes - offset, h0, h1, h2, h3, orAccum, outHasNonZero);
}

#if defined(_M_X64) || defined(__x86_64__)
namespace {

// High-throughput 256-bit AVX2 Write-Back page hash (128B/iter, 4 independent 256-bit
// accumulators + software prefetch). Callers must invoke _mm256_zeroupper() before return.
template <bool TrackNonZero>
__forceinline UINT64 HashPageWbAvx2Body(const std::byte* data, size_t bytes, bool& outHasNonZero) noexcept
{
    const long long lenSeed = static_cast<long long>(bytes);
    __m256i v0 = _mm256_set_epi64x(
        static_cast<long long>(0xCBF29CE484222325ull) ^ lenSeed,
        static_cast<long long>(0x9E3779B97F4A7C15ull) ^ lenSeed,
        static_cast<long long>(0x517CC1B727220A95ull) ^ lenSeed,
        static_cast<long long>(0x94D049BB133111EBull) ^ lenSeed);
    __m256i v1 = _mm256_set_epi64x(
        static_cast<long long>(0xBF58476D1CE4E5B9ull) ^ lenSeed,
        static_cast<long long>(0xD6E8FEB86659FD93ull) ^ lenSeed,
        static_cast<long long>(0xA0761D6478BD642Full) ^ lenSeed,
        static_cast<long long>(0xE7037ED1A0B428DBull) ^ lenSeed);
    __m256i v2 = _mm256_set_epi64x(
        static_cast<long long>(0x8EBC6AF09C88C6E3ull) ^ lenSeed,
        static_cast<long long>(0x589965CC75374CC3ull) ^ lenSeed,
        static_cast<long long>(0x1D8E4E27C47D124Full) ^ lenSeed,
        static_cast<long long>(0xEB44ACCAB455D165ull) ^ lenSeed);
    __m256i v3 = _mm256_set_epi64x(
        static_cast<long long>(0x243F6A8885A308D3ull) ^ lenSeed,
        static_cast<long long>(0x13198A2E03707344ull) ^ lenSeed,
        static_cast<long long>(0xA4093822299F31D0ull) ^ lenSeed,
        static_cast<long long>(0x082EFA98EC4E6C89ull) ^ lenSeed);
    __m256i vOr = _mm256_setzero_si256();
    static_cast<void>(vOr);
    const __m256i kMul0 = _mm256_set1_epi32(static_cast<int>(0x9E3779B1u));
    const __m256i kMul1 = _mm256_set1_epi32(static_cast<int>(0x85EBCA77u));

    size_t offset = 0u;
    for (; bytes - offset >= 128u; offset += 128u) {
        if (offset + 576u < bytes) {
            _mm_prefetch(reinterpret_cast<const char*>(data + offset + 512u), _MM_HINT_T0);
            _mm_prefetch(reinterpret_cast<const char*>(data + offset + 576u), _MM_HINT_T0);
        }
        const __m256i d0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + offset + 0u));
        const __m256i d1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + offset + 32u));
        const __m256i d2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + offset + 64u));
        const __m256i d3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + offset + 96u));
        if constexpr (TrackNonZero) {
            vOr = _mm256_or_si256(vOr, _mm256_or_si256(_mm256_or_si256(d0, d1), _mm256_or_si256(d2, d3)));
        }
        v0 = _mm256_add_epi64(_mm256_mul_epu32(_mm256_xor_si256(v0, d0), kMul0), _mm256_srli_epi64(d0, 32));
        v1 = _mm256_add_epi64(_mm256_mul_epu32(_mm256_xor_si256(v1, d1), kMul1), _mm256_srli_epi64(d1, 32));
        v2 = _mm256_add_epi64(_mm256_mul_epu32(_mm256_xor_si256(v2, d2), kMul0), _mm256_srli_epi64(d2, 32));
        v3 = _mm256_add_epi64(_mm256_mul_epu32(_mm256_xor_si256(v3, d3), kMul1), _mm256_srli_epi64(d3, 32));
        v0 = _mm256_xor_si256(v0, _mm256_shuffle_epi32(v2, _MM_SHUFFLE(1, 0, 3, 2)));
        v1 = _mm256_xor_si256(v1, _mm256_shuffle_epi32(v3, _MM_SHUFFLE(2, 3, 0, 1)));
    }
    for (; bytes - offset >= 32u; offset += 32u) {
        const __m256i d0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + offset));
        if constexpr (TrackNonZero) {
            vOr = _mm256_or_si256(vOr, d0);
        }
        v0 = _mm256_add_epi64(_mm256_mul_epu32(_mm256_xor_si256(v0, d0), kMul0), _mm256_srli_epi64(d0, 32));
        v1 = _mm256_xor_si256(v1, _mm256_add_epi64(v0, _mm256_slli_epi64(v0, 17)));
        v0 = _mm256_add_epi64(v0, _mm256_shuffle_epi32(v1, _MM_SHUFFLE(2, 3, 0, 1)));
    }

    const __m256i m01 = _mm256_xor_si256(v0, _mm256_add_epi64(v1, _mm256_slli_epi64(v1, 13)));
    const __m256i m23 = _mm256_xor_si256(v2, _mm256_add_epi64(v3, _mm256_slli_epi64(v3, 29)));
    const __m256i folded = _mm256_xor_si256(m01, _mm256_shuffle_epi32(m23, _MM_SHUFFLE(2, 3, 0, 1)));
    alignas(32) UINT64 lanes[4]{};
    _mm256_store_si256(reinterpret_cast<__m256i*>(lanes), folded);
    UINT64 h = _mm_crc32_u64(lanes[0] ^ static_cast<UINT64>(bytes), lanes[1]);
    h = _mm_crc32_u64(h ^ (lanes[2] << 17u) ^ (lanes[2] >> 47u), lanes[3]);
    h ^= lanes[0] ^ ((lanes[1] << 13u) | (lanes[1] >> 51u)) ^
         ((lanes[2] << 29u) | (lanes[2] >> 35u)) ^ ((lanes[3] << 47u) | (lanes[3] >> 17u));

    UINT64 orAccum = 0ull;
    static_cast<void>(orAccum);
    if constexpr (TrackNonZero) {
        orAccum = (_mm256_testz_si256(vOr, vOr) == 0) ? 1ull : 0ull;
    }
    for (; bytes - offset >= sizeof(UINT64); offset += sizeof(UINT64)) {
        UINT64 word = 0ull;
        std::memcpy(&word, data + offset, sizeof(word));
        if constexpr (TrackNonZero) {
            orAccum |= word;
        }
        h = _mm_crc32_u64(h, word) ^ (word * 0x9E3779B185EBCA87ull);
    }
    for (; offset < bytes; ++offset) {
        const UINT64 b = static_cast<UINT64>(std::to_integer<uint8_t>(data[offset]));
        if constexpr (TrackNonZero) {
            orAccum |= b;
        }
        h ^= b;
        h *= 0x100000001B3ull;
    }
    h ^= (h >> 33u);
    h *= 0xFF51AFD7ED558CCDull;
    h ^= (h >> 33u);
    if constexpr (TrackNonZero) {
        outHasNonZero = (orAccum != 0ull);
    } else {
        static_cast<void>(outHasNonZero);
    }
    return h;
}

__declspec(noinline) UINT64 HashAndProbePageWbAvx2NoInline(
    const std::byte* data, size_t bytes, bool& outHasNonZero) noexcept
{
    const UINT64 h = HashPageWbAvx2Body<true>(data, bytes, outHasNonZero);
    _mm256_zeroupper();
    return h;
}

__declspec(noinline) void HashBlockPagesWbAvx2Core(
    const std::byte* basePtr, size_t pageCount, UINT64 lastPageBytes, UINT64* outHashes, bool* outAllZero) noexcept
{
    bool dummyNz = false;
    for (size_t i = 0u; i < pageCount; ++i) {
        const size_t len = (i + 1u == pageCount)
            ? static_cast<size_t>(lastPageBytes)
            : static_cast<size_t>(kSubPageBytes);
        const std::byte* p = basePtr + i * static_cast<size_t>(kSubPageBytes);
        if (len >= 128u) {
            if (outAllZero) {
                bool nz = false;
                outHashes[i] = HashPageWbAvx2Body<true>(p, len, nz);
                outAllZero[i] = !nz;
            } else {
                outHashes[i] = HashPageWbAvx2Body<false>(p, len, dummyNz);
            }
        } else {
            bool nz = false;
            outHashes[i] = HashAndProbePageFastWb(p, len, nz);
            if (outAllZero) {
                outAllZero[i] = !nz;
            }
        }
    }
    _mm256_zeroupper();
}

} // namespace
#endif

UINT64 HashAndProbePageWbAvx2(const std::byte* data, size_t bytes, bool& outHasNonZero) noexcept
{
#if defined(_M_X64) || defined(__x86_64__)
    if (bytes >= 128u && cmdlist3d::uma_internal::HasAvx2Runtime()) {
        return HashAndProbePageWbAvx2NoInline(data, bytes, outHasNonZero);
    }
#endif
    return HashAndProbePageFastWb(data, bytes, outHasNonZero);
}

UINT64 HashAndProbePageForDomain(
    const std::byte* data, size_t bytes, bool& outHasNonZero, bool fastWb) noexcept
{
    return fastWb
        ? HashAndProbePageWbAvx2(data, bytes, outHasNonZero)
        : HashAndProbePageFastWb(data, bytes, outHasNonZero);
}

__declspec(noinline) bool HashAndProbeCpuUmaRangeGuarded(
    UINT64 cpuVa, size_t bytes, UINT64& outHash, bool& outHasNonZero, bool fastWb) noexcept
{
    outHash = 0ull;
    outHasNonZero = false;
    if (cpuVa < 0x10000ull || bytes == 0u) {
        return false;
    }
    __try {
        const auto* const ptr = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(cpuVa));
        outHash = fastWb
            ? HashAndProbePageWbAvx2(ptr, bytes, outHasNonZero)
            : HashAndProbePage(ptr, bytes, outHasNonZero);
        return true;
    } __except (pc_compat::uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
#if defined(_M_X64) || defined(__x86_64__)
        if (cmdlist3d::uma_internal::HasAvx2Runtime()) {
            ZeroUpperAvx2NoInline();
        }
#endif
        outHash = 0ull;
        outHasNonZero = false;
        return false;
    }
}

__declspec(noinline) bool HashAndProbeBlockPagesGuarded(
    UINT64 baseCpuVa,
    size_t pageCount,
    UINT64 lastPageBytes,
    bool fastWb,
    UINT64* outHashes,
    bool* outAllZero) noexcept
{
    if (baseCpuVa < 0x10000ull || pageCount == 0u || pageCount > 16u || !outHashes || lastPageBytes == 0u) {
        return false;
    }
    if (outAllZero) {
        for (size_t i = 0u; i < pageCount; ++i) {
            outAllZero[i] = false;
        }
    }
    const UINT64 spanBytes = static_cast<UINT64>(pageCount - 1u) * kSubPageBytes + lastPageBytes;
    if (spanBytes > UINTPTR_MAX - baseCpuVa) {
        return false;
    }
    __try {
        const auto* basePtr = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(baseCpuVa));
#if defined(_M_X64) || defined(__x86_64__)
        if (fastWb && cmdlist3d::uma_internal::HasAvx2Runtime()) {
            HashBlockPagesWbAvx2Core(basePtr, pageCount, lastPageBytes, outHashes, outAllZero);
            return true;
        }
#endif
        for (size_t i = 0u; i < pageCount; ++i) {
            const size_t len = (i + 1u == pageCount)
                ? static_cast<size_t>(lastPageBytes)
                : static_cast<size_t>(kSubPageBytes);
            const std::byte* p = basePtr + i * static_cast<size_t>(kSubPageBytes);
            bool nz = false;
            outHashes[i] = fastWb
                ? HashAndProbePageFastWb(p, len, nz)
                : HashAndProbePage(p, len, nz);
            if (outAllZero) {
                outAllZero[i] = !nz;
            }
        }
        return true;
    } __except (pc_compat::uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
#if defined(_M_X64) || defined(__x86_64__)
        if (cmdlist3d::uma_internal::HasAvx2Runtime()) {
            ZeroUpperAvx2NoInline();
        }
#endif
        return false;
    }
}

bool CopyCpuUmaRangeGuarded(UINT64 cpuVa, std::byte* dst, size_t bytes) noexcept
{
    if (cpuVa < 0x10000ull || !dst || bytes == 0u) {
        return false;
    }
    return pc_compat::uma_upload_detail::CopyUmaBytesGuarded(
        reinterpret_cast<const void*>(static_cast<uintptr_t>(cpuVa)),
        dst,
        static_cast<SIZE_T>(bytes));
}

bool ComputePartialGpuSubrangeHash(
    const std::byte* pageData,
    UINT64 pageOff,
    UINT64 pageLen,
    const std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange>& gpuRanges,
    UINT64& outRangeKey,
    UINT64& outSubHash) noexcept
{
    outRangeKey = 0ull;
    outSubHash = 0ull;
    if (!pageData || pageLen == 0ull || gpuRanges.empty()) {
        return false;
    }
    const UINT64 pageEnd = pageOff + pageLen;
    const auto first = std::upper_bound(
        gpuRanges.begin(), gpuRanges.end(), pageOff,
        [](UINT64 value, const pc_compat::GpuWrittenResourceTracker::ByteRange& r) noexcept {
            return value < r.end;
        });
    UINT64 rangeKey = 0xCBF29CE484222325ull;
    UINT64 subHash = 0x84222325CBF29CE4ull;
    UINT64 coveredBytes = 0ull;
    for (auto it = first; it != gpuRanges.end() && it->begin < pageEnd; ++it) {
        const UINT64 b = (std::max)(it->begin, pageOff);
        const UINT64 e = (std::min)(it->end, pageEnd);
        if (e <= b) {
            continue;
        }
        const UINT64 relB = b - pageOff;
        const UINT64 relE = e - pageOff;
        const UINT64 span = relE - relB;
        coveredBytes += span;
        rangeKey = (rangeKey ^ relB) * 0x100000001B3ull;
        rangeKey = (rangeKey ^ relE) * 0x100000001B3ull;
        bool nz = false;
        const UINT64 segHash = HashAndProbePageForDomain(
            pageData + static_cast<size_t>(relB), static_cast<size_t>(span), nz, /*fastWb=*/true);
        subHash = (subHash ^ segHash) * 0x100000001B3ull;
        subHash = (subHash ^ span) * 0x100000001B3ull;
    }
    if (coveredBytes == 0ull || coveredBytes >= pageLen) {
        return false;
    }
    outRangeKey = (rangeKey == 0ull) ? 1ull : rangeKey;
    outSubHash = subHash;
    return true;
}

std::shared_ptr<BufferSyncRecord> FindBufferRecord(ID3D12Resource* nativeBuffer) noexcept
{
    if (!nativeBuffer) {
        return nullptr;
    }
    auto& shard = GetBufferShards()[ShardIndexFor(nativeBuffer)];
    AcquireSRWLockShared(&shard.lock);
    std::shared_ptr<BufferSyncRecord> found;
    if (const auto it = shard.entries.find(nativeBuffer); it != shard.entries.end()) {
        found = it->second;
    }
    ReleaseSRWLockShared(&shard.lock);
    return found;
}

std::shared_ptr<BufferSyncRecord> AcquireBufferRecord(
    ID3D12Resource* nativeBuffer, const UmaBufferBinding& binding) noexcept
{
    if (!nativeBuffer) {
        return nullptr;
    }
    auto& shard = GetBufferShards()[ShardIndexFor(nativeBuffer)];
    const auto findProjected = [&]() noexcept -> std::shared_ptr<BufferSyncRecord> {
        const auto [first, last] = shard.projected.equal_range(nativeBuffer);
        for (auto it = first; it != last; ++it) {
            if (it->second->binding == binding) return it->second;
        }
        return {};
    };
    AcquireSRWLockShared(&shard.lock);
    std::shared_ptr<BufferSyncRecord> found;
    if (binding.isProjectedBuffer) {
        found = findProjected();
    } else if (const auto it = shard.entries.find(nativeBuffer); it != shard.entries.end()) {
        found = it->second;
    }
    ReleaseSRWLockShared(&shard.lock);
    if (found) return found;

    std::shared_ptr<BufferSyncRecord> created;
    try {
        created = std::make_shared<BufferSyncRecord>();
        created->nativeBuffer = nativeBuffer;
        if (binding.isProjectedBuffer) created->binding = binding;
    } catch (...) {
        return nullptr;
    }

    AcquireSRWLockExclusive(&shard.lock);
    std::vector<std::shared_ptr<BufferSyncRecord>> evictedProjected;
    try {
        // A registry removal releases its writer lock before Forget takes this
        // shard. Reject an obsolete view here before publishing a fresh record.
        if (!binding.IsCurrent(nativeBuffer)) {
            ReleaseSRWLockExclusive(&shard.lock);
            return nullptr;
        }
        if (binding.isProjectedBuffer) {
            found = findProjected();
            if (!found) {
                // A remap can revoke the projection while keeping its parent alive.
                // Collect evicted records so armed RO-guard blocks are disarmed outside shard.lock.
                const auto [first, last] = shard.projected.equal_range(nativeBuffer);
                for (auto it = first; it != last;) {
                    if (!it->second->binding.IsCurrent(nativeBuffer)) {
                        it->second->alive.store(false, std::memory_order_release);
                        try {
                            evictedProjected.push_back(std::move(it->second));
                        } catch (...) {
                        }
                        it = shard.projected.erase(it);
                    } else {
                        ++it;
                    }
                }
                shard.projected.emplace(nativeBuffer, created);
                found = std::move(created);
            }
            ReleaseSRWLockExclusive(&shard.lock);
            if (!evictedProjected.empty()) {
                auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
                for (const auto& evRec : evictedProjected) {
                    if (!evRec) continue;
                    std::unique_lock<std::shared_mutex> stateLock(evRec->syncMutex);
                    if (!evRec->roBlocks.empty() && evRec->roBasePage >= 0x10000ull) {
                        for (size_t b = 0u; b < evRec->roBlocks.size(); ++b) {
                            if (evRec->roBlocks[b].armed == 0u) continue;
                            const UINT64 titlePage = evRec->roBasePage + (static_cast<UINT64>(b) << kLargePageShift);
                            roGuard.DisarmRange(titlePage, kTitlePageBytes);
                            const UINT64 cpuAlias = pc_compat::TranslateScarlettUmaAlias(titlePage);
                            if (cpuAlias >= 0x10000ull) {
                                const UINT64 aliasPage = cpuAlias & ~(kTitlePageBytes - 1ull);
                                if (aliasPage != titlePage) {
                                    roGuard.DisarmRange(aliasPage, kTitlePageBytes);
                                }
                            }
                        }
                    }
                }
            }
            return found;
        }
        auto [insIt, inserted] = shard.entries.try_emplace(nativeBuffer, created);
        auto result = inserted ? std::move(created) : insIt->second;
        ReleaseSRWLockExclusive(&shard.lock);
        return result;
    } catch (...) {
        ReleaseSRWLockExclusive(&shard.lock);
        return nullptr;
    }
}

bool InitializeBufferRecordLocked(
    BufferSyncRecord& rec,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    const UmaBufferBinding& binding,
    bool isInPlaceHint,
    bool deferUntilReferenced,
    bool hasValidCmdListForDefault,
    bool forceRescan,
    bool& outDeferredLazy,
    bool& outWholeGpuWrittenSkip) noexcept
{
    outDeferredLazy = false;
    outWholeGpuWrittenSkip = false;
    const bool identityMatches =
        rec.initialized.load(std::memory_order_acquire) &&
        rec.titleBaseAddr == titleBaseAddr &&
        rec.backingBytes == backingBytes &&
        (binding.token == 0ull || rec.binding == binding);
    if (identityMatches) {
        if (isInPlaceHint && rec.domain != SyncDomain::InPlaceOrReadback) {
            rec.SetDomain(SyncDomain::InPlaceOrReadback);
            rec.bindlessSkipKind.store(1u, std::memory_order_release);
            rec.landed = true;
        }
        if (rec.domain == SyncDomain::InPlaceOrReadback || rec.landed) {
            return true;
        }
    }

    if (!identityMatches) {
        const bool detectedInPlace = isInPlaceHint || NativeResourceIsInPlace(nativeBuffer);
        bool detectedAliasPoolGpuOwned =
            !detectedInPlace && pc_compat::ScarlettResource::IsResourceOrProxyAliasPoolGpuOwned(nativeBuffer);
        if (!detectedInPlace && !detectedAliasPoolGpuOwned && titleBaseAddr >= 0x10000ull) {
            // Buffers placed in the 0x2040_2000 GPU-owned alias pool reservation are routed
            // through WritableBufferFamily (SinglePhysicalBacking) rather than ScarlettAliasPoolHeap,
            // so verify strict full-span containment in the reservation per (nativeBuffer, binding.token).
            pc_compat::ScarlettXMemReservationInfo xmemResInfo{};
            if (pc_compat::QueryScarlettXMemReservationInfo(titleBaseAddr, xmemResInfo) &&
                xmemResInfo.isGpuOwnedAliasPool &&
                xmemResInfo.regionBase != 0ull &&
                xmemResInfo.regionSize != 0ull &&
                titleBaseAddr >= xmemResInfo.regionBase &&
                (titleBaseAddr - xmemResInfo.regionBase) < xmemResInfo.regionSize) {
                UINT64 spanToCheck = backingBytes;
                if (spanToCheck == 0ull) {
                    const D3D12_RESOURCE_DESC desc = nativeBuffer->GetDesc();
                    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                        binding.nativeBaseOffset < desc.Width) {
                        spanToCheck = desc.Width - binding.nativeBaseOffset;
                    }
                }
                const UINT64 availInRes = xmemResInfo.regionSize - (titleBaseAddr - xmemResInfo.regionBase);
                if (spanToCheck > 0ull && spanToCheck <= availInRes) {
                    detectedAliasPoolGpuOwned = true;
                }
            }
        }
        if (detectedInPlace || detectedAliasPoolGpuOwned) {
            rec.nativeBuffer = nativeBuffer;
            rec.titleBaseAddr = titleBaseAddr;
            rec.backingBytes = backingBytes;
            if (!binding.isProjectedBuffer) rec.binding = binding;
            rec.SetDomain(SyncDomain::InPlaceOrReadback);
            rec.bindlessSkipKind.store(detectedAliasPoolGpuOwned ? 2u : 1u, std::memory_order_release);
            rec.landed = true;
            rec.lazyRegistered = false;
            rec.syncedEpoch = 0ull;
            rec.ClearBlockEpochs();
            rec.ClearRoSummariesLocked();
            rec.cpuPagesWriteCombined = true;
            rec.pageUploadedBits.clear();
            rec.roBlocks.clear();
            rec.subPageHashes.clear();
            rec.subPageHashValidBits.clear();
            rec.ClearProjectedBaselines();
            rec.initialized.store(true, std::memory_order_release);
            return true;
        }

        const D3D12_RESOURCE_DESC desc = nativeBuffer->GetDesc();
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            binding.nativeBaseOffset >= desc.Width ||
            (binding.isProjectedBuffer && backingBytes > desc.Width - binding.nativeBaseOffset)) {
            return false;
        }
        D3D12_HEAP_PROPERTIES heap{};
        D3D12_HEAP_FLAGS heapFlags{};
        if (FAILED(GetBufferBackingHeapProperties(*nativeBuffer, &heap, &heapFlags))) {
            return false;
        }
        const UINT64 availableBytes = desc.Width - binding.nativeBaseOffset;
        const UINT64 effectiveSpan = backingBytes > 0ull
            ? (std::min)(availableBytes, backingBytes) : availableBytes;
        if (effectiveSpan == 0ull) {
            return false;
        }

        rec.nativeBuffer = nativeBuffer;
        rec.titleBaseAddr = titleBaseAddr;
        rec.backingBytes = backingBytes;
        if (!binding.isProjectedBuffer) rec.binding = binding;
        rec.effectiveSpan = effectiveSpan;
        rec.cpuBaseAddr = 0ull;
        rec.xmemVadBase = 0ull;
        rec.cachedXmemGen.store(0ull, std::memory_order_relaxed);
        rec.cachedStreamRemapEpoch = 0ull;
        rec.heapType = heap.Type;
        rec.isCpuWritableHeap = IsCpuWritableHeap(heap);
        rec.landed = false;
        rec.cachedNoGpuWriteEpoch.store(UINT64_MAX, std::memory_order_relaxed);
        rec.fastCleanRadixEpoch.store(0ull, std::memory_order_relaxed);
        rec.radixLeavesPreAllocated = false;
        rec.syncedEpoch = 0ull;
        rec.ClearBlockEpochs();
        rec.cpuPagesWriteCombined = true;
        rec.pageUploadedBits.clear();
        rec.nativeWwJournal = nullptr;
        rec.nativeWwEpoch = 0ull;
        rec.roBasePage = 0ull;
        rec.roBlocks.clear();
        rec.subPageHashes.clear();
        rec.subPageHashValidBits.clear();
        rec.partialGpuSubHashes.clear();
        rec.boundaryPageHash = {};
        rec.hasBoundaryPageHash = {};
        rec.ClearProjectedBaselines();
        rec.ClearRoSummariesLocked();
        rec.roSummaryFaultSeq.store(0ull, std::memory_order_relaxed);
        rec.roSummarySyncedEpoch = 0ull;
        rec.roSummaryFirstPage = 0ull;
        rec.roSummaryLastPage = 0ull;
        rec.roSummaryPeerFirstPage = 0ull;
        rec.roSummaryPeerLastPage = 0ull;
        rec.roSummaryCanonFirstPage = 0ull;
        rec.roSummaryCanonLastPage = 0ull;
        rec.roSummaryAliasFirstPage = 0ull;
        rec.roSummaryAliasLastPage = 0ull;
        rec.roSubFirstBlk = 0u;
        rec.roSubLastBlk = 0u;
        rec.roSubFaultSeq.store(0ull, std::memory_order_relaxed);
        rec.roSubSyncedEpoch = 0ull;
        rec.roSubFirstPage = 0ull;
        rec.roSubLastPage = 0ull;
        rec.roSubPeerFirstPage = 0ull;
        rec.roSubPeerLastPage = 0ull;
        rec.roSubCanonFirstPage = 0ull;
        rec.roSubCanonLastPage = 0ull;
        rec.roSubAliasFirstPage = 0ull;
        rec.roSubAliasLastPage = 0ull;
        rec.roArmedSubsetFaultSeq.store(0ull, std::memory_order_relaxed);
        rec.roArmedSubsetMinEpoch = 0ull;
        rec.roArmedSubsetFirstPage = 0ull;
        rec.roArmedSubsetLastPage = 0ull;
        rec.roArmedSubsetPeerFirstPage = 0ull;
        rec.roArmedSubsetPeerLastPage = 0ull;
        rec.roArmedSubsetCanonFirstPage = 0ull;
        rec.roArmedSubsetCanonLastPage = 0ull;
        rec.roArmedSubsetAliasFirstPage = 0ull;
        rec.roArmedSubsetAliasLastPage = 0ull;
        rec.xmemSectionEpoch = {};
        rec.hasXmemSectionEpoch = false;

        // The tracker caches one whole-backing title span. A projected window
        // cannot stand in for the parent when clipping native GPU writes.
        if (!binding.isProjectedBuffer) {
            pc_compat::GpuWrittenResourceTracker::Instance().RegisterNativeTitleSpan(
                nativeBuffer, titleBaseAddr, effectiveSpan);
        }

        if (heap.Type == D3D12_HEAP_TYPE_READBACK) {
            rec.SetDomain(SyncDomain::InPlaceOrReadback);
            rec.bindlessSkipKind.store(1u, std::memory_order_release);
            rec.landed = true;
            rec.initialized.store(true, std::memory_order_release);
            return true;
        }

        rec.SetDomain(SyncDomain::Unclassified);
        rec.bindlessSkipKind.store(0u, std::memory_order_release);
        rec.initialized.store(true, std::memory_order_release);
    }

    const bool shouldDeferLazy =
        UmaBufferLazyLandingEnabled() &&
        !forceRescan &&
        !rec.landed &&
        ((deferUntilReferenced && !hasValidCmdListForDefault) ||
         (!rec.isCpuWritableHeap && !hasValidCmdListForDefault));
    if (shouldDeferLazy) {
        rec.lazyRegistered = true;
        outDeferredLazy = true;
        return true;
    }
    if (!rec.isCpuWritableHeap && !hasValidCmdListForDefault) {
        return true;
    }
    if (!rec.isCpuWritableHeap && !rec.landed &&
        rec.initialWasGpuWritten.load(std::memory_order_acquire)) {
        if (pc_compat::GpuWrittenResourceTracker::Instance().IsWholeResourceWritten(nativeBuffer)) {
            outWholeGpuWrittenSkip = true;
            return true;
        }
    }

    const UINT64 numPages4k = (rec.effectiveSpan + kSubPageBytes - 1ull) >> kSmallPageShift;
    if (numPages4k == 0ull || numPages4k > 4194304ull) {
        return false;
    }
    try {
        rec.pageUploadedBits.assign(static_cast<size_t>((numPages4k + 7ull) >> 3u), 0u);
        if (rec.effectiveSpan > kWholeBufferSyncCapBytes) {
            const UINT64 numBlocks64k =
                (rec.effectiveSpan + kTitlePageBytes - 1ull) >> kLargePageShift;
            rec.AssignBlockEpochs(static_cast<size_t>(numBlocks64k), 0ull);
        } else {
            rec.ClearBlockEpochs();
        }
    } catch (...) {
        return false;
    }
    rec.syncedEpoch = 0ull;
    rec.landed = true;
    if (rec.lazyRegistered) {
        g_stats.lazyLandedBuffers.fetch_add(1ull, std::memory_order_relaxed);
        rec.lazyRegistered = false;
    }
    return true;
}

static std::shared_ptr<ListDeferredBucket> LockDeferredRecordingBucket(
    std::weak_ptr<void>& ioBucketOpaque,
    ID3D12Device* device,
    const void* listKey,
    UINT64 listIdentity,
    UINT64 listGeneration) noexcept
{
    std::shared_ptr<ListDeferredBucket> bucket;
    if (auto cached = ioBucketOpaque.lock()) {
        auto typed = std::static_pointer_cast<ListDeferredBucket>(std::move(cached));
        if (typed && typed->recordingListKey == listKey &&
            !typed->detached.load(std::memory_order_relaxed)) {
            bucket = std::move(typed);
        }
    }
    // Acquire the exclusive lock of an in-registry bucket (detached candidates are re-resolved internally); on failure this ref is not registered.
    bucket = ListDeferredRefRegistry::Instance().AcquireExclusiveBucketForRecording(
        device, listKey, listIdentity, std::move(bucket));
    if (!bucket) {
        // The caller must fall back to immediate sync instead of reporting
        // the range covered: dropping the deferred ref silently would lose
        // the refresh at submission time.
        g_stats.deferredRegistryRecordFailures.fetch_add(1ull, std::memory_order_relaxed);
        return {};
    }
    ioBucketOpaque = bucket;
    if (bucket->listIdentity != listIdentity || bucket->listGeneration != listGeneration ||
        (device && bucket->device && bucket->device != device)) {
        bucket->ClearRefsLocked(device, listIdentity, listGeneration);
    } else if (device && !bucket->device) {
        bucket->device = device;
    }
    return bucket;
}

bool RecordListDeferredBufferRefWithBucket(
    std::weak_ptr<void>& ioBucketOpaque,
    ID3D12Device* device,
    const void* listKey,
    UINT64 listIdentity,
    UINT64 listGeneration,
    const std::shared_ptr<BufferSyncRecord>& record,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    UINT64 begin,
    UINT64 end,
    bool requireGpuReadOnlyUpload,
    const UmaBufferBinding& binding) noexcept
{
    auto bucket = LockDeferredRecordingBucket(ioBucketOpaque, device, listKey, listIdentity, listGeneration);
    if (!bucket) return false;
    const bool recorded = bucket->AddOrMergeLocked(record, nativeBuffer, titleBaseAddr, backingBytes, begin, end,
        requireGpuReadOnlyUpload, binding);
    ReleaseSRWLockExclusive(&bucket->lock);
    if (!recorded) {
        g_stats.deferredRegistryRecordFailures.fetch_add(1ull, std::memory_order_relaxed);
    }
    return recorded;
}

bool RecordBindlessDeferredAccess(
    const UmaBufferRefreshContext& ctx,
    std::weak_ptr<void>& bucketOpaque,
    const std::shared_ptr<const BindlessDeferredAccessPlan>& plan) noexcept
{
    if (plan->refs.empty()) return true;
    const UINT64 generation = ctx.listRecordingGeneration != 0ull
        ? ctx.listRecordingGeneration : ctx.listGeneration;
    auto bucket = LockDeferredRecordingBucket(bucketOpaque, ctx.device, ctx.listKey, ctx.listIdentity, generation);
    if (!bucket) return false;
    bool recorded = true;
    try {
        if (std::find(bucket->bindlessPlans.begin(), bucket->bindlessPlans.end(), plan) == bucket->bindlessPlans.end()) {
            bucket->bindlessPlans.push_back(plan);
        }
    } catch (...) {
        recorded = false;
        g_stats.deferredRegistryRecordFailures.fetch_add(1ull, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&bucket->lock);
    return recorded;
}

HRESULT CollectSubmissionBatchForLists(
    ID3D12Device* device,
    std::span<const UmaSubmittedListKey> submittedLists,
    SubmissionUmaAccessRefs* outAccess,
    std::vector<DeferredGpuWriteRange>* outGpuWrites) noexcept
{
    return ListDeferredRefRegistry::Instance().CollectBatchForLists(device, submittedLists, outAccess, outGpuWrites);
}

void MergeGpuWriteRangesInPlace(std::vector<DeferredGpuWriteRange>& writes) noexcept
{
    if (writes.size() <= 1u) {
        return;
    }
    std::sort(writes.begin(), writes.end(), [](const auto& a, const auto& b) noexcept {
        if (a.resource != b.resource) return a.resource < b.resource;
        if (a.begin != b.begin) return a.begin < b.begin;
        return a.end < b.end;
    });
    size_t wIdx = 0u;
    for (size_t i = 0u; i < writes.size(); ) {
        auto cur = writes[i++];
        while (i < writes.size() &&
               writes[i].resource == cur.resource &&
               writes[i].begin <= cur.end) {
            if (writes[i].end > cur.end) {
                cur.end = writes[i].end;
            }
            ++i;
        }
        if (cur.resource && cur.end > cur.begin) {
            writes[wIdx++] = cur;
        }
    }
    writes.resize(wIdx);
}

void PublishMergedGpuWriteRanges(std::span<const DeferredGpuWriteRange> writes) noexcept
{
    if (writes.empty()) {
        return;
    }
    auto& tracker = pc_compat::GpuWrittenResourceTracker::Instance();
    for (const auto& w : writes) {
        if (!w.resource || w.end <= w.begin) {
            continue;
        }
        tracker.MarkWritten(w.resource, w.begin, w.end);
        NoteSubmittedGpuWriteOnUmaBuffer(w.resource, w.begin, w.end);
    }
}

void ForgetDeferredRefsForList(const void* listKey) noexcept
{
    ListDeferredRefRegistry::Instance().ForgetList(listKey);
    if (listKey) {
        g_listForgetEpoch.fetch_add(1ull, std::memory_order_acq_rel);
    }
}

void ForgetDeferredRefsForDevice(ID3D12Device* device) noexcept
{
    ListDeferredRefRegistry::Instance().ForgetDevice(device);
    if (device) {
        g_listForgetEpoch.fetch_add(1ull, std::memory_order_acq_rel);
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

bool ThreadStagingBlock::Allocate(
    ID3D12Device& reqDevice, UINT64 bytes,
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

    if (!registered) {
        registered = LiveStagingBlockRegistry::Instance().Register(this);
    }
    std::lock_guard<std::mutex> blockLock(stateMutex);

    const UINT64 curEpoch = g_resetEpoch.load(std::memory_order_acquire);
    const bool epochOrDeviceChanged = (resetEpoch != curEpoch || device != &reqDevice);
    if (epochOrDeviceChanged || !resource || !mapped || alignedBytes > capacity - used) {
        if (epochOrDeviceChanged || nextBlockBytes == 0ull) {
            nextBlockBytes = kInitialStagingBlockBytes;
        } else {
            nextBlockBytes = (nextBlockBytes <= kMaxStagingBlockBytes / 2ull)
                ? (nextBlockBytes * 2ull)
                : kMaxStagingBlockBytes;
        }
        UINT64 allocBytes = nextBlockBytes;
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

UINT64 ThreadLocalScratch::TlsRegistryInstanceTracker::InstanceGenFor(
    const pc_compat::ScarlettResourceAddressRegistry* reg) noexcept
{
    if (!reg) {
        return 0ull;
    }
    if (lastReg == reg && !lastLifetime.expired()) {
        return instanceGen;
    }
    lastReg = reg;
    lastLifetime = reg->weak_from_this();
    ++instanceGen;
    if (instanceGen == 0ull) {
        instanceGen = 1ull;
    }
    return instanceGen;
}

uint32_t ThreadLocalScratch::NextFastResMapGen() noexcept
{
    ++fastResMapGen;
    if (fastResMapGen == 0u) {
        for (auto& s : fastResMap) {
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
    if (gen == 0u) {
        return nullptr;
    }
    uint64_t h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res)) >> 4u;
    h ^= h >> 33u;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33u;
    const size_t mask = kFastResMapSlots - 1u;
    const size_t start = static_cast<size_t>(h) & mask;
    for (size_t probe = 0u; probe < 16u; ++probe) {
        auto& slot = fastResMap[(start + probe) & mask];
        if (slot.gen != gen) {
            slot.gen = gen;
            slot.res = res;
            slot.baseAddress = 0ull;
            slot.backingBytes = 0ull;
            slot.width = 0ull;
            slot.bindingToken = 0ull;
            slot.firstSpanIdx = 0u;
            slot.lastSpanIdx = 0u;
            slot.spanCount = 0u;
            slot.valid = 0u;
            slot.coversFullBuffer = 0u;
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

std::mutex g_tlsScratchRegistryMutex;
std::vector<ThreadLocalScratch*> g_tlsScratchRegistry;

void RegisterTlsScratch(ThreadLocalScratch* scratch) noexcept
{
    try {
        std::lock_guard lock(g_tlsScratchRegistryMutex);
        g_tlsScratchRegistry.push_back(scratch);
    } catch (...) {
    }
}

void UnregisterTlsScratch(ThreadLocalScratch* scratch) noexcept
{
    std::lock_guard lock(g_tlsScratchRegistryMutex);
    const auto it = std::find(g_tlsScratchRegistry.begin(), g_tlsScratchRegistry.end(), scratch);
    if (it != g_tlsScratchRegistry.end()) g_tlsScratchRegistry.erase(it);
}

struct TlsScratchExitGuard {
    bool counted = false;
    ThreadLocalScratch* scratch = nullptr;
    ~TlsScratchExitGuard()
    {
        // Runs before the thread-local scratch storage is destroyed, so the
        // pending counters are still readable. Flush first, then unregister:
        // a concurrent snapshot holding the registry lock either sums the
        // pending values or reads them after they reached the globals.
        if (scratch) {
            FlushPendingHotStats(*scratch);
            UnregisterTlsScratch(scratch);
        }
        if (counted) {
            g_stats.tlsThreadCount.fetch_sub(1ull, std::memory_order_relaxed);
        }
    }
};
} // namespace

ThreadLocalScratch* TryGetTlsScratch() noexcept
{
    auto& slot = TlsScratchStorage();
    if (!slot) {
        slot.reset(new (std::nothrow) ThreadLocalScratch());
        if (slot) {
            static thread_local TlsScratchExitGuard s_guard;
            s_guard.counted = true;
            s_guard.scratch = slot.get();
            RegisterTlsScratch(slot.get());
            const UINT64 now = g_stats.tlsThreadCount.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            UINT64 peak = g_stats.tlsThreadPeakCount.load(std::memory_order_relaxed);
            while (peak < now &&
                   !g_stats.tlsThreadPeakCount.compare_exchange_weak(
                       peak, now, std::memory_order_relaxed, std::memory_order_relaxed)) {
            }
        }
    }
    return slot.get();
}

ThreadLocalScratch* PeekTlsScratch() noexcept
{
    return TlsScratchStorage().get();
}

void FlushPendingHotStats(ThreadLocalScratch& scratch) noexcept
{
    auto& pending = scratch.pendingHot;
    const UINT64 calls = pending.calls.exchange(0ull, std::memory_order_relaxed);
    if (calls) g_stats.calls.fetch_add(calls, std::memory_order_relaxed);
    const UINT64 memoSkips = pending.memoSkips.exchange(0ull, std::memory_order_relaxed);
    if (memoSkips) g_stats.memoSkips.fetch_add(memoSkips, std::memory_order_relaxed);
    const UINT64 hits = pending.listCacheHits.exchange(0ull, std::memory_order_relaxed);
    if (hits) g_stats.listCacheHits.fetch_add(hits, std::memory_order_relaxed);
    const UINT64 misses = pending.listCacheMisses.exchange(0ull, std::memory_order_relaxed);
    if (misses) g_stats.listCacheMisses.fetch_add(misses, std::memory_order_relaxed);
    const UINT64 inserts = pending.listCacheInserts.exchange(0ull, std::memory_order_relaxed);
    if (inserts) g_stats.listCacheInserts.fetch_add(inserts, std::memory_order_relaxed);
}

bool AppendListDeferredGpuWriteRanges(
    const void* listKey,
    UINT64 listIdentity,
    UINT64 listGeneration,
    const ID3D12Resource* nativeBuffer,
    UINT64 nativeBaseOffset,
    UINT64 effectiveSpan,
    std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange>& outRanges,
    bool& outWhole) noexcept
{
    if (!listKey || !nativeBuffer || effectiveSpan == 0ull || outWhole) {
        return false;
    }
    const auto tiles = pc_compat::GetWritableBufferTileLayout(*nativeBuffer);
    return ListDeferredRefRegistry::Instance().AppendGpuWriteRanges(
        listKey, listIdentity, listGeneration, nativeBuffer, nativeBaseOffset, effectiveSpan,
        tiles.get(), outRanges, outWhole);
}

} // namespace uma_refresh_detail

using namespace uma_refresh_detail;

bool UmaBufferBinding::IsCurrent(ID3D12Resource* nativeBuffer) const noexcept
{
    if (token == 0ull) return true; // Explicit backing without a title registry.
    const auto owner = registry.lock();
    return owner && owner->IsNativeBindingCurrent(nativeBuffer, token);
}

bool UmaBufferRefreshEnabled() noexcept
{
    static const bool s_enabled = []() noexcept -> bool {
        char val[16]{};
        const DWORD len = GetEnvironmentVariableA(
            "PC_COMPAT_UMA_BUFFER_REFRESH", val, static_cast<DWORD>(sizeof(val)));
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
        const DWORD len = GetEnvironmentVariableA(
            "PC_COMPAT_UMA_BUF_ROOT_SRV_MB", val, static_cast<DWORD>(sizeof(val)));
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

// R118 shared basic parsing of one native UAV view (published lease binding or
// token-resolved view). Consumers keep their own policies on these raw facts:
// alias/barrier keeps an unbounded writer for !outRangeValid buffer views,
// deferred GPU-write recording applies native-width clipping and its span cap.
// The resource description is fetched only for UNKNOWN-dimension views (kind
// classification) or when needNativeWidth requests it (deferred width clip);
// explicit BUFFER/TEXTURE views otherwise cost no GetDesc call.
void ParseNativeUavViewBasic(
    ID3D12Resource* resource,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC& view,
    bool needNativeWidth,
    bool& outIsBufferView,
    bool& outFetchedResourceDesc,
    D3D12_RESOURCE_DESC& outResourceDesc,
    UINT64& outElemBytes,
    UINT64& outBeginBytes,
    UINT64& outRawSpanBytes,
    bool& outRangeValid) noexcept
{
    outIsBufferView = false;
    outFetchedResourceDesc = false;
    outResourceDesc = {};
    outElemBytes = 0ull;
    outBeginBytes = 0ull;
    outRawSpanBytes = 0ull;
    outRangeValid = false;
    const bool defaultView = view.ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN;
    if (resource != nullptr && (defaultView || needNativeWidth)) {
        outResourceDesc = resource->GetDesc();
        outFetchedResourceDesc = true;
    }
    outIsBufferView = view.ViewDimension == D3D12_UAV_DIMENSION_BUFFER ||
        (defaultView && outFetchedResourceDesc &&
         outResourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    if (view.ViewDimension != D3D12_UAV_DIMENSION_BUFFER) {
        return;
    }
    UINT64 elemBytes = 0ull;
    if ((view.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u) {
        elemBytes = 4ull;
    } else if (view.Buffer.StructureByteStride != 0u) {
        elemBytes = static_cast<UINT64>(view.Buffer.StructureByteStride);
    } else {
        elemBytes = pc_compat::GpuWrittenResourceTracker::EstimateFormatElementBytes(view.Format);
    }
    outElemBytes = elemBytes;
    if (elemBytes == 0ull || view.Buffer.NumElements == 0u ||
        view.Buffer.FirstElement > UINT64_MAX / elemBytes ||
        static_cast<UINT64>(view.Buffer.NumElements) >
            (UINT64_MAX / elemBytes) - view.Buffer.FirstElement) {
        return;
    }
    outBeginBytes = view.Buffer.FirstElement * elemBytes;
    outRawSpanBytes = static_cast<UINT64>(view.Buffer.NumElements) * elemBytes;
    outRangeValid = true;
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
    AcquireSRWLockShared(&shard.lock);
    const bool exists = shard.entries.contains(nativeBuffer) || shard.projected.contains(nativeBuffer);
    ReleaseSRWLockShared(&shard.lock);
    if (!exists) {
        ForgetUmaBufferPrologueBuffer(nativeBuffer);
        return;
    }

    std::shared_ptr<BufferSyncRecord> removed;
    std::vector<std::shared_ptr<BufferSyncRecord>> removedProjections;
    AcquireSRWLockExclusive(&shard.lock);
    const auto [first, last] = shard.projected.equal_range(nativeBuffer);
    const bool removedProjection = first != last;
    for (auto it = first; it != last; ++it) {
        it->second->alive.store(false, std::memory_order_release);
        try {
            removedProjections.push_back(std::move(it->second));
        } catch (...) {
        }
    }
    shard.projected.erase(first, last);
    if (const auto it = shard.entries.find(nativeBuffer); it != shard.entries.end()) {
        removed = std::move(it->second);
        if (removed) {
            removed->alive.store(false, std::memory_order_release);
        }
        shard.entries.erase(it);
    }
    if (removed || removedProjection) {
        g_bindlessRefLossEpoch.fetch_add(1ull, std::memory_order_release);
        g_listForgetEpoch.fetch_add(1ull, std::memory_order_acq_rel);
    }
    ReleaseSRWLockExclusive(&shard.lock);
    const auto disarmRecordRoBlocks = [](const std::shared_ptr<BufferSyncRecord>& target) noexcept {
        if (!target) {
            return;
        }
        std::unique_lock<std::shared_mutex> stateLock(target->syncMutex);
        if (!target->roBlocks.empty() && target->roBasePage >= 0x10000ull) {
            auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
            for (size_t b = 0u; b < target->roBlocks.size(); ++b) {
                if (target->roBlocks[b].armed == 0u) {
                    continue;
                }
                const UINT64 titlePage = target->roBasePage + (static_cast<UINT64>(b) << kLargePageShift);
                roGuard.DisarmRange(titlePage, kTitlePageBytes);
                const UINT64 cpuAlias = pc_compat::TranslateScarlettUmaAlias(titlePage);
                if (cpuAlias >= 0x10000ull) {
                    const UINT64 aliasPage = cpuAlias & ~(kTitlePageBytes - 1ull);
                    if (aliasPage != titlePage) {
                        roGuard.DisarmRange(aliasPage, kTitlePageBytes);
                    }
                }
            }
        }
    };
    disarmRecordRoBlocks(removed);
    for (const auto& projRec : removedProjections) {
        disarmRecordRoBlocks(projRec);
    }

    ForgetUmaBufferPrologueBuffer(nativeBuffer);
}

namespace {

struct ThreadActiveDeferredGpuWriteList {
    ID3D12Device* device = nullptr;
    const void* listKey = nullptr;
    UINT64 listIdentity = 0ull;
    UINT64 listGeneration = 0ull;
};

thread_local ThreadActiveDeferredGpuWriteList g_tlsDeferredGpuWriteList{};

// Deferred GPU-write policy over ParseNativeUavViewBasic facts for an explicit
// BUFFER view: native-width clipping plus the existing wide-span drop. The
// drop mirrors GpuWrittenResourceTracker::MarkUavWritten, which deliberately
// avoids marking shared placed arenas whole-written for unbounded/wide views.
[[nodiscard]] bool ComputeDeferredBufferRangeFromBasic(
    bool rangeValid,
    UINT64 beginBytes,
    UINT64 rawSpanBytes,
    UINT64 nativeResourceWidth,
    UINT64& outBegin,
    UINT64& outEnd) noexcept
{
    if (!rangeValid) {
        return false;
    }
    if (nativeResourceWidth > 0ull && beginBytes >= nativeResourceWidth) {
        return false;
    }
    const UINT64 availSpan = (nativeResourceWidth > 0ull)
        ? (nativeResourceWidth - beginBytes)
        : UINT64_MAX;
    const UINT64 span = (std::min)(rawSpanBytes, availSpan);
    constexpr UINT64 kMaxBoundedBufferUavSpanBytes = 64ull * 1024ull * 1024ull;
    if (span == 0ull || span >= kMaxBoundedBufferUavSpanBytes) {
        return false;
    }
    outBegin = beginBytes;
    outEnd = (span > UINT64_MAX - beginBytes) ? UINT64_MAX : (beginBytes + span);
    return outEnd > outBegin;
}

} // namespace

ScopedDeferredGpuWriteList::ScopedDeferredGpuWriteList(
    ID3D12Device* device,
    const void* listKey,
    UINT64 listIdentity,
    UINT64 listGeneration) noexcept
    : prevDevice_(g_tlsDeferredGpuWriteList.device)
    , prevListKey_(g_tlsDeferredGpuWriteList.listKey)
    , prevListIdentity_(g_tlsDeferredGpuWriteList.listIdentity)
    , prevListGeneration_(g_tlsDeferredGpuWriteList.listGeneration)
{
    g_tlsDeferredGpuWriteList = {device, listKey, listIdentity, listGeneration};
}

ScopedDeferredGpuWriteList::~ScopedDeferredGpuWriteList() noexcept
{
    g_tlsDeferredGpuWriteList = {prevDevice_, prevListKey_, prevListIdentity_, prevListGeneration_};
}

namespace {

// Lock-free per-thread dedup for repeated deferred GPU write recordings on the same
// open command list (eliminates repeated ListDeferredBucket exclusive locks on repeat
// dispatches writing the same UAV buffer or reusing an immutable P01 DynamicTableLease).
struct DeferredWriteDedupTls {
    static constexpr size_t kListSlots = 4u;
    static constexpr size_t kRangeSlots = 64u;
    static constexpr size_t kLeaseSlots = 64u;

    struct RangeEntry {
        const ID3D12Resource* resource = nullptr;
        UINT64 begin = 0ull;
        UINT64 end = 0ull;
        uint32_t gen = 0u;
    };
    struct LeaseEntry {
        uint64_t summaryId = 0ull;
        UINT maxSlotCount = 0u;
        uint32_t gen = 0u;
    };
    struct ListState {
        ID3D12Device* device = nullptr;
        const void* listKey = nullptr;
        UINT64 listIdentity = 0ull;
        UINT64 listGeneration = 0ull;
        UINT64 resetEpoch = 0ull;
        UINT64 forgetEpoch = 0ull;
        uint32_t entryGen = 0u;
        std::array<RangeEntry, kRangeSlots> ranges{};
        std::array<LeaseEntry, kLeaseSlots> leases{};

        void Reset(ID3D12Device* dev, const void* key, UINT64 id, UINT64 gen,
                   UINT64 resetEp, UINT64 forgetEp) noexcept
        {
            device = dev;
            listKey = key;
            listIdentity = id;
            listGeneration = gen;
            resetEpoch = resetEp;
            forgetEpoch = forgetEp;
            ++entryGen;
            if (entryGen == 0u) {
                for (auto& r : ranges) r.gen = 0u;
                for (auto& l : leases) l.gen = 0u;
                entryGen = 1u;
            }
        }
    };

    std::array<ListState, kListSlots> lists{};
    size_t nextVictim = 0u;

    ListState& Acquire(ID3D12Device* dev, const void* key, UINT64 id, UINT64 gen,
                       UINT64 resetEp, UINT64 forgetEp) noexcept
    {
        for (auto& s : lists) {
            if (s.listKey == key && s.listIdentity == id && s.device == dev) {
                // Older deferred writer entries belong to the previous
                // recording of this list. Invalidate them in place.
                if (s.listGeneration != gen || s.resetEpoch != resetEp || s.forgetEpoch != forgetEp) {
                    s.Reset(dev, key, id, gen, resetEp, forgetEp);
                }
                return s;
            }
        }
        auto& victim = lists[nextVictim++ & (kListSlots - 1u)];
        victim.Reset(dev, key, id, gen, resetEp, forgetEp);
        return victim;
    }
};

DeferredWriteDedupTls& GetDeferredWriteDedupTls() noexcept
{
    static thread_local DeferredWriteDedupTls s_dedup{};
    return s_dedup;
}

} // namespace

void RecordListDeferredGpuWriteRange(
    ID3D12Device* device,
    const void* listKey,
    UINT64 listIdentity,
    UINT64 listGeneration,
    ID3D12Resource* nativeBuffer,
    UINT64 begin,
    UINT64 end) noexcept
{
    if (!nativeBuffer || end <= begin) {
        return;
    }
    if (!listKey) {
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(nativeBuffer, begin, end);
        return;
    }
    DeferredWriteDedupTls::ListState* dedupList = nullptr;
    size_t dedupIdx = 0u;
    const UINT64 curResetEp = g_resetEpoch.load(std::memory_order_acquire);
    const UINT64 curForgetEp = g_listForgetEpoch.load(std::memory_order_acquire);
    if (device != nullptr) {
        dedupList = &GetDeferredWriteDedupTls().Acquire(
            device, listKey, listIdentity, listGeneration, curResetEp, curForgetEp);
        uint64_t h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(nativeBuffer)) >> 4u;
        h ^= begin * 0x9E3779B97F4A7C15ull;
        h ^= h >> 33u;
        dedupIdx = static_cast<size_t>(h) & (DeferredWriteDedupTls::kRangeSlots - 1u);
        const auto& e = dedupList->ranges[dedupIdx];
        if (e.gen == dedupList->entryGen && e.resource == nativeBuffer &&
            begin >= e.begin && end <= e.end &&
            g_listForgetEpoch.load(std::memory_order_acquire) == curForgetEp &&
            g_resetEpoch.load(std::memory_order_acquire) == curResetEp) {
            return;
        }
    }
    auto bucket = ListDeferredRefRegistry::Instance().AcquireExclusiveBucketForRecording(
        device, listKey, listIdentity, nullptr);
    if (!bucket) {
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(nativeBuffer, begin, end);
        return;
    }
    if (bucket->listIdentity != listIdentity || bucket->listGeneration != listGeneration ||
        (device && bucket->device && bucket->device != device)) {
        bucket->ClearRefsLocked(device, listIdentity, listGeneration);
    } else if (device && !bucket->device) {
        bucket->device = device;
    }
    const bool recorded = bucket->AddGpuWriteLocked(nativeBuffer, begin, end);
    ReleaseSRWLockExclusive(&bucket->lock);
    if (!recorded) {
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(nativeBuffer, begin, end);
        return;
    }
    if (dedupList != nullptr &&
        g_listForgetEpoch.load(std::memory_order_acquire) == curForgetEp &&
        g_resetEpoch.load(std::memory_order_acquire) == curResetEp) {
        auto& e = dedupList->ranges[dedupIdx];
        if (e.gen == dedupList->entryGen && e.resource == nativeBuffer &&
            begin <= e.end && end >= e.begin) {
            e.begin = (std::min)(e.begin, begin);
            e.end = (std::max)(e.end, end);
        } else {
            e = DeferredWriteDedupTls::RangeEntry{nativeBuffer, begin, end, dedupList->entryGen};
        }
    }
}

void RecordListDeferredGpuUavWrite(
    ID3D12Device* device,
    const void* listKey,
    UINT64 listIdentity,
    UINT64 listGeneration,
    ID3D12Resource* nativeBuffer,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc) noexcept
{
    if (!nativeBuffer) {
        return;
    }
    const bool isBufferView = desc
        ? (desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER ||
           (desc->ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN &&
            nativeBuffer->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER))
        : (nativeBuffer->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    if (!isBufferView || !listKey) {
        pc_compat::GpuWrittenResourceTracker::Instance().MarkUavWritten(nativeBuffer, desc);
        return;
    }
    UINT64 begin = 0ull;
    UINT64 end = 0ull;
    bool rangeOk = false;
    if (desc != nullptr && desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
        bool parsedIsBufferView = false;
        bool fetchedDesc = false;
        bool rangeValid = false;
        D3D12_RESOURCE_DESC resDesc{};
        UINT64 elemBytes = 0ull;
        UINT64 beginBytes = 0ull;
        UINT64 rawSpanBytes = 0ull;
        ParseNativeUavViewBasic(nativeBuffer, *desc, true, parsedIsBufferView, fetchedDesc,
            resDesc, elemBytes, beginBytes, rawSpanBytes, rangeValid);
        const UINT64 nativeWidth =
            (fetchedDesc && resDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) ? resDesc.Width : 0ull;
        rangeOk = ComputeDeferredBufferRangeFromBasic(rangeValid, beginBytes, rawSpanBytes,
            nativeWidth, begin, end);
    } else {
        // UNKNOWN-dimension buffer view or no view desc on a buffer resource:
        // previous whole-buffer range semantics.
        begin = 0ull;
        end = UINT64_MAX;
        rangeOk = true;
    }
    if (!rangeOk) {
        return;
    }
    RecordListDeferredGpuWriteRange(device, listKey, listIdentity, listGeneration, nativeBuffer, begin, end);
}

void RecordListDeferredLeaseUavWrites(
    ID3D12Device* device,
    const void* listKey,
    UINT64 listIdentity,
    UINT64 listGeneration,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease,
    UINT maxSlotCount) noexcept
{
    if (!lease || !lease->HasPublishedUavBindings()) {
        return;
    }
    const auto& accessSummary = lease->ResourceAccessSummary();
    const uint64_t summaryId = accessSummary ? accessSummary->summaryId : 0ull;
    DeferredWriteDedupTls::ListState* leaseDedupList = nullptr;
    size_t leaseDedupIdx = 0u;
    const UINT64 curResetEp = g_resetEpoch.load(std::memory_order_acquire);
    const UINT64 curForgetEp = g_listForgetEpoch.load(std::memory_order_acquire);
    if (listKey != nullptr && device != nullptr && summaryId != 0ull) {
        leaseDedupList = &GetDeferredWriteDedupTls().Acquire(
            device, listKey, listIdentity, listGeneration, curResetEp, curForgetEp);
        uint64_t lh = summaryId * 0x9E3779B97F4A7C15ull;
        lh ^= lh >> 33u;
        leaseDedupIdx = static_cast<size_t>(lh) & (DeferredWriteDedupTls::kLeaseSlots - 1u);
        const auto& le = leaseDedupList->leases[leaseDedupIdx];
        if (le.gen == leaseDedupList->entryGen &&
            le.summaryId == summaryId &&
            le.maxSlotCount >= maxSlotCount &&
            g_listForgetEpoch.load(std::memory_order_acquire) == curForgetEp &&
            g_resetEpoch.load(std::memory_order_acquire) == curResetEp) {
            return;
        }
    }
    const auto bindings = lease->PublishedUavBindings();
    if (bindings.empty()) {
        return;
    }
    std::array<DeferredGpuWriteRange, 32u> stackRanges{};
    size_t stackCount = 0u;
    std::vector<DeferredGpuWriteRange> heapRanges;
    const auto appendRange = [&](ID3D12Resource* res, UINT64 begin, UINT64 end) noexcept {
        if (!res || end <= begin) {
            return;
        }
        if (heapRanges.empty() && stackCount < stackRanges.size()) {
            stackRanges[stackCount++] = DeferredGpuWriteRange{res, begin, end};
            return;
        }
        try {
            if (heapRanges.empty()) {
                heapRanges.reserve(stackCount + 16u);
                heapRanges.insert(heapRanges.end(), stackRanges.data(), stackRanges.data() + stackCount);
            }
            heapRanges.push_back(DeferredGpuWriteRange{res, begin, end});
        } catch (...) {
        }
    };
    size_t storedIdx = 0u;
    for (const auto& binding : bindings) {
        if (binding.slot >= maxSlotCount) {
            break;
        }
        if (binding.resource) {
            const UavAccessEntry* storedFacts = nullptr;
            if (accessSummary) {
                const auto& storedEntries = accessSummary->uavEntries;
                while (storedIdx < storedEntries.size() &&
                       storedEntries[storedIdx].relativeSlot < binding.slot) {
                    ++storedIdx;
                }
                if (storedIdx < storedEntries.size() &&
                    storedEntries[storedIdx].relativeSlot == binding.slot &&
                    storedEntries[storedIdx].resource == binding.resource) {
                    storedFacts = &storedEntries[storedIdx];
                }
            }
            bool isBufferView = false;
            bool fetchedDesc = false;
            bool rangeValid = false;
            D3D12_RESOURCE_DESC resDesc{};
            UINT64 elemBytes = 0ull;
            UINT64 beginBytes = 0ull;
            UINT64 rawSpanBytes = 0ull;
            if (storedFacts != nullptr) {
                isBufferView = storedFacts->isBufferView;
                fetchedDesc = storedFacts->fetchedResourceDesc;
                resDesc = storedFacts->resourceDesc;
                elemBytes = storedFacts->elemBytes;
                beginBytes = storedFacts->beginBytes;
                rawSpanBytes = storedFacts->rawSpanBytes;
                rangeValid = storedFacts->rangeValid;
            } else {
                ParseNativeUavViewBasic(binding.resource, binding.desc,
                    binding.desc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER,
                    isBufferView, fetchedDesc, resDesc, elemBytes, beginBytes, rawSpanBytes, rangeValid);
            }
            if (binding.desc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
                const UINT64 nativeWidth =
                    (fetchedDesc && resDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
                        ? resDesc.Width : 0ull;
                UINT64 begin = 0ull;
                UINT64 end = 0ull;
                if (ComputeDeferredBufferRangeFromBasic(rangeValid, beginBytes, rawSpanBytes,
                        nativeWidth, begin, end)) {
                    appendRange(binding.resource, begin, end);
                }
            } else if (binding.desc.ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN &&
                       fetchedDesc && resDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
                appendRange(binding.resource, 0ull, UINT64_MAX);
            }
        }
        if (binding.counter) {
            appendRange(binding.counter, 0ull, UINT64_MAX);
        }
    }
    const std::span<const DeferredGpuWriteRange> collected = heapRanges.empty()
        ? std::span<const DeferredGpuWriteRange>(stackRanges.data(), stackCount)
        : std::span<const DeferredGpuWriteRange>(heapRanges.data(), heapRanges.size());
    if (collected.empty()) {
        return;
    }
    if (!listKey) {
        auto& tracker = pc_compat::GpuWrittenResourceTracker::Instance();
        for (const auto& r : collected) {
            tracker.MarkWritten(r.resource, r.begin, r.end);
        }
        return;
    }
    auto bucket = ListDeferredRefRegistry::Instance().AcquireExclusiveBucketForRecording(
        device, listKey, listIdentity, nullptr);
    if (!bucket) {
        auto& tracker = pc_compat::GpuWrittenResourceTracker::Instance();
        for (const auto& r : collected) {
            tracker.MarkWritten(r.resource, r.begin, r.end);
        }
        return;
    }
    if (bucket->listIdentity != listIdentity || bucket->listGeneration != listGeneration ||
        (device && bucket->device && bucket->device != device)) {
        bucket->ClearRefsLocked(device, listIdentity, listGeneration);
    } else if (device && !bucket->device) {
        bucket->device = device;
    }
    bool allRecorded = true;
    for (const auto& r : collected) {
        allRecorded = bucket->AddGpuWriteLocked(r.resource, r.begin, r.end) && allRecorded;
    }
    ReleaseSRWLockExclusive(&bucket->lock);
    if (!allRecorded) {
        auto& tracker = pc_compat::GpuWrittenResourceTracker::Instance();
        for (const auto& r : collected) {
            tracker.MarkWritten(r.resource, r.begin, r.end);
        }
        return;
    }
    if (leaseDedupList != nullptr &&
        g_listForgetEpoch.load(std::memory_order_acquire) == curForgetEp &&
        g_resetEpoch.load(std::memory_order_acquire) == curResetEp) {
        leaseDedupList->leases[leaseDedupIdx] = DeferredWriteDedupTls::LeaseEntry{
            summaryId, maxSlotCount, leaseDedupList->entryGen};
    }
}

void RecordDeferredOrImmediateBufferGpuWrite(
    ID3D12Resource* nativeBuffer,
    UINT64 begin,
    UINT64 end) noexcept
{
    if (!nativeBuffer || end <= begin) {
        return;
    }
    if (g_tlsDeferredGpuWriteList.listKey != nullptr) {
        RecordListDeferredGpuWriteRange(
            g_tlsDeferredGpuWriteList.device,
            g_tlsDeferredGpuWriteList.listKey,
            g_tlsDeferredGpuWriteList.listIdentity,
            g_tlsDeferredGpuWriteList.listGeneration,
            nativeBuffer, begin, end);
        return;
    }
    pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(nativeBuffer, begin, end);
}

bool HasListDeferredGpuWriteOverlap(
    const void* listKey,
    UINT64 listIdentity,
    UINT64 listGeneration,
    const ID3D12Resource* nativeBuffer,
    UINT64 offset,
    UINT64 bytes) noexcept
{
    if (!listKey || !nativeBuffer || bytes == 0ull) {
        return false;
    }
    const UINT64 end = (bytes <= UINT64_MAX - offset) ? (offset + bytes) : UINT64_MAX;
    const auto tiles = pc_compat::GetWritableBufferTileLayout(*nativeBuffer);
    return ListDeferredRefRegistry::Instance().HasGpuWriteOverlap(
        listKey, listIdentity, listGeneration, nativeBuffer, offset, end, tiles.get());
}

void PublishSubmissionGpuWrites(const SubmissionUmaPlan& plan) noexcept
{
    PublishMergedGpuWriteRanges(plan.gpuWrites);
}

void NoteSubmittedGpuWriteOnUmaBuffer(
    ID3D12Resource* nativeBuffer,
    UINT64 begin,
    UINT64 end) noexcept
{
    if (!nativeBuffer || end <= begin) {
        return;
    }
    auto& shard = GetBufferShards()[ShardIndexFor(nativeBuffer)];
    std::shared_ptr<BufferSyncRecord> rec;
    AcquireSRWLockShared(&shard.lock);
    if (const auto it = shard.entries.find(nativeBuffer); it != shard.entries.end()) {
        rec = it->second;
    }
    const auto [projFirst, projLast] = shard.projected.equal_range(nativeBuffer);
    for (auto it = projFirst; it != projLast; ++it) {
        if (it->second && it->second->alive.load(std::memory_order_acquire)) {
            it->second->initialWasGpuWritten.store(true, std::memory_order_release);
        }
    }
    ReleaseSRWLockShared(&shard.lock);
    if (!rec || !rec->alive.load(std::memory_order_acquire)) {
        return;
    }
    // An already-submitted batch wrote this buffer on the GPU; immediately prevent any
    // later-submitting list whose recording snapshotted CpuOwned from bypassing
    // respectGpuWritten during its initial UMA sync.
    rec->initialWasGpuWritten.store(true, std::memory_order_release);
    if (end == UINT64_MAX) {
        return;
    }
    const bool beginUnaligned = (begin & (kSubPageBytes - 1ull)) != 0ull;
    const bool endUnaligned = (end & (kSubPageBytes - 1ull)) != 0ull;
    if (!beginUnaligned && !endUnaligned) {
        return;
    }
    if (!rec->initialized.load(std::memory_order_acquire)) {
        return;
    }
    std::unique_lock<std::shared_mutex> lock(rec->syncMutex);
    if (!rec->alive.load(std::memory_order_acquire) ||
        !rec->initialized.load(std::memory_order_acquire) ||
        rec->binding.isProjectedBuffer ||
        rec->domain == SyncDomain::InPlaceOrReadback ||
        rec->titleBaseAddr < 0x10000ull ||
        rec->effectiveSpan == 0ull) {
        return;
    }
    const UINT64 clampedEnd = (std::min)(end, rec->effectiveSpan);
    if (clampedEnd <= begin) {
        return;
    }
    size_t candPages[2]{};
    size_t candCount = 0u;
    if (beginUnaligned) {
        candPages[candCount++] = static_cast<size_t>(begin >> kSmallPageShift);
    }
    if ((clampedEnd & (kSubPageBytes - 1ull)) != 0ull) {
        const size_t pEnd = static_cast<size_t>((clampedEnd - 1ull) >> kSmallPageShift);
        if (candCount == 0u || candPages[0] != pEnd) {
            candPages[candCount++] = pEnd;
        }
    }
    if (candCount == 0u) {
        return;
    }
    static thread_local std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange> tlSeedRanges;
    tlSeedRanges.clear();
    bool gpuWhole = false;
    if (pc_compat::GpuWrittenResourceTracker::Instance().GetRangeSnapshot(
            nativeBuffer, tlSeedRanges, gpuWhole) != S_OK ||
        gpuWhole || tlSeedRanges.empty()) {
        return;
    }
    std::array<std::byte, kSubPageBytes> tmpPage{};
    for (size_t i = 0u; i < candCount; ++i) {
        const size_t p = candPages[i];
        const UINT64 pageOff = static_cast<UINT64>(p) << kSmallPageShift;
        if (pageOff >= rec->effectiveSpan) {
            continue;
        }
        const UINT64 pageLen = (std::min)(kSubPageBytes, rec->effectiveSpan - pageOff);
        bool readOk = false;
        if (rec->cpuBaseAddr >= 0x10000ull && pageOff <= UINT64_MAX - rec->cpuBaseAddr) {
            readOk = CopyCpuUmaRangeGuarded(
                rec->cpuBaseAddr + pageOff, tmpPage.data(), static_cast<size_t>(pageLen));
        }
        if (!readOk && pageOff <= UINT64_MAX - rec->titleBaseAddr) {
            readOk = ReadTitleUmaRange(
                rec->titleBaseAddr + pageOff, tmpPage.data(), static_cast<size_t>(pageLen));
        }
        if (!readOk) {
            continue;
        }
        UINT64 rangeKey = 0ull;
        UINT64 subHash = 0ull;
        if (ComputePartialGpuSubrangeHash(
                tmpPage.data(), pageOff, pageLen, tlSeedRanges, rangeKey, subHash)) {
            try {
                if (rec->partialGpuSubHashes.size() >= BufferSyncRecord::kMaxPartialGpuSubHashes &&
                    rec->partialGpuSubHashes.find(p) == rec->partialGpuSubHashes.end()) {
                    rec->partialGpuSubHashes.clear();
                }
                rec->partialGpuSubHashes[p] = BufferSyncRecord::PartialGpuSubHashEntry{rangeKey, subHash};
            } catch (...) {
            }
        } else {
            rec->partialGpuSubHashes.erase(p);
        }
    }
}

void ForgetUmaListRefs(const void* listKey) noexcept
{
    ForgetDeferredRefsForList(listKey);
}

HRESULT SealUmaListPrefix(ID3D12Device* device, const UmaSubmittedListKey& from,
                          const UmaSubmittedListKey& to) noexcept
{
    return ListDeferredRefRegistry::Instance().SealPrefix(device, from, to);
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
    if (skipKind != 0u) {
        return true;
    }
    return pc_compat::ScarlettResource::IsResourceOrProxyAliasPoolGpuOwned(
        const_cast<ID3D12Resource*>(nativeBuffer));
}

namespace {

void StampRadixRangeChunkedExistingLeaves(
    pc_compat::UmaPageEpochRadix& radix,
    UINT64 startVa,
    UINT64 endVa,
    uint64_t epoch) noexcept
{
    if (epoch == 0ull || endVa <= startVa || endVa <= 0x10000ull) {
        return;
    }
    const UINT64 clampedStart = (startVa < 0x10000ull) ? 0x10000ull : startVa;
    const UINT64 totalBytes = endVa - clampedStart;
    constexpr UINT64 kMaxChunkedRangeBytes = 64ull * 1024ull * 1024ull * 1024ull;
    if (totalBytes > kMaxChunkedRangeBytes) {
        radix.StampGlobal(epoch);
        return;
    }
    constexpr UINT64 kChunkBytes = pc_compat::UmaPageEpochRadix::kMaxDirectStampRangeBytes;
    UINT64 cur = clampedStart;
    while (cur < endVa) {
        const UINT64 rem = endVa - cur;
        const UINT64 chunk = (rem > kChunkBytes) ? kChunkBytes : rem;
        radix.StampRangeExistingLeavesOnly(cur, chunk, epoch);
        cur += chunk;
    }
}

void StampResolvedDirectStorageSpan(UINT64 va, UINT64 bytes, bool includeAliases) noexcept
{
    if (va < 0x10000ull || bytes == 0ull) return;
    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    auto& radix = pc_compat::UmaPageEpochRadix::SharedInstance();
    pc_compat::UmaPageEpochRadix::ScopedStamp stamp(radix);
    const uint64_t epoch = stamp.Epoch();
    const auto mark = [&](UINT64 start, UINT64 count) noexcept {
        const UINT64 end = count <= UINT64_MAX - start ? start + count : UINT64_MAX;
        const UINT64 firstPage = start & ~(kTitlePageBytes - 1ull);
        const UINT64 lastPage = (end - 1ull) & ~(kTitlePageBytes - 1ull);
        const UINT64 pages = ((lastPage - firstPage) >> kLargePageShift) + 1ull;
        // Stamp existing leaves in bounded chunks instead of allocating journal
        // state for every address in a large streaming request.
        StampRadixRangeChunkedExistingLeaves(radix, start, end, epoch);
        if (pages <= kMaxRadixWalkPages) {
            roGuard.DisarmRange(firstPage, pages << kLargePageShift);
        } else {
            roGuard.DisarmAll();
            if (pc_compat::IsAddressInStreamingPagePool(start, count)) radix.StampGlobal(epoch);
        }
    };
    mark(va, bytes);
    if (includeAliases && !srv_backing::VisitXcrdapiWriteAliases(va, bytes, mark)) {
        roGuard.DisarmAll();
        radix.StampGlobal(epoch);
    }
    g_stats.directStorageDirtyMarks.fetch_add(1ull, std::memory_order_relaxed);
}

} // namespace

void MarkDirectStorageDirtyRange(UINT64 titleOrCpuVa, UINT64 sizeBytes) noexcept
{
    StampResolvedDirectStorageSpan(titleOrCpuVa, sizeBytes, true);
}

bool PreDrainXmemWriteWatchForReadback(
    ID3D12Resource* sourceNative,
    UINT64 dstStartVa,
    UINT64 dstBytes) noexcept
{
    if (!sourceNative || dstStartVa < 0x10000ull || dstBytes == 0ull) {
        return false;
    }
    std::vector<std::shared_ptr<BufferSyncRecord>> candidates;
    {
        auto& shard = GetBufferShards()[ShardIndexFor(sourceNative)];
        AcquireSRWLockShared(&shard.lock);
        if (const auto it = shard.entries.find(sourceNative);
            it != shard.entries.end() && it->second &&
            it->second->alive.load(std::memory_order_acquire) &&
            it->second->initialized.load(std::memory_order_acquire)) {
            try {
                candidates.push_back(it->second);
            } catch (...) {
            }
        }
        const auto [first, last] = shard.projected.equal_range(sourceNative);
        for (auto it = first; it != last; ++it) {
            if (it->second &&
                it->second->alive.load(std::memory_order_acquire) &&
                it->second->initialized.load(std::memory_order_acquire)) {
                try {
                    candidates.push_back(it->second);
                } catch (...) {
                }
            }
        }
        ReleaseSRWLockShared(&shard.lock);
    }
    if (candidates.empty()) {
        return false;
    }
    const UINT64 chEnd = (dstBytes <= UINT64_MAX - dstStartVa)
        ? (dstStartVa + dstBytes)
        : UINT64_MAX;
    bool anyDrained = false;
    for (const auto& rec : candidates) {
        SyncDomain domain = SyncDomain::Unclassified;
        UINT64 spanStart = 0ull;
        UINT64 spanEnd = 0ull;
        UINT64 vadKey = 0ull;
        {
            std::shared_lock<std::shared_mutex> sl(rec->syncMutex);
            if (!rec->alive.load(std::memory_order_acquire) ||
                !rec->initialized.load(std::memory_order_acquire) ||
                !rec->landed ||
                rec->effectiveSpan == 0ull ||
                rec->titleBaseAddr < 0x10000ull) {
                continue;
            }
            const UINT64 recEnd = (rec->effectiveSpan <= UINT64_MAX - rec->titleBaseAddr)
                ? (rec->titleBaseAddr + rec->effectiveSpan)
                : UINT64_MAX;
            const UINT64 ovBegin = (std::max)(dstStartVa, rec->titleBaseAddr);
            const UINT64 ovEnd = (std::min)(chEnd, recEnd);
            if (ovEnd <= ovBegin) {
                continue;
            }
            domain = rec->domain;
            if (domain == SyncDomain::XmemWriteWatch) {
                if (rec->cpuBaseAddr < 0x10000ull) {
                    continue;
                }
                const UINT64 relBegin = ovBegin - rec->titleBaseAddr;
                const UINT64 relEnd = ovEnd - rec->titleBaseAddr;
                if (relBegin > UINT64_MAX - rec->cpuBaseAddr ||
                    relEnd > UINT64_MAX - rec->cpuBaseAddr) {
                    continue;
                }
                spanStart = rec->cpuBaseAddr + relBegin;
                spanEnd = rec->cpuBaseAddr + relEnd;
                vadKey = (rec->xmemVadBase != 0ull && spanStart >= rec->xmemVadBase)
                    ? rec->xmemVadBase
                    : 0ull;
            } else if (domain != SyncDomain::NativeWriteWatch || rec->nativeWwJournal == nullptr) {
                continue;
            }
        }
        if (domain == SyncDomain::XmemWriteWatch) {
            const pc_compat::ScarlettWriteWatchJournal::XmemPageRange singleSpan{
                static_cast<uintptr_t>(spanStart),
                static_cast<uintptr_t>(spanEnd),
                static_cast<uintptr_t>(vadKey)};
            static_cast<void>(GetWriteWatchJournal().DrainXmemRangesToRadix(
                std::span<const pc_compat::ScarlettWriteWatchJournal::XmemPageRange>(&singleSpan, 1u)));
            anyDrained = true;
            continue;
        }
        std::unique_lock<std::shared_mutex> lock(rec->syncMutex);
        if (rec->domain != SyncDomain::NativeWriteWatch || !rec->nativeWwJournal ||
            rec->cpuBaseAddr < 0x10000ull || rec->effectiveSpan == 0ull || rec->effectiveSpan > SIZE_MAX) {
            continue;
        }
        std::vector<pc_compat::ScarlettWriteWatchJournal::DirtyRange> preDirty;
        uint64_t preObs = 0ull;
        const auto st = rec->nativeWwJournal->QueryDirtySubPagesDetailed(
            reinterpret_cast<const void*>(static_cast<uintptr_t>(rec->cpuBaseAddr)),
            static_cast<size_t>(rec->effectiveSpan),
            rec->nativeWwEpoch,
            preDirty,
            preObs);
        rec->nativeWwPreReadbackCleanEpoch =
            (st == pc_compat::ScarlettWriteWatchJournal::QueryStatus::Ok && preDirty.empty())
                ? preObs
                : 0ull;
        anyDrained = true;
    }
    return anyDrained;
}

void NoteGpuReadbackLandedIntoTitleRange(
    ID3D12Resource* sourceNative,
    UINT64 changedStartVa,
    UINT64 changedBytes) noexcept
{
    if (changedStartVa < 0x10000ull || changedBytes == 0ull) {
        return;
    }
    // Absorb sourceNative's own freshly-landed GPU readback bytes into any
    // projected BufferSyncRecord attached to sourceNative so projected
    // changed_runs CPU reclaim never mistakes sourceNative's own GPU readback
    // bytes for a subsequent CPU write.
    std::vector<std::shared_ptr<BufferSyncRecord>> projectedRecs;
    if (sourceNative) {
        {
            auto& shard = GetBufferShards()[ShardIndexFor(sourceNative)];
            AcquireSRWLockShared(&shard.lock);
            const auto [first, last] = shard.projected.equal_range(sourceNative);
            for (auto it = first; it != last; ++it) {
                if (it->second && it->second->alive.load(std::memory_order_acquire)) {
                    try {
                        projectedRecs.push_back(it->second);
                    } catch (...) {
                    }
                }
            }
            ReleaseSRWLockShared(&shard.lock);
        }
        if (!projectedRecs.empty()) {
            const UINT64 chEnd = (changedBytes <= UINT64_MAX - changedStartVa)
                ? (changedStartVa + changedBytes)
                : UINT64_MAX;
            std::array<std::byte, kSubPageBytes> tmpPage{};
            for (const auto& projRec : projectedRecs) {
                std::unique_lock<std::shared_mutex> pLock(projRec->syncMutex);
                if (!projRec->initialized.load(std::memory_order_acquire) ||
                    projRec->effectiveSpan == 0ull ||
                    projRec->projectedBaselineSlots.empty() ||
                    projRec->titleBaseAddr < 0x10000ull) {
                    continue;
                }
                const UINT64 projEnd = (projRec->effectiveSpan <= UINT64_MAX - projRec->titleBaseAddr)
                    ? (projRec->titleBaseAddr + projRec->effectiveSpan)
                    : UINT64_MAX;
                const UINT64 ovBegin = (std::max)(changedStartVa, projRec->titleBaseAddr);
                const UINT64 ovEnd = (std::min)(chEnd, projEnd);
                if (ovEnd <= ovBegin) {
                    continue;
                }
                const size_t firstP = static_cast<size_t>((ovBegin - projRec->titleBaseAddr) >> kSmallPageShift);
                const size_t lastP = static_cast<size_t>((ovEnd - 1ull - projRec->titleBaseAddr) >> kSmallPageShift);
                for (size_t p = firstP; p <= lastP; ++p) {
                    if (projRec->projectedBaselineSlots.find(p) == projRec->projectedBaselineSlots.end()) {
                        continue;
                    }
                    const UINT64 pageOff = static_cast<UINT64>(p) << kSmallPageShift;
                    if (pageOff >= projRec->effectiveSpan) {
                        break;
                    }
                    const UINT64 pageLen = (std::min)(kSubPageBytes, projRec->effectiveSpan - pageOff);
                    bool readOk = false;
                    if (projRec->cpuBaseAddr >= 0x10000ull &&
                        pageOff <= UINT64_MAX - projRec->cpuBaseAddr) {
                        readOk = CopyCpuUmaRangeGuarded(
                            projRec->cpuBaseAddr + pageOff, tmpPage.data(), static_cast<size_t>(pageLen));
                    }
                    if (!readOk) {
                        readOk = ReadTitleUmaRange(
                            projRec->titleBaseAddr + pageOff, tmpPage.data(), static_cast<size_t>(pageLen));
                    }
                    if (readOk) {
                        const bool nz = HasNonZeroBytes(tmpPage.data(), static_cast<size_t>(pageLen));
                        projRec->StoreProjectedBaseline(p, tmpPage.data(), static_cast<size_t>(pageLen), nz);
                    } else {
                        projRec->EraseProjectedBaseline(p);
                    }
                }
            }
        }
    }
    // Collect sourceNative's whole-buffer record and ALL overlapping projected records
    // on sourceNative (sorted by pointer address for deadlock-free lock order) so every
    // overlapping projected view advances its own self-epoch and disarms RO blocks cleanly.
    const UINT64 chEnd = (changedBytes <= UINT64_MAX - changedStartVa)
        ? (changedStartVa + changedBytes)
        : UINT64_MAX;
    std::vector<std::shared_ptr<BufferSyncRecord>> targetRecs;
    if (auto wholeRec = sourceNative ? FindBufferRecord(sourceNative) : nullptr) {
        try {
            targetRecs.push_back(std::move(wholeRec));
        } catch (...) {
        }
    }
    if (!projectedRecs.empty()) {
        for (const auto& projRec : projectedRecs) {
            if (!projRec || !projRec->initialized.load(std::memory_order_acquire) ||
                projRec->effectiveSpan == 0ull || projRec->titleBaseAddr < 0x10000ull) {
                continue;
            }
            const UINT64 projEnd = (projRec->effectiveSpan <= UINT64_MAX - projRec->titleBaseAddr)
                ? (projRec->titleBaseAddr + projRec->effectiveSpan)
                : UINT64_MAX;
            if (changedStartVa < projEnd && chEnd > projRec->titleBaseAddr) {
                try {
                    targetRecs.push_back(projRec);
                } catch (...) {
                }
            }
        }
    }
    if (targetRecs.size() > 1u) {
        std::sort(targetRecs.begin(), targetRecs.end(),
            [](const auto& a, const auto& b) noexcept {
                return a.get() < b.get();
            });
        targetRecs.erase(
            std::unique(targetRecs.begin(), targetRecs.end(),
                [](const auto& a, const auto& b) noexcept {
                    return a.get() == b.get();
                }),
            targetRecs.end());
    }
    if (targetRecs.empty()) {
        MarkDirectStorageDirtyRange(changedStartVa, changedBytes);
        return;
    }

    auto& radix = pc_compat::UmaPageEpochRadix::SharedInstance();
    const bool profEnabled = PhaseProfileEnabled();
    const UINT64 lockStart = profEnabled ? UmaQpcNow() : 0ull;
    std::vector<std::unique_lock<std::shared_mutex>> targetLocks;
    try {
        targetLocks.reserve(targetRecs.size());
        for (const auto& rec : targetRecs) {
            targetLocks.emplace_back(rec->syncMutex);
        }
    } catch (...) {
        targetLocks.clear();
        MarkDirectStorageDirtyRange(changedStartVa, changedBytes);
        return;
    }
    if (profEnabled) {
        g_stats.profRbNotifyLockTicks.fetch_add(UmaQpcNow() - lockStart, std::memory_order_relaxed);
    }

    struct SelfTrackState {
        bool trackSelf = false;
        bool wholeWasClean = false;
        bool nativeWwWasClean = false;
        size_t firstBlk = 0u;
        size_t lastBlk = 0u;
        std::vector<uint8_t> blockWasClean;
    };
    std::vector<SelfTrackState> selfStates;
    try {
        selfStates.resize(targetRecs.size());
    } catch (...) {
        targetLocks.clear();
        MarkDirectStorageDirtyRange(changedStartVa, changedBytes);
        return;
    }

    for (size_t idx = 0u; idx < targetRecs.size(); ++idx) {
        const auto& rec = targetRecs[idx];
        auto& st = selfStates[idx];
        st.trackSelf =
            rec->initialized.load(std::memory_order_acquire) &&
            rec->landed &&
            rec->domain != SyncDomain::InPlaceOrReadback &&
            rec->effectiveSpan > 0ull;
        if (!st.trackSelf) {
            continue;
        }
        auto queryMaxSpan = [&](UINT64 off, UINT64 len) noexcept -> UINT64 {
            UINT64 maxEp = 0ull;
            if (rec->titleBaseAddr >= 0x10000ull && off <= UINT64_MAX - rec->titleBaseAddr) {
                maxEp = radix.RangeMaxEpoch(rec->titleBaseAddr + off, len);
            }
            if (rec->cpuBaseAddr >= 0x10000ull &&
                rec->cpuBaseAddr != rec->titleBaseAddr &&
                off <= UINT64_MAX - rec->cpuBaseAddr) {
                const UINT64 cpuEp = radix.RangeMaxEpoch(rec->cpuBaseAddr + off, len);
                if (cpuEp > maxEp) {
                    maxEp = cpuEp;
                }
            }
            return maxEp;
        };
        if (rec->blockSyncedEpoch.empty()) {
            if (rec->syncedEpoch > 0ull) {
                st.wholeWasClean = (queryMaxSpan(0ull, rec->effectiveSpan) <= rec->syncedEpoch);
            }
        } else if (rec->titleBaseAddr >= 0x10000ull) {
            const UINT64 recEnd = (rec->effectiveSpan <= UINT64_MAX - rec->titleBaseAddr)
                ? (rec->titleBaseAddr + rec->effectiveSpan)
                : UINT64_MAX;
            const UINT64 ovBegin = (std::max)(changedStartVa, rec->titleBaseAddr);
            const UINT64 ovEnd = (std::min)(chEnd, recEnd);
            if (ovEnd > ovBegin) {
                const UINT64 relStart = ovBegin - rec->titleBaseAddr;
                const UINT64 relEnd = ovEnd - rec->titleBaseAddr;
                st.firstBlk = static_cast<size_t>(relStart >> kLargePageShift);
                st.lastBlk = (std::min)(
                    static_cast<size_t>((relEnd - 1ull) >> kLargePageShift),
                    rec->blockSyncedEpoch.size() - 1u);
                try {
                    st.blockWasClean.assign(st.lastBlk - st.firstBlk + 1u, 0u);
                    for (size_t b = st.firstBlk; b <= st.lastBlk; ++b) {
                        const UINT64 blkEp = rec->EffectiveBlockEpoch(b);
                        if (blkEp == 0ull) {
                            continue;
                        }
                        const UINT64 blkOff = static_cast<UINT64>(b) << kLargePageShift;
                        const UINT64 blkLen = (std::min)(kTitlePageBytes, rec->effectiveSpan - blkOff);
                        if (queryMaxSpan(blkOff, blkLen) <= blkEp) {
                            st.blockWasClean[b - st.firstBlk] = 1u;
                        }
                    }
                } catch (...) {
                    st.blockWasClean.clear();
                }
            }
        }
    }

    // Notify all overlapping sibling placed copies / windows via radix + RO disarm.
    // Fast-path direct-mapped non-streaming single-record buffers without per-page XMem alias lookups.
    UINT64 postEpoch = 0ull;
    const bool directSelfRange =
        targetRecs.size() == 1u &&
        selfStates[0].trackSelf &&
        targetRecs[0]->domain != SyncDomain::StreamingPool &&
        targetRecs[0]->cpuBaseAddr == targetRecs[0]->titleBaseAddr &&
        changedStartVa >= targetRecs[0]->titleBaseAddr &&
        (changedStartVa - targetRecs[0]->titleBaseAddr) < targetRecs[0]->effectiveSpan &&
        changedBytes <= targetRecs[0]->effectiveSpan - (changedStartVa - targetRecs[0]->titleBaseAddr);
    if (directSelfRange) {
        const UINT64 firstPage = changedStartVa & ~(kTitlePageBytes - 1ull);
        const UINT64 lastPage = (chEnd - 1ull) & ~(kTitlePageBytes - 1ull);
        const UINT64 spanBytes = (lastPage - firstPage) + kTitlePageBytes;
        {
            pc_compat::UmaPageEpochRadix::ScopedStamp stamp(radix);
            postEpoch = stamp.Epoch();
            radix.StampRangeExistingLeavesOnly(changedStartVa, changedBytes, postEpoch);
        }
        pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().DisarmRangeForReadback(
            firstPage, spanBytes);
        g_stats.directStorageDirtyMarks.fetch_add(1ull, std::memory_order_relaxed);
    } else {
        MarkDirectStorageDirtyRange(changedStartVa, changedBytes);
        postEpoch = radix.CurrentEpoch();
    }

    // For WriteWatch-backed buffers, drain the kernel MEM_WRITE_WATCH dirty bits
    // caused by our own readback Publish() memcpy into UmaPageEpochRadix now so
    // sibling buffers stay notified while sourceNative records advance past their own write
    // instead of re-uploading stale N-1 readback bytes on the next submission.
    for (size_t idx = 0u; idx < targetRecs.size(); ++idx) {
        const auto& rec = targetRecs[idx];
        auto& st = selfStates[idx];
        if (!st.trackSelf) {
            continue;
        }
        if (rec->domain == SyncDomain::XmemWriteWatch &&
            rec->cpuBaseAddr >= 0x10000ull && rec->titleBaseAddr >= 0x10000ull) {
            const UINT64 recEnd = (rec->effectiveSpan <= UINT64_MAX - rec->titleBaseAddr)
                ? (rec->titleBaseAddr + rec->effectiveSpan)
                : UINT64_MAX;
            const UINT64 ovBegin = (std::max)(changedStartVa, rec->titleBaseAddr);
            const UINT64 ovEnd = (std::min)(chEnd, recEnd);
            if (ovEnd > ovBegin) {
                const UINT64 relBegin = ovBegin - rec->titleBaseAddr;
                const UINT64 relEnd = ovEnd - rec->titleBaseAddr;
                if (relBegin <= UINT64_MAX - rec->cpuBaseAddr &&
                    relEnd <= UINT64_MAX - rec->cpuBaseAddr) {
                    const UINT64 wwStart = rec->cpuBaseAddr + relBegin;
                    const UINT64 wwEnd = rec->cpuBaseAddr + relEnd;
                    const UINT64 vadKey = (rec->xmemVadBase != 0ull && wwStart >= rec->xmemVadBase)
                        ? rec->xmemVadBase
                        : 0ull;
                    const pc_compat::ScarlettWriteWatchJournal::XmemPageRange singleSpan{
                        static_cast<uintptr_t>(wwStart),
                        static_cast<uintptr_t>(wwEnd),
                        static_cast<uintptr_t>(vadKey)};
                    const uint64_t wwPostEpoch = GetWriteWatchJournal().DrainXmemRangesToRadix(
                        std::span<const pc_compat::ScarlettWriteWatchJournal::XmemPageRange>(&singleSpan, 1u));
                    if (wwPostEpoch > postEpoch) {
                        postEpoch = wwPostEpoch;
                    }
                }
            }
        } else if (rec->domain == SyncDomain::NativeWriteWatch &&
                   rec->nativeWwJournal != nullptr && rec->cpuBaseAddr >= 0x10000ull &&
                   rec->effectiveSpan > 0ull && rec->effectiveSpan <= SIZE_MAX) {
            std::vector<pc_compat::ScarlettWriteWatchJournal::DirtyRange> postDirty;
            uint64_t postObs = 0ull;
            const auto qst = rec->nativeWwJournal->QueryDirtySubPagesDetailed(
                reinterpret_cast<const void*>(static_cast<uintptr_t>(rec->cpuBaseAddr)),
                static_cast<size_t>(rec->effectiveSpan),
                rec->nativeWwEpoch,
                postDirty,
                postObs);
            if (qst == pc_compat::ScarlettWriteWatchJournal::QueryStatus::Ok &&
                rec->nativeWwPreReadbackCleanEpoch != 0ull &&
                rec->nativeWwEpoch <= rec->nativeWwPreReadbackCleanEpoch) {
                st.nativeWwWasClean = true;
                if (postObs > rec->nativeWwEpoch) {
                    rec->nativeWwEpoch = postObs;
                }
            }
            rec->nativeWwPreReadbackCleanEpoch = 0ull;
        }
    }

    // Advance sourceNative's own synced epoch ONLY for ranges that were already clean
    // right before our own readback stamp so sourceNative never re-uploads its own
    // GPU output back over newer GPU writes or falsely clears GpuWritten ownership.
    // Also clear roBlocks[b].armed on disarmed blocks so the next submit does not
    // misclassify our own MarkDirectStorageDirtyRange disarm as a CPU VEH fault.
    if (postEpoch > 0ull) {
        for (size_t idx = 0u; idx < targetRecs.size(); ++idx) {
            const auto& rec = targetRecs[idx];
            const auto& st = selfStates[idx];
            if (!st.trackSelf) {
                continue;
            }
            rec->ClearRoSummariesLocked();
            if (st.wholeWasClean && rec->syncedEpoch < postEpoch) {
                rec->syncedEpoch = postEpoch;
            }
            const auto isPageCleanBeforeReadback = [&](size_t p) noexcept -> bool {
                if (rec->domain == SyncDomain::NativeWriteWatch) {
                    return st.nativeWwWasClean;
                }
                if (rec->domain == SyncDomain::XmemWriteWatch) {
                    if (rec->blockSyncedEpoch.empty()) {
                        return st.wholeWasClean;
                    }
                    const size_t blk = p >> 4u;
                    return blk >= st.firstBlk && blk <= st.lastBlk &&
                           (blk - st.firstBlk) < st.blockWasClean.size() &&
                           st.blockWasClean[blk - st.firstBlk] != 0u;
                }
                return true;
            };
            // Re-hash touched 4 KiB sub-pages of non-projected sourceNative buffers ONLY when
            // that page was clean before readback (never swallowing a genuine prior CPU write
            // detected by PreDrainXmemWriteWatchForReadback).
            if (!rec->binding.isProjectedBuffer && !rec->subPageHashes.empty() && rec->titleBaseAddr >= 0x10000ull) {
                const UINT64 recEnd = (rec->effectiveSpan <= UINT64_MAX - rec->titleBaseAddr)
                    ? (rec->titleBaseAddr + rec->effectiveSpan)
                    : UINT64_MAX;
                const UINT64 ovBegin = (std::max)(changedStartVa, rec->titleBaseAddr);
                const UINT64 ovEnd = (std::min)(chEnd, recEnd);
                if (ovEnd > ovBegin) {
                    const size_t firstP = static_cast<size_t>((ovBegin - rec->titleBaseAddr) >> kSmallPageShift);
                    const size_t lastP = (std::min)(
                        static_cast<size_t>((ovEnd - 1ull - rec->titleBaseAddr) >> kSmallPageShift),
                        rec->subPageHashes.size() - 1u);
                    const bool useFastWb = !rec->cpuPagesWriteCombined;
                    std::array<std::byte, kSubPageBytes> tmpPage{};
                    for (size_t p = firstP; p <= lastP; ++p) {
                        if (!isPageCleanBeforeReadback(p)) {
                            continue;
                        }
                        const UINT64 pageOff = static_cast<UINT64>(p) << kSmallPageShift;
                        if (pageOff >= rec->effectiveSpan) {
                            break;
                        }
                        const UINT64 pageLen = (std::min)(kSubPageBytes, rec->effectiveSpan - pageOff);
                        UINT64 newHash = 0ull;
                        bool newNz = false;
                        bool hashed = false;
                        if (rec->cpuBaseAddr >= 0x10000ull &&
                            pageOff <= UINT64_MAX - rec->cpuBaseAddr) {
                            hashed = HashAndProbeCpuUmaRangeGuarded(
                                rec->cpuBaseAddr + pageOff, static_cast<size_t>(pageLen),
                                newHash, newNz, useFastWb);
                        }
                        if (!hashed &&
                            ReadTitleUmaRange(
                                rec->titleBaseAddr + pageOff, tmpPage.data(), static_cast<size_t>(pageLen))) {
                            newHash = HashAndProbePageForDomain(
                                tmpPage.data(), static_cast<size_t>(pageLen), newNz, useFastWb);
                            hashed = true;
                        }
                        if (hashed) {
                            rec->SetSubPageHash(p, newHash);
                        }
                    }
                }
            }
            // Keep unaligned OS-page boundary hashes in sync after a GPU readback lands
            // into sourceNative so subsequent sibling writes on the shared OS 4 KiB page
            // still see an unchanged hash and never clobber GPU bytes.
            if (!rec->binding.isProjectedBuffer &&
                (rec->hasBoundaryPageHash[0] || rec->hasBoundaryPageHash[1] || rec->hasBoundaryPageHash[2]) &&
                rec->titleBaseAddr >= 0x10000ull && rec->effectiveSpan > 0ull) {
                const UINT64 recEnd = (rec->effectiveSpan <= UINT64_MAX - rec->titleBaseAddr)
                    ? (rec->titleBaseAddr + rec->effectiveSpan)
                    : UINT64_MAX;
                const UINT64 ovBegin = (std::max)(changedStartVa, rec->titleBaseAddr);
                const UINT64 ovEnd = (std::min)(chEnd, recEnd);
                if (ovEnd > ovBegin) {
                    const size_t totalPages4k =
                        static_cast<size_t>((rec->effectiveSpan + kSubPageBytes - 1ull) >> kSmallPageShift);
                    const size_t lastPageIdx = (totalPages4k > 0u) ? (totalPages4k - 1u) : 0u;
                    const size_t firstP = static_cast<size_t>((ovBegin - rec->titleBaseAddr) >> kSmallPageShift);
                    const size_t lastP = static_cast<size_t>((ovEnd - 1ull - rec->titleBaseAddr) >> kSmallPageShift);
                    std::array<std::byte, kSubPageBytes> tmpPage{};
                    const auto refreshBoundarySlot = [&](size_t slot, size_t pageIdx) noexcept {
                        if (!rec->hasBoundaryPageHash[slot] || pageIdx < firstP || pageIdx > lastP ||
                            !isPageCleanBeforeReadback(pageIdx)) {
                            return;
                        }
                        const UINT64 pageOff = static_cast<UINT64>(pageIdx) << kSmallPageShift;
                        if (pageOff >= rec->effectiveSpan) {
                            return;
                        }
                        const UINT64 pageLen = (std::min)(kSubPageBytes, rec->effectiveSpan - pageOff);
                        bool readOk = false;
                        if (rec->cpuBaseAddr >= 0x10000ull && pageOff <= UINT64_MAX - rec->cpuBaseAddr) {
                            readOk = CopyCpuUmaRangeGuarded(
                                rec->cpuBaseAddr + pageOff, tmpPage.data(), static_cast<size_t>(pageLen));
                        }
                        if (!readOk && pageOff <= UINT64_MAX - rec->titleBaseAddr) {
                            readOk = ReadTitleUmaRange(
                                rec->titleBaseAddr + pageOff, tmpPage.data(), static_cast<size_t>(pageLen));
                        }
                        if (readOk) {
                            bool nz = false;
                            rec->boundaryPageHash[slot] =
                                HashAndProbePage(tmpPage.data(), static_cast<size_t>(pageLen), nz);
                        }
                    };
                    refreshBoundarySlot(0u, 0u);
                    if (lastPageIdx > 0u) {
                        refreshBoundarySlot(1u, lastPageIdx);
                    }
                    if (lastPageIdx >= 2u) {
                        refreshBoundarySlot(2u, lastPageIdx - 1u);
                    }
                }
            }
            if (!rec->binding.isProjectedBuffer && !rec->partialGpuSubHashes.empty() &&
                rec->titleBaseAddr >= 0x10000ull && sourceNative != nullptr) {
                const UINT64 recEnd = (rec->effectiveSpan <= UINT64_MAX - rec->titleBaseAddr)
                    ? (rec->titleBaseAddr + rec->effectiveSpan)
                    : UINT64_MAX;
                const UINT64 ovBegin = (std::max)(changedStartVa, rec->titleBaseAddr);
                const UINT64 ovEnd = (std::min)(chEnd, recEnd);
                if (ovEnd > ovBegin) {
                    std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange> gpuRanges;
                    bool gpuWhole = false;
                    const HRESULT snapHr = pc_compat::GpuWrittenResourceTracker::Instance().GetRangeSnapshot(
                        sourceNative, gpuRanges, gpuWhole);
                    const size_t firstP = static_cast<size_t>((ovBegin - rec->titleBaseAddr) >> kSmallPageShift);
                    const size_t lastP = static_cast<size_t>((ovEnd - 1ull - rec->titleBaseAddr) >> kSmallPageShift);
                    std::array<std::byte, kSubPageBytes> tmpPage{};
                    for (size_t p = firstP; p <= lastP; ++p) {
                        const auto pit = rec->partialGpuSubHashes.find(p);
                        if (pit == rec->partialGpuSubHashes.end()) {
                            continue;
                        }
                        if (snapHr != S_OK || gpuWhole || gpuRanges.empty()) {
                            rec->partialGpuSubHashes.erase(pit);
                            continue;
                        }
                        const UINT64 pageOff = static_cast<UINT64>(p) << kSmallPageShift;
                        if (pageOff >= rec->effectiveSpan) {
                            break;
                        }
                        const UINT64 pageLen = (std::min)(kSubPageBytes, rec->effectiveSpan - pageOff);
                        bool readOk = false;
                        if (rec->cpuBaseAddr >= 0x10000ull && pageOff <= UINT64_MAX - rec->cpuBaseAddr) {
                            readOk = CopyCpuUmaRangeGuarded(
                                rec->cpuBaseAddr + pageOff, tmpPage.data(), static_cast<size_t>(pageLen));
                        }
                        if (!readOk) {
                            readOk = ReadTitleUmaRange(
                                rec->titleBaseAddr + pageOff, tmpPage.data(), static_cast<size_t>(pageLen));
                        }
                        UINT64 rk = 0ull;
                        UINT64 sh = 0ull;
                        if (readOk && ComputePartialGpuSubrangeHash(
                                tmpPage.data(), pageOff, pageLen, gpuRanges, rk, sh)) {
                            pit->second = BufferSyncRecord::PartialGpuSubHashEntry{rk, sh};
                        } else {
                            rec->partialGpuSubHashes.erase(pit);
                        }
                    }
                }
            }
            if (!rec->roBlocks.empty() && rec->roBasePage >= 0x10000ull) {
                const UINT64 chFirstPage = changedStartVa & ~(kTitlePageBytes - 1ull);
                const UINT64 chLastPage = (chEnd - 1ull) & ~(kTitlePageBytes - 1ull);
                if (chLastPage >= rec->roBasePage) {
                    const size_t roFirst = (chFirstPage > rec->roBasePage)
                        ? static_cast<size_t>((chFirstPage - rec->roBasePage) >> kLargePageShift)
                        : 0u;
                    const size_t roLast = (std::min)(
                        static_cast<size_t>((chLastPage - rec->roBasePage) >> kLargePageShift),
                        rec->roBlocks.size() - 1u);
                    for (size_t b = roFirst; b <= roLast; ++b) {
                        if (rec->roBlocks[b].armed == 1u) {
                            rec->roBlocks[b].armed = 0u;
                            if (rec->roBlocks[b].faultBackoff < 2u) {
                                ++rec->roBlocks[b].faultBackoff;
                            }
                        }
                        rec->roBlocks[b].cleanHashStreak = 0u;
                    }
                }
            }
            if (!st.blockWasClean.empty()) {
                bool anyAdvanced = false;
                for (size_t b = st.firstBlk; b <= st.lastBlk; ++b) {
                    if (st.blockWasClean[b - st.firstBlk] != 0u &&
                        b < rec->blockSyncedEpoch.size() &&
                        rec->EffectiveBlockEpoch(b) < postEpoch) {
                        rec->blockSyncedEpoch[b] = postEpoch;
                        anyAdvanced = true;
                    }
                }
                if (anyAdvanced) {
                    rec->RecomputeBlockMinChunks(
                        st.firstBlk >> BufferSyncRecord::kBlockChunkShift,
                        st.lastBlk >> BufferSyncRecord::kBlockChunkShift);
                }
            }
        }
    }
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
    g_streamingPoolRemapEpoch.fetch_add(1ull, std::memory_order_acq_rel);
    auto& radix = pc_compat::UmaPageEpochRadix::SharedInstance();
    pc_compat::UmaPageEpochRadix::ScopedStamp stamp(radix);
    const uint64_t epoch = stamp.Epoch();
    if (!ranges) {
        radix.StampGlobal(epoch);
        return;
    }
    UINT64 totalPages = 0ull;
    for (size_t i = 0u; i < count; ++i) {
        const UINT64 startVa = ranges[i].first;
        const UINT64 endVa = ranges[i].second;
        if (startVa >= endVa || endVa <= 0x10000ull) {
            continue;
        }
        const UINT64 clampedStart = (startVa < 0x10000ull) ? 0x10000ull : startVa;
        // Always stamp exact overlapping L2 leaves without bumping globalEpoch_
        // for range-bounded pool/tile updates > 256 MiB (g_streamingPoolRemapEpoch
        // already invalidates streaming pools, and chunked leaf stamping avoids
        // process-wide WriteWatch buffer dirty storms).
        StampRadixRangeChunkedExistingLeaves(radix, clampedStart, endVa, epoch);
        const UINT64 firstPage = clampedStart & ~(kTitlePageBytes - 1ull);
        const UINT64 lastPage = (endVa - 1ull) & ~(kTitlePageBytes - 1ull);
        const UINT64 spanPages = ((lastPage - firstPage) >> kLargePageShift) + 1ull;
        if (spanPages > kMaxRadixWalkPages || totalPages + spanPages > kMaxRadixWalkPages) {
            continue;
        }
        totalPages += spanPages;
        for (UINT64 page = firstPage; ; ) {
            const UINT64 canonicalKey = pc_compat::CanonicalizeStreamingPageAddress(page);
            if (canonicalKey != page && canonicalKey >= 0x10000ull) {
                radix.StampRangeExistingLeavesOnly(canonicalKey, kTitlePageBytes, epoch);
            }
            const UINT64 cpuAlias = pc_compat::TranslateScarlettUmaAlias(page);
            if (cpuAlias >= 0x10000ull) {
                const UINT64 aliasPage = cpuAlias & ~(kTitlePageBytes - 1ull);
                if (aliasPage != page && aliasPage != canonicalKey) {
                    radix.StampRangeExistingLeavesOnly(aliasPage, kTitlePageBytes, epoch);
                }
            }
            if (page >= lastPage || page > UINT64_MAX - kTitlePageBytes) {
                break;
            }
            page += kTitlePageBytes;
        }
    }
}

void NoteReadbackCompletionProfileTicks(
    UINT64 publishTicks,
    UINT64 notifyTicks,
    UINT64 writes32Ticks) noexcept
{
    if (publishTicks != 0ull) {
        g_stats.profRbPublishTicks.fetch_add(publishTicks, std::memory_order_relaxed);
    }
    if (notifyTicks != 0ull) {
        g_stats.profRbNotifyTicks.fetch_add(notifyTicks, std::memory_order_relaxed);
    }
    if (writes32Ticks != 0ull) {
        g_stats.profRbWrites32Ticks.fetch_add(writes32Ticks, std::memory_order_relaxed);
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
    s.listCacheHits = g_stats.listCacheHits.load(std::memory_order_relaxed);
    s.listCacheMisses = g_stats.listCacheMisses.load(std::memory_order_relaxed);
    s.listCacheInserts = g_stats.listCacheInserts.load(std::memory_order_relaxed);
    s.listSlotEvictions = g_stats.listSlotEvictions.load(std::memory_order_relaxed);
    s.tokenInspectHits = g_stats.tokenInspectHits.load(std::memory_order_relaxed);
    s.tokenInspectMisses = g_stats.tokenInspectMisses.load(std::memory_order_relaxed);
    s.tokenInspectFillsKind1 = g_stats.tokenInspectFillsKind1.load(std::memory_order_relaxed);
    s.tokenInspectFillsKind2 = g_stats.tokenInspectFillsKind2.load(std::memory_order_relaxed);
    s.tokenInspectLifetimeInvalidations = g_stats.tokenInspectLifetimeInvalidations.load(std::memory_order_relaxed);
    s.tlsThreadCount = g_stats.tlsThreadCount.load(std::memory_order_relaxed);
    s.tlsThreadPeakCount = g_stats.tlsThreadPeakCount.load(std::memory_order_relaxed);
    s.gpuWrittenSkips = g_stats.gpuWrittenSkips.load(std::memory_order_relaxed);
    s.zeroPageSkips = g_stats.zeroPageSkips.load(std::memory_order_relaxed);
    s.gpuOnlySkips = g_stats.gpuOnlySkips.load(std::memory_order_relaxed);
    s.roGuardCleanSkips = g_stats.roGuardCleanSkips.load(std::memory_order_relaxed);
    s.roGuardFaults = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance().FaultCount();
    s.directStorageDirtyMarks = g_stats.directStorageDirtyMarks.load(std::memory_order_relaxed);
    s.tableScans = g_stats.tableScans.load(std::memory_order_relaxed);
    s.tableBufferSrvsSeen = g_stats.tableBufferSrvsSeen.load(std::memory_order_relaxed);
    s.tableSrvDedup = g_stats.tableSrvDedup.load(std::memory_order_relaxed);
    s.tableRefreshSpans = g_stats.tableRefreshSpans.load(std::memory_order_relaxed);
    s.bindlessHeapScans = g_stats.bindlessHeapScans.load(std::memory_order_relaxed);
    s.bindlessBufferSrvsSeen = g_stats.bindlessBufferSrvsSeen.load(std::memory_order_relaxed);
    s.errors = g_stats.errors.load(std::memory_order_relaxed);
    s.lazyLandDeferred = g_stats.lazyLandDeferred.load(std::memory_order_relaxed);
    s.lazyLandedBuffers = g_stats.lazyLandedBuffers.load(std::memory_order_relaxed);
    s.sharedLockHits = g_stats.sharedLockHits.load(std::memory_order_relaxed);
    s.hashHotSubPages = g_stats.hashHotSubPages.load(std::memory_order_relaxed);
    s.hashFullNonStreamPages = g_stats.hashFullNonStreamPages.load(std::memory_order_relaxed);
    s.hashFullStreamPages = g_stats.hashFullStreamPages.load(std::memory_order_relaxed);
    s.profTblScanTicks = g_stats.profTblScanTicks.load(std::memory_order_relaxed);
    s.profRangeWwTicks = g_stats.profRangeWwTicks.load(std::memory_order_relaxed);
    s.profRangeLoopTicks = g_stats.profRangeLoopTicks.load(std::memory_order_relaxed);
    s.profRangeHashTicks = g_stats.profRangeHashTicks.load(std::memory_order_relaxed);
    s.profRangeUploadTicks = g_stats.profRangeUploadTicks.load(std::memory_order_relaxed);
    s.profWwCalls = g_stats.profWwCalls.load(std::memory_order_relaxed);
    s.wwDrainCalls = g_stats.wwDrainCalls.load(std::memory_order_relaxed);
    s.profRoArmCalls = g_stats.profRoArmCalls.load(std::memory_order_relaxed);
    s.summaryDedupHits = g_stats.summaryDedupHits.load(std::memory_order_relaxed);
    s.summaryFirstBinds = g_stats.summaryFirstBinds.load(std::memory_order_relaxed);
    s.summaryZeroReadSkips = g_stats.summaryZeroReadSkips.load(std::memory_order_relaxed);
    s.summaryFallbacks = g_stats.summaryFallbacks.load(std::memory_order_relaxed);
    s.summaryFbUnresolvedBufSrv = g_stats.summaryFbUnresolvedBufSrv.load(std::memory_order_relaxed);
    s.summaryFbForcedRescan = g_stats.summaryFbForcedRescan.load(std::memory_order_relaxed);
    s.summaryFbRangeShort = g_stats.summaryFbRangeShort.load(std::memory_order_relaxed);
    s.summaryFbRegEpoch = g_stats.summaryFbRegEpoch.load(std::memory_order_relaxed);
    s.summaryFbMirrorEpoch = g_stats.summaryFbMirrorEpoch.load(std::memory_order_relaxed);
    s.summaryFbTlsCache = g_stats.summaryFbTlsCache.load(std::memory_order_relaxed);
    s.summaryFbInvalidContext = g_stats.summaryFbInvalidContext.load(std::memory_order_relaxed);
    s.summaryFbBindingStale = g_stats.summaryFbBindingStale.load(std::memory_order_relaxed);
    s.summaryFbBackingExpired = g_stats.summaryFbBackingExpired.load(std::memory_order_relaxed);
    s.summaryFbForgetOrReset = g_stats.summaryFbForgetOrReset.load(std::memory_order_relaxed);
    s.summarySpanRefreshFailed = g_stats.summarySpanRefreshFailed.load(std::memory_order_relaxed);
    s.summaryPlanHits = g_stats.summaryPlanHits.load(std::memory_order_relaxed);
    s.summaryPlanEpochMisses = g_stats.summaryPlanEpochMisses.load(std::memory_order_relaxed);
    s.summaryPlanMisses = g_stats.summaryPlanColdMisses.load(std::memory_order_relaxed) + s.summaryPlanEpochMisses;
    s.summaryPlanAdmissions = g_stats.summaryPlanAdmissions.load(std::memory_order_relaxed);
    s.summaryPlanCaptureUses = g_stats.summaryPlanCaptureUses.load(std::memory_order_relaxed);
    s.attrDedupInvalidExternalWrite = g_stats.attrDedupInvalidExternalWrite.load(std::memory_order_relaxed);
    s.attrListBindInvalidLocal = g_stats.attrListBindInvalidLocal.load(std::memory_order_relaxed);
    s.attrListBindInvalidUnrelated = g_stats.attrListBindInvalidUnrelated.load(std::memory_order_relaxed);
    s.attrBindlessPlanRegMismatch = g_stats.attrBindlessPlanRegMismatch.load(std::memory_order_relaxed);
    s.attrBindlessPlanRegRelated = g_stats.attrBindlessPlanRegRelated.load(std::memory_order_relaxed);
    s.attrBindlessPlanRegUnrelated = g_stats.attrBindlessPlanRegUnrelated.load(std::memory_order_relaxed);
    s.attrBindlessPlanRegUnknown = g_stats.attrBindlessPlanRegUnknown.load(std::memory_order_relaxed);
    s.attrSummaryRegRelated = g_stats.attrSummaryRegRelated.load(std::memory_order_relaxed);
    s.attrSummaryRegUnrelated = g_stats.attrSummaryRegUnrelated.load(std::memory_order_relaxed);
    s.attrSummaryRegUnknown = g_stats.attrSummaryRegUnknown.load(std::memory_order_relaxed);
    s.deferredRegistryRecordFailures = g_stats.deferredRegistryRecordFailures.load(std::memory_order_relaxed);
    s.deferredRegistryCollectMismatches = g_stats.deferredRegistryCollectMismatches.load(std::memory_order_relaxed);
    {
        // Include not-yet-flushed per-thread hot counters. Holding the
        // registry lock keeps every listed scratch alive for the sum; a
        // flushing thread may briefly move a batch between the exchange and
        // the global add, so totals can transiently lag by one batch but
        // never lose or double-count.
        std::lock_guard lock(g_tlsScratchRegistryMutex);
        for (const ThreadLocalScratch* scratch : g_tlsScratchRegistry) {
            const auto& pending = scratch->pendingHot;
            s.calls += pending.calls.load(std::memory_order_relaxed);
            s.memoSkips += pending.memoSkips.load(std::memory_order_relaxed);
            s.listCacheHits += pending.listCacheHits.load(std::memory_order_relaxed);
            s.listCacheMisses += pending.listCacheMisses.load(std::memory_order_relaxed);
            s.listCacheInserts += pending.listCacheInserts.load(std::memory_order_relaxed);
        }
    }
    return s;
}

bool FormatUmaBufferRefreshTelemetry(char* outBuf, size_t outBufBytes) noexcept
{
    if (!outBuf || outBufBytes == 0u) {
        return false;
    }
    const UmaBufferRefreshStats s = SnapshotUmaBufferRefreshStats();
    constexpr double kMiB = 1024.0 * 1024.0;
    // Current-thread TLS occupancy only (other threads are represented by
    // the registered thread count, not by sampling their caches here).
    UINT64 occPlan = 0ull, occTok = 0ull, occList = 0ull;
    UINT64 occDedup = 0ull, spanElems = 0ull, spanCap = 0ull;
    if (const ThreadLocalScratch* tls = PeekTlsScratch()) {
        for (const auto& e : tls->summaryPlanCache) {
            if (e.valid) {
                ++occPlan;
                spanElems += e.spans.size();
                spanCap += e.spans.capacity();
            }
        }
        for (const auto& e : tls->tokenInspectCache) {
            if (e.kind != 0u) ++occTok;
        }
        for (const auto& ls : tls->listBindingCache.lists) {
            if (ls.entryGen == 0u) continue;
            for (size_t i = 0u; i < ls.slotGen.size(); ++i) {
                if (ls.slotGen[i] == ls.entryGen) ++occList;
            }
            for (const auto& sd : ls.summaryDedup) {
                if (sd.gen == ls.entryGen) ++occDedup;
            }
        }
    }
    const int n = std::snprintf(
        outBuf, outBufBytes,
        "calls=%llu upSync=%llu(%.2fMB) defSync=%llu(%.2fMB) "
        "skip(ww=%llu wwDirty=%llu gpuOnly=%llu roClean=%llu roFault=%llu hash=%llu memo=%llu lCache=%llu gpuWr=%llu zero=%llu) "
        "opt(lazy=%llu/%llu radixKB=%.1f) "
        "dsMarks=%llu tbl(scans=%llu bufSrvs=%llu) bindless(scans=%llu bufSrvs=%llu) err=%llu "
        "tableOpt(dedup=%llu spans=%llu) sum(dedup=%llu first=%llu zero=%llu sFail=%llu "
        "fb=%llu[unres=%llu force=%llu short=%llu reg=%llu mir=%llu tls=%llu ctx=%llu bind=%llu exp=%llu fgt=%llu]) "
        "sumPlan(hit=%llu miss=%llu admit=%llu dedupWrite=%llu capture=%llu epochMiss=%llu) "
        "listCache(invalid=%llu/%llu miss=%llu ins=%llu evict=%llu) "
        "defReg(recFail=%llu mism=%llu) bindlessAttr(regMis=%llu rel=%llu unrel=%llu unk=%llu) "
        "summaryAttr(rel=%llu unrel=%llu unk=%llu) tokI(hit=%llu miss=%llu k1=%llu k2=%llu inv=%llu) "
        "tlsOcc(threads=%llu/%llu plan=%llu tok=%llu list=%llu dedup=%llu spans=%llu/%llu)",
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
        static_cast<unsigned long long>(s.listCacheHits),
        static_cast<unsigned long long>(s.gpuWrittenSkips),
        static_cast<unsigned long long>(s.zeroPageSkips),
        static_cast<unsigned long long>(s.lazyLandedBuffers),
        static_cast<unsigned long long>(s.lazyLandDeferred),
        static_cast<double>(pc_compat::UmaPageEpochRadix::SharedInstance().EstimatedMemoryBytes()) / 1024.0,
        static_cast<unsigned long long>(s.directStorageDirtyMarks),
        static_cast<unsigned long long>(s.tableScans),
        static_cast<unsigned long long>(s.tableBufferSrvsSeen),
        static_cast<unsigned long long>(s.bindlessHeapScans),
        static_cast<unsigned long long>(s.bindlessBufferSrvsSeen),
        static_cast<unsigned long long>(s.errors),
        static_cast<unsigned long long>(s.tableSrvDedup),
        static_cast<unsigned long long>(s.tableRefreshSpans),
        static_cast<unsigned long long>(s.summaryDedupHits),
        static_cast<unsigned long long>(s.summaryFirstBinds),
        static_cast<unsigned long long>(s.summaryZeroReadSkips),
        static_cast<unsigned long long>(s.summarySpanRefreshFailed),
        static_cast<unsigned long long>(s.summaryFallbacks),
        static_cast<unsigned long long>(s.summaryFbUnresolvedBufSrv),
        static_cast<unsigned long long>(s.summaryFbForcedRescan),
        static_cast<unsigned long long>(s.summaryFbRangeShort),
        static_cast<unsigned long long>(s.summaryFbRegEpoch),
        static_cast<unsigned long long>(s.summaryFbMirrorEpoch),
        static_cast<unsigned long long>(s.summaryFbTlsCache),
        static_cast<unsigned long long>(s.summaryFbInvalidContext),
        static_cast<unsigned long long>(s.summaryFbBindingStale),
        static_cast<unsigned long long>(s.summaryFbBackingExpired),
        static_cast<unsigned long long>(s.summaryFbForgetOrReset),
        static_cast<unsigned long long>(s.summaryPlanHits),
        static_cast<unsigned long long>(s.summaryPlanMisses),
        static_cast<unsigned long long>(s.summaryPlanAdmissions),
        static_cast<unsigned long long>(s.attrDedupInvalidExternalWrite),
        static_cast<unsigned long long>(s.summaryPlanCaptureUses),
        static_cast<unsigned long long>(s.summaryPlanEpochMisses),
        static_cast<unsigned long long>(s.attrListBindInvalidLocal),
        static_cast<unsigned long long>(s.attrListBindInvalidUnrelated),
        static_cast<unsigned long long>(s.listCacheMisses),
        static_cast<unsigned long long>(s.listCacheInserts),
        static_cast<unsigned long long>(s.listSlotEvictions),
        static_cast<unsigned long long>(s.deferredRegistryRecordFailures),
        static_cast<unsigned long long>(s.deferredRegistryCollectMismatches),
        static_cast<unsigned long long>(s.attrBindlessPlanRegMismatch),
        static_cast<unsigned long long>(s.attrBindlessPlanRegRelated),
        static_cast<unsigned long long>(s.attrBindlessPlanRegUnrelated),
        static_cast<unsigned long long>(s.attrBindlessPlanRegUnknown),
        static_cast<unsigned long long>(s.attrSummaryRegRelated),
        static_cast<unsigned long long>(s.attrSummaryRegUnrelated),
        static_cast<unsigned long long>(s.attrSummaryRegUnknown),
        static_cast<unsigned long long>(s.tokenInspectHits),
        static_cast<unsigned long long>(s.tokenInspectMisses),
        static_cast<unsigned long long>(s.tokenInspectFillsKind1),
        static_cast<unsigned long long>(s.tokenInspectFillsKind2),
        static_cast<unsigned long long>(s.tokenInspectLifetimeInvalidations),
        static_cast<unsigned long long>(s.tlsThreadCount),
        static_cast<unsigned long long>(s.tlsThreadPeakCount),
        static_cast<unsigned long long>(occPlan),
        static_cast<unsigned long long>(occTok),
        static_cast<unsigned long long>(occList),
        static_cast<unsigned long long>(occDedup),
        static_cast<unsigned long long>(spanElems),
        static_cast<unsigned long long>(spanCap));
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
    const UINT64 loopWwTicks = g_stats.profRangeLoopWwTicks.load(std::memory_order_relaxed);
    const UINT64 wwSyscalls = g_stats.profWwSyscalls.load(std::memory_order_relaxed);
    const UINT64 roArmTicks = g_stats.profRoArmTicks.load(std::memory_order_relaxed);
    const UINT64 roArmFails = g_stats.profRoArmFails.load(std::memory_order_relaxed);
    const UINT64 roRevalTicks = g_stats.profRoRevalTicks.load(std::memory_order_relaxed);
    const UINT64 rbPubTicks = g_stats.profRbPublishTicks.load(std::memory_order_relaxed);
    const UINT64 rbNotifyTicks = g_stats.profRbNotifyTicks.load(std::memory_order_relaxed);
    const UINT64 rbNotifyLockTicks = g_stats.profRbNotifyLockTicks.load(std::memory_order_relaxed);
    const UINT64 rbWrites32Ticks = g_stats.profRbWrites32Ticks.load(std::memory_order_relaxed);
    const UINT64 syncColTicks = g_stats.profSyncCollectTicks.load(std::memory_order_relaxed);
    const UINT64 syncL1Ticks = g_stats.profSyncLoop1Ticks.load(std::memory_order_relaxed);
    const UINT64 syncL2Ticks = g_stats.profSyncLoop2Ticks.load(std::memory_order_relaxed);
    const UINT64 hashWbPages = g_stats.profHashWbPages.load(std::memory_order_relaxed);
    const UINT64 hashWcPages = g_stats.profHashWcPages.load(std::memory_order_relaxed);
    const auto rbSub = pc_compat::SnapshotPlacedBufferReadbackProfTicks();
    const int n = std::snprintf(
        outBuf, outBufBytes,
        "tblScan=%.2fms ww=%.2fms loop=%.2fms(ww=%.2fms) hash=%.2fms up=%.2fms cnt(wwCall=%llu wwSys=%llu roArm=%llu sh=%llu) "
        "ro(arm=%.2fms fail=%llu reval=%.2fms) rb(pub=%.2fms[m=%.2f d=%.2f v=%.2f(da=%.2f id=%.2f vq=%.2f) w=%.2f] not=%.2fms nlk=%.2fms w32=%.2fms) "
        "sync(col=%.2fms l1=%.2fms l2=%.2fms) hPages(wb=%llu wc=%llu)",
        static_cast<double>(s.profTblScanTicks) * msPerTick,
        static_cast<double>(s.profRangeWwTicks) * msPerTick,
        static_cast<double>(s.profRangeLoopTicks) * msPerTick,
        static_cast<double>(loopWwTicks) * msPerTick,
        static_cast<double>(s.profRangeHashTicks) * msPerTick,
        static_cast<double>(s.profRangeUploadTicks) * msPerTick,
        static_cast<unsigned long long>(s.profWwCalls),
        static_cast<unsigned long long>(wwSyscalls),
        static_cast<unsigned long long>(s.profRoArmCalls),
        static_cast<unsigned long long>(s.sharedLockHits),
        static_cast<double>(roArmTicks) * msPerTick,
        static_cast<unsigned long long>(roArmFails),
        static_cast<double>(roRevalTicks) * msPerTick,
        static_cast<double>(rbPubTicks) * msPerTick,
        static_cast<double>(rbSub.mapTicks) * msPerTick,
        static_cast<double>(rbSub.diffTicks) * msPerTick,
        static_cast<double>(rbSub.verifyTicks) * msPerTick,
        static_cast<double>(rbSub.verifyDisarmTicks) * msPerTick,
        static_cast<double>(rbSub.verifyIdentityTicks) * msPerTick,
        static_cast<double>(rbSub.verifyVqTicks) * msPerTick,
        static_cast<double>(rbSub.writeTicks) * msPerTick,
        static_cast<double>(rbNotifyTicks) * msPerTick,
        static_cast<double>(rbNotifyLockTicks) * msPerTick,
        static_cast<double>(rbWrites32Ticks) * msPerTick,
        static_cast<double>(syncColTicks) * msPerTick,
        static_cast<double>(syncL1Ticks) * msPerTick,
        static_cast<double>(syncL2Ticks) * msPerTick,
        static_cast<unsigned long long>(hashWbPages),
        static_cast<unsigned long long>(hashWcPages));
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

    bool HasPendingOrPreparing() const noexcept
    {
        return pendingCount_.load(std::memory_order_acquire) != 0u ||
               activePrepares_.load(std::memory_order_acquire) != 0u;
    }

    std::unique_lock<std::mutex> LockSubmission()
    {
        return std::unique_lock(submissionMutex_);
    }

    bool Enqueue(
        ID3D12Device* device,
        const std::shared_ptr<uma_refresh_detail::BufferSyncRecord>& record,
        const uma_refresh_detail::UmaBufferBinding& binding,
        ID3D12Resource* dstBuffer,
        ID3D12Resource* srcStaging,
        UINT64 stagingOffset,
        std::span<const uma_refresh_detail::DirtySlice> slices) noexcept
    {
        if (!device || !dstBuffer || !srcStaging || slices.empty()) {
            return false;
        }
        if (record && !record->alive.load(std::memory_order_acquire)) {
            return false;
        }
        D3D12_RESOURCE_DESC dstDesc{};
        D3D12_RESOURCE_DESC srcDesc{};
        if (!IsValidCopyResource(device, dstBuffer, /*isDestination=*/true, dstDesc) ||
            !IsValidCopyResource(device, srcStaging, /*isDestination=*/false, srcDesc) ||
            binding.nativeBaseOffset >= dstDesc.Width ||
            stagingOffset > srcDesc.Width) {
            return false;
        }
        PendingCopies ready;
        try {
            ready.push_front(PendingUpload{device, record, binding, ComPtr<ID3D12Resource>(dstBuffer),
                ComPtr<ID3D12Resource>(srcStaging), stagingOffset,
                std::vector<uma_refresh_detail::DirtySlice>(slices.begin(), slices.end()), 0ull});
            std::lock_guard<std::mutex> lock(mutex_);
            if (record && !record->alive.load(std::memory_order_acquire)) {
                return false;
            }
            pending_.splice_after(pendingTail_, ready);
            ++pendingTail_;
            ++pendingSize_;
            PublishPendingCountLocked();
            return true;
        } catch (...) {
            return false;
        }
    }

    void ForgetBuffer(ID3D12Resource* dstBuffer) noexcept
    {
        if (!dstBuffer || !HasPendingOrPreparing()) {
            return;
        }
        PendingCopies dropped;
        {
            // Serialize unlinking with CopyBufferRegion, which borrows stable nodes.
            std::lock_guard<std::mutex> prepLock(prepareMutex_);
            if (pendingCount_.load(std::memory_order_acquire) == 0u) {
                return;
            }
            std::lock_guard<std::mutex> lock(mutex_);
            MovePendingLocked(dropped, [dstBuffer](const PendingUpload& pending) noexcept {
                return pending.dst.Get() == dstBuffer;
            });
            PublishPendingCountLocked();
        }
        dropped.clear();
    }

    HRESULT PrepareUpload(
        ID3D12Device* desktopDevice,
        D3D12_COMMAND_LIST_TYPE queueType,
        UmaBufferPrologueUpload& outUpload) noexcept
    {
        FinishUpload(outUpload, false);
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

        // Keep dropped copies until after releasing the prepare lock.
        PendingCopies dropped;
        std::vector<PendingUpload*> prepared;

        // Keep the nodes stable while CopyBufferRegion is recorded. Enqueue may
        // append newer uploads; ForgetBuffer waits on the prepare lock to unlink.
        activePrepares_.fetch_add(1u, std::memory_order_acq_rel);
        struct ActivePrepareGuard {
            std::atomic<uint32_t>* counter = nullptr;
            ~ActivePrepareGuard() noexcept {
                if (counter) {
                    counter->fetch_sub(1u, std::memory_order_acq_rel);
                }
            }
        } activeGuard{&activePrepares_};

        std::lock_guard<std::mutex> prepLock(prepareMutex_);

        try {
            std::lock_guard<std::mutex> lock(mutex_);
            if (pending_.empty()) {
                pendingCount_.store(0u, std::memory_order_release);
                return S_FALSE;
            }
            prepared.reserve(pendingSize_);
            for (auto& pending : pending_) {
                if (pending.device == desktopDevice && pending.ticket == 0ull) {
                    prepared.push_back(&pending);
                }
            }
        } catch (...) {
            return E_OUTOFMEMORY;
        }
        if (prepared.empty()) {
            return S_FALSE;
        }

        const bool traceCopies = sync_diag::ActiveRing() != nullptr;
        bool reusedRecorder = false;
        ComPtr<pc_compat::pool_core::ResourcePoolLeaseToken> recorderLease;
        HRESULT hr = recorderPool_.Acquire(
            desktopDevice, queueType, outUpload.allocator, outUpload.list, recorderLease,
            traceCopies ? &reusedRecorder : nullptr);
        if (FAILED(hr) || !outUpload.list || !outUpload.allocator) {
            outUpload = {};
            return FAILED(hr) ? hr : E_FAIL;
        }
        const UINT64 listIdentity = sync_diag::Ptr(outUpload.list.Get());
        if (traceCopies) {
            sync_diag::Note(sync_diag::UmaUploadRecorder, listIdentity,
                sync_diag::Ptr(outUpload.allocator.Get()), sync_diag::Ptr(recorderLease.Get()),
                sync_diag::Ptr(desktopDevice), queueType, prepared.size(), reusedRecorder ? 1u : 0u);
        }

        try {
            std::vector<ID3D12Resource*> uniqueDsts;
            uniqueDsts.reserve(prepared.size());
            std::vector<IUnknown*> keepRaw;
            keepRaw.reserve(prepared.size() * 2u + 2u);
            outUpload.keepAliveRefs.reserve(prepared.size() * 2u + 2u);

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
            UINT recordedCopies = 0u;
            bool hardIncomplete = false;
            ID3D12Resource* lastStagingResource = nullptr;
            D3D12_RESOURCE_DESC lastStagingDesc{};
            bool lastStagingValid = false;
            for (const auto* batch : prepared) {
                const auto& c = *batch;
                std::shared_lock<std::shared_mutex> recLock;
                if (c.record) {
                    recLock = std::shared_lock<std::shared_mutex>(c.record->syncMutex);
                    if (!c.record->alive.load(std::memory_order_acquire) ||
                        c.record->nativeBuffer != c.dst.Get()) {
                        continue;
                    }
                }
                if (!c.binding.IsCurrent(c.dst.Get())) continue;
                D3D12_RESOURCE_DESC dstDesc{};
                if (!IsValidCopyResource(desktopDevice, c.dst.Get(), /*isDestination=*/true, dstDesc)) {
                    // A buffer switched to InPlace after enqueue no longer
                    // needs the staged copy: its CPU writes are visible to
                    // the GPU without one. IsValidCopyResource rejects every
                    // InPlace destination, so reclassify that specific
                    // rejection as superseded (the same drop path as a stale
                    // binding); every other rejection stays a hard failure.
                    if (c.dst.Get() && NativeResourceIsInPlace(c.dst.Get())) continue;
                    hardIncomplete = true;
                    break;
                }
                // Adjacent uploads often share a staging slab. Pending nodes own the
                // source resources throughout recording, so their descriptors stay valid.
                if (c.src.Get() != lastStagingResource) {
                    lastStagingResource = c.src.Get();
                    lastStagingValid = IsValidCopyResource(
                        desktopDevice, lastStagingResource, /*isDestination=*/false, lastStagingDesc);
                }
                if (!lastStagingValid ||
                    c.binding.nativeBaseOffset >= dstDesc.Width ||
                    c.stagingOffset > lastStagingDesc.Width) {
                    hardIncomplete = true;
                    break;
                }
                if (traceCopies) {
                    const UINT64 domain = c.record ? static_cast<UINT64>(c.record->domain) : 0ull;
                    sync_diag::Note(sync_diag::UmaUploadBacking, listIdentity,
                        sync_diag::Ptr(c.dst.Get()), sync_diag::Ptr(c.src.Get()), c.binding.token,
                        c.record ? c.record->titleBaseAddr : 0ull, dstDesc.Width,
                        static_cast<UINT64>(dstDesc.Flags) | (domain << 32u));
                }
                const UINT before = recordedCopies;
                const bool trackOwnership = IsWritableBufferUseTracked(c.dst.Get());
                bool nodeIncomplete = false;
                for (const auto& slice : c.slices) {
                    if (slice.bytes == 0ull) {
                        continue;
                    }
                    if (slice.payloadOffset > UINT64_MAX - c.stagingOffset ||
                        slice.dstOffset > dstDesc.Width - c.binding.nativeBaseOffset) {
                        nodeIncomplete = true;
                        break;
                    }
                    const UINT64 srcOffset = c.stagingOffset + static_cast<UINT64>(slice.payloadOffset);
                    const UINT64 dstOffset = c.binding.nativeBaseOffset + slice.dstOffset;
                    if (slice.bytes > dstDesc.Width - dstOffset ||
                        srcOffset > lastStagingDesc.Width || slice.bytes > lastStagingDesc.Width - srcOffset) {
                        nodeIncomplete = true;
                        break;
                    }
                    // Record the exact call before entering the native driver.
                    if (traceCopies) {
                        sync_diag::Note(sync_diag::UmaUploadCopyBegin, listIdentity,
                            sync_diag::Ptr(c.dst.Get()), sync_diag::Ptr(c.src.Get()),
                            dstOffset, srcOffset, slice.bytes, recordedCopies);
                    }
                    outUpload.list->CopyBufferRegion(
                        c.dst.Get(), dstOffset, c.src.Get(), srcOffset, slice.bytes);
                    if (trackOwnership) {
                        outUpload.writableBufferOwnership.push_back(
                            {c.dst.Get(), {dstOffset, dstOffset + slice.bytes}, WritableBufferOwner::CpuUpload});
                    }
                    ++recordedCopies;
                }
                if (nodeIncomplete) {
                    hardIncomplete = true;
                    break;
                }
                if (recordedCopies == before) continue;
                if (std::find(uniqueDsts.begin(), uniqueDsts.end(), c.dst.Get()) == uniqueDsts.end()) {
                    uniqueDsts.push_back(c.dst.Get());
                }
                retainUnique(c.dst.Get());
                retainUnique(c.src.Get());
            }
            // A still-valid incomplete node keeps every FIFO ticket at zero for
            // retry; fail closed instead of dropping its committed snapshot.
            if (hardIncomplete) {
                outUpload = {};
                return E_FAIL;
            }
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
            if (traceCopies) {
                sync_diag::Note(sync_diag::UmaUploadClose, listIdentity,
                    static_cast<UINT32>(hr), recordedCopies);
            }
            if (FAILED(hr)) {
                outUpload = {};
                return hr;
            }
            if (recorderLease) {
                recorderLease->MarkClosed(true);
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (++nextTicket_ == 0ull) ++nextTicket_;
                for (auto* batch : prepared) batch->ticket = nextTicket_;
                if (recordedCopies != 0u) {
                    outUpload.pendingTicket = nextTicket_;
                } else {
                    // Every selected node was superseded (lifetime, binding,
                    // InPlace transition) or recorded no copy.
                    MovePendingLocked(dropped, [this](const PendingUpload& pending) noexcept {
                        return pending.ticket == nextTicket_;
                    });
                    PublishPendingCountLocked();
                }
            }
            if (recordedCopies == 0u) {
                outUpload = {};
                return S_FALSE;
            }
            outUpload.keepAlive = std::move(keepRaw);
            outUpload.destinations = std::move(uniqueDsts);
            outUpload.copyCount = recordedCopies;
            return S_OK;
        } catch (...) {
            outUpload = {};
            return E_OUTOFMEMORY;
        }
    }

    void FinishUpload(UmaBufferPrologueUpload& upload, bool nativeExecuted) noexcept
    {
        const UINT64 ticket = std::exchange(upload.pendingTicket, 0ull);
        if (ticket == 0ull) return;
        PendingCopies dropped;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (nativeExecuted) {
                MovePendingLocked(dropped, [ticket](const PendingUpload& pending) noexcept {
                    return pending.ticket == ticket;
                });
                PublishPendingCountLocked();
            } else {
                // The snapshots keep their original positions, ahead of newer
                // uploads enqueued during recording or native submission prep.
                for (auto& pending : pending_) {
                    if (pending.ticket == ticket) pending.ticket = 0ull;
                }
            }
        }
    }

    void NoteSubmitted(
        ID3D12Device* desktopDevice,
        ID3D12CommandQueue* submitQueue,
        ID3D12Fence* fence,
        UINT64 fenceValue,
        std::span<ID3D12Resource* const> destinations = {}) noexcept
    {
        if (!desktopDevice || !submitQueue || !fence || fenceValue == 0ull) {
            return;
        }
        std::vector<ComPtr<ID3D12Fence>> retiredFences;
        {
            std::lock_guard<std::mutex> lock(fenceMutex_);
            bool updated = false;
            for (size_t i = 0u; i < lastSubmits_.size(); ) {
                auto& entry = lastSubmits_[i];
                if (entry.device == desktopDevice && entry.queue == submitQueue) {
                    if (entry.fence.Get() != fence) {
                        try { retiredFences.push_back(std::move(entry.fence)); } catch (...) {}
                        entry.fence = fence;
                        entry.value = 0ull;
                        entry.untrackedFloorValue = 0ull;
                        entry.resourceFences.clear();
                    } else {
                        const UINT64 completed = entry.fence ? entry.fence->GetCompletedValue() : UINT64_MAX;
                        if (completed != UINT64_MAX) {
                            SweepEntryResourceFencesLocked(entry, completed);
                        }
                    }
                    if (fenceValue > entry.value) {
                        entry.value = fenceValue;
                    }
                    RecordEntryDestinationsLocked(entry, fenceValue, destinations);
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
                    RecordEntryDestinationsLocked(next, fenceValue, destinations);
                    lastSubmits_.push_back(std::move(next));
                } catch (...) {
                }
            }
            activeFenceCount_.store(static_cast<uint32_t>(lastSubmits_.size()), std::memory_order_release);
        }
    }

    HRESULT WaitCrossQueue(
        ID3D12Device* desktopDevice,
        ID3D12CommandQueue* submitQueue,
        const pc_compat::uma_upload::ConsumerResourceWaitFilter* filter = nullptr) noexcept
    {
        auto& waitRegistry = pc_compat::uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance();
        const UINT64 issuedBefore = waitRegistry.SnapshotStats().gpuWaitsIssued;
        struct ScopedCallSiteMetric {
            const pc_compat::uma_upload::UmaAuxiliaryQueueWaitRegistry& reg;
            const pc_compat::uma_upload::ConsumerResourceWaitFilter* filter;
            UINT64 issuedBefore;
            ~ScopedCallSiteMetric() noexcept
            {
                if (filter && filter->callSite != pc_compat::uma_upload::UploadWaitCallSite::Unspecified) {
                    const UINT64 issuedAfter = reg.SnapshotStats().gpuWaitsIssued;
                    reg.NoteCallSiteInvocation(
                        filter->callSite,
                        filter->CanNarrowToResources(),
                        issuedAfter >= issuedBefore ? (issuedAfter - issuedBefore) : 0ull);
                }
            }
        } callSiteMetric{waitRegistry, filter, issuedBefore};

        if (!desktopDevice || !submitQueue ||
            activeFenceCount_.load(std::memory_order_acquire) == 0u) {
            return S_OK;
        }
        struct MatchedResource {
            ID3D12Resource* resource = nullptr;
            UINT64 fenceValue = 0ull;
        };
        struct CrossQueueWait {
            ComPtr<ID3D12Fence> fence;
            UINT64 value = 0ull;
            ID3D12Device* device = nullptr;
            ID3D12CommandQueue* producerQueue = nullptr;
            std::vector<MatchedResource> matchedResources;
        };
        struct WaitStatOp {
            enum class Kind : uint8_t { Disjoint = 0u, SubTail = 1u, Tail = 2u };
            Kind kind = Kind::Tail;
            UINT64 gap = 0ull;
        };
        std::vector<CrossQueueWait> waits;
        std::vector<WaitStatOp> statOps;
        std::vector<ComPtr<ID3D12Fence>> retiredFences;
        {
            std::lock_guard<std::mutex> lock(fenceMutex_);
            for (size_t i = 0u; i < lastSubmits_.size(); ) {
                auto& entry = lastSubmits_[i];
                const UINT64 completed = entry.fence ? entry.fence->GetCompletedValue() : UINT64_MAX;
                if (completed != UINT64_MAX && completed >= entry.value) {
                    try { retiredFences.push_back(std::move(entry.fence)); } catch (...) {}
                    lastSubmits_.erase(lastSubmits_.begin() + static_cast<std::ptrdiff_t>(i));
                    continue;
                }
                if (completed != UINT64_MAX) {
                    SweepEntryResourceFencesLocked(entry, completed);
                }
                if (entry.device == desktopDevice && entry.queue != submitQueue && entry.fence) {
                    if (completed == UINT64_MAX || !filter || !filter->CanNarrowToResources()) {
                        try { statOps.push_back(WaitStatOp{WaitStatOp::Kind::Tail, 0ull}); } catch (...) {}
                        try {
                            waits.push_back(CrossQueueWait{entry.fence, entry.value,
                                entry.device, entry.queue, {}});
                        } catch (...) {
                            return E_OUTOFMEMORY;
                        }
                    } else {
                        UINT64 target = (entry.untrackedFloorValue > completed) ? entry.untrackedFloorValue : 0ull;
                        std::vector<MatchedResource> matched;
                        for (const auto& rf : entry.resourceFences) {
                            if (rf.second > completed && filter->Contains(rf.first)) {
                                target = (std::max)(target, rf.second);
                                try {
                                    matched.push_back(MatchedResource{rf.first, rf.second});
                                } catch (...) {
                                }
                            }
                        }
                        if (target >= entry.value) {
                            target = entry.value;
                            try { statOps.push_back(WaitStatOp{WaitStatOp::Kind::Tail, 0ull}); } catch (...) {}
                        } else if (target == 0ull) {
                            const UINT64 gap = entry.value > completed ? (entry.value - completed) : 0ull;
                            try { statOps.push_back(WaitStatOp{WaitStatOp::Kind::Disjoint, gap}); } catch (...) {}
                        } else {
                            try { statOps.push_back(WaitStatOp{WaitStatOp::Kind::SubTail, entry.value - target}); } catch (...) {}
                        }
                        if (target > 0ull) {
                            try {
                                waits.push_back(CrossQueueWait{entry.fence, target,
                                    entry.device, entry.queue, std::move(matched)});
                            } catch (...) {
                                return E_OUTOFMEMORY;
                            }
                        }
                    }
                }
                ++i;
            }
            activeFenceCount_.store(static_cast<uint32_t>(lastSubmits_.size()), std::memory_order_release);
        }
        for (const auto& op : statOps) {
            if (op.kind == WaitStatOp::Kind::Disjoint) {
                waitRegistry.NoteNarrowedDisjointSkip(op.gap);
            } else if (op.kind == WaitStatOp::Kind::SubTail) {
                waitRegistry.NoteNarrowedSubTailWait(op.gap);
            } else {
                waitRegistry.NoteTailFallbackWait();
            }
        }
        // Dispatch through the registry: it deduplicates by
        // (consumerQueue, producerFence) high-water target, so repeated
        // WaitCrossQueue calls with an unchanged NoteSubmitted value do not
        // re-enqueue the same GPU wait, while a higher value re-issues.
        // The wait is mandatory ordering here, so a device mismatch fails
        // closed instead of returning the registry's optional S_FALSE skip.
        HRESULT hr = S_OK;
        for (const auto& wait : waits) {
            const HRESULT waitHr = waitRegistry.QueueGpuWaitOnce(
                submitQueue, wait.fence.Get(), wait.value, wait.device,
                wait.producerQueue, /*strictDeviceMismatch=*/true);
            if (SUCCEEDED(waitHr)) {
                if (filter && filter->callerHoldsStrongRefs) {
                    for (const auto& mr : wait.matchedResources) {
                        const UINT64 nowCompleted = wait.fence->GetCompletedValue();
                        if (nowCompleted != UINT64_MAX && nowCompleted < mr.fenceValue) {
                            waitRegistry.NoteProvenWaitedResource(mr.resource);
                        }
                    }
                }
            } else if (SUCCEEDED(hr)) {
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
            for (size_t i = 0u; i < lastSubmits_.size(); ) {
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
        PendingCopies droppedCopies;
        bool remainingEmpty = false;
        {
            std::lock_guard<std::mutex> prepLock(prepareMutex_);
            std::lock_guard<std::mutex> lock(mutex_);
            MovePendingLocked(droppedCopies, [device](const PendingUpload& pending) noexcept {
                return pending.device == device;
            });
            remainingEmpty = pending_.empty();
            PublishPendingCountLocked();
        }
        droppedCopies.clear();

        std::vector<ComPtr<ID3D12Fence>> retiredFences;
        {
            std::lock_guard<std::mutex> lock(fenceMutex_);
            for (size_t i = 0u; i < lastSubmits_.size(); ) {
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
    static bool SameDeviceIdentity(ID3D12Device* expected, ID3D12Device* actual) noexcept
    {
        if (!expected || !actual) {
            return false;
        }
        if (expected == actual) {
            return true;
        }
        ComPtr<IUnknown> expectedUnk;
        ComPtr<IUnknown> actualUnk;
        return SUCCEEDED(expected->QueryInterface(IID_PPV_ARGS(expectedUnk.GetAddressOf()))) &&
               SUCCEEDED(actual->QueryInterface(IID_PPV_ARGS(actualUnk.GetAddressOf()))) &&
               expectedUnk.Get() == actualUnk.Get();
    }

    static bool IsValidCopyResource(
        ID3D12Device* expectedDevice,
        ID3D12Resource* resource,
        bool isDestination,
        D3D12_RESOURCE_DESC& outDesc) noexcept
    {
        outDesc = {};
        if (!expectedDevice || !resource) {
            return false;
        }
        void* wrappedNative = nullptr;
        if (SUCCEEDED(resource->QueryInterface(pc_compat::kScarlettNativeResourceUnwrapIid, &wrappedNative)) &&
            wrappedNative != nullptr) {
            static_cast<IUnknown*>(wrappedNative)->Release();
            return false;
        }
        ComPtr<ID3D12Device> resDevice;
        if (FAILED(resource->GetDevice(IID_PPV_ARGS(resDevice.GetAddressOf()))) ||
            !SameDeviceIdentity(expectedDevice, resDevice.Get())) {
            return false;
        }
        outDesc = resource->GetDesc();
        if (outDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || outDesc.Width == 0ull) {
            return false;
        }
        if (resource->GetGPUVirtualAddress() == 0ull) {
            return false;
        }
        if (isDestination) {
            if (NativeResourceIsInPlace(resource)) {
                return false;
            }
            D3D12_HEAP_PROPERTIES heap{};
            D3D12_HEAP_FLAGS heapFlags{};
            if (FAILED(GetBufferBackingHeapProperties(*resource, &heap, &heapFlags))) {
                return false;
            }
            if (heap.Type != D3D12_HEAP_TYPE_DEFAULT && heap.Type != D3D12_HEAP_TYPE_CUSTOM) {
                return false;
            }
        }
        return true;
    }

    struct PendingUpload {
        ID3D12Device* device = nullptr;
        std::shared_ptr<uma_refresh_detail::BufferSyncRecord> record;
        uma_refresh_detail::UmaBufferBinding binding;
        ComPtr<ID3D12Resource> dst;
        ComPtr<ID3D12Resource> src;
        UINT64 stagingOffset = 0ull;
        std::vector<uma_refresh_detail::DirtySlice> slices;
        UINT64 ticket = 0ull;
    };

    using PendingCopies = std::forward_list<PendingUpload>;

    template <typename Predicate>
    void MovePendingLocked(PendingCopies& destination, Predicate matches) noexcept
    {
        auto previous = pending_.before_begin();
        auto destinationTail = destination.before_begin();
        for (auto current = pending_.begin(); current != pending_.end(); current = std::next(previous)) {
            if (matches(*current)) {
                if (current == pendingTail_) pendingTail_ = previous;
                destination.splice_after(destinationTail, pending_, previous);
                ++destinationTail;
                --pendingSize_;
            } else {
                previous = current;
            }
        }
    }

    void PublishPendingCountLocked() noexcept
    {
        pendingCount_.store(static_cast<uint32_t>(pendingSize_), std::memory_order_release);
    }

    static constexpr size_t kMaxTrackedResourcesPerQueue = 256u;

    struct LastSubmitFence {
        ID3D12Device* device = nullptr;
        ID3D12CommandQueue* queue = nullptr;
        ComPtr<ID3D12Fence> fence;
        UINT64 value = 0ull;
        UINT64 untrackedFloorValue = 0ull;
        // Every recorded dst in UmaBufferPrologueUpload::keepAlive is retained
        // by ScarlettCommandSubmission until fence->GetCompletedValue() >=
        // fenceValue. Thus entries with rf.second > completed point to live,
        // ABA-free ID3D12Resource* objects; entries with rf.second <= completed
        // are erased whenever completed is sampled.
        std::vector<std::pair<ID3D12Resource*, UINT64>> resourceFences;
    };

    static void SweepEntryResourceFencesLocked(LastSubmitFence& entry, UINT64 completed) noexcept
    {
        if (entry.untrackedFloorValue <= completed) {
            entry.untrackedFloorValue = 0ull;
        }
        auto& rfs = entry.resourceFences;
        size_t write = 0u;
        for (size_t i = 0u; i < rfs.size(); ++i) {
            if (rfs[i].second > completed) {
                if (write != i) rfs[write] = rfs[i];
                ++write;
            }
        }
        rfs.resize(write);
    }

    static void RecordEntryDestinationsLocked(
        LastSubmitFence& entry,
        UINT64 fenceValue,
        std::span<ID3D12Resource* const> destinations) noexcept
    {
        if (destinations.empty()) {
            entry.untrackedFloorValue = (std::max)(entry.untrackedFloorValue, fenceValue);
            return;
        }
        for (ID3D12Resource* dst : destinations) {
            if (!dst) {
                entry.untrackedFloorValue = (std::max)(entry.untrackedFloorValue, fenceValue);
                continue;
            }
            bool found = false;
            for (auto& rf : entry.resourceFences) {
                if (rf.first == dst) {
                    rf.second = (std::max)(rf.second, fenceValue);
                    found = true;
                    break;
                }
            }
            if (found) continue;
            if (entry.resourceFences.size() < kMaxTrackedResourcesPerQueue) {
                try {
                    entry.resourceFences.emplace_back(dst, fenceValue);
                    continue;
                } catch (...) {
                }
            }
            entry.untrackedFloorValue = (std::max)(entry.untrackedFloorValue, fenceValue);
        }
    }

    std::mutex submissionMutex_;
    std::mutex prepareMutex_;
    std::atomic<uint32_t> activePrepares_{0u};
    std::mutex mutex_;
    PendingCopies pending_;
    PendingCopies::iterator pendingTail_ = pending_.before_begin();
    size_t pendingSize_ = 0u;
    UINT64 nextTicket_ = 0ull;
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
    const std::shared_ptr<BufferSyncRecord>& record,
    const UmaBufferBinding& binding,
    ID3D12Resource* dstBuffer,
    ID3D12Resource* srcStaging,
    UINT64 stagingOffset,
    std::span<const DirtySlice> slices) noexcept
{
    return PendingUmaBufferUploadHub::Instance().Enqueue(
        device, record, binding, dstBuffer, srcStaging, stagingOffset, slices);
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

std::unique_lock<std::mutex> LockUmaBufferPrologueSubmission()
{
    return PendingUmaBufferUploadHub::Instance().LockSubmission();
}

void FinishUmaBufferPrologueUpload(UmaBufferPrologueUpload& upload, bool nativeExecuted) noexcept
{
    PendingUmaBufferUploadHub::Instance().FinishUpload(upload, nativeExecuted);
}

void NoteUmaBufferPrologueSubmitted(
    ID3D12Device* desktopDevice,
    ID3D12CommandQueue* submitQueue,
    ID3D12Fence* fence,
    UINT64 fenceValue,
    std::span<ID3D12Resource* const> destinations) noexcept
{
    PendingUmaBufferUploadHub::Instance().NoteSubmitted(
        desktopDevice, submitQueue, fence, fenceValue, destinations);
}

HRESULT WaitForCrossQueueUmaBufferUploads(
    ID3D12Device* desktopDevice,
    ID3D12CommandQueue* submitQueue,
    const pc_compat::uma_upload::ConsumerResourceWaitFilter* filter) noexcept
{
    return PendingUmaBufferUploadHub::Instance().WaitCrossQueue(desktopDevice, submitQueue, filter);
}

void ForgetUmaBufferPrologueQueue(ID3D12CommandQueue* queue) noexcept
{
    PendingUmaBufferUploadHub::Instance().ForgetQueue(queue);
}

void ForgetUmaBufferPrologueDevice(ID3D12Device* device) noexcept
{
    ForgetDeferredRefsForDevice(device);
    PendingUmaBufferUploadHub::Instance().ForgetDevice(device);
    uma_refresh_detail::LiveStagingBlockRegistry::Instance().ForgetDevice(device);
    if (device) {
        uma_refresh_detail::g_resetEpoch.fetch_add(1ull, std::memory_order_acq_rel);
    }
}

} // namespace pc_compat::d3d12_internal
