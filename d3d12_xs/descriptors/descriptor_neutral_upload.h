#pragma once

#include "../scarlett_fence_wait.h"

#include <array>
#include <cstring>
#include <memory>
#include <new>
#include <utility>

namespace pc_compat::descriptor_bridge_detail {

// One private queue, one Execute, one fence point. Keep everything referenced
// by the recording together even when its first Signal cannot be queued.
struct NeutralTextureUpload {
    static constexpr UINT64 kCompletionValue = 1ull;
    static constexpr DWORD kWaitMs = 5000u;

    using SignalFn = HRESULT (*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64) noexcept;

    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 8> textures;
    Microsoft::WRL::ComPtr<ID3D12Resource> staging;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    bool markerQueued = false;

    HRESULT WaitForCompletion(ID3D12Device* device, DWORD timeout,
                              SignalFn signal = nullptr) noexcept
    {
        if (!markerQueued) {
            // A new marker on this same queue covers the original Execute.
            // The recording is never replayed during recovery.
            const HRESULT hr = signal ? signal(queue.Get(), fence.Get(), kCompletionValue)
                                      : queue->Signal(fence.Get(), kCompletionValue);
            if (FAILED(hr)) return hr;
            markerQueued = true;
        }
        return WaitForFenceProgress(fence.Get(), kCompletionValue, timeout, device);
    }

    bool CanRetire(ID3D12Device* device, DWORD timeout) noexcept
    {
        return (device && FAILED(device->GetDeviceRemovedReason())) ||
            WaitForCompletion(device, timeout) == S_OK ||
            fence->GetCompletedValue() == UINT64_MAX ||
            (device && FAILED(device->GetDeviceRemovedReason()));
    }
};

inline std::unique_ptr<NeutralTextureUpload> TakeCompletedNeutralTextureUpload(
    std::unique_ptr<NeutralTextureUpload>& pending, ID3D12Device* device, DWORD timeout,
    NeutralTextureUpload::SignalFn signal = nullptr) noexcept
{
    // Removal can make the leases safe to release, but never yields usable pixels.
    if (!pending || pending->WaitForCompletion(device, timeout, signal) != S_OK) return {};
    return std::move(pending);
}

// Allocate and record the private upload. The caller installs ownership of
// all native dependencies before submitting the recording.
inline std::unique_ptr<NeutralTextureUpload> PrepareNeutralTextureUpload(
    ID3D12Device* device, const uint8_t (&pixelUnorm)[4], const uint8_t (&pixelSrgb)[4]) noexcept
{
    std::unique_ptr<NeutralTextureUpload> upload(new (std::nothrow) NeutralTextureUpload{});
    if (!upload) return {};

    struct Shape {
        D3D12_RESOURCE_DIMENSION dimension;
        UINT16 depthOrArraySize;
    };
    constexpr std::array<Shape, 4> shapes{{
        {D3D12_RESOURCE_DIMENSION_TEXTURE1D, 1u},
        {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1u},
        {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 6u},
        {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 1u},
    }};
    constexpr D3D12_HEAP_PROPERTIES defaultHeap{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    for (size_t i = 0; i < upload->textures.size(); ++i) {
        const Shape& shape = shapes[i % shapes.size()];
        const DXGI_FORMAT format = i < shapes.size() ? DXGI_FORMAT_R8G8B8A8_UNORM
                                                     : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        const D3D12_RESOURCE_DESC desc{
            shape.dimension, 0ull, 1ull, 1u, shape.depthOrArraySize, 1u,
            format, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
        auto& texture = upload->textures[i];
        if (FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc,
                                                     D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                     IID_PPV_ARGS(texture.GetAddressOf()))) || !texture) {
            return {};
        }
    }

    constexpr UINT64 kSrgbOffset = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    constexpr UINT64 kStagingBytes = 2 * kSrgbOffset;
    constexpr D3D12_HEAP_PROPERTIES uploadHeap{
        D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    constexpr D3D12_RESOURCE_DESC uploadDesc{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kStagingBytes, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &uploadDesc,
                                                 D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                 IID_PPV_ARGS(upload->staging.GetAddressOf()))) || !upload->staging) {
        return {};
    }
    void* mapped = nullptr;
    constexpr D3D12_RANGE noRead{0u, 0u};
    if (FAILED(upload->staging->Map(0u, &noRead, &mapped)) || !mapped) return {};
    std::memset(mapped, 0, kStagingBytes);
    std::memcpy(mapped, pixelUnorm, sizeof(pixelUnorm));
    std::memcpy(static_cast<uint8_t*>(mapped) + kSrgbOffset, pixelSrgb, sizeof(pixelSrgb));
    constexpr D3D12_RANGE written{0u, kSrgbOffset + sizeof(pixelSrgb)};
    upload->staging->Unmap(0u, &written);

    D3D12_COMMAND_QUEUE_DESC queueDesc{
        D3D12_COMMAND_LIST_TYPE_COPY, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(upload->queue.GetAddressOf()))) || !upload->queue) {
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(upload->queue.ReleaseAndGetAddressOf()))) || !upload->queue) {
            return {};
        }
    }
    if (FAILED(device->CreateCommandAllocator(queueDesc.Type, IID_PPV_ARGS(upload->allocator.GetAddressOf()))) ||
        !upload->allocator ||
        FAILED(device->CreateCommandList(0u, queueDesc.Type, upload->allocator.Get(), nullptr,
                                         IID_PPV_ARGS(upload->list.GetAddressOf()))) || !upload->list ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(upload->fence.GetAddressOf()))) ||
        !upload->fence) {
        return {};
    }

    std::array<D3D12_RESOURCE_BARRIER, 8> barriers{};
    for (size_t i = 0; i < upload->textures.size(); ++i) {
        ID3D12Resource* texture = upload->textures[i].Get();
        const bool srgb = i >= shapes.size();
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = upload->staging.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = {
            srgb ? kSrgbOffset : 0ull,
            {texture->GetDesc().Format, 1u, 1u, 1u, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT}};
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = texture;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        // The only 3D texture is 1x1x1, so each shape has this many subresources.
        const UINT subresources = shapes[i % shapes.size()].depthOrArraySize;
        for (UINT sub = 0u; sub < subresources; ++sub) {
            dst.SubresourceIndex = sub;
            upload->list->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        if (queueDesc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barriers[i].Transition = {texture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                      D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
        }
    }
    if (queueDesc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        upload->list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
    }
    if (FAILED(upload->list->Close())) return {};
    return upload;
}

} // namespace pc_compat::descriptor_bridge_detail
