#pragma once

// Included after ScarlettDescriptorBridge is complete. Keep the allocator
// independent of descriptor materialization so its real implementation can
// be exercised in standalone tests.
namespace pc_compat {

namespace descriptor_pool_detail {

struct DynamicFreeRuns {
    UINT largest = 0u;
    UINT bestStart = 0u;
    UINT bestLength = UINT_MAX;
};

// The caller holds the pool mutex. Walk runs a word at a time, including
// runs that cross word boundaries and the last partially used word.
inline DynamicFreeRuns InspectDynamicFreeRuns(std::span<const uint64_t> bits,
                                       UINT capacity, UINT requested) noexcept
{
    DynamicFreeRuns result{};
    for (UINT pos = 0u, freeLength = 0u; pos <= capacity;) {
        if (pos < capacity) {
            const UINT bit = pos & 63u;
            const UINT span = (std::min)(64u - bit, capacity - pos);
            const uint64_t word = bits[pos >> 6u] >> bit;
            if ((word & 1ull) == 0ull) {
                const UINT run = (std::min)(span, static_cast<UINT>(std::countr_zero(word)));
                pos += run;
                freeLength += run;
                continue;
            }
        }
        result.largest = (std::max)(result.largest, freeLength);
        if (freeLength >= requested && freeLength < result.bestLength) {
            result.bestStart = pos - freeLength;
            result.bestLength = freeLength;
            if (freeLength == requested) {
                break;
            }
        }
        if (pos == capacity) {
            break;
        }
        const UINT bit = pos & 63u;
        const UINT span = (std::min)(64u - bit, capacity - pos);
        pos += (std::min)(span, static_cast<UINT>(std::countr_one(bits[pos >> 6u] >> bit)));
        freeLength = 0u;
    }
    return result;
}

} // namespace descriptor_pool_detail

inline void ScarlettDescriptorBridge::DynamicTablePool::Init(UINT baseSlot, UINT size)
{
    base = baseSlot;
    capacity = size;
    cursor = 0u;
    const size_t words = (static_cast<size_t>(size) + 63u) >> 6u;
    takenBits.assign(words, 0ull);
    const UINT rem = size & 63u;
    if (rem != 0u && !takenBits.empty()) {
        takenBits.back() = ~((uint64_t{1} << rem) - 1ull);
    }
    freeCount.store(size, std::memory_order_relaxed);
    tooLong.store(UINT_MAX, std::memory_order_relaxed);
}

inline void ScarlettDescriptorBridge::DynamicTablePool::SetRange(UINT start, UINT count, bool set) noexcept
{
    UINT pos = start;
    UINT rem = count;
    while (rem > 0u) {
        const UINT wordIdx = pos >> 6u;
        const UINT bitIdx = pos & 63u;
        const UINT take = (std::min)(rem, 64u - bitIdx);
        const uint64_t mask = (take == 64u)
            ? ~uint64_t{0}
            : (((uint64_t{1} << take) - 1ull) << bitIdx);
        if (set) {
            takenBits[wordIdx] |= mask;
        } else {
            takenBits[wordIdx] &= ~mask;
        }
        pos += take;
        rem -= take;
    }
}

inline bool ScarlettDescriptorBridge::DynamicTablePool::AllocateDynamicSlice(
    UINT count, UINT& outBase, bool packExact) noexcept
{
    if (!count || count > capacity) {
        return false;
    }
    {
        std::lock_guard lock(mutex);
        if (TryAllocateLocked(count, outBase, packExact)) {
            return true;
        }
    }
    // Retire completed fence batches outside the pool mutex; lease destruction
    // returns slots through ReleaseDynamicSlice and may take this same mutex.
    const PressureDrainFn drain = s_pressureDrainFn.load(std::memory_order_acquire);
    if (drain) {
        s_pressureDrainCount.fetch_add(1u, std::memory_order_relaxed);
        drain(s_pressureDrainCtx.load(std::memory_order_acquire), count);
    }
    // A lease can retire between the failed allocation and this retry, even
    // without a registered pressure callback.
    std::lock_guard lock(mutex);
    return TryAllocateLocked(count, outBase, packExact);
}

inline bool ScarlettDescriptorBridge::DynamicTablePool::TryAllocateLocked(UINT count, UINT& outBase, bool packExact) noexcept
{
    const UINT size = capacity;
    if (!count || count > size || count >= tooLong.load(std::memory_order_relaxed) ||
        count > freeCount.load(std::memory_order_relaxed)) {
        return false;
    }
    const auto reserve = [&](UINT start, bool advanceCursor = true) noexcept {
        SetRange(start, count, true);
        freeCount.fetch_sub(count, std::memory_order_relaxed);
        if (advanceCursor) {
            cursor = (start + count) % size;
        }
        outBase = base + start;
    };
    // Use the tightest free run for small tables when the pool is under
    // pressure. This keeps longer runs available for contiguous tables.
    const UINT available = freeCount.load(std::memory_order_relaxed);
    if ((count <= 32u || (packExact && count <= 512u)) && available <= size / 8u) {
        const auto runs = descriptor_pool_detail::InspectDynamicFreeRuns(takenBits, size, count);
        if (runs.bestLength != UINT_MAX) {
            // Preserve the next-fit frontier for mid-sized exact snapshots.
            reserve(runs.bestStart, count <= 32u);
            return true;
        }
        tooLong.store(count, std::memory_order_release);
        return false;
    }
    const auto scan = [&](UINT first, UINT last) noexcept -> bool {
        if (last <= first || (last - first) < count) {
            return false;
        }
        UINT run = 0;
        UINT i = first;
        while (i < last) {
            const UINT wordIdx = i >> 6u;
            const UINT bitIdx = i & 63u;
            const UINT wordAvail = (std::min)(64u - bitIdx, last - i);
            uint64_t word = takenBits[wordIdx] >> bitIdx;
            if (wordAvail < 64u) {
                word |= (~uint64_t{0} << wordAvail);
            }
            if (word == 0ull) {
                if (run + wordAvail >= count) {
                    reserve(i - run);
                    return true;
                }
                run += wordAvail;
                i += wordAvail;
                continue;
            }
            if (word == ~uint64_t{0}) {
                run = 0u;
                i += wordAvail;
                continue;
            }
            UINT localPos = 0u;
            while (localPos < wordAvail) {
                const uint64_t shifted = word >> localPos;
                const UINT freeBits = (shifted == 0ull)
                    ? (wordAvail - localPos)
                    : (std::min)(static_cast<UINT>(std::countr_zero(shifted)), wordAvail - localPos);
                if (freeBits > 0u) {
                    if (run + freeBits >= count) {
                        reserve((i + localPos) - run);
                        return true;
                    }
                    run += freeBits;
                    localPos += freeBits;
                } else {
                    const uint64_t inv = ~shifted;
                    const UINT takenRun = (inv == 0ull)
                        ? (wordAvail - localPos)
                        : (std::min)(static_cast<UINT>(std::countr_zero(inv)), wordAvail - localPos);
                    run = 0u;
                    localPos += takenRun;
                }
            }
            i += wordAvail;
        }
        return false;
    };
    const UINT wrapEnd = (cursor <= size - (count - 1u)) ? (cursor + count - 1u) : size;
    if (scan(cursor, size) || (cursor != 0u && scan(0u, wrapEnd))) {
        return true;
    }
    const UINT prevTooLong = tooLong.load(std::memory_order_relaxed);
    if (count < prevTooLong) {
        tooLong.store(count, std::memory_order_release);
    }
    return false;
}

inline void ScarlettDescriptorBridge::DynamicTablePool::ReleaseDynamicSlice(UINT first, UINT count) noexcept
{
    if (!count || first < base) {
        return;
    }
    const UINT offset = first - base;
    std::lock_guard lock(mutex);
    if (offset > capacity || count > capacity - offset) {
        return;
    }
    // Reject duplicate or overlapping-invalid releases before modifying
    // either the bitmap or the free-count. The latter must never exceed capacity.
    for (UINT pos = offset, left = count; left != 0u;) {
        const UINT bit = pos & 63u;
        const UINT n = (std::min)(left, 64u - bit);
        const uint64_t mask = n == 64u ? ~uint64_t{0} :
            (((uint64_t{1} << n) - 1u) << bit);
        if ((takenBits[pos >> 6u] & mask) != mask) {
            OutputDebugStringA("Scarlett descriptor pool: invalid slice release\n");
            return;
        }
        pos += n;
        left -= n;
    }
    SetRange(offset, count, false);
    freeCount.fetch_add(count, std::memory_order_release);
    tooLong.store(UINT_MAX, std::memory_order_release);
}

} // namespace pc_compat
