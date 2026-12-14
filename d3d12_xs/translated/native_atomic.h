#pragma once

#include <d3d12.h>

namespace pc_compat::native_shader {

// Host bytecode may be shared across devices. Check the actual PSO owner.
// A heap-indexed typed UAV needs both typed and descriptor heap atomics.
inline bool SupportsTypedAtomic64(ID3D12Device* device, bool heapIndexed) noexcept
{
    D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_6};
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 integer{};
    D3D12_FEATURE_DATA_D3D12_OPTIONS9 typed{};
    D3D12_FEATURE_DATA_D3D12_OPTIONS11 heap{};
    return device &&
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL,&model,sizeof(model))) &&
        model.HighestShaderModel>=D3D_SHADER_MODEL_6_6 &&
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1,&integer,sizeof(integer))) &&
        integer.Int64ShaderOps &&
        SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9,&typed,sizeof(typed))) &&
        typed.AtomicInt64OnTypedResourceSupported &&
        (!heapIndexed ||
         (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS11,&heap,sizeof(heap))) &&
          heap.AtomicInt64OnDescriptorHeapResourceSupported));
}

} // namespace pc_compat::native_shader
