#pragma once

#include <algorithm>
#include <cstddef>
#include <list>
#include <optional>

namespace pc_compat::srv_backing {

// Cursor for the resolver's locked LRU. AdvancePast before erasing or splicing
// the next node. A batch may wrap once; stopping after a wrap must preserve the
// position reached, not restart the following batch at the list head.
template <typename Key>
class DeadVaSweepCursor {
    using List = std::list<Key>;
    using Iterator = typename List::iterator;
    std::optional<Iterator> next_;

    void Advance(List& list) noexcept
    {
        ++*next_;
        if (*next_ == list.end()) Reset();
    }

public:
    void Reset() noexcept { next_.reset(); }

    void AdvancePast(Iterator it, List& list) noexcept
    {
        if (next_ && *next_ == it) Advance(list);
    }

    template <typename Visitor>
    void Scan(List& list, std::size_t limit, Visitor&& visit) noexcept
    {
        if (list.empty()) {
            Reset();
            return;
        }
        const std::size_t count = (std::min)(limit, list.size());
        for (std::size_t i = 0; i < count; ++i) {
            if (!next_) next_ = list.begin();
            const auto current = *next_;
            Advance(list);
            if (!visit(*current)) break;
        }
    }
};

} // namespace pc_compat::srv_backing
