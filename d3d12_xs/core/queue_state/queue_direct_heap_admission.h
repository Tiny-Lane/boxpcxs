#pragma once

#include "../../memory/scarlett_writable_buffer_publication.h"
#include "../../scarlett_command_submission.h"
#include "../../scarlett_descriptor_bridge.h"

namespace pc_compat::d3d12_internal::queue_state_detail {

struct DirectDescriptorHeapBinding {
    const ScarlettDescriptorBridge* bridge;
    ID3D12DescriptorHeap* heap;
    bool operator==(const DirectDescriptorHeapBinding&) const noexcept = default;
};

class DirectHeapAdmission {
public:
    explicit DirectHeapAdmission(std::span<const DirectDescriptorHeapBinding> heaps) noexcept : heaps_(heaps) {}

    SubmissionLayoutAdmission Callbacks() noexcept
    {
        if (heaps_.empty()) return {};
        return {this,
            [](void* context, auto& retained, auto& layouts) noexcept {
                return static_cast<DirectHeapAdmission*>(context)->Capture(retained, layouts);
            },
            [](void* context) noexcept {
                auto& self = *static_cast<DirectHeapAdmission*>(context);
                self.bridgeLocks_.clear();
                if (self.emptyLayoutLock_.owns_lock()) self.emptyLayoutLock_.unlock();
            }};
    }

private:
    using PublicationLock = std::unique_lock<descriptor_bridge_detail::StripedSharedMutex>;
    std::span<const DirectDescriptorHeapBinding> heaps_;
    std::vector<std::pair<const ScarlettDescriptorBridge*, PublicationLock>> bridgeLocks_;
    std::shared_lock<SrwLock> emptyLayoutLock_;

    HRESULT Capture(std::vector<Microsoft::WRL::ComPtr<IUnknown>>& retained,
                    std::vector<mapped_identity::PhysicalLayoutLease>& layouts) noexcept
    try {
        // Take the snapshot after any native-list replay wait. The bridge
        // guards stay held only through the native enqueue.
        emptyLayoutLock_ = LockWithoutWritableBufferBackings();
        if (emptyLayoutLock_.owns_lock()) return S_OK;
        for (const auto& binding : heaps_) {
            if (std::any_of(bridgeLocks_.begin(), bridgeLocks_.end(),
                    [&](const auto& locked) { return locked.first == binding.bridge; })) continue;
            auto publicationLock = binding.bridge->TryLockDescriptorPublication();
            if (!publicationLock.owns_lock()) return HRESULT_FROM_WIN32(ERROR_BUSY);
            bridgeLocks_.emplace_back(binding.bridge, std::move(publicationLock));
        }
        std::vector<const ID3D12Resource*> backings;
        CollectWritableBufferBackingIdentities(backings);
        const size_t first = retained.size();
        for (const auto& binding : heaps_) {
            binding.bridge->AppendDirectHeapBufferReferences(binding.heap, backings, retained);
        }
        for (size_t i = first; i < retained.size(); ++i) {
            auto* resource = static_cast<ID3D12Resource*>(retained[i].Get());
            auto layout = GetWritableBufferBackingLayout(*resource);
            if (layout && std::find(layouts.begin(), layouts.end(), layout) == layouts.end()) {
                layouts.push_back(std::move(layout));
            }
        }
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (const std::length_error&) {
        return E_OUTOFMEMORY;
    }
};

} // namespace pc_compat::d3d12_internal::queue_state_detail
