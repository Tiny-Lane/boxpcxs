#pragma once

#include "scarlett_descriptor_bridge.h"

#include <array>
#include <cstddef>
#include <cstring>
#include <span>

namespace pc_compat::scarlett_srv {

inline constexpr size_t kResourcePrefixBytes = 0x18;
inline constexpr size_t kViewBytes = 0x40;

// Resolve a verified title buffer base and byte size to the start of its
// native resource. The returned resource must belong to the bridge's device.
using ResolveBuffer = HRESULT (*)(void*, UINT64 address, UINT64 bytes, Microsoft::WRL::ComPtr<ID3D12Resource>&);

struct BufferResolver {
    ResolveBuffer resolve = nullptr;
    void* context = nullptr;
};

// Structured-buffer form built at RVAs 0x4E31C02..0x4E31CC5.
// The view prefix matches the desktop buffer SRV fields. The title's buffer
// address is at +0x28, with the remaining extension zero for this form.
inline HRESULT DecodeStructuredBuffer(std::span<const std::byte> resource, std::span<const std::byte> view,
                                      const BufferResolver& resolver, ScarlettDescriptorBridge::NativeSrv& out)
{
    out = {};
    if (resource.size() < kResourcePrefixBytes || view.size() < kViewBytes) {
        return E_INVALIDARG;
    }
    auto read = []<typename T>(std::span<const std::byte> bytes, size_t offset) {
        T value{};
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        return value;
    };
    auto word = [&](size_t offset) { return read.template operator()<UINT>(view, offset); };
    auto wide = [&](size_t offset) { return read.template operator()<UINT64>(view, offset); };

    if (!resolver.resolve || read.template operator()<UINT>(resource, 0) != D3D12_RESOURCE_DIMENSION_BUFFER ||
        word(0x00) != DXGI_FORMAT_UNKNOWN || word(0x04) != D3D12_SRV_DIMENSION_BUFFER ||
        word(0x08) != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING || word(0x20) != D3D12_BUFFER_SRV_FLAG_NONE ||
        wide(0x30) || wide(0x38)) {
        return E_NOTIMPL;
    }

    const UINT64 address = wide(0x28);
    const UINT64 byteSize = read.template operator()<UINT64>(resource, 0x10);
    const UINT64 firstElement = wide(0x10);
    const UINT numElements = word(0x18);
    const UINT stride = word(0x1c);
    if (!address || !byteSize || !numElements || !stride || (stride % 4) ||
        stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES) {
        return E_NOTIMPL;
    }
    const UINT64 capacity = byteSize / stride;
    if (firstElement > capacity || numElements > capacity - firstElement) {
        return E_INVALIDARG;
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> native;
    const HRESULT hr = resolver.resolve(resolver.context, address, byteSize, native);
    if (hr != S_OK) {
        return hr;
    }
    if (!native) {
        return E_NOTIMPL;
    }
    const D3D12_RESOURCE_DESC nativeDesc = native->GetDesc();
    if (nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        (nativeDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || nativeDesc.Width < byteSize) {
        return E_INVALIDARG;
    }

    out.resource = native;
    out.desc.Format = DXGI_FORMAT_UNKNOWN;
    out.desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    out.desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    out.desc.Buffer = {firstElement, numElements, stride, D3D12_BUFFER_SRV_FLAG_NONE};
    return S_OK;
}

// ScarlettDescriptorBridge::DecodeSrv callback. context points to a live
// BufferResolver. Both title records must remain stable during the copy.
inline HRESULT DecodeArgument(void* context, const void* resourceInfo, const void* viewInfo,
                              ScarlettDescriptorBridge::NativeSrv& out)
{
    out = {};
    if (!context) {
        return E_NOTIMPL;
    }
    if (!resourceInfo || !viewInfo) {
        return E_POINTER;
    }
    std::array<std::byte, kResourcePrefixBytes> resource{};
    std::array<std::byte, kViewBytes> view{};
    SIZE_T read = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), resourceInfo, resource.data(), resource.size(), &read) ||
        read != resource.size() ||
        !ReadProcessMemory(GetCurrentProcess(), viewInfo, view.data(), view.size(), &read) ||
        read != view.size()) {
        return HRESULT_FROM_WIN32(ERROR_NOACCESS);
    }
    return DecodeStructuredBuffer(resource, view, *static_cast<const BufferResolver*>(context), out);
}

} // namespace pc_compat::scarlett_srv
