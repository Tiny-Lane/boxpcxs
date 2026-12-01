#include "../scarlett_descriptor_bridge.h"

namespace pc_compat {

HRESULT ScarlettDescriptorBridge::CreateTranslatedRawRootView(ID3D12DescriptorHeap* visibleHeap,
    ID3D12Resource* resource, UINT64 offset, UINT64 bytes, bool unordered,
    D3D12_GPU_DESCRIPTOR_HANDLE& outGpu, ComPtr<DynamicTableLease>& outLease,
    UINT* outByteBias, bool allowUnalignedBias) const noexcept
{
    static_assert(D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT == 16u);
    outGpu = {};
    outLease.Reset();
    if (outByteBias) {
        *outByteBias = 0u;
    }
    if (!visibleHeap || !resource || bytes == 0u) {
        return E_INVALIDARG;
    }
    const UINT64 alignBias = offset & 15ull;
    const bool bindNullUnaligned = (alignBias != 0ull && !allowUnalignedBias);
    const UINT64 alignedOffset = offset & ~15ull;
    if (bytes > (std::numeric_limits<UINT64>::max)() - alignBias - 3ull) {
        return E_INVALIDARG;
    }
    UINT64 alignedBytes = (bytes + alignBias + 3ull) & ~3ull;
    const auto resourceDesc = resource->GetDesc();
    if (resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        offset > resourceDesc.Width || bytes > resourceDesc.Width - offset ||
        (unordered ? !(resourceDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
                   : (resourceDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0)) {
        return E_INVALIDARG;
    }
    const UINT64 maxAvail = resourceDesc.Width - alignedOffset;
    if (alignedBytes > maxAvail) {
        alignedBytes = maxAvail & ~3ull;
    }
    const UINT64 dwordCount = alignedBytes / sizeof(UINT);
    if (!bindNullUnaligned && (dwordCount == 0u || dwordCount > UINT_MAX)) {
        return E_INVALIDARG;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        bool retryAfterDrain = false;
        {
            std::shared_lock lock(mutex_);
            for (const auto* heap : heapsByType_[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV]) {
                if (heap->visible_.Get() != visibleHeap) {
                    continue;
                }
                auto lease = LeaseDynamicViews(
                    *heap, 1u, /*allowPressureDrain=*/false, /*fromHighEnd=*/true);
                if (!lease) {
                    if (attempt == 0 && heap->dynamicPool_ && heap->dynamicPool_->capacity >= 1u) {
                        retryAfterDrain = true;
                        break;
                    }
                    return E_OUTOFMEMORY;
                }
        const UINT index = lease->BaseIndex();
        const D3D12_CPU_DESCRIPTOR_HANDLE dst{static_cast<SIZE_T>(heap->cpuRanges_[2].At(index))};
        const D3D12_CPU_DESCRIPTOR_HANDLE dstRaw = heap->RawTwinVisibleCpuAt(index);
        if (bindNullUnaligned) {
            if (unordered) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
                desc.Format = DXGI_FORMAT_R32_TYPELESS;
                desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                desc.Buffer.FirstElement = 0u;
                desc.Buffer.NumElements = 1u;
                desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                device_->CreateUnorderedAccessView(nullptr, nullptr, &desc, dst);
                if (dstRaw.ptr != 0u) {
                    device_->CreateUnorderedAccessView(nullptr, nullptr, &desc, dstRaw);
                }
            } else {
                D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
                desc.Format = DXGI_FORMAT_R32_TYPELESS;
                desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                desc.Buffer.FirstElement = 0u;
                desc.Buffer.NumElements = 1u;
                desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                device_->CreateShaderResourceView(nullptr, &desc, dst);
                if (dstRaw.ptr != 0u) {
                    device_->CreateShaderResourceView(nullptr, &desc, dstRaw);
                }
            }
        } else {
            const UINT count = static_cast<UINT>(dwordCount);
            if (unordered) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
                desc.Format = DXGI_FORMAT_R32_TYPELESS;
                desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                desc.Buffer.FirstElement = alignedOffset / sizeof(UINT);
                desc.Buffer.NumElements = count;
                desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                device_->CreateUnorderedAccessView(resource, nullptr, &desc, dst);
                if (dstRaw.ptr != 0u) {
                    device_->CreateUnorderedAccessView(resource, nullptr, &desc, dstRaw);
                }
            } else {
                D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
                desc.Format = DXGI_FORMAT_R32_TYPELESS;
                desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                desc.Buffer.FirstElement = alignedOffset / sizeof(UINT);
                desc.Buffer.NumElements = count;
                desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                device_->CreateShaderResourceView(resource, &desc, dst);
                if (dstRaw.ptr != 0u) {
                    device_->CreateShaderResourceView(resource, &desc, dstRaw);
                }
            }
        }
        const UINT rawStride = bindNullUnaligned
            ? 0u
            : EncodeBufferStride(DXGI_FORMAT_R32_TYPELESS, 0u, true);
        uint32_t* mapped = heap->liveStrideMapped_.load(std::memory_order_acquire);
        ID3D12Resource* strideRes = nullptr;
        if (!mapped && rawStride != 0u) {
            strideRes = heap->AcquireLiveStrideBuffer(device_.Get());
            mapped = heap->liveStrideMapped_.load(std::memory_order_acquire);
        }
        if (mapped && index < Heap::kLiveStrideTableDwords) {
            if (rawStride != 0u) {
                mapped[index] = rawStride;
                lease->hasNonZeroStride_ = true;
            }
            if (!strideRes) {
                strideRes = heap->liveStrideBuffer_.Get();
            }
            if (strideRes) {
                lease->strides_ = strideRes;
            }
        }
        if (!bindNullUnaligned) {
            try {
                lease->resources_.emplace_back(resource);
            } catch (const std::bad_alloc&) {
                return E_OUTOFMEMORY;
            }
        }
        outGpu.ptr = heap->gpuRanges_[1].At(index);
        outLease = std::move(lease);
        if (outByteBias) {
            *outByteBias = bindNullUnaligned ? 0u : static_cast<UINT>(alignBias);
        }
        return S_OK;
            }
        }
        if (!retryAfterDrain) {
            break;
        }
        // Never run queue pressure drains under Bridge::mutex_.
        DynamicTablePool::TriggerPressureDrain(1u);
    }
    return E_INVALIDARG;
}

void ScarlettDescriptorBridge::WriteRawTwinSrvToHandles(const Heap& heap,
    ID3D12Resource* resource,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dstRawStaging,
    D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis,
    ComPtr<ID3D12Resource>* outShadowRes,
    UavShadowEntry* outShadowEntry) const noexcept
{
    if (dstRawStaging.ptr == 0u && dstRawVis.ptr == 0u) {
        return;
    }
    if (!resource || !desc || desc->ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
        CopyNullRawTwinToHandle(heap, dstRawStaging);
        CopyNullRawTwinToHandle(heap, dstRawVis);
        return;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC rawDesc{};
    UINT64 startBytes = 0ull;
    UINT64 spanBytes = 0ull;
    bool needsShadow = false;
    if (!TryBuildRawTwinBufferSrvDesc(*desc, rawDesc, startBytes, spanBytes, needsShadow)) {
        CopyNullRawTwinToHandle(heap, dstRawStaging);
        CopyNullRawTwinToHandle(heap, dstRawVis);
        return;
    }
    ID3D12Resource* targetRes = resource;
    ComPtr<ID3D12Resource> shadowRes;
    if (needsShadow) {
        if (!GetOrCreateUnalignedRawBufferShadow(resource, startBytes, spanBytes, false, shadowRes) ||
            !shadowRes) {
            CopyNullRawTwinToHandle(heap, dstRawStaging);
            CopyNullRawTwinToHandle(heap, dstRawVis);
            return;
        }
        targetRes = shadowRes.Get();
        if (outShadowEntry && !outShadowEntry->shadowResource) {
            *outShadowEntry = BuildBufferRangeShadowEntry(shadowRes, resource, startBytes, spanBytes, true);
        }
        if (outShadowRes) {
            *outShadowRes = std::move(shadowRes);
        }
    }
    if (dstRawStaging.ptr != 0u) {
        device_->CreateShaderResourceView(targetRes, &rawDesc, dstRawStaging);
        if (dstRawVis.ptr != 0u) {
            device_->CopyDescriptorsSimple(
                1u, dstRawVis, dstRawStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
    } else {
        device_->CreateShaderResourceView(targetRes, &rawDesc, dstRawVis);
    }
}

void ScarlettDescriptorBridge::WriteRawTwinUavToHandles(const Heap& heap,
    ID3D12Resource* resource,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dstRawStaging,
    D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis,
    ComPtr<ID3D12Resource>* outShadowRes,
    UavShadowEntry* outShadowEntry) const noexcept
{
    if (dstRawStaging.ptr == 0u && dstRawVis.ptr == 0u) {
        return;
    }
    if (!resource || !desc || desc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER) {
        CopyNullRawTwinToHandle(heap, dstRawStaging);
        CopyNullRawTwinToHandle(heap, dstRawVis);
        return;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC rawDesc{};
    UINT64 startBytes = 0ull;
    UINT64 spanBytes = 0ull;
    bool needsShadow = false;
    if (!TryBuildRawTwinBufferUavDesc(*desc, rawDesc, startBytes, spanBytes, needsShadow)) {
        CopyNullRawTwinToHandle(heap, dstRawStaging);
        CopyNullRawTwinToHandle(heap, dstRawVis);
        return;
    }
    ID3D12Resource* targetRes = resource;
    ComPtr<ID3D12Resource> shadowRes;
    if (needsShadow) {
        if (!GetOrCreateUnalignedRawBufferShadow(resource, startBytes, spanBytes, true, shadowRes) ||
            !shadowRes) {
            CopyNullRawTwinToHandle(heap, dstRawStaging);
            CopyNullRawTwinToHandle(heap, dstRawVis);
            return;
        }
        targetRes = shadowRes.Get();
        if (outShadowEntry && !outShadowEntry->shadowResource) {
            *outShadowEntry = BuildBufferRangeShadowEntry(shadowRes, resource, startBytes, spanBytes, false);
        }
        if (outShadowRes) {
            *outShadowRes = std::move(shadowRes);
        }
    }
    if (dstRawStaging.ptr != 0u) {
        device_->CreateUnorderedAccessView(targetRes, nullptr, &rawDesc, dstRawStaging);
        if (dstRawVis.ptr != 0u) {
            device_->CopyDescriptorsSimple(
                1u, dstRawVis, dstRawStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
    } else {
        device_->CreateUnorderedAccessView(targetRes, nullptr, &rawDesc, dstRawVis);
    }
}

bool ScarlettDescriptorBridge::GetOrCreateUnalignedRawBufferShadow(ID3D12Resource* srcRes,
    UINT64 startBytes,
    UINT64 spanBytes,
    bool allowUav,
    ComPtr<ID3D12Resource>& outShadow) const noexcept
{
    return unalignedRawShadows_.GetOrCreate(device_.Get(), srcRes, startBytes, spanBytes, allowUav, outShadow);
}

} // namespace pc_compat
