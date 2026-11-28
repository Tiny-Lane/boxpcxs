#pragma once

#include "scarlett_pipeline_binding.h"

#include <cstddef>
#include <limits>

namespace pc_compat::scarlett_pipeline {

// 0x328B8, command-list slot 0x178. The caller passes nullptr to unbind,
// or a stack copy of {title GPU address, byte size, DXGI index format}.
static_assert(sizeof(D3D12_INDEX_BUFFER_VIEW) == 0x10);
static_assert(offsetof(D3D12_INDEX_BUFFER_VIEW, BufferLocation) == 0);
static_assert(offsetof(D3D12_INDEX_BUFFER_VIEW, SizeInBytes) == 8);
static_assert(offsetof(D3D12_INDEX_BUFFER_VIEW, Format) == 12);
static_assert(DXGI_FORMAT_R16_UINT == 0x39 && DXGI_FORMAT_R32_UINT == 0x2A);

struct ResolvedIndexBuffer {
    D3D12_GPU_VIRTUAL_ADDRESS titleAddress = 0;
    UINT64 availableBytes = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    UINT64 resourceOffset = 0;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
};

// Call on an open Direct list with a trusted snapshot of the title view.
// For a non-null view, the caller resolves its address and proves the state
// for the upcoming draw. Upload buffers in GENERIC_READ are also accepted.
// Keep every retained resource through the submission fence, even after unbind.
inline HRESULT RecordIndexBuffer(ID3D12GraphicsCommandList* list, const D3D12_INDEX_BUFFER_VIEW* view,
                                 const ResolvedIndexBuffer* resolved,
                                 std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& retained)
{
    if (!list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return E_INVALIDARG;
    }
    if (!view) {
        list->IASetIndexBuffer(nullptr);
        return S_OK;
    }

    UINT indexSize = 0;
    switch (view->Format) {
    case DXGI_FORMAT_R16_UINT: indexSize = 2; break;
    case DXGI_FORMAT_R32_UINT: indexSize = 4; break;
    default: return E_INVALIDARG;
    }
    constexpr auto maxAddress = (std::numeric_limits<D3D12_GPU_VIRTUAL_ADDRESS>::max)();
    if (!view->BufferLocation || !view->SizeInBytes || view->BufferLocation % indexSize ||
        view->SizeInBytes % indexSize || view->SizeInBytes > maxAddress - view->BufferLocation) {
        return E_INVALIDARG;
    }
    if (!resolved || !resolved->resource || resolved->titleAddress != view->BufferLocation) {
        return E_NOINTERFACE;
    }
    if (resolved->state != D3D12_RESOURCE_STATE_INDEX_BUFFER &&
        resolved->state != D3D12_RESOURCE_STATE_GENERIC_READ) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    auto* resource = resolved->resource.Get();
    const auto desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || resolved->resourceOffset > desc.Width ||
        view->SizeInBytes > desc.Width - resolved->resourceOffset || view->SizeInBytes > resolved->availableBytes) {
        return E_INVALIDARG;
    }
    const auto base = resource->GetGPUVirtualAddress();
    if (!base || resolved->resourceOffset > maxAddress - base) {
        return E_INVALIDARG;
    }
    const D3D12_GPU_VIRTUAL_ADDRESS address = base + resolved->resourceOffset;
    if (address % indexSize || view->SizeInBytes > maxAddress - address) {
        return E_INVALIDARG;
    }
    const HRESULT hr = detail::ValidateGraphicsBinding(list, resource);
    if (FAILED(hr)) {
        return hr;
    }
    if (std::none_of(retained.begin(), retained.end(), [resource](const auto& entry) {
            return entry.Get() == resource;
        })) {
        try {
            retained.emplace_back(resolved->resource);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (const std::length_error&) {
            return E_OUTOFMEMORY;
        }
    }
    const D3D12_INDEX_BUFFER_VIEW nativeView{address, view->SizeInBytes, view->Format};
    list->IASetIndexBuffer(&nativeView);
    return S_OK;
}

} // namespace pc_compat::scarlett_pipeline
