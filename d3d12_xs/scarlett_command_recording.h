#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <span>

namespace pc_compat::scarlett_recording {

// These helpers operate on the open desktop list and native D3D12 objects.
// The caller owns address translation, ordering relative to packet commands,
// COPY_DEST transitions, and object lifetimes through GPU completion.

namespace detail {

inline bool IsDirectOrCompute(D3D12_COMMAND_LIST_TYPE type)
{
    return type == D3D12_COMMAND_LIST_TYPE_DIRECT || type == D3D12_COMMAND_LIST_TYPE_COMPUTE;
}

inline bool IsBufferRange(ID3D12Resource* buffer, UINT64 offset, UINT64 bytes, UINT alignment)
{
    if (!buffer || offset % alignment != 0) {
        return false;
    }
    const D3D12_RESOURCE_DESC desc = buffer->GetDesc();
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
           offset <= desc.Width && bytes <= desc.Width - offset;
}

}  // namespace detail

inline HRESULT BindDescriptorHeaps(ID3D12GraphicsCommandList* list,
                                   std::span<ID3D12DescriptorHeap* const> heaps)
{
    if (!list || heaps.size() > 2 || !detail::IsDirectOrCompute(list->GetType())) {
        return E_INVALIDARG;
    }
    unsigned boundTypes = 0;
    for (auto* heap : heaps) {
        if (!heap) {
            return E_INVALIDARG;
        }
        const D3D12_DESCRIPTOR_HEAP_DESC desc = heap->GetDesc();
        if ((desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
             desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) ||
            desc.Flags != D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
            return E_INVALIDARG;
        }
        const unsigned typeBit = 1u << static_cast<unsigned>(desc.Type);
        if ((boundTypes & typeBit) != 0) {
            return E_INVALIDARG;
        }
        boundTypes |= typeBit;
    }
    // The desktop debug layer expects an array pointer even for count zero.
    ID3D12DescriptorHeap* emptyHeap = nullptr;
    list->SetDescriptorHeaps(static_cast<UINT>(heaps.size()), heaps.empty() ? &emptyHeap : heaps.data());
    return S_OK;
}

// Default-mode, 32-bit write to a buffer in COPY_DEST. Requires desktop
// WriteBufferImmediate support for this list's type.
inline HRESULT WriteImmediate32(ID3D12GraphicsCommandList* list, ID3D12Resource* destination,
                                UINT64 byteOffset, UINT32 value)
{
    if (!list || !detail::IsBufferRange(destination, byteOffset, sizeof(value), alignof(UINT32))) {
        return E_INVALIDARG;
    }
    const auto type = list->GetType();
    if (!detail::IsDirectOrCompute(type)) {
        return E_INVALIDARG;
    }
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList2> list2;
    HRESULT hr = list->QueryInterface(IID_PPV_ARGS(list2.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    hr = list->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
    if (FAILED(hr)) {
        return hr;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
    hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options));
    if (FAILED(hr)) {
        return hr;
    }
    const auto requiredFlag = type == D3D12_COMMAND_LIST_TYPE_DIRECT
        ? D3D12_COMMAND_LIST_SUPPORT_FLAG_DIRECT : D3D12_COMMAND_LIST_SUPPORT_FLAG_COMPUTE;
    if (!(options.WriteBufferImmediateSupportFlags & requiredFlag)) {
        return E_NOTIMPL;
    }
    const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER write{destination->GetGPUVirtualAddress() + byteOffset, value};
    list2->WriteBufferImmediate(1, &write, nullptr);
    return S_OK;
}

}  // namespace pc_compat::scarlett_recording
