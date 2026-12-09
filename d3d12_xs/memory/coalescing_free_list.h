#pragma once

#include <windows.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <map>
#include <utility>

namespace pc_compat::memory {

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

    // Best-fit allocation: smallest fitting recycled range first (ties go to
    // the lowest aligned start), then the smallest fitting virgin range.
    // The chosen range is front-split at the aligned start.
    bool AllocateBestFit(
        UINT64 sizeBytes, UINT64 alignMod, UINT64 alignRem,
        UINT64& outOffset, bool& outIsRecycled) noexcept
    {
        outOffset = 0ull;
        outIsRecycled = false;
        if (sizeBytes == 0ull || freeBytes_ < sizeBytes) {
            return false;
        }
        const UINT64 mod = (alignMod > 0ull) ? alignMod : 1ull;
        const UINT64 rem = alignRem % mod;

        auto chosen = freeRanges_.end();
        UINT64 chosenStart = 0ull;
        bool chosenRecycledStage = false;
        for (int stage = 0; stage < 2 && chosen == freeRanges_.end(); ++stage) {
            const bool wantRecycled = (stage == 0);
            UINT64 bestLeftover = UINT64_MAX;
            UINT64 bestStart = UINT64_MAX;
            for (auto it = freeRanges_.begin(); it != freeRanges_.end(); ++it) {
                const bool isRecycled = (it->second.freedSeq > 0ull);
                if (isRecycled != wantRecycled) {
                    continue;
                }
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
                const UINT64 leftover = rSize - delta - sizeBytes;
                if (leftover < bestLeftover || (leftover == bestLeftover && allocStart < bestStart)) {
                    bestLeftover = leftover;
                    bestStart = allocStart;
                    chosen = it;
                    chosenStart = allocStart;
                    chosenRecycledStage = wantRecycled;
                }
            }
        }
        if (chosen == freeRanges_.end()) {
            return false;
        }
        outIsRecycled = chosenRecycledStage || (chosenStart < highWaterOffset_);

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

    // Exact largest contiguous free range size (0 when nothing is free).
    [[nodiscard]] UINT64 MaxContiguousFreeBytes() const noexcept
    {
        UINT64 best = 0ull;
        for (const auto& kv : freeRanges_) {
            best = (std::max)(best, kv.second.size);
        }
        return best;
    }

    // Failure-safe Free: returns true only when the range was recorded.
    // The new node is inserted before any neighbor is merged away, so an
    // allocation failure leaves the list completely unchanged.
    bool TryFree(UINT64 offsetBytes, UINT64 sizeBytes) noexcept
    {
        if (sizeBytes == 0ull) {
            return false;
        }
        UINT64 mergedStart = offsetBytes;
        UINT64 mergedEnd = offsetBytes + sizeBytes;
        auto next = freeRanges_.lower_bound(offsetBytes);
        bool hasPrev = false;
        bool hasNext = false;
        std::map<UINT64, FreeBlock>::iterator prevIt{};
        std::map<UINT64, FreeBlock>::iterator nextIt{};
        if (next != freeRanges_.begin()) {
            prevIt = next;
            --prevIt;
            if (prevIt->first + prevIt->second.size == mergedStart) {
                mergedStart = prevIt->first;
                hasPrev = true;
            }
        }
        if (next != freeRanges_.end() && next->first == mergedEnd) {
            mergedEnd = next->first + next->second.size;
            hasNext = true;
            nextIt = next;
        }
        UINT64 seq = 0ull;
        bool resetHighWater = false;
        if (mergedStart == 0ull && mergedEnd == totalBytes_) {
            resetHighWater = true;
        } else if (mergedStart < highWaterOffset_) {
            seq = freeSeq_ + 1ull;
        }
        std::map<UINT64, FreeBlock>::iterator inserted{};
        try {
            auto [it, ok] = freeRanges_.emplace(
                offsetBytes, FreeBlock{offsetBytes, sizeBytes, 0ull});
            if (!ok) {
                return false;
            }
            inserted = it;
        } catch (...) {
            return false;
        }
        if (hasNext) {
            UnlinkBlock(&nextIt->second);
            freeRanges_.erase(nextIt);
            inserted->second.size = mergedEnd - offsetBytes;
        }
        if (resetHighWater) {
            highWaterOffset_ = 0ull;
        } else if (seq != 0ull) {
            freeSeq_ = seq;
        }
        if (hasPrev) {
            UnlinkBlock(&prevIt->second);
            prevIt->second.size = mergedEnd - mergedStart;
            prevIt->second.freedSeq = seq;
            LinkBlock(&prevIt->second, /*pushFront=*/false);
            freeRanges_.erase(inserted);
        } else {
            inserted->second.freedSeq = seq;
            LinkBlock(&inserted->second, /*pushFront=*/false);
        }
        freeBytes_ += sizeBytes;
        return true;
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

} // namespace pc_compat::memory
