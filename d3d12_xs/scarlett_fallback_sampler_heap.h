#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace pc_compat {

// Shared immutable default sampler heap. Each recording owns the wrapper,
// not just a COM reference to its heap: otherwise the weak cache expires
// after every dispatch, recreating all 2048 descriptors on the hot path.
class FallbackSamplerHeapCache {
    using Heap = Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>;
    using Hold = std::shared_ptr<const Heap>;

    static Hold AcquireShared(ID3D12Device* device) noexcept
    try {
        static std::mutex mutex;
        static std::unordered_map<ID3D12Device*, std::weak_ptr<const Heap>> heaps;
        const std::lock_guard guard(mutex);
        if (auto it = heaps.find(device); it != heaps.end()) {
            if (auto existing = it->second.lock()) return existing;
        }
        for (auto it = heaps.begin(); it != heaps.end();) {
            if (it->second.expired()) it = heaps.erase(it);
            else ++it;
        }
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        desc.NumDescriptors = D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE;
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        auto heap = std::make_shared<Heap>();
        if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(heap->GetAddressOf()))) || !*heap) {
            return {};
        }
        D3D12_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxAnisotropy = 1u;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        auto handle = (*heap)->GetCPUDescriptorHandleForHeapStart();
        const SIZE_T step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        for (UINT i = 0; i < desc.NumDescriptors; ++i) {
            device->CreateSampler(&sampler, handle);
            handle.ptr += step;
        }
        heaps[device] = heap;
        return heap;
    } catch (...) {
        return {};
    }

public:
    ID3D12DescriptorHeap* Acquire(ID3D12Device* device) noexcept
    {
        if (!device) return nullptr;
        if (device_ != device || !hold_) {
            auto next = AcquireShared(device);
            if (!next) return nullptr;
            hold_ = std::move(next);
            device_ = device;
        }
        return hold_->Get();
    }

private:
    ID3D12Device* device_ = nullptr;
    Hold hold_;
};

} // namespace pc_compat
