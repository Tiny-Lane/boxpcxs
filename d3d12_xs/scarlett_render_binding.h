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
    UINT mipSlice = 0;
    UINT planeSlice = 0;
    D3D12_DSV_FLAGS dsvFlags = D3D12_DSV_FLAG_NONE;
};

using ScarlettClearResources = std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>;

namespace scarlett_attachment_detail {

inline HRESULT ValidateAttachmentView(ID3D12GraphicsCommandList& list, const ScarlettClearView& view,
                                      D3D12_DESCRIPTOR_HEAP_TYPE type,
                                      D3D12_RESOURCE_DESC& resourceDesc)
{
    if (list.GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !view.resource || !view.heap || !view.handle.ptr) {
        return E_INVALIDARG;
    }
    const auto heapDesc = view.heap->GetDesc();
    if (heapDesc.Type != type || heapDesc.Flags != D3D12_DESCRIPTOR_HEAP_FLAG_NONE) {
        return E_INVALIDARG;
    }
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12Device> resourceDevice;
    Microsoft::WRL::ComPtr<ID3D12Device> heapDevice;
    HRESULT hr = list.GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
    if (SUCCEEDED(hr)) {
        hr = view.resource->GetDevice(IID_PPV_ARGS(resourceDevice.GetAddressOf()));
    }
    if (SUCCEEDED(hr)) {
        hr = view.heap->GetDevice(IID_PPV_ARGS(heapDevice.GetAddressOf()));
    }
    if (FAILED(hr)) {
        return hr;
    }
    if (device.Get() != resourceDevice.Get() || device.Get() != heapDevice.Get()) {
        return E_INVALIDARG;
    }
    const auto start = view.heap->GetCPUDescriptorHandleForHeapStart().ptr;
    const UINT stride = device->GetDescriptorHandleIncrementSize(type);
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

inline HRESULT ValidateClearRects(const D3D12_RESOURCE_DESC& resourceDesc, UINT mipSlice,
                                  std::span<const D3D12_RECT> rects)
{
    if (rects.size() > (std::numeric_limits<UINT>::max)()) {
        return E_INVALIDARG;
    }
    if (rects.empty()) {
        return S_OK;
    }
    const UINT64 shiftedW = mipSlice < 64 ? (resourceDesc.Width >> mipSlice) : 0;
    const UINT shiftedH = mipSlice < 32 ? (resourceDesc.Height >> mipSlice) : 0;
    const UINT64 mipW = (std::max<UINT64>)(1, shiftedW);
    const UINT mipH = (std::max<UINT>)(1, shiftedH);
    for (const auto& rect : rects) {
        if (rect.left < 0 || rect.top < 0 || rect.right <= rect.left || rect.bottom <= rect.top ||
            static_cast<UINT64>(rect.right) > mipW ||
            static_cast<UINT>(rect.bottom) > mipH) {
            return E_INVALIDARG;
        }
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

// The caller proves the state at this point on the executing queue, including
// prior inline packets and recording from other lists. COMMON is scoped to
// this operation and restored afterwards. A resource with an unresolved split
// barrier, alias, or mixed subresource state must be passed as unknown.
// An enhanced layout is eligible only after a valid handoff to legacy state.
template<class Record>
HRESULT RecordClear(ID3D12GraphicsCommandList& list, ID3D12Resource* resource,
                    std::optional<D3D12_RESOURCE_STATES> currentState, D3D12_RESOURCE_STATES clearState,
                    ScarlettClearResources& retained, Record&& record)
{
    if (!currentState || (*currentState != D3D12_RESOURCE_STATE_COMMON && *currentState != clearState)) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    // Add the resource before emitting commands. CPU RTV/DSV slots can be
    // reused after the call, but their resources must survive GPU execution.
    if (std::none_of(retained.begin(), retained.end(), [resource](const auto& entry) {
            return entry.Get() == resource;
        })) {
        try {
            retained.emplace_back(resource);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
    }

    if (*currentState == clearState) {
        record();
        return S_OK;
    }
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, *currentState, clearState};
    list.ResourceBarrier(1, &barrier);
    record();
    barrier.Transition.StateBefore = clearState;
    barrier.Transition.StateAfter = *currentState;
    list.ResourceBarrier(1, &barrier);
    return S_OK;
}

} // namespace scarlett_attachment_detail

// Game RVA 0x50A62D8, list slot 0x1A0:
//   (list, CPU RTV handle by value, float[4] address, UINT rect count, rect address).
// The observed startup call supplies zero count and a null rectangle array.
// The list must be open and outside a render pass. Copy title arguments into
// trusted local memory before recording. Empty rects clears the whole view.
inline HRESULT ClearScarlettRenderTarget(ID3D12GraphicsCommandList& list, const ScarlettClearView& view,
                                        const std::array<float, 4>& color, std::span<const D3D12_RECT> rects,
                                        std::optional<D3D12_RESOURCE_STATES> currentState,
                                        ScarlettClearResources& retained)
{
    D3D12_RESOURCE_DESC desc{};
    HRESULT hr = scarlett_attachment_detail::ValidateAttachmentView(list, view, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, desc);
    if (FAILED(hr)) {
        return hr;
    }
    hr = scarlett_attachment_detail::ValidateClearRects(desc, view.mipSlice, rects);
    if (FAILED(hr)) {
        return hr;
    }
    if (!scarlett_attachment_detail::IsCompatibleRtvClearFormat(desc.Format, view.format)) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    return scarlett_attachment_detail::RecordClear(list, view.resource.Get(), currentState,
        D3D12_RESOURCE_STATE_RENDER_TARGET, retained, [&] {
            list.ClearRenderTargetView(view.handle, color.data(), static_cast<UINT>(rects.size()),
                                       rects.empty() ? nullptr : rects.data());
        });
}

// Game RVA 0x50A64AD, list slot 0x198:
//   (list, CPU DSV handle by value, flags, float depth, UINT8 stencil, count, rects).
// Depth arrives in XMM3. Stencil, count and rects are on the stack.
inline HRESULT ClearScarlettDepthStencil(ID3D12GraphicsCommandList& list, const ScarlettClearView& view,
                                        D3D12_CLEAR_FLAGS flags, float depth, UINT8 stencil,
                                        std::span<const D3D12_RECT> rects,
                                        std::optional<D3D12_RESOURCE_STATES> currentState,
                                        ScarlettClearResources& retained)
{
    D3D12_RESOURCE_DESC desc{};
    HRESULT hr = scarlett_attachment_detail::ValidateAttachmentView(list, view, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, desc);
    if (FAILED(hr)) {
        return hr;
    }
    hr = scarlett_attachment_detail::ValidateClearRects(desc, view.mipSlice, rects);
    if (FAILED(hr)) {
        return hr;
    }
    const auto typeless = scarlett_attachment_detail::TypelessDepthFormat(view.format);
    if (typeless == DXGI_FORMAT_UNKNOWN || (view.format != desc.Format && typeless != desc.Format)) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    constexpr UINT allowedClear = D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL;
    constexpr UINT allowedView = D3D12_DSV_FLAG_READ_ONLY_DEPTH | D3D12_DSV_FLAG_READ_ONLY_STENCIL;
    const bool clearDepth = (flags & D3D12_CLEAR_FLAG_DEPTH) != 0;
    const bool clearStencil = (flags & D3D12_CLEAR_FLAG_STENCIL) != 0;
    const bool hasStencil = view.format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                            view.format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    if (!flags || (static_cast<UINT>(flags) & ~allowedClear) || (static_cast<UINT>(view.dsvFlags) & ~allowedView) ||
        (clearDepth && ((view.dsvFlags & D3D12_DSV_FLAG_READ_ONLY_DEPTH) ||
                        !std::isfinite(depth) || depth < 0.0f || depth > 1.0f)) ||
        (clearStencil && (!hasStencil || (view.dsvFlags & D3D12_DSV_FLAG_READ_ONLY_STENCIL)))) {
        return E_INVALIDARG;
    }
    return scarlett_attachment_detail::RecordClear(list, view.resource.Get(), currentState,
        D3D12_RESOURCE_STATE_DEPTH_WRITE, retained, [&] {
            list.ClearDepthStencilView(view.handle, flags, clearDepth ? depth : 0.0f, stencil,
                                       static_cast<UINT>(rects.size()), rects.empty() ? nullptr : rects.data());
        });
}

} // namespace pc_compat
