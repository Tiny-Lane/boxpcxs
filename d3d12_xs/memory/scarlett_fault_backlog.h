#pragma once
#include <cstddef>
#include <cstdint>
#include <unordered_set>
#include <vector>

namespace pc_compat {

// Arena mappings can exist before their contents are published to the GPU.
// A repeated fault on one remains actionable; direct title backing needs no
// arena refresh. Unmapped addresses still need a mapping attempt.
inline bool ScarlettFaultNeedsService(bool mapped, bool arenaBacked) noexcept {
    return !mapped || arenaBacked;
}

// CPU-owned queue for fault entries already consumed from the GPU ring.
// Keep FIFO order across frames and deduplicate while pending.
class ScarlettFaultBacklog {
public:
    bool Push(uint64_t page, uint64_t first, uint64_t sentinel) {
        if (page < first || page >= sentinel) return false;
        auto [it, inserted] = pending_.insert(page);
        if (!inserted) return false;
        try {
            fifo_.push_back(page);
        } catch (...) {
            pending_.erase(it);
            throw;
        }
        return true;
    }

    template<class NeedsNoService>
    uint32_t Drain(std::vector<uint64_t>& output, uint32_t limit, NeedsNoService needsNoService) {
        const size_t initial = output.size();
        while (head_ < fifo_.size() && output.size() < limit) {
            const uint64_t page = fifo_[head_];
            if (!needsNoService(page)) output.push_back(page);
            pending_.erase(page);
            ++head_;
        }
        if (head_ == fifo_.size()) {
            fifo_.clear();
            head_ = 0;
        } else if (head_ >= 4096u && head_ >= fifo_.size() / 2u) {
            fifo_.erase(fifo_.begin(), fifo_.begin() + static_cast<std::ptrdiff_t>(head_));
            head_ = 0;
        }
        return static_cast<uint32_t>(output.size() - initial);
    }

    void Clear() noexcept {
        fifo_.clear();
        pending_.clear();
        head_ = 0;
    }

    size_t Size() const noexcept { return fifo_.size() - head_; }

private:
    std::vector<uint64_t> fifo_;
    size_t head_ = 0;
    std::unordered_set<uint64_t> pending_;
};

// Only newly fault-mapped arena allocations consume the resident arena budget.
// Registry mappings and repeated references to a resident page cost no slots.
inline bool ChargeScarlettFaultArenaPage(bool& faultMapped, uint32_t& resident) noexcept {
    if (faultMapped) return false;
    faultMapped = true;
    ++resident;
    return true;
}

} // namespace pc_compat
