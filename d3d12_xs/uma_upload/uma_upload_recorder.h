#pragma once

#include "uma_upload_staging.h"

#include <array>
#include <limits>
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
class ImmediateAsyncRingObject final : public IUnknown {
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
            const UINT64 completed = f->GetCompletedValue();
            if (completed != UINT64_MAX && completed < target) {
                HANDLE waitEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (waitEv) {
                    if (SUCCEEDED(f->SetEventOnCompletion(target, waitEv))) {
                        static_cast<void>(WaitForSingleObject(waitEv, 5000u));
                    }
                    CloseHandle(waitEv);
                } else {
                    static_cast<void>(f->SetEventOnCompletion(target, nullptr));
                }
            }
        };
        drainFence(fence.Get(), maxSubmittedFenceValue);
        drainFence(copyFence.Get(), maxSubmittedCopyFenceValue);
        for (auto& slot : slots) {
            slot.list.Reset();
            slot.allocator.Reset();
            slot.staging.Reset();
            slot.destination.Reset();
            slot.fenceValue = 0ull;
            slot.stagingWidthBytes = 0ull;
        }
        for (auto& slot : copySlots) {
            slot.list.Reset();
            slot.allocator.Reset();
            slot.staging.Reset();
            slot.destination.Reset();
            slot.fenceValue = 0ull;
            slot.stagingWidthBytes = 0ull;
        }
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
    if (targetValue == 0ull) {
        return S_OK;
    }
    const UINT64 cur = fence.GetCompletedValue();
    if (cur == UINT64_MAX) {
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    if (cur >= targetValue) {
        return S_OK;
    }
    HRESULT hr = fence.SetEventOnCompletion(targetValue, waitEvent);
    if (SUCCEEDED(hr) && waitEvent && WaitForSingleObject(waitEvent, INFINITE) != WAIT_OBJECT_0) {
        hr = HRESULT_FROM_WIN32(GetLastError());
    }
    if (FAILED(hr) || fence.GetCompletedValue() < targetValue) {
        hr = fence.SetEventOnCompletion(targetValue, nullptr);
    }
    if (SUCCEEDED(hr) && fence.GetCompletedValue() == UINT64_MAX) {
        hr = DXGI_ERROR_DEVICE_REMOVED;
    }
    return hr;
}

inline bool SweepCompletedRingSlots(
    ImmediateAsyncRingObject& ring,
    bool* outDirectDeviceRemoved = nullptr,
    bool* outCopyDeviceRemoved = nullptr) noexcept
{
    bool ok = true;
    if (outDirectDeviceRemoved) {
        *outDirectDeviceRemoved = false;
    }
    if (outCopyDeviceRemoved) {
        *outCopyDeviceRemoved = false;
    }
    if (ring.fence) {
        const UINT64 completed = ring.fence->GetCompletedValue();
        if (completed == UINT64_MAX) {
            if (outDirectDeviceRemoved) {
                *outDirectDeviceRemoved = true;
            }
            ok = false;
        } else {
            for (auto& s : ring.slots) {
                if (s.fenceValue != 0ull && s.fenceValue <= completed) {
                    s.staging.Reset();
                    s.destination.Reset();
                    s.fenceValue = 0ull;
                    s.stagingWidthBytes = 0ull;
                }
            }
        }
    }
    if (ring.copyFence) {
        const UINT64 copyCompleted = ring.copyFence->GetCompletedValue();
        if (copyCompleted == UINT64_MAX) {
            if (outCopyDeviceRemoved) {
                *outCopyDeviceRemoved = true;
            }
            ok = false;
        } else {
            for (auto& s : ring.copySlots) {
                if (s.fenceValue != 0ull && s.fenceValue <= copyCompleted) {
                    s.staging.Reset();
                    s.destination.Reset();
                    s.fenceValue = 0ull;
                    s.stagingWidthBytes = 0ull;
                }
            }
        }
    }
    return ok;
}

inline UINT64 ComputeUniqueRetainedStagingBytesForArray(
    const std::array<ImmediateAsyncRingObject::Slot, ImmediateAsyncRingObject::kSlotCount>& arr) noexcept
{
    std::array<ID3D12Resource*, ImmediateAsyncRingObject::kSlotCount> seen{};
    size_t seenCount = 0u;
    UINT64 total = 0ull;
    for (const auto& s : arr) {
        ID3D12Resource* res = s.staging.Get();
        if (!res || s.stagingWidthBytes == 0ull) {
            continue;
        }
        bool dup = false;
        for (size_t i = 0u; i < seenCount; ++i) {
            if (seen[i] == res) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            seen[seenCount++] = res;
            total += s.stagingWidthBytes;
        }
    }
    return total;
}

inline UINT64 ComputeUniqueRetainedStagingBytes(const ImmediateAsyncRingObject& ring) noexcept
{
    std::array<ID3D12Resource*, ImmediateAsyncRingObject::kSlotCount * 2u> seen{};
    size_t seenCount = 0u;
    UINT64 total = 0ull;
    const auto accum = [&](const auto& arr) noexcept {
        for (const auto& s : arr) {
            ID3D12Resource* res = s.staging.Get();
            if (!res || s.stagingWidthBytes == 0ull) {
                continue;
            }
            bool dup = false;
            for (size_t i = 0u; i < seenCount; ++i) {
                if (seen[i] == res) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                seen[seenCount++] = res;
                total += s.stagingWidthBytes;
            }
        }
    };
    accum(ring.copySlots);
    accum(ring.slots);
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

struct LinearSpanInfo {
    UINT subresourceIndex = 0u;
    UINT level = 0u;
    UINT slice = 0u;
    size_t umaOffsetBytes = 0u;
    size_t umaReadBytes = 0u;
    uint64_t origVa = 0ull;
    uint64_t resolvedCpuVa = 0ull;
    const std::byte* cpuPtr = nullptr;
};

// Direct row-by-row linear UMA texture staging without intermediate umaScratch copy.
template <
    typename IsUploadableFn,
    typename AcquireStagingFn,
    typename RecordFailFn,
    typename RecordUnreadFn,
    typename RecordZeroFn>
inline HRESULT PrepareLinearTextureStagingDirect(
    ID3D12Device& device,
    ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const void* cpuSrc,
    UINT firstSubresource,
    UINT subresourceCount,
    bool skipIfAllZero,
    bool skipRangeValidation,
    const ScarlettTextureLayout& layout,
    IsUploadableFn&& isUploadableHeap,
    AcquireStagingFn&& acquireStaging,
    RecordFailFn&& recordFailure,
    RecordUnreadFn&& recordUnreadable,
    RecordZeroFn&& recordAllZero,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outStaging,
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT>& outFootprints,
    UINT& outFirstSubresource,
    UINT& outSubresourceCount,
    UINT& outTotalNativeSubresources,
    UINT64& outStagingBytes) noexcept
{
    outStaging.Reset();
    outFootprints.clear();
    outFirstSubresource = 0u;
    outSubresourceCount = 0u;
    outTotalNativeSubresources = 0u;
    outStagingBytes = 0ull;

    if (layout.pattern2d != nullptr || layout.pattern3d != nullptr) {
        recordFailure();
        return DXGI_ERROR_UNSUPPORTED;
    }

    const D3D12_RESOURCE_DESC nativeDesc = destTexture.GetDesc();
    if (nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
        nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        recordFailure();
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (nativeDesc.Dimension != scarlettDesc.Dimension ||
        nativeDesc.SampleDesc.Count > 1u ||
        scarlettDesc.SampleDesc.Count > 1u ||
        (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u ||
        (scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u ||
        IsDepthOrMultiPlaneFormat(nativeDesc.Format) ||
        IsDepthOrMultiPlaneFormat(scarlettDesc.Format) ||
        !isUploadableHeap(destTexture)) {
        recordFailure();
        return DXGI_ERROR_UNSUPPORTED;
    }

    if (nativeDesc.Width != scarlettDesc.Width ||
        nativeDesc.Height != scarlettDesc.Height ||
        nativeDesc.DepthOrArraySize != scarlettDesc.DepthOrArraySize) {
        recordFailure();
        return E_INVALIDARG;
    }

    const bool expandB4G4R4A4 = IsB4G4R4A4Expansion(scarlettDesc.Format, nativeDesc.Format);
    const rdna2::Format srcFmt = rdna2::describe(scarlettDesc.Format);
    const rdna2::Format dstFmt = rdna2::describe(nativeDesc.Format);
    if (srcFmt.bytes == 0u || dstFmt.bytes == 0u) {
        recordFailure();
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (!expandB4G4R4A4 && (srcFmt.bytes != dstFmt.bytes || srcFmt.texels != dstFmt.texels)) {
        recordFailure();
        return DXGI_ERROR_UNSUPPORTED;
    }

    const UINT nativeMips = nativeDesc.MipLevels;
    const UINT nativeSlices = layout.volume ? 1u : static_cast<UINT>(nativeDesc.DepthOrArraySize);
    if (nativeMips == 0u || nativeSlices == 0u) {
        recordFailure();
        return E_INVALIDARG;
    }
    const UINT totalNativeSubresources = nativeMips * nativeSlices;
    if (firstSubresource >= totalNativeSubresources) {
        recordFailure();
        return E_INVALIDARG;
    }
    const UINT count = (subresourceCount == UINT_MAX)
        ? (totalNativeSubresources - firstSubresource)
        : subresourceCount;
    if (count == 0u || count > totalNativeSubresources - firstSubresource) {
        recordFailure();
        return E_INVALIDARG;
    }

    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
    std::vector<UINT> numRows;
    std::vector<UINT64> rowSizesInBytes;
    std::vector<LinearSpanInfo> spans;
    try {
        footprints.resize(count);
        numRows.resize(count);
        rowSizesInBytes.resize(count);
        spans.resize(count);
    } catch (...) {
        recordFailure();
        return E_OUTOFMEMORY;
    }

    UINT64 totalStagingBytes = 0ull;
    device.GetCopyableFootprints(&nativeDesc, firstSubresource, count, 0ull,
                                 footprints.data(), numRows.data(), rowSizesInBytes.data(),
                                 &totalStagingBytes);
    if (totalStagingBytes == 0ull || totalStagingBytes == UINT64_MAX ||
        totalStagingBytes > kMaxSingleUploadBytes || totalStagingBytes > SIZE_MAX) {
        recordFailure();
        return DXGI_ERROR_UNSUPPORTED;
    }

    UINT64 totalUmaReadBytes = 0ull;
    for (UINT i = 0u; i < count; ++i) {
        const UINT sub = firstSubresource + i;
        const UINT level = sub % nativeMips;
        const UINT slice = layout.volume ? 0u : (sub / nativeMips);
        if (level >= layout.mipLevels || slice >= layout.slices) {
            recordFailure();
            return E_INVALIDARG;
        }
        const auto& mip = layout.mips[level];
        const UINT expectedDepth = layout.volume ? mip.realDepth : 1u;
        if (mip.widthElements == 0u || mip.heightElements == 0u || expectedDepth == 0u) {
            recordFailure();
            return E_INVALIDARG;
        }
        const UINT64 expectedRowBytes = static_cast<UINT64>(mip.widthElements) * static_cast<UINT64>(dstFmt.bytes);
        if (numRows[i] != mip.heightElements ||
            rowSizesInBytes[i] != expectedRowBytes ||
            footprints[i].Footprint.Depth != expectedDepth ||
            footprints[i].Footprint.RowPitch < expectedRowBytes) {
            recordFailure();
            return DXGI_ERROR_UNSUPPORTED;
        }

        if (slice > 0u && layout.arrayStrideBytes > SIZE_MAX / static_cast<size_t>(slice)) {
            recordFailure();
            return DXGI_ERROR_UNSUPPORTED;
        }
        const size_t sliceOffset = static_cast<size_t>(slice) * layout.arrayStrideBytes;
        if (mip.offsetBytes > SIZE_MAX - sliceOffset) {
            recordFailure();
            return DXGI_ERROR_UNSUPPORTED;
        }
        const size_t umaOffset = mip.offsetBytes + sliceOffset;

        const size_t srcRowBytes = static_cast<size_t>(mip.widthElements) * static_cast<size_t>(srcFmt.bytes);
        if (expectedDepth > 1u &&
            mip.slice2DSizeBytes > (std::numeric_limits<UINT64>::max)() / static_cast<UINT64>(expectedDepth - 1u)) {
            recordFailure();
            return DXGI_ERROR_UNSUPPORTED;
        }
        const UINT64 depthSpan = static_cast<UINT64>(expectedDepth - 1u) * static_cast<UINT64>(mip.slice2DSizeBytes);
        const UINT64 rowSpan = static_cast<UINT64>(mip.heightElements - 1u) * static_cast<UINT64>(mip.rowPitchBytes);
        if (depthSpan > SIZE_MAX || rowSpan > SIZE_MAX - depthSpan ||
            srcRowBytes > SIZE_MAX - static_cast<size_t>(depthSpan + rowSpan)) {
            recordFailure();
            return DXGI_ERROR_UNSUPPORTED;
        }
        const size_t umaBytes = static_cast<size_t>(depthSpan + rowSpan) + srcRowBytes;
        if (umaBytes == 0u || umaBytes > kMaxSingleUploadBytes ||
            totalUmaReadBytes > kMaxSingleUploadBytes - umaBytes) {
            recordFailure();
            return DXGI_ERROR_UNSUPPORTED;
        }
        totalUmaReadBytes += umaBytes;
        spans[i] = LinearSpanInfo{sub, level, slice, umaOffset, umaBytes, 0ull, 0ull, nullptr};
    }

    if (!cpuSrc) {
        recordUnreadable();
        return E_POINTER;
    }
    const UINT_PTR srcBaseAddr = reinterpret_cast<UINT_PTR>(cpuSrc);
    for (auto& span : spans) {
        if (span.umaOffsetBytes > UINTPTR_MAX - srcBaseAddr ||
            span.umaReadBytes > UINTPTR_MAX - (srcBaseAddr + span.umaOffsetBytes)) {
            recordUnreadable();
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }
        const uint64_t spanVa = static_cast<uint64_t>(srcBaseAddr + span.umaOffsetBytes);
        span.origVa = spanVa;
        if (!skipRangeValidation) {
            const uma_upload::UmaRangeProbeResult probe =
                uma_upload::QueryUmaRangeStateZeroExcept(spanVa, span.umaReadBytes);
            if (!probe.readable || probe.cpuVa == 0ull) {
                recordUnreadable();
                return HRESULT_FROM_WIN32(ERROR_NOACCESS);
            }
            span.resolvedCpuVa = probe.cpuVa;
            span.cpuPtr = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(probe.cpuVa));
        } else {
            span.resolvedCpuVa = spanVa;
            span.cpuPtr = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(spanVa));
        }
    }

    if (skipIfAllZero) {
        bool anyNonZero = false;
        for (const auto& span : spans) {
            bool spanNonZero = false;
            if (!ScanUmaBytesGuarded(span.cpuPtr, span.umaReadBytes, spanNonZero)) {
                InvalidateUmaIntervalCacheSlot(span.origVa);
                if (span.resolvedCpuVa != span.origVa) {
                    InvalidateUmaIntervalCacheSlot(span.resolvedCpuVa);
                }
                recordUnreadable();
                return HRESULT_FROM_WIN32(ERROR_NOACCESS);
            }
            if (spanNonZero) {
                anyNonZero = true;
                break;
            }
        }
        if (!anyNonZero) {
            recordAllZero();
            return S_FALSE;
        }
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> stagingRes;
    std::byte* stagingData = nullptr;
    UINT64 stagingOffset = 0ull;
    bool stagingDedicated = false;
    const HRESULT stagingHr = acquireStaging(
        totalStagingBytes, stagingRes, stagingData, stagingOffset, stagingDedicated);
    if (FAILED(stagingHr) || !stagingRes || !stagingData) {
        recordFailure();
        return FAILED(stagingHr) ? stagingHr : E_OUTOFMEMORY;
    }

    bool ok = true;
    bool unreadable = false;
    for (UINT i = 0u; i < count; ++i) {
        const auto& span = spans[i];
        const UINT64 subDstOff = footprints[i].Offset;
        if (subDstOff > totalStagingBytes) {
            ok = false;
            break;
        }
        const size_t subDstCap = static_cast<size_t>(totalStagingBytes - subDstOff);
        if (!CopyLinearSubresourceFromUmaGuarded(
                layout,
                span.level,
                span.cpuPtr,
                span.umaReadBytes,
                stagingData + subDstOff,
                subDstCap,
                footprints[i].Footprint.RowPitch,
                numRows[i],
                footprints[i].Footprint.Depth,
                dstFmt.bytes,
                expandB4G4R4A4,
                unreadable)) {
            if (unreadable) {
                InvalidateUmaIntervalCacheSlot(span.origVa);
                if (span.resolvedCpuVa != span.origVa) {
                    InvalidateUmaIntervalCacheSlot(span.resolvedCpuVa);
                }
            }
            ok = false;
            break;
        }
    }

    if (stagingDedicated) {
        const D3D12_RANGE written{0u, ok ? static_cast<SIZE_T>(totalStagingBytes) : 0u};
        stagingRes->Unmap(0u, &written);
    }
    if (!ok) {
        if (unreadable) {
            recordUnreadable();
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }
        recordFailure();
        return E_FAIL;
    }

    for (auto& footprint : footprints) {
        footprint.Offset += stagingOffset;
    }
    outStaging = std::move(stagingRes);
    outFootprints = std::move(footprints);
    outFirstSubresource = firstSubresource;
    outSubresourceCount = count;
    outTotalNativeSubresources = totalNativeSubresources;
    outStagingBytes = totalStagingBytes;
    return S_OK;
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
};

} // namespace uma_upload_detail

namespace uma_upload {

inline void RegisterAsyncImmediateUploader(
    const std::shared_ptr<ScarlettUmaUploader>& uploader) noexcept
{
    if (!uploader) {
        return;
    }
    auto& reg = uma_upload_detail::AsyncImmediateUploaderRegistry::Instance();
    std::lock_guard<std::mutex> lock(reg.mutex);
    bool found = false;
    size_t writeIdx = 0u;
    for (size_t i = 0u; i < reg.uploaders.size(); ++i) {
        if (auto locked = reg.uploaders[i].lock()) {
            if (locked.get() == uploader.get()) {
                found = true;
            }
            if (writeIdx != i) {
                reg.uploaders[writeIdx] = std::move(reg.uploaders[i]);
            }
            ++writeIdx;
        }
    }
    reg.uploaders.resize(writeIdx);
    if (!found) {
        try {
            reg.uploaders.push_back(uploader);
        } catch (...) {
        }
    }
    const uint32_t count = static_cast<uint32_t>(reg.uploaders.size());
    const ScarlettUmaUploader* singlePtr = nullptr;
    if (count == 1u) {
        if (auto locked = reg.uploaders[0].lock()) {
            singlePtr = locked.get();
        }
    }
    reg.fastSingleUploader.store(singlePtr, std::memory_order_release);
    reg.activeCount.store(count, std::memory_order_release);
}

inline bool IsAsyncImmediateUploader(const ScarlettUmaUploader* uploader) noexcept
{
    if (!uploader) {
        return false;
    }
    auto& reg = uma_upload_detail::AsyncImmediateUploaderRegistry::Instance();
    const uint32_t count = reg.activeCount.load(std::memory_order_acquire);
    if (count == 0u) {
        return false;
    }
    if (count == 1u) {
        return reg.fastSingleUploader.load(std::memory_order_acquire) == uploader;
    }
    std::lock_guard<std::mutex> lock(reg.mutex);
    bool matched = false;
    size_t writeIdx = 0u;
    for (size_t i = 0u; i < reg.uploaders.size(); ++i) {
        if (auto locked = reg.uploaders[i].lock()) {
            if (locked.get() == uploader) {
                matched = true;
            }
            if (writeIdx != i) {
                reg.uploaders[writeIdx] = std::move(reg.uploaders[i]);
            }
            ++writeIdx;
        }
    }
    reg.uploaders.resize(writeIdx);
    const uint32_t nextCount = static_cast<uint32_t>(reg.uploaders.size());
    const ScarlettUmaUploader* singlePtr = nullptr;
    if (nextCount == 1u) {
        if (auto locked = reg.uploaders[0].lock()) {
            singlePtr = locked.get();
        }
    }
    reg.fastSingleUploader.store(singlePtr, std::memory_order_release);
    reg.activeCount.store(nextCount, std::memory_order_release);
    return matched;
}

inline UINT64 GetGlobalAsyncCopyQueueSubmittedCount() noexcept
{
    return uma_upload_detail::GlobalAsyncCopyQueueSubmittedCount().load(std::memory_order_relaxed);
}

inline void WaitPendingAsyncUploadsOnQueue(ID3D12CommandQueue* consumerQueue) noexcept
{
    if (!consumerQueue) {
        return;
    }
    auto& reg = uma_upload_detail::AsyncImmediateUploaderRegistry::Instance();
    if (reg.activeCount.load(std::memory_order_acquire) == 0u) {
        return;
    }
    constexpr size_t kInlineCapacity = 4u;
    std::array<std::shared_ptr<ScarlettUmaUploader>, kInlineCapacity> inlineUploaders{};
    size_t inlineCount = 0u;
    std::vector<std::shared_ptr<ScarlettUmaUploader>> extraUploaders;
    {
        std::lock_guard<std::mutex> lock(reg.mutex);
        size_t writeIdx = 0u;
        for (size_t i = 0u; i < reg.uploaders.size(); ++i) {
            if (auto locked = reg.uploaders[i].lock()) {
                if (inlineCount < kInlineCapacity) {
                    inlineUploaders[inlineCount++] = std::move(locked);
                } else {
                    try {
                        extraUploaders.push_back(std::move(locked));
                    } catch (...) {
                    }
                }
                if (writeIdx != i) {
                    reg.uploaders[writeIdx] = std::move(reg.uploaders[i]);
                }
                ++writeIdx;
            }
        }
        reg.uploaders.resize(writeIdx);
        const uint32_t nextCount = static_cast<uint32_t>(reg.uploaders.size());
        const ScarlettUmaUploader* singlePtr = nullptr;
        if (nextCount == 1u) {
            if (auto locked = reg.uploaders[0].lock()) {
                singlePtr = locked.get();
            }
        }
        reg.fastSingleUploader.store(singlePtr, std::memory_order_release);
        reg.activeCount.store(nextCount, std::memory_order_release);
    }
    for (size_t i = 0u; i < inlineCount; ++i) {
        inlineUploaders[i]->SyncPendingImmediateUploadsOnQueue(consumerQueue);
    }
    for (const auto& uploader : extraUploaders) {
        if (uploader) {
            uploader->SyncPendingImmediateUploadsOnQueue(consumerQueue);
        }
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

inline HRESULT ScarlettUmaUploader::RecordBufferUpload(
    ID3D12GraphicsCommandList& list,
    ID3D12Resource& destBuffer,
    const void* cpuSrc,
    UINT64 byteCount,
    UINT64 destOffset,
    D3D12_RESOURCE_STATES currentState,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& retainedStaging,
    bool skipIfAllZero) noexcept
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

    Microsoft::WRL::ComPtr<ID3D12Resource> staging;
    const HRESULT hr = PrepareBufferStaging(destBuffer, cpuSrc, byteCount, destOffset,
                                            skipIfAllZero, StagingUsage::Dedicated, staging);
    if (hr != S_OK) {
        return hr;
    }

    try {
        retainedStaging.reserve(retainedStaging.size() + 1u);
    } catch (...) {
        RecordFailure();
        return E_OUTOFMEMORY;
    }

    EmitBufferCopyCommands(list, destBuffer, *staging.Get(), byteCount, destOffset, currentState);
    retainedStaging.push_back(std::move(staging));
    buffersUploaded_.fetch_add(1u, std::memory_order_relaxed);
    bytesUploaded_.fetch_add(byteCount, std::memory_order_relaxed);
    return S_OK;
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

    ScarlettTextureLayout computedLayout{};
    const ScarlettTextureLayout* layoutPtr = precomputedLayout;
    if (!layoutPtr && ComputeScarlettTextureLayout(scarlettDesc, computedLayout) == S_OK) {
        layoutPtr = &computedLayout;
    }

    PreparedTextureUpload prepared;
    HRESULT hr = E_FAIL;
    if (layoutPtr && !layoutPtr->pattern2d && !layoutPtr->pattern3d) {
        hr = uma_upload_detail::PrepareLinearTextureStagingDirect(
            *device_.Get(),
            destTexture,
            scarlettDesc,
            cpuSrc,
            firstSubresource,
            subresourceCount,
            skipIfAllZero,
            skipRangeValidation,
            *layoutPtr,
            [](ID3D12Resource& res) noexcept { return IsUploadableDestinationHeap(res); },
            [this](UINT64 bytes, Microsoft::WRL::ComPtr<ID3D12Resource>& outRes,
                   std::byte*& outData, UINT64& outOff, bool& outDedicated) noexcept -> HRESULT {
                StagingAllocation alloc;
                const HRESULT stHr = AcquireStaging(bytes, StagingUsage::RecordedTexture, alloc);
                if (SUCCEEDED(stHr)) {
                    outRes = std::move(alloc.resource);
                    outData = alloc.data;
                    outOff = alloc.offset;
                    outDedicated = alloc.dedicated;
                }
                return stHr;
            },
            [this]() noexcept { RecordFailure(); },
            [this]() noexcept { RecordUnreadable(); },
            [this]() noexcept { RecordAllZero(); },
            prepared.staging,
            prepared.footprints,
            prepared.firstSubresource,
            prepared.subresourceCount,
            prepared.totalNativeSubresources,
            prepared.stagingBytes);
    } else {
        hr = PrepareTextureStaging(destTexture, scarlettDesc, cpuSrc,
                                   firstSubresource, subresourceCount,
                                   skipIfAllZero, StagingUsage::RecordedTexture, prepared,
                                   skipRangeValidation, layoutPtr);
    }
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
        if (uma_upload::SnapshotTranslatedAsyncUploadHooks(asyncHooks)) {
            const bool isSwizzled = (layoutPtr->pattern2d != nullptr || layoutPtr->pattern3d != nullptr);
            if (isSwizzled && asyncHooks.trySubmitAsyncGpuDetile != nullptr) {
                UINT64 gpuUploadedBytes = 0ull;
                const HRESULT gpuHr = asyncHooks.trySubmitAsyncGpuDetile(
                    this, device_.Get(), destTexture, scarlettDesc, *layoutPtr,
                    cpuSrc, skipIfAllZero, &gpuUploadedBytes);
                if (gpuHr == S_OK) {
                    texturesUploaded_.fetch_add(1u, std::memory_order_relaxed);
                    bytesUploaded_.fetch_add(gpuUploadedBytes, std::memory_order_relaxed);
                    uma_upload_detail::GlobalAsyncCopyQueueSubmittedCount().fetch_add(
                        1ull, std::memory_order_relaxed);
                    return S_OK;
                }
                if (gpuHr == S_FALSE) {
                    RecordAllZero();
                    return S_FALSE;
                }
                if (gpuHr == HRESULT_FROM_WIN32(ERROR_NOACCESS) || gpuHr == E_POINTER) {
                    RecordUnreadable();
                    return gpuHr;
                }
            }
            if (asyncHooks.trySubmitAsyncCopy != nullptr) {
                UINT64 copyUploadedBytes = 0ull;
                const HRESULT copyHr = asyncHooks.trySubmitAsyncCopy(
                    this, device_.Get(), destTexture, scarlettDesc, *layoutPtr,
                    cpuSrc, skipIfAllZero, &copyUploadedBytes);
                if (copyHr == S_OK) {
                    texturesUploaded_.fetch_add(1u, std::memory_order_relaxed);
                    bytesUploaded_.fetch_add(copyUploadedBytes, std::memory_order_relaxed);
                    uma_upload_detail::GlobalAsyncCopyQueueSubmittedCount().fetch_add(
                        1ull, std::memory_order_relaxed);
                    return S_OK;
                }
                if (copyHr == S_FALSE) {
                    RecordAllZero();
                    return S_FALSE;
                }
                if (copyHr == HRESULT_FROM_WIN32(ERROR_NOACCESS) || copyHr == E_POINTER) {
                    RecordUnreadable();
                    return copyHr;
                }
            }
        }
    }

    const bool isLinearDirect = (layoutPtr && !layoutPtr->pattern2d && !layoutPtr->pattern3d);
    const auto prepareTexture = [&](StagingUsage usage, PreparedTextureUpload& outPrepared) noexcept -> HRESULT {
        if (isLinearDirect) {
            return uma_upload_detail::PrepareLinearTextureStagingDirect(
                *device_.Get(),
                destTexture,
                scarlettDesc,
                cpuSrc,
                0u,
                UINT_MAX,
                skipIfAllZero,
                /*skipRangeValidation=*/false,
                *layoutPtr,
                [](ID3D12Resource& res) noexcept { return IsUploadableDestinationHeap(res); },
                [this, usage](UINT64 bytes, Microsoft::WRL::ComPtr<ID3D12Resource>& outRes,
                              std::byte*& outData, UINT64& outOff, bool& outDedicated) noexcept -> HRESULT {
                    StagingAllocation alloc;
                    const HRESULT stHr = AcquireStaging(bytes, usage, alloc);
                    if (SUCCEEDED(stHr)) {
                        outRes = std::move(alloc.resource);
                        outData = alloc.data;
                        outOff = alloc.offset;
                        outDedicated = alloc.dedicated;
                    }
                    return stHr;
                },
                [this]() noexcept { RecordFailure(); },
                [this]() noexcept { RecordUnreadable(); },
                [this]() noexcept { RecordAllZero(); },
                outPrepared.staging,
                outPrepared.footprints,
                outPrepared.firstSubresource,
                outPrepared.subresourceCount,
                outPrepared.totalNativeSubresources,
                outPrepared.stagingBytes);
        }
        return PrepareTextureStaging(destTexture, scarlettDesc, cpuSrc,
                                     0u, UINT_MAX, skipIfAllZero, usage, outPrepared,
                                     /*skipRangeValidation=*/false, layoutPtr);
    };

    PreparedTextureUpload prepared;
    if (asyncMode) {
        // Detile & copy texture into recorded staging chunk OUTSIDE immediateMutex_ so
        // multi-threaded uploads run CPU detiling in parallel without blocking queue submission.
        const HRESULT prepHr = prepareTexture(stagingUsage, prepared);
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
        const HRESULT prepHr = prepareTexture(stagingUsage, prepared);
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
        D3D12_RESOURCE_BARRIER toCopy{};
        toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy.Transition.pResource = &destBuffer;
        toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toCopy.Transition.StateBefore = currentState;
        toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        list.ResourceBarrier(1u, &toCopy);
    }

    list.CopyBufferRegion(&destBuffer, destOffset, &stagingBuffer, 0ull, byteCount);

    if (currentState != D3D12_RESOURCE_STATE_COPY_DEST && !copyQueueImplicitCommon) {
        D3D12_RESOURCE_BARRIER restore{};
        restore.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        restore.Transition.pResource = &destBuffer;
        restore.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        restore.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        restore.Transition.StateAfter = currentState;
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
    if (currentState != D3D12_RESOURCE_STATE_COPY_DEST && !copyQueueImplicitCommon) {
        if (allSubresources) {
            D3D12_RESOURCE_BARRIER toCopy{};
            toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toCopy.Transition.pResource = &destTexture;
            toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            toCopy.Transition.StateBefore = currentState;
            toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            list.ResourceBarrier(1u, &toCopy);
        } else {
            try {
                barriers.resize(prepared.subresourceCount);
            } catch (...) {
                return E_OUTOFMEMORY;
            }
            for (UINT i = 0u; i < prepared.subresourceCount; ++i) {
                auto& b = barriers[i];
                b = {};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = &destTexture;
                b.Transition.Subresource = prepared.firstSubresource + i;
                b.Transition.StateBefore = currentState;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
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

    if (currentState != D3D12_RESOURCE_STATE_COPY_DEST && !copyQueueImplicitCommon) {
        if (allSubresources) {
            D3D12_RESOURCE_BARRIER restore{};
            restore.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            restore.Transition.pResource = &destTexture;
            restore.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            restore.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            restore.Transition.StateAfter = currentState;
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
            bool directRemoved = false;
            bool copyRemoved = false;
            if (!uma_upload_detail::SweepCompletedRingSlots(*ring.Get(), &directRemoved, &copyRemoved)) {
                immediateSubmissionError_ = DXGI_ERROR_DEVICE_REMOVED;
                if (directRemoved) {
                    latestAsyncSubmittedFenceValue_.store(0ull, std::memory_order_release);
                }
                if (copyRemoved) {
                    ring->latestCopyFenceValue.store(0ull, std::memory_order_release);
                }
                return immediateSubmissionError_;
            }

            // Bound total retained staging memory across async ring slots so large bursts
            // cannot grow stagingMB unboundedly while still avoiding stalls on normal textures.
            while (uma_upload_detail::ComputeUniqueRetainedStagingBytes(*ring.Get()) + newStagingBytes >
                   uma_upload_detail::ImmediateAsyncRingObject::kMaxInFlightStagingBytes) {
                const UINT64 copyBytes = uma_upload_detail::ComputeUniqueRetainedStagingBytesForArray(ring->copySlots);
                const UINT64 directBytes = uma_upload_detail::ComputeUniqueRetainedStagingBytesForArray(ring->slots);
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
                if (!uma_upload_detail::SweepCompletedRingSlots(*ring.Get(), &directRemoved, &copyRemoved)) {
                    immediateSubmissionError_ = DXGI_ERROR_DEVICE_REMOVED;
                    if (directRemoved) {
                        latestAsyncSubmittedFenceValue_.store(0ull, std::memory_order_release);
                    }
                    if (copyRemoved) {
                        ring->latestCopyFenceValue.store(0ull, std::memory_order_release);
                    }
                    return immediateSubmissionError_;
                }
            }

            // Fast path: route Copy-queue-compatible async immediate uploads (COMMON)
            // onto the dedicated hardware D3D12_COMMAND_LIST_TYPE_COPY engine off the 3D queue.
            if (uma_upload_detail::ThreadPreferImmediateCopyQueue() &&
                uma_upload_detail::EnsureCopyQueueLocked(*ring.Get(), device_.Get())) {
                size_t chosenCopyIdx = uma_upload_detail::ImmediateAsyncRingObject::kSlotCount;
                for (size_t probe = 0u; probe < uma_upload_detail::ImmediateAsyncRingObject::kSlotCount; ++probe) {
                    const size_t idx = (ring->nextCopySlot + probe) %
                        uma_upload_detail::ImmediateAsyncRingObject::kSlotCount;
                    if (ring->copySlots[idx].fenceValue == 0ull) {
                        chosenCopyIdx = idx;
                        break;
                    }
                }
                if (chosenCopyIdx == uma_upload_detail::ImmediateAsyncRingObject::kSlotCount) {
                    chosenCopyIdx = uma_upload_detail::FindOldestBusyRingSlot(ring->copySlots);
                    if (chosenCopyIdx == uma_upload_detail::ImmediateAsyncRingObject::kSlotCount) {
                        chosenCopyIdx = ring->nextCopySlot %
                            uma_upload_detail::ImmediateAsyncRingObject::kSlotCount;
                    }
                    auto& oldestSlot = ring->copySlots[chosenCopyIdx];
                    if (oldestSlot.fenceValue != 0ull) {
                        hr = uma_upload_detail::WaitForFenceCompletion(
                            *ring->copyFence.Get(), oldestSlot.fenceValue, immediateEvent_);
                        if (FAILED(hr)) {
                            immediateSubmissionError_ = hr;
                            ring->latestCopyFenceValue.store(0ull, std::memory_order_release);
                            return hr;
                        }
                        static_cast<void>(uma_upload_detail::SweepCompletedRingSlots(*ring.Get()));
                    }
                }
                auto& cslot = ring->copySlots[chosenCopyIdx];

                bool copySlotReady = (cslot.allocator != nullptr && cslot.list != nullptr);
                if (!copySlotReady) {
                    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
                    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
                    if (SUCCEEDED(device_->CreateCommandAllocator(
                            D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(alloc.GetAddressOf()))) &&
                        alloc &&
                        SUCCEEDED(device_->CreateCommandList(
                            0u, D3D12_COMMAND_LIST_TYPE_COPY, alloc.Get(), nullptr,
                            IID_PPV_ARGS(list.GetAddressOf()))) &&
                        list &&
                        SUCCEEDED(list->Close())) {
                        cslot.allocator = std::move(alloc);
                        cslot.list = std::move(list);
                        copySlotReady = true;
                    }
                }

                if (copySlotReady) {
                    hr = cslot.allocator->Reset();
                    if (FAILED(hr)) {
                        return hr;
                    }
                    hr = cslot.list->Reset(cslot.allocator.Get(), nullptr);
                    if (FAILED(hr)) {
                        return hr;
                    }
                    hr = recordFn(*cslot.list.Get());
                    if (FAILED(hr)) {
                        static_cast<void>(cslot.list->Close());
                        return hr;
                    }
                    hr = cslot.list->Close();
                    if (FAILED(hr)) {
                        return hr;
                    }
                    ID3D12CommandList* copyLists[] = {cslot.list.Get()};
                    ring->copyQueue->ExecuteCommandLists(1u, copyLists);

                    const UINT64 targetCopyValue = ++ring->copyFenceValue;
                    hr = ring->copyQueue->Signal(ring->copyFence.Get(), targetCopyValue);
                    if (FAILED(hr)) {
                        cslot.staging = staging;
                        cslot.destination = &destination;
                        cslot.stagingWidthBytes = newStagingBytes;
                        immediatePendingStaging_ = staging;
                        immediatePendingDestination_ = &destination;
                        immediateSubmissionError_ = hr;
                        ring->latestCopyFenceValue.store(0ull, std::memory_order_release);
                        return hr;
                    }
                    ring->latestCopyFenceValue.store(targetCopyValue, std::memory_order_release);
                    ring->copySubmittedCount.fetch_add(1ull, std::memory_order_relaxed);
                    uma_upload_detail::GlobalAsyncCopyQueueSubmittedCount().fetch_add(1ull, std::memory_order_relaxed);
                    uma_upload_detail::GlobalAnyAsyncCopySubmittedFlag().store(true, std::memory_order_release);
                    cslot.fenceValue = targetCopyValue;
                    cslot.staging = staging;
                    cslot.destination = &destination;
                    cslot.stagingWidthBytes = newStagingBytes;
                    ring->maxSubmittedCopyFenceValue = targetCopyValue;
                    ring->nextCopySlot =
                        (chosenCopyIdx + 1u) % uma_upload_detail::ImmediateAsyncRingObject::kSlotCount;
                    return S_OK;
                }
            }

            size_t chosenSlotIdx = uma_upload_detail::ImmediateAsyncRingObject::kSlotCount;
            for (size_t probe = 0u; probe < uma_upload_detail::ImmediateAsyncRingObject::kSlotCount; ++probe) {
                const size_t idx = (ring->nextSlot + probe) %
                    uma_upload_detail::ImmediateAsyncRingObject::kSlotCount;
                if (ring->slots[idx].fenceValue == 0ull) {
                    chosenSlotIdx = idx;
                    break;
                }
            }
            if (chosenSlotIdx == uma_upload_detail::ImmediateAsyncRingObject::kSlotCount) {
                chosenSlotIdx = uma_upload_detail::FindOldestBusyRingSlot(ring->slots);
                if (chosenSlotIdx == uma_upload_detail::ImmediateAsyncRingObject::kSlotCount) {
                    chosenSlotIdx = ring->nextSlot %
                        uma_upload_detail::ImmediateAsyncRingObject::kSlotCount;
                }
                auto& oldestSlot = ring->slots[chosenSlotIdx];
                if (oldestSlot.fenceValue != 0ull) {
                    hr = uma_upload_detail::WaitForFenceCompletion(
                        *immediateFence_.Get(), oldestSlot.fenceValue, immediateEvent_);
                    if (FAILED(hr)) {
                        immediateSubmissionError_ = hr;
                        latestAsyncSubmittedFenceValue_.store(0ull, std::memory_order_release);
                        return hr;
                    }
                    static_cast<void>(uma_upload_detail::SweepCompletedRingSlots(*ring.Get()));
                }
            }
            auto& slot = ring->slots[chosenSlotIdx];

            bool slotReady = (slot.allocator != nullptr && slot.list != nullptr);
            if (!slotReady) {
                Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
                Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
                if (SUCCEEDED(device_->CreateCommandAllocator(
                        D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) &&
                    alloc &&
                    SUCCEEDED(device_->CreateCommandList(
                        0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                        IID_PPV_ARGS(list.GetAddressOf()))) &&
                    list &&
                    SUCCEEDED(list->Close())) {
                    slot.allocator = std::move(alloc);
                    slot.list = std::move(list);
                    slotReady = true;
                }
            }

            if (slotReady) {
                hr = slot.allocator->Reset();
                if (FAILED(hr)) {
                    return hr;
                }
                hr = slot.list->Reset(slot.allocator.Get(), nullptr);
                if (FAILED(hr)) {
                    return hr;
                }
                hr = recordFn(*slot.list.Get());
                if (FAILED(hr)) {
                    static_cast<void>(slot.list->Close());
                    return hr;
                }
                hr = slot.list->Close();
                if (FAILED(hr)) {
                    return hr;
                }
                ID3D12CommandList* lists[] = {slot.list.Get()};
                immediateQueue_->ExecuteCommandLists(1u, lists);

                const UINT64 targetValue = ++immediateFenceValue_;
                hr = immediateQueue_->Signal(immediateFence_.Get(), targetValue);
                if (FAILED(hr)) {
                    slot.staging = staging;
                    slot.destination = &destination;
                    slot.stagingWidthBytes = newStagingBytes;
                    immediatePendingStaging_ = staging;
                    immediatePendingDestination_ = &destination;
                    immediateSubmissionError_ = hr;
                    latestAsyncSubmittedFenceValue_.store(0ull, std::memory_order_release);
                    return hr;
                }
                latestAsyncSubmittedFenceValue_.store(targetValue, std::memory_order_release);
                slot.fenceValue = targetValue;
                slot.staging = staging;
                slot.destination = &destination;
                slot.stagingWidthBytes = newStagingBytes;
                ring->maxSubmittedFenceValue = targetValue;
                ring->nextSlot = (chosenSlotIdx + 1u) % uma_upload_detail::ImmediateAsyncRingObject::kSlotCount;
                return S_OK;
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
    if (SUCCEEDED(hr) && immediateFence_->GetCompletedValue() < targetValue) {
        hr = immediateFence_->SetEventOnCompletion(targetValue, immediateEvent_);
        if (SUCCEEDED(hr) && WaitForSingleObject(immediateEvent_, INFINITE) != WAIT_OBJECT_0) {
            hr = HRESULT_FROM_WIN32(GetLastError());
        }
        if (FAILED(hr) || immediateFence_->GetCompletedValue() < targetValue) {
            hr = immediateFence_->SetEventOnCompletion(targetValue, nullptr);
        }
    }
    if (SUCCEEDED(hr) && immediateFence_->GetCompletedValue() == UINT64_MAX) {
        hr = DXGI_ERROR_DEVICE_REMOVED;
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
