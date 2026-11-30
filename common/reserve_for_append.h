#pragma once

#include <algorithm>
#include <cstddef>
#include <new>
#include <vector>

namespace pc_compat {

// Preflight a batch before recording commands without defeating amortized
// vector growth. Callers can still rely on all appends fitting without allocation.
template<class T, class Alloc>
void ReserveForAppend(std::vector<T, Alloc>& items, size_t additional)
{
    const size_t limit = items.max_size();
    const size_t size = items.size();
    if (additional > limit - size) {
        throw std::bad_alloc{};
    }
    const size_t required = size + additional;
    const size_t capacity = items.capacity();
    if (required <= capacity) {
        return;
    }
    const size_t growth = (std::min)((std::max)(capacity / 2u, size_t{1}), limit - capacity);
    items.reserve((std::max)(required, capacity + growth));
}

} // namespace pc_compat
