#pragma once

#include <cstddef>
#include <cstdint>
#include <map>

namespace pc_compat::d3d12_internal::queue_state_detail {

// One latest producer per aligned DWORD. A QWORD write replaces both cells;
// a later DWORD write replaces only its own half. Synchronization is external.
template <typename Producer>
class QueueValueIndex {
public:
    struct Cell {
        std::uint32_t value = 0;
        Producer producer;
    };

    void Record(std::uint64_t address, std::uint64_t value, bool wide, const Producer& producer)
    {
        cells_.insert_or_assign(address, Cell{static_cast<std::uint32_t>(value), producer});
        if (wide) {
            cells_.insert_or_assign(address + 4, Cell{static_cast<std::uint32_t>(value >> 32), producer});
        }
    }

    const Cell* Find(std::uint64_t address) const noexcept
    {
        const auto it = cells_.find(address);
        return it == cells_.end() ? nullptr : &it->second;
    }

    void Invalidate(std::uint64_t begin, std::uint64_t end) noexcept
    {
        if (begin >= end) return;
        auto first = cells_.lower_bound(begin & ~std::uint64_t{3});
        auto last = cells_.lower_bound(end);
        cells_.erase(first, last);
    }

    template <typename Predicate>
    void EraseIf(Predicate predicate) noexcept
    {
        for (auto it = cells_.begin(); it != cells_.end();) {
            if (predicate(it->second.producer)) it = cells_.erase(it);
            else ++it;
        }
    }

    // Incremental reclamation: retain pending/failed producers regardless of
    // age. Keep a key, not an iterator, across calls because mapping changes
    // may invalidate any previously visited cell.
    template <typename Predicate>
    void Sweep(std::size_t budget, Predicate retired) noexcept
    {
        auto it = cells_.lower_bound(sweepAddress_);
        if (it == cells_.end()) it = cells_.begin();
        while (it != cells_.end() && budget) {
            --budget;
            if (retired(it->second.producer)) it = cells_.erase(it);
            else ++it;
        }
        sweepAddress_ = it == cells_.end() ? 0 : it->first;
    }

private:
    std::map<std::uint64_t, Cell> cells_;
    std::uint64_t sweepAddress_ = 0;
};

} // namespace pc_compat::d3d12_internal::queue_state_detail
