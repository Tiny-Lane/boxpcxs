#pragma once

#include "../d3d12_xs_internal.h"
#include "queue_recorded_sync.h"

#if __has_include("../uma/uma_access_summary.h")
#include "../uma/uma_access_summary.h"
#else
namespace pc_compat::d3d12_internal {

// Identical fallback contract when built standalone before uma_access_summary.h merges.
struct SubmissionAccessEnvelope {
    static constexpr uint8_t kQueueDomainDirect  = 1u << 0u;
    static constexpr uint8_t kQueueDomainCompute = 1u << 1u;
    static constexpr uint8_t kQueueDomainCopy    = 1u << 2u;

    uint64_t recordingGeneration   = 0ull;
    uint8_t  queueDomainMask       = 0u;
    bool     hasCrossQueueHazard   = false;
    bool     hasDeferredGpuWrites  = false;
    bool     isReplayableRecording = false;
    std::vector<ID3D12DescriptorHeap*> touchedMirroredHeaps;

    void Clear() noexcept
    {
        recordingGeneration = 0ull;
        queueDomainMask = 0u;
        hasCrossQueueHazard = false;
        hasDeferredGpuWrites = false;
        isReplayableRecording = false;
        touchedMirroredHeaps.clear();
    }
};

} // namespace pc_compat::d3d12_internal
#endif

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
    bool hasValueWrites = false;
    bool hasDeferredWrites = false;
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

    static constexpr uint8_t QueueDomainBit(D3D12_COMMAND_LIST_TYPE type) noexcept
    {
        switch (type) {
        case D3D12_COMMAND_LIST_TYPE_DIRECT: return SubmissionAccessEnvelope::kQueueDomainDirect;
        case D3D12_COMMAND_LIST_TYPE_COMPUTE: return SubmissionAccessEnvelope::kQueueDomainCompute;
        case D3D12_COMMAND_LIST_TYPE_COPY: return SubmissionAccessEnvelope::kQueueDomainCopy;
        default: return 0u;
        }
    }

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
        hasValueWrites = false;
        hasDeferredWrites = false;
        needsSyncAllMirroredHeaps = false;
    }

    // Reserve before taking references. Partial captures remain owned by
    // this packet and are released by its destructor on any failure.
    HRESULT CaptureLists(
        UINT count,
        void* const* source,
        D3D12_COMMAND_LIST_TYPE queueType = D3D12_COMMAND_LIST_TYPE_DIRECT) noexcept
    {
        if (!source || !count || !lists.empty()) return E_INVALIDARG;
        try {
            lists.reserve(count);
            recordingGenerations.reserve(count);
            nativeLists.reserve(count);
            allocators.reserve(count);
            recordingOwners.reserve(count);
            accessEnvelope.Clear();
            accessEnvelope.queueDomainMask = QueueDomainBit(queueType);
            hasValueWaits = false;
            hasValueWrites = false;
            hasDeferredWrites = false;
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
                ScarlettCommandList::AddRef(raw);
                lists.push_back(raw);
                const UINT64 recGen = list->recordingGeneration;
                recordingGenerations.push_back(recGen);
                nativeLists.push_back(list->desktop.Get());
                if (i == 0u) {
                    accessEnvelope.recordingGeneration = recGen;
                } else {
                    accessEnvelope.recordingGeneration ^= (recGen + 0x9E3779B97F4A7C15ull +
                        (accessEnvelope.recordingGeneration << 6u) + (accessEnvelope.recordingGeneration >> 2u));
                }
                accessEnvelope.queueDomainMask |= QueueDomainBit(list->titleListType);
                const bool isReplayable = (list->recordingOwner == nullptr);
                accessEnvelope.isReplayableRecording = accessEnvelope.isReplayableRecording || isReplayable;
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
                const bool listHasWrites = !RecordedCmdListValueWrites(list).empty();
                hasValueWaits = hasValueWaits || listHasWaits;
                hasValueWrites = hasValueWrites || listHasWrites;
                hasDeferredWrites = hasDeferredWrites || !list->deferredCompletionWrites.empty();
                if (list->hasUnrestoredDefaultWrite ||
                    list->hasFrameWrites ||
                    list->slotMemoryUsedInList ||
                    !list->writableBufferOwnership.empty() ||
                    !list->mappedTexReadbackWrites.empty() ||
                    RecordedCmdListNeedsDecayAfter(list)) {
                    accessEnvelope.hasDeferredGpuWrites = true;
                }
                if (list->slotMemoryUsedInList || listHasWaits || listHasWrites) {
                    accessEnvelope.hasCrossQueueHazard = true;
                }
            }
            constexpr uint8_t kBothComputeAndDirect =
                SubmissionAccessEnvelope::kQueueDomainDirect |
                SubmissionAccessEnvelope::kQueueDomainCompute;
            if ((accessEnvelope.queueDomainMask & kBothComputeAndDirect) == kBothComputeAndDirect) {
                accessEnvelope.hasCrossQueueHazard = true;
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
        accessEnvelope.queueDomainMask |= other.accessEnvelope.queueDomainMask;
        accessEnvelope.hasCrossQueueHazard =
            accessEnvelope.hasCrossQueueHazard || other.accessEnvelope.hasCrossQueueHazard;
        accessEnvelope.hasDeferredGpuWrites =
            accessEnvelope.hasDeferredGpuWrites || other.accessEnvelope.hasDeferredGpuWrites;
        accessEnvelope.isReplayableRecording =
            accessEnvelope.isReplayableRecording || other.accessEnvelope.isReplayableRecording;
        hasValueWaits = hasValueWaits || other.hasValueWaits;
        hasValueWrites = hasValueWrites || other.hasValueWrites;
        hasDeferredWrites = hasDeferredWrites || other.hasDeferredWrites;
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
        swap(accessEnvelope.recordingGeneration, other.accessEnvelope.recordingGeneration);
        swap(accessEnvelope.queueDomainMask, other.accessEnvelope.queueDomainMask);
        swap(accessEnvelope.hasCrossQueueHazard, other.accessEnvelope.hasCrossQueueHazard);
        swap(accessEnvelope.hasDeferredGpuWrites, other.accessEnvelope.hasDeferredGpuWrites);
        swap(accessEnvelope.isReplayableRecording, other.accessEnvelope.isReplayableRecording);
        accessEnvelope.touchedMirroredHeaps.swap(other.accessEnvelope.touchedMirroredHeaps);
        transientLeases.swap(other.transientLeases);
        replayableLeases.swap(other.replayableLeases);
        swap(frameToken, other.frameToken);
        swap(flags, other.flags);
        fence.Swap(other.fence);
        swap(fenceValue, other.fenceValue);
        swap(hasValueWaits, other.hasValueWaits);
        swap(hasValueWrites, other.hasValueWrites);
        swap(hasDeferredWrites, other.hasDeferredWrites);
        swap(needsSyncAllMirroredHeaps, other.needsSyncAllMirroredHeaps);
    }
};

} // namespace pc_compat::d3d12_internal::queue_state_detail
