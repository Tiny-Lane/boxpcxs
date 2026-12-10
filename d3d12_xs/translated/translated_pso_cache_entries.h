#pragma once

#include <algorithm>
#include <atomic>
#include <utility>

namespace pc_compat::translated_shader_cache::detail {

template<class Value>
struct PsoCacheEntry {
    explicit PsoCacheEntry(Value item) : value(std::move(item)) {}

    void Touch() const noexcept {
        if (!recentlyUsed.load(std::memory_order_relaxed)) {
            recentlyUsed.store(true, std::memory_order_relaxed);
        }
    }

    [[nodiscard]] bool TakeRecentUse() noexcept {
        // Capacity eviction holds the shard lock exclusively.
        const bool wasUsed = recentlyUsed.load(std::memory_order_relaxed);
        recentlyUsed.store(false, std::memory_order_relaxed);
        return wasUsed;
    }

    Value value;
    mutable std::atomic_bool recentlyUsed{true};
};

template<class Entries>
void EvictOnePsoCacheEntry(Entries& entries) {
    auto first = entries.begin();
    if (first == entries.end()) return;
    // Give recently accessed entries a second chance in the same bounded map.
    // When all entries are hot, choose one victim and leave the rest available.
    const auto cold = std::find_if(first, entries.end(),
        [](auto& pair) noexcept { return !pair.second.TakeRecentUse(); });
    entries.erase(cold == entries.end() ? first : cold);
}

} // namespace pc_compat::translated_shader_cache::detail
