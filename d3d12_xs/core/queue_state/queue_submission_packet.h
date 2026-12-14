#pragma once

#include "../d3d12_xs_internal.h"
#include "queue_recorded_sync.h"

#include "../uma/uma_access_summary.h"
#include "../../scarlett_command_allocator.h"

#include <algorithm>
#include <atomic>
#include <utility>

namespace pc_compat::d3d12_internal::queue_state_detail {

// A host publication follows its producing segment's GPU work. An exact
// native address consumer must run in a later batch to see that publication.
inline bool NeedsScalarPublicationCut(std::span<void* const> prefix,
                                      const ScarlettCommandList& candidate) noexcept
{
    // A C03 source can be a different VA for the same PFN. The submission
    // resolves its current aliases and waits only for overlapping publications.
    if (!candidate.recordedUnregisteredCopies.empty()) return true;
    for (const auto& marker : RecordedCmdListValueWrites(&candidate)) {
        if (marker.needsDeferredPublish) continue;
        const UINT64 markerEnd = marker.resolvedAddress + (marker.is64Bit ? sizeof(UINT64) : sizeof(UINT32));
        for (const void* raw : prefix) {
            if (!raw || !IsScarlettCommandListVTable(*static_cast<const void* const*>(raw))) continue;
            const auto& list = *static_cast<const ScarlettCommandList*>(raw);
            for (const auto& write : list.deferredCompletionWrites) {
                const UINT64 writeEnd = write.address + (write.isDword ? sizeof(UINT32) : sizeof(UINT64));
                if (write.address < markerEnd && marker.resolvedAddress < writeEnd) return true;
            }
        }
    }
    return false;
}

// The scheduler owns these references until native submission has finished.
// This is a retained recording packet extended with immutable recording
// generations, pre-extracted native command lists, SubmissionAccessEnvelope,
// and wait/signal flags. Descriptor leases stay owned by the retained lists
// themselves and are re-collected from them at dispatch; this packet does not
// hold a second copy of the lease references.

// NEW-Q-9: cumulative element comparisons performed by References() below.
inline std::atomic<uint64_t> g_packetReferenceComparisons{0ull};

struct QueueSubmissionPacket {
    enum class Kind : uint8_t { Exec, Signal, Wait };
    Kind kind = Kind::Exec;
    std::vector<void*> lists;
    // Immutable per-list recording generations and pre-extracted native lists
    // captured once at packet admission so queue prep avoids redundant walks.
    std::vector<UINT64> recordingGenerations;
    std::vector<ID3D12CommandList*> nativeLists;
    struct RecordingAllocator {
        ID3D12CommandAllocator* identity = nullptr;
        ComPtr<ScarlettCommandAllocator> heldRef;
    };
    std::vector<RecordingAllocator> allocators;
    std::vector<ComPtr<IUnknown>> recordingOwners;
    // NEW-Q-2: per-list bound-descriptor-heap snapshot captured in the same
    // pass as the touched-heap set, so submit-time prep consumes owner/direct
    // collection inputs without re-walking ScarlettCommandList::boundDescriptorHeaps.
    // Raw pointers only: the retained lists in `lists` own the heaps/owners for
    // the packet lifetime, and submit prep revalidates the recording generation
    // before consuming index i.
    struct CapturedBoundHeap {
        ID3D12DescriptorHeap* native = nullptr;
        IUnknown* owner = nullptr;
        bool directlyIndexed = false;
        UINT64 textureUavEpoch = 0;
    };
    std::vector<std::vector<CapturedBoundHeap>> boundHeapsByList;
    SubmissionAccessEnvelope accessEnvelope;
    UINT64 frameToken = 0ull;
    UINT flags = 0u;
    ComPtr<ID3D12Fence> fence;
    UINT64 fenceValue = 0ull;
    bool hasValueWaits = false;
    bool hasDeferredScalarWrites = false;
    bool hasScalarPublicationCut = false;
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

    // Resolve the optional wrapper before taking the scheduler mutex.
    void CaptureHeldAllocators() noexcept
    {
        for (auto& allocator : allocators) {
            (void)allocator.identity->QueryInterface(IID_PPV_ARGS(allocator.heldRef.GetAddressOf()));
        }
    }

    // Called with the scheduler mutex before publishing a retained recording.
    // The count stays live through native submission and discard.
    void RetainHeldResetReferences() noexcept
    {
        for (const auto& allocator : allocators) {
            if (allocator.heldRef) allocator.heldRef->RetainHeldPacket();
        }
        for (auto* raw : lists) {
            static_cast<ScarlettCommandList*>(raw)->heldPacketRefs.fetch_add(1u, std::memory_order_release);
        }
        for (const auto& owner : recordingOwners) {
            reinterpret_cast<ScarlettCommandList*>(owner.Get())->heldPacketRefs.fetch_add(
                1u, std::memory_order_release);
        }
        heldResetReferences_ = true;
    }

    void ReleaseReferences() noexcept
    {
        if (heldResetReferences_) {
            for (const auto& allocator : allocators) {
                if (allocator.heldRef) allocator.heldRef->ReleaseHeldPacket();
            }
            for (auto* raw : lists) {
                static_cast<ScarlettCommandList*>(raw)->heldPacketRefs.fetch_sub(1u, std::memory_order_release);
            }
            for (const auto& owner : recordingOwners) {
                reinterpret_cast<ScarlettCommandList*>(owner.Get())->heldPacketRefs.fetch_sub(
                    1u, std::memory_order_release);
            }
            heldResetReferences_ = false;
        }
        for (void* list : lists) ScarlettCommandList::Release(list);
        lists.clear();
        recordingGenerations.clear();
        nativeLists.clear();
        allocators.clear();
        recordingOwners.clear();
        boundHeapsByList.clear();
        accessEnvelope.Clear();
        fence.Reset();
        hasValueWaits = false;
        hasDeferredScalarWrites = false;
        hasScalarPublicationCut = false;
        needsSyncAllMirroredHeaps = false;
    }

    // Reserve before taking references. Partial captures remain owned by
    // this packet and are released by its destructor on any failure.
    HRESULT CaptureLists(
        UINT count,
        void* const* source) noexcept
    {
        if (!source || !count || !lists.empty()) return E_INVALIDARG;
        try {
            lists.reserve(count);
            recordingGenerations.reserve(count);
            nativeLists.reserve(count);
            allocators.reserve(count);
            recordingOwners.reserve(count);
            boundHeapsByList.reserve(count);
            accessEnvelope.Clear();
            hasValueWaits = false;
            hasDeferredScalarWrites = false;
            hasScalarPublicationCut = false;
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
                if (hasDeferredScalarWrites && !hasScalarPublicationCut) {
                    hasScalarPublicationCut = NeedsScalarPublicationCut(lists, *list);
                }
                hasDeferredScalarWrites |= !list->deferredCompletionWrites.empty();
                ScarlettCommandList::AddRef(raw);
                lists.push_back(raw);
                const UINT64 recGen = list->recordingGeneration;
                recordingGenerations.push_back(recGen);
                nativeLists.push_back(list->desktop.Get());
                if (list->allocator) allocators.push_back({list->allocator.Get(), {}});
                if (list->recordingOwner) recordingOwners.emplace_back(
                    reinterpret_cast<IUnknown*>(list->recordingOwner));
                // NEW-Q-2: one bound-heap pass fills the submit-time snapshot and
                // the touched-heap set. Snapshot capture is unconditional (owner
                // and direct collection run at submit even under sync-all), while
                // touched collection keeps the needsSyncAllMirroredHeaps rule:
                // a prefix/external list clears the set and its own heaps, plus
                // every later list's heaps, stay out of it.
                auto& capturedBoundHeaps = boundHeapsByList.emplace_back();
                capturedBoundHeaps.reserve(list->boundDescriptorHeaps.size());
                if (!list->recordingPrefixes.empty() || list->externalNativeUsedInRecording) {
                    needsSyncAllMirroredHeaps = true;
                    accessEnvelope.touchedMirroredHeaps.clear();
                }
                for (const auto& retainedHeap : list->boundDescriptorHeaps) {
                    capturedBoundHeaps.push_back(CapturedBoundHeap{
                        retainedHeap.native, retainedHeap.owner.Get(), retainedHeap.directlyIndexed,
                        retainedHeap.textureUavEpoch});
                    addTouchedHeap(retainedHeap.native);
                }
                if (!needsSyncAllMirroredHeaps) {
                    const UINT activeCount = (std::min)(
                        list->activeDesktopDescriptorHeapCount,
                        static_cast<UINT>(list->activeDesktopDescriptorHeaps.size()));
                    for (UINT hi = 0u; hi < activeCount; ++hi) {
                        addTouchedHeap(list->activeDesktopDescriptorHeaps[hi]);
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

    // Only the ordered async lane coalesces recordings. Held packets retain
    // their wait boundaries and transfer the Reset counts with Swap().
    bool CanCoalescePublicationsWith(const QueueSubmissionPacket& other) const noexcept
    {
        if (hasScalarPublicationCut || other.hasScalarPublicationCut) return false;
        if (!hasDeferredScalarWrites) return true;
        return std::none_of(other.lists.begin(), other.lists.end(), [&](const void* raw) {
            return NeedsScalarPublicationCut(lists, *static_cast<const ScarlettCommandList*>(raw));
        });
    }

    bool MergeOrderedAsync(QueueSubmissionPacket&& other) noexcept
    {
        try {
            lists.reserve(lists.size() + other.lists.size());
            recordingGenerations.reserve(recordingGenerations.size() + other.recordingGenerations.size());
            nativeLists.reserve(nativeLists.size() + other.nativeLists.size());
            allocators.reserve(allocators.size() + other.allocators.size());
            recordingOwners.reserve(recordingOwners.size() + other.recordingOwners.size());
            boundHeapsByList.reserve(boundHeapsByList.size() + other.boundHeapsByList.size());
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
        for (auto& captured : other.boundHeapsByList) {
            boundHeapsByList.push_back(std::move(captured));
        }
        other.boundHeapsByList.clear();
        hasValueWaits = hasValueWaits || other.hasValueWaits;
        hasDeferredScalarWrites |= other.hasDeferredScalarWrites;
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
        // Count comparisons in a local first so the atomic update happens
        // once per call, not once per element while callers hold a mutex.
        uint64_t comparisons = 0ull;
        for (const void* raw : lists) {
            ++comparisons;
            if (raw == static_cast<const void*>(list)) {
                g_packetReferenceComparisons.fetch_add(comparisons, std::memory_order_relaxed);
                return true;
            }
        }
        for (const auto& owner : recordingOwners) {
            ++comparisons;
            if (owner.Get() == reinterpret_cast<const IUnknown*>(list)) {
                g_packetReferenceComparisons.fetch_add(comparisons, std::memory_order_relaxed);
                return true;
            }
        }
        g_packetReferenceComparisons.fetch_add(comparisons, std::memory_order_relaxed);
        return false;
    }

    bool References(const ID3D12CommandAllocator* allocator) const noexcept
    {
        return std::any_of(allocators.begin(), allocators.end(), [allocator](const auto& recorded) {
            return recorded.identity == allocator;
        });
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
        boundHeapsByList.swap(other.boundHeapsByList);
        accessEnvelope.touchedMirroredHeaps.swap(other.accessEnvelope.touchedMirroredHeaps);
        swap(frameToken, other.frameToken);
        swap(flags, other.flags);
        fence.Swap(other.fence);
        swap(fenceValue, other.fenceValue);
        swap(hasValueWaits, other.hasValueWaits);
        swap(hasDeferredScalarWrites, other.hasDeferredScalarWrites);
        swap(hasScalarPublicationCut, other.hasScalarPublicationCut);
        swap(needsSyncAllMirroredHeaps, other.needsSyncAllMirroredHeaps);
        swap(heldResetReferences_, other.heldResetReferences_);
    }

private:
    bool heldResetReferences_ = false;
};

// Internal submission entries that consume the immutable recording snapshot
// captured by CaptureLists (generation, native list, touched mirrored heaps,
// recording-owner keep-alive) instead of re-walking the title lists. Submission
// time validation and producer state are still re-read by the implementation.
// The synchronous direct entry passes no packet and reads the fields it needs
// from the lists directly during the same call.
void ExecuteCommandListsImmediateFromPacket(ScarlettCommandQueue* self, const QueueSubmissionPacket& packet);
void ExecuteCommandListsSynchronousDispatchFromPacket(ScarlettCommandQueue* self, const QueueSubmissionPacket& packet);

} // namespace pc_compat::d3d12_internal::queue_state_detail
