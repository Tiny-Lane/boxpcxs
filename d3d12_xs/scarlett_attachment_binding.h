#pragma once

#include "scarlett_descriptor_bridge.h"
#include "../debug_trace.h"
#include "../common/reserve_for_append.h"

namespace pc_compat {

struct ScarlettBoundAttachments {
    std::array<ScarlettClearView, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> color;
    ScarlettClearView depth;
    UINT count = 0;
    // Only zero guest handles inside the successfully bound array qualify.
    // Failed resolution or absent RTV metadata alone does not prove a hole.
    UINT explicitNullRtvMask = 0u;

    [[nodiscard]] bool IsExplicitNullRtv(UINT slot) const noexcept
    {
        return slot < count && slot < color.size() && (explicitNullRtvMask & (1u << slot)) != 0;
    }
};

struct ScarlettAttachmentScratch {
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtvHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> dsvHeap;
    // Translated typed nulls must not overwrite the title OM snapshots.
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> drawNullRtvHeap;
    std::array<DXGI_FORMAT, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> drawNullRtvFormats{};
    UINT drawNullRtvMsaaMask = 0u;
};

// CPU descriptors can be rewritten by another descriptor operation. Make
// each copy while the bridge holds the source slot lock.
inline HRESULT BindScarlettAttachments(
    ID3D12GraphicsCommandList& list, ScarlettDescriptorBridge& descriptors,
    std::span<const D3D12_CPU_DESCRIPTOR_HANDLE> targets,
    const D3D12_CPU_DESCRIPTOR_HANDLE* depth, ScarlettClearResources& retained,
    ScarlettBoundAttachments* bound = nullptr, const char** stage = nullptr,
    ScarlettAttachmentScratch* scratch = nullptr)
{
    if (targets.size() > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT ||
        list.GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return E_INVALIDARG;
    }
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    HRESULT hr = list.GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }

    const auto makeHeap = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count,
                              Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>& heap) {
        const D3D12_DESCRIPTOR_HEAP_DESC desc{type, count, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        return device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(heap.GetAddressOf()));
    };
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D12DescriptorHeap> rtHeap, dsHeap;
    const UINT count = static_cast<UINT>(targets.size());
    if (count) {
        if (scratch) {
            if (!scratch->rtvHeap) {
                hr = makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT, scratch->rtvHeap);
            }
            rtHeap = scratch->rtvHeap;
        } else {
            hr = makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, count, rtHeap);
        }
    }
    if (SUCCEEDED(hr) && depth) {
        if (scratch) {
            if (!scratch->dsvHeap) {
                hr = makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, scratch->dsvHeap);
            }
            dsHeap = scratch->dsvHeap;
        } else {
            hr = makeHeap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, dsHeap);
        }
    }
    if (FAILED(hr)) {
        return hr;
    }

    std::array<ComPtr<ID3D12Resource>, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1> resources{};
    std::array<UINT, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1> boundMips{};
    std::array<UINT, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1> boundPlanes{};
    ScarlettBoundAttachments attachments{};
    attachments.count = count;
    UINT resourceCount = 0;
    const auto validateNullRtvSlot = [&](ID3D12DescriptorHeap* heap,
                                         D3D12_CPU_DESCRIPTOR_HANDLE handle) noexcept -> HRESULT {
        if (!heap || !handle.ptr) {
            return E_INVALIDARG;
        }
        const auto heapDesc = heap->GetDesc();
        if (heapDesc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV ||
            heapDesc.Flags != D3D12_DESCRIPTOR_HEAP_FLAG_NONE) {
            return E_INVALIDARG;
        }
        ComPtr<ID3D12Device> heapDevice;
        const HRESULT devHr = heap->GetDevice(IID_PPV_ARGS(heapDevice.GetAddressOf()));
        if (FAILED(devHr)) {
            return devHr;
        }
        if (heapDevice.Get() != device.Get()) {
            return E_INVALIDARG;
        }
        const auto heapStart = heap->GetCPUDescriptorHandleForHeapStart().ptr;
        const UINT heapStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        if (!heapStart || !heapStride || handle.ptr < heapStart ||
            (handle.ptr - heapStart) % heapStride ||
            (handle.ptr - heapStart) / heapStride >= heapDesc.NumDescriptors) {
            return E_INVALIDARG;
        }
        return S_OK;
    };
    const auto writeFallbackNullRtv = [&](D3D12_CPU_DESCRIPTOR_HANDLE native,
                                          ScarlettClearView& binding) noexcept {
        D3D12_RENDER_TARGET_VIEW_DESC nullRtv{};
        nullRtv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        nullRtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        device->CreateRenderTargetView(nullptr, &nullRtv, native);
        binding = {};
    };
    const auto resolve = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, D3D12_CPU_DESCRIPTOR_HANDLE title,
                             D3D12_CPU_DESCRIPTOR_HANDLE native, ScarlettClearView& binding) {
        if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV && title.ptr == 0) {
            writeFallbackNullRtv(native, binding);
            return S_OK;
        }
        const char* resolution = "view-validation";
        const HRESULT resolved = descriptors.WithClearView(type, title.ptr, [&](const ScarlettClearView& view) -> HRESULT {
            // Preserve typed null RTV slots (resource == nullptr with valid format/descriptor)
            // so MRT slot indices stay intact without failing attachment validation.
            if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV && !view.resource) {
                if (view.format == DXGI_FORMAT_UNKNOWN ||
                    scarlett_attachment_detail::IsTypelessFormat(view.format)) {
                    resolution = "null-rtv-format";
                    return E_INVALIDARG;
                }
                const HRESULT nullValid = validateNullRtvSlot(view.heap.Get(), view.handle);
                if (FAILED(nullValid)) {
                    resolution = "null-rtv-slot";
                    return nullValid;
                }
                binding = {};
                binding.format = view.format;
                binding.mipSlice = view.mipSlice;
                binding.planeSlice = view.planeSlice;
                device->CopyDescriptorsSimple(1, native, view.handle, type);
                return S_OK;
            }
            D3D12_RESOURCE_DESC desc{};
            const HRESULT valid = scarlett_attachment_detail::ValidateAttachmentView(*device.Get(), view, type, desc);
            if (FAILED(valid)) {
                return valid;
            }
            for (UINT i = 0; i < resourceCount; ++i) {
                if (resources[i].Get() == view.resource.Get() &&
                    desc.DepthOrArraySize == 1 &&
                    boundMips[i] == view.mipSlice &&
                    boundPlanes[i] == view.planeSlice) {
                    resolution = "duplicate-resource";
                    return E_INVALIDARG;
                }
            }
            resources[resourceCount] = view.resource;
            boundMips[resourceCount] = view.mipSlice;
            boundPlanes[resourceCount] = view.planeSlice;
            ++resourceCount;
            binding.resource = view.resource;
            binding.format = view.format;
            binding.mipSlice = view.mipSlice;
            binding.planeSlice = view.planeSlice;
            binding.dsvFlags = view.dsvFlags;
            binding.firstArraySlice = view.firstArraySlice;
            binding.arraySize = view.arraySize;
            device->CopyDescriptorsSimple(1, native, view.handle, type);
            return S_OK;
        }, &resolution);
        if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV && resolved == DXGI_ERROR_UNSUPPORTED) {
            ScarlettDescriptorBridge::CachedClearMetadata cached{};
            if (descriptors.TryGetCachedClearMetadata(type, title.ptr, cached) &&
                cached.lazyMaterialized && !cached.resource &&
                SUCCEEDED(validateNullRtvSlot(cached.stagingHeap, cached.nativeHandle))) {
                if (cached.format != DXGI_FORMAT_UNKNOWN &&
                    !scarlett_attachment_detail::IsTypelessFormat(cached.format)) {
                    binding = {};
                    binding.format = cached.format;
                    binding.mipSlice = cached.mipSlice;
                    binding.planeSlice = cached.planeSlice;
                    device->CopyDescriptorsSimple(1, native, cached.nativeHandle, type);
                } else {
                    writeFallbackNullRtv(native, binding);
                }
                return S_OK;
            }
        }
        if (FAILED(resolved)) {
            if (stage) *stage = resolution;
            Trace("[pc_compat] Scarlett attachment rejected type=%u title=0x%llX stage=%s hr=0x%08lX",
                  static_cast<UINT>(type), title.ptr, resolution, static_cast<DWORD>(resolved));
        }
        return resolved;
    };

    std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtHandles{};
    if (rtHeap) {
        const auto start = rtHeap->GetCPUDescriptorHandleForHeapStart().ptr;
        const SIZE_T stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        for (UINT i = 0; i < count; ++i) {
            rtHandles[i].ptr = start + i * stride;
            hr = resolve(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, targets[i], rtHandles[i], attachments.color[i]);
            if (FAILED(hr)) {
                return hr;
            }
            if (!targets[i].ptr) {
                attachments.explicitNullRtvMask |= 1u << i;
            } else if (scratch && attachments.color[i].format != DXGI_FORMAT_UNKNOWN) {
                attachments.color[i].handle = rtHandles[i];
            }
        }
    }
    D3D12_CPU_DESCRIPTOR_HANDLE dsHandle{};
    if (depth) {
        dsHandle = dsHeap->GetCPUDescriptorHandleForHeapStart();
        hr = resolve(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, *depth, dsHandle, attachments.depth);
        if (FAILED(hr)) {
            return hr;
        }
    }

    try {
        ReserveForAppend(retained, resourceCount);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (const std::length_error&) {
        return E_OUTOFMEMORY;
    }
    for (UINT i = 0; i < resourceCount; ++i) {
        if (std::none_of(retained.begin(), retained.end(), [&](const auto& held) {
                return held.Get() == resources[i].Get();
            })) {
            retained.emplace_back(std::move(resources[i]));
        }
    }
    // The CPU-only descriptors are consumed at record time. Any draw still
    // needs a resource-state proof for the selected RTV and DSV subresources.
    list.OMSetRenderTargets(count, count ? rtHandles.data() : nullptr, FALSE, depth ? &dsHandle : nullptr);
    if (bound) {
        *bound = std::move(attachments);
    }
    if (stage) *stage = "native-bind";
    return S_OK;
}

} // namespace pc_compat
