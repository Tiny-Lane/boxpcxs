#pragma once

#include "../d3d12_xs_internal.h"
#include "queue_recorded_sync.h"

#include "../uma/uma_access_summary.h"

#include <algorithm>
#include <utility>

namespace pc_compat::d3d12_internal::queue_state_detail {

// The scheduler owns these references until native submission has finished.
// This is a retained recording packet extended with immutable recording
// generations, pre-extracted native command lists, SubmissionAccessEnvelope,
// separated transient vs replayable descriptor leases, and wait/signal flags.
struct QueueSubmissionPacket {
    enum class Kind : uint8_t { Exec, Signal, Wait };
    Kind kind = Kind::Exec;
    std::vector<void*> lists;
    // Immutable per-list recording generations and pre-extracted native lists
    // captured once at packet admission so queue prep avoids redundant walks.
    std::vector<UINT64> recordingGenerations;
    std::vector<ID3D12CommandList*> nativeLists;
    // The retained lists already own these allocators. Keep only the
    // identities needed to find pending work during allocator Reset.
    std::vector<const ID3D12CommandAllocator*> allocators;
    std::vector<ComPtr<IUnknown>> recordingOwners;
    SubmissionAccessEnvelope accessEnvelope;
    // Transient descriptor leases belong to non-replayable recordings and can
    // retire immediately on GPU fence completion without waiting for heavy GC.
    std::vector<ComPtr<IUnknown>> transientLeases;
    std::vector<ComPtr<IUnknown>> replayableLeases;
    UINT64 frameToken = 0ull;
    UINT flags = 0u;
    ComPtr<ID3D12Fence> fence;
    UINT64 fenceValue = 0ull;
    bool hasValueWaits = false;
    bool needsSyncAllMirroredHeaps = false;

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
        recordingGenerations.clear();
        nativeLists.clear();
        allocators.clear();
        recordingOwners.clear();
        accessEnvelope.Clear();
        transientLeases.clear();
        replayableLeases.clear();
        fence.Reset();
        hasValueWaits = false;
        needsSyncAllMirroredHeaps = false;
    }

    // Reserve before taking references. Partial captures remain owned by
    // this packet and are released by its destructor on any failure.
    HRESULT CaptureLists(
        UINT count,
        void* const* source,
        D3D12_COMMAND_LIST_TYPE queueType = D3D12_COMMAND_LIST_TYPE_DIRECT) noexcept
    {
        (void)queueType;
        if (!source || !count || !lists.empty()) return E_INVALIDARG;
        try {
            lists.reserve(count);
            recordingGenerations.reserve(count);
            nativeLists.reserve(count);
            allocators.reserve(count);
            recordingOwners.reserve(count);
            accessEnvelope.Clear();
            hasValueWaits = false;
            needsSyncAllMirroredHeaps = false;
            auto addTouchedHeap = [&](ID3D12DescriptorHeap* heap) {
                if (!heap || needsSyncAllMirroredHeaps) return;
                auto& touched = accessEnvelope.touchedMirroredHeaps;
                if (std::find(touched.begin(), touched.end(), heap) == touched.end()) {
                    touched.push_back(heap);
                }
            };
            for (UINT i = 0; i < count; ++i) {
                void* raw = source[i];
                const void* vtable = raw ? *static_cast<const void* const*>(raw) : nullptr;
                if (!IsScarlettCommandListVTable(vtable)) return E_NOINTERFACE;
                auto* list = static_cast<ScarlettCommandList*>(raw);
                if (list->titleListType == D3D12_COMMAND_LIST_TYPE_BUNDLE) return DXGI_ERROR_INVALID_CALL;
                ScarlettCommandList::AddRef(raw);
                lists.push_back(raw);
                const UINT64 recGen = list->recordingGeneration;
                recordingGenerations.push_back(recGen);
                nativeLists.push_back(list->desktop.Get());
                const bool isReplayable = (list->recordingOwner == nullptr);
                if (list->allocator) allocators.push_back(list->allocator.Get());
                if (list->recordingOwner) recordingOwners.emplace_back(
                    reinterpret_cast<IUnknown*>(list->recordingOwner));
                if (!list->recordingPrefixes.empty() || list->externalNativeUsedInRecording) {
                    needsSyncAllMirroredHeaps = true;
                    accessEnvelope.touchedMirroredHeaps.clear();
                } else if (!needsSyncAllMirroredHeaps) {
                    for (const auto& retainedHeap : list->boundDescriptorHeaps) {
                        addTouchedHeap(retainedHeap.native);
                    }
                    const UINT activeCount = (std::min)(
                        list->activeDesktopDescriptorHeapCount,
                        static_cast<UINT>(list->activeDesktopDescriptorHeaps.size()));
                    for (UINT hi = 0u; hi < activeCount; ++hi) {
                        addTouchedHeap(list->activeDesktopDescriptorHeaps[hi]);
                    }
                }
                if (list->dynamicTableLeasesGeneration == recGen && !list->dynamicTableLeases.empty()) {
                    auto& dstLeases = isReplayable ? replayableLeases : transientLeases;
                    dstLeases.reserve(dstLeases.size() + list->dynamicTableLeases.size());
                    for (const auto& lease : list->dynamicTableLeases) {
                        if (lease) dstLeases.emplace_back(lease.Get());
                    }
                }
                const bool listHasWaits = !RecordedCmdListValueWaits(list).empty();
                hasValueWaits = hasValueWaits || listHasWaits;
            }
        } catch (...) {
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }

    bool MergeFrom(QueueSubmissionPacket&& other) noexcept
    {
        try {
            lists.reserve(lists.size() + other.lists.size());
            recordingGenerations.reserve(recordingGenerations.size() + other.recordingGenerations.size());
            nativeLists.reserve(nativeLists.size() + other.nativeLists.size());
            allocators.reserve(allocators.size() + other.allocators.size());
            recordingOwners.reserve(recordingOwners.size() + other.recordingOwners.size());
            transientLeases.reserve(transientLeases.size() + other.transientLeases.size());
            replayableLeases.reserve(replayableLeases.size() + other.replayableLeases.size());
            if (!needsSyncAllMirroredHeaps && !other.needsSyncAllMirroredHeaps) {
                accessEnvelope.touchedMirroredHeaps.reserve(
                    accessEnvelope.touchedMirroredHeaps.size() +
                    other.accessEnvelope.touchedMirroredHeaps.size());
            }
        } catch (...) {
            return false;
        }
        lists.insert(lists.end(), other.lists.begin(), other.lists.end());
        other.lists.clear();
        recordingGenerations.insert(
            recordingGenerations.end(), other.recordingGenerations.begin(), other.recordingGenerations.end());
        other.recordingGenerations.clear();
        nativeLists.insert(nativeLists.end(), other.nativeLists.begin(), other.nativeLists.end());
        other.nativeLists.clear();
        allocators.insert(allocators.end(), other.allocators.begin(), other.allocators.end());
        other.allocators.clear();
        for (auto& owner : other.recordingOwners) {
            recordingOwners.push_back(std::move(owner));
        }
        other.recordingOwners.clear();
        for (auto& lease : other.transientLeases) {
            transientLeases.push_back(std::move(lease));
        }
        other.transientLeases.clear();
        for (auto& lease : other.replayableLeases) {
            replayableLeases.push_back(std::move(lease));
        }
        other.replayableLeases.clear();
        hasValueWaits = hasValueWaits || other.hasValueWaits;
        if (other.needsSyncAllMirroredHeaps) {
            needsSyncAllMirroredHeaps = true;
            accessEnvelope.touchedMirroredHeaps.clear();
        } else if (!needsSyncAllMirroredHeaps) {
            for (ID3D12DescriptorHeap* h : other.accessEnvelope.touchedMirroredHeaps) {
                if (std::find(accessEnvelope.touchedMirroredHeaps.begin(),
                              accessEnvelope.touchedMirroredHeaps.end(), h) ==
                    accessEnvelope.touchedMirroredHeaps.end()) {
                    accessEnvelope.touchedMirroredHeaps.push_back(h);
                }
            }
        }
        other.accessEnvelope.Clear();
        return true;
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
        recordingGenerations.swap(other.recordingGenerations);
        nativeLists.swap(other.nativeLists);
        allocators.swap(other.allocators);
        recordingOwners.swap(other.recordingOwners);
        accessEnvelope.touchedMirroredHeaps.swap(other.accessEnvelope.touchedMirroredHeaps);
        transientLeases.swap(other.transientLeases);
        replayableLeases.swap(other.replayableLeases);
        swap(frameToken, other.frameToken);
        swap(flags, other.flags);
        fence.Swap(other.fence);
        swap(fenceValue, other.fenceValue);
        swap(hasValueWaits, other.hasValueWaits);
        swap(needsSyncAllMirroredHeaps, other.needsSyncAllMirroredHeaps);
    }
};

// Internal submission entries that consume the immutable recording snapshot
// captured by CaptureLists (generation, native list, touched mirrored heaps,
// owner/lease keep-alive) instead of re-walking the title lists. Submission
// time validation and producer state are still re-read by the implementation.
void ExecuteCommandListsImmediateFromPacket(ScarlettCommandQueue* self, const QueueSubmissionPacket& packet);
void ExecuteCommandListsSynchronousDispatchFromPacket(ScarlettCommandQueue* self, const QueueSubmissionPacket& packet);

} // namespace pc_compat::d3d12_internal::queue_state_detail
