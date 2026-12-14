#pragma once

#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <vector>

namespace pc_compat {

// Resolved metadata for a written desktop Texture2D view. The resolver must
// supply the resource and exact view parameters from the same descriptor write,
// including copied descriptors, and keep the slot stable through the clear call.
struct ScarlettClearView {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
    D3D12_CPU_DESCRIPTOR_HANDLE handle{};
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    // Logical (title) format before desktop surrogate reconciliation, e.g.
    // R9G9B9E5_SHAREDEXP when format is its FP16 or R11G11B10_FLOAT
    // surrogate. Falls back to format when no distinct logical format was
    // recorded for the view.
    DXGI_FORMAT logicalFormat = DXGI_FORMAT_UNKNOWN;
    UINT mipSlice = 0;
    UINT planeSlice = 0;
    D3D12_DSV_FLAGS dsvFlags = D3D12_DSV_FLAG_NONE;
    UINT firstArraySlice = 0;
    // UINT_MAX is the implicit view's remaining array slices. A Texture3D
    // view selects W slices within one mip subresource, not array slices.
    UINT arraySize = 1;
};

using ScarlettClearResources = std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>;

namespace scarlett_attachment_detail {

// The binder already owns the device of the verified DIRECT command list.
inline HRESULT ValidateAttachmentView(ID3D12Device& device, const ScarlettClearView& view,
                                      D3D12_DESCRIPTOR_HEAP_TYPE type,
                                      D3D12_RESOURCE_DESC& resourceDesc)
{
    if (!view.resource || !view.heap || !view.handle.ptr) {
        return E_INVALIDARG;
    }
    const auto heapDesc = view.heap->GetDesc();
    if (heapDesc.Type != type || heapDesc.Flags != D3D12_DESCRIPTOR_HEAP_FLAG_NONE) {
        return E_INVALIDARG;
    }
    Microsoft::WRL::ComPtr<ID3D12Device> resourceDevice;
    Microsoft::WRL::ComPtr<ID3D12Device> heapDevice;
    HRESULT hr = view.resource->GetDevice(IID_PPV_ARGS(resourceDevice.GetAddressOf()));
    if (SUCCEEDED(hr)) {
        hr = view.heap->GetDevice(IID_PPV_ARGS(heapDevice.GetAddressOf()));
    }
    if (FAILED(hr)) {
        return hr;
    }
    if (&device != resourceDevice.Get() || &device != heapDevice.Get()) {
        return E_INVALIDARG;
    }
    const auto start = view.heap->GetCPUDescriptorHandleForHeapStart().ptr;
    const UINT stride = device.GetDescriptorHandleIncrementSize(type);
    if (!start || !stride || view.handle.ptr < start ||
        (view.handle.ptr - start) % stride || (view.handle.ptr - start) / stride >= heapDesc.NumDescriptors) {
        return E_INVALIDARG;
    }

    resourceDesc = view.resource->GetDesc();
    const auto requiredFlag = type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV
        ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    if (!(resourceDesc.Flags & requiredFlag)) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
        if (resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
            resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
            return DXGI_ERROR_UNSUPPORTED;
        }
    } else if (resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
        resourceDesc.MipLevels > 0 && view.mipSlice >= resourceDesc.MipLevels) {
        return E_INVALIDARG;
    }
    return S_OK;
}

inline bool IsTypelessFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        return true;
    default:
        return false;
    }
}

inline bool IsCompatibleRtvClearFormat(DXGI_FORMAT resourceFormat, DXGI_FORMAT viewFormat) noexcept
{
    if (resourceFormat == DXGI_FORMAT_UNKNOWN || viewFormat == DXGI_FORMAT_UNKNOWN ||
        IsTypelessFormat(viewFormat)) {
        return false;
    }
    if (viewFormat == resourceFormat) {
        return true;
    }
    switch (resourceFormat) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return viewFormat == DXGI_FORMAT_R8G8B8A8_UNORM ||
               viewFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return viewFormat == DXGI_FORMAT_B8G8R8A8_UNORM ||
               viewFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return viewFormat == DXGI_FORMAT_B8G8R8X8_UNORM ||
               viewFormat == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return viewFormat == DXGI_FORMAT_R8G8B8A8_UNORM ||
               viewFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
               viewFormat == DXGI_FORMAT_R8G8B8A8_UINT ||
               viewFormat == DXGI_FORMAT_R8G8B8A8_SNORM ||
               viewFormat == DXGI_FORMAT_R8G8B8A8_SINT;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return viewFormat == DXGI_FORMAT_B8G8R8A8_UNORM ||
               viewFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        return viewFormat == DXGI_FORMAT_B8G8R8X8_UNORM ||
               viewFormat == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return viewFormat == DXGI_FORMAT_R16G16B16A16_FLOAT ||
               viewFormat == DXGI_FORMAT_R16G16B16A16_UNORM ||
               viewFormat == DXGI_FORMAT_R16G16B16A16_UINT ||
               viewFormat == DXGI_FORMAT_R16G16B16A16_SNORM ||
               viewFormat == DXGI_FORMAT_R16G16B16A16_SINT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return viewFormat == DXGI_FORMAT_R32G32B32A32_FLOAT ||
               viewFormat == DXGI_FORMAT_R32G32B32A32_UINT ||
               viewFormat == DXGI_FORMAT_R32G32B32A32_SINT;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
        return viewFormat == DXGI_FORMAT_R32G32B32_FLOAT ||
               viewFormat == DXGI_FORMAT_R32G32B32_UINT ||
               viewFormat == DXGI_FORMAT_R32G32B32_SINT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return viewFormat == DXGI_FORMAT_R10G10B10A2_UNORM ||
               viewFormat == DXGI_FORMAT_R10G10B10A2_UINT;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return viewFormat == DXGI_FORMAT_R16G16_FLOAT ||
               viewFormat == DXGI_FORMAT_R16G16_UNORM ||
               viewFormat == DXGI_FORMAT_R16G16_UINT ||
               viewFormat == DXGI_FORMAT_R16G16_SNORM ||
               viewFormat == DXGI_FORMAT_R16G16_SINT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return viewFormat == DXGI_FORMAT_R32G32_FLOAT ||
               viewFormat == DXGI_FORMAT_R32G32_UINT ||
               viewFormat == DXGI_FORMAT_R32G32_SINT;
    case DXGI_FORMAT_R16_TYPELESS:
        return viewFormat == DXGI_FORMAT_R16_FLOAT ||
               viewFormat == DXGI_FORMAT_R16_UNORM ||
               viewFormat == DXGI_FORMAT_R16_UINT ||
               viewFormat == DXGI_FORMAT_R16_SNORM ||
               viewFormat == DXGI_FORMAT_R16_SINT;
    case DXGI_FORMAT_R32_TYPELESS:
        return viewFormat == DXGI_FORMAT_R32_FLOAT ||
               viewFormat == DXGI_FORMAT_R32_UINT ||
               viewFormat == DXGI_FORMAT_R32_SINT;
    case DXGI_FORMAT_R8_TYPELESS:
        return viewFormat == DXGI_FORMAT_R8_UNORM ||
               viewFormat == DXGI_FORMAT_R8_UINT ||
               viewFormat == DXGI_FORMAT_R8_SNORM ||
               viewFormat == DXGI_FORMAT_R8_SINT;
    case DXGI_FORMAT_R8G8_TYPELESS:
        return viewFormat == DXGI_FORMAT_R8G8_UNORM ||
               viewFormat == DXGI_FORMAT_R8G8_UINT ||
               viewFormat == DXGI_FORMAT_R8G8_SNORM ||
               viewFormat == DXGI_FORMAT_R8G8_SINT;
    default:
        return false;
    }
}

inline DXGI_FORMAT TypelessDepthFormat(DXGI_FORMAT format)
{
    switch (format) {
    case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24G8_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32G8X24_TYPELESS;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

} // namespace scarlett_attachment_detail

} // namespace pc_compat
