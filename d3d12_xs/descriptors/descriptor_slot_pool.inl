#pragma once

// Included after ScarlettDescriptorBridge is complete. The pool owns one
// exact free-run index; no secondary bitmap, next-fit cursor or failed-size
// cache. All metadata is allocated at Init, never on the retirement path.
namespace pc_compat {

inline void ScarlettDescriptorBridge::DynamicTablePool::Init(UINT baseSlot, UINT size)
{
    base = baseSlot;
    capacity = size;
    runs_.assign(size, {});
    endTags_.assign(size, 0u);
    lengthHeads_.assign(size_t{size} + 1u, kNone);
    lengthBits_.assign((size_t{size} + 64u) / 64u, 0ull);
    nonemptyWords_.assign((lengthBits_.size() + 63u) / 64u, 0ull);
    if (size) InsertFreeRun(0u, size);
    freeCount.store(size, std::memory_order_relaxed);
}

inline void ScarlettDescriptorBridge::DynamicTablePool::MarkLength(UINT length, bool present) noexcept
{
    const UINT word = length >> 6u;
    const uint64_t bit = uint64_t{1} << (length & 63u);
    if (present) lengthBits_[word] |= bit;
    else lengthBits_[word] &= ~bit;
    const uint64_t summaryBit = uint64_t{1} << (word & 63u);
    if (lengthBits_[word]) nonemptyWords_[word >> 6u] |= summaryBit;
    else nonemptyWords_[word >> 6u] &= ~summaryBit;
}

inline void ScarlettDescriptorBridge::DynamicTablePool::InsertFreeRun(UINT start, UINT length) noexcept
{
    const UINT head = lengthHeads_[length];
    runs_[start] = Run{length, kNone, head};
    endTags_[start + length - 1u] = length;
    if (head != kNone) runs_[head].prev = start;
    else MarkLength(length, true);
    lengthHeads_[length] = start;
}

inline void ScarlettDescriptorBridge::DynamicTablePool::RemoveFreeRun(UINT start) noexcept
{
    const Run run = runs_[start];
    if (run.prev != kNone) runs_[run.prev].next = run.next;
    else lengthHeads_[run.length] = run.next;
    if (run.next != kNone) runs_[run.next].prev = run.prev;
    if (lengthHeads_[run.length] == kNone) MarkLength(run.length, false);
    endTags_[start + run.length - 1u] = 0u;
    runs_[start] = {};
}

inline UINT ScarlettDescriptorBridge::DynamicTablePool::FindFreeLength(UINT minimum) const noexcept
{
    if (!minimum || minimum > capacity) return 0u;
    UINT word = minimum >> 6u;
    uint64_t bits = lengthBits_[word] & (~uint64_t{0} << (minimum & 63u));
    if (bits) return (word << 6u) + static_cast<UINT>(std::countr_zero(bits));
    // The summary skips 4096 absent lengths at a time. Select the smallest
    // remaining interval that fits, including across bitmap word boundaries.
    ++word;
    if (word >= lengthBits_.size()) return 0u;
    for (UINT summary = word >> 6u; summary < nonemptyWords_.size(); ++summary) {
        uint64_t candidates = nonemptyWords_[summary];
        if (summary == (word >> 6u)) candidates &= ~uint64_t{0} << (word & 63u);
        if (!candidates) continue;
        const UINT found = (summary << 6u) + static_cast<UINT>(std::countr_zero(candidates));
        return (found << 6u) + static_cast<UINT>(std::countr_zero(lengthBits_[found]));
    }
    return 0u;
}

inline UINT ScarlettDescriptorBridge::DynamicTablePool::LargestFreeRunLocked() const noexcept
{
    for (size_t i = nonemptyWords_.size(); i > 0u; --i) {
        const uint64_t words = nonemptyWords_[i - 1u];
        if (!words) continue;
        const size_t word = ((i - 1u) << 6u) + std::bit_width(words) - 1u;
        return static_cast<UINT>((word << 6u) + std::bit_width(lengthBits_[word]) - 1u);
    }
    return 0u;
}

inline void ScarlettDescriptorBridge::DynamicTablePool::TriggerPressureDrain(
    UINT requestedSlots) noexcept
{
    const PressureDrainFn drain = s_pressureDrainFn.load(std::memory_order_acquire);
    if (drain) {
        s_pressureDrainCount.fetch_add(1u, std::memory_order_relaxed);
        drain(s_pressureDrainCtx.load(std::memory_order_acquire), requestedSlots);
    }
}

inline bool ScarlettDescriptorBridge::DynamicTablePool::AllocateDynamicSlice(
    UINT count, UINT& outBase, bool allowPressureDrain, bool fromHighEnd) noexcept
{
    if (!count || count > capacity) return false;
    {
        std::lock_guard lock(mutex);
        if (TryAllocateLocked(count, outBase, fromHighEnd)) return true;
    }
    if (!allowPressureDrain) return false;
    // Completion can destroy leases, so never drain while holding mutex.
    TriggerPressureDrain(count);
    std::lock_guard lock(mutex);
    return TryAllocateLocked(count, outBase, fromHighEnd);
}

inline bool ScarlettDescriptorBridge::DynamicTablePool::TryAllocateLocked(
    UINT count, UINT& outBase, bool fromHighEnd) noexcept
{
    if (count > freeCount.load(std::memory_order_relaxed)) return false;
    const UINT length = FindFreeLength(count);
    if (!length) return false;
    const UINT start = lengthHeads_[length];
    RemoveFreeRun(start);
    if (fromHighEnd && length > count) {
        const UINT allocStart = start + (length - count);
        InsertFreeRun(start, length - count);
        runs_[allocStart].length = count | kAllocated;
        endTags_[allocStart + count - 1u] = count;
        freeCount.fetch_sub(count, std::memory_order_relaxed);
        outBase = base + allocStart;
        return true;
    }
    runs_[start].length = count | kAllocated;
    endTags_[start + count - 1u] = count;
    if (length > count) InsertFreeRun(start + count, length - count);
    freeCount.fetch_sub(count, std::memory_order_relaxed);
    outBase = base + start;
    return true;
}

inline void ScarlettDescriptorBridge::DynamicTablePool::ReleaseDynamicSlice(
    UINT first, UINT count) noexcept
{
    if (!count || first < base) return;
    const UINT offset = first - base;
    std::lock_guard lock(mutex);
    // A partially overlapping or interior release is invalid, even when
    // every descriptor in the requested interval happens to be allocated.
    if (offset >= capacity || count > capacity - offset ||
        runs_[offset].length != (count | kAllocated)) {
        OutputDebugStringA("Scarlett descriptor pool: invalid slice release\n");
        return;
    }
    runs_[offset] = {};
    endTags_[offset + count - 1u] = 0u;
    UINT start = offset;
    UINT length = count;
    if (offset) {
        const UINT leftLength = endTags_[offset - 1u];
        const UINT left = offset - leftLength;
        if (leftLength && runs_[left].length == leftLength) {
            RemoveFreeRun(left);
            start = left;
            length += leftLength;
        }
    }
    const UINT right = offset + count;
    if (right < capacity) {
        const UINT rightLength = runs_[right].length;
        if (rightLength && !(rightLength & kAllocated)) {
            RemoveFreeRun(right);
            length += rightLength;
        }
    }
    InsertFreeRun(start, length);
    freeCount.fetch_add(count, std::memory_order_relaxed);
}

} // namespace pc_compat
