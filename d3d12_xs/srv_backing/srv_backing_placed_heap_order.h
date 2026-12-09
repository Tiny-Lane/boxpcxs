#pragma once

#include <atomic>
#include <cstdint>
#include <memory>

namespace pc_compat::srv_backing {

// Keep each heap and its sampled rank coupled when sorting moves candidates.
template <typename Heap>
struct PlacedHeapRankCandidate {
    std::shared_ptr<Heap> heap;

    void SampleOccupancy() noexcept
    {
        sampledUsedBytes_ = heap->usedBytes.load(std::memory_order_relaxed);
    }

    [[nodiscard]] static bool MoreOccupied(
        const PlacedHeapRankCandidate& a, const PlacedHeapRankCandidate& b) noexcept
    {
        return a.sampledUsedBytes_ > b.sampledUsedBytes_;
    }

private:
    std::uint64_t sampledUsedBytes_ = 0ull;
};

} // namespace pc_compat::srv_backing
