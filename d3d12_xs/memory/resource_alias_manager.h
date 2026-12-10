#pragma once

#include "../../common/pc_compat_hash.h"
#include "../scarlett_resource_format_policy.h"
#include "../scarlett_resource_registry.h"
#include "scarlett_physical_budget.h"
#include "scarlett_backing_budget.h"
#include "scarlett_resource_pool_core.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <vector>
#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#endif

namespace pc_compat::memory {

// A cache reference, optional CPU mapping and VA registration. The native lifetime
// tag, not the cache, owns any GPU-writer metadata and allocation charge.
struct AliasResourceEntry {
    ID3D12Device* desktopDevice = nullptr;
    std::weak_ptr<void> lifeWeak;
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    ScarlettResourceAddressRegistry::Registration registration;
    void* mapped = nullptr;
    UINT64 bytes = 0ull, validBytes = 0ull;
    uint64_t contentHash = 0ull;

    AliasResourceEntry() noexcept = default;
    AliasResourceEntry(const AliasResourceEntry&) = delete;
    AliasResourceEntry& operator=(const AliasResourceEntry&) = delete;

    AliasResourceEntry(AliasResourceEntry&& o) noexcept
        : desktopDevice(std::exchange(o.desktopDevice, nullptr)), lifeWeak(std::move(o.lifeWeak)),
          resource(std::move(o.resource)),
          registration(std::move(o.registration)), mapped(std::exchange(o.mapped, nullptr)),
          bytes(std::exchange(o.bytes, 0ull)), validBytes(std::exchange(o.validBytes, 0ull)),
          contentHash(o.contentHash) {}

    AliasResourceEntry& operator=(AliasResourceEntry&& o) noexcept
    {
        if (this != &o) {
            Reset();
            desktopDevice = std::exchange(o.desktopDevice, nullptr);
            lifeWeak = std::move(o.lifeWeak);
            resource = std::move(o.resource);
            registration = std::move(o.registration);
            mapped = std::exchange(o.mapped, nullptr);
            bytes = std::exchange(o.bytes, 0ull);
            validBytes = std::exchange(o.validBytes, 0ull);
            contentHash = o.contentHash;
        }
        return *this;
    }

    ~AliasResourceEntry() noexcept { Reset(); }

    [[nodiscard]] bool IsExpired() const noexcept { return lifeWeak.expired(); }
    [[nodiscard]] ID3D12Device* DeviceKey() const noexcept { return desktopDevice; }
    [[nodiscard]] UINT64 ByteSize() const noexcept { return bytes; }

    void Reset() noexcept
    {
        static_cast<void>(registration.Reset());
        if (resource && mapped) {
            pool_core::SafeUnmapIfSoleOwner(resource.Get(), mapped);
            mapped = nullptr;
        }
        pool_core::SafeReleaseComOnTeardown(resource);
    }
};

// Bounded pool of offset-0 DEFAULT shadow buffers for unaligned RAW/structured views.
// Sub-allocates 64 KiB-aligned power-of-2 buckets via CreatePlacedResource on geometric
// DEFAULT ID3D12Heap slabs (4 -> 8 -> 16 MiB) and recycles exclusively-owned buffers through
// a per-bucket free-list to eliminate WDDM CreateCommittedResource kernel stalls.
class UnalignedRawShadowCache final {
public:
    static constexpr UINT64 kMaxSingleBytes = 16ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxTotalBytes = 64ull * 1024ull * 1024ull;
    static constexpr size_t kMaxEntries = 4096u;
    static constexpr UINT64 kMinBucketBytes = 65536ull; // D3D12 buffer placement alignment
    static constexpr size_t kNumBuckets = 12u;
    static constexpr UINT64 kBucketSizes[kNumBuckets] = {
        65536ull, 131072ull, 196608ull, 262144ull,
        393216ull, 524288ull, 786432ull, 1048576ull,
        2097152ull, 4194304ull, 8388608ull, 16777216ull
    };
    static constexpr UINT64 kMaxPlacedBufBytes = 4ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxFreeCommittedBytes = 16ull * 1024ull * 1024ull;

    struct PoolStats {
        uint64_t hits = 0ull;
        uint64_t recycled = 0ull;
        uint64_t placed = 0ull;
        uint64_t committed = 0ull;
        uint64_t evictFails = 0ull;
        uint64_t maxSpanBytes = 0ull;
    };

    PoolStats SnapshotStats() const noexcept
    {
        PoolStats s{};
        s.hits = statHits_.load(std::memory_order_relaxed);
        s.recycled = statRecycled_.load(std::memory_order_relaxed);
        s.placed = statPlaced_.load(std::memory_order_relaxed);
        s.committed = statCommitted_.load(std::memory_order_relaxed);
        s.evictFails = statEvictFails_.load(std::memory_order_relaxed);
        s.maxSpanBytes = statMaxSpanBytes_.load(std::memory_order_relaxed);
        return s;
    }

    bool GetOrCreate(ID3D12Device* device, ID3D12Resource* srcRes, UINT64 startBytes, UINT64 spanBytes,
                     bool allowUav, Microsoft::WRL::ComPtr<ID3D12Resource>& outShadow, bool poolOwned) noexcept
    {
        outShadow.Reset();
        (void)allowUav;
        if (!device || !srcRes || !spanBytes || spanBytes > kMaxSingleBytes) return false;
        const UINT64 aligned = (spanBytes + 255ull) & ~255ull;
        if (!aligned || aligned > kMaxSingleBytes) return false;
        uint64_t prevMax = statMaxSpanBytes_.load(std::memory_order_relaxed);
        while (aligned > prevMax && !statMaxSpanBytes_.compare_exchange_weak(
                   prevMax, aligned, std::memory_order_relaxed)) {}
        const Key key{srcRes, startBytes, aligned};
        {
            std::shared_lock<std::shared_mutex> lock(mutex_);
            if (auto it = entries_.find(key); it != entries_.end() && it->second.shadow) {
                const uint64_t tick = clock_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                it->second.lastUse.store(tick, std::memory_order_relaxed);
                if (poolOwned && !it->second.poolOwned.load(std::memory_order_relaxed)) {
                    it->second.poolOwned.store(true, std::memory_order_release);
                }
                statHits_.fetch_add(1ull, std::memory_order_relaxed);
                outShadow = it->second.shadow;
                return true;
            }
        }

        const size_t bucket = BucketIndexForBytes(aligned);
        const UINT64 allocBytes = kBucketSizes[bucket];
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        bool createdIsPlaced = false;
        Microsoft::WRL::ComPtr<ID3D12Heap> placedHeap;
        UINT64 placedOffset = 0ull;
        bool needNewPlacedHeap = false;
        UINT64 newHeapChunkBytes = 0ull;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> evicted;

        {
            std::unique_lock<std::shared_mutex> lock(mutex_);
            SweepDetachedLocked(evicted, true);
            if (auto it = entries_.find(key); it != entries_.end() && it->second.shadow) {
                const uint64_t tick = clock_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                it->second.lastUse.store(tick, std::memory_order_relaxed);
                if (poolOwned) {
                    it->second.poolOwned.store(true, std::memory_order_release);
                }
                statHits_.fetch_add(1ull, std::memory_order_relaxed);
                outShadow = it->second.shadow;
                return true;
            }
            if (poolDevice_ == nullptr) {
                poolDevice_ = device;
            }
            const bool sameDevice = (poolDevice_ == device);
            auto& freeVec = freeBuckets_[bucket];
            if (sameDevice && !freeVec.empty()) {
                FreeBuf popped = std::move(freeVec.back());
                freeVec.pop_back();
                if (!popped.isPlaced) {
                    freeCommittedBytes_ = (freeCommittedBytes_ >= allocBytes)
                        ? (freeCommittedBytes_ - allocBytes) : 0ull;
                }
                created = std::move(popped.res);
                createdIsPlaced = popped.isPlaced;
                statRecycled_.fetch_add(1ull, std::memory_order_relaxed);
                const UINT64 budget = kMaxTotalBytes - aligned;
                EvictLocked(budget, kMaxEntries - 1u, evicted, true);
                if (entries_.size() + detached_.size() < kMaxEntries && LiveBytes() <= budget) {
                    try {
                        const uint64_t tick = clock_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                        auto& e = entries_.try_emplace(key).first->second;
                        e.shadow = created;
                        e.lastUse.store(tick, std::memory_order_relaxed);
                        e.poolOwned.store(poolOwned, std::memory_order_release);
                        e.allocBytes = allocBytes;
                        e.bucket = static_cast<uint8_t>(bucket);
                        e.isPlaced = createdIsPlaced;
                        liveBytes_.fetch_add(aligned, std::memory_order_release);
                        outShadow = std::move(created);
                        return true;
                    } catch (...) {
                        RecycleOrDropLocked(std::move(created), allocBytes, bucket, createdIsPlaced, evicted);
                        return false;
                    }
                }
                if (poolOwned) {
                    RecycleOrDropLocked(std::move(created), allocBytes, bucket, createdIsPlaced, evicted);
                    return false;
                }
                outShadow = std::move(created);
                return true;
            }
            if (sameDevice && allocBytes <= kMaxPlacedBufBytes) {
                // Scan all existing placed heap chunks (<= ~10) to reuse tail slack before growing.
                for (auto& chunk : heapChunks_) {
                    if (chunk.heap && chunk.offsetBytes + allocBytes <= chunk.sizeBytes) {
                        placedHeap = chunk.heap;
                        placedOffset = chunk.offsetBytes;
                        chunk.offsetBytes += allocBytes;
                        break;
                    }
                }
                if (!placedHeap && placedHeapBytes_ < kMaxTotalBytes) {
                    const UINT64 geomSize = (heapChunks_.empty())
                        ? (4ull * 1024ull * 1024ull)
                        : (heapChunks_.size() == 1u ? (8ull * 1024ull * 1024ull) : (16ull * 1024ull * 1024ull));
                    const UINT64 rem = kMaxTotalBytes - placedHeapBytes_;
                    if (rem >= allocBytes) {
                        newHeapChunkBytes = (std::min)(geomSize, rem);
                        newHeapChunkBytes = (std::max)(newHeapChunkBytes, allocBytes);
                        newHeapChunkBytes &= ~(kMinBucketBytes - 1ull);
                        needNewPlacedHeap = (newHeapChunkBytes >= allocBytes);
                    }
                }
            }
        }

        if (needNewPlacedHeap && !placedHeap) {
            D3D12_HEAP_DESC hd{};
            hd.SizeInBytes = newHeapChunkBytes;
            hd.Properties = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                             D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
            hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
            Microsoft::WRL::ComPtr<ID3D12Heap> freshHeap;
            if (SUCCEEDED(device->CreateHeap(&hd, IID_PPV_ARGS(freshHeap.GetAddressOf()))) && freshHeap) {
                std::unique_lock<std::shared_mutex> lock(mutex_);
                if (poolDevice_ == device && placedHeapBytes_ + newHeapChunkBytes <= kMaxTotalBytes) {
                    try {
                        heapChunks_.push_back(PlacedHeapChunk{freshHeap, newHeapChunkBytes, allocBytes});
                        placedHeapBytes_ += newHeapChunkBytes;
                        placedHeap = std::move(freshHeap);
                        placedOffset = 0ull;
                    } catch (...) {}
                }
            }
        }

        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, allocBytes, 1u, 1u, 1u,
                                       DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        if (placedHeap) {
            if (SUCCEEDED(device->CreatePlacedResource(
                    placedHeap.Get(), placedOffset, &desc,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(created.GetAddressOf()))) && created) {
                static constexpr GUID kPlacedResourceParentHeapGuid{
                    0x4ae1ef3au, 0x5e49u, 0x4e52u, {0x9du, 0x97u, 0x19u, 0x17u, 0x6du, 0xb3u, 0x08u, 0xe7u}};
                if (FAILED(created->SetPrivateDataInterface(kPlacedResourceParentHeapGuid, placedHeap.Get()))) {
                    created.Reset();
                    return false;
                }
                createdIsPlaced = true;
                statPlaced_.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        if (!created) {
            const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                             D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(created.GetAddressOf()))) || !created) {
                return false;
            }
            createdIsPlaced = false;
            statCommitted_.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (FAILED(ScarlettBackingBudgetTag::AttachGpuWriteTracking(created.Get()))) {
            return false;
        }
        {
            std::unique_lock<std::shared_mutex> lock(mutex_);
            SweepDetachedLocked(evicted, true);
            if (auto it = entries_.find(key); it != entries_.end() && it->second.shadow) {
                const uint64_t tick = clock_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                it->second.lastUse.store(tick, std::memory_order_relaxed);
                if (poolOwned) {
                    it->second.poolOwned.store(true, std::memory_order_release);
                }
                if (poolDevice_ == device) {
                    RecycleOrDropLocked(std::move(created), allocBytes, bucket, createdIsPlaced, evicted);
                }
                outShadow = it->second.shadow;
                return true;
            }
            const UINT64 budget = kMaxTotalBytes - aligned;
            EvictLocked(budget, kMaxEntries - 1u, evicted, true);
            if (entries_.size() + detached_.size() < kMaxEntries && LiveBytes() <= budget) {
                try {
                    const uint64_t tick = clock_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                    auto& e = entries_.try_emplace(key).first->second;
                    e.shadow = created;
                    e.lastUse.store(tick, std::memory_order_relaxed);
                    e.poolOwned.store(poolOwned, std::memory_order_release);
                    e.allocBytes = allocBytes;
                    e.bucket = static_cast<uint8_t>(bucket);
                    e.isPlaced = createdIsPlaced;
                    liveBytes_.fetch_add(aligned, std::memory_order_release);
                } catch (...) {
                    if (poolOwned) {
                        if (poolDevice_ == device) {
                            RecycleOrDropLocked(std::move(created), allocBytes, bucket, createdIsPlaced, evicted);
                        }
                        return false;
                    }
                }
            } else if (poolOwned) {
                if (poolDevice_ == device) {
                    RecycleOrDropLocked(std::move(created), allocBytes, bucket, createdIsPlaced, evicted);
                }
                return false;
            }
        }
        outShadow = std::move(created);
        return true;
    }

    bool ForgetResource(ID3D12Resource* srcRes, ID3D12Resource* unwrappedAlt = nullptr) noexcept
    {
        if (!srcRes) return false;
        bool removed = false;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> dropped;
        {
            std::unique_lock<std::shared_mutex> lock(mutex_);
            SweepDetachedLocked(dropped, true);
            for (auto it = entries_.begin(); it != entries_.end();) {
                if (it->first.srcRes == srcRes || (unwrappedAlt && it->first.srcRes == unwrappedAlt)) {
                    const bool isPoolOwned = it->second.poolOwned.load(std::memory_order_acquire);
                    const bool exclusive =
                        !it->second.shadow || pool_core::IsComExclusivelyOwned(it->second.shadow.Get());
                    if (exclusive) {
                        SubLiveBytesLocked(it->first.alignedBytes);
                        if (it->second.shadow) {
                            RecycleOrDropLocked(
                                std::move(it->second.shadow), it->second.allocBytes,
                                static_cast<size_t>(it->second.bucket), it->second.isPlaced, dropped);
                        }
                    } else if ((isPoolOwned || it->second.isPlaced) && detached_.size() < kMaxEntries) {
                        // Retain non-exclusive placed/poolOwned shadows until COM refcount drops to 1
                        // so bump-allocated placed heap slots recycle back into freeBuckets_.
                        try {
                            detached_.push_back(DetachedEntry{
                                std::move(it->second.shadow), it->first.alignedBytes,
                                it->second.allocBytes, it->second.bucket, it->second.isPlaced});
                        } catch (...) {
                            SubLiveBytesLocked(it->first.alignedBytes);
                            try { dropped.push_back(std::move(it->second.shadow)); } catch (...) {}
                        }
                    } else {
                        SubLiveBytesLocked(it->first.alignedBytes);
                        try { dropped.push_back(std::move(it->second.shadow)); } catch (...) {}
                    }
                    it = entries_.erase(it);
                    removed = true;
                } else {
                    ++it;
                }
            }
        }
        return removed;
    }

    UINT64 TrimTo(UINT64 targetBytes) noexcept
    {
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> retired;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Heap>> retiredHeaps;
        UINT64 before = 0ull;
        UINT64 after = 0ull;
        {
            std::unique_lock<std::shared_mutex> lock(mutex_);
            before = LiveBytes();
            SweepDetachedLocked(retired, targetBytes != 0ull);
            if (targetBytes == 0ull) {
                for (auto& d : detached_) {
                    SubLiveBytesLocked(d.alignedBytes);
                    if (d.shadow) {
                        try { retired.push_back(std::move(d.shadow)); } catch (...) {}
                    }
                }
                detached_.clear();
                for (auto& vec : freeBuckets_) {
                    for (auto& fb : vec) {
                        try { retired.push_back(std::move(fb.res)); } catch (...) {}
                    }
                    vec.clear();
                }
                freeCommittedBytes_ = 0ull;
            } else if (before + freeCommittedBytes_ > targetBytes) {
                // Keep placed buffers in freeBuckets_ during soft trims (zero extra VRAM while
                // heaps stay live) and release only committed free-list buffers.
                for (size_t bi = 0u; bi < kNumBuckets; ++bi) {
                    auto& vec = freeBuckets_[bi];
                    size_t dst = 0u;
                    for (size_t i = 0u; i < vec.size(); ++i) {
                        if (vec[i].isPlaced) {
                            if (dst != i) vec[dst] = std::move(vec[i]);
                            ++dst;
                        } else {
                            const UINT64 bSz = kBucketSizes[bi];
                            freeCommittedBytes_ = (freeCommittedBytes_ >= bSz) ? (freeCommittedBytes_ - bSz) : 0ull;
                            try { retired.push_back(std::move(vec[i].res)); } catch (...) {}
                        }
                    }
                    vec.resize(dst);
                }
            }
            evictEmptyUntilClock_ = 0ull;
            EvictLocked(targetBytes, kMaxEntries, retired, targetBytes != 0ull);
            after = LiveBytes();
        }
        retired.clear();
        {
            std::unique_lock<std::shared_mutex> lock(mutex_);
            if (targetBytes == 0ull || placedHeapBytes_ > targetBytes) {
                for (auto it = heapChunks_.begin(); it != heapChunks_.end();) {
                    if (targetBytes > 0ull && placedHeapBytes_ <= targetBytes) {
                        break;
                    }
                    if (!it->heap || pool_core::IsComExclusivelyOwned(it->heap.Get())) {
                        placedHeapBytes_ = (placedHeapBytes_ >= it->sizeBytes)
                            ? (placedHeapBytes_ - it->sizeBytes) : 0ull;
                        try { retiredHeaps.push_back(std::move(it->heap)); } catch (...) {}
                        it = heapChunks_.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
        }
        return (before >= after) ? (before - after) : 0ull;
    }

    UINT64 LiveBytes() const noexcept { return liveBytes_.load(std::memory_order_acquire); }

private:
    static constexpr size_t BucketIndexForBytes(UINT64 aligned) noexcept
    {
        for (size_t b = 0u; b + 1u < kNumBuckets; ++b) {
            if (aligned <= kBucketSizes[b]) return b;
        }
        return kNumBuckets - 1u;
    }

    struct Key {
        ID3D12Resource* srcRes = nullptr;
        UINT64 startBytes = 0ull, alignedBytes = 0ull;
        bool operator==(const Key&) const noexcept = default;
    };
    struct KeyHash {
        size_t operator()(const Key& k) const noexcept
        {
            uint64_t h = hash::SplitMix64(reinterpret_cast<uintptr_t>(k.srcRes));
            return static_cast<size_t>(hash::SplitMix64(hash::SplitMix64(h ^ k.startBytes) ^ k.alignedBytes));
        }
    };
    struct Entry {
        Microsoft::WRL::ComPtr<ID3D12Resource> shadow;
        std::atomic<uint64_t> lastUse{0ull};
        std::atomic<bool> poolOwned{false};
        UINT64 allocBytes = 0ull;
        uint8_t bucket = 0u;
        bool isPlaced = false;
    };
    struct FreeBuf {
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        bool isPlaced = false;
    };
    struct DetachedEntry {
        Microsoft::WRL::ComPtr<ID3D12Resource> shadow;
        UINT64 alignedBytes = 0ull;
        UINT64 allocBytes = 0ull;
        uint8_t bucket = 0u;
        bool isPlaced = false;
    };
    struct PlacedHeapChunk {
        Microsoft::WRL::ComPtr<ID3D12Heap> heap;
        UINT64 sizeBytes = 0ull;
        UINT64 offsetBytes = 0ull;
    };

    void SubLiveBytesLocked(UINT64 bytes) noexcept
    {
        UINT64 cur = liveBytes_.load(std::memory_order_acquire);
        while (cur > 0ull) {
            const UINT64 next = (cur > bytes) ? (cur - bytes) : 0ull;
            if (liveBytes_.compare_exchange_weak(
                    cur, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return;
            }
        }
    }

    void SweepDetachedLocked(
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& dropped,
        bool recycleFreed) noexcept
    {
        if (detached_.empty()) return;
        size_t dst = 0u;
        for (size_t i = 0u; i < detached_.size(); ++i) {
            auto& d = detached_[i];
            if (!d.shadow || pool_core::IsComExclusivelyOwned(d.shadow.Get())) {
                SubLiveBytesLocked(d.alignedBytes);
                if (d.shadow) {
                    if (recycleFreed) {
                        RecycleOrDropLocked(
                            std::move(d.shadow), d.allocBytes,
                            static_cast<size_t>(d.bucket), d.isPlaced, dropped);
                    } else {
                        try { dropped.push_back(std::move(d.shadow)); } catch (...) {}
                    }
                }
            } else {
                if (dst != i) detached_[dst] = std::move(d);
                ++dst;
            }
        }
        detached_.resize(dst);
    }

    void RecycleOrDropLocked(
        Microsoft::WRL::ComPtr<ID3D12Resource> res,
        UINT64 allocBytes, size_t bucket, bool isPlaced,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& dropped) noexcept
    {
        if (!res) return;
        if (bucket < kNumBuckets) {
            auto& freeVec = freeBuckets_[bucket];
            if (isPlaced || (freeCommittedBytes_ + allocBytes <= kMaxFreeCommittedBytes)) {
                // Callers recycle only unused allocations or shadows exclusively
                // owned by the cache. The next source needs a fresh writer identity.
                GpuWrittenResourceTracker::Instance().RetireNativeResource(res.Get());
                try {
                    freeVec.push_back(FreeBuf{std::move(res), isPlaced});
                    if (!isPlaced) freeCommittedBytes_ += allocBytes;
                    return;
                } catch (...) {}
            }
        }
        try { dropped.push_back(std::move(res)); } catch (...) {}
    }

    void EvictLocked(UINT64 targetBytes, size_t targetEntries,
                     std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& retired,
                     bool recycleFreed) noexcept
    {
        SweepDetachedLocked(retired, recycleFreed);
        if (LiveBytes() <= targetBytes && entries_.size() + detached_.size() <= targetEntries) {
            return;
        }
        const uint64_t curClk = clock_.load(std::memory_order_relaxed);
        if (targetBytes != 0ull && curClk < evictEmptyUntilClock_) {
            statEvictFails_.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
        while (LiveBytes() > targetBytes || entries_.size() + detached_.size() > targetEntries) {
            auto oldest = entries_.end();
            uint64_t oldestUse = UINT64_MAX;
            for (auto it = entries_.begin(); it != entries_.end(); ++it) {
                if (!it->second.poolOwned.load(std::memory_order_relaxed) && it->second.shadow) {
                    const uint64_t use = it->second.lastUse.load(std::memory_order_relaxed);
                    if (use < oldestUse && pool_core::IsComExclusivelyOwned(it->second.shadow.Get())) {
                        oldest = it;
                        oldestUse = use;
                    }
                }
            }
            if (oldest == entries_.end()) {
                evictEmptyUntilClock_ = curClk + 64ull;
                statEvictFails_.fetch_add(1ull, std::memory_order_relaxed);
                break;
            }
            if (recycleFreed) {
                RecycleOrDropLocked(
                    std::move(oldest->second.shadow), oldest->second.allocBytes,
                    static_cast<size_t>(oldest->second.bucket), oldest->second.isPlaced, retired);
            } else {
                try { retired.push_back(std::move(oldest->second.shadow)); } catch (...) {}
            }
            SubLiveBytesLocked(oldest->first.alignedBytes);
            entries_.erase(oldest);
        }
    }

    mutable std::shared_mutex mutex_;
    ID3D12Device* poolDevice_ = nullptr;
    // Declare heapChunks_ before resources so placed resources release before their heaps.
    std::vector<PlacedHeapChunk> heapChunks_;
    UINT64 placedHeapBytes_ = 0ull;
    UINT64 freeCommittedBytes_ = 0ull;
    uint64_t evictEmptyUntilClock_ = 0ull;
    std::array<std::vector<FreeBuf>, kNumBuckets> freeBuckets_{};
    std::unordered_map<Key, Entry, KeyHash> entries_;
    std::vector<DetachedEntry> detached_;
    std::atomic<UINT64> liveBytes_{0ull};
    std::atomic<uint64_t> clock_{0ull};
    std::atomic<uint64_t> statHits_{0ull};
    std::atomic<uint64_t> statRecycled_{0ull};
    std::atomic<uint64_t> statPlaced_{0ull};
    std::atomic<uint64_t> statCommitted_{0ull};
    std::atomic<uint64_t> statEvictFails_{0ull};
    std::atomic<uint64_t> statMaxSpanBytes_{0ull};
};

// Unified manager for device-scoped UAV backing buffers/textures, UAV colour twins,
// and CPU-uploaded unaligned RAW SRV shadows.
class ResourceAliasManager final {
public:
    static constexpr UINT64 kMaxUavBufBytes = 32ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxUavTexBytes = 64ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxShadowTwinBytes = 64ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxCpuRawShadowBytes = 16ull * 1024ull * 1024ull;

    static ResourceAliasManager& Instance() noexcept
    {
        static auto* s_mgr = new ResourceAliasManager();
        return *s_mgr;
    }

    template <typename InitUploadFn>
    bool MaterializeUmaUavBacking(
        ID3D12Device* device, const std::shared_ptr<void>& lifeGuard,
        const std::shared_ptr<PhysicalMemoryAccount>& budget, ScarlettResourceAddressRegistry* registry,
        UINT64 titleAddr, D3D12_RESOURCE_DIMENSION expectedDim, const D3D12_RESOURCE_DESC& desc,
        UINT64 allocBytes, const wchar_t* debugName, InitUploadFn&& initUpload, bool* outReused = nullptr) noexcept
    {
        if (outReused) *outReused = false;
        const bool isBuf = (expectedDim == D3D12_RESOURCE_DIMENSION_BUFFER);
        if (!device || !lifeGuard || !registry || !titleAddr || !allocBytes ||
            allocBytes > (isBuf ? kMaxUavBufBytes : kMaxUavTexBytes)) {
            return false;
        }
        const auto isReg = [&]() noexcept {
            ScarlettResourceAddressRegistry::SpanMetadata ex{};
            return registry->TryPeekAnyMetadata(titleAddr, ex, expectedDim) &&
                   (isBuf || (ex.exactBase && ex.desc.Dimension == expectedDim));
        };
        auto guard = (isBuf ? uavBufGate_ : uavTexGate_).TryEnter(titleAddr, isReg);
        if (!guard.Active()) return isReg();

        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                         D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        const HRESULT createHr = isBuf
            ? device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(created.GetAddressOf()))
            : pc_compat::CreateCommittedResourcePreferPackedHdrCast(*device, heap, D3D12_HEAP_FLAG_NONE, desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, desc.Format, IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(createHr) || !created ||
            FAILED(AttachCommittedUavWriter(device, created.Get(), budget, allocBytes))) {
            return false;
        }
        if (debugName) static_cast<void>(created->SetName(debugName));
        initUpload(*created.Get());
        return (isBuf ? uavBufCache_ : uavTexCache_).Upsert(
            DevAddrKey{device, titleAddr}, allocBytes,
            [&](AliasResourceEntry*) noexcept { return isReg(); },
            [&](AliasResourceEntry& out) noexcept -> bool {
                auto reg = registry->Register(titleAddr, allocBytes, created.Get(), &desc);
                if (!reg.Valid()) return false;
                out.desktopDevice = device; out.lifeWeak = lifeGuard;
                out.resource = std::move(created); out.registration = std::move(reg);
                out.bytes = allocBytes;
                return true;
            },
            outReused);
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> GetOrCreateShadowUavTwin(
        ID3D12Device* device, const std::shared_ptr<void>& lifeGuard,
        const std::shared_ptr<PhysicalMemoryAccount>& budget,
        ID3D12Resource* sourceNative, const D3D12_RESOURCE_DESC& shadowDesc) noexcept
    {
        if (!device || !sourceNative) return nullptr;
        const TwinKey key{sourceNative, shadowDesc.Dimension, shadowDesc.Format, shadowDesc.Width,
                          shadowDesc.Height, shadowDesc.DepthOrArraySize, shadowDesc.MipLevels};
        Microsoft::WRL::ComPtr<ID3D12Resource> cached;
        if (shadowTwinCache_.Find(key, [&](const AliasResourceEntry& e) noexcept {
                return e.resource ? (cached = e.resource, true) : false;
            })) {
            return cached;
        }
        const auto info = device->GetResourceAllocationInfo(0u, 1u, &shadowDesc);
        const UINT64 allocBytes = (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
            ? shadowDesc.Width : ((info.SizeInBytes && info.SizeInBytes != UINT64_MAX) ? info.SizeInBytes : 0ull);
        if (!allocBytes || allocBytes > kMaxShadowTwinBytes) return nullptr;
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                         D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const bool isBuf = (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
        const bool isDepthTwin = !isBuf &&
            (sourceNative->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
        const D3D12_RESOURCE_STATES st = isBuf
            ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        // Depth twins use the native typeless colour family for depth/stencil
        // conversion. Their legacy barriers start in UAV state, so an enhanced
        // R9G9B9E5 casting allocation would require a COMMON handoff first.
        const HRESULT createHr = (isBuf || isDepthTwin)
            ? device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &shadowDesc,
                st, nullptr, IID_PPV_ARGS(created.GetAddressOf()))
            : pc_compat::CreateCommittedResourcePreferPackedHdrCast(*device, heap, D3D12_HEAP_FLAG_NONE, shadowDesc,
                st, nullptr, shadowDesc.Format, IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(createHr) || !created ||
            FAILED(AttachCommittedUavWriter(device, created.Get(), budget, allocBytes))) {
            return nullptr;
        }
        static_cast<void>(created->SetName(L"Scarlett UAV colour twin"));
        Microsoft::WRL::ComPtr<ID3D12Resource> existing;
        shadowTwinCache_.Upsert(
            key, allocBytes,
            [&](AliasResourceEntry* cur) noexcept { return (cur && cur->resource) ? (existing = cur->resource, true) : false; },
            [&](AliasResourceEntry& out) noexcept -> bool {
                out.desktopDevice = device; out.lifeWeak = lifeGuard;
                out.resource = created; out.bytes = allocBytes;
                return true;
            });
        return existing ? existing : created;
    }

    void EraseShadowTwinsForSource(ID3D12Resource* sourceNative) noexcept
    {
        if (sourceNative) {
            shadowTwinCache_.EraseIf([sourceNative](const TwinKey& k, const AliasResourceEntry&) noexcept {
                return k.source == sourceNative;
            });
        }
    }

    template <typename ReadChunkFn>
    bool StageUnalignedRawCpuShadow(
        ID3D12Device* device, const std::shared_ptr<void>& lifeGuard, UINT64 titleStartAddr,
        UINT64 spanBytes, ReadChunkFn&& readChunk, Microsoft::WRL::ComPtr<ID3D12Resource>& outResource) noexcept
    {
        outResource.Reset();
        if (!device || !lifeGuard || titleStartAddr < 0x10000ull ||
            titleStartAddr >= 0x800000000000ull || !spanBytes || spanBytes > kMaxCpuRawShadowBytes) {
            return false;
        }
        const UINT64 aligned = (spanBytes + 255ull) & ~255ull;
        if (!aligned || aligned > kMaxCpuRawShadowBytes) return false;
        constexpr UINT64 kPageBytes = 65536ull;
        constexpr size_t kScratchBytes = 4096u;
        alignas(16) uint8_t scratch[kScratchBytes];
        auto updateFastHash = [](uint64_t& h0, uint64_t& h1, const uint8_t* ptr, size_t len) noexcept {
            size_t off = 0u;
#if defined(_M_X64) || defined(__x86_64__)
            for (; len - off >= 32u; off += 32u) {
                uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
                std::memcpy(&w0, ptr + off + 0u, 8u);
                std::memcpy(&w1, ptr + off + 8u, 8u);
                std::memcpy(&w2, ptr + off + 16u, 8u);
                std::memcpy(&w3, ptr + off + 24u, 8u);
                h0 = _mm_crc32_u64(h0, w0);
                h1 = _mm_crc32_u64(h1, w1);
                h0 = _mm_crc32_u64(h0, w2);
                h1 = _mm_crc32_u64(h1, w3);
            }
            for (; len - off >= 8u; off += 8u) {
                uint64_t w = 0ull;
                std::memcpy(&w, ptr + off, 8u);
                h0 = _mm_crc32_u64(h0, w);
            }
#else
            for (; len - off >= 8u; off += 8u) {
                uint64_t w = 0ull;
                std::memcpy(&w, ptr + off, 8u);
                h0 = (h0 ^ w) * 0x100000001B3ull;
            }
#endif
            for (; off < len; ++off) {
                h1 = (h1 ^ uint64_t{ptr[off]}) * 0x100000001B3ull;
            }
        };
        uint64_t ph0 = 0xCBF29CE484222325ull ^ spanBytes;
        uint64_t ph1 = 0x9E3779B97F4A7C15ull ^ titleStartAddr;
        const bool inScratch = (spanBytes <= kScratchBytes);
        for (UINT64 cur = titleStartAddr, rem = spanBytes, off = 0u; rem > 0ull;) {
            const UINT64 chunk = (std::min)(rem, (std::min)(kPageBytes - (cur & (kPageBytes - 1ull)),
                                 static_cast<UINT64>(inScratch ? (kScratchBytes - static_cast<size_t>(off)) : kScratchBytes)));
            uint8_t* dst = inScratch ? (scratch + off) : scratch;
            if (!readChunk(cur, dst, static_cast<SIZE_T>(chunk))) return false;
            updateFastHash(ph0, ph1, dst, static_cast<size_t>(chunk));
            cur += chunk; rem -= chunk;
            if (inScratch) off += chunk;
        }
        uint64_t contentHash = hash::SplitMix64(ph0 ^ hash::SplitMix64(ph1));
        const CpuShadowKey key{device, titleStartAddr, aligned};
        if (cpuRawShadowCache_.Find(key, [&](const AliasResourceEntry& e) noexcept {
                return (e.resource && e.mapped && e.contentHash == contentHash && e.validBytes == spanBytes)
                    ? (outResource = e.resource, true) : false;
            })) {
            return true;
        }
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                         D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, aligned, 1u, 1u, 1u,
                                       DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                       D3D12_RESOURCE_FLAG_NONE};
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(created.GetAddressOf()))) || !created) {
            return false;
        }
        void* mapped = nullptr;
        constexpr D3D12_RANGE kNoRead{0u, 0u};
        if (FAILED(created->Map(0u, &kNoRead, &mapped)) || !mapped) return false;
        if (inScratch) {
            std::memcpy(mapped, scratch, static_cast<size_t>(spanBytes));
        } else {
            uint64_t uh0 = 0xCBF29CE484222325ull ^ spanBytes;
            uint64_t uh1 = 0x9E3779B97F4A7C15ull ^ titleStartAddr;
            for (UINT64 cur = titleStartAddr, rem = spanBytes, dOff = 0u; rem > 0ull;) {
                const UINT64 chunk = (std::min)(rem, (std::min)(kPageBytes - (cur & (kPageBytes - 1ull)), static_cast<UINT64>(kScratchBytes)));
                if (!readChunk(cur, scratch, static_cast<SIZE_T>(chunk))) { created->Unmap(0u, nullptr); return false; }
                updateFastHash(uh0, uh1, scratch, static_cast<size_t>(chunk));
                std::memcpy(static_cast<uint8_t*>(mapped) + dOff, scratch, static_cast<size_t>(chunk));
                cur += chunk; rem -= chunk; dOff += chunk;
            }
            contentHash = hash::SplitMix64(uh0 ^ hash::SplitMix64(uh1));
        }
        if (aligned > spanBytes) std::memset(static_cast<uint8_t*>(mapped) + spanBytes, 0, static_cast<size_t>(aligned - spanBytes));
        bool reused = false;
        const bool committed = cpuRawShadowCache_.Upsert(
            key, aligned,
            [&](AliasResourceEntry* cur) noexcept {
                return (cur && cur->resource && cur->mapped && cur->contentHash == contentHash && cur->validBytes == spanBytes)
                    ? (outResource = cur->resource, true) : false;
            },
            [&](AliasResourceEntry& out) noexcept -> bool {
                out.desktopDevice = device; out.lifeWeak = lifeGuard; out.resource = created;
                out.mapped = mapped; out.bytes = aligned; out.validBytes = spanBytes; out.contentHash = contentHash;
                return true;
            },
            &reused);
        if (reused) { created->Unmap(0u, nullptr); return true; }
        if (!committed) pool_core::SafeUnmapIfSoleOwner(created.Get(), mapped);
        outResource = std::move(created);
        return true;
    }

    UINT64 TrimIdleInternalL1(UINT64 targetPerCacheBytes, bool onlyExclusive = true) noexcept
    {
        const auto canEvict = [onlyExclusive](const AliasResourceEntry& e) noexcept {
            if (!onlyExclusive || !e.resource) return true;
            return pool_core::IsComExclusivelyOwned(e.resource.Get());
        };
        UINT64 freed = 0ull;
        freed += uavBufCache_.TrimTo(targetPerCacheBytes, canEvict);
        freed += uavTexCache_.TrimTo(targetPerCacheBytes, canEvict);
        freed += shadowTwinCache_.TrimTo(targetPerCacheBytes, canEvict);
        return freed;
    }

    UINT64 TrimIdleNonLocalShadows(UINT64 targetBytes, bool onlyExclusive = true) noexcept
    {
        const auto canEvict = [onlyExclusive](const AliasResourceEntry& e) noexcept {
            if (!onlyExclusive || !e.resource) return true;
            return pool_core::IsComExclusivelyOwned(e.resource.Get());
        };
        return cpuRawShadowCache_.TrimTo(targetBytes, canEvict);
    }

    void ReleaseForDevice(ID3D12Device* dev) noexcept
    {
        uavBufCache_.ReleaseForDevice(dev);
        uavTexCache_.ReleaseForDevice(dev);
        shadowTwinCache_.ReleaseForDevice(dev);
        cpuRawShadowCache_.ReleaseForDevice(dev);
    }

private:
    // The guest window/cache span is logical. An ordinary committed buffer
    // consumes a whole native allocation, even if its descriptor is only 4 KiB.
    static HRESULT AttachCommittedUavWriter(ID3D12Device* device, ID3D12Resource* resource,
        const std::shared_ptr<PhysicalMemoryAccount>& budget, UINT64 knownBytes) noexcept
    {
        if (!budget) return ScarlettBackingBudgetTag::AttachGpuWriteTracking(resource);
        const auto desc = resource->GetDesc();
        if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            const UINT64 actual = physical_budget::GetCommittedAllocationBytes(device, desc);
            if (actual && actual != UINT64_MAX) knownBytes = actual;
        }
        return ScarlettBackingBudgetTag::AttachAliasGpuWriteTracking(resource, budget, knownBytes);
    }

    struct DevAddrKey {
        ID3D12Device* device = nullptr;
        UINT64 addr = 0ull;
        bool operator==(const DevAddrKey&) const noexcept = default;
    };
    struct DevAddrKeyHash {
        size_t operator()(const DevAddrKey& k) const noexcept
        {
            return static_cast<size_t>(hash::SplitMix64(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(k.device)) ^ hash::FibHash64(k.addr)));
        }
    };
    struct TwinKey {
        ID3D12Resource* source = nullptr;
        D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        UINT64 width = 0ull;
        UINT height = 0u;
        UINT16 depthOrArray = 0u, mipLevels = 0u;
        bool operator==(const TwinKey&) const noexcept = default;
    };
    struct TwinKeyHash {
        size_t operator()(const TwinKey& k) const noexcept
        {
            uint64_t h = hash::kFnv1a64OffsetBasis;
            h = hash::Fnv1a64Value(h, reinterpret_cast<uintptr_t>(k.source));
            h = hash::Fnv1a64Value(h, k.dim); h = hash::Fnv1a64Value(h, k.format);
            h = hash::Fnv1a64Value(h, k.width); h = hash::Fnv1a64Value(h, k.height);
            h = hash::Fnv1a64Value(h, k.depthOrArray); h = hash::Fnv1a64Value(h, k.mipLevels);
            return static_cast<size_t>(h);
        }
    };
    struct CpuShadowKey {
        ID3D12Device* device = nullptr;
        UINT64 titleAddr = 0ull, alignedBytes = 0ull;
        bool operator==(const CpuShadowKey&) const noexcept = default;
    };
    struct CpuShadowKeyHash {
        size_t operator()(const CpuShadowKey& k) const noexcept
        {
            uint64_t h = reinterpret_cast<uintptr_t>(k.device) ^ hash::FibHash64(k.titleAddr);
            return static_cast<size_t>(h ^ (k.alignedBytes + hash::kFibHash64Multiplier + (h << 6u) + (h >> 2u)));
        }
    };

    pool_core::InFlightKeyGate<UINT64> uavBufGate_, uavTexGate_;
    pool_core::KeyedResourceCache<DevAddrKey, AliasResourceEntry, DevAddrKeyHash> uavBufCache_{256u, 16ull * 1024ull * 1024ull};
    pool_core::KeyedResourceCache<DevAddrKey, AliasResourceEntry, DevAddrKeyHash> uavTexCache_{128u, 24ull * 1024ull * 1024ull};
    pool_core::KeyedResourceCache<TwinKey, AliasResourceEntry, TwinKeyHash> shadowTwinCache_{128u, 24ull * 1024ull * 1024ull};
    pool_core::KeyedResourceCache<CpuShadowKey, AliasResourceEntry, CpuShadowKeyHash> cpuRawShadowCache_{512u, 16ull * 1024ull * 1024ull};
};

} // namespace pc_compat::memory
