#pragma once

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "../../common/srw_lock.h"
#include "../scarlett_fence_wait.h"
#include "../scarlett_vram_budget.h"
#include "sparse_copy_publication.h"
#include "../uma_upload/uma_auxiliary_queue_wait.h"
#include "scarlett_resource_pool_core.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat::memory {

enum class CardBufferBudgetPool : uint8_t {
    Geometry = 0u,
    RayTracing = 1u,
    Other = 2u,
};

enum class SparseBufferClass : uint8_t {
    Geometry = 0u,   // 2 MiB chunks (P08-B), requires D3D12_TILED_RESOURCES_TIER_2
    Positions = 1u,  // 1 MiB chunks, requires D3D12_TILED_RESOURCES_TIER_1
    Structures = 2u, // 64 KiB chunks, requires D3D12_TILED_RESOURCES_TIER_1
};

inline constexpr UINT64 SparseChunkBytesForClass(SparseBufferClass cls) noexcept
{
    switch (cls) {
    case SparseBufferClass::Geometry:
        return 2ull * 1024ull * 1024ull;
    case SparseBufferClass::Positions:
        return 1ull * 1024ull * 1024ull;
    case SparseBufferClass::Structures:
    default:
        return D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
    }
}

inline constexpr D3D12_TILED_RESOURCES_TIER RequiredTiledTierForClass(SparseBufferClass cls) noexcept
{
    switch (cls) {
    case SparseBufferClass::Geometry:
        return D3D12_TILED_RESOURCES_TIER_2;
    case SparseBufferClass::Positions:
    case SparseBufferClass::Structures:
    default:
        return D3D12_TILED_RESOURCES_TIER_1;
    }
}

inline constexpr CardBufferBudgetPool BudgetPoolForSparseClass(SparseBufferClass cls) noexcept
{
    switch (cls) {
    case SparseBufferClass::Geometry:
        return CardBufferBudgetPool::Geometry;
    case SparseBufferClass::Positions:
    case SparseBufferClass::Structures:
    default:
        return CardBufferBudgetPool::RayTracing;
    }
}

inline constexpr UINT64 AlignUpU64(UINT64 value, UINT64 align) noexcept
{
    if (align <= 1ull) {
        return value;
    }
    const UINT64 rem = value % align;
    if (rem == 0ull) {
        return value;
    }
    const UINT64 add = align - rem;
    return (value <= (UINT64_MAX - add)) ? (value + add) : value;
}

inline PhysicalMemoryPool ToPhysicalMemoryPool(CardBufferBudgetPool poolKind) noexcept
{
    switch (poolKind) {
    case CardBufferBudgetPool::Geometry:
        return PhysicalMemoryPool::Geometry;
    case CardBufferBudgetPool::RayTracing:
        return PhysicalMemoryPool::RayTracing;
    case CardBufferBudgetPool::Other:
    default:
        return PhysicalMemoryPool::Bind;
    }
}

inline constexpr ResourceBudgetClass ResidencyClassForCardPool(CardBufferBudgetPool poolKind) noexcept
{
    switch (poolKind) {
    case CardBufferBudgetPool::RayTracing:
        return ResourceBudgetClass::Required;
    case CardBufferBudgetPool::Geometry:
        return ResourceBudgetClass::TitleDemand;
    case CardBufferBudgetPool::Other:
    default:
        return ResourceBudgetClass::Placeable;
    }
}

inline constexpr PhysicalBackingConsumer ConsumerForCardPool(CardBufferBudgetPool poolKind) noexcept
{
    switch (poolKind) {
    case CardBufferBudgetPool::RayTracing:
        return PhysicalBackingConsumer::HwRt;
    case CardBufferBudgetPool::Geometry:
        return PhysicalBackingConsumer::SparseGeometry;
    case CardBufferBudgetPool::Other:
    default:
        return PhysicalBackingConsumer::Unspecified;
    }
}

inline void RecordCardSubHeapPieceAlloc(
    CardBufferBudgetPool poolKind,
    UINT64 bytes,
    std::weak_ptr<ScarlettVramBudget>& outBudgetWeak,
    bool& outAccounted) noexcept
{
    outAccounted = false;
    outBudgetWeak.reset();
    if (bytes == 0ull) {
        return;
    }
    const auto budget = ScarlettVramBudget::GetPrimaryInstance();
    if (!budget) {
        return;
    }
    budget->RecordSubHeapPieceAlloc(
        ToPhysicalMemoryPool(poolKind), PhysicalMemoryPlace::Card, bytes);
    outBudgetWeak = budget;
    outAccounted = true;
}

inline void RecordCardSubHeapPieceFree(
    CardBufferBudgetPool poolKind,
    UINT64 bytes,
    std::weak_ptr<ScarlettVramBudget>& budgetWeak,
    bool& accounted) noexcept
{
    if (!accounted || bytes == 0ull) {
        accounted = false;
        budgetWeak.reset();
        return;
    }
    if (const auto budget = budgetWeak.lock()) {
        budget->RecordSubHeapPieceFree(
            ToPhysicalMemoryPool(poolKind), PhysicalMemoryPlace::Card, bytes);
    }
    accounted = false;
    budgetWeak.reset();
}

// Coalescing byte-range allocator supporting both low-address first-fit (for heap
// compaction) and O(1) segregated size-class FIFO oldest-freed-first reuse (P08-B).
class CoalescingFreeList final {
public:
    CoalescingFreeList() noexcept = default;
    CoalescingFreeList(const CoalescingFreeList&) = delete;
    CoalescingFreeList& operator=(const CoalescingFreeList&) = delete;

    void Reset(UINT64 totalBytes) noexcept
    {
        ClearBins();
        freeRanges_.clear();
        totalBytes_ = totalBytes;
        freeBytes_ = totalBytes;
        highWaterOffset_ = 0ull;
        freeSeq_ = 0ull;
        if (totalBytes > 0ull) {
            try {
                auto [it, ok] = freeRanges_.emplace(0ull, FreeBlock{0ull, totalBytes, 0ull});
                if (ok) {
                    LinkBlock(&it->second, /*pushFront=*/false);
                }
            } catch (...) {
                totalBytes_ = 0ull;
                freeBytes_ = 0ull;
            }
        }
    }

    [[nodiscard]] bool HasRecycledBlockAtLeast(UINT64 sizeBytes) const noexcept
    {
        if (sizeBytes == 0ull || freeBytes_ < sizeBytes) {
            return false;
        }
        return (recycledBinMask_ & ((~0ull) << SizeBin(sizeBytes))) != 0ull;
    }

    [[nodiscard]] bool HasAnyBlockAtLeast(UINT64 sizeBytes) const noexcept
    {
        if (sizeBytes == 0ull || freeBytes_ < sizeBytes) {
            return false;
        }
        return ((recycledBinMask_ | virginBinMask_) & ((~0ull) << SizeBin(sizeBytes))) != 0ull;
    }

    bool Allocate(UINT64 sizeBytes, UINT64 alignBytes, UINT64& outOffset) noexcept
    {
        return AllocateCongruent(sizeBytes, alignBytes, 0ull, outOffset);
    }

    // Allocates [alignedOffset, alignedOffset + sizeBytes) where alignedOffset % alignMod == alignRem.
    bool AllocateCongruent(
        UINT64 sizeBytes, UINT64 alignMod, UINT64 alignRem, UINT64& outOffset) noexcept
    {
        return AllocateCongruentImpl(
            sizeBytes, alignMod, alignRem, /*oldestFreedFirst=*/false, /*allowVirgin=*/true,
            [](UINT64, UINT64) noexcept { return true; }, outOffset);
    }

    // FIFO age-delayed reuse: among existing freed holes (freedSeq > 0), selects the
    // oldest-freed fitting range first so recently-freed offsets are never immediately
    // overwritten by first-fit, falling back to virgin unmapped space (freedSeq == 0)
    // only when no existing freed hole fits and allowVirgin is true.
    bool AllocateCongruentOldestFirst(
        UINT64 sizeBytes,
        UINT64 alignMod,
        UINT64 alignRem,
        UINT64& outOffset,
        bool allowVirgin = true) noexcept
    {
        return AllocateCongruentImpl(
            sizeBytes, alignMod, alignRem, /*oldestFreedFirst=*/true, allowVirgin,
            [](UINT64, UINT64) noexcept { return true; }, outOffset);
    }

    // Filtered oldest-freed-first reuse (P08-B: prefers holes inside already-mapped
    // sparse chunks in lowest-index arenas before waking unmapped chunks or virgin tail).
    template <typename RangePred>
    bool AllocateCongruentOldestFirstFiltered(
        UINT64 sizeBytes,
        UINT64 alignMod,
        UINT64 alignRem,
        bool allowVirgin,
        RangePred&& rangePred,
        UINT64& outOffset) noexcept
    {
        return AllocateCongruentImpl(
            sizeBytes, alignMod, alignRem, /*oldestFreedFirst=*/true, allowVirgin,
            std::forward<RangePred>(rangePred), outOffset);
    }

    void Free(UINT64 offsetBytes, UINT64 sizeBytes) noexcept
    {
        if (sizeBytes == 0ull) {
            return;
        }
        UINT64 mergedStart = offsetBytes;
        UINT64 mergedEnd = offsetBytes + sizeBytes;
        auto next = freeRanges_.lower_bound(offsetBytes);
        if (next != freeRanges_.begin()) {
            auto prev = next;
            --prev;
            if (prev->first + prev->second.size == mergedStart) {
                mergedStart = prev->first;
                UnlinkBlock(&prev->second);
                freeRanges_.erase(prev);
            }
        }
        if (next != freeRanges_.end() && next->first == mergedEnd) {
            mergedEnd = next->first + next->second.size;
            UnlinkBlock(&next->second);
            freeRanges_.erase(next);
        }
        UINT64 seq = 0ull;
        if (mergedStart == 0ull && mergedEnd == totalBytes_) {
            highWaterOffset_ = 0ull;
            seq = 0ull;
        } else if (mergedStart >= highWaterOffset_) {
            seq = 0ull;
        } else {
            seq = ++freeSeq_;
        }
        try {
            auto [it, ok] = freeRanges_.emplace(
                mergedStart, FreeBlock{mergedStart, mergedEnd - mergedStart, seq});
            if (ok) {
                LinkBlock(&it->second, /*pushFront=*/false);
            }
        } catch (...) {
            return;
        }
        freeBytes_ += sizeBytes;
    }

    [[nodiscard]] UINT64 TotalBytes() const noexcept { return totalBytes_; }
    [[nodiscard]] UINT64 FreeBytes() const noexcept { return freeBytes_; }
    [[nodiscard]] UINT64 UsedBytes() const noexcept
    {
        return (totalBytes_ >= freeBytes_) ? (totalBytes_ - freeBytes_) : 0ull;
    }
    [[nodiscard]] bool IsEmpty() const noexcept { return freeBytes_ == totalBytes_; }

private:
    static constexpr size_t kBinCount = 64u;

    struct FreeBlock {
        UINT64 offset = 0ull;
        UINT64 size = 0ull;
        UINT64 freedSeq = 0ull; // 0 = virgin unmapped range; > 0 = monotonic free order
        FreeBlock* binPrev = nullptr;
        FreeBlock* binNext = nullptr;
        uint8_t binIdx = 0u;
        bool inVirginBin = false;
        bool linked = false;
    };

    struct BinList {
        FreeBlock* head = nullptr;
        FreeBlock* tail = nullptr;
    };

    // Monotonic 64-bin size-class mapping (2 subdivisions per power of 2 for 256 B .. 64 GiB).
    static uint8_t SizeBin(UINT64 size) noexcept
    {
        if (size < 256ull) {
            return 0u;
        }
        const unsigned msb = 63u - static_cast<unsigned>(std::countl_zero(size));
        if (msb >= 39u) {
            return 63u;
        }
        const unsigned sub = static_cast<unsigned>((size >> (msb - 1u)) & 1ull);
        return static_cast<uint8_t>(1u + ((msb - 8u) << 1u) + sub);
    }

    void ClearBins() noexcept
    {
        recycledBins_.fill(BinList{});
        virginBins_.fill(BinList{});
        recycledBinMask_ = 0ull;
        virginBinMask_ = 0ull;
    }

    void LinkBlock(FreeBlock* b, bool pushFront) noexcept
    {
        if (!b || b->size == 0ull || b->linked) {
            return;
        }
        const uint8_t bin = SizeBin(b->size);
        const bool isVirgin = (b->freedSeq == 0ull);
        b->binIdx = bin;
        b->inVirginBin = isVirgin;
        b->linked = true;
        BinList& list = isVirgin ? virginBins_[bin] : recycledBins_[bin];
        uint64_t& mask = isVirgin ? virginBinMask_ : recycledBinMask_;
        if (pushFront) {
            b->binPrev = nullptr;
            b->binNext = list.head;
            if (list.head) {
                list.head->binPrev = b;
            } else {
                list.tail = b;
            }
            list.head = b;
        } else {
            b->binNext = nullptr;
            b->binPrev = list.tail;
            if (list.tail) {
                list.tail->binNext = b;
            } else {
                list.head = b;
            }
            list.tail = b;
        }
        mask |= (1ull << bin);
    }

    void UnlinkBlock(FreeBlock* b) noexcept
    {
        if (!b || !b->linked) {
            return;
        }
        BinList& list = b->inVirginBin ? virginBins_[b->binIdx] : recycledBins_[b->binIdx];
        uint64_t& mask = b->inVirginBin ? virginBinMask_ : recycledBinMask_;
        if (b->binPrev) {
            b->binPrev->binNext = b->binNext;
        } else {
            list.head = b->binNext;
        }
        if (b->binNext) {
            b->binNext->binPrev = b->binPrev;
        } else {
            list.tail = b->binPrev;
        }
        if (list.head == nullptr) {
            mask &= ~(1ull << b->binIdx);
        }
        b->binPrev = nullptr;
        b->binNext = nullptr;
        b->linked = false;
    }

    template <typename RangePred>
    bool AllocateCongruentImpl(
        UINT64 sizeBytes,
        UINT64 alignMod,
        UINT64 alignRem,
        bool oldestFreedFirst,
        bool allowVirgin,
        RangePred&& rangePred,
        UINT64& outOffset) noexcept
    {
        outOffset = 0ull;
        if (sizeBytes == 0ull || freeBytes_ < sizeBytes) {
            return false;
        }
        const uint8_t minBin = SizeBin(sizeBytes);
        const uint64_t eligibleMask = (~0ull) << minBin;
        const uint64_t activeMask =
            (recycledBinMask_ | (allowVirgin ? virginBinMask_ : 0ull)) & eligibleMask;
        if (activeMask == 0ull) {
            return false;
        }

        const UINT64 mod = (alignMod > 0ull) ? alignMod : 1ull;
        const UINT64 rem = alignRem % mod;

        auto chosen = freeRanges_.end();
        UINT64 chosenStart = 0ull;

        if (!oldestFreedFirst) {
            // Exact low-address first-fit (used by CardBufferHeapPool & AsSlabPool for compaction).
            size_t rejected = 0u;
            constexpr size_t kMaxFilterRejects = 8u;
            for (auto it = freeRanges_.begin(); it != freeRanges_.end(); ++it) {
                const UINT64 rStart = it->first;
                const UINT64 rSize = it->second.size;
                if (rSize < sizeBytes) {
                    continue;
                }
                const UINT64 curRem = rStart % mod;
                const UINT64 delta = (rem >= curRem) ? (rem - curRem) : (mod - (curRem - rem));
                if (delta > rSize || (rSize - delta) < sizeBytes) {
                    continue;
                }
                const UINT64 allocStart = rStart + delta;
                const UINT64 allocEnd = allocStart + sizeBytes;
                if (!allowVirgin && (it->second.freedSeq == 0ull || allocEnd > highWaterOffset_)) {
                    continue;
                }
                if (!rangePred(allocStart, sizeBytes)) {
                    if (++rejected >= kMaxFilterRejects) {
                        break;
                    }
                    continue;
                }
                chosen = it;
                chosenStart = allocStart;
                break;
            }
            if (chosen == freeRanges_.end()) {
                return false;
            }
        } else {
            // O(1) segregated size-class FIFO oldest-freed-first reuse (P08-B):
            // Jumps via bitmask directly to the tightest fitting bin(s) >= SizeBin(sizeBytes),
            // where each bin list keeps oldest-freed blocks at head. Never linearly walks small holes.
            FreeBlock* chosenBlock = nullptr;
            UINT64 chosenSeq = UINT64_MAX;
            size_t matchedBins = 0u;
            size_t rejected = 0u;
            constexpr size_t kMaxMatchedBins = 2u;
            constexpr size_t kMaxPerBinWalk = 8u;
            constexpr size_t kMaxFilterRejects = 8u;

            uint64_t rmask = recycledBinMask_ & eligibleMask;
            while (rmask != 0ull) {
                const uint32_t b = static_cast<uint32_t>(std::countr_zero(rmask));
                rmask &= (rmask - 1ull);
                size_t walked = 0u;
                bool binMatched = false;
                for (FreeBlock* node = recycledBins_[b].head;
                     node != nullptr && walked < kMaxPerBinWalk;
                     node = node->binNext, ++walked) {
                    const UINT64 rStart = node->offset;
                    const UINT64 rSize = node->size;
                    if (rSize < sizeBytes) {
                        continue;
                    }
                    const UINT64 curRem = rStart % mod;
                    const UINT64 delta = (rem >= curRem) ? (rem - curRem) : (mod - (curRem - rem));
                    if (delta > rSize || (rSize - delta) < sizeBytes) {
                        continue;
                    }
                    const UINT64 allocStart = rStart + delta;
                    const UINT64 allocEnd = allocStart + sizeBytes;
                    if (!allowVirgin && allocEnd > highWaterOffset_) {
                        continue;
                    }
                    if (!rangePred(allocStart, sizeBytes)) {
                        if (++rejected >= kMaxFilterRejects) {
                            rmask = 0ull;
                            break;
                        }
                        continue;
                    }
                    binMatched = true;
                    if (node->freedSeq < chosenSeq) {
                        chosenBlock = node;
                        chosenStart = allocStart;
                        chosenSeq = node->freedSeq;
                    }
                    // Remaining nodes in this bin were freed later (pushed at tail on Free).
                    break;
                }
                if (binMatched && ++matchedBins >= kMaxMatchedBins) {
                    break;
                }
            }

            if (chosenBlock == nullptr && allowVirgin) {
                uint64_t vmask = virginBinMask_ & eligibleMask;
                while (vmask != 0ull && chosenBlock == nullptr) {
                    const uint32_t b = static_cast<uint32_t>(std::countr_zero(vmask));
                    vmask &= (vmask - 1ull);
                    size_t walked = 0u;
                    for (FreeBlock* node = virginBins_[b].head;
                         node != nullptr && walked < kMaxPerBinWalk;
                         node = node->binNext, ++walked) {
                        const UINT64 rStart = node->offset;
                        const UINT64 rSize = node->size;
                        if (rSize < sizeBytes) {
                            continue;
                        }
                        const UINT64 curRem = rStart % mod;
                        const UINT64 delta = (rem >= curRem) ? (rem - curRem) : (mod - (curRem - rem));
                        if (delta > rSize || (rSize - delta) < sizeBytes) {
                            continue;
                        }
                        const UINT64 allocStart = rStart + delta;
                        if (!rangePred(allocStart, sizeBytes)) {
                            if (++rejected >= kMaxFilterRejects) {
                                vmask = 0ull;
                                break;
                            }
                            continue;
                        }
                        chosenBlock = node;
                        chosenStart = allocStart;
                        break;
                    }
                }
            }

            if (chosenBlock == nullptr) {
                return false;
            }
            chosen = freeRanges_.find(chosenBlock->offset);
            if (chosen == freeRanges_.end()) {
                return false;
            }
        }

        const UINT64 rStart = chosen->first;
        const UINT64 rSize = chosen->second.size;
        const UINT64 rSeq = chosen->second.freedSeq;
        const UINT64 allocEnd = chosenStart + sizeBytes;
        const UINT64 rEnd = rStart + rSize;
        const UINT64 leadSize = chosenStart - rStart;
        const UINT64 tailSize = rEnd - allocEnd;
        const UINT64 nextHighWater = (std::max)(highWaterOffset_, allocEnd);
        const UINT64 tailSeq = (allocEnd >= nextHighWater) ? 0ull : rSeq;

        try {
            if (leadSize > 0ull && tailSize > 0ull) {
                auto [tailIt, ok] = freeRanges_.emplace(
                    allocEnd, FreeBlock{allocEnd, tailSize, tailSeq});
                UnlinkBlock(&chosen->second);
                chosen->second.size = leadSize;
                LinkBlock(&chosen->second, /*pushFront=*/true);
                if (ok) {
                    LinkBlock(&tailIt->second, /*pushFront=*/true);
                }
            } else if (leadSize > 0ull) {
                UnlinkBlock(&chosen->second);
                chosen->second.size = leadSize;
                LinkBlock(&chosen->second, /*pushFront=*/true);
            } else if (tailSize > 0ull) {
                auto [tailIt, ok] = freeRanges_.emplace(
                    allocEnd, FreeBlock{allocEnd, tailSize, tailSeq});
                UnlinkBlock(&chosen->second);
                freeRanges_.erase(chosen);
                if (ok) {
                    LinkBlock(&tailIt->second, /*pushFront=*/true);
                }
            } else {
                UnlinkBlock(&chosen->second);
                freeRanges_.erase(chosen);
            }
        } catch (...) {
            return false;
        }
        highWaterOffset_ = nextHighWater;
        freeBytes_ -= sizeBytes;
        outOffset = chosenStart;
        return true;
    }

    std::map<UINT64, FreeBlock> freeRanges_;
    std::array<BinList, kBinCount> recycledBins_{};
    std::array<BinList, kBinCount> virginBins_{};
    uint64_t recycledBinMask_ = 0ull;
    uint64_t virginBinMask_ = 0ull;
    UINT64 totalBytes_ = 0ull;
    UINT64 freeBytes_ = 0ull;
    UINT64 highWaterOffset_ = 0ull;
    UINT64 freeSeq_ = 0ull;
};

struct CardBufferHeapPoolStats {
    UINT64 liveHeapCount = 0ull;
    UINT64 emptyHeapCount = 0ull;
    UINT64 liveHeapBytes = 0ull;
    UINT64 liveAllocatedBytes = 0ull;
    UINT64 geometryBytes = 0ull;
    UINT64 rayTracingBytes = 0ull;
    UINT64 otherBytes = 0ull;
    UINT64 heapsCreated = 0ull;
    UINT64 heapsReleased = 0ull;
    UINT64 placedBuffersCreated = 0ull;
    UINT64 committedFallbacks = 0ull;
    UINT64 tileLeasesActive = 0ull;
};

// Shared 64 MiB D3D12_HEAP_TYPE_DEFAULT (ALLOW_ONLY_BUFFERS) sub-allocator pool:
// - Fullest-heap-first first-fit coalescing allocation on 64 KiB granularity (<= 32 MiB).
// - Serves both CreatePlacedResource buffers (auto-returning via COM SetPrivateDataInterface)
//   and raw TileLease ranges for SparseBuffer UpdateTileMappings.
// - Releases empty heaps back to WDDM automatically, keeping at most 1 spare empty heap.
class CardBufferHeapPool final {
public:
    static constexpr UINT64 kHeapBytes = 64ull * 1024ull * 1024ull;
    static constexpr UINT64 kStepBytes = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES; // 64 KiB
    static constexpr UINT64 kMaxPieceBytes = 32ull * 1024ull * 1024ull;
    static constexpr size_t kMaxSpareEmptyHeaps = 1u;

    struct DevicePool;

    struct HeapBlock {
        uint64_t id = 0ull;
        Microsoft::WRL::ComPtr<ID3D12Heap> heap;
        CoalescingFreeList freeList;
        bool elevatedRequired = false;

        HeapBlock() noexcept = default;
        ~HeapBlock() noexcept
        {
            pool_core::SafeReleaseComOnTeardown(heap);
        }
    };

    class TileLease final {
    public:
        TileLease(
            std::weak_ptr<DevicePool> poolWeak,
            std::shared_ptr<HeapBlock> heapBlock,
            UINT64 offsetBytes,
            UINT64 sizeBytes,
            CardBufferBudgetPool poolKind) noexcept
            : poolWeak_(std::move(poolWeak)),
              heapBlock_(std::move(heapBlock)),
              offsetBytes_(offsetBytes),
              sizeBytes_(sizeBytes),
              poolKind_(poolKind)
        {
            RecordCardSubHeapPieceAlloc(poolKind_, sizeBytes_, budgetWeak_, budgetAccounted_);
        }

        ~TileLease() noexcept;

        TileLease(const TileLease&) = delete;
        TileLease& operator=(const TileLease&) = delete;

        [[nodiscard]] ID3D12Heap* Heap() const noexcept
        {
            return heapBlock_ ? heapBlock_->heap.Get() : nullptr;
        }
        [[nodiscard]] UINT64 OffsetBytes() const noexcept { return offsetBytes_; }
        [[nodiscard]] UINT64 SizeBytes() const noexcept { return sizeBytes_; }
        [[nodiscard]] UINT StartTileInHeap() const noexcept
        {
            return static_cast<UINT>(offsetBytes_ / kStepBytes);
        }
        [[nodiscard]] UINT TileCount() const noexcept
        {
            return static_cast<UINT>(sizeBytes_ / kStepBytes);
        }

    private:
        std::weak_ptr<DevicePool> poolWeak_;
        std::shared_ptr<HeapBlock> heapBlock_;
        UINT64 offsetBytes_ = 0ull;
        UINT64 sizeBytes_ = 0ull;
        CardBufferBudgetPool poolKind_ = CardBufferBudgetPool::Other;
        std::weak_ptr<ScarlettVramBudget> budgetWeak_;
        bool budgetAccounted_ = false;
    };

    struct DevicePool : std::enable_shared_from_this<DevicePool> {
        ID3D12Device* device = nullptr;
        std::mutex mutex;
        std::vector<std::shared_ptr<HeapBlock>> heaps;
        uint64_t nextHeapId = 1ull;
        UINT64 allocatedBytes = 0ull;
        UINT64 geometryBytes = 0ull;
        UINT64 rayTracingBytes = 0ull;
        UINT64 otherBytes = 0ull;
        UINT64 heapsCreated = 0ull;
        UINT64 heapsReleased = 0ull;
        UINT64 placedBuffersCreated = 0ull;
        UINT64 committedFallbacks = 0ull;
        UINT64 tileLeasesActive = 0ull;

        explicit DevicePool(ID3D12Device* dev) noexcept : device(dev) {}

        ~DevicePool() noexcept
        {
            heaps.clear();
        }

        bool AllocateSpan(
            UINT64 alignedBytes,
            CardBufferBudgetPool poolKind,
            bool isTileLease,
            std::shared_ptr<HeapBlock>& outHeap,
            UINT64& outOffset) noexcept
        {
            outHeap.reset();
            outOffset = 0ull;
            if (!device || alignedBytes == 0ull || alignedBytes > kMaxPieceBytes ||
                (alignedBytes % kStepBytes) != 0ull || pool_core::IsProcessShuttingDown()) {
                return false;
            }

            auto tryPickFullestLocked = [&](std::shared_ptr<HeapBlock>& pickedHeap, UINT64& pickedOff) noexcept -> bool {
                size_t bestIdx = heaps.size();
                UINT64 bestFree = UINT64_MAX;
                for (size_t i = 0u; i < heaps.size(); ++i) {
                    const auto& h = heaps[i];
                    if (!h || h->freeList.FreeBytes() < alignedBytes) {
                        continue;
                    }
                    if (h->freeList.FreeBytes() < bestFree) {
                        bestFree = h->freeList.FreeBytes();
                        bestIdx = i;
                    }
                }
                if (bestIdx < heaps.size() &&
                    heaps[bestIdx]->freeList.Allocate(alignedBytes, kStepBytes, pickedOff)) {
                    pickedHeap = heaps[bestIdx];
                    return true;
                }
                // Fullest heap may be fragmented; scan remaining heaps from fullest to emptiest.
                std::vector<size_t> order;
                try {
                    order.reserve(heaps.size());
                    for (size_t i = 0u; i < heaps.size(); ++i) {
                        if (i != bestIdx && heaps[i] && heaps[i]->freeList.FreeBytes() >= alignedBytes) {
                            order.push_back(i);
                        }
                    }
                } catch (...) {
                    return false;
                }
                std::sort(order.begin(), order.end(), [&](size_t a, size_t b) noexcept {
                    return heaps[a]->freeList.FreeBytes() < heaps[b]->freeList.FreeBytes();
                });
                for (const size_t idx : order) {
                    if (heaps[idx]->freeList.Allocate(alignedBytes, kStepBytes, pickedOff)) {
                        pickedHeap = heaps[idx];
                        return true;
                    }
                }
                return false;
            };

            auto noteAllocLocked = [&]() noexcept {
                allocatedBytes += alignedBytes;
                switch (poolKind) {
                case CardBufferBudgetPool::Geometry:
                    geometryBytes += alignedBytes;
                    break;
                case CardBufferBudgetPool::RayTracing:
                    rayTracingBytes += alignedBytes;
                    break;
                case CardBufferBudgetPool::Other:
                default:
                    otherBytes += alignedBytes;
                    break;
                }
                if (isTileLease) {
                    ++tileLeasesActive;
                } else {
                    ++placedBuffersCreated;
                }
            };

            {
                bool elevatePickedHeap = false;
                ID3D12Heap* pickedRawHeap = nullptr;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (tryPickFullestLocked(outHeap, outOffset)) {
                        noteAllocLocked();
                        if (poolKind == CardBufferBudgetPool::RayTracing && outHeap &&
                            !outHeap->elevatedRequired && outHeap->heap) {
                            outHeap->elevatedRequired = true;
                            elevatePickedHeap = true;
                            pickedRawHeap = outHeap->heap.Get();
                        }
                    }
                }
                if (outHeap) {
                    if (elevatePickedHeap && pickedRawHeap) {
                        if (const auto budget = ScarlettVramBudget::GetPrimaryInstance()) {
                            static_cast<void>(budget->ApplyResidencyPriority(
                                device, pickedRawHeap, ResourceBudgetClass::Required));
                        }
                    }
                    return true;
                }
            }

            // Create a new 64 MiB DEFAULT ALLOW_ONLY_BUFFERS heap outside lock.
            D3D12_HEAP_DESC heapDesc{};
            heapDesc.SizeInBytes = kHeapBytes;
            heapDesc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
            heapDesc.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
            heapDesc.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
            heapDesc.Properties.CreationNodeMask = 1u;
            heapDesc.Properties.VisibleNodeMask = 1u;
            heapDesc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
            heapDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;

            Microsoft::WRL::ComPtr<ID3D12Heap> newD3dHeap;
            if (FAILED(device->CreateHeap(&heapDesc, IID_PPV_ARGS(newD3dHeap.GetAddressOf()))) || !newD3dHeap) {
                return false;
            }
            const auto resClass = ResidencyClassForCardPool(poolKind);
            if (const auto budget = ScarlettVramBudget::GetPrimaryInstance()) {
                static_cast<void>(budget->TagSubHeap(
                    newD3dHeap.Get(), PhysicalMemoryPlace::Card, kHeapBytes, ConsumerForCardPool(poolKind)));
                static_cast<void>(budget->ApplyResidencyPriority(device, newD3dHeap.Get(), resClass));
            }
            auto newBlock = std::make_shared<HeapBlock>();
            newBlock->heap = std::move(newD3dHeap);
            newBlock->freeList.Reset(kHeapBytes);
            newBlock->elevatedRequired = (poolKind == CardBufferBudgetPool::RayTracing);

            std::shared_ptr<HeapBlock> discardUnused;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (tryPickFullestLocked(outHeap, outOffset)) {
                    noteAllocLocked();
                    size_t emptyCount = 0u;
                    for (const auto& h : heaps) {
                        if (h && h->freeList.IsEmpty()) ++emptyCount;
                    }
                    if (emptyCount < kMaxSpareEmptyHeaps) {
                        newBlock->id = nextHeapId++;
                        try {
                            heaps.push_back(std::move(newBlock));
                            ++heapsCreated;
                        } catch (...) {
                            discardUnused = std::move(newBlock);
                        }
                    } else {
                        discardUnused = std::move(newBlock);
                    }
                    return true;
                }
                if (!newBlock->freeList.Allocate(alignedBytes, kStepBytes, outOffset)) {
                    discardUnused = std::move(newBlock);
                    return false;
                }
                newBlock->id = nextHeapId++;
                try {
                    heaps.push_back(newBlock);
                    ++heapsCreated;
                } catch (...) {
                    newBlock->freeList.Free(outOffset, alignedBytes);
                    discardUnused = std::move(newBlock);
                    return false;
                }
                outHeap = std::move(newBlock);
                noteAllocLocked();
            }
            discardUnused.reset();
            return true;
        }

        void FreeSpan(
            const std::shared_ptr<HeapBlock>& heapBlock,
            UINT64 offsetBytes,
            UINT64 sizeBytes,
            CardBufferBudgetPool poolKind,
            bool isTileLease) noexcept
        {
            if (!heapBlock || sizeBytes == 0ull || pool_core::IsProcessShuttingDown()) {
                return;
            }
            std::vector<std::shared_ptr<HeapBlock>> toRelease;
            {
                std::lock_guard<std::mutex> lock(mutex);
                heapBlock->freeList.Free(offsetBytes, sizeBytes);
                allocatedBytes = (allocatedBytes >= sizeBytes) ? (allocatedBytes - sizeBytes) : 0ull;
                switch (poolKind) {
                case CardBufferBudgetPool::Geometry:
                    geometryBytes = (geometryBytes >= sizeBytes) ? (geometryBytes - sizeBytes) : 0ull;
                    break;
                case CardBufferBudgetPool::RayTracing:
                    rayTracingBytes = (rayTracingBytes >= sizeBytes) ? (rayTracingBytes - sizeBytes) : 0ull;
                    break;
                case CardBufferBudgetPool::Other:
                default:
                    otherBytes = (otherBytes >= sizeBytes) ? (otherBytes - sizeBytes) : 0ull;
                    break;
                }
                if (isTileLease && tileLeasesActive > 0ull) {
                    --tileLeasesActive;
                }
                CollectExcessEmptyHeapsLocked(kMaxSpareEmptyHeaps, toRelease);
            }
            toRelease.clear();
        }

        UINT64 TrimEmptyHeaps(size_t keepSpare) noexcept
        {
            if (pool_core::IsProcessShuttingDown()) {
                return 0ull;
            }
            std::vector<std::shared_ptr<HeapBlock>> toRelease;
            {
                std::lock_guard<std::mutex> lock(mutex);
                CollectExcessEmptyHeapsLocked(keepSpare, toRelease);
            }
            const UINT64 releasedBytes = static_cast<UINT64>(toRelease.size()) * kHeapBytes;
            toRelease.clear();
            return releasedBytes;
        }

        void AccumulateStats(CardBufferHeapPoolStats& out) noexcept
        {
            std::lock_guard<std::mutex> lock(mutex);
            out.liveHeapCount += static_cast<UINT64>(heaps.size());
            out.liveHeapBytes += static_cast<UINT64>(heaps.size()) * kHeapBytes;
            for (const auto& h : heaps) {
                if (h && h->freeList.IsEmpty()) {
                    ++out.emptyHeapCount;
                }
            }
            out.liveAllocatedBytes += allocatedBytes;
            out.geometryBytes += geometryBytes;
            out.rayTracingBytes += rayTracingBytes;
            out.otherBytes += otherBytes;
            out.heapsCreated += heapsCreated;
            out.heapsReleased += heapsReleased;
            out.placedBuffersCreated += placedBuffersCreated;
            out.committedFallbacks += committedFallbacks;
            out.tileLeasesActive += tileLeasesActive;
        }

    private:
        void CollectExcessEmptyHeapsLocked(
            size_t keepSpare, std::vector<std::shared_ptr<HeapBlock>>& outRelease) noexcept
        {
            size_t emptySeen = 0u;
            for (auto it = heaps.begin(); it != heaps.end();) {
                if (*it && (*it)->freeList.IsEmpty()) {
                    ++emptySeen;
                    if (emptySeen > keepSpare) {
                        try {
                            outRelease.push_back(std::move(*it));
                        } catch (...) {
                        }
                        it = heaps.erase(it);
                        ++heapsReleased;
                        continue;
                    }
                }
                ++it;
            }
        }
    };

    static CardBufferHeapPool& Instance() noexcept
    {
        static auto* s_inst = new CardBufferHeapPool();
        return *s_inst;
    }

    std::shared_ptr<TileLease> AcquireTiles(
        ID3D12Device* device,
        UINT64 bytes,
        CardBufferBudgetPool poolKind) noexcept
    {
        if (!device || bytes == 0ull || pool_core::IsProcessShuttingDown()) {
            return nullptr;
        }
        const UINT64 alignedBytes = AlignUpU64(bytes, kStepBytes);
        if (alignedBytes > kMaxPieceBytes) {
            return nullptr;
        }
        auto pool = GetOrCreateDevicePool(device);
        if (!pool) {
            return nullptr;
        }
        std::shared_ptr<HeapBlock> heapBlock;
        UINT64 offset = 0ull;
        if (!pool->AllocateSpan(alignedBytes, poolKind, /*isTileLease=*/true, heapBlock, offset)) {
            return nullptr;
        }
        try {
            return std::make_shared<TileLease>(pool, std::move(heapBlock), offset, alignedBytes, poolKind);
        } catch (...) {
            pool->FreeSpan(heapBlock, offset, alignedBytes, poolKind, /*isTileLease=*/true);
            return nullptr;
        }
    }

    HRESULT CreatePlacedBuffer(
        ID3D12Device* device,
        UINT64 requestedBytes,
        D3D12_RESOURCE_FLAGS flags,
        D3D12_RESOURCE_STATES initialState,
        CardBufferBudgetPool poolKind,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outResource,
        bool* outUsedPlaced = nullptr) noexcept
    {
        outResource.Reset();
        if (outUsedPlaced) *outUsedPlaced = false;
        if (!device || requestedBytes == 0ull) {
            return E_INVALIDARG;
        }

        const UINT64 width = (std::max)(requestedBytes, 256ull);
        const UINT64 alignedBytes = AlignUpU64(width, kStepBytes);

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        desc.Width = width;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count = 1u;
        desc.SampleDesc.Quality = 0u;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = flags;

        auto pool = GetOrCreateDevicePool(device);
        if (pool && alignedBytes <= kMaxPieceBytes) {
            std::shared_ptr<HeapBlock> heapBlock;
            UINT64 offset = 0ull;
            if (pool->AllocateSpan(alignedBytes, poolKind, /*isTileLease=*/false, heapBlock, offset)) {
                Microsoft::WRL::ComPtr<ID3D12Resource> created;
                const HRESULT hr = device->CreatePlacedResource(
                    heapBlock->heap.Get(),
                    offset,
                    &desc,
                    initialState,
                    nullptr,
                    IID_PPV_ARGS(created.GetAddressOf()));
                if (SUCCEEDED(hr) && created) {
                    Microsoft::WRL::ComPtr<PlacedPieceTag> tag;
                    tag.Attach(new (std::nothrow) PlacedPieceTag(
                        pool, heapBlock, offset, alignedBytes, poolKind));
                    if (tag && SUCCEEDED(created->SetPrivateDataInterface(kPlacedPieceTagGuid, tag.Get()))) {
                        tag->MarkAttached();
                        outResource = std::move(created);
                        if (outUsedPlaced) *outUsedPlaced = true;
                        return S_OK;
                    }
                    created.Reset();
                }
                pool->FreeSpan(heapBlock, offset, alignedBytes, poolKind, /*isTileLease=*/false);
            }
        }

        // Fallback for oversized buffers (> 32 MiB) or heap exhaustion.
        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
        heapProps.CreationNodeMask = 1u;
        heapProps.VisibleNodeMask = 1u;
        desc.Alignment = 0ull;
        Microsoft::WRL::ComPtr<ID3D12Resource> committed;
        const HRESULT hr = device->CreateCommittedResource(
            &heapProps,
            D3D12_HEAP_FLAG_NONE,
            &desc,
            initialState,
            nullptr,
            IID_PPV_ARGS(committed.GetAddressOf()));
        if (FAILED(hr) || !committed) {
            return FAILED(hr) ? hr : E_OUTOFMEMORY;
        }
        if (pool) {
            std::lock_guard<std::mutex> lock(pool->mutex);
            ++pool->committedFallbacks;
        }
        if (const auto budget = ScarlettVramBudget::GetPrimaryInstance()) {
            static_cast<void>(budget->TagCommittedResource(
                device, committed.Get(), heapProps, ToPhysicalMemoryPool(poolKind),
                alignedBytes, ConsumerForCardPool(poolKind)));
            static_cast<void>(budget->ApplyResidencyPriority(
                device, committed.Get(), ResidencyClassForCardPool(poolKind)));
        }
        outResource = std::move(committed);
        return S_OK;
    }

    UINT64 TrimEmptyHeaps(ID3D12Device* device, size_t keepSpare = kMaxSpareEmptyHeaps) noexcept
    {
        if (pool_core::IsProcessShuttingDown()) {
            return 0ull;
        }
        std::vector<std::shared_ptr<DevicePool>> pools;
        {
            std::lock_guard<std::mutex> lock(registryMutex_);
            if (device) {
                const auto it = pools_.find(device);
                if (it != pools_.end() && it->second) {
                    pools.push_back(it->second);
                }
            } else {
                for (const auto& [dev, p] : pools_) {
                    (void)dev;
                    if (p) pools.push_back(p);
                }
            }
        }
        UINT64 released = 0ull;
        for (const auto& p : pools) {
            released += p->TrimEmptyHeaps(keepSpare);
        }
        return released;
    }

    void ReleaseForDevice(ID3D12Device* device) noexcept
    {
        if (!device || pool_core::IsProcessShuttingDown()) {
            return;
        }
        std::shared_ptr<DevicePool> removed;
        {
            std::lock_guard<std::mutex> lock(registryMutex_);
            const auto it = pools_.find(device);
            if (it != pools_.end()) {
                removed = std::move(it->second);
                pools_.erase(it);
            }
        }
        if (removed) {
            static_cast<void>(removed->TrimEmptyHeaps(0u));
            removed.reset();
        }
    }

    CardBufferHeapPoolStats SnapshotStats(ID3D12Device* device = nullptr) noexcept
    {
        CardBufferHeapPoolStats stats{};
        std::vector<std::shared_ptr<DevicePool>> pools;
        {
            std::lock_guard<std::mutex> lock(registryMutex_);
            if (device) {
                const auto it = pools_.find(device);
                if (it != pools_.end() && it->second) pools.push_back(it->second);
            } else {
                for (const auto& [dev, p] : pools_) {
                    (void)dev;
                    if (p) pools.push_back(p);
                }
            }
        }
        for (const auto& p : pools) {
            p->AccumulateStats(stats);
        }
        return stats;
    }

private:
    static constexpr GUID kPlacedPieceTagGuid{
        0x79b21e4au, 0x3c11u, 0x4a5du,
        {0x91u, 0x2cu, 0x62u, 0x0au, 0x19u, 0x5bu, 0x87u, 0xd4u}};

    class PlacedPieceTag final : public pool_core::RefCountedIUnknownBase<PlacedPieceTag> {
    public:
        PlacedPieceTag(
            std::weak_ptr<DevicePool> poolWeak,
            std::shared_ptr<HeapBlock> heapBlock,
            UINT64 offsetBytes,
            UINT64 sizeBytes,
            CardBufferBudgetPool poolKind) noexcept
            : poolWeak_(std::move(poolWeak)),
              heapBlock_(std::move(heapBlock)),
              offsetBytes_(offsetBytes),
              sizeBytes_(sizeBytes),
              poolKind_(poolKind)
        {
        }

        void MarkAttached() noexcept
        {
            attached_ = true;
            RecordCardSubHeapPieceAlloc(poolKind_, sizeBytes_, budgetWeak_, budgetAccounted_);
        }

    private:
        friend class pool_core::RefCountedIUnknownBase<PlacedPieceTag>;
        ~PlacedPieceTag() noexcept
        {
            if (!attached_ || pool_core::IsProcessShuttingDown()) {
                return;
            }
            RecordCardSubHeapPieceFree(poolKind_, sizeBytes_, budgetWeak_, budgetAccounted_);
            if (const auto pool = poolWeak_.lock()) {
                pool->FreeSpan(heapBlock_, offsetBytes_, sizeBytes_, poolKind_, /*isTileLease=*/false);
            }
        }

        std::weak_ptr<DevicePool> poolWeak_;
        std::shared_ptr<HeapBlock> heapBlock_;
        UINT64 offsetBytes_ = 0ull;
        UINT64 sizeBytes_ = 0ull;
        CardBufferBudgetPool poolKind_ = CardBufferBudgetPool::Other;
        std::weak_ptr<ScarlettVramBudget> budgetWeak_;
        bool budgetAccounted_ = false;
        bool attached_ = false;
    };

    std::shared_ptr<DevicePool> GetOrCreateDevicePool(ID3D12Device* device) noexcept
    {
        std::lock_guard<std::mutex> lock(registryMutex_);
        const auto it = pools_.find(device);
        if (it != pools_.end()) {
            return it->second;
        }
        try {
            auto created = std::make_shared<DevicePool>(device);
            pools_.emplace(device, created);
            return created;
        } catch (...) {
            return nullptr;
        }
    }

    std::mutex registryMutex_;
    std::unordered_map<ID3D12Device*, std::shared_ptr<DevicePool>> pools_;
};

inline CardBufferHeapPool::TileLease::~TileLease() noexcept
{
    if (pool_core::IsProcessShuttingDown()) {
        return;
    }
    RecordCardSubHeapPieceFree(poolKind_, sizeBytes_, budgetWeak_, budgetAccounted_);
    if (const auto pool = poolWeak_.lock()) {
        pool->FreeSpan(heapBlock_, offsetBytes_, sizeBytes_, poolKind_, /*isTileLease=*/true);
    }
}

struct SparseCopyQueueStats {
    UINT64 tileUnmapOps = 0ull;
    UINT64 copyBatchesSubmitted = 0ull;
    UINT64 uploadRingBytes = 0ull;
    UINT64 deferredUnmapsPending = 0ull;
    UINT64 immediateRemapConsumerWaits = 0ull;
    UINT64 coalescedCopyOps = 0ull;
};

// Shared per-device D3D12_COMMAND_LIST_TYPE_COPY queue executing chronologically
// ordered UpdateTileMappings (map + consumer-fence-gated NULL unmap) and rolling
// 32 MiB UPLOAD ring CopyBufferRegion batches, ordered ahead of title Graphics/Compute
// queues via UmaAuxiliaryQueueWaitRegistry (C04 + P06).
class SparseCopyQueue final {
public:
    static constexpr UINT64 kUploadRingBytes = 32ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxRingSliceBytes = 8ull * 1024ull * 1024ull;
    static constexpr size_t kCmdSlotCount = 4u;
    static constexpr size_t kAutoFlushCopyThreshold = 4096u;
    static constexpr ULONGLONG kIdleRingTrimMs = 5000ull;
    static constexpr DWORD kFenceWaitTimeoutMs = 5000u;

#if defined(BOXPCXS_TEST_FAULT_INJECTION)
    // Thread-local fault injection leaves all native mapping and copy work intact.
    static void FailNextSignalForTest(HRESULT hr) noexcept
    {
        nextSignalFailureForTest_ = hr;
    }

    static void FailNextUnmapEnqueueForTest() noexcept
    {
        failNextUnmapEnqueueForTest_ = true;
    }
#endif

    struct PendingTileMap {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::shared_ptr<CardBufferHeapPool::TileLease> tiles;
        UINT startTile = 0u;
    };

    struct PendingTileUnmap {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::shared_ptr<CardBufferHeapPool::TileLease> retiredTiles;
        UINT startTile = 0u;
        UINT tileCount = 0u;
        std::vector<uma_upload::ConsumerQueueFencePoint> waitFences;
        bool emitted = false;
    };

    struct DeferredTileUnmap {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::shared_ptr<CardBufferHeapPool::TileLease> retiredTiles;
        UINT startTile = 0u;
        UINT tileCount = 0u;
        std::vector<uma_upload::ConsumerQueueFencePoint> consumerFences;
        uma_upload::ConsumerFenceSnapshotStatus consumerSnapshotStatus =
            uma_upload::ConsumerFenceSnapshotStatus::Failed;
    };

    // A slice can be withdrawn while its CPU writer or pending copy still owns
    // the arena bytes. Native slots take the same use before Execute and retain
    // it through their existing completion and failed-Signal recovery path.
    struct StagedRangeUse final {};

    struct StagingWriteGuard final {
        SRWLOCK* lock = nullptr;
        std::byte* mappedPtr = nullptr;
        Microsoft::WRL::ComPtr<ID3D12Resource> ownedUpload;

        StagingWriteGuard() noexcept = default;
        ~StagingWriteGuard() noexcept { Release(); }
        StagingWriteGuard(const StagingWriteGuard&) = delete;
        StagingWriteGuard& operator=(const StagingWriteGuard&) = delete;
        StagingWriteGuard(StagingWriteGuard&& o) noexcept
            : lock(std::exchange(o.lock, nullptr)),
              mappedPtr(std::exchange(o.mappedPtr, nullptr)),
              ownedUpload(std::move(o.ownedUpload))
        {
        }
        StagingWriteGuard& operator=(StagingWriteGuard&& o) noexcept
        {
            if (this != &o) {
                Release();
                lock = std::exchange(o.lock, nullptr);
                mappedPtr = std::exchange(o.mappedPtr, nullptr);
                ownedUpload = std::move(o.ownedUpload);
            }
            return *this;
        }

        void Release() noexcept
        {
            if (lock) {
                ReleaseSRWLockShared(lock);
                lock = nullptr;
            }
            mappedPtr = nullptr;
            ownedUpload.Reset();
        }
    };

    explicit SparseCopyQueue(ID3D12Device* device) noexcept : device_(device) {}

    ~SparseCopyQueue() noexcept
    {
        SrwExclusiveGuard stagingGuard(stagingCopyLock_);
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (FAILED(ShutdownLocked(kFenceWaitTimeoutMs))) {
            QuarantineLocked();
        }
    }

    bool Initialize() noexcept
    {
        if (!device_ || pool_core::IsProcessShuttingDown()) {
            return false;
        }
        SrwExclusiveGuard stagingGuard(stagingCopyLock_);
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (initialized_) {
            return !closing_;
        }
        // The final owner must be able to preserve all GPU references even under OOM.
        shutdownKeepAlive_.reset(new (std::nothrow) ShutdownKeepAlive);
        if (!shutdownKeepAlive_) {
            return false;
        }
        D3D12_COMMAND_QUEUE_DESC qDesc{};
        qDesc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        qDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        qDesc.NodeMask = 1u;
        if (FAILED(device_->CreateCommandQueue(&qDesc, IID_PPV_ARGS(copyQueue_.ReleaseAndGetAddressOf()))) ||
            !copyQueue_) {
            return false;
        }
        if (FAILED(device_->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(copyFence_.ReleaseAndGetAddressOf()))) ||
            !copyFence_) {
            copyQueue_.Reset();
            return false;
        }
        for (auto& slot : cmdSlots_) {
            if (FAILED(device_->CreateCommandAllocator(
                    D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(slot.alloc.ReleaseAndGetAddressOf()))) ||
                !slot.alloc) {
                ResetLocked();
                return false;
            }
            if (FAILED(device_->CreateCommandList(
                    0u, D3D12_COMMAND_LIST_TYPE_COPY, slot.alloc.Get(), nullptr,
                    IID_PPV_ARGS(slot.list.ReleaseAndGetAddressOf()))) ||
                !slot.list) {
                ResetLocked();
                return false;
            }
            static_cast<void>(slot.list->Close());
            slot.fenceValue = 0ull;
        }
        initialized_ = true;
        return true;
    }

    bool QueueTileMap(
        const Microsoft::WRL::ComPtr<ID3D12Resource>& resource,
        UINT startTile,
        const std::shared_ptr<CardBufferHeapPool::TileLease>& tiles) noexcept
    {
        if (!resource || !tiles || tiles->TileCount() == 0u || pool_core::IsProcessShuttingDown()) {
            return false;
        }
        const UINT64 mapBegin = startTile;
        const UINT64 mapEnd = mapBegin + static_cast<UINT64>(tiles->TileCount());
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (!initialized_ || closing_ || FAILED(publication_.FailureLocked())) {
            return false;
        }

        // An earlier deferred unmap that overlaps a remap must publish first,
        // retaining both the old lease and the consumer fences across enqueue failure.
        const std::vector<uma_upload::ConsumerQueueFencePoint> noFences;
        size_t write = 0u;
        bool blocked = false;
        for (size_t i = 0u; i < deferredUnmaps_.size(); ++i) {
            auto& deferred = deferredUnmaps_[i];
            const UINT64 end = static_cast<UINT64>(deferred.startTile) + deferred.tileCount;
            const bool overlaps = deferred.resource.Get() == resource.Get() &&
                deferred.startTile < mapEnd && mapBegin < end;
            if (overlaps && !blocked &&
                deferred.consumerSnapshotStatus == uma_upload::ConsumerFenceSnapshotStatus::Complete &&
                AppendPendingUnmapLocked(
                    deferred.resource, deferred.startTile, deferred.tileCount, deferred.retiredTiles,
                    uma_upload::AreConsumerQueueFencesCompleted(deferred.consumerFences) ?
                        noFences : deferred.consumerFences)) {
                continue;
            }
            blocked |= overlaps;
            if (write != i) deferredUnmaps_[write] = std::move(deferred);
            ++write;
        }
        deferredUnmaps_.resize(write);
        if (blocked) return false;

        const size_t mapIndex = pendingMaps_.size();
        try {
            pendingMaps_.push_back(PendingTileMap{resource, tiles, startTile});
            pendingOps_.push_back(PendingOp{PendingOp::Kind::TileMap, mapIndex});
        } catch (...) {
            pendingMaps_.resize(mapIndex);
            return false;
        }
        publication_.MarkOutstandingLocked();
        return true;
    }

    // The caller retains its lease until the queue has accepted responsibility
    // for waiting on existing consumers and completing the native NULL mapping.
    bool QueueTileUnmap(
        const Microsoft::WRL::ComPtr<ID3D12Resource>& resource,
        UINT startTile,
        UINT tileCount,
        const std::shared_ptr<CardBufferHeapPool::TileLease>& retiredTiles) noexcept
    {
        if (!resource || tileCount == 0u || pool_core::IsProcessShuttingDown()) {
            return false;
        }
        std::vector<uma_upload::ConsumerQueueFencePoint> consumerFences;
        const auto consumerSnapshotStatus =
            uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance()
                .TryCollectActiveConsumerQueueFences(device_, consumerFences);

        std::lock_guard<std::mutex> lock(queueMutex_);
        if (!initialized_ || closing_) {
            return false;
        }
        // A Failed snapshot may hide pending consumers and retains the
        // deferred dependency. Complete and Empty (no provider registered,
        // hence no consumer fence source) prove readiness from their fences.
        if (consumerSnapshotStatus != uma_upload::ConsumerFenceSnapshotStatus::Failed &&
            uma_upload::AreConsumerQueueFencesCompleted(consumerFences)) {
            return AppendPendingUnmapLocked(resource, startTile, tileCount, retiredTiles, {});
        }
        try {
#if defined(BOXPCXS_TEST_FAULT_INJECTION)
            if (std::exchange(failNextUnmapEnqueueForTest_, false)) throw std::bad_alloc{};
#endif
            deferredUnmaps_.push_back(DeferredTileUnmap{
                resource, retiredTiles, startTile, tileCount, std::move(consumerFences),
                consumerSnapshotStatus});
        } catch (...) {
            return false;
        }
        return true;
    }

    // Reserves a staging buffer slice and appends a pending CopyBufferRegion to dstResource.
    // Caller writes exact `copyBytes` into `outGuard.mappedPtr` while holding shared SRW lock
    // (100% parallel across recording workers), then lets outGuard destruct before returning.
    // Lock order is strictly stagingCopyLock_ -> queueMutex_ (deadlock-free by construction).
    bool BeginStagedCopy(
        const Microsoft::WRL::ComPtr<ID3D12Resource>& dstResource,
        UINT64 dstOffset,
        UINT64 copyBytes,
        StagingWriteGuard& outGuard,
        const std::shared_ptr<StagedRangeUse>& rangeUse = {}) noexcept
    {
        outGuard.Release();
        if (!dstResource || copyBytes == 0ull || !initialized_ || pool_core::IsProcessShuttingDown()) {
            return false;
        }

        // Large single upload (> 8 MiB): dedicated one-shot UPLOAD buffer, fence-retired on batch completion.
        if (copyBytes > kMaxRingSliceBytes) {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_UPLOAD;
            hp.CreationNodeMask = 1u;
            hp.VisibleNodeMask = 1u;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rd.Width = AlignUpU64(copyBytes, 256ull);
            rd.Height = 1u;
            rd.DepthOrArraySize = 1u;
            rd.MipLevels = 1u;
            rd.SampleDesc.Count = 1u;
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            Microsoft::WRL::ComPtr<ID3D12Resource> ownBuf;
            if (FAILED(device_->CreateCommittedResource(
                    &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
                    nullptr, IID_PPV_ARGS(ownBuf.GetAddressOf()))) || !ownBuf) {
                return false;
            }
            if (const auto budget = ScarlettVramBudget::GetPrimaryInstance()) {
                static_cast<void>(budget->TagCommittedResource(
                    device_, ownBuf.Get(), hp, PhysicalMemoryPool::Upload,
                    rd.Width, PhysicalBackingConsumer::Staging));
                static_cast<void>(budget->ApplyResidencyPriority(
                    device_, ownBuf.Get(), ResourceBudgetClass::Cache));
            }
            void* mapped = nullptr;
            constexpr D3D12_RANGE kReadNone{0u, 0u};
            if (FAILED(ownBuf->Map(0u, &kReadNone, &mapped)) || !mapped) {
                return false;
            }
            AcquireSRWLockShared(&stagingCopyLock_);
            {
                std::lock_guard<std::mutex> lock(queueMutex_);
                if (!initialized_ || closing_ || FAILED(publication_.FailureLocked())) {
                    ReleaseSRWLockShared(&stagingCopyLock_);
                    return false;
                }
                const size_t prevCopyCount = pendingCopies_.size();
                try {
                    const size_t copyIdx = pendingCopies_.size();
                    pendingCopies_.push_back(PendingCopy{
                        dstResource, dstOffset, ownBuf, 0ull, copyBytes, 0ull, rangeUse});
                    pendingOps_.push_back(PendingOp{PendingOp::Kind::Copy, copyIdx});
                    publication_.MarkOutstandingLocked();
                    lastUploadActivityMs_ = ::GetTickCount64();
                } catch (...) {
                    pendingCopies_.resize(prevCopyCount);
                    ReleaseSRWLockShared(&stagingCopyLock_);
                    return false;
                }
            }
            outGuard.lock = &stagingCopyLock_;
            outGuard.mappedPtr = static_cast<std::byte*>(mapped);
            outGuard.ownedUpload = std::move(ownBuf);
            return true;
        }

        const UINT64 sliceAlignBytes = AlignUpU64(copyBytes, 16ull);
        for (int attempt = 0; attempt < 4; ++attempt) {
            AcquireSRWLockShared(&stagingCopyLock_);
            bool needFlush = false;
            {
                std::lock_guard<std::mutex> lock(queueMutex_);
                if (!initialized_ || closing_ ||
                    FAILED(publication_.FailureLocked()) || !EnsureUploadRingLocked()) {
                    ReleaseSRWLockShared(&stagingCopyLock_);
                    return false;
                }
                ReclaimCompletedLocked();
                const UINT64 curMod = writtenMonotonic_ % kUploadRingBytes;
                const UINT64 pad = (curMod + sliceAlignBytes > kUploadRingBytes)
                    ? (kUploadRingBytes - curMod)
                    : 0ull;
                const UINT64 need = pad + sliceAlignBytes;
                const UINT64 inUse = writtenMonotonic_ - retiredMonotonic_;
                if (inUse + need <= kUploadRingBytes &&
                    pendingCopies_.size() < kAutoFlushCopyThreshold) {
                    const UINT64 sliceOffset = (writtenMonotonic_ + pad) % kUploadRingBytes;
                    writtenMonotonic_ += need;
                    const size_t prevCopyCount = pendingCopies_.size();
                    try {
                        const size_t copyIdx = pendingCopies_.size();
                        pendingCopies_.push_back(PendingCopy{
                            dstResource, dstOffset, uploadRing_, sliceOffset, copyBytes, writtenMonotonic_, rangeUse});
                        pendingOps_.push_back(PendingOp{PendingOp::Kind::Copy, copyIdx});
                        publication_.MarkOutstandingLocked();
                        lastUploadActivityMs_ = ::GetTickCount64();
                    } catch (...) {
                        pendingCopies_.resize(prevCopyCount);
                        writtenMonotonic_ -= need;
                        ReleaseSRWLockShared(&stagingCopyLock_);
                        return false;
                    }
                    outGuard.lock = &stagingCopyLock_;
                    outGuard.mappedPtr = uploadRingMapped_ + sliceOffset;
                    return true;
                }
                needFlush = true;
            }
            ReleaseSRWLockShared(&stagingCopyLock_);

            if (needFlush) {
                AcquireSRWLockExclusive(&stagingCopyLock_);
                {
                    std::lock_guard<std::mutex> lock(queueMutex_);
                    if (FAILED(SubmitBatchLocked())) {
                        ReleaseSRWLockExclusive(&stagingCopyLock_);
                        return false;
                    }
                    ReclaimCompletedLocked();
                    const UINT64 curMod = writtenMonotonic_ % kUploadRingBytes;
                    const UINT64 pad = (curMod + sliceAlignBytes > kUploadRingBytes)
                        ? (kUploadRingBytes - curMod)
                        : 0ull;
                    const UINT64 need = pad + sliceAlignBytes;
                    while ((writtenMonotonic_ - retiredMonotonic_) + need > kUploadRingBytes &&
                           !inFlightBatches_.empty()) {
                        const UINT64 waitFence = inFlightBatches_.front().fenceValue;
                        if (FAILED(WaitForFenceLocked(waitFence))) {
                            ReleaseSRWLockExclusive(&stagingCopyLock_);
                            return false;
                        }
                        ReclaimCompletedLocked();
                    }
                }
                ReleaseSRWLockExclusive(&stagingCopyLock_);
            }
        }
        return false;
    }

private:
    // Filtered counterpart of the private FlushAndQueueGpuWait below;
    // production access is through the friend SparseCopyQueueRegistry.
    HRESULT FlushAndQueueGpuWaitFiltered(
        ID3D12CommandQueue* consumerQueue,
        const uma_upload::ConsumerResourceWaitFilter* filter) noexcept
    {
        if (!initialized_ || pool_core::IsProcessShuttingDown()) {
            return S_OK;
        }
        auto& waitReg = uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance();
        if (!filter || !filter->CanNarrowToResources()) {
            bool hasPendingOrUncompleted = false;
            {
                SrwSharedGuard guard(stagingCopyLock_);
                if (!initialized_) return S_OK;
                UINT64 idleTarget = 0ull;
                if (closing_) {
                    hasPendingOrUncompleted = true;
                } else if (publication_.TryReadIdleFence(idleTarget)) {
                    if (idleTarget > 0ull && consumerQueue && consumerQueue != copyQueue_.Get() && copyFence_) {
                        const UINT64 completed = copyFence_->GetCompletedValue();
                        hasPendingOrUncompleted = (completed != UINT64_MAX && completed < idleTarget);
                    }
                } else {
                    hasPendingOrUncompleted = true;
                }
            }
            const HRESULT hr = FlushAndQueueGpuWait(consumerQueue);
            if (hasPendingOrUncompleted) {
                waitReg.NoteTailFallbackWait();
            }
            return hr;
        }

        // Fast shared-lock idle / already-completed check avoids exclusive lock
        // acquisition on every consumer ExecuteCommandLists when no sparse ops are pending.
        {
            SrwSharedGuard guard(stagingCopyLock_);
            UINT64 idleTarget = 0ull;
            if (!initialized_) return S_OK;
            if (!closing_ && publication_.TryReadIdleFence(idleTarget)) {
                if (idleTarget == 0ull || !consumerQueue || consumerQueue == copyQueue_.Get() || !copyFence_) {
                    return S_OK;
                }
                const UINT64 c = copyFence_->GetCompletedValue();
                if (c == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
                if (c >= idleTarget) return S_OK;
            }
        }

        Microsoft::WRL::ComPtr<ID3D12Fence> waitFence;
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> ownQueue;
        ID3D12Device* dev = nullptr;
        UINT64 neededFence = 0ull;
        UINT64 signaledTail = 0ull;
        UINT64 completed = 0ull;
        bool failClosed = false;
        bool hasUncompleted = false;
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 8u> matched{};
        size_t matchedCount = 0u;
        {
            SrwExclusiveGuard stagingGuard(stagingCopyLock_);
            if (!initialized_) return S_OK;
            std::lock_guard<std::mutex> lock(queueMutex_);
            ReclaimCompletedLocked();
            if (closing_ || FAILED(publication_.FailureLocked())) {
                const HRESULT hr = SubmitBatchLocked();
                const UINT64 tail = signaledFenceValue_.load(std::memory_order_relaxed);
                if (FAILED(hr)) {
                    waitReg.NoteTailFallbackWait();
                    return hr;
                }
                if (tail > 0ull && copyFence_ && consumerQueue && consumerQueue != copyQueue_.Get()) {
                    const UINT64 c = copyFence_->GetCompletedValue();
                    if (c == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
                    if (c < tail) waitReg.NoteTailFallbackWait();
                }
                return QueueConsumerWaitLocked(consumerQueue, tail);
            }

            bool matchesPending = false;
            for (const auto& op : pendingMaps_) {
                if (!op.resource || filter->Contains(op.resource.Get())) {
                    matchesPending = true;
                    break;
                }
            }
            if (!matchesPending) {
                for (const auto& op : pendingUnmaps_) {
                    if (!op.resource || filter->Contains(op.resource.Get())) {
                        matchesPending = true;
                        break;
                    }
                }
            }
            if (!matchesPending) {
                for (const auto& cp : pendingCopies_) {
                    if (!cp.dstResource || !cp.srcResource ||
                        filter->Contains(cp.dstResource.Get()) ||
                        filter->Contains(cp.srcResource.Get())) {
                        matchesPending = true;
                        break;
                    }
                }
            }
            if (!matchesPending) {
                for (const auto& d : deferredUnmaps_) {
                    if (uma_upload::AreConsumerQueueFencesCompleted(d.consumerFences) &&
                        (!d.resource || filter->Contains(d.resource.Get()))) {
                        matchesPending = true;
                        break;
                    }
                }
            }
            if (matchesPending) {
                const HRESULT hr = SubmitBatchLocked();
                if (FAILED(hr)) {
                    waitReg.NoteTailFallbackWait();
                    return hr;
                }
            }

            signaledTail = signaledFenceValue_.load(std::memory_order_acquire);
            if (!copyFence_ || signaledTail == 0ull || !consumerQueue || consumerQueue == copyQueue_.Get()) {
                return S_OK;
            }
            completed = copyFence_->GetCompletedValue();
            if (completed == UINT64_MAX) {
                return DXGI_ERROR_DEVICE_REMOVED;
            }
            if (completed >= signaledTail) {
                return S_OK;
            }
            hasUncompleted = true;
            waitFence = copyFence_;
            ownQueue = copyQueue_;
            dev = device_;

            UINT64 maxSlotFence = 0ull;
            for (const auto& slot : cmdSlots_) {
                if (slot.fenceValue == 0ull) continue;
                maxSlotFence = (std::max)(maxSlotFence, slot.fenceValue);
                if (slot.fenceValue <= completed) continue;
                if (slot.keepAlive.empty()) {
                    failClosed = true;
                    neededFence = (std::max)(neededFence, slot.fenceValue);
                    continue;
                }
                for (const auto& res : slot.keepAlive) {
                    if (filter->Contains(res.Get())) {
                        neededFence = (std::max)(neededFence, slot.fenceValue);
                        bool already = false;
                        for (size_t i = 0u; i < matchedCount; ++i) {
                            if (matched[i].Get() == res.Get()) {
                                already = true;
                                break;
                            }
                        }
                        if (!already && matchedCount < matched.size()) {
                            matched[matchedCount++] = res;
                        }
                    }
                }
            }
            if (signaledTail > maxSlotFence) {
                failClosed = true;
                neededFence = signaledTail;
            }
        }

        if (!hasUncompleted) {
            return S_OK;
        }
        if (failClosed || neededFence >= signaledTail) {
            waitReg.NoteTailFallbackWait();
            neededFence = signaledTail;
        } else if (neededFence == 0ull) {
            waitReg.NoteNarrowedDisjointSkip(
                signaledTail > completed ? (signaledTail - completed) : 0ull);
            return S_OK;
        } else {
            waitReg.NoteNarrowedSubTailWait(signaledTail - neededFence);
        }

        const HRESULT waitHr = waitReg.QueueGpuWaitOnce(
            consumerQueue, waitFence.Get(), neededFence, dev, ownQueue.Get());
        const HRESULT retHr = (waitHr == S_FALSE) ? S_OK : waitHr;
        if (waitHr == S_OK && neededFence > completed) {
            for (size_t i = 0u; i < matchedCount; ++i) {
                waitReg.NoteProvenWaitedResource(matched[i].Get());
            }
        }
        return retHr;
    }

public:
    // Flushes any pending tile ops/copies (plus newly completed deferred idle unmaps)
    // and reclaims finished command slots.
    void PollAndFlushPending(bool trimIdleRing = false, bool forceTrimRing = false) noexcept
    {
        if (!initialized_ || pool_core::IsProcessShuttingDown()) {
            return;
        }
        AcquireSRWLockExclusive(&stagingCopyLock_);
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            ReclaimCompletedLocked();
            const HRESULT submitHr = SubmitBatchLocked();
            ReclaimCompletedLocked();
            if (SUCCEEDED(submitHr) && trimIdleRing && uploadRing_ &&
                inFlightBatches_.empty() && pendingCopies_.empty()) {
                const ULONGLONG nowMs = ::GetTickCount64();
                if (forceTrimRing ||
                    (nowMs >= lastUploadActivityMs_ && (nowMs - lastUploadActivityMs_) >= kIdleRingTrimMs)) {
                    ReleaseUploadRingLocked();
                }
            }
        }
        ReleaseSRWLockExclusive(&stagingCopyLock_);
    }

    // Flushes ready work (including any deferred unmaps whose consumer fences already
    // completed) and blocks CPU until the copy queue reaches the signaled fence.
    HRESULT FlushAndWaitCpu(DWORD timeoutMs = kFenceWaitTimeoutMs) noexcept
    {
        if (!initialized_ || pool_core::IsProcessShuttingDown()) {
            return S_OK;
        }
        AcquireSRWLockExclusive(&stagingCopyLock_);
        HRESULT hr = S_OK;
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            ReclaimCompletedLocked();
            hr = initialized_ ? SubmitBatchLocked() : S_OK;
            const UINT64 target = signaledFenceValue_.load(std::memory_order_relaxed);
            if (SUCCEEDED(hr) && target > 0ull) {
                hr = WaitForFenceLocked(target, timeoutMs);
                ReclaimCompletedLocked();
            }
        }
        ReleaseSRWLockExclusive(&stagingCopyLock_);
        return hr;
    }

    UINT64 EmittedFenceForRetirement() const noexcept
    {
        SrwSharedGuard guard(stagingCopyLock_);
        return emittedFenceValue_;
    }

    UINT64 CompletedFence() const noexcept
    {
        SrwSharedGuard guard(stagingCopyLock_);
        if (!copyFence_) return 0ull;
        const UINT64 v = copyFence_->GetCompletedValue();
        return (v == UINT64_MAX) ? 0ull : v;
    }

    void AccumulateStats(SparseCopyQueueStats& out) noexcept
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        out.tileUnmapOps += tileUnmapOps_;
        out.copyBatchesSubmitted += copyBatchesSubmitted_;
        out.uploadRingBytes += uploadRing_ ? kUploadRingBytes : 0ull;
        out.deferredUnmapsPending += static_cast<UINT64>(deferredUnmaps_.size());
        out.immediateRemapConsumerWaits += immediateRemapConsumerWaits_;
        out.coalescedCopyOps += coalescedCopyOps_;
    }

    // A failed drain leaves the queue closed to publication and keeps GPU
    // ownership intact. Shutdown can be retried once the gates have advanced.
    HRESULT Shutdown(DWORD timeoutMs = kFenceWaitTimeoutMs) noexcept
    {
        SrwExclusiveGuard stagingGuard(stagingCopyLock_);
        std::lock_guard<std::mutex> lock(queueMutex_);
        return ShutdownLocked(timeoutMs);
    }

    friend class SparseCopyQueueRegistry;
    friend struct SparseCopyQueueTestAccess;

private:
    struct PendingCopy {
        Microsoft::WRL::ComPtr<ID3D12Resource> dstResource;
        UINT64 dstOffset = 0ull;
        Microsoft::WRL::ComPtr<ID3D12Resource> srcResource;
        UINT64 srcOffset = 0ull;
        UINT64 copyBytes = 0ull;
        UINT64 ringEndMonotonic = 0ull;
        std::shared_ptr<StagedRangeUse> rangeUse;
    };

    struct PendingOp {
        enum class Kind : uint8_t {
            TileUnmap = 0u,
            TileMap = 1u,
            Copy = 2u,
        };
        Kind kind = Kind::Copy;
        size_t index = 0u;
    };

    struct CmdSlot {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        UINT64 fenceValue = 0ull;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> keepAlive;
        std::vector<std::shared_ptr<StagedRangeUse>> rangeUses;
        std::vector<std::shared_ptr<CardBufferHeapPool::TileLease>> retiredTiles;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Fence>> retainedFences;
    };

    struct RingBatch {
        UINT64 fenceValue = 0ull;
        UINT64 endMonotonic = 0ull;
    };

    struct ShutdownKeepAlive {
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        Microsoft::WRL::ComPtr<ID3D12Resource> uploadRing;
        std::array<CmdSlot, kCmdSlotCount> slots;
        std::vector<PendingTileMap> pendingMaps;
        std::vector<PendingTileUnmap> pendingUnmaps;
        std::vector<PendingTileUnmap> abandonedUnmaps;
        std::vector<DeferredTileUnmap> deferredUnmaps;
        std::vector<PendingCopy> pendingCopies;
    };

    static HRESULT SignalCopyFence(
        ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value) noexcept
    {
#if defined(BOXPCXS_TEST_FAULT_INJECTION)
        const HRESULT injected = std::exchange(nextSignalFailureForTest_, S_OK);
        return FAILED(injected) ? injected : queue->Signal(fence, value);
#else
        return queue->Signal(fence, value);
#endif
    }

    HRESULT QueueConsumerWaitLocked(ID3D12CommandQueue* consumerQueue, UINT64 targetFence) noexcept
    {
        if (targetFence == 0ull || !consumerQueue || consumerQueue == copyQueue_.Get() || !copyFence_) {
            return S_OK;
        }
        auto& waitReg = uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance();
        const HRESULT hr = waitReg.QueueGpuWaitOnce(
            consumerQueue, copyFence_.Get(), targetFence, device_, copyQueue_.Get());
        return hr == S_FALSE ? S_OK : hr;
    }

    HRESULT FlushAndQueueGpuWait(ID3D12CommandQueue* consumerQueue) noexcept
    {
        if (!initialized_ || pool_core::IsProcessShuttingDown()) {
            return S_OK;
        }
        {
            // Pin the native queue and fence against shutdown on the idle path.
            SrwSharedGuard guard(stagingCopyLock_);
            UINT64 targetFence = 0ull;
            if (!initialized_) return S_OK;
            if (!closing_ && publication_.TryReadIdleFence(targetFence)) {
                return QueueConsumerWaitLocked(consumerQueue, targetFence);
            }
        }

        SrwExclusiveGuard stagingGuard(stagingCopyLock_);
        if (!initialized_) return S_OK;
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            ReclaimCompletedLocked();
            const HRESULT hr = SubmitBatchLocked();
            if (FAILED(hr)) return hr;
        }
        return QueueConsumerWaitLocked(
            consumerQueue, signaledFenceValue_.load(std::memory_order_relaxed));
    }

    bool EnsureUploadRingLocked() noexcept
    {
        if (uploadRing_ && uploadRingMapped_) {
            return true;
        }
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        hp.CreationNodeMask = 1u;
        hp.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = kUploadRingBytes;
        rd.Height = 1u;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = 1u;
        rd.SampleDesc.Count = 1u;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        Microsoft::WRL::ComPtr<ID3D12Resource> buf;
        if (FAILED(device_->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
                nullptr, IID_PPV_ARGS(buf.GetAddressOf()))) || !buf) {
            return false;
        }
        void* mapped = nullptr;
        constexpr D3D12_RANGE kReadNone{0u, 0u};
        if (FAILED(buf->Map(0u, &kReadNone, &mapped)) || !mapped) {
            return false;
        }
        uploadRing_ = std::move(buf);
        uploadRingMapped_ = static_cast<std::byte*>(mapped);
        writtenMonotonic_ = 0ull;
        flushedMonotonic_ = 0ull;
        retiredMonotonic_ = 0ull;
        if (const auto budget = ScarlettVramBudget::GetPrimaryInstance()) {
            static_cast<void>(budget->TagCommittedResource(
                device_, uploadRing_.Get(), hp, PhysicalMemoryPool::Upload,
                kUploadRingBytes, PhysicalBackingConsumer::Staging));
            static_cast<void>(budget->ApplyResidencyPriority(
                device_, uploadRing_.Get(), ResourceBudgetClass::Cache));
        }
        return true;
    }

    void ReleaseUploadRingLocked() noexcept
    {
        if (!uploadRing_) {
            return;
        }
        if (!pool_core::IsProcessShuttingDown()) {
            pool_core::SafeUnmapIfSoleOwner(uploadRing_.Get(), uploadRingMapped_);
        }
        pool_core::SafeReleaseComOnTeardown(uploadRing_);
        uploadRingMapped_ = nullptr;
        writtenMonotonic_ = 0ull;
        flushedMonotonic_ = 0ull;
        retiredMonotonic_ = 0ull;
    }

    HRESULT WaitForFenceLocked(UINT64 targetFence, DWORD timeoutMs = kFenceWaitTimeoutMs) noexcept
    {
        return WaitForFenceProgress(copyFence_.Get(), targetFence, timeoutMs, device_);
    }

    void ReclaimCompletedLocked() noexcept
    {
        if (!copyFence_) {
            return;
        }
        const UINT64 completed = copyFence_->GetCompletedValue();
        if (completed == UINT64_MAX) {
            return;
        }
        for (auto& slot : cmdSlots_) {
            if (slot.fenceValue != 0ull && completed >= slot.fenceValue) {
                slot.keepAlive.clear();
                slot.rangeUses.clear();
                slot.retiredTiles.clear();
                slot.retainedFences.clear();
                slot.fenceValue = 0ull;
            }
        }
        while (!inFlightBatches_.empty() && completed >= inFlightBatches_.front().fenceValue) {
            retiredMonotonic_ = inFlightBatches_.front().endMonotonic;
            inFlightBatches_.pop_front();
        }
    }

    bool AppendPendingUnmapLocked(
        const Microsoft::WRL::ComPtr<ID3D12Resource>& resource,
        UINT startTile, UINT tileCount,
        const std::shared_ptr<CardBufferHeapPool::TileLease>& lease,
        const std::vector<uma_upload::ConsumerQueueFencePoint>& consumerFences) noexcept
    {
        const size_t index = pendingUnmaps_.size();
        try {
            pendingUnmaps_.push_back(PendingTileUnmap{resource, lease, startTile, tileCount, consumerFences});
#if defined(BOXPCXS_TEST_FAULT_INJECTION)
            if (std::exchange(failNextUnmapEnqueueForTest_, false)) throw std::bad_alloc{};
#endif
            pendingOps_.push_back(PendingOp{PendingOp::Kind::TileUnmap, index});
        } catch (...) {
            pendingUnmaps_.resize(index);
            return false;
        }
        publication_.MarkOutstandingLocked();
        return true;
    }

    void PromoteCompletedDeferredUnmapsLocked() noexcept
    {
        // Entries collected without a complete consumer proof (Empty/Failed)
        // retain their dependency. Re-collect once per promotion pass and
        // adopt the fresh complete snapshot for unresolved entries only.
        bool hasUnresolved = false;
        for (const auto& deferred : deferredUnmaps_) {
            if (deferred.consumerSnapshotStatus !=
                    uma_upload::ConsumerFenceSnapshotStatus::Complete) {
                hasUnresolved = true;
                break;
            }
        }
        if (hasUnresolved && device_) {
            std::vector<uma_upload::ConsumerQueueFencePoint> freshFences;
            const auto freshStatus =
                uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance()
                    .TryCollectActiveConsumerQueueFences(device_, freshFences);
            if (freshStatus == uma_upload::ConsumerFenceSnapshotStatus::Complete) {
                try {
                    for (auto& deferred : deferredUnmaps_) {
                        if (deferred.consumerSnapshotStatus !=
                                uma_upload::ConsumerFenceSnapshotStatus::Complete) {
                            deferred.consumerSnapshotStatus = freshStatus;
                            deferred.consumerFences = freshFences;
                        }
                    }
                } catch (...) {
                    // Allocation failure leaves entries unresolved for a later pass.
                }
            }
        }
        size_t write = 0u;
        for (size_t i = 0u; i < deferredUnmaps_.size(); ++i) {
            auto& deferred = deferredUnmaps_[i];
            if (deferred.consumerSnapshotStatus !=
                    uma_upload::ConsumerFenceSnapshotStatus::Failed &&
                uma_upload::AreConsumerQueueFencesCompleted(deferred.consumerFences) &&
                AppendPendingUnmapLocked(
                    deferred.resource, deferred.startTile, deferred.tileCount, deferred.retiredTiles, {})) {
                continue;
            }
            if (write != i) deferredUnmaps_[write] = std::move(deferred);
            ++write;
        }
        deferredUnmaps_.resize(write);
    }

    HRESULT AcquireCmdSlotLocked(CmdSlot*& out) noexcept
    {
        out = nullptr;
        ReclaimCompletedLocked();
        for (size_t i = 0u; i < kCmdSlotCount; ++i) {
            const size_t cand = (cmdSlotCursor_ + i) % kCmdSlotCount;
            if (cmdSlots_[cand].fenceValue == 0ull) {
                cmdSlotCursor_ = (cand + 1u) % kCmdSlotCount;
                out = &cmdSlots_[cand];
                return S_OK;
            }
        }
        size_t bestIdx = kCmdSlotCount;
        UINT64 bestFence = UINT64_MAX;
        for (size_t i = 0u; i < kCmdSlotCount; ++i) {
            const size_t cand = (cmdSlotCursor_ + i) % kCmdSlotCount;
            if (cmdSlots_[cand].fenceValue < bestFence) {
                bestFence = cmdSlots_[cand].fenceValue;
                bestIdx = cand;
            }
        }
        if (bestIdx >= kCmdSlotCount) return E_UNEXPECTED;
        const HRESULT hr = WaitForFenceLocked(bestFence);
        if (FAILED(hr)) return hr;

        ReclaimCompletedLocked();
        CmdSlot& slot = cmdSlots_[bestIdx];
        if (slot.fenceValue != 0ull) return E_UNEXPECTED;
        cmdSlotCursor_ = (bestIdx + 1u) % kCmdSlotCount;
        out = &slot;
        return S_OK;
    }

    HRESULT SubmitBatchLocked() noexcept
    {
        const HRESULT priorFailure = publication_.FailureLocked();
        if (FAILED(priorFailure)) return priorFailure;
        if (closing_) return E_ABORT;
        if (!initialized_ || !copyQueue_ || !copyFence_) {
            return E_FAIL;
        }

        PromoteCompletedDeferredUnmapsLocked();
        if (pendingOps_.empty()) return S_OK;

        // A pre-submit slot failure leaves the queued work intact for retry.
        CmdSlot* firstSlot = nullptr;
        const HRESULT slotHr = AcquireCmdSlotLocked(firstSlot);
        if (FAILED(slotHr)) return slotHr;

        return publication_.SubmitLocked(signaledFenceValue_,
            [this, firstSlot]() noexcept { return SubmitPendingOpsLocked(firstSlot); });
    }

    HRESULT SubmitPendingOpsLocked(CmdSlot* slotPtr) noexcept
    {
        std::vector<PendingOp> ops;
        std::vector<PendingTileMap> maps;
        std::vector<PendingTileUnmap> unmaps;
        std::vector<PendingCopy> copies;
        ops.swap(pendingOps_);
        maps.swap(pendingMaps_);
        unmaps.swap(pendingUnmaps_);
        copies.swap(pendingCopies_);

        HRESULT finalHr = S_OK;
        size_t cursor = 0u;
        while (cursor < ops.size()) {
            CmdSlot& slot = *slotPtr;
            bool usedCmdListInSubBatch = false;
            bool emittedAnyGpuWork = false;
            UINT64 subBatchMaxRingEnd = flushedMonotonic_;
            HRESULT subHr = S_OK;

            while (cursor < ops.size()) {
                const PendingOp::Kind phaseKind = ops[cursor].kind;
                if (phaseKind == PendingOp::Kind::Copy && usedCmdListInSubBatch) {
                    // C04: Start a fresh CmdSlot before a second Copy run (e.g.
                    // Map -> Copy1 -> Unmap -> Map -> Copy2) so slot.alloc is never
                    // Reset() while Copy1 is still in flight on copyQueue_.
                    break;
                }

                size_t runEnd = cursor + 1u;
                while (runEnd < ops.size() && ops[runEnd].kind == phaseKind) {
                    ++runEnd;
                }

                if (phaseKind == PendingOp::Kind::TileUnmap) {
                    try {
                        for (size_t i = cursor; i < runEnd; ++i) {
                            const auto& op = unmaps[ops[i].index];
                            if (!op.waitFences.empty()) {
                                // Reserve lifetime holds before queueing any native Wait.
                                const size_t previousFenceCount = slot.retainedFences.size();
                                slot.retainedFences.reserve(previousFenceCount + op.waitFences.size());
                                const HRESULT waitHr = uma_upload::QueueWaitForConsumerFences(
                                    copyQueue_.Get(), op.waitFences, &slot.retainedFences, device_);
                                emittedAnyGpuWork |= slot.retainedFences.size() != previousFenceCount;
                                if (FAILED(waitHr)) {
                                    subHr = waitHr;
                                    break;
                                }
                                ++immediateRemapConsumerWaits_;
                            }
                        }
                        if (FAILED(subHr)) {
                            cursor = runEnd;
                            break;
                        }
                        size_t segStart = cursor;
                        while (segStart < runEnd) {
                            const auto& firstOp = unmaps[ops[segStart].index];
                            if (!firstOp.resource || firstOp.tileCount == 0u) {
                                ++segStart;
                                continue;
                            }
                            ID3D12Resource* const resPtr = firstOp.resource.Get();
                            std::vector<D3D12_TILED_RESOURCE_COORDINATE> coords;
                            std::vector<D3D12_TILE_REGION_SIZE> sizes;
                            std::vector<D3D12_TILE_RANGE_FLAGS> flags;
                            std::vector<UINT> counts;
                            size_t segEnd = segStart;
                            while (segEnd < runEnd) {
                                const auto& op = unmaps[ops[segEnd].index];
                                if (!op.resource || op.tileCount == 0u) {
                                    ++segEnd;
                                    continue;
                                }
                                if (op.resource.Get() != resPtr) {
                                    break;
                                }
                                if (!coords.empty() &&
                                    (coords.back().X + counts.back() == op.startTile)) {
                                    counts.back() += op.tileCount;
                                    sizes.back().NumTiles += op.tileCount;
                                } else {
                                    coords.push_back(D3D12_TILED_RESOURCE_COORDINATE{op.startTile, 0u, 0u, 0u});
                                    sizes.push_back(D3D12_TILE_REGION_SIZE{op.tileCount, FALSE, 0u, 0u, 0u});
                                    flags.push_back(D3D12_TILE_RANGE_FLAG_NULL);
                                    counts.push_back(op.tileCount);
                                }
                                if (op.retiredTiles) {
                                    slot.retiredTiles.push_back(op.retiredTiles);
                                }
                                ++segEnd;
                            }
                            if (!coords.empty()) {
                                slot.keepAlive.push_back(firstOp.resource);
                                copyQueue_->UpdateTileMappings(
                                    resPtr,
                                    static_cast<UINT>(coords.size()),
                                    coords.data(),
                                    sizes.data(),
                                    nullptr,
                                    static_cast<UINT>(flags.size()),
                                    flags.data(),
                                    nullptr,
                                    counts.data(),
                                    D3D12_TILE_MAPPING_FLAG_NONE);
                                tileUnmapOps_ += static_cast<UINT64>(coords.size());
                                emittedAnyGpuWork = true;
                                for (size_t i = segStart; i < segEnd; ++i) {
                                    unmaps[ops[i].index].emitted = true;
                                }
                            }
                            segStart = segEnd;
                        }
                    } catch (...) {
                        subHr = E_OUTOFMEMORY;
                    }
                    cursor = runEnd;
                    if (FAILED(subHr)) {
                        break;
                    }
                } else if (phaseKind == PendingOp::Kind::TileMap) {
                    try {
                        // Preserve exact arrival order across (resource, heap) runs while
                        // coalescing adjacent resource+heap tile regions (C04 + P06).
                        size_t segStart = cursor;
                        while (segStart < runEnd) {
                            const auto& firstOp = maps[ops[segStart].index];
                            if (!firstOp.resource || !firstOp.tiles ||
                                !firstOp.tiles->Heap() || firstOp.tiles->TileCount() == 0u) {
                                ++segStart;
                                continue;
                            }
                            ID3D12Resource* const resPtr = firstOp.resource.Get();
                            ID3D12Heap* const heapPtr = firstOp.tiles->Heap();
                            std::vector<D3D12_TILED_RESOURCE_COORDINATE> coords;
                            std::vector<D3D12_TILE_REGION_SIZE> sizes;
                            std::vector<D3D12_TILE_RANGE_FLAGS> flags;
                            std::vector<UINT> heapOffsets;
                            std::vector<UINT> counts;
                            size_t segEnd = segStart;
                            while (segEnd < runEnd) {
                                const auto& op = maps[ops[segEnd].index];
                                if (!op.resource || !op.tiles ||
                                    !op.tiles->Heap() || op.tiles->TileCount() == 0u) {
                                    ++segEnd;
                                    continue;
                                }
                                if (op.resource.Get() != resPtr || op.tiles->Heap() != heapPtr) {
                                    break;
                                }
                                const UINT tc = op.tiles->TileCount();
                                const UINT heapTile = op.tiles->StartTileInHeap();
                                if (!coords.empty() &&
                                    (coords.back().X + counts.back() == op.startTile) &&
                                    (heapOffsets.back() + counts.back() == heapTile)) {
                                    counts.back() += tc;
                                    sizes.back().NumTiles += tc;
                                } else {
                                    coords.push_back(D3D12_TILED_RESOURCE_COORDINATE{op.startTile, 0u, 0u, 0u});
                                    sizes.push_back(D3D12_TILE_REGION_SIZE{tc, FALSE, 0u, 0u, 0u});
                                    flags.push_back(D3D12_TILE_RANGE_FLAG_NONE);
                                    heapOffsets.push_back(heapTile);
                                    counts.push_back(tc);
                                }
                                slot.retiredTiles.push_back(op.tiles);
                                ++segEnd;
                            }
                            if (!coords.empty()) {
                                slot.keepAlive.push_back(firstOp.resource);
                                copyQueue_->UpdateTileMappings(
                                    resPtr,
                                    static_cast<UINT>(coords.size()),
                                    coords.data(),
                                    sizes.data(),
                                    heapPtr,
                                    static_cast<UINT>(flags.size()),
                                    flags.data(),
                                    heapOffsets.data(),
                                    counts.data(),
                                    D3D12_TILE_MAPPING_FLAG_NONE);
                                emittedAnyGpuWork = true;
                            }
                            segStart = segEnd;
                        }
                    } catch (...) {
                        subHr = E_OUTOFMEMORY;
                    }
                    cursor = runEnd;
                    if (FAILED(subHr)) {
                        break;
                    }
                } else {
                    // Every submitted CopyBufferRegion needs a source and destination hold.
                    try {
                        slot.keepAlive.reserve(slot.keepAlive.size() + 2u * (runEnd - cursor));
                        slot.rangeUses.reserve(slot.rangeUses.size() + (runEnd - cursor));
                    } catch (...) {
                        subHr = E_OUTOFMEMORY;
                        break;
                    }
                    subHr = slot.alloc->Reset();
                    if (SUCCEEDED(subHr)) {
                        subHr = slot.list->Reset(slot.alloc.Get(), nullptr);
                    }
                    if (SUCCEEDED(subHr)) {
                        UINT64 recordedOps = 0ull;
                        ID3D12Resource* coalescedDst = nullptr;
                        ID3D12Resource* coalescedSrc = nullptr;
                        UINT64 coalescedDstOff = 0ull;
                        UINT64 coalescedSrcOff = 0ull;
                        UINT64 coalescedBytes = 0ull;
                        ID3D12Resource* lastKeepDst = nullptr;
                        ID3D12Resource* lastKeepSrc = nullptr;

                        auto flushCoalesced = [&]() noexcept {
                            if (coalescedDst && coalescedSrc && coalescedBytes > 0ull) {
                                slot.list->CopyBufferRegion(
                                    coalescedDst,
                                    coalescedDstOff,
                                    coalescedSrc,
                                    coalescedSrcOff,
                                    coalescedBytes);
                                ++recordedOps;
                                coalescedDst = nullptr;
                                coalescedSrc = nullptr;
                                coalescedBytes = 0ull;
                            }
                        };

                        for (size_t i = cursor; i < runEnd; ++i) {
                            const auto& cp = copies[ops[i].index];
                            if (!cp.dstResource || !cp.srcResource || cp.copyBytes == 0ull) {
                                continue;
                            }
                            if (cp.ringEndMonotonic > subBatchMaxRingEnd) {
                                subBatchMaxRingEnd = cp.ringEndMonotonic;
                            }
                            if (coalescedDst == cp.dstResource.Get() &&
                                coalescedSrc == cp.srcResource.Get() &&
                                coalescedDstOff + coalescedBytes == cp.dstOffset &&
                                coalescedSrcOff + coalescedBytes == cp.srcOffset) {
                                coalescedBytes += cp.copyBytes;
                                ++coalescedCopyOps_;
                            } else {
                                flushCoalesced();
                                coalescedDst = cp.dstResource.Get();
                                coalescedSrc = cp.srcResource.Get();
                                coalescedDstOff = cp.dstOffset;
                                coalescedSrcOff = cp.srcOffset;
                                coalescedBytes = cp.copyBytes;
                            }
                            if (cp.dstResource.Get() != lastKeepDst) {
                                slot.keepAlive.push_back(cp.dstResource);
                                lastKeepDst = cp.dstResource.Get();
                            }
                            if (cp.srcResource.Get() != lastKeepSrc) {
                                slot.keepAlive.push_back(cp.srcResource);
                                lastKeepSrc = cp.srcResource.Get();
                            }
                        }
                        flushCoalesced();

                        subHr = slot.list->Close();
                        if (SUCCEEDED(subHr) && recordedOps > 0ull) {
                            // Reserve ring retirement bookkeeping before the GPU can use the slice.
                            if (subBatchMaxRingEnd > flushedMonotonic_) {
                                try {
                                    inFlightBatches_.push_back(RingBatch{nextFenceValue_, subBatchMaxRingEnd});
                                } catch (...) {
                                    subHr = E_OUTOFMEMORY;
                                    break;
                                }
                            }
                            // Once native work can execute, its owning slot must
                            // keep the ranges even if the following Signal fails.
                            for (size_t i = cursor; i < runEnd; ++i) {
                                auto& rangeUse = copies[ops[i].index].rangeUse;
                                if (rangeUse) slot.rangeUses.push_back(std::move(rangeUse));
                            }
                            ID3D12CommandList* const lists[1]{slot.list.Get()};
                            copyQueue_->ExecuteCommandLists(1u, lists);
                            ++copyBatchesSubmitted_;
                            usedCmdListInSubBatch = true;
                            emittedAnyGpuWork = true;
                        }
                    }
                    cursor = runEnd;
                    if (FAILED(subHr)) {
                        break;
                    }
                }
            }

            if (emittedAnyGpuWork) {
                // Queue waits and tile mappings also need retirement even when no list was executed.
                emittedFenceValue_ = nextFenceValue_++;
                slot.fenceValue = emittedFenceValue_;
                const HRESULT sigHr = SignalCopyFence(copyQueue_.Get(), copyFence_.Get(), emittedFenceValue_);
                if (FAILED(sigHr)) {
                    finalHr = sigHr;
                    break;
                }
                signaledFenceValue_.store(emittedFenceValue_, std::memory_order_release);
                if (usedCmdListInSubBatch) flushedMonotonic_ = subBatchMaxRingEnd;
            }

            if (FAILED(subHr)) {
                finalHr = subHr;
                break;
            }
            if (cursor < ops.size()) {
                finalHr = AcquireCmdSlotLocked(slotPtr);
                if (FAILED(finalHr)) break;
            }
        }
        if (FAILED(finalHr)) {
            // A skipped unmap can still own tiles needed by an incomplete consumer.
            // Keep its original consumer points for teardown even if its Wait never ran.
            abandonedUnmaps_.swap(unmaps);
        }
        return finalHr;
    }

    HRESULT ShutdownLocked(DWORD timeoutMs) noexcept
    {
        if (pool_core::IsProcessShuttingDown()) {
            QuarantineLocked();
            return S_OK;
        }
        closing_ = true;
        const ULONGLONG started = ::GetTickCount64();
        const auto remainingTime = [&]() noexcept -> DWORD {
            if (timeoutMs == INFINITE) return INFINITE;
            const ULONGLONG elapsed = ::GetTickCount64() - started;
            return elapsed >= timeoutMs ? 0u : timeoutMs - static_cast<DWORD>(elapsed);
        };
        // A replacement signal only retires work already emitted on this queue.
        // The publication failure stays latched even if this marker completes.
        HRESULT hr = uma_upload::DrainSubmittedTextureUploads(
            copyQueue_.Get(), copyFence_.Get(), device_, emittedFenceValue_,
            signaledFenceValue_, timeoutMs, &SignalCopyFence);

        const auto waitForUnmaps = [&](const auto& unmaps, auto fencePoints) noexcept {
            for (const auto& unmap : unmaps) {
                for (const auto& point : unmap.*fencePoints) {
                    if (FAILED(hr)) return;
                    if (!point.fence || !point.value) continue;
                    hr = WaitForFenceProgress(point.fence.Get(), point.value, remainingTime(), device_);
                }
            }
        };
        waitForUnmaps(pendingUnmaps_, &PendingTileUnmap::waitFences);
        waitForUnmaps(abandonedUnmaps_, &PendingTileUnmap::waitFences);
        waitForUnmaps(deferredUnmaps_, &DeferredTileUnmap::consumerFences);

        if (SUCCEEDED(hr) && !shutdownUnmapsEmitted_) {
            // These accepted retirements may have never entered the native queue.
            // Submit only the remaining NULL mappings after their readers finish.
            bool emittedUnmap = false;
            const auto emitUnmap = [&](const auto& unmap) noexcept {
                if (!unmap.resource || !unmap.tileCount) return;
                const D3D12_TILED_RESOURCE_COORDINATE coord{unmap.startTile, 0u, 0u, 0u};
                const D3D12_TILE_REGION_SIZE size{unmap.tileCount, FALSE, 0u, 0u, 0u};
                constexpr auto flag = D3D12_TILE_RANGE_FLAG_NULL;
                copyQueue_->UpdateTileMappings(
                    unmap.resource.Get(), 1u, &coord, &size, nullptr,
                    1u, &flag, nullptr, &unmap.tileCount, D3D12_TILE_MAPPING_FLAG_NONE);
                emittedUnmap = true;
                ++tileUnmapOps_;
            };
            for (const auto& unmap : abandonedUnmaps_) {
                if (!unmap.emitted) emitUnmap(unmap);
            }
            for (const auto& unmap : pendingUnmaps_) emitUnmap(unmap);
            for (const auto& unmap : deferredUnmaps_) emitUnmap(unmap);
            shutdownUnmapsEmitted_ = true;
            if (emittedUnmap) {
                emittedFenceValue_ = nextFenceValue_++;
                hr = uma_upload::DrainSubmittedTextureUploads(
                    copyQueue_.Get(), copyFence_.Get(), device_, emittedFenceValue_,
                    signaledFenceValue_, remainingTime(), &SignalCopyFence);
            }
        }
        if (FAILED(hr) && !uma_upload::TextureUploadDeviceRemoved(copyFence_.Get(), device_)) {
            return hr;
        }
        ResetLocked();
        return S_OK;
    }

    void QuarantineLocked() noexcept
    {
        initialized_ = false;
        if (!shutdownKeepAlive_) return;
        // Final owner and no proven retirement. Keep native objects and TileLeases
        // until process exit because COM detachment alone permits physical tile reuse.
        auto* const holds = shutdownKeepAlive_.release();
        holds->queue = std::move(copyQueue_);
        holds->fence = std::move(copyFence_);
        holds->uploadRing = std::move(uploadRing_);
        holds->slots = std::move(cmdSlots_);
        holds->pendingMaps = std::move(pendingMaps_);
        holds->pendingUnmaps = std::move(pendingUnmaps_);
        holds->abandonedUnmaps = std::move(abandonedUnmaps_);
        holds->deferredUnmaps = std::move(deferredUnmaps_);
        holds->pendingCopies = std::move(pendingCopies_);
    }

    void ResetLocked() noexcept
    {
        pendingOps_.clear();
        pendingMaps_.clear();
        pendingUnmaps_.clear();
        abandonedUnmaps_.clear();
        deferredUnmaps_.clear();
        pendingCopies_.clear();
        inFlightBatches_.clear();
        cmdSlots_ = {};
        ReleaseUploadRingLocked();
        copyFence_.Reset();
        copyQueue_.Reset();
        shutdownKeepAlive_.reset();
        initialized_ = false;
        closing_ = false;
        shutdownUnmapsEmitted_ = false;
        cmdSlotCursor_ = 0u;
        nextFenceValue_ = 1ull;
        emittedFenceValue_ = 0ull;
        signaledFenceValue_.store(0ull, std::memory_order_relaxed);
        publication_.ResetLocked();
    }

    ID3D12Device* device_ = nullptr;
    std::atomic<bool> initialized_{false};
    bool closing_ = false;
    bool shutdownUnmapsEmitted_ = false;
    mutable SRWLOCK stagingCopyLock_ = SRWLOCK_INIT;
    std::mutex queueMutex_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> copyQueue_;
    Microsoft::WRL::ComPtr<ID3D12Fence> copyFence_;
    std::unique_ptr<ShutdownKeepAlive> shutdownKeepAlive_;
#if defined(BOXPCXS_TEST_FAULT_INJECTION)
    inline static thread_local HRESULT nextSignalFailureForTest_ = S_OK;
    inline static thread_local bool failNextUnmapEnqueueForTest_ = false;
#endif
    UINT64 nextFenceValue_ = 1ull;
    UINT64 emittedFenceValue_ = 0ull;
    std::atomic<UINT64> signaledFenceValue_{0ull};
    sparse_copy_detail::SparseCopyPublication publication_;
    std::array<CmdSlot, kCmdSlotCount> cmdSlots_{};
    size_t cmdSlotCursor_ = 0u;
    Microsoft::WRL::ComPtr<ID3D12Resource> uploadRing_;
    std::byte* uploadRingMapped_ = nullptr;
    UINT64 writtenMonotonic_ = 0ull;
    UINT64 flushedMonotonic_ = 0ull;
    UINT64 retiredMonotonic_ = 0ull;
    ULONGLONG lastUploadActivityMs_ = 0ull;
    std::deque<RingBatch> inFlightBatches_;
    std::vector<PendingOp> pendingOps_;
    std::vector<PendingTileMap> pendingMaps_;
    std::vector<PendingTileUnmap> pendingUnmaps_;
    std::vector<DeferredTileUnmap> deferredUnmaps_;
    std::vector<PendingCopy> pendingCopies_;
    std::vector<PendingTileUnmap> abandonedUnmaps_;
    UINT64 tileUnmapOps_ = 0ull;
    UINT64 copyBatchesSubmitted_ = 0ull;
    UINT64 immediateRemapConsumerWaits_ = 0ull;
    UINT64 coalescedCopyOps_ = 0ull;
};

// Test-only access to the GPU-wait flush entry whose production path is the
// registry callback in SparseCopyQueueRegistry.
struct SparseCopyQueueTestAccess {
    static HRESULT FlushAndQueueGpuWait(
        SparseCopyQueue& queue, ID3D12CommandQueue* consumerQueue) noexcept
    {
        return queue.FlushAndQueueGpuWait(consumerQueue);
    }
};

// Process-wide per-device registry for SparseCopyQueue wired into UmaAuxiliaryQueueWaitRegistry.
class SparseCopyQueueRegistry final {
public:
    static SparseCopyQueueRegistry& Instance() noexcept
    {
        static auto* s_inst = new SparseCopyQueueRegistry();
        return *s_inst;
    }

    std::shared_ptr<SparseCopyQueue> GetOrCreate(ID3D12Device* device) noexcept
    {
        if (!device || pool_core::IsProcessShuttingDown()) {
            return nullptr;
        }
        EnsureRegisteredWithWaitRegistry();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = queues_.find(device);
            if (it != queues_.end()) {
                return it->second;
            }
        }
        auto created = std::make_shared<SparseCopyQueue>(device);
        if (!created->Initialize()) {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const auto [it, inserted] = queues_.emplace(device, std::move(created));
        if (inserted) {
            queueCountAtomic_.store(queues_.size(), std::memory_order_release);
        }
        return it->second;
    }

    std::shared_ptr<SparseCopyQueue> Find(ID3D12Device* device) noexcept
    {
        if (!device || queueCountAtomic_.load(std::memory_order_acquire) == 0u) {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = queues_.find(device);
        return (it != queues_.end()) ? it->second : nullptr;
    }

    void ReleaseForDevice(ID3D12Device* device) noexcept
    {
        if (!device || pool_core::IsProcessShuttingDown()) {
            return;
        }
        const auto queue = Find(device);
        if (!queue || FAILED(queue->Shutdown())) return;

        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = queues_.find(device);
        if (it != queues_.end() && it->second == queue) {
            queues_.erase(it);
            queueCountAtomic_.store(queues_.size(), std::memory_order_release);
        }
    }

    SparseCopyQueueStats SnapshotStats(ID3D12Device* device = nullptr) noexcept
    {
        SparseCopyQueueStats stats{};
        std::vector<std::shared_ptr<SparseCopyQueue>> snap;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (device) {
                const auto it = queues_.find(device);
                if (it != queues_.end() && it->second) snap.push_back(it->second);
            } else {
                for (const auto& [d, q] : queues_) {
                    (void)d;
                    if (q) snap.push_back(q);
                }
            }
        }
        for (const auto& q : snap) {
            q->AccumulateStats(stats);
        }
        return stats;
    }

private:
    static HRESULT QueueGpuWaitStatic(ID3D12CommandQueue* consumerQueue) noexcept
    {
        if (!consumerQueue || pool_core::IsProcessShuttingDown()) {
            return S_OK;
        }
        auto& reg = Instance();
        if (reg.queueCountAtomic_.load(std::memory_order_acquire) == 0u) {
            return S_OK;
        }
        Microsoft::WRL::ComPtr<ID3D12Device> dev;
        if (FAILED(consumerQueue->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) || !dev) {
            return S_OK;
        }
        if (const auto q = reg.Find(dev.Get())) {
            return q->FlushAndQueueGpuWait(consumerQueue);
        }
        return S_OK;
    }

    static HRESULT QueueGpuWaitFilteredStatic(
        ID3D12CommandQueue* consumerQueue,
        const uma_upload::ConsumerResourceWaitFilter* filter) noexcept
    {
        if (!consumerQueue || pool_core::IsProcessShuttingDown()) {
            return S_OK;
        }
        auto& reg = Instance();
        if (reg.queueCountAtomic_.load(std::memory_order_acquire) == 0u) {
            return S_OK;
        }
        Microsoft::WRL::ComPtr<ID3D12Device> dev;
        if (FAILED(consumerQueue->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) || !dev) {
            return S_OK;
        }
        if (const auto q = reg.Find(dev.Get())) {
            return q->FlushAndQueueGpuWaitFiltered(consumerQueue, filter);
        }
        return S_OK;
    }

    void EnsureRegisteredWithWaitRegistry() noexcept
    {
        std::call_once(registerOnce_, []() noexcept {
            static_cast<void>(
                uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance().RegisterAuxiliaryQueueWait(
                    &QueueGpuWaitStatic, uma_upload::kDomainGeometryBuffer,
                    &QueueGpuWaitFilteredStatic));
        });
    }

    std::once_flag registerOnce_;
    std::mutex mutex_;
    std::unordered_map<ID3D12Device*, std::shared_ptr<SparseCopyQueue>> queues_;
    std::atomic<size_t> queueCountAtomic_{0u};
};

// Demand-paged Reserved D3D12 buffer with chunked physical tile leases.
// Maps physical chunks from CardBufferHeapPool on demand via SparseCopyQueue and
// unmaps unpinned chunks back to D3D12_TILE_RANGE_FLAG_NULL after 2s idle grace.
// Falls back cleanly to a whole committed/placed DEFAULT buffer ONLY when hardware
// TiledResourcesTier is below the class requirement (SPEC 5.2).
class SparseBuffer final {
public:
    static constexpr ULONGLONG kIdleUnmapGraceMs = 2000ull;

    static std::shared_ptr<SparseBuffer> Create(
        ID3D12Device* device,
        UINT64 totalBytes,
        SparseBufferClass bufferClass,
        D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATES initialState = D3D12_RESOURCE_STATE_COMMON) noexcept
    {
        if (!device || totalBytes == 0ull || pool_core::IsProcessShuttingDown()) {
            return nullptr;
        }
        const UINT64 chunkBytes = SparseChunkBytesForClass(bufferClass);
        const UINT64 alignedTotal = AlignUpU64(totalBytes, chunkBytes);
        if (alignedTotal == 0ull) {
            return nullptr;
        }

        D3D12_FEATURE_DATA_D3D12_OPTIONS opts{};
        const bool haveOpts = SUCCEEDED(device->CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts)));
        const bool supportsReserved =
            haveOpts && (opts.TiledResourcesTier >= RequiredTiledTierForClass(bufferClass));

        auto copyQueue = SparseCopyQueueRegistry::Instance().GetOrCreate(device);
        if (!copyQueue) {
            return nullptr;
        }

        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        bool hwFallback = false;
        const CardBufferBudgetPool budgetPool = BudgetPoolForSparseClass(bufferClass);

        if (supportsReserved) {
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Alignment = 0ull;
            desc.Width = alignedTotal;
            desc.Height = 1u;
            desc.DepthOrArraySize = 1u;
            desc.MipLevels = 1u;
            desc.Format = DXGI_FORMAT_UNKNOWN;
            desc.SampleDesc.Count = 1u;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            desc.Flags = flags;

            if (FAILED(device->CreateReservedResource(
                    &desc, initialState, nullptr, IID_PPV_ARGS(res.GetAddressOf()))) || !res) {
                return nullptr;
            }
        } else {
            hwFallback = true;
            if (FAILED(CardBufferHeapPool::Instance().CreatePlacedBuffer(
                    device, alignedTotal, flags, initialState, budgetPool, res)) || !res) {
                return nullptr;
            }
        }

        auto sb = std::shared_ptr<SparseBuffer>(new (std::nothrow) SparseBuffer(
            device, std::move(copyQueue), std::move(res),
            alignedTotal, chunkBytes, budgetPool, hwFallback));
        if (!sb || (!hwFallback && !sb->unmapKeepAlive_)) {
            return nullptr;
        }
        return sb;
    }

    ~SparseBuffer() noexcept
    {
        if (!pool_core::IsProcessShuttingDown() && !hwFallback_ && copyQueue_ && resource_) {
            // Queue NULL unmap for any remaining mapped chunks so TileLeases retire behind fence.
            static_cast<void>(UnmapIdleChunks(::GetTickCount64(), /*forceAllUnpinned=*/true));
        }
        if (unmapKeepAlive_ && mappedChunkCount_ != 0u &&
            (pool_core::IsProcessShuttingDown() || SUCCEEDED(device_->GetDeviceRemovedReason()))) {
            // No caller can retry final destruction. Preserve any unaccepted mapped
            // leases and the reserved resource instead of returning live physical pages.
            auto* const holds = unmapKeepAlive_.release();
            holds->resource = std::move(resource_);
            holds->chunks = std::move(chunks_);
        }
        pool_core::SafeReleaseComOnTeardown(resource_);
    }

    SparseBuffer(const SparseBuffer&) = delete;
    SparseBuffer& operator=(const SparseBuffer&) = delete;

    [[nodiscard]] ID3D12Resource* Resource() const noexcept { return resource_.Get(); }
    [[nodiscard]] const Microsoft::WRL::ComPtr<ID3D12Resource>& ResourceComPtr() const noexcept
    {
        return resource_;
    }
    [[nodiscard]] D3D12_GPU_VIRTUAL_ADDRESS GpuVa() const noexcept
    {
        return resource_ ? resource_->GetGPUVirtualAddress() : 0ull;
    }
    [[nodiscard]] UINT64 TotalBytes() const noexcept { return totalBytes_; }
    [[nodiscard]] UINT64 ChunkBytes() const noexcept { return chunkBytes_; }
    [[nodiscard]] bool IsHardwareFallback() const noexcept { return hwFallback_; }
    [[nodiscard]] const std::shared_ptr<SparseCopyQueue>& CopyQueue() const noexcept { return copyQueue_; }

    // Lock-free hint checking whether every chunk intersecting [offsetBytes, offsetBytes + sizeBytes)
    // is currently backed by physical tiles (P08-B: used under arena allocLock_ without nesting mutex_).
    [[nodiscard]] bool IsRangeFullyMapped(UINT64 offsetBytes, UINT64 sizeBytes) const noexcept
    {
        if (sizeBytes == 0ull || offsetBytes >= totalBytes_ || sizeBytes > totalBytes_ - offsetBytes) {
            return false;
        }
        if (hwFallback_) {
            return true;
        }
        if (!chunkMappedFlags_) {
            return false;
        }
        const size_t firstChunk = static_cast<size_t>(offsetBytes / chunkBytes_);
        const size_t lastChunk = static_cast<size_t>((offsetBytes + sizeBytes - 1ull) / chunkBytes_);
        if (lastChunk >= chunks_.size()) {
            return false;
        }
        for (size_t c = firstChunk; c <= lastChunk; ++c) {
            if (chunkMappedFlags_[c].load(std::memory_order_relaxed) == 0u) {
                return false;
            }
        }
        return true;
    }

    // Ensures all chunks intersecting [offsetBytes, offsetBytes + sizeBytes) are pinned
    // and backed by physical tiles from CardBufferHeapPool (queuing UpdateTileMappings).
    bool PinRange(UINT64 offsetBytes, UINT64 sizeBytes) noexcept
    {
        if (sizeBytes == 0ull || offsetBytes >= totalBytes_ || sizeBytes > totalBytes_ - offsetBytes) {
            return false;
        }
        const size_t firstChunk = static_cast<size_t>(offsetBytes / chunkBytes_);
        const size_t lastChunk = static_cast<size_t>((offsetBytes + sizeBytes - 1ull) / chunkBytes_);
        if (lastChunk >= chunks_.size()) {
            return false;
        }

        if (hwFallback_) {
            std::lock_guard<std::mutex> lock(mutex_);
            for (size_t c = firstChunk; c <= lastChunk; ++c) {
                ++chunks_[c].pinCount;
                chunks_[c].idleSinceMs = 0ull;
            }
            return true;
        }

        // Fast pass: check which chunks lack tiles; acquire missing tiles outside mutex_.
        std::vector<size_t> missing;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (size_t c = firstChunk; c <= lastChunk; ++c) {
                ++chunks_[c].pinCount;
                chunks_[c].idleSinceMs = 0ull;
                if (!chunks_[c].tiles) {
                    try {
                        missing.push_back(c);
                    } catch (...) {
                        for (size_t r = firstChunk; r <= c; ++r) {
                            if (chunks_[r].pinCount > 0u) --chunks_[r].pinCount;
                        }
                        return false;
                    }
                }
            }
        }
        if (missing.empty()) {
            return true;
        }

        std::vector<std::shared_ptr<CardBufferHeapPool::TileLease>> acquired;
        try {
            acquired.reserve(missing.size());
        } catch (...) {
            RollbackPins(firstChunk, lastChunk);
            return false;
        }
        for (size_t i = 0u; i < missing.size(); ++i) {
            auto tiles = CardBufferHeapPool::Instance().AcquireTiles(device_, chunkBytes_, budgetPool_);
            if (!tiles) {
                acquired.clear();
                RollbackPins(firstChunk, lastChunk);
                return false;
            }
            acquired.push_back(std::move(tiles));
        }

        std::vector<std::shared_ptr<CardBufferHeapPool::TileLease>> excessToDrop;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const UINT tilesPerChunk = static_cast<UINT>(chunkBytes_ / CardBufferHeapPool::kStepBytes);
            for (size_t i = 0u; i < missing.size(); ++i) {
                const size_t c = missing[i];
                if (!chunks_[c].tiles) {
                    if (!copyQueue_->QueueTileMap(
                            resource_, static_cast<UINT>(c) * tilesPerChunk, acquired[i])) {
                        RollbackPinsLocked(firstChunk, lastChunk);
                        return false;
                    }
                    chunks_[c].tiles = std::move(acquired[i]);
                    if (chunkMappedFlags_) {
                        chunkMappedFlags_[c].store(1u, std::memory_order_release);
                    }
                    ++mappedChunkCount_;
                    if (mappedChunkCount_ > peakMappedChunkCount_) {
                        peakMappedChunkCount_ = mappedChunkCount_;
                    }
                } else {
                    try {
                        excessToDrop.push_back(std::move(acquired[i]));
                    } catch (...) {
                    }
                }
            }
        }
        excessToDrop.clear();
        return true;
    }

    void UnpinRange(UINT64 offsetBytes, UINT64 sizeBytes, ULONGLONG nowMs = 0ull) noexcept
    {
        if (sizeBytes == 0ull || offsetBytes >= totalBytes_ || sizeBytes > totalBytes_ - offsetBytes) {
            return;
        }
        const size_t firstChunk = static_cast<size_t>(offsetBytes / chunkBytes_);
        const size_t lastChunk = static_cast<size_t>((offsetBytes + sizeBytes - 1ull) / chunkBytes_);
        if (lastChunk >= chunks_.size()) {
            return;
        }
        const ULONGLONG ts = (nowMs != 0ull) ? nowMs : ::GetTickCount64();
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t c = firstChunk; c <= lastChunk; ++c) {
            if (chunks_[c].pinCount > 0u) {
                --chunks_[c].pinCount;
                if (chunks_[c].pinCount == 0u) {
                    chunks_[c].idleSinceMs = ts;
                }
            }
        }
    }

    // Unmaps chunks that have had pinCount == 0 for at least kIdleUnmapGraceMs (or immediately if force).
    // Returns total bytes queued for NULL unmap.
    UINT64 UnmapIdleChunks(ULONGLONG nowMs, bool forceAllUnpinned = false) noexcept
    {
        if (hwFallback_ || !copyQueue_ || !resource_ || pool_core::IsProcessShuttingDown()) {
            return 0ull;
        }
        const UINT tilesPerChunk = static_cast<UINT>(chunkBytes_ / CardBufferHeapPool::kStepBytes);
        UINT64 unmappedBytes = 0ull;
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t c = 0u; c < chunks_.size(); ++c) {
            auto& ch = chunks_[c];
            if (ch.pinCount != 0u || !ch.tiles) {
                continue;
            }
            const bool matured =
                forceAllUnpinned ||
                (ch.idleSinceMs != 0ull && nowMs >= ch.idleSinceMs &&
                 (nowMs - ch.idleSinceMs) >= kIdleUnmapGraceMs);
            if (!matured) {
                continue;
            }
            if (!copyQueue_->QueueTileUnmap(
                    resource_, static_cast<UINT>(c) * tilesPerChunk, tilesPerChunk, ch.tiles)) {
                continue;
            }
            ch.tiles.reset();
            if (chunkMappedFlags_) {
                chunkMappedFlags_[c].store(0u, std::memory_order_release);
            }
            ch.idleSinceMs = 0ull;
            if (mappedChunkCount_ > 0u) {
                --mappedChunkCount_;
            }
            ++totalChunksUnmapped_;
            unmappedBytes += chunkBytes_;
        }
        return unmappedBytes;
    }

    UINT64 MappedChunkCount() const noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return hwFallback_ ? static_cast<UINT64>(chunks_.size()) : mappedChunkCount_;
    }

    UINT64 PeakMappedChunkCount() const noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return hwFallback_ ? static_cast<UINT64>(chunks_.size()) : peakMappedChunkCount_;
    }

    UINT64 MappedBytes() const noexcept
    {
        return MappedChunkCount() * chunkBytes_;
    }

    UINT64 TotalChunksUnmapped() const noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return totalChunksUnmapped_;
    }

private:
    struct ChunkState {
        uint32_t pinCount = 0u;
        ULONGLONG idleSinceMs = 0ull;
        std::shared_ptr<CardBufferHeapPool::TileLease> tiles;
    };

    struct UnmapKeepAlive {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::vector<ChunkState> chunks;
    };

    SparseBuffer(
        ID3D12Device* device,
        std::shared_ptr<SparseCopyQueue> copyQueue,
        Microsoft::WRL::ComPtr<ID3D12Resource> resource,
        UINT64 totalBytes,
        UINT64 chunkBytes,
        CardBufferBudgetPool budgetPool,
        bool hwFallback) noexcept
        : device_(device),
          copyQueue_(std::move(copyQueue)),
          resource_(std::move(resource)),
          totalBytes_(totalBytes),
          chunkBytes_(chunkBytes),
          budgetPool_(budgetPool),
          hwFallback_(hwFallback),
          unmapKeepAlive_(hwFallback ? nullptr : new (std::nothrow) UnmapKeepAlive),
          chunks_(static_cast<size_t>(totalBytes / chunkBytes)),
          chunkMappedFlags_(new (std::nothrow) std::atomic<uint8_t>[static_cast<size_t>(totalBytes / chunkBytes)])
    {
        if (chunkMappedFlags_) {
            for (size_t i = 0u; i < chunks_.size(); ++i) {
                chunkMappedFlags_[i].store(0u, std::memory_order_relaxed);
            }
        }
    }

    void RollbackPins(size_t firstChunk, size_t lastChunk) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        RollbackPinsLocked(firstChunk, lastChunk);
    }

    void RollbackPinsLocked(size_t firstChunk, size_t lastChunk) noexcept
    {
        const ULONGLONG nowMs = ::GetTickCount64();
        for (size_t c = firstChunk; c <= lastChunk; ++c) {
            if (chunks_[c].pinCount > 0u) {
                --chunks_[c].pinCount;
                if (chunks_[c].pinCount == 0u) {
                    chunks_[c].idleSinceMs = nowMs;
                }
            }
        }
    }

    ID3D12Device* device_ = nullptr;
    std::shared_ptr<SparseCopyQueue> copyQueue_;
    Microsoft::WRL::ComPtr<ID3D12Resource> resource_;
    UINT64 totalBytes_ = 0ull;
    UINT64 chunkBytes_ = 0ull;
    CardBufferBudgetPool budgetPool_ = CardBufferBudgetPool::Geometry;
    bool hwFallback_ = false;
    mutable std::mutex mutex_;
    std::unique_ptr<UnmapKeepAlive> unmapKeepAlive_;
    std::vector<ChunkState> chunks_;
    std::unique_ptr<std::atomic<uint8_t>[]> chunkMappedFlags_;
    UINT64 mappedChunkCount_ = 0ull;
    UINT64 peakMappedChunkCount_ = 0ull;
    UINT64 totalChunksUnmapped_ = 0ull;
};

struct AsSlabPoolStats {
    UINT64 liveSlabs = 0ull;
    UINT64 slabBackingBytes = 0ull;
    UINT64 packedUsedBytes = 0ull;
    UINT64 packedLeaseCount = 0ull;
    UINT64 standaloneCount = 0ull;
    UINT64 standaloneBytes = 0ull;
};

// 256-byte packed 2 MiB Acceleration Structure slab allocator (P08:
// 2 MiB placed slabs, > 1 MiB standalone buffers, first-fit coalescing free-list).
// Eliminates per-BLAS 64 KiB CreateCommittedResource alignment waste and halves slab tail waste.
class AsSlabPool final {
public:
    static constexpr UINT64 kSlabBytes = 2ull * 1024ull * 1024ull;
    static constexpr UINT64 kStandaloneThresholdBytes = 1ull * 1024ull * 1024ull;
    static constexpr UINT64 kAsAlignBytes = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT; // 256
    static constexpr size_t kMaxSpareEmptySlabs = 1u;

    struct Impl;

    struct SlabBlock {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        D3D12_GPU_VIRTUAL_ADDRESS baseGpuVa = 0ull;
        CoalescingFreeList freeList;

        ~SlabBlock() noexcept
        {
            pool_core::SafeReleaseComOnTeardown(resource);
        }
    };

    class Lease final {
    public:
        Lease(
            std::weak_ptr<Impl> poolWeak,
            std::shared_ptr<SlabBlock> slab,
            Microsoft::WRL::ComPtr<ID3D12Resource> resource,
            UINT64 offsetBytes,
            UINT64 sizeBytes,
            D3D12_GPU_VIRTUAL_ADDRESS gpuVa,
            bool isStandalone) noexcept
            : poolWeak_(std::move(poolWeak)),
              slab_(std::move(slab)),
              resource_(std::move(resource)),
              offsetBytes_(offsetBytes),
              sizeBytes_(sizeBytes),
              gpuVa_(gpuVa),
              isStandalone_(isStandalone)
        {
        }

        ~Lease() noexcept;

        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;

        [[nodiscard]] ID3D12Resource* Resource() const noexcept { return resource_.Get(); }
        [[nodiscard]] const Microsoft::WRL::ComPtr<ID3D12Resource>& ResourceComPtr() const noexcept
        {
            return resource_;
        }
        [[nodiscard]] UINT64 OffsetBytes() const noexcept { return offsetBytes_; }
        [[nodiscard]] UINT64 SizeBytes() const noexcept { return sizeBytes_; }
        [[nodiscard]] D3D12_GPU_VIRTUAL_ADDRESS GpuVa() const noexcept { return gpuVa_; }
        [[nodiscard]] bool IsStandalone() const noexcept { return isStandalone_; }

    private:
        std::weak_ptr<Impl> poolWeak_;
        std::shared_ptr<SlabBlock> slab_;
        Microsoft::WRL::ComPtr<ID3D12Resource> resource_;
        UINT64 offsetBytes_ = 0ull;
        UINT64 sizeBytes_ = 0ull;
        D3D12_GPU_VIRTUAL_ADDRESS gpuVa_ = 0ull;
        bool isStandalone_ = false;
    };

    struct Impl : std::enable_shared_from_this<Impl> {
        std::mutex mutex;
        std::vector<std::shared_ptr<SlabBlock>> slabs;
        UINT64 packedUsedBytes = 0ull;
        UINT64 packedLeaseCount = 0ull;
        UINT64 standaloneCount = 0ull;
        UINT64 standaloneBytes = 0ull;

        void ReleaseLease(
            const std::shared_ptr<SlabBlock>& slab,
            UINT64 offsetBytes,
            UINT64 sizeBytes,
            bool isStandalone) noexcept
        {
            if (pool_core::IsProcessShuttingDown()) {
                return;
            }
            std::vector<std::shared_ptr<SlabBlock>> toDrop;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (isStandalone) {
                    if (standaloneCount > 0ull) --standaloneCount;
                    standaloneBytes = (standaloneBytes >= sizeBytes) ? (standaloneBytes - sizeBytes) : 0ull;
                    return;
                }
                if (slab) {
                    slab->freeList.Free(offsetBytes, sizeBytes);
                }
                if (packedLeaseCount > 0ull) --packedLeaseCount;
                packedUsedBytes = (packedUsedBytes >= sizeBytes) ? (packedUsedBytes - sizeBytes) : 0ull;
                CollectExcessEmptySlabsLocked(kMaxSpareEmptySlabs, toDrop);
            }
            toDrop.clear();
        }

        void CollectExcessEmptySlabsLocked(
            size_t keepSpare, std::vector<std::shared_ptr<SlabBlock>>& outDrop) noexcept
        {
            size_t emptySeen = 0u;
            for (auto it = slabs.begin(); it != slabs.end();) {
                if (*it && (*it)->freeList.IsEmpty()) {
                    ++emptySeen;
                    if (emptySeen > keepSpare) {
                        try {
                            outDrop.push_back(std::move(*it));
                        } catch (...) {
                        }
                        it = slabs.erase(it);
                        continue;
                    }
                }
                ++it;
            }
        }
    };

    AsSlabPool() noexcept : impl_(std::make_shared<Impl>()) {}

    std::shared_ptr<Lease> Allocate(ID3D12Device* device, UINT64 requestedBytes) noexcept
    {
        if (!device || requestedBytes == 0ull || !impl_ || pool_core::IsProcessShuttingDown()) {
            return nullptr;
        }
        const UINT64 alignedBytes = AlignUpU64(requestedBytes, kAsAlignBytes);

        // Oversized AS (> 2 MiB): dedicated placed/committed buffer directly from CardBufferHeapPool.
        if (alignedBytes > kStandaloneThresholdBytes) {
            Microsoft::WRL::ComPtr<ID3D12Resource> res;
            if (FAILED(CardBufferHeapPool::Instance().CreatePlacedBuffer(
                    device,
                    alignedBytes,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                    CardBufferBudgetPool::RayTracing,
                    res)) || !res) {
                return nullptr;
            }
            const D3D12_GPU_VIRTUAL_ADDRESS va = res->GetGPUVirtualAddress();
            {
                std::lock_guard<std::mutex> lock(impl_->mutex);
                ++impl_->standaloneCount;
                impl_->standaloneBytes += alignedBytes;
            }
            try {
                return std::make_shared<Lease>(
                    impl_, nullptr, std::move(res), 0ull, alignedBytes, va, /*isStandalone=*/true);
            } catch (...) {
                impl_->ReleaseLease(nullptr, 0ull, alignedBytes, /*isStandalone=*/true);
                return nullptr;
            }
        }

        auto tryAllocateInExistingLocked = [&](std::shared_ptr<SlabBlock>& outSlab, UINT64& outOff) noexcept -> bool {
            // Fullest-slab-first packing so sparse slabs drain to empty and return to CardBufferHeapPool.
            size_t bestIdx = impl_->slabs.size();
            UINT64 bestFree = UINT64_MAX;
            for (size_t i = 0u; i < impl_->slabs.size(); ++i) {
                const auto& s = impl_->slabs[i];
                if (!s || s->freeList.FreeBytes() < alignedBytes) continue;
                if (s->freeList.FreeBytes() < bestFree) {
                    bestFree = s->freeList.FreeBytes();
                    bestIdx = i;
                }
            }
            if (bestIdx < impl_->slabs.size() &&
                impl_->slabs[bestIdx]->freeList.Allocate(alignedBytes, kAsAlignBytes, outOff)) {
                outSlab = impl_->slabs[bestIdx];
                return true;
            }
            for (size_t i = 0u; i < impl_->slabs.size(); ++i) {
                if (i == bestIdx || !impl_->slabs[i]) continue;
                if (impl_->slabs[i]->freeList.FreeBytes() >= alignedBytes &&
                    impl_->slabs[i]->freeList.Allocate(alignedBytes, kAsAlignBytes, outOff)) {
                    outSlab = impl_->slabs[i];
                    return true;
                }
            }
            return false;
        };

        std::shared_ptr<SlabBlock> chosenSlab;
        UINT64 chosenOffset = 0ull;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (tryAllocateInExistingLocked(chosenSlab, chosenOffset)) {
                impl_->packedUsedBytes += alignedBytes;
                ++impl_->packedLeaseCount;
            }
        }

        if (!chosenSlab) {
            Microsoft::WRL::ComPtr<ID3D12Resource> slabRes;
            if (FAILED(CardBufferHeapPool::Instance().CreatePlacedBuffer(
                    device,
                    kSlabBytes,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                    CardBufferBudgetPool::RayTracing,
                    slabRes)) || !slabRes) {
                return nullptr;
            }
            auto newSlab = std::make_shared<SlabBlock>();
            newSlab->baseGpuVa = slabRes->GetGPUVirtualAddress();
            newSlab->resource = std::move(slabRes);
            newSlab->freeList.Reset(kSlabBytes);

            std::shared_ptr<SlabBlock> discard;
            {
                std::lock_guard<std::mutex> lock(impl_->mutex);
                if (tryAllocateInExistingLocked(chosenSlab, chosenOffset)) {
                    impl_->packedUsedBytes += alignedBytes;
                    ++impl_->packedLeaseCount;
                    discard = std::move(newSlab);
                } else if (newSlab->freeList.Allocate(alignedBytes, kAsAlignBytes, chosenOffset)) {
                    try {
                        impl_->slabs.push_back(newSlab);
                        impl_->packedUsedBytes += alignedBytes;
                        ++impl_->packedLeaseCount;
                        chosenSlab = std::move(newSlab);
                    } catch (...) {
                        newSlab->freeList.Free(chosenOffset, alignedBytes);
                        discard = std::move(newSlab);
                        return nullptr;
                    }
                } else {
                    discard = std::move(newSlab);
                    return nullptr;
                }
            }
            discard.reset();
        }

        const D3D12_GPU_VIRTUAL_ADDRESS va = chosenSlab->baseGpuVa + chosenOffset;
        auto resCopy = chosenSlab->resource;
        try {
            return std::make_shared<Lease>(
                impl_, std::move(chosenSlab), std::move(resCopy),
                chosenOffset, alignedBytes, va, /*isStandalone=*/false);
        } catch (...) {
            impl_->ReleaseLease(chosenSlab, chosenOffset, alignedBytes, /*isStandalone=*/false);
            return nullptr;
        }
    }

    void TrimEmptySlabs(size_t keepSpare = kMaxSpareEmptySlabs) noexcept
    {
        if (!impl_ || pool_core::IsProcessShuttingDown()) {
            return;
        }
        std::vector<std::shared_ptr<SlabBlock>> toDrop;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->CollectExcessEmptySlabsLocked(keepSpare, toDrop);
        }
        toDrop.clear();
    }

    void Clear() noexcept
    {
        if (!impl_) {
            return;
        }
        std::vector<std::shared_ptr<SlabBlock>> toDrop;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            toDrop.swap(impl_->slabs);
        }
        if (pool_core::IsProcessShuttingDown()) {
            for (auto& s : toDrop) {
                if (s) static_cast<void>(s->resource.Detach());
            }
        }
        toDrop.clear();
    }

    AsSlabPoolStats SnapshotStats() const noexcept
    {
        AsSlabPoolStats stats{};
        if (!impl_) {
            return stats;
        }
        std::lock_guard<std::mutex> lock(impl_->mutex);
        stats.liveSlabs = static_cast<UINT64>(impl_->slabs.size());
        stats.slabBackingBytes = stats.liveSlabs * kSlabBytes;
        stats.packedUsedBytes = impl_->packedUsedBytes;
        stats.packedLeaseCount = impl_->packedLeaseCount;
        stats.standaloneCount = impl_->standaloneCount;
        stats.standaloneBytes = impl_->standaloneBytes;
        return stats;
    }

private:
    std::shared_ptr<Impl> impl_;
};

inline AsSlabPool::Lease::~Lease() noexcept
{
    if (pool_core::IsProcessShuttingDown()) {
        static_cast<void>(resource_.Detach());
        return;
    }
    resource_.Reset();
    if (const auto pool = poolWeak_.lock()) {
        pool->ReleaseLease(slab_, offsetBytes_, sizeBytes_, isStandalone_);
    }
}

} // namespace pc_compat::memory
