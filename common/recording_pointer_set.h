#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <new>
#include <vector>

namespace pc_compat {

// Non-owning index for append-only recording collections. The caller keeps the
// objects alive and clears the index with the owning collection. Small lists
// need no allocation; larger lists grow one contiguous table, not one node per
// retained object. At most 50% load bounds lookup cost.
template<class T>
class RecordingPointerSet {
    static constexpr size_t kInlineSlots = 64u;

    static size_t Hash(T* ptr) noexcept
    {
        uint64_t value = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr));
        value ^= value >> 33u;
        value *= 0xff51afd7ed558ccdull;
        value ^= value >> 33u;
        return static_cast<size_t>(value);
    }

    static size_t FindSlot(T* const* slots, size_t capacity, T* ptr) noexcept
    {
        size_t idx = Hash(ptr) & (capacity - 1u);
        while (slots[idx] && slots[idx] != ptr) {
            idx = (idx + 1u) & (capacity - 1u);
        }
        return idx;
    }

    T* const* Data() const noexcept { return overflow_.empty() ? inline_.data() : overflow_.data(); }
    T** Data() noexcept { return overflow_.empty() ? inline_.data() : overflow_.data(); }
    size_t Capacity() const noexcept { return overflow_.empty() ? inline_.size() : overflow_.size(); }

public:
    bool Contains(T* ptr) const noexcept
    {
        return ptr && Data()[FindSlot(Data(), Capacity(), ptr)] == ptr;
    }

    // May throw before changing the index when growth is required.
    bool Insert(T* ptr)
    {
        if (!ptr) return false;
        size_t cap = Capacity();
        size_t idx = FindSlot(Data(), cap, ptr);
        if (Data()[idx] == ptr) return false;
        if (count_ >= cap / 2u) {
            if (cap > overflow_.max_size() / 2u) throw std::bad_alloc{};
            std::vector<T*> next(cap * 2u, nullptr);
            for (size_t i = 0; i < cap; ++i) {
                if (auto* existing = Data()[i]) {
                    next[FindSlot(next.data(), next.size(), existing)] = existing;
                }
            }
            overflow_.swap(next);
            cap = Capacity();
            idx = FindSlot(Data(), cap, ptr);
        }
        Data()[idx] = ptr;
        ++count_;
        return true;
    }

    void Clear() noexcept
    {
        if (count_) std::fill_n(Data(), Capacity(), nullptr);
        count_ = 0;
    }

private:
    std::array<T*, kInlineSlots> inline_{};
    std::vector<T*> overflow_;
    size_t count_ = 0;
};

} // namespace pc_compat
