#pragma once

#include "uma_upload_staging.h"
#include "../scarlett_fence_wait.h"

#include <array>
#include <utility>
#include <vector>

namespace pc_compat {

namespace uma_upload_detail {

inline constexpr GUID kImmediateAsyncRingGuid = {
    0x6c1f94b2u, 0x72d8u, 0x4a51u, {0x8du, 0x40u, 0x19u, 0xe3u, 0x5bu, 0xc7u, 0x2au, 0x84u}};

// Non-blocking 16-slot immediate command allocator + staging/destination keep-alive ring.
// Attached via SetPrivateDataInterface to ScarlettUmaUploader::immediateQueue_ so its
// lifetime is tied cleanly to the queue with zero reference cycles and waits for the
// final submitted fence value on teardown. Also lazily owns a dedicated hardware
// D3D12_COMMAND_LIST_TYPE_COPY command queue + 16-slot ring + fence so COMMON async
// immediate DMA uploads execute on the hardware GPU Copy Engine off the 3D queue via
// implicit COMMON -> COPY_DEST -> COMMON promotion/decay.
class ImmediateAsyncRingObject final : public IUnknown {
public:
    static constexpr size_t kSlotCount = 16u;
    static constexpr UINT64 kMaxInFlightStagingBytes = 32ull * 1024ull * 1024ull;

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
    bool copyInitAttempted = false;
    std::array<Slot, kSlotCount> copySlots{};
    size_t nextCopySlot = 0u;
    UINT64 copyFenceValue = 0ull;
    UINT64 maxSubmittedCopyFenceValue = 0ull;
    std::atomic<UINT64> latestCopyFenceValue{0ull};
    std::atomic<UINT64> copySubmittedCount{0ull};

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) noexcept override
    {
        if (!ppvObject) {
            return E_POINTER;
        }
        if (IsEqualIID(riid, IID_IUnknown)) {
            *ppvObject = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG remaining = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (remaining == 0u) {
            delete this;
        }
        return remaining;
    }

private:
    ~ImmediateAsyncRingObject() noexcept
    {
        const auto drainFence = [](ID3D12Fence* f, UINT64 target) noexcept {
            if (!f || target == 0ull) {
                return;
            }
            static_cast<void>(WaitForFenceProgress(f, target, 5000u));
        };
        drainFence(fence.Get(), maxSubmittedFenceValue);
        drainFence(copyFence.Get(), maxSubmittedCopyFenceValue);
        const auto resetSlots = [](auto& arr) noexcept {
            for (auto& slot : arr) {
                slot = {};
            }
        };
        resetSlots(slots);
        resetSlots(copySlots);
        fence.Reset();
        copyFence.Reset();
        copyQueue.Reset();
    }

    std::atomic<ULONG> refs_{1u};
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

inline bool EnsureRingSlotRecorder(
    ID3D12Device* device,
    D3D12_COMMAND_LIST_TYPE listType,
    ImmediateAsyncRingObject::Slot& slot) noexcept
{
    if (slot.allocator != nullptr && slot.list != nullptr) {
        return true;
    }
    if (!device) {
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    if (SUCCEEDED(device->CreateCommandAllocator(listType, IID_PPV_ARGS(alloc.GetAddressOf()))) &&
        alloc &&
        SUCCEEDED(device->CreateCommandList(0u, listType, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf()))) &&
        list &&
        SUCCEEDED(list->Close())) {
        slot.allocator = std::move(alloc);
        slot.list = std::move(list);
        return true;
    }
    return false;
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
    const std::array<ImmediateAsyncRingObject::Slot, ImmediateAsyncRingObject::kSlotCount>* second = nullptr) noexcept
{
    std::array<ID3D12Resource*, ImmediateAsyncRingObject::kSlotCount * 2u> seen{};
    size_t seenCount = 0u;
    UINT64 total = 0ull;
    const auto accum = [&](const auto& arr) noexcept {
        for (const auto& s : arr) {
            ID3D12Resource* res = s.staging.Get();
            if (!res || s.stagingWidthBytes == 0ull) continue;
            bool dup = false;
            for (size_t i = 0u; i < seenCount; ++i) {
                if (seen[i] == res) { dup = true; break; }
            }
            if (!dup && seenCount < seen.size()) {
                seen[seenCount++] = res;
                total += s.stagingWidthBytes;
            }
        }
    };
    accum(first);
    if (second) accum(*second);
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
    explicit ScopedPreferImmediateCopyQueue(bool enable) noexcept
        : prev(ThreadPreferImmediateCopyQueue())
    {
        ThreadPreferImmediateCopyQueue() = enable;
    }
    ~ScopedPreferImmediateCopyQueue() noexcept
    {
        ThreadPreferImmediateCopyQueue() = prev;
    }
};

inline bool EnsureCopyQueueLocked(ImmediateAsyncRingObject& ring, ID3D12Device* device) noexcept
{
    if (ring.copyQueue && ring.copyFence) {
        return true;
    }
    if (ring.copyInitAttempted || !device) {
        return false;
    }
    ring.copyInitAttempted = true;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    const D3D12_COMMAND_QUEUE_DESC qDesc{
        D3D12_COMMAND_LIST_TYPE_COPY,
        D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
        D3D12_COMMAND_QUEUE_FLAG_NONE,
        0u,
    };
    if (FAILED(device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(queue.GetAddressOf()))) || !queue) {
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))) || !fence) {
        return false;
    }
    ring.copyQueue = std::move(queue);
    ring.copyFence = std::move(fence);
    return true;
}

inline Microsoft::WRL::ComPtr<ImmediateAsyncRingObject> GetOrCreateImmediateAsyncRing(
    ID3D12CommandQueue* queue,
    ID3D12Fence* fence) noexcept
{
    Microsoft::WRL::ComPtr<ImmediateAsyncRingObject> ring;
    if (!queue || !fence) {
        return ring;
    }
    IUnknown* rawUnk = nullptr;
    UINT dataSize = sizeof(rawUnk);
    if (SUCCEEDED(queue->GetPrivateData(kImmediateAsyncRingGuid, &dataSize, &rawUnk)) &&
        dataSize == sizeof(rawUnk) && rawUnk != nullptr) {
        ring.Attach(static_cast<ImmediateAsyncRingObject*>(rawUnk));
        return ring;
    }
    ring.Attach(new (std::nothrow) ImmediateAsyncRingObject());
    if (!ring) {
        return ring;
    }
    ring->fence = fence;
    if (FAILED(queue->SetPrivateDataInterface(kImmediateAsyncRingGuid, ring.Get()))) {
        ring.Reset();
    }
    return ring;
}

struct AsyncImmediateUploaderRegistry {
    std::atomic<uint32_t> activeCount{0u};
    std::atomic<const ScarlettUmaUploader*> fastSingleUploader{nullptr};
    std::mutex mutex;
    std::vector<std::weak_ptr<ScarlettUmaUploader>> uploaders;

    static AsyncImmediateUploaderRegistry& Instance() noexcept
    {
        static AsyncImmediateUploaderRegistry reg;
        return reg;
    }

    template <typename VisitFn>
    void CompactAndPublishLocked(VisitFn&& visitLive) noexcept
    {
        size_t writeIdx = 0u;
        for (size_t i = 0u; i < uploaders.size(); ++i) {
            if (auto locked = uploaders[i].lock()) {
                visitLive(std::move(locked));
                if (writeIdx != i) uploaders[writeIdx] = std::move(uploaders[i]);
                ++writeIdx;
            }
        }
        uploaders.resize(writeIdx);
        const uint32_t count = static_cast<uint32_t>(uploaders.size());
        const ScarlettUmaUploader* singlePtr = nullptr;
        if (count == 1u) {
            if (auto locked = uploaders[0].lock()) singlePtr = locked.get();
        }
        fastSingleUploader.store(singlePtr, std::memory_order_release);
        activeCount.store(count, std::memory_order_release);
    }
};

} // namespace uma_upload_detail

namespace uma_upload {

inline void RegisterAsyncImmediateUploader(
    const std::shared_ptr<ScarlettUmaUploader>& uploader) noexcept
{
    if (!uploader) return;
    auto& reg = uma_upload_detail::AsyncImmediateUploaderRegistry::Instance();
    std::lock_guard<std::mutex> lock(reg.mutex);
    bool found = false;
    reg.CompactAndPublishLocked([&](std::shared_ptr<ScarlettUmaUploader>&& live) noexcept {
        if (live.get() == uploader.get()) found = true;
    });
    if (!found) {
        try {
            reg.uploaders.push_back(uploader);
            const uint32_t count = static_cast<uint32_t>(reg.uploaders.size());
            reg.fastSingleUploader.store(count == 1u ? uploader.get() : nullptr, std::memory_order_release);
            reg.activeCount.store(count, std::memory_order_release);
        } catch (...) {
        }
    }
}

inline bool IsAsyncImmediateUploader(const ScarlettUmaUploader* uploader) noexcept
{
    if (!uploader) return false;
    auto& reg = uma_upload_detail::AsyncImmediateUploaderRegistry::Instance();
    const uint32_t count = reg.activeCount.load(std::memory_order_acquire);
    if (count == 0u) return false;
    if (count == 1u) return reg.fastSingleUploader.load(std::memory_order_acquire) == uploader;
    std::lock_guard<std::mutex> lock(reg.mutex);
    bool matched = false;
    reg.CompactAndPublishLocked([&](std::shared_ptr<ScarlettUmaUploader>&& live) noexcept {
        if (live.get() == uploader) matched = true;
    });
    return matched;
}

inline UINT64 GetGlobalAsyncCopyQueueSubmittedCount() noexcept
{
    return uma_upload_detail::GlobalAsyncCopyQueueSubmittedCount().load(std::memory_order_relaxed);
}

inline void WaitPendingAsyncUploadsOnQueue(ID3D12CommandQueue* consumerQueue) noexcept
{
    if (!consumerQueue) return;
    auto& reg = uma_upload_detail::AsyncImmediateUploaderRegistry::Instance();
    if (reg.activeCount.load(std::memory_order_acquire) == 0u) return;
    constexpr size_t kInlineCapacity = 4u;
    std::array<std::shared_ptr<ScarlettUmaUploader>, kInlineCapacity> inlineUploaders{};
    size_t inlineCount = 0u;
    std::vector<std::shared_ptr<ScarlettUmaUploader>> extraUploaders;
    {
        std::lock_guard<std::mutex> lock(reg.mutex);
        reg.CompactAndPublishLocked([&](std::shared_ptr<ScarlettUmaUploader>&& live) noexcept {
            if (inlineCount < kInlineCapacity) {
                inlineUploaders[inlineCount++] = std::move(live);
            } else {
                try { extraUploaders.push_back(std::move(live)); } catch (...) {}
            }
        });
    }
    for (size_t i = 0u; i < inlineCount; ++i) {
        inlineUploaders[i]->SyncPendingImmediateUploadsOnQueue(consumerQueue);
    }
    for (const auto& uploader : extraUploaders) {
        if (uploader) uploader->SyncPendingImmediateUploadsOnQueue(consumerQueue);
    }
    TranslatedAsyncUploadHooks asyncHooks{};
    if (SnapshotTranslatedAsyncUploadHooks(asyncHooks) && asyncHooks.waitPendingOnQueue) {
        asyncHooks.waitPendingOnQueue(consumerQueue);
    }
}

} // namespace uma_upload

inline void ScarlettUmaUploader::SyncPendingImmediateUploadsOnQueue(
    ID3D12CommandQueue* consumerQueue) noexcept
{
    if (!consumerQueue) {
        return;
    }
    if (latestAsyncSubmittedFenceValue_.load(std::memory_order_acquire) == 0ull &&
        !uma_upload_detail::GlobalAnyAsyncCopySubmittedFlag().load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(immediateMutex_);
    if (!immediateQueue_) {
        return;
    }
    auto ring = uma_upload_detail::GetOrCreateImmediateAsyncRing(
        immediateQueue_.Get(), immediateFence_.Get());
    if (ring) {
        uma_upload_detail::SweepCompletedRingSlots(*ring.Get());
    }
    const UINT64 latestDirect = latestAsyncSubmittedFenceValue_.load(std::memory_order_acquire);
    const UINT64 latestCopy = ring ? ring->latestCopyFenceValue.load(std::memory_order_acquire) : 0ull;
    const bool needDirectWait =
        (latestDirect != 0ull) && immediateFence_ && (immediateQueue_.Get() != consumerQueue);
    const bool needCopyWait =
        (latestCopy != 0ull) && ring && ring->copyFence && ring->copyQueue &&
        (ring->copyQueue.Get() != consumerQueue);
    if (!needDirectWait && !needCopyWait) {
        return;
    }
    const bool directPending = needDirectWait && [&]() noexcept {
        const UINT64 completed = immediateFence_->GetCompletedValue();
        return completed != UINT64_MAX && completed < latestDirect;
    }();
    const bool copyPending = needCopyWait && [&]() noexcept {
        const UINT64 completed = ring->copyFence->GetCompletedValue();
        return completed != UINT64_MAX && completed < latestCopy;
    }();
    if (!directPending && !copyPending) {
        return;
    }
    if (device_) {
        Microsoft::WRL::ComPtr<ID3D12Device> consumerDevice;
        if (FAILED(consumerQueue->GetDevice(IID_PPV_ARGS(consumerDevice.GetAddressOf()))) ||
            !consumerDevice) {
            return;
        }
        if (consumerDevice.Get() != device_.Get()) {
            Microsoft::WRL::ComPtr<IUnknown> consumerUnk;
            Microsoft::WRL::ComPtr<IUnknown> uploaderUnk;
            if (FAILED(consumerDevice.As(&consumerUnk)) ||
                FAILED(device_.As(&uploaderUnk)) ||
                consumerUnk.Get() != uploaderUnk.Get()) {
                return;
            }
        }
    }
    if (directPending) {
        static_cast<void>(consumerQueue->Wait(immediateFence_.Get(), latestDirect));
    }
    if (copyPending) {
        static_cast<void>(consumerQueue->Wait(ring->copyFence.Get(), latestCopy));
    }
}

inline HRESULT ScarlettUmaUploader::RecordTextureUpload(
    ID3D12GraphicsCommandList& list,
    ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const void* cpuSrc,
    D3D12_RESOURCE_STATES currentState,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& retainedStaging,
    UINT firstSubresource,
    UINT subresourceCount,
    bool skipIfAllZero,
    bool skipRangeValidation,
    const ScarlettTextureLayout* precomputedLayout) noexcept
{
    if (!device_) {
        RecordFailure();
        return E_UNEXPECTED;
    }
    if (list.GetType() == D3D12_COMMAND_LIST_TYPE_COPY &&
        currentState != D3D12_RESOURCE_STATE_COMMON &&
        currentState != D3D12_RESOURCE_STATE_COPY_DEST) {
        RecordFailure();
        return E_INVALIDARG;
    }

    PreparedTextureUpload prepared;
    const HRESULT hr = PrepareTextureStaging(
        destTexture, scarlettDesc, cpuSrc, firstSubresource, subresourceCount,
        skipIfAllZero, StagingUsage::RecordedTexture, prepared, skipRangeValidation, precomputedLayout);
    if (hr != S_OK) {
        return hr;
    }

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
    ID3D12Resource& destBuffer,
    const void* cpuSrc,
    UINT64 byteCount,
    UINT64 destOffset,
    D3D12_RESOURCE_STATES currentState,
    bool skipIfAllZero) noexcept
{
    if (!device_) {
        RecordFailure();
        return E_UNEXPECTED;
    }
    const bool asyncMode = uma_upload::IsAsyncImmediateUploader(this);
    const StagingUsage stagingUsage = asyncMode ? StagingUsage::Dedicated : StagingUsage::Immediate;
    Microsoft::WRL::ComPtr<ID3D12Resource> staging;
    if (asyncMode) {
        // Prepare dedicated staging buffer & memcpy OUTSIDE immediateMutex_ so concurrent
        // upload callers do not serialize CPU copies on the GPU submission mutex.
        const HRESULT prepHr = PrepareBufferStaging(destBuffer, cpuSrc, byteCount, destOffset,
                                                    skipIfAllZero, stagingUsage, staging);
        if (prepHr != S_OK) {
            return prepHr;
        }
    }

    std::lock_guard<std::mutex> lock(immediateMutex_);
    if (FAILED(immediateSubmissionError_)) {
        RecordFailure();
        return immediateSubmissionError_;
    }

    if (!asyncMode) {
        const HRESULT prepHr = PrepareBufferStaging(destBuffer, cpuSrc, byteCount, destOffset,
                                                    skipIfAllZero, stagingUsage, staging);
        if (prepHr != S_OK) {
            return prepHr;
        }
    }

    const uma_upload_detail::ScopedPreferImmediateCopyQueue copyHint(
        asyncMode && (currentState == D3D12_RESOURCE_STATE_COMMON));
    const HRESULT execHr = ExecuteImmediateLocked(destBuffer, staging, [&](ID3D12GraphicsCommandList& list) noexcept {
        EmitBufferCopyCommands(list, destBuffer, *staging.Get(), byteCount, destOffset, currentState);
        return S_OK;
    });
    if (FAILED(execHr)) {
        RecordFailure();
        return execHr;
    }

    buffersUploaded_.fetch_add(1u, std::memory_order_relaxed);
    bytesUploaded_.fetch_add(byteCount, std::memory_order_relaxed);
    return S_OK;
}

inline HRESULT ScarlettUmaUploader::UploadTextureNow(
    ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const void* cpuSrc,
    D3D12_RESOURCE_STATES currentState,
    bool skipIfAllZero,
    const ScarlettTextureLayout* precomputedLayout) noexcept
{
    if (!device_) {
        RecordFailure();
        return E_UNEXPECTED;
    }
    const bool asyncMode = uma_upload::IsAsyncImmediateUploader(this);
    const StagingUsage stagingUsage = asyncMode ? StagingUsage::RecordedTexture : StagingUsage::Immediate;

    ScarlettTextureLayout computedLayout{};
    const ScarlettTextureLayout* layoutPtr = precomputedLayout;
    if (!layoutPtr && ComputeScarlettTextureLayout(scarlettDesc, computedLayout) == S_OK) {
        layoutPtr = &computedLayout;
    }

    // Translated-path async GPU Compute detile (Rdna2AsyncTextureUploader) and
    // async Copy Queue (UmaTextureAheadUploader) fast path for COMMON textures.
    if (asyncMode && currentState == D3D12_RESOURCE_STATE_COMMON && layoutPtr != nullptr) {
        uma_upload::TranslatedAsyncUploadHooks asyncHooks{};
        if (uma_upload::SnapshotTranslatedAsyncUploadHooks(asyncHooks) &&
            asyncHooks.trySubmitAsyncTexture != nullptr) {
            UINT64 asyncUploadedBytes = 0ull;
            const HRESULT asyncHr = asyncHooks.trySubmitAsyncTexture(
                this, device_.Get(), destTexture, scarlettDesc, *layoutPtr,
                cpuSrc, skipIfAllZero, &asyncUploadedBytes);
            if (asyncHr == S_OK) {
                texturesUploaded_.fetch_add(1u, std::memory_order_relaxed);
                bytesUploaded_.fetch_add(asyncUploadedBytes, std::memory_order_relaxed);
                uma_upload_detail::GlobalAsyncCopyQueueSubmittedCount().fetch_add(
                    1ull, std::memory_order_relaxed);
                return S_OK;
            }
            if (asyncHr == S_FALSE) {
                RecordAllZero();
                return S_FALSE;
            }
            if (asyncHr == HRESULT_FROM_WIN32(ERROR_NOACCESS) || asyncHr == E_POINTER) {
                RecordUnreadable();
                return asyncHr;
            }
        }
    }

    const auto prepareTexture = [&](PreparedTextureUpload& prepared) noexcept {
        return PrepareTextureStaging(destTexture, scarlettDesc, cpuSrc,
                                     0u, UINT_MAX, skipIfAllZero, stagingUsage, prepared,
                                     /*skipRangeValidation=*/false, layoutPtr);
    };

    PreparedTextureUpload prepared;
    if (asyncMode) {
        // Detile & copy texture into recorded staging chunk OUTSIDE immediateMutex_ so
        // multi-threaded uploads run CPU detiling in parallel without blocking queue submission.
        const HRESULT prepHr = prepareTexture(prepared);
        if (prepHr != S_OK) {
            return prepHr;
        }
    }

    std::lock_guard<std::mutex> lock(immediateMutex_);
    if (FAILED(immediateSubmissionError_)) {
        RecordFailure();
        return immediateSubmissionError_;
    }

    if (!asyncMode) {
        const HRESULT prepHr = prepareTexture(prepared);
        if (prepHr != S_OK) {
            return prepHr;
        }
    }

    const uma_upload_detail::ScopedPreferImmediateCopyQueue copyHint(
        asyncMode && (currentState == D3D12_RESOURCE_STATE_COMMON));
    const HRESULT execHr = ExecuteImmediateLocked(
        destTexture, prepared.staging, [&](ID3D12GraphicsCommandList& list) noexcept {
            return EmitTextureCopyCommands(list, destTexture, prepared, currentState);
        });
    if (FAILED(execHr)) {
        RecordFailure();
        return execHr;
    }

    uma_upload::NotifySubresourceDedupInvalidated(&destTexture);
    texturesUploaded_.fetch_add(1u, std::memory_order_relaxed);
    bytesUploaded_.fetch_add(prepared.stagingBytes, std::memory_order_relaxed);
    return S_OK;
}

inline HRESULT ScarlettUmaUploader::UploadTextureCallback(
    void* context,
    ID3D12Device& device,
    ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const void* cpuSrc) noexcept
{
    static_cast<void>(device);
    if (!context) {
        return E_POINTER;
    }
    return static_cast<ScarlettUmaUploader*>(context)->UploadTextureNow(
        destTexture, scarlettDesc, cpuSrc, D3D12_RESOURCE_STATE_COMMON);
}

inline void ScarlettUmaUploader::EmitBufferCopyCommands(
    ID3D12GraphicsCommandList& list,
    ID3D12Resource& destBuffer,
    ID3D12Resource& stagingBuffer,
    UINT64 byteCount,
    UINT64 destOffset,
    D3D12_RESOURCE_STATES currentState) noexcept
{
    const bool copyQueueImplicitCommon =
        (list.GetType() == D3D12_COMMAND_LIST_TYPE_COPY) &&
        (currentState == D3D12_RESOURCE_STATE_COMMON);
    if (currentState != D3D12_RESOURCE_STATE_COPY_DEST && !copyQueueImplicitCommon) {
        const auto toCopy = uma_upload_detail::MakeUmaTransitionBarrier(
            &destBuffer, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            currentState, D3D12_RESOURCE_STATE_COPY_DEST);
        list.ResourceBarrier(1u, &toCopy);
    }
    list.CopyBufferRegion(&destBuffer, destOffset, &stagingBuffer, 0ull, byteCount);
    if (currentState != D3D12_RESOURCE_STATE_COPY_DEST && !copyQueueImplicitCommon) {
        const auto restore = uma_upload_detail::MakeUmaTransitionBarrier(
            &destBuffer, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_DEST, currentState);
        list.ResourceBarrier(1u, &restore);
    }
}

inline HRESULT ScarlettUmaUploader::EmitTextureCopyCommands(
    ID3D12GraphicsCommandList& list,
    ID3D12Resource& destTexture,
    const PreparedTextureUpload& prepared,
    D3D12_RESOURCE_STATES currentState) noexcept
{
    const bool allSubresources =
        prepared.firstSubresource == 0u && prepared.subresourceCount == prepared.totalNativeSubresources;
    std::vector<D3D12_RESOURCE_BARRIER> barriers;
    const bool copyQueueImplicitCommon =
        (list.GetType() == D3D12_COMMAND_LIST_TYPE_COPY) &&
        (currentState == D3D12_RESOURCE_STATE_COMMON);
    const bool needBarrier = (currentState != D3D12_RESOURCE_STATE_COPY_DEST && !copyQueueImplicitCommon);
    if (needBarrier) {
        if (allSubresources) {
            const auto toCopy = uma_upload_detail::MakeUmaTransitionBarrier(
                &destTexture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                currentState, D3D12_RESOURCE_STATE_COPY_DEST);
            list.ResourceBarrier(1u, &toCopy);
        } else {
            try {
                barriers.resize(prepared.subresourceCount);
            } catch (...) {
                return E_OUTOFMEMORY;
            }
            for (UINT i = 0u; i < prepared.subresourceCount; ++i) {
                barriers[i] = uma_upload_detail::MakeUmaTransitionBarrier(
                    &destTexture, prepared.firstSubresource + i,
                    currentState, D3D12_RESOURCE_STATE_COPY_DEST);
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
                &destTexture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COPY_DEST, currentState);
            list.ResourceBarrier(1u, &restore);
        } else {
            for (auto& b : barriers) {
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            }
            list.ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
        }
    }
    return S_OK;
}

inline HRESULT ScarlettUmaUploader::EnsureImmediatePipelineLocked() noexcept
{
    if (immediateQueue_ && immediateAllocator_ && immediateList_ && immediateFence_ && immediateEvent_) {
        return S_OK;
    }

    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    const D3D12_COMMAND_QUEUE_DESC queueDesc{
        D3D12_COMMAND_LIST_TYPE_DIRECT,
        D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
        D3D12_COMMAND_QUEUE_FLAG_NONE,
        0u,
    };
    HRESULT hr = device_->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.GetAddressOf()));
    if (FAILED(hr) || !queue) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                         IID_PPV_ARGS(allocator.GetAddressOf()));
    if (FAILED(hr) || !allocator) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    hr = device_->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                    IID_PPV_ARGS(list.GetAddressOf()));
    if (FAILED(hr) || !list) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    hr = list->Close();
    if (FAILED(hr)) {
        return hr;
    }

    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    hr = device_->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
    if (FAILED(hr) || !fence) {
        return FAILED(hr) ? hr : E_FAIL;
    }

    HANDLE eventHandle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!eventHandle) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    immediateQueue_ = std::move(queue);
    immediateAllocator_ = std::move(allocator);
    immediateList_ = std::move(list);
    immediateFence_ = std::move(fence);
    immediateEvent_ = eventHandle;
    immediateFenceValue_ = 0ull;
    latestAsyncSubmittedFenceValue_.store(0ull, std::memory_order_release);
    return S_OK;
}

template <typename RecordFn>
inline HRESULT ScarlettUmaUploader::ExecuteImmediateLocked(
    ID3D12Resource& destination,
    const Microsoft::WRL::ComPtr<ID3D12Resource>& staging,
    RecordFn&& recordFn) noexcept
{
    HRESULT hr = EnsureImmediatePipelineLocked();
    if (FAILED(hr)) {
        return hr;
    }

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
            // cannot grow stagingMB unboundedly while still avoiding stalls on normal textures.
            while (uma_upload_detail::ComputeUniqueRetainedStagingBytes(ring->copySlots, &ring->slots) + newStagingBytes >
                   uma_upload_detail::ImmediateAsyncRingObject::kMaxInFlightStagingBytes) {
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
                        static_cast<void>(uma_upload_detail::SweepCompletedRingSlots(*ring.Get()));
                    }
                }
                auto& slot = ringSlots[chosen];
                if (!uma_upload_detail::EnsureRingSlotRecorder(device_.Get(), listType, slot)) {
                    return false;
                }
                outHr = slot.allocator->Reset();
                if (SUCCEEDED(outHr)) outHr = slot.list->Reset(slot.allocator.Get(), nullptr);
                if (FAILED(outHr)) return true;
                outHr = recordFn(*slot.list.Get());
                if (FAILED(outHr)) { static_cast<void>(slot.list->Close()); return true; }
                outHr = slot.list->Close();
                if (FAILED(outHr)) return true;
                ID3D12CommandList* execLists[] = {slot.list.Get()};
                q->ExecuteCommandLists(1u, execLists);
                const UINT64 targetVal = ++fenceCounter;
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
                                 ring->latestCopyFenceValue, /*isCopyQueue=*/true, copyHr)) {
                    return copyHr;
                }
            }

            HRESULT directHr = S_OK;
            if (submitOnRing(ring->slots, ring->nextSlot, immediateQueue_.Get(),
                             immediateFence_.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT,
                             immediateFenceValue_, ring->maxSubmittedFenceValue,
                             latestAsyncSubmittedFenceValue_, /*isCopyQueue=*/false, directHr)) {
                return directHr;
            }
        }
    }

    hr = immediateAllocator_->Reset();
    if (FAILED(hr)) {
        return hr;
    }
    hr = immediateList_->Reset(immediateAllocator_.Get(), nullptr);
    if (FAILED(hr)) {
        return hr;
    }

    hr = recordFn(*immediateList_.Get());
    if (FAILED(hr)) {
        static_cast<void>(immediateList_->Close());
        return hr;
    }

    hr = immediateList_->Close();
    if (FAILED(hr)) {
        return hr;
    }

    ID3D12CommandList* lists[] = {immediateList_.Get()};
    immediateQueue_->ExecuteCommandLists(1u, lists);

    const UINT64 targetValue = ++immediateFenceValue_;
    hr = immediateQueue_->Signal(immediateFence_.Get(), targetValue);
    if (SUCCEEDED(hr)) {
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
