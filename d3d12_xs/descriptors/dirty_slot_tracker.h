#pragma once

#include <atomic>
#include <cstdint>

namespace pc_compat::descriptor_bridge_detail {

// Shared two-level bitmap operations. A summary bit is only a hint; clearing
// it must recheck the leaf so a concurrent producer cannot lose its work.
inline void PublishDirtyWord(std::atomic<uint64_t>* summary, unsigned summaryWords,
                             unsigned word) noexcept
{
    const unsigned index = word >> 6u;
    if (summary && index < summaryWords) {
        summary[index].fetch_or(uint64_t{1} << (word & 63u), std::memory_order_acq_rel);
    }
}

inline void PruneDirtyWord(std::atomic<uint64_t>* summary, unsigned summaryWords,
                           unsigned word, const std::atomic<uint64_t>& leaf) noexcept
{
    const unsigned index = word >> 6u;
    if (!summary || index >= summaryWords || leaf.load(std::memory_order_acquire) != 0ull) {
        return;
    }
    const uint64_t bit = uint64_t{1} << (word & 63u);
    // Always use the RMW: it orders this prune against a concurrent publish.
    summary[index].fetch_and(~bit, std::memory_order_acq_rel);
    if (leaf.load(std::memory_order_acquire) != 0ull) {
        PublishDirtyWord(summary, summaryWords, word);
    }
}

} // namespace pc_compat::descriptor_bridge_detail
