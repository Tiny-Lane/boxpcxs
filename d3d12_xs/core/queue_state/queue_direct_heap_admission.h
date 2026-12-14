#pragma once

#include "../../memory/scarlett_writable_buffer_publication.h"
#include "../../memory/scarlett_writable_buffer_use.h"
#include "../../scarlett_command_submission.h"
#include "../../scarlett_descriptor_bridge.h"

namespace pc_compat::d3d12_internal::queue_state_detail {

struct DirectDescriptorHeapBinding {
    const ScarlettDescriptorBridge* bridge;
    ID3D12DescriptorHeap* heap;
    UINT64 textureUavEpoch = 0;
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
                if (self.emptyUseIndexLock_.owns_lock()) self.emptyUseIndexLock_.unlock();
                self.bridgeLocks_.clear();
            }};
    }

private:
    using PublicationLock = std::unique_lock<descriptor_bridge_detail::StripedSharedMutex>;
    std::span<const DirectDescriptorHeapBinding> heaps_;
    std::vector<std::pair<const ScarlettDescriptorBridge*, PublicationLock>> bridgeLocks_;
    std::shared_lock<SrwLock> emptyUseIndexLock_;

    HRESULT Capture(std::vector<Microsoft::WRL::ComPtr<IUnknown>>& retained,
                    std::vector<mapped_identity::PhysicalLayoutLease>& layouts) noexcept
    try {
        // Take the snapshot after any native-list replay wait. The bridge
        // guards stay held only through the native enqueue.
        for (const auto& binding : heaps_) {
            if (std::any_of(bridgeLocks_.begin(), bridgeLocks_.end(),
                    [&](const auto& locked) { return locked.first == binding.bridge; })) continue;
            auto publicationLock = binding.bridge->TryLockDescriptorPublication();
            if (!publicationLock.owns_lock()) return HRESULT_FROM_WIN32(ERROR_BUSY);
            bridgeLocks_.emplace_back(binding.bridge, std::move(publicationLock));
        }
        // A new pin cannot repair barriers already recorded for another
        // resource or mip. Check every list's snapshot under the enqueue locks.
        for (const auto& binding : heaps_) {
            if (binding.textureUavEpoch &&
                !binding.bridge->DirectTextureUavsCurrent(binding.heap, binding.textureUavEpoch))
                return DXGI_ERROR_INVALID_CALL;
        }
        // Texture pins are independent of writable buffer migrations.
        // Capture before taking the buffer index lock to preserve the
        // bridge -> resource index order used by descriptor publication.
        for (const auto& binding : heaps_) {
            const HRESULT hr = binding.bridge->AppendDirectHeapTextureReferences(binding.heap, retained);
            if (FAILED(hr)) return hr;
        }
        emptyUseIndexLock_ = LockWithoutWritableBufferUses();
        if (emptyUseIndexLock_.owns_lock()) return S_OK;
        const size_t first = retained.size();
        for (const auto& binding : heaps_) {
            binding.bridge->AppendDirectHeapBufferReferences(binding.heap, retained);
        }
        for (size_t i = first; i < retained.size(); ++i) {
            IUnknown* resource = retained[i].Get();
            AppendWritableBufferBackingLayouts({&resource, 1u}, layouts);
        }
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (const std::length_error&) {
        return E_OUTOFMEMORY;
    }
};

} // namespace pc_compat::d3d12_internal::queue_state_detail
