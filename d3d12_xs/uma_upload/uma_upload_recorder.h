#pragma once

#include "uma_upload_staging.h"
#include "uma_auxiliary_queue_wait.h"
#include "../scarlett_fence_wait.h"
#include "../memory/scarlett_writable_buffer_use.h"

#include <array>
#include <utility>
#include <vector>

namespace pc_compat {

namespace uma_upload_detail {

inline constexpr GUID kImmediateAsyncRingGuid = {
    0x6c1f94b2u, 0x72d8u, 0x4a51u, {0x8du, 0x40u, 0x19u, 0xe3u, 0x5bu, 0xc7u, 0x2au, 0x84u}};

// Non-blocking 64-slot immediate command allocator + staging/destination keep-alive ring.
// Attached via SetPrivateDataInterface to ScarlettUmaUploader::immediateQueue_ so its
// lifetime is tied cleanly to the queue with zero reference cycles and waits for the
// final submitted fence value on teardown. Also lazily owns a dedicated hardware
// D3D12_COMMAND_LIST_TYPE_COPY command queue + 64-slot ring + fence so COMMON async
// immediate DMA uploads execute on the hardware GPU Copy Engine off the 3D queue via
// implicit COMMON -> COPY_DEST -> COMMON promotion/decay.
class ImmediateAsyncRingObject final : public pool_core::RefCountedIUnknownBase<ImmediateAsyncRingObject> {
public:
    static constexpr size_t kSlotCount = 64u;
    static constexpr UINT64 kMaxInFlightStagingBytes = 128ull * 1024ull * 1024ull;

    struct Slot {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        Microsoft::WRL::ComPtr<ID3D12Resource> staging;
        Microsoft::WRL::ComPtr<ID3D12Resource> destination;
        UINT64 fenceValue = 0ull;
        UINT64 stagingWidthBytes = 0ull;
    };

    std::array<Slot, kSlotCount> slots{};
    size_t nextSlot = 0u;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    UINT64 maxSubmittedFenceValue = 0ull;

    // Dedicated hardware DMA Copy Engine ring (D3D12_COMMAND_LIST_TYPE_COPY).
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> copyQueue;
    Microsoft::WRL::ComPtr<ID3D12Fence> copyFence;
    std::shared_ptr<WritableBufferQueueFence> copyWritableBufferFence;
    bool copyInitAttempted = false;
    std::array<Slot, kSlotCount> copySlots{};
    size_t nextCopySlot = 0u;
    UINT64 copyFenceValue = 0ull;
    UINT64 maxSubmittedCopyFenceValue = 0ull;
    std::atomic<UINT64> latestCopyFenceValue{0ull};
    std::atomic<UINT64> copySubmittedCount{0ull};

private:
    friend class pool_core::RefCountedIUnknownBase<ImmediateAsyncRingObject>;
    ~ImmediateAsyncRingObject() noexcept
    {
        const auto drainFence = [](ID3D12Fence* f, UINT64 target) noexcept {
            if (f && target != 0ull) static_cast<void>(WaitForFenceProgress(f, target, 5000u));
        };
        drainFence(fence.Get(), maxSubmittedFenceValue);
        drainFence(copyFence.Get(), maxSubmittedCopyFenceValue);
        slots.fill({});
        copySlots.fill({});
        fence.Reset();
        copyFence.Reset();
        copyQueue.Reset();
    }
};

inline HRESULT WaitForFenceCompletion(
    ID3D12Fence& fence,
    UINT64 targetValue,
    HANDLE waitEvent) noexcept
{
    return WaitForFenceWithEvent(&fence, targetValue, waitEvent, INFINITE);
}

inline D3D12_RESOURCE_BARRIER MakeUmaTransitionBarrier(
    ID3D12Resource* res, UINT subresource,
    D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = subresource;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

inline HRESULT EnsureImmediateRecorder(
    ID3D12Device* device, D3D12_COMMAND_LIST_TYPE listType,
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator>& allocator,
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>& list) noexcept
{
    if (allocator && list) return S_OK;
    if (!device) return E_POINTER;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmdList;
    HRESULT hr = device->CreateCommandAllocator(listType, IID_PPV_ARGS(alloc.GetAddressOf()));
    if (FAILED(hr)) return hr;
    if (!alloc) return E_UNEXPECTED;
    hr = device->CreateCommandList(
        0u, listType, alloc.Get(), nullptr, IID_PPV_ARGS(cmdList.GetAddressOf()));
    if (FAILED(hr)) return hr;
    if (!cmdList) return E_UNEXPECTED;
    hr = cmdList->Close();
    if (FAILED(hr)) return hr;
    allocator = std::move(alloc);
    list = std::move(cmdList);
    return S_OK;
}

template <typename RecordFn>
HRESULT RecordImmediateUpload(
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator>& allocator,
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>& list,
    RecordFn& record) noexcept
{
    HRESULT hr = allocator->Reset();
    if (SUCCEEDED(hr)) hr = list->Reset(allocator.Get(), nullptr);
    if (FAILED(hr)) {
        list.Reset();
        allocator.Reset();
        return hr;
    }
    const HRESULT recordHr = record(*list.Get());
    const HRESULT closeHr = list->Close();
    if (FAILED(closeHr)) {
        // D3D12 permanently rejects Reset on a command list that failed Close.
        // This recording has not been submitted, so discard its recorder.
        list.Reset();
        allocator.Reset();
    }
    return FAILED(recordHr) ? recordHr : closeHr;
}

inline bool SweepCompletedRingSlots(
    ImmediateAsyncRingObject& ring,
    bool* outDirectDeviceRemoved = nullptr,
    bool* outCopyDeviceRemoved = nullptr) noexcept
{
    bool ok = true;
    if (outDirectDeviceRemoved) *outDirectDeviceRemoved = false;
    if (outCopyDeviceRemoved) *outCopyDeviceRemoved = false;
    const auto sweepOne = [&](ID3D12Fence* f, auto& arr, bool* outRemoved) noexcept {
        if (!f) return;
        const UINT64 completed = f->GetCompletedValue();
        if (completed == UINT64_MAX) {
            if (outRemoved) *outRemoved = true;
            ok = false;
            return;
        }
        for (auto& s : arr) {
            if (s.fenceValue != 0ull && s.fenceValue <= completed) {
                s.staging.Reset();
                s.destination.Reset();
                s.fenceValue = 0ull;
                s.stagingWidthBytes = 0ull;
            }
        }
    };
    sweepOne(ring.fence.Get(), ring.slots, outDirectDeviceRemoved);
    sweepOne(ring.copyFence.Get(), ring.copySlots, outCopyDeviceRemoved);
    return ok;
}

inline UINT64 ComputeUniqueRetainedStagingBytes(
    const std::array<ImmediateAsyncRingObject::Slot, ImmediateAsyncRingObject::kSlotCount>& first,
    const std::array<ImmediateAsyncRingObject::Slot, ImmediateAsyncRingObject::kSlotCount>* second = nullptr,
    ID3D12Resource* candidateStaging = nullptr,
    UINT64 candidateBytes = 0ull,
    UINT64* outExistingBytes = nullptr) noexcept
{
    std::array<ID3D12Resource*, ImmediateAsyncRingObject::kSlotCount * 2u + 1u> seen{};
    size_t seenCount = 0u;
    UINT64 total = 0ull;
    const auto addUnique = [&](ID3D12Resource* res, UINT64 bytes) noexcept {
        if (!res || bytes == 0ull) return;
        for (size_t i = 0u; i < seenCount; ++i) {
            if (seen[i] == res) return;
        }
        if (seenCount < seen.size()) {
            seen[seenCount++] = res;
            total += bytes;
        }
    };
    const auto accum = [&](const auto& arr) noexcept {
        for (const auto& s : arr) {
            addUnique(s.staging.Get(), s.stagingWidthBytes);
        }
    };
    accum(first);
    if (second) accum(*second);
    if (outExistingBytes) *outExistingBytes = total;
    addUnique(candidateStaging, candidateBytes);
    return total;
}

inline size_t FindOldestBusyRingSlot(
    const std::array<ImmediateAsyncRingObject::Slot, ImmediateAsyncRingObject::kSlotCount>& arr) noexcept
{
    size_t oldestIdx = ImmediateAsyncRingObject::kSlotCount;
    UINT64 oldestFence = UINT64_MAX;
    for (size_t i = 0u; i < ImmediateAsyncRingObject::kSlotCount; ++i) {
        if (arr[i].fenceValue != 0ull && arr[i].fenceValue < oldestFence) {
            oldestFence = arr[i].fenceValue;
            oldestIdx = i;
        }
    }
    return oldestIdx;
}

inline std::atomic<bool>& GlobalAnyAsyncCopySubmittedFlag() noexcept
{
    static std::atomic<bool> s_anyCopy{false};
    return s_anyCopy;
}

inline std::atomic<UINT64>& GlobalAsyncCopyQueueSubmittedCount() noexcept
{
    static std::atomic<UINT64> s_count{0ull};
    return s_count;
}

inline bool& ThreadPreferImmediateCopyQueue() noexcept
{
    static thread_local bool s_preferCopy = false;
    return s_preferCopy;
}

struct ScopedPreferImmediateCopyQueue {
    bool prev = false;
    explicit ScopedPreferImmediateCopyQueue(bool enable) noexcept : prev(ThreadPreferImmediateCopyQueue())
    {
        ThreadPreferImmediateCopyQueue() = enable;
    }
    ~ScopedPreferImmediateCopyQueue() noexcept { ThreadPreferImmediateCopyQueue() = prev; }
};

inline bool EnsureCopyQueueLocked(ImmediateAsyncRingObject& ring, ID3D12Device* device) noexcept
{
    if (ring.copyQueue && ring.copyFence) return true;
    if (ring.copyInitAttempted || !device) return false;
    ring.copyInitAttempted = true;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    const D3D12_COMMAND_QUEUE_DESC qDesc{
        D3D12_COMMAND_LIST_TYPE_COPY, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(queue.GetAddressOf()))) || !queue ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))) || !fence) {
        return false;
    }
    ring.copyQueue = std::move(queue);
    ring.copyFence = std::move(fence);
    return true;
}

inline Microsoft::WRL::ComPtr<ImmediateAsyncRingObject> GetOrCreateImmediateAsyncRing(
    ID3D12CommandQueue* queue, ID3D12Fence* fence) noexcept
{
    Microsoft::WRL::ComPtr<ImmediateAsyncRingObject> ring;
    if (!queue || !fence) return ring;
    IUnknown* rawUnk = nullptr;
    UINT dataSize = sizeof(rawUnk);
    if (SUCCEEDED(queue->GetPrivateData(kImmediateAsyncRingGuid, &dataSize, &rawUnk)) &&
        dataSize == sizeof(rawUnk) && rawUnk != nullptr) {
        ring.Attach(static_cast<ImmediateAsyncRingObject*>(rawUnk));
        return ring;
    }
    ring.Attach(new (std::nothrow) ImmediateAsyncRingObject());
    if (!ring) return ring;
    ring->fence = fence;
    if (FAILED(queue->SetPrivateDataInterface(kImmediateAsyncRingGuid, ring.Get()))) ring.Reset();
    return ring;
}

struct AsyncImmediateUploaderRegistry {
    using UploaderList = std::vector<std::weak_ptr<ScarlettUmaUploader>>;
    std::mutex registrationMutex;
    std::atomic<std::shared_ptr<const UploaderList>> uploaders;

    static AsyncImmediateUploaderRegistry& Instance() noexcept
    {
        static AsyncImmediateUploaderRegistry reg;
        return reg;
    }

    void Register(const std::shared_ptr<ScarlettUmaUploader>& uploader) noexcept
    {
        std::lock_guard<std::mutex> lock(registrationMutex);
        const auto current = uploaders.load(std::memory_order_acquire);
        if (current) {
            for (const auto& entry : *current) {
                if (!entry.owner_before(uploader) && !uploader.owner_before(entry)) return;
            }
        }
        try {
            auto registered = std::make_shared<UploaderList>();
            registered->reserve((current ? current->size() : 0u) + 1u);
            if (current) {
                for (const auto& entry : *current) {
                    if (!entry.expired()) registered->push_back(entry);
                }
            }
            registered->push_back(uploader);
            // Publish the list at registration. A queue submission only reads it and
            // never allocates a snapshot after receiving work from the title.
            uploaders.store(std::move(registered), std::memory_order_release);
        } catch (...) {
            // Until registration succeeds, this uploader uses synchronous uploads.
        }
    }
};

} // namespace uma_upload_detail

namespace uma_upload {

inline void RegisterAsyncImmediateUploader(
    const std::shared_ptr<ScarlettUmaUploader>& uploader) noexcept
{
    if (!uploader) return;
    uma_upload_detail::AsyncImmediateUploaderRegistry::Instance().Register(uploader);
}

inline bool IsAsyncImmediateUploader(const ScarlettUmaUploader* uploader) noexcept
{
    if (!uploader) return false;
    auto& reg = uma_upload_detail::AsyncImmediateUploaderRegistry::Instance();
    const auto registered = reg.uploaders.load(std::memory_order_acquire);
    if (registered) {
        for (const auto& entry : *registered) {
            if (entry.lock().get() == uploader) return true;
        }
    }
    return false;
}

inline HRESULT WaitPendingAsyncUploadsOnQueue(
    ID3D12CommandQueue* consumerQueue,
    uint32_t domainMask = kDomainAll,
    const uma_upload::ConsumerResourceWaitFilter* filter = nullptr) noexcept
{
    const uint32_t effectiveDomain = filter ? (domainMask & filter->domainMask) : domainMask;
    if (!consumerQueue || effectiveDomain == kDomainNone) return S_OK;
    auto& waitReg = uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance();
    const UINT64 issuedBefore = waitReg.SnapshotStats().gpuWaitsIssued;
    struct ScopedCallSiteMetric {
        const uma_upload::UmaAuxiliaryQueueWaitRegistry& reg;
        const uma_upload::ConsumerResourceWaitFilter* filter;
        UINT64 issuedBefore;
        ~ScopedCallSiteMetric() noexcept
        {
            if (filter && filter->callSite != UploadWaitCallSite::Unspecified) {
                const UINT64 issuedAfter = reg.SnapshotStats().gpuWaitsIssued;
                reg.NoteCallSiteInvocation(
                    filter->callSite,
                    filter->CanNarrowToResources(),
                    issuedAfter >= issuedBefore ? (issuedAfter - issuedBefore) : 0ull);
            }
        }
    } callSiteMetric{waitReg, filter, issuedBefore};

    HRESULT hr = S_OK;
    if (filter) {
        ConsumerResourceWaitFilter effectiveFilter = *filter;
        effectiveFilter.domainMask = effectiveDomain;
        hr = waitReg.QueueGpuWaitFiltered(consumerQueue, effectiveFilter);
    } else {
        hr = waitReg.QueueGpuWaitLatest(consumerQueue, effectiveDomain);
    }
    if (FAILED(hr)) return hr;
    auto& reg = uma_upload_detail::AsyncImmediateUploaderRegistry::Instance();
    const auto registered = reg.uploaders.load(std::memory_order_acquire);
    if (registered) {
        for (const auto& entry : *registered) {
            if (const auto uploader = entry.lock()) {
                hr = uploader->SyncPendingImmediateUploadsOnQueue(consumerQueue, filter);
                if (FAILED(hr)) return hr;
            }
        }
    }
    if ((effectiveDomain & kDomainTexture) != 0u) {
        TranslatedAsyncUploadHooks asyncHooks{};
        if (SnapshotTranslatedAsyncUploadHooks(asyncHooks)) {
            if (filter && asyncHooks.waitPendingFilteredOnQueue) {
                return asyncHooks.waitPendingFilteredOnQueue(consumerQueue, filter);
            }
            if (asyncHooks.waitPendingOnQueue) {
                return asyncHooks.waitPendingOnQueue(consumerQueue);
            }
        }
    }
    return S_OK;
}

inline UINT64 TrimIdleImmediateUploaders(UINT64 minIdleMs = 5000ull) noexcept
{
    UINT64 freed = 0ull;
    auto& reg = uma_upload_detail::AsyncImmediateUploaderRegistry::Instance();
    const auto registered = reg.uploaders.load(std::memory_order_acquire);
    if (registered) {
        for (const auto& entry : *registered) {
            if (const auto uploader = entry.lock()) {
                freed += uploader->TrimIdleStaging(minIdleMs);
            }
        }
    }
    return freed;
}

} // namespace uma_upload

inline HRESULT ScarlettUmaUploader::SyncPendingImmediateUploadsOnQueue(
    ID3D12CommandQueue* consumerQueue,
    const uma_upload::ConsumerResourceWaitFilter* filter) noexcept
{
    if (!consumerQueue) return S_OK;
    if (latestAsyncSubmittedFenceValue_.load(std::memory_order_acquire) == 0ull &&
        !uma_upload_detail::GlobalAnyAsyncCopySubmittedFlag().load(std::memory_order_acquire)) {
        return S_OK;
    }
    Microsoft::WRL::ComPtr<ID3D12Device> dev;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> directQ;
    Microsoft::WRL::ComPtr<ID3D12Fence> directF;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> copyQ;
    Microsoft::WRL::ComPtr<ID3D12Fence> copyF;
    UINT64 latestDirect = 0ull;
    UINT64 latestCopy = 0ull;
    UINT64 completedDirect = 0ull;
    UINT64 completedCopy = 0ull;
    UINT64 neededDirect = 0ull;
    UINT64 neededCopy = 0ull;
    bool directFailClosed = false;
    bool copyFailClosed = false;
    bool directHasUncompleted = false;
    bool copyHasUncompleted = false;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 8u> directMatched{};
    size_t directMatchedCount = 0u;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 8u> copyMatched{};
    size_t copyMatchedCount = 0u;
    {
        std::lock_guard<std::mutex> lock(immediateMutex_);
        if (!immediateQueue_) return S_OK;
        auto ring = uma_upload_detail::GetOrCreateImmediateAsyncRing(immediateQueue_.Get(), immediateFence_.Get());
        if (ring) {
            bool directRemoved = false;
            bool copyRemoved = false;
            if (!uma_upload_detail::SweepCompletedRingSlots(*ring.Get(), &directRemoved, &copyRemoved)) {
                return DXGI_ERROR_DEVICE_REMOVED;
            }
        }
        latestDirect = latestAsyncSubmittedFenceValue_.load(std::memory_order_acquire);
        latestCopy = ring ? ring->latestCopyFenceValue.load(std::memory_order_acquire) : 0ull;
        if (latestDirect == 0ull && latestCopy == 0ull) return S_OK;
        dev = device_;
        const bool canNarrow =
            filter && filter->CanNarrowToResources() && SUCCEEDED(immediateSubmissionError_);
        const auto scanRing = [&](
            const auto& slots, ID3D12Fence* f, ID3D12CommandQueue* q, UINT64 latest,
            UINT64& outCompleted, UINT64& outNeeded, bool& outFailClosed, bool& outUncompleted,
            std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 8u>& outMatched,
            size_t& outMatchedCount) noexcept -> HRESULT {
            if (latest == 0ull || !f || consumerQueue == q) return S_OK;
            const UINT64 completed = f->GetCompletedValue();
            if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
            outCompleted = completed;
            if (completed >= latest) return S_OK;
            outUncompleted = true;
            if (!canNarrow) {
                outNeeded = latest;
                outFailClosed = true;
                return S_OK;
            }
            for (const auto& s : slots) {
                if (s.fenceValue <= completed) continue;
                if (!s.destination) {
                    outNeeded = latest;
                    outFailClosed = true;
                    return S_OK;
                }
                if (filter->Contains(s.destination.Get())) {
                    if (s.fenceValue > outNeeded) outNeeded = s.fenceValue;
                    bool already = false;
                    for (size_t i = 0u; i < outMatchedCount; ++i) {
                        if (outMatched[i].Get() == s.destination.Get()) {
                            already = true;
                            break;
                        }
                    }
                    if (!already && outMatchedCount < outMatched.size()) {
                        outMatched[outMatchedCount++] = s.destination;
                    }
                }
            }
            return S_OK;
        };
        if (latestDirect > 0ull) {
            directQ = immediateQueue_;
            directF = immediateFence_;
            if (ring) {
                const HRESULT scanHr = scanRing(
                    ring->slots, directF.Get(), directQ.Get(), latestDirect,
                    completedDirect, neededDirect, directFailClosed, directHasUncompleted,
                    directMatched, directMatchedCount);
                if (FAILED(scanHr)) return scanHr;
            } else {
                neededDirect = latestDirect;
                directFailClosed = true;
                directHasUncompleted = (consumerQueue != directQ.Get());
            }
        }
        if (latestCopy > 0ull && ring) {
            copyQ = ring->copyQueue;
            copyF = ring->copyFence;
            const HRESULT scanHr = scanRing(
                ring->copySlots, copyF.Get(), copyQ.Get(), latestCopy,
                completedCopy, neededCopy, copyFailClosed, copyHasUncompleted,
                copyMatched, copyMatchedCount);
            if (FAILED(scanHr)) return scanHr;
        }
    }
    auto& waitReg = uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance();
    if (directHasUncompleted) {
        if (directFailClosed || neededDirect >= latestDirect) {
            waitReg.NoteTailFallbackWait();
        } else if (neededDirect == 0ull) {
            waitReg.NoteNarrowedDisjointSkip(
                latestDirect > completedDirect ? (latestDirect - completedDirect) : 0ull);
        } else {
            waitReg.NoteNarrowedSubTailWait(latestDirect - neededDirect);
        }
    }
    if (neededDirect > 0ull && directF) {
        const HRESULT hr = waitReg.QueueGpuWaitOnce(
            consumerQueue, directF.Get(), neededDirect, dev.Get(), directQ.Get(), false);
        if (hr != S_OK) return hr;
        for (size_t i = 0u; i < directMatchedCount; ++i) {
            waitReg.NoteProvenWaitedResource(directMatched[i].Get());
        }
    }
    if (copyHasUncompleted) {
        if (copyFailClosed || neededCopy >= latestCopy) {
            waitReg.NoteTailFallbackWait();
        } else if (neededCopy == 0ull) {
            waitReg.NoteNarrowedDisjointSkip(
                latestCopy > completedCopy ? (latestCopy - completedCopy) : 0ull);
        } else {
            waitReg.NoteNarrowedSubTailWait(latestCopy - neededCopy);
        }
    }
    if (neededCopy > 0ull && copyF) {
        const HRESULT hr = waitReg.QueueGpuWaitOnce(
            consumerQueue, copyF.Get(), neededCopy, dev.Get(), copyQ.Get(), false);
        if (hr != S_OK) return hr;
        for (size_t i = 0u; i < copyMatchedCount; ++i) {
            waitReg.NoteProvenWaitedResource(copyMatched[i].Get());
        }
    }
    return S_OK;
}

inline HRESULT ScarlettUmaUploader::RecordTextureUpload(
    ID3D12GraphicsCommandList& list, ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc, const void* cpuSrc,
    D3D12_RESOURCE_STATES currentState,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& retainedStaging,
    UINT firstSubresource, UINT subresourceCount,
    bool skipIfAllZero,
    const ScarlettTextureLayout* precomputedLayout) noexcept
{
    if (!device_) { RecordFailure(); return E_UNEXPECTED; }
    if (list.GetType() == D3D12_COMMAND_LIST_TYPE_COPY &&
        currentState != D3D12_RESOURCE_STATE_COMMON && currentState != D3D12_RESOURCE_STATE_COPY_DEST) {
        RecordFailure();
        return E_INVALIDARG;
    }
    PreparedTextureUpload prepared;
    const HRESULT hr = PrepareTextureStaging(
        destTexture, scarlettDesc, cpuSrc, firstSubresource, subresourceCount,
        skipIfAllZero, StagingUsage::RecordedTexture, prepared, precomputedLayout);
    if (hr != S_OK) return hr;
    try {
        retainedStaging.push_back(prepared.staging);
    } catch (...) {
        RecordFailure();
        return E_OUTOFMEMORY;
    }
    const HRESULT recHr = EmitTextureCopyCommands(list, destTexture, prepared, currentState);
    if (FAILED(recHr)) {
        retainedStaging.pop_back();
        RecordFailure();
        return recHr;
    }
    texturesUploaded_.fetch_add(1u, std::memory_order_relaxed);
    bytesUploaded_.fetch_add(prepared.stagingBytes, std::memory_order_relaxed);
    return S_OK;
}

inline HRESULT ScarlettUmaUploader::UploadBufferNow(
    ID3D12Resource& destBuffer, const void* cpuSrc, UINT64 byteCount,
    UINT64 destOffset, D3D12_RESOURCE_STATES currentState, bool skipIfAllZero) noexcept
{
    if (!device_) { RecordFailure(); return E_UNEXPECTED; }
    const bool asyncMode = uma_upload::IsAsyncImmediateUploader(this);
    const StagingUsage stagingUsage = asyncMode ? StagingUsage::RecordedTexture : StagingUsage::Immediate;
    Microsoft::WRL::ComPtr<ID3D12Resource> staging;
    UINT64 stagingOffset = 0ull;
    const auto prepare = [&]() noexcept {
        return PrepareBufferStaging(destBuffer, cpuSrc, byteCount, destOffset, skipIfAllZero,
                                    stagingUsage, staging, stagingOffset);
    };
    if (asyncMode) {
        const HRESULT prepHr = prepare();
        if (prepHr != S_OK) return prepHr;
    }
    std::lock_guard<std::mutex> lock(immediateMutex_);
    if (FAILED(immediateSubmissionError_)) { RecordFailure(); return immediateSubmissionError_; }
    if (!asyncMode) {
        const HRESULT prepHr = prepare();
        if (prepHr != S_OK) return prepHr;
    }
    const uma_upload_detail::ScopedPreferImmediateCopyQueue copyHint(
        asyncMode && (currentState == D3D12_RESOURCE_STATE_COMMON));
    const WritableBufferOwnershipChange ownership{
        &destBuffer, {destOffset, destOffset + byteCount}, WritableBufferOwner::CpuUpload};
    const HRESULT execHr = ExecuteImmediateLocked(destBuffer, staging, [&](ID3D12GraphicsCommandList& list) noexcept {
        EmitBufferCopyCommands(list, destBuffer, *staging.Get(), stagingOffset, byteCount, destOffset, currentState);
        return S_OK;
    }, {&ownership, 1u});
    if (FAILED(execHr)) { RecordFailure(); return execHr; }
    buffersUploaded_.fetch_add(1u, std::memory_order_relaxed);
    bytesUploaded_.fetch_add(byteCount, std::memory_order_relaxed);
    return S_OK;
}

inline HRESULT ScarlettUmaUploader::UploadTextureNow(
    ID3D12Resource& destTexture, const D3D12_RESOURCE_DESC& scarlettDesc,
    const void* cpuSrc, D3D12_RESOURCE_STATES currentState,
    bool skipIfAllZero, const ScarlettTextureLayout* precomputedLayout,
    UINT firstSubresource, UINT subresourceCount, const VerifiedZeroTextureUpload* verifiedZero) noexcept
{
    if (!device_) { RecordFailure(); return E_UNEXPECTED; }
    const bool asyncMode = uma_upload::IsAsyncImmediateUploader(this);
    const StagingUsage stagingUsage = asyncMode ? StagingUsage::RecordedTexture : StagingUsage::Immediate;

    ScarlettTextureLayout computedLayout{};
    const ScarlettTextureLayout* layoutPtr = precomputedLayout;
    if (!layoutPtr && ComputeScarlettTextureLayout(scarlettDesc, computedLayout) == S_OK) layoutPtr = &computedLayout;

    const bool fullSubresourceUpload = (firstSubresource == 0u && subresourceCount == UINT_MAX);
    if (verifiedZero && !verifiedZero->isCurrent(verifiedZero->context)) return HRESULT_FROM_WIN32(ERROR_RETRY);
    // Translated-path async GPU Compute detile / async Copy Queue fast path for COMMON textures.
    if (!verifiedZero && fullSubresourceUpload && asyncMode &&
        currentState == D3D12_RESOURCE_STATE_COMMON && layoutPtr != nullptr) {
        uma_upload::TranslatedAsyncUploadHooks asyncHooks{};
        if (uma_upload::SnapshotTranslatedAsyncUploadHooks(asyncHooks) && asyncHooks.trySubmitAsyncTexture) {
            UINT64 asyncUploadedBytes = 0ull;
            bool dependencyWaitFailed = false;
            const HRESULT asyncHr = asyncHooks.trySubmitAsyncTexture(
                this, device_.Get(), destTexture, scarlettDesc, *layoutPtr,
                cpuSrc, skipIfAllZero, &asyncUploadedBytes, &dependencyWaitFailed);
            if (dependencyWaitFailed) { RecordFailure(); return asyncHr; }
            if (asyncHr == S_OK) {
                texturesUploaded_.fetch_add(1u, std::memory_order_relaxed);
                bytesUploaded_.fetch_add(asyncUploadedBytes, std::memory_order_relaxed);
                uma_upload_detail::GlobalAsyncCopyQueueSubmittedCount().fetch_add(1ull, std::memory_order_relaxed);
                return S_OK;
            }
            if (asyncHr == S_FALSE) { RecordAllZero(); return S_FALSE; }
            if (asyncHr == HRESULT_FROM_WIN32(ERROR_NOACCESS) || asyncHr == E_POINTER) {
                RecordUnreadable();
                return asyncHr;
            }
        }
    }

    PreparedTextureUpload prepared;
    const auto prepareTexture = [&]() noexcept {
        return PrepareTextureStaging(destTexture, scarlettDesc, cpuSrc, firstSubresource, subresourceCount,
                                     skipIfAllZero, stagingUsage, prepared, layoutPtr, verifiedZero != nullptr);
    };
    if (asyncMode) {
        const HRESULT prepHr = prepareTexture();
        if (prepHr != S_OK) return prepHr;
    }
    std::lock_guard<std::mutex> lock(immediateMutex_);
    if (FAILED(immediateSubmissionError_)) { RecordFailure(); return immediateSubmissionError_; }
    if (!asyncMode) {
        const HRESULT prepHr = prepareTexture();
        if (prepHr != S_OK) return prepHr;
    }
    const uma_upload_detail::ScopedPreferImmediateCopyQueue copyHint(
        asyncMode && (currentState == D3D12_RESOURCE_STATE_COMMON));
    const HRESULT execHr = ExecuteImmediateLocked(
        destTexture, prepared.staging, [&](ID3D12GraphicsCommandList& list) noexcept {
            // ExecuteImmediateLocked can wait for a reusable ring slot before recording.
            if (verifiedZero && !verifiedZero->isCurrent(verifiedZero->context)) {
                return HRESULT_FROM_WIN32(ERROR_RETRY);
            }
            return EmitTextureCopyCommands(list, destTexture, prepared, currentState);
        });
    if (FAILED(execHr)) {
        if (!verifiedZero || execHr != HRESULT_FROM_WIN32(ERROR_RETRY)) RecordFailure();
        return execHr;
    }
    uma_upload::NotifySubresourceDedupInvalidated(&destTexture);
    texturesUploaded_.fetch_add(1u, std::memory_order_relaxed);
    bytesUploaded_.fetch_add(prepared.stagingBytes, std::memory_order_relaxed);
    return S_OK;
}

inline HRESULT ScarlettUmaUploader::UploadTextureCallback(
    void* context, ID3D12Device& device, ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc, const void* cpuSrc) noexcept
{
    static_cast<void>(device);
    return context
        ? static_cast<ScarlettUmaUploader*>(context)->UploadTextureNow(
              destTexture, scarlettDesc, cpuSrc, D3D12_RESOURCE_STATE_COMMON)
        : E_POINTER;
}

inline void ScarlettUmaUploader::EmitBufferCopyCommands(
    ID3D12GraphicsCommandList& list, ID3D12Resource& destBuffer, ID3D12Resource& stagingBuffer,
    UINT64 stagingOffset, UINT64 byteCount, UINT64 destOffset, D3D12_RESOURCE_STATES currentState) noexcept
{
    const bool needBarrier = (currentState != D3D12_RESOURCE_STATE_COPY_DEST) &&
        !(list.GetType() == D3D12_COMMAND_LIST_TYPE_COPY && currentState == D3D12_RESOURCE_STATE_COMMON);
    if (needBarrier) {
        const auto toCopy = uma_upload_detail::MakeUmaTransitionBarrier(
            &destBuffer, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, currentState, D3D12_RESOURCE_STATE_COPY_DEST);
        list.ResourceBarrier(1u, &toCopy);
    }
    list.CopyBufferRegion(&destBuffer, destOffset, &stagingBuffer, stagingOffset, byteCount);
    if (needBarrier) {
        const auto restore = uma_upload_detail::MakeUmaTransitionBarrier(
            &destBuffer, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, currentState);
        list.ResourceBarrier(1u, &restore);
    }
}

inline HRESULT ScarlettUmaUploader::EmitTextureCopyCommands(
    ID3D12GraphicsCommandList& list, ID3D12Resource& destTexture,
    const PreparedTextureUpload& prepared, D3D12_RESOURCE_STATES currentState) noexcept
{
    const bool allSubresources =
        prepared.firstSubresource == 0u && prepared.subresourceCount == prepared.totalNativeSubresources;
    const bool needBarrier = (currentState != D3D12_RESOURCE_STATE_COPY_DEST) &&
        !(list.GetType() == D3D12_COMMAND_LIST_TYPE_COPY && currentState == D3D12_RESOURCE_STATE_COMMON);
    std::vector<D3D12_RESOURCE_BARRIER> barriers;
    if (needBarrier) {
        if (allSubresources) {
            const auto toCopy = uma_upload_detail::MakeUmaTransitionBarrier(
                &destTexture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, currentState, D3D12_RESOURCE_STATE_COPY_DEST);
            list.ResourceBarrier(1u, &toCopy);
        } else {
            try { barriers.resize(prepared.subresourceCount); } catch (...) { return E_OUTOFMEMORY; }
            for (UINT i = 0u; i < prepared.subresourceCount; ++i) {
                barriers[i] = uma_upload_detail::MakeUmaTransitionBarrier(
                    &destTexture, prepared.firstSubresource + i, currentState, D3D12_RESOURCE_STATE_COPY_DEST);
            }
            list.ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
        }
    }
    for (UINT i = 0u; i < prepared.subresourceCount; ++i) {
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = &destTexture;
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dstLoc.SubresourceIndex = prepared.firstSubresource + i;
        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = prepared.staging.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint = prepared.footprints[i];
        list.CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
    }
    if (needBarrier) {
        if (allSubresources) {
            const auto restore = uma_upload_detail::MakeUmaTransitionBarrier(
                &destTexture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, currentState);
            list.ResourceBarrier(1u, &restore);
        } else {
            for (auto& b : barriers) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            list.ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
        }
    }
    return S_OK;
}

inline HRESULT ScarlettUmaUploader::EnsureImmediatePipelineLocked() noexcept
{
    if (immediateQueue_ && immediateFence_ && immediateEvent_) return S_OK;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    const D3D12_COMMAND_QUEUE_DESC queueDesc{
        D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    HRESULT hr = device_->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.GetAddressOf()));
    if (FAILED(hr) || !queue) return FAILED(hr) ? hr : E_FAIL;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    hr = device_->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
    if (FAILED(hr) || !fence) return FAILED(hr) ? hr : E_FAIL;
    HANDLE eventHandle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!eventHandle) return HRESULT_FROM_WIN32(GetLastError());

    immediateQueue_ = std::move(queue);
    immediateFence_ = std::move(fence);
    immediateWritableBufferFence_.reset();
    immediateEvent_ = eventHandle;
    immediateFenceValue_ = 0ull;
    latestAsyncSubmittedFenceValue_.store(0ull, std::memory_order_release);
    return S_OK;
}

template <typename RecordFn>
inline HRESULT ScarlettUmaUploader::ExecuteImmediateLocked(
    ID3D12Resource& destination,
    const Microsoft::WRL::ComPtr<ID3D12Resource>& staging,
    RecordFn&& recordFn,
    std::span<const WritableBufferOwnershipChange> ownership) noexcept
{
    HRESULT hr = EnsureImmediatePipelineLocked();
    if (FAILED(hr)) {
        return hr;
    }
    IUnknown* const uploadUses[]{&destination};

    if (uma_upload::IsAsyncImmediateUploader(this)) {
        auto ring = uma_upload_detail::GetOrCreateImmediateAsyncRing(
            immediateQueue_.Get(), immediateFence_.Get());
        if (ring) {
            const UINT64 newStagingBytes = staging ? staging->GetDesc().Width : 0ull;
            const auto sweepOrFail = [&]() noexcept -> HRESULT {
                bool directRemoved = false;
                bool copyRemoved = false;
                if (uma_upload_detail::SweepCompletedRingSlots(*ring.Get(), &directRemoved, &copyRemoved)) {
                    return S_OK;
                }
                immediateSubmissionError_ = DXGI_ERROR_DEVICE_REMOVED;
                if (directRemoved) latestAsyncSubmittedFenceValue_.store(0ull, std::memory_order_release);
                if (copyRemoved) ring->latestCopyFenceValue.store(0ull, std::memory_order_release);
                return immediateSubmissionError_;
            };
            hr = sweepOrFail();
            if (FAILED(hr)) return hr;

            // Bound total retained staging memory across async ring slots so large bursts
            // cannot grow stagingMB unboundedly while still avoiding stalls on normal uploads.
            // Deduplicate candidate staging against already-retained shared chunks so sub-allocated
            // slices from the same pooled chunk do not double-count.
            for (;;) {
                UINT64 existingBytes = 0ull;
                const UINT64 projectedBytes = uma_upload_detail::ComputeUniqueRetainedStagingBytes(
                    ring->copySlots, &ring->slots, staging.Get(), newStagingBytes, &existingBytes);
                if (existingBytes == 0ull ||
                    projectedBytes <= uma_upload_detail::ImmediateAsyncRingObject::kMaxInFlightStagingBytes) {
                    break;
                }
                const UINT64 copyBytes = uma_upload_detail::ComputeUniqueRetainedStagingBytes(ring->copySlots);
                const UINT64 directBytes = uma_upload_detail::ComputeUniqueRetainedStagingBytes(ring->slots);
                const size_t oldestCopyIdx = uma_upload_detail::FindOldestBusyRingSlot(ring->copySlots);
                const size_t oldestDirectIdx = uma_upload_detail::FindOldestBusyRingSlot(ring->slots);
                const bool waitCopy =
                    (oldestCopyIdx < uma_upload_detail::ImmediateAsyncRingObject::kSlotCount) &&
                    (ring->copyFence != nullptr) &&
                    (copyBytes >= directBytes ||
                     oldestDirectIdx >= uma_upload_detail::ImmediateAsyncRingObject::kSlotCount ||
                     !immediateFence_);
                if (waitCopy) {
                    hr = uma_upload_detail::WaitForFenceCompletion(
                        *ring->copyFence.Get(), ring->copySlots[oldestCopyIdx].fenceValue, immediateEvent_);
                    if (FAILED(hr)) {
                        immediateSubmissionError_ = hr;
                        ring->latestCopyFenceValue.store(0ull, std::memory_order_release);
                        return hr;
                    }
                } else if (oldestDirectIdx < uma_upload_detail::ImmediateAsyncRingObject::kSlotCount &&
                           immediateFence_) {
                    hr = uma_upload_detail::WaitForFenceCompletion(
                        *immediateFence_.Get(), ring->slots[oldestDirectIdx].fenceValue, immediateEvent_);
                    if (FAILED(hr)) {
                        immediateSubmissionError_ = hr;
                        latestAsyncSubmittedFenceValue_.store(0ull, std::memory_order_release);
                        return hr;
                    }
                } else {
                    break;
                }
                hr = sweepOrFail();
                if (FAILED(hr)) return hr;
            }

            constexpr size_t kSlots = uma_upload_detail::ImmediateAsyncRingObject::kSlotCount;
            const auto submitOnRing = [&](
                std::array<uma_upload_detail::ImmediateAsyncRingObject::Slot, kSlots>& ringSlots,
                size_t& nextIdx,
                ID3D12CommandQueue* q,
                ID3D12Fence* f,
                D3D12_COMMAND_LIST_TYPE listType,
                UINT64& fenceCounter,
                UINT64& maxSubmittedFence,
                std::atomic<UINT64>& latestFence,
                std::shared_ptr<WritableBufferQueueFence>& writableBufferFence,
                bool isCopyQueue,
                HRESULT& outHr) noexcept -> bool {
                size_t chosen = kSlots;
                for (size_t probe = 0u; probe < kSlots; ++probe) {
                    const size_t idx = (nextIdx + probe) % kSlots;
                    if (ringSlots[idx].fenceValue == 0ull) { chosen = idx; break; }
                }
                if (chosen == kSlots) {
                    chosen = uma_upload_detail::FindOldestBusyRingSlot(ringSlots);
                    if (chosen == kSlots) chosen = nextIdx % kSlots;
                    auto& oldestSlot = ringSlots[chosen];
                    if (oldestSlot.fenceValue != 0ull) {
                        outHr = uma_upload_detail::WaitForFenceCompletion(*f, oldestSlot.fenceValue, immediateEvent_);
                        if (FAILED(outHr)) {
                            immediateSubmissionError_ = outHr;
                            latestFence.store(0ull, std::memory_order_release);
                            return true;
                        }
                        outHr = sweepOrFail();
                        if (FAILED(outHr)) return true;
                    }
                }
                auto& slot = ringSlots[chosen];
                if (FAILED(uma_upload_detail::EnsureImmediateRecorder(
                        device_.Get(), listType, slot.allocator, slot.list))) {
                    return false;
                }
                outHr = uma_upload_detail::RecordImmediateUpload(slot.allocator, slot.list, recordFn);
                if (FAILED(outHr)) return true;
                const uint32_t auxDomain =
                    (destination.GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
                        ? uma_upload::kDomainTexture
                        : uma_upload::kDomainAll;
                outHr = uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance().QueueGpuWaitLatest(q, auxDomain);
                if (FAILED(outHr)) return true;
                if (fenceCounter >= UINT64_MAX - 1ull) {
                    outHr = E_BOUNDS;
                    return true;
                }
                const UINT64 targetVal = fenceCounter + 1ull;
                outHr = AdmitWritableBufferUses({}, uploadUses, ownership, *f, targetVal, writableBufferFence, nullptr);
                if (FAILED(outHr)) return true;
                ID3D12CommandList* execLists[] = {slot.list.Get()};
                q->ExecuteCommandLists(1u, execLists);
                fenceCounter = targetVal;
                outHr = q->Signal(f, targetVal);
                slot.staging = staging;
                slot.destination = &destination;
                slot.stagingWidthBytes = newStagingBytes;
                if (FAILED(outHr)) {
                    immediatePendingStaging_ = staging;
                    immediatePendingDestination_ = &destination;
                    immediateSubmissionError_ = outHr;
                    latestFence.store(0ull, std::memory_order_release);
                    return true;
                }
                if (writableBufferFence) {
                    writableBufferFence->lastSignalEnqueued.store(targetVal, std::memory_order_release);
                }
                latestFence.store(targetVal, std::memory_order_release);
                if (isCopyQueue) {
                    ring->copySubmittedCount.fetch_add(1ull, std::memory_order_relaxed);
                    uma_upload_detail::GlobalAsyncCopyQueueSubmittedCount().fetch_add(1ull, std::memory_order_relaxed);
                    uma_upload_detail::GlobalAnyAsyncCopySubmittedFlag().store(true, std::memory_order_release);
                }
                slot.fenceValue = targetVal;
                maxSubmittedFence = targetVal;
                nextIdx = (chosen + 1u) % kSlots;
                outHr = S_OK;
                return true;
            };

            // Fast path: route Copy-queue-compatible async immediate uploads (COMMON)
            // onto the dedicated hardware D3D12_COMMAND_LIST_TYPE_COPY engine off the 3D queue.
            if (uma_upload_detail::ThreadPreferImmediateCopyQueue() &&
                uma_upload_detail::EnsureCopyQueueLocked(*ring.Get(), device_.Get())) {
                HRESULT copyHr = S_OK;
                if (submitOnRing(ring->copySlots, ring->nextCopySlot, ring->copyQueue.Get(),
                                 ring->copyFence.Get(), D3D12_COMMAND_LIST_TYPE_COPY,
                                 ring->copyFenceValue, ring->maxSubmittedCopyFenceValue,
                                 ring->latestCopyFenceValue, ring->copyWritableBufferFence, /*isCopyQueue=*/true, copyHr)) {
                    return copyHr;
                }
            }

            HRESULT directHr = S_OK;
            if (submitOnRing(ring->slots, ring->nextSlot, immediateQueue_.Get(),
                             immediateFence_.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT,
                             immediateFenceValue_, ring->maxSubmittedFenceValue,
                             latestAsyncSubmittedFenceValue_, immediateWritableBufferFence_, /*isCopyQueue=*/false, directHr)) {
                return directHr;
            }
        }
    }

    hr = uma_upload_detail::EnsureImmediateRecorder(
        device_.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, immediateAllocator_, immediateList_);
    if (FAILED(hr)) return hr;
    hr = uma_upload_detail::RecordImmediateUpload(immediateAllocator_, immediateList_, recordFn);
    if (FAILED(hr)) return hr;

    const uint32_t syncAuxDomain =
        (destination.GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
            ? uma_upload::kDomainTexture
            : uma_upload::kDomainAll;
    hr = uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance().QueueGpuWaitLatest(
        immediateQueue_.Get(), syncAuxDomain);
    if (FAILED(hr)) return hr;
    if (immediateFenceValue_ >= UINT64_MAX - 1ull) return E_BOUNDS;
    const UINT64 targetValue = immediateFenceValue_ + 1ull;
    hr = AdmitWritableBufferUses({}, uploadUses, ownership, *immediateFence_.Get(),
                                 targetValue, immediateWritableBufferFence_, nullptr);
    if (FAILED(hr)) return hr;
    ID3D12CommandList* lists[] = {immediateList_.Get()};
    immediateQueue_->ExecuteCommandLists(1u, lists);

    immediateFenceValue_ = targetValue;
    hr = immediateQueue_->Signal(immediateFence_.Get(), targetValue);
    if (SUCCEEDED(hr)) {
        if (immediateWritableBufferFence_) {
            immediateWritableBufferFence_->lastSignalEnqueued.store(targetValue, std::memory_order_release);
        }
        hr = WaitForFenceWithEvent(immediateFence_.Get(), targetValue, immediateEvent_, INFINITE);
    }
    if (FAILED(hr)) {
        // Commands were already submitted. Keep their resources alive and
        // block scratch reuse when fence completion cannot be confirmed.
        immediatePendingStaging_ = staging;
        immediatePendingDestination_ = &destination;
        immediateSubmissionError_ = hr;
        latestAsyncSubmittedFenceValue_.store(0ull, std::memory_order_release);
        return hr;
    }
    return S_OK;
}

} // namespace pc_compat
