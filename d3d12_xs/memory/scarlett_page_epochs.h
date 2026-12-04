#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>

namespace pc_compat {

// Lock-free 3-level atomic radix tree tracking monotonic CPU-write / DMA /
// remap / RO-guard-fault epochs at 4 KiB page granularity across the full
// 47-bit Windows x64 user-mode VA space [0, 128 TiB).
//
// Geometry (35 bits of 4 KiB page index = 13 + 12 + 10):
//   - L0: 8,192 static slots (bits [46..34], 16 GiB / slot; 64 KiB static).
//   - L1: 4,096 slots on demand (bits [33..22], 4 MiB / slot; 32 KiB / node).
//   - L2: 1,024 entries on demand (bits [21..12], 4 KiB / entry; 4 MiB / leaf),
//         plus a leaf-wide maxEpoch and 64 x 64 KiB blockMax summaries so a
//         clean <= 4 MiB buffer check is a single acquire atomic load (~2 ns).
//
// Concurrency contract:
//   - Readers are 100% lock-free and wait-free (acquire loads only).
//   - Writers allocate L1/L2 nodes lazily via CAS (loser frees immediately);
//     leaf epochs advance monotonically via CAS-max in strict bottom-up order:
//       pageEpoch[idx] (release) -> block64kMax[idx >> 4] (release) -> maxEpoch (release).
//   - Any allocation OOM or > 256 MiB bulk invalidation fails closed by
//     advancing globalEpoch_, guaranteeing zero silently lost dirty notifications.
class UmaPageEpochRadix final {
public:
    static constexpr uint64_t kPageBytes = 4096ull;
    static constexpr uint32_t kPageShift = 12u;
    static constexpr uint64_t kBlock64kBytes = 65536ull;
    static constexpr uint32_t kL2Bits = 10u; // 1024 x 4 KiB = 4 MiB
    static constexpr uint32_t kL1Bits = 12u; // 4096 x 4 MiB = 16 GiB
    static constexpr uint32_t kL0Bits = 13u; // 8192 x 16 GiB = 128 TiB
    static constexpr size_t kL2Entries = size_t{1u} << kL2Bits;
    static constexpr size_t kL1Entries = size_t{1u} << kL1Bits;
    static constexpr size_t kL0Entries = size_t{1u} << kL0Bits;
    static constexpr size_t kBlocksPerLeaf = kL2Entries / 16u; // 64 x 64 KiB
    static constexpr uint64_t kLeafBytes = uint64_t{kL2Entries} * kPageBytes; // 4 MiB
    static constexpr uint64_t kMaxAddressExclusive = uint64_t{1ull} << (kPageShift + kL2Bits + kL1Bits + kL0Bits);
    static constexpr uint64_t kMaxDirectStampRangeBytes = 256ull * 1024ull * 1024ull;

    UmaPageEpochRadix() noexcept = default;
    UmaPageEpochRadix(const UmaPageEpochRadix&) = delete;
    UmaPageEpochRadix& operator=(const UmaPageEpochRadix&) = delete;

    // Non-shared instances (e.g. standalone unit tests) clean up owned nodes on destruction.
    ~UmaPageEpochRadix() noexcept
    {
        for (size_t i = 0u; i < kL0Entries; ++i) {
            L1Node* l1 = root_[i].exchange(nullptr, std::memory_order_acq_rel);
            if (!l1) {
                continue;
            }
            for (size_t j = 0u; j < kL1Entries; ++j) {
                L2Leaf* l2 = l1->mid[j].exchange(nullptr, std::memory_order_acq_rel);
                delete l2;
            }
            delete l1;
        }
    }

    // Process-wide shared radix intentionally leaked so teardown never races with DllMain.
    static UmaPageEpochRadix& SharedInstance() noexcept
    {
        static auto* const s_instance = new UmaPageEpochRadix();
        return *s_instance;
    }

    [[nodiscard]] uint64_t CurrentEpoch() const noexcept
    {
        return epoch_.load(std::memory_order_acquire);
    }

    [[nodiscard]] uint64_t GlobalEpoch() const noexcept
    {
        return globalEpoch_.load(std::memory_order_acquire);
    }

    [[nodiscard]] uint64_t AdvanceEpoch() noexcept
    {
        return epoch_.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
    }

    // RAII guard for linearizable epoch advancement + stamping:
    // increments inFlightStamps_ BEFORE advancing epoch_ and decrements it AFTER
    // all page/range stamps for this epoch complete, allowing readers to snapshot a
    // quiescent epoch watermark via TrySnapshotQuiescentEpoch().
    class ScopedStamp final {
    public:
        explicit ScopedStamp(UmaPageEpochRadix& radix) noexcept
            : radix_(radix)
        {
            radix_.inFlightStamps_.fetch_add(1u, std::memory_order_seq_cst);
            epoch_ = radix_.epoch_.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
        }
        ~ScopedStamp() noexcept
        {
            radix_.inFlightStamps_.fetch_sub(1u, std::memory_order_release);
        }
        ScopedStamp(const ScopedStamp&) = delete;
        ScopedStamp& operator=(const ScopedStamp&) = delete;

        [[nodiscard]] uint64_t Epoch() const noexcept { return epoch_; }

    private:
        UmaPageEpochRadix& radix_;
        uint64_t epoch_ = 0ull;
    };

    // Snapshots a quiescent epoch watermark iff no ScopedStamp writer is concurrently
    // in flight. Any future writer will receive an epoch strictly greater than outEpoch,
    // so clean blocks verified <= outEpoch can safely advance their synced epoch to outEpoch.
    [[nodiscard]] bool TrySnapshotQuiescentEpoch(uint64_t& outEpoch) const noexcept
    {
        if (inFlightStamps_.load(std::memory_order_acquire) != 0u) {
            return false;
        }
        const uint64_t ep = epoch_.load(std::memory_order_seq_cst);
        if (inFlightStamps_.load(std::memory_order_seq_cst) != 0u) {
            return false;
        }
        if (epoch_.load(std::memory_order_acquire) != ep) {
            return false;
        }
        outEpoch = ep;
        return true;
    }

    void StampGlobal(uint64_t epoch) noexcept
    {
        if (epoch == 0ull) {
            return;
        }
        AdvanceMax(globalEpoch_, epoch);
    }

    void StampPage(uint64_t va, uint64_t epoch) noexcept
    {
        if (epoch == 0ull || va < 0x10000ull) {
            return;
        }
        const uint64_t page4k = va >> kPageShift;
        if (va >= kMaxAddressExclusive) {
            AdvanceMax(overflowEpoch_, epoch);
            return;
        }
        L2Leaf* const leaf = EnsureLeaf(page4k);
        if (!leaf) {
            // Fail closed on OOM: bump globalEpoch_ so no dirty write is ever lost.
            AdvanceMax(globalEpoch_, epoch);
            return;
        }
        const size_t l2Idx = static_cast<size_t>(page4k & (kL2Entries - 1u));
        AdvanceMax(leaf->pageEpoch[l2Idx], epoch);
        AdvanceMax(leaf->block64kMax[l2Idx >> 4u], epoch);
        AdvanceMax(leaf->maxEpoch, epoch);
    }

    // Batched stamping for GetWriteWatch / XMemCompatDrainAllWriteWatch output arrays.
    // Reuses the last resolved L2 leaf across spatially local 4 KiB pages.
    void StampPagesBatch(void* const* pages, size_t count, uint64_t epoch) noexcept
    {
        if (!pages || count == 0u || epoch == 0ull) {
            return;
        }
        uint64_t cachedLeafKey = UINT64_MAX;
        L2Leaf* cachedLeaf = nullptr;
        for (size_t i = 0u; i < count; ++i) {
            const uint64_t va = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pages[i]));
            if (va < 0x10000ull) {
                continue;
            }
            if (va >= kMaxAddressExclusive) {
                AdvanceMax(overflowEpoch_, epoch);
                continue;
            }
            const uint64_t page4k = va >> kPageShift;
            const uint64_t leafKey = page4k >> kL2Bits;
            if (leafKey != cachedLeafKey) {
                cachedLeafKey = leafKey;
                cachedLeaf = EnsureLeaf(page4k);
            }
            if (!cachedLeaf) {
                AdvanceMax(globalEpoch_, epoch);
                continue;
            }
            const size_t l2Idx = static_cast<size_t>(page4k & (kL2Entries - 1u));
            AdvanceMax(cachedLeaf->pageEpoch[l2Idx], epoch);
            AdvanceMax(cachedLeaf->block64kMax[l2Idx >> 4u], epoch);
            AdvanceMax(cachedLeaf->maxEpoch, epoch);
        }
    }

    void StampRange(uint64_t startVa, uint64_t byteSize, uint64_t epoch) noexcept
    {
        if (epoch == 0ull || startVa < 0x10000ull || byteSize == 0ull) {
            return;
        }
        if (byteSize > kMaxDirectStampRangeBytes || byteSize > UINT64_MAX - startVa) {
            AdvanceMax(globalEpoch_, epoch);
            return;
        }
        const uint64_t firstPage = startVa >> kPageShift;
        const uint64_t lastPage = (startVa + byteSize - 1ull) >> kPageShift;
        if ((lastPage << kPageShift) >= kMaxAddressExclusive) {
            AdvanceMax(overflowEpoch_, epoch);
            if ((firstPage << kPageShift) >= kMaxAddressExclusive) {
                return;
            }
        }
        const uint64_t clampedLast = (std::min)(lastPage, (kMaxAddressExclusive >> kPageShift) - 1ull);
        uint64_t curPage = firstPage;
        while (curPage <= clampedLast) {
            L2Leaf* const leaf = EnsureLeaf(curPage);
            if (!leaf) {
                AdvanceMax(globalEpoch_, epoch);
                return;
            }
            const uint64_t leafBasePage = curPage & ~uint64_t{kL2Entries - 1u};
            const uint64_t leafEndPage = (std::min)(clampedLast, leafBasePage + (kL2Entries - 1u));
            const size_t startIdx = static_cast<size_t>(curPage - leafBasePage);
            const size_t endIdx = static_cast<size_t>(leafEndPage - leafBasePage);
            for (size_t idx = startIdx; idx <= endIdx; ++idx) {
                AdvanceMax(leaf->pageEpoch[idx], epoch);
            }
            const size_t firstBlk = startIdx >> 4u;
            const size_t lastBlk = endIdx >> 4u;
            for (size_t b = firstBlk; b <= lastBlk; ++b) {
                AdvanceMax(leaf->block64kMax[b], epoch);
            }
            AdvanceMax(leaf->maxEpoch, epoch);
            if (leafEndPage == clampedLast) {
                break;
            }
            curPage = leafEndPage + 1ull;
        }
    }

    // Pre-allocates L1/L2 leaves for [startVa, startVa + byteSize) outside VEH/RT paths
    // so StampRangeNoAlloc can execute strictly wait-free with zero heap lock acquisitions.
    bool EnsureRangeAllocated(uint64_t startVa, uint64_t byteSize) noexcept
    {
        if (startVa < 0x10000ull || byteSize == 0ull ||
            byteSize > kMaxDirectStampRangeBytes || byteSize > UINT64_MAX - startVa) {
            return false;
        }
        const uint64_t firstPage = startVa >> kPageShift;
        const uint64_t lastPage = (startVa + byteSize - 1ull) >> kPageShift;
        if ((firstPage << kPageShift) >= kMaxAddressExclusive) {
            return false;
        }
        const uint64_t clampedLast = (std::min)(lastPage, (kMaxAddressExclusive >> kPageShift) - 1ull);
        uint64_t curPage = firstPage;
        bool allOk = true;
        while (curPage <= clampedLast) {
            if (!EnsureLeaf(curPage)) {
                allOk = false;
            }
            const uint64_t leafBasePage = curPage & ~uint64_t{kL2Entries - 1u};
            const uint64_t leafEndPage = (std::min)(clampedLast, leafBasePage + (kL2Entries - 1u));
            if (leafEndPage == clampedLast) {
                break;
            }
            curPage = leafEndPage + 1ull;
        }
        return allOk;
    }

    // Strictly wait-free, zero-allocation stamp safe to invoke from a Windows VEH handler.
    // Falls back fail-closed to globalEpoch_ if any covering L2 leaf was not pre-allocated.
    void StampRangeNoAlloc(uint64_t startVa, uint64_t byteSize, uint64_t epoch) noexcept
    {
        if (epoch == 0ull || startVa < 0x10000ull || byteSize == 0ull) {
            return;
        }
        if (byteSize > kMaxDirectStampRangeBytes || byteSize > UINT64_MAX - startVa) {
            AdvanceMax(globalEpoch_, epoch);
            return;
        }
        const uint64_t firstPage = startVa >> kPageShift;
        const uint64_t lastPage = (startVa + byteSize - 1ull) >> kPageShift;
        if ((lastPage << kPageShift) >= kMaxAddressExclusive) {
            AdvanceMax(overflowEpoch_, epoch);
            if ((firstPage << kPageShift) >= kMaxAddressExclusive) {
                return;
            }
        }
        const uint64_t clampedLast = (std::min)(lastPage, (kMaxAddressExclusive >> kPageShift) - 1ull);
        uint64_t curPage = firstPage;
        while (curPage <= clampedLast) {
            const uint64_t leafBasePage = curPage & ~uint64_t{kL2Entries - 1u};
            const uint64_t leafEndPage = (std::min)(clampedLast, leafBasePage + (kL2Entries - 1u));
            L2Leaf* const leaf = const_cast<L2Leaf*>(FindLeaf(curPage));
            if (!leaf) {
                AdvanceMax(globalEpoch_, epoch);
                return;
            }
            const size_t startIdx = static_cast<size_t>(curPage - leafBasePage);
            const size_t endIdx = static_cast<size_t>(leafEndPage - leafBasePage);
            for (size_t idx = startIdx; idx <= endIdx; ++idx) {
                AdvanceMax(leaf->pageEpoch[idx], epoch);
            }
            const size_t firstBlk = startIdx >> 4u;
            const size_t lastBlk = endIdx >> 4u;
            for (size_t b = firstBlk; b <= lastBlk; ++b) {
                AdvanceMax(leaf->block64kMax[b], epoch);
            }
            AdvanceMax(leaf->maxEpoch, epoch);
            if (leafEndPage == clampedLast) {
                break;
            }
            curPage = leafEndPage + 1ull;
        }
    }

    // Stamps ONLY already-allocated L2 leaves overlapping [startVa, startVa + byteSize)
    // with zero heap allocations and without bumping globalEpoch_ for untracked regions.
    // Callers rely on tracked UMA buffers pre-allocating their covering L2 leaves via
    // EnsureRangeAllocated before marking any buffer landed/clean.
    void StampRangeExistingLeavesOnly(uint64_t startVa, uint64_t byteSize, uint64_t epoch) noexcept
    {
        if (epoch == 0ull || startVa < 0x10000ull || byteSize == 0ull) {
            return;
        }
        if (byteSize > kMaxDirectStampRangeBytes || byteSize > UINT64_MAX - startVa) {
            AdvanceMax(globalEpoch_, epoch);
            return;
        }
        const uint64_t firstPage = startVa >> kPageShift;
        const uint64_t lastPage = (startVa + byteSize - 1ull) >> kPageShift;
        if ((lastPage << kPageShift) >= kMaxAddressExclusive) {
            AdvanceMax(overflowEpoch_, epoch);
            if ((firstPage << kPageShift) >= kMaxAddressExclusive) {
                return;
            }
        }
        const uint64_t clampedLast = (std::min)(lastPage, (kMaxAddressExclusive >> kPageShift) - 1ull);
        constexpr uint64_t kL1SpanPages = uint64_t{1ull} << (kL1Bits + kL2Bits);
        uint64_t curPage = firstPage;
        while (curPage <= clampedLast) {
            const size_t l0Idx = static_cast<size_t>((curPage >> (kL2Bits + kL1Bits)) & (kL0Entries - 1u));
            const L1Node* const l1 = root_[l0Idx].load(std::memory_order_acquire);
            if (!l1) {
                const uint64_t l1EndPage = (curPage & ~(kL1SpanPages - 1ull)) + (kL1SpanPages - 1ull);
                if (l1EndPage >= clampedLast) {
                    break;
                }
                curPage = l1EndPage + 1ull;
                continue;
            }
            const uint64_t leafBasePage = curPage & ~uint64_t{kL2Entries - 1u};
            const uint64_t leafEndPage = (std::min)(clampedLast, leafBasePage + (kL2Entries - 1u));
            const size_t l1Idx = static_cast<size_t>((curPage >> kL2Bits) & (kL1Entries - 1u));
            L2Leaf* const leaf = l1->mid[l1Idx].load(std::memory_order_acquire);
            if (leaf) {
                const size_t startIdx = static_cast<size_t>(curPage - leafBasePage);
                const size_t endIdx = static_cast<size_t>(leafEndPage - leafBasePage);
                for (size_t idx = startIdx; idx <= endIdx; ++idx) {
                    AdvanceMax(leaf->pageEpoch[idx], epoch);
                }
                const size_t firstBlk = startIdx >> 4u;
                const size_t lastBlk = endIdx >> 4u;
                for (size_t b = firstBlk; b <= lastBlk; ++b) {
                    AdvanceMax(leaf->block64kMax[b], epoch);
                }
                AdvanceMax(leaf->maxEpoch, epoch);
            }
            if (leafEndPage == clampedLast) {
                break;
            }
            curPage = leafEndPage + 1ull;
        }
    }

    // Lock-free O(1) clean check per 4 MiB leaf (or 64 KiB block).
    [[nodiscard]] uint64_t RangeMaxEpoch(uint64_t startVa, uint64_t byteSize) const noexcept
    {
        uint64_t best = globalEpoch_.load(std::memory_order_acquire);
        if (startVa < 0x10000ull || byteSize == 0ull) {
            return best;
        }
        if (byteSize > UINT64_MAX - startVa) {
            return (std::max)(best, overflowEpoch_.load(std::memory_order_acquire));
        }
        const uint64_t firstPage = startVa >> kPageShift;
        const uint64_t lastPage = (startVa + byteSize - 1ull) >> kPageShift;
        if ((lastPage << kPageShift) >= kMaxAddressExclusive) {
            best = (std::max)(best, overflowEpoch_.load(std::memory_order_acquire));
            if ((firstPage << kPageShift) >= kMaxAddressExclusive) {
                return best;
            }
        }
        const uint64_t clampedLast = (std::min)(lastPage, (kMaxAddressExclusive >> kPageShift) - 1ull);
        uint64_t curPage = firstPage;
        while (curPage <= clampedLast) {
            const uint64_t leafBasePage = curPage & ~uint64_t{kL2Entries - 1u};
            const uint64_t leafEndPage = (std::min)(clampedLast, leafBasePage + (kL2Entries - 1u));
            const L2Leaf* const leaf = FindLeaf(curPage);
            if (leaf) {
                const uint64_t leafMax = leaf->maxEpoch.load(std::memory_order_acquire);
                if (leafMax > best) {
                    const size_t startIdx = static_cast<size_t>(curPage - leafBasePage);
                    const size_t endIdx = static_cast<size_t>(leafEndPage - leafBasePage);
                    if (startIdx == 0u && endIdx == (kL2Entries - 1u)) {
                        best = leafMax;
                    } else {
                        size_t idx = startIdx;
                        while (idx <= endIdx) {
                            const size_t blk = idx >> 4u;
                            const size_t blkStart = blk << 4u;
                            const size_t blkEnd = (std::min)(endIdx, blkStart + 15u);
                            const uint64_t blkMax = leaf->block64kMax[blk].load(std::memory_order_acquire);
                            if (blkMax > best) {
                                if (idx == blkStart && blkEnd == blkStart + 15u) {
                                    best = blkMax;
                                } else {
                                    for (size_t p = idx; p <= blkEnd; ++p) {
                                        const uint64_t pe = leaf->pageEpoch[p].load(std::memory_order_acquire);
                                        if (pe > best) {
                                            best = pe;
                                        }
                                    }
                                }
                            }
                            idx = blkEnd + 1u;
                        }
                    }
                }
            }
            if (leafEndPage == clampedLast) {
                break;
            }
            curPage = leafEndPage + 1ull;
        }
        return best;
    }

    // Invokes onDirty4k(uint64_t page4kVa, uint64_t pageEpoch) in ascending VA
    // order for every 4 KiB page in [startVa, startVa + byteSize) whose dirty
    // epoch is strictly greater than sinceEpoch.
    template <typename Fn>
    void ForEachDirtyPageSince(
        uint64_t startVa,
        uint64_t byteSize,
        uint64_t sinceEpoch,
        Fn&& onDirty4k) const noexcept
    {
        if (startVa < 0x10000ull || byteSize == 0ull || byteSize > UINT64_MAX - startVa) {
            return;
        }
        const uint64_t firstPage = startVa >> kPageShift;
        const uint64_t lastPage = (startVa + byteSize - 1ull) >> kPageShift;
        const uint64_t gEpoch = globalEpoch_.load(std::memory_order_acquire);
        if (gEpoch > sinceEpoch) {
            for (uint64_t p = firstPage; p <= lastPage; ++p) {
                onDirty4k(p << kPageShift, gEpoch);
                if (p == lastPage) {
                    break;
                }
            }
            return;
        }
        if ((lastPage << kPageShift) >= kMaxAddressExclusive) {
            const uint64_t ovEpoch = overflowEpoch_.load(std::memory_order_acquire);
            if (ovEpoch > sinceEpoch) {
                for (uint64_t p = firstPage; p <= lastPage; ++p) {
                    onDirty4k(p << kPageShift, ovEpoch);
                    if (p == lastPage) {
                        break;
                    }
                }
                return;
            }
            if ((firstPage << kPageShift) >= kMaxAddressExclusive) {
                return;
            }
        }
        const uint64_t clampedLast = (std::min)(lastPage, (kMaxAddressExclusive >> kPageShift) - 1ull);
        uint64_t curPage = firstPage;
        while (curPage <= clampedLast) {
            const uint64_t leafBasePage = curPage & ~uint64_t{kL2Entries - 1u};
            const uint64_t leafEndPage = (std::min)(clampedLast, leafBasePage + (kL2Entries - 1u));
            const L2Leaf* const leaf = FindLeaf(curPage);
            if (leaf && leaf->maxEpoch.load(std::memory_order_acquire) > sinceEpoch) {
                const size_t startIdx = static_cast<size_t>(curPage - leafBasePage);
                const size_t endIdx = static_cast<size_t>(leafEndPage - leafBasePage);
                size_t idx = startIdx;
                while (idx <= endIdx) {
                    const size_t blk = idx >> 4u;
                    const size_t blkStart = blk << 4u;
                    const size_t blkEnd = (std::min)(endIdx, blkStart + 15u);
                    if (leaf->block64kMax[blk].load(std::memory_order_acquire) > sinceEpoch) {
                        for (size_t p = idx; p <= blkEnd; ++p) {
                            const uint64_t pe = leaf->pageEpoch[p].load(std::memory_order_acquire);
                            if (pe > sinceEpoch) {
                                onDirty4k((leafBasePage + static_cast<uint64_t>(p)) << kPageShift, pe);
                            }
                        }
                    }
                    idx = blkEnd + 1u;
                }
            }
            if (leafEndPage == clampedLast) {
                break;
            }
            curPage = leafEndPage + 1ull;
        }
    }

    [[nodiscard]] size_t EstimatedMemoryBytes() const noexcept
    {
        return sizeof(*this) + allocatedBytes_.load(std::memory_order_relaxed);
    }

private:
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
    struct alignas(64) L2Leaf {
        std::atomic<uint64_t> maxEpoch{0ull};
        std::array<std::atomic<uint64_t>, kBlocksPerLeaf> block64kMax{};
        std::array<std::atomic<uint64_t>, kL2Entries> pageEpoch{};
    };

    struct L1Node {
        std::array<std::atomic<L2Leaf*>, kL1Entries> mid{};
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    static void AdvanceMax(std::atomic<uint64_t>& target, uint64_t value) noexcept
    {
        uint64_t cur = target.load(std::memory_order_relaxed);
        while (cur < value &&
               !target.compare_exchange_weak(
                   cur, value, std::memory_order_release, std::memory_order_relaxed)) {
        }
    }

    [[nodiscard]] const L2Leaf* FindLeaf(uint64_t page4k) const noexcept
    {
        const size_t l0Idx = static_cast<size_t>((page4k >> (kL2Bits + kL1Bits)) & (kL0Entries - 1u));
        const L1Node* const l1 = root_[l0Idx].load(std::memory_order_acquire);
        if (!l1) {
            return nullptr;
        }
        const size_t l1Idx = static_cast<size_t>((page4k >> kL2Bits) & (kL1Entries - 1u));
        return l1->mid[l1Idx].load(std::memory_order_acquire);
    }

    [[nodiscard]] L2Leaf* EnsureLeaf(uint64_t page4k) noexcept
    {
        const size_t l0Idx = static_cast<size_t>((page4k >> (kL2Bits + kL1Bits)) & (kL0Entries - 1u));
        L1Node* l1 = root_[l0Idx].load(std::memory_order_acquire);
        if (!l1) {
            L1Node* fresh = new (std::nothrow) L1Node();
            if (!fresh) {
                return nullptr;
            }
            L1Node* expected = nullptr;
            if (root_[l0Idx].compare_exchange_strong(
                    expected, fresh, std::memory_order_release, std::memory_order_acquire)) {
                l1 = fresh;
                allocatedBytes_.fetch_add(sizeof(L1Node), std::memory_order_relaxed);
            } else {
                delete fresh;
                l1 = expected;
            }
        }
        const size_t l1Idx = static_cast<size_t>((page4k >> kL2Bits) & (kL1Entries - 1u));
        L2Leaf* leaf = l1->mid[l1Idx].load(std::memory_order_acquire);
        if (!leaf) {
            L2Leaf* fresh = new (std::nothrow) L2Leaf();
            if (!fresh) {
                return nullptr;
            }
            L2Leaf* expected = nullptr;
            if (l1->mid[l1Idx].compare_exchange_strong(
                    expected, fresh, std::memory_order_release, std::memory_order_acquire)) {
                leaf = fresh;
                allocatedBytes_.fetch_add(sizeof(L2Leaf), std::memory_order_relaxed);
            } else {
                delete fresh;
                leaf = expected;
            }
        }
        return leaf;
    }

    std::atomic<uint64_t> epoch_{1ull};
    std::atomic<uint32_t> inFlightStamps_{0u};
    std::atomic<uint64_t> globalEpoch_{0ull};
    std::atomic<uint64_t> overflowEpoch_{0ull};
    std::atomic<size_t> allocatedBytes_{0u};
    std::array<std::atomic<L1Node*>, kL0Entries> root_{};
};

} // namespace pc_compat
