#pragma once

#include "../../common/srw_lock.h"

#include <atomic>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat::uma_upload {

// Publish dependency lists when registering an uploader. Queue submission can
// hold its publication lock while visiting, so it must not allocate a snapshot
// or hold the registry lock across waits and driver calls.
template <typename Uploader>
class UploadOwnerRegistry final {
public:
    std::shared_ptr<Uploader> Find(const void* owner) const noexcept
    {
        SrwSharedGuard lock(mutex_);
        const auto it = owners_.find(owner);
        return it == owners_.end() ? nullptr : it->second->load(std::memory_order_acquire);
    }

    std::shared_ptr<Uploader> GetOrCreate(const void* owner) noexcept
    {
        if (!owner) return nullptr;
        {
            SrwSharedGuard lock(mutex_);
            if (const auto it = owners_.find(owner); it != owners_.end())
                return it->second->load(std::memory_order_acquire);
        }
        SrwExclusiveGuard lock(mutex_);
        if (const auto it = owners_.find(owner); it != owners_.end())
            return it->second->load(std::memory_order_acquire);
        try {
            auto uploader = std::make_shared<Uploader>();
            auto slot = std::make_shared<Slot>(uploader);
            auto next = std::make_shared<Snapshot>();
            next->reserve(owners_.size() + 1u);
            for (const auto& entry : owners_) next->push_back(entry.second);
            next->push_back(slot);
            owners_.emplace(owner, std::move(slot));
            snapshot_.store(std::move(next), std::memory_order_release);
            return uploader;
        } catch (...) {
            // A producer that cannot be registered must use its existing fallback.
            return nullptr;
        }
    }

    std::shared_ptr<Uploader> Remove(const void* owner) noexcept
    {
        SrwExclusiveGuard lock(mutex_);
        const auto it = owners_.find(owner);
        if (it == owners_.end()) return nullptr;
        // Unpublish without allocating. Readers that already loaded the uploader
        // retain it. The caller performs its shutdown outside the registry lock.
        auto removed = it->second->exchange(nullptr, std::memory_order_acq_rel);
        owners_.erase(it);
        if (owners_.empty()) snapshot_.store(nullptr, std::memory_order_release);
        return removed;
    }

    template <typename Fn>
    HRESULT Visit(Fn&& visit) const noexcept
    {
        const auto snapshot = snapshot_.load(std::memory_order_acquire);
        if (snapshot) {
            for (const auto& slot : *snapshot) {
                if (const auto uploader = slot->load(std::memory_order_acquire)) {
                    const HRESULT hr = visit(*uploader);
                    if (FAILED(hr)) return hr;
                }
            }
        }
        return S_OK;
    }

private:
    using Slot = std::atomic<std::shared_ptr<Uploader>>;
    using Snapshot = std::vector<std::shared_ptr<Slot>>;
    mutable SrwLock mutex_;
    std::unordered_map<const void*, std::shared_ptr<Slot>> owners_;
    std::atomic<std::shared_ptr<const Snapshot>> snapshot_;
};

} // namespace pc_compat::uma_upload
