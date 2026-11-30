#include "../scarlett_descriptor_bridge.h"

namespace pc_compat {

namespace {

bool IsCbvRetirementComplete(ID3D12Fence* fence, UINT64 value) noexcept
{
    if (!fence) {
        return false;
    }
    const UINT64 completed = fence->GetCompletedValue();
    // UINT64_MAX is D3D12's device-removal sentinel, not a completed submission.
    return completed != UINT64_MAX && completed >= value;
}

} // namespace

void ScarlettDescriptorBridge::TrackDirectCbvSubmittedFence(ID3D12Fence* fence, UINT64 value) const noexcept
{
    if (!fence || value == 0ull) {
        return;
    }
    std::lock_guard<std::mutex> lock(directCbvRetireMutex_);
    if (directCbvFenceTrackingFailed_) {
        return;
    }
    try {
        for (auto& entry : directCbvLatestFences_) {
            if (entry.fence.Get() == fence) {
                if (value > entry.value) {
                    entry.value = value;
                }
                return;
            }
        }
        if (directCbvLatestFences_.size() >= 32u) {
            directCbvLatestFences_.erase(
                std::remove_if(directCbvLatestFences_.begin(), directCbvLatestFences_.end(),
                               [](const DirectCbvQueueFence& e) noexcept {
                                   return IsCbvRetirementComplete(e.fence.Get(), e.value);
                               }),
                directCbvLatestFences_.end());
        }
        DirectCbvQueueFence entry{};
        entry.fence = fence;
        entry.value = value;
        directCbvLatestFences_.push_back(std::move(entry));
    } catch (...) {
        // A missing submitted fence invalidates any subsequent retirement proof.
        // Keep all bound generations protected for this bridge's lifetime.
        directCbvFenceTrackingFailed_ = true;
    }
}

void ScarlettDescriptorBridge::RetireCompletedDirectCbvBounds(bool allowFlip) const noexcept
{
    if (!allowFlip && !directCbvHasDrainingGen_.load(std::memory_order_acquire)) {
        return;
    }
    BridgeSharedLockGuard lock(*this);
    RetireCompletedDirectCbvBoundsLocked(allowFlip);
}

void ScarlettDescriptorBridge::RetireCompletedDirectCbvBoundsLocked(bool allowFlip) const noexcept
{
    if (!allowFlip && !directCbvHasDrainingGen_.load(std::memory_order_acquire)) {
        return;
    }
    std::unique_lock<std::mutex> lock(directCbvRetireMutex_, std::try_to_lock);
    if (!lock.owns_lock() || directCbvFenceTrackingFailed_) {
        return;
    }
    const auto& viewHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)];
    const auto fencesComplete = [&]() noexcept {
        return std::all_of(directCbvDrainingFences_.begin(), directCbvDrainingFences_.end(),
            [](const DirectCbvQueueFence& entry) noexcept {
                return IsCbvRetirementComplete(entry.fence.Get(), entry.value);
            });
    };
    if (directCbvHasDrainingGen_.load(std::memory_order_relaxed)) {
        if (fencesComplete()) {
            const uint32_t drainingGen = 1u - (directCbvActiveGen_.load(std::memory_order_relaxed) & 1u);
            for (Heap* heap : viewHeaps) {
                if (heap) {
                    heap->ClearDirectCbvBoundGeneration(drainingGen);
                }
            }
            directCbvDrainingFences_.clear();
            directCbvHasDrainingGen_.store(false, std::memory_order_release);
        }
    }
    if (allowFlip && !directCbvHasDrainingGen_.load(std::memory_order_relaxed) &&
        !directCbvLatestFences_.empty()) {
        const uint32_t curActive = directCbvActiveGen_.load(std::memory_order_relaxed) & 1u;
        bool anyActiveBits = false;
        for (Heap* heap : viewHeaps) {
            if (heap && heap->directCbvGenHasBits_[curActive].load(std::memory_order_acquire) != 0u) {
                anyActiveBits = true;
                break;
            }
        }
        if (anyActiveBits) {
            // Prepare the fence snapshot before changing either generation.
            // A failed allocation must leave the current generation active.
            try {
                directCbvDrainingFences_ = directCbvLatestFences_;
            } catch (...) {
                return;
            }
            const uint32_t nextGen = 1u - curActive;
            directCbvActiveGen_.store(nextGen, std::memory_order_release);
            for (Heap* heap : viewHeaps) {
                if (heap) {
                    heap->directCbvActiveGen_.store(nextGen, std::memory_order_release);
                }
            }
            directCbvHasDrainingGen_.store(true, std::memory_order_release);
            // If GPU already finished all snapshotted fences (e.g. Present waited), retire immediately.
            if (directCbvHasDrainingGen_.load(std::memory_order_relaxed)) {
                if (fencesComplete()) {
                    for (Heap* heap : viewHeaps) {
                        if (heap) {
                            heap->ClearDirectCbvBoundGeneration(curActive);
                        }
                    }
                    directCbvDrainingFences_.clear();
                    directCbvHasDrainingGen_.store(false, std::memory_order_release);
                }
            }
        }
    }
}

} // namespace pc_compat
