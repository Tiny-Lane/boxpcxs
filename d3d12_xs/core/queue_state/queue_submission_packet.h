#pragma once

#include "../d3d12_xs_internal.h"

#include <algorithm>
#include <utility>

namespace pc_compat::d3d12_internal::queue_state_detail {

// The scheduler owns these references until native submission has finished.
// This is a retained recording, not a detached native recording generation:
// Reset must still synchronize with the scheduler.
struct QueueSubmissionPacket {
    enum class Kind : uint8_t { Exec, Signal, Wait };
    Kind kind = Kind::Exec;
    std::vector<void*> lists;
    // The retained lists already own these allocators. Keep only the
    // identities needed to find pending work during allocator Reset.
    std::vector<const ID3D12CommandAllocator*> allocators;
    std::vector<ComPtr<IUnknown>> recordingOwners;
    UINT64 frameToken = 0ull;
    UINT flags = 0u;
    ComPtr<ID3D12Fence> fence;
    UINT64 fenceValue = 0ull;

    QueueSubmissionPacket() = default;
    QueueSubmissionPacket(const QueueSubmissionPacket&) = delete;
    QueueSubmissionPacket& operator=(const QueueSubmissionPacket&) = delete;
    QueueSubmissionPacket(QueueSubmissionPacket&& other) noexcept { Swap(other); }
    QueueSubmissionPacket& operator=(QueueSubmissionPacket&& other) noexcept
    {
        if (this != &other) {
            QueueSubmissionPacket old(std::move(other));
            Swap(old);
        }
        return *this;
    }
    ~QueueSubmissionPacket() noexcept { ReleaseReferences(); }

    void ReleaseReferences() noexcept
    {
        for (void* list : lists) ScarlettCommandList::Release(list);
        lists.clear();
        allocators.clear();
        recordingOwners.clear();
        fence.Reset();
    }

    // Reserve before taking references. Partial captures remain owned by
    // this packet and are released by its destructor on any failure.
    HRESULT CaptureLists(UINT count, void* const* source) noexcept
    {
        if (!source || !count || !lists.empty()) return E_INVALIDARG;
        try {
            lists.reserve(count);
            allocators.reserve(count);
            recordingOwners.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                void* raw = source[i];
                const void* vtable = raw ? *static_cast<const void* const*>(raw) : nullptr;
                if (!IsScarlettCommandListVTable(vtable)) return E_NOINTERFACE;
                auto* list = static_cast<ScarlettCommandList*>(raw);
                ScarlettCommandList::AddRef(raw);
                lists.push_back(raw);
                if (list->allocator) allocators.push_back(list->allocator.Get());
                if (list->recordingOwner) recordingOwners.emplace_back(
                    reinterpret_cast<IUnknown*>(list->recordingOwner));
            }
        } catch (...) {
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }

    bool References(const ScarlettCommandList* list) const noexcept
    {
        return std::find(lists.begin(), lists.end(), static_cast<const void*>(list)) != lists.end() ||
            std::any_of(recordingOwners.begin(), recordingOwners.end(), [list](const auto& owner) {
                return owner.Get() == reinterpret_cast<const IUnknown*>(list);
            });
    }

    bool References(const ID3D12CommandAllocator* allocator) const noexcept
    {
        return std::find(allocators.begin(), allocators.end(), allocator) != allocators.end();
    }

protected:
    void Swap(QueueSubmissionPacket& other) noexcept
    {
        using std::swap;
        swap(kind, other.kind);
        lists.swap(other.lists);
        allocators.swap(other.allocators);
        recordingOwners.swap(other.recordingOwners);
        swap(frameToken, other.frameToken);
        swap(flags, other.flags);
        fence.Swap(other.fence);
        swap(fenceValue, other.fenceValue);
    }
};

} // namespace pc_compat::d3d12_internal::queue_state_detail
