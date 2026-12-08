#pragma once

#include "queue_fence_fixture.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <utility>

namespace pc_compat::test_fixtures {

constexpr D3D12_HEAP_PROPERTIES HeapProps(D3D12_HEAP_TYPE type) noexcept
{
    return {type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
}

constexpr D3D12_RESOURCE_DESC BufferDesc(
    UINT64 bytes,
    D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) noexcept
{
    return {
        D3D12_RESOURCE_DIMENSION_BUFFER,
        0ull,
        bytes,
        1u,
        1u,
        1u,
        DXGI_FORMAT_UNKNOWN,
        {1u, 0u},
        D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        flags,
    };
}

constexpr D3D12_RESOURCE_DESC Texture2DDesc(
    UINT64 width,
    UINT height,
    DXGI_FORMAT format,
    UINT16 mipLevels = 1u,
    UINT16 arraySize = 1u,
    D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE,
    D3D12_TEXTURE_LAYOUT layout = D3D12_TEXTURE_LAYOUT_UNKNOWN) noexcept
{
    return {
        D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        0ull,
        width,
        height,
        arraySize,
        mipLevels,
        format,
        {1u, 0u},
        layout,
        flags,
    };
}

inline D3D12_RESOURCE_BARRIER TransitionBarrier(
    ID3D12Resource* resource,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after,
    UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) noexcept
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = resource;
    b.Transition.Subresource = subresource;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

inline HRESULT CreateCommittedBuffer(
    ID3D12Device* device,
    D3D12_HEAP_TYPE heapType,
    D3D12_RESOURCE_STATES initialState,
    UINT64 bytes,
    ID3D12Resource** outResource,
    D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) noexcept
{
    if (!device || !outResource) {
        return E_INVALIDARG;
    }
    const D3D12_HEAP_PROPERTIES heap = HeapProps(heapType);
    const D3D12_RESOURCE_DESC desc = BufferDesc(bytes, flags);
    return device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, initialState, nullptr, IID_PPV_ARGS(outResource));
}

inline HRESULT CreateCommittedBuffer(
    ID3D12Device* device,
    D3D12_HEAP_TYPE heapType,
    D3D12_RESOURCE_STATES initialState,
    UINT64 bytes,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outResource,
    D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) noexcept
{
    outResource.Reset();
    return CreateCommittedBuffer(device, heapType, initialState, bytes, outResource.GetAddressOf(), flags);
}

inline HRESULT CreateSeededUploadBuffer(
    ID3D12Device* device,
    const void* data,
    UINT64 bytes,
    ID3D12Resource** outResource) noexcept
{
    if (!device || !outResource || (bytes > 0ull && !data)) {
        return E_INVALIDARG;
    }
    Microsoft::WRL::ComPtr<ID3D12Resource> buf;
    HRESULT hr = CreateCommittedBuffer(
        device, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, bytes, buf);
    if (FAILED(hr)) {
        return hr;
    }
    constexpr D3D12_RANGE noRead{0u, 0u};
    void* mapped = nullptr;
    hr = buf->Map(0u, &noRead, &mapped);
    if (FAILED(hr) || !mapped) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    if (bytes > 0ull) {
        std::memcpy(mapped, data, static_cast<size_t>(bytes));
    }
    const D3D12_RANGE written{0u, static_cast<SIZE_T>(bytes)};
    buf->Unmap(0u, &written);
    *outResource = buf.Detach();
    return S_OK;
}

inline HRESULT CreateSeededUploadBuffer(
    ID3D12Device* device,
    const void* data,
    UINT64 bytes,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outResource) noexcept
{
    outResource.Reset();
    return CreateSeededUploadBuffer(device, data, bytes, outResource.GetAddressOf());
}

inline HRESULT CreateSeededUploadBuffer(
    ID3D12Device* device,
    std::span<const std::byte> payload,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outResource) noexcept
{
    return CreateSeededUploadBuffer(device, payload.data(), static_cast<UINT64>(payload.size()), outResource);
}

inline void RecordCopyCommonBufferToReadback(
    ID3D12GraphicsCommandList* list,
    ID3D12Resource* readback,
    UINT64 dstOffset,
    ID3D12Resource* src,
    UINT64 srcOffset,
    UINT64 bytes) noexcept
{
    D3D12_RESOURCE_BARRIER barrier = TransitionBarrier(
        src, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1u, &barrier);
    list->CopyBufferRegion(readback, dstOffset, src, srcOffset, bytes);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1u, &barrier);
}

inline HRESULT ReadbackBufferBytes(
    ID3D12Resource* readback,
    UINT64 offset,
    void* dst,
    size_t bytes) noexcept
{
    if (!readback || (bytes > 0u && !dst)) {
        return E_INVALIDARG;
    }
    const D3D12_RANGE readRange{
        static_cast<SIZE_T>(offset),
        static_cast<SIZE_T>(offset) + bytes,
    };
    void* mapped = nullptr;
    const HRESULT hr = readback->Map(0u, &readRange, &mapped);
    if (FAILED(hr) || !mapped) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    if (bytes > 0u) {
        std::memcpy(dst, static_cast<const std::byte*>(mapped) + offset, bytes);
    }
    constexpr D3D12_RANGE noWrite{0u, 0u};
    readback->Unmap(0u, &noWrite);
    return S_OK;
}

inline HRESULT CompareReadbackBufferBytes(
    ID3D12Resource* readback,
    std::span<const std::byte> expected,
    size_t* outFirstMismatch = nullptr,
    unsigned* outExpectedByte = nullptr,
    unsigned* outActualByte = nullptr) noexcept
{
    if (!readback) {
        return E_INVALIDARG;
    }
    const D3D12_RANGE readRange{0u, expected.size()};
    void* mapped = nullptr;
    const HRESULT hr = readback->Map(0u, &readRange, &mapped);
    if (FAILED(hr) || !mapped) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    const bool same = expected.empty() || (std::memcmp(mapped, expected.data(), expected.size()) == 0);
    if (!same) {
        const auto* actual = static_cast<const std::byte*>(mapped);
        size_t first = 0u;
        while (first < expected.size() && actual[first] == expected[first]) {
            ++first;
        }
        if (outFirstMismatch) *outFirstMismatch = first;
        if (outExpectedByte) *outExpectedByte = std::to_integer<unsigned>(expected[first]);
        if (outActualByte) *outActualByte = std::to_integer<unsigned>(actual[first]);
    }
    constexpr D3D12_RANGE noWrite{0u, 0u};
    readback->Unmap(0u, &noWrite);
    return same ? S_OK : S_FALSE;
}

// Seeds a single 32-bit-per-texel texture subresource from a temporary UPLOAD buffer.
inline bool SeedTextureSubresourceU32(
    CommandQueueFixture& qf,
    ID3D12Resource* texture,
    UINT subresource,
    uint32_t word) noexcept
{
    if (!qf || !texture) {
        return false;
    }
    ID3D12Device* const device = qf.Device();
    const D3D12_RESOURCE_DESC nd = texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT numRows = 0u;
    UINT64 rowBytes = 0ull;
    UINT64 totalBytes = 0ull;
    device->GetCopyableFootprints(&nd, subresource, 1u, 0ull, &fp, &numRows, &rowBytes, &totalBytes);
    if (totalBytes == 0ull || numRows == 0u || rowBytes < sizeof(uint32_t)) {
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> stg;
    if (FAILED(CreateCommittedBuffer(
            device, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, totalBytes, stg))) {
        return false;
    }
    void* mapped = nullptr;
    constexpr D3D12_RANGE noRead{0u, 0u};
    if (FAILED(stg->Map(0u, &noRead, &mapped)) || !mapped) {
        return false;
    }
    auto* const bytes = static_cast<std::byte*>(mapped);
    for (UINT r = 0u; r < numRows; ++r) {
        auto* const rowWords = reinterpret_cast<uint32_t*>(
            bytes + fp.Offset + static_cast<SIZE_T>(r) * fp.Footprint.RowPitch);
        for (UINT x = 0u; x < fp.Footprint.Width; ++x) {
            rowWords[x] = word;
        }
    }
    stg->Unmap(0u, nullptr);

    if (FAILED(qf.BeginRecording())) {
        return false;
    }
    D3D12_RESOURCE_BARRIER b = TransitionBarrier(
        texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST, subresource);
    qf.List()->ResourceBarrier(1u, &b);
    D3D12_TEXTURE_COPY_LOCATION dstLoc{};
    dstLoc.pResource = texture;
    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dstLoc.SubresourceIndex = subresource;
    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
    srcLoc.pResource = stg.Get();
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    srcLoc.PlacedFootprint = fp;
    qf.List()->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    qf.List()->ResourceBarrier(1u, &b);
    return SUCCEEDED(qf.SubmitAndWait(10000u));
}

// Reads back a single 32-bit-per-texel texture subresource and verifies every texel equals expectedWord.
inline bool VerifyTextureSubresourceU32(
    CommandQueueFixture& qf,
    ID3D12Resource* texture,
    UINT subresource,
    uint32_t expectedWord,
    const char* diagLabel = "texture") noexcept
{
    if (!qf || !texture) {
        return false;
    }
    ID3D12Device* const device = qf.Device();
    const D3D12_RESOURCE_DESC nd = texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT numRows = 0u;
    UINT64 rowBytes = 0ull;
    UINT64 totalBytes = 0ull;
    device->GetCopyableFootprints(&nd, subresource, 1u, 0ull, &fp, &numRows, &rowBytes, &totalBytes);
    if (totalBytes == 0ull || numRows == 0u) {
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> rb;
    if (FAILED(CreateCommittedBuffer(
            device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, totalBytes, rb))) {
        return false;
    }
    if (FAILED(qf.BeginRecording())) {
        return false;
    }
    D3D12_RESOURCE_BARRIER b = TransitionBarrier(
        texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE, subresource);
    qf.List()->ResourceBarrier(1u, &b);
    D3D12_TEXTURE_COPY_LOCATION dstLoc{};
    dstLoc.pResource = rb.Get();
    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dstLoc.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
    srcLoc.pResource = texture;
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    srcLoc.SubresourceIndex = subresource;
    qf.List()->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    qf.List()->ResourceBarrier(1u, &b);
    if (FAILED(qf.SubmitAndWait(10000u))) {
        return false;
    }

    void* mapped = nullptr;
    if (FAILED(rb->Map(0u, nullptr, &mapped)) || !mapped) {
        return false;
    }
    const auto* const bytes = static_cast<const std::byte*>(mapped);
    bool allOk = true;
    for (UINT r = 0u; r < numRows && allOk; ++r) {
        const auto* const rowWords = reinterpret_cast<const uint32_t*>(
            bytes + fp.Offset + static_cast<SIZE_T>(r) * fp.Footprint.RowPitch);
        for (UINT x = 0u; x < fp.Footprint.Width; ++x) {
            if (rowWords[x] != expectedWord) {
                std::fprintf(stderr,
                    "FAIL %s GPU readback sub=%u (%u,%u) got=0x%08X expected=0x%08X\n",
                    diagLabel ? diagLabel : "texture", subresource, x, r, rowWords[x], expectedWord);
                allOk = false;
                break;
            }
        }
    }
    constexpr D3D12_RANGE noWrite{0u, 0u};
    rb->Unmap(0u, &noWrite);
    return allOk;
}

// RAII owner for VirtualAlloc regions with optional title-range probing.
class ScopedVirtualAlloc final {
public:
    ScopedVirtualAlloc() noexcept = default;
    explicit ScopedVirtualAlloc(void* ptr, size_t sizeBytes = 0u) noexcept
        : ptr_(ptr), sizeBytes_(sizeBytes) {}
    ~ScopedVirtualAlloc() noexcept { Reset(); }

    ScopedVirtualAlloc(const ScopedVirtualAlloc&) = delete;
    ScopedVirtualAlloc& operator=(const ScopedVirtualAlloc&) = delete;

    ScopedVirtualAlloc(ScopedVirtualAlloc&& other) noexcept
        : ptr_(std::exchange(other.ptr_, nullptr)),
          sizeBytes_(std::exchange(other.sizeBytes_, 0u)) {}
    ScopedVirtualAlloc& operator=(ScopedVirtualAlloc&& other) noexcept
    {
        if (this != &other) {
            Reset();
            ptr_ = std::exchange(other.ptr_, nullptr);
            sizeBytes_ = std::exchange(other.sizeBytes_, 0u);
        }
        return *this;
    }

    bool Allocate(
        size_t bytes,
        DWORD allocType = MEM_RESERVE | MEM_COMMIT,
        DWORD protect = PAGE_READWRITE,
        void* preferredAddress = nullptr) noexcept
    {
        Reset();
        ptr_ = ::VirtualAlloc(preferredAddress, bytes, allocType, protect);
        if (!ptr_) {
            return false;
        }
        sizeBytes_ = bytes;
        return true;
    }

    bool AllocateInTitleRange(
        uintptr_t rangeBegin,
        uintptr_t rangeEnd,
        uintptr_t stride,
        size_t bytes,
        DWORD allocType = MEM_RESERVE | MEM_COMMIT,
        DWORD protect = PAGE_READWRITE) noexcept
    {
        Reset();
        if (stride == 0u) {
            return false;
        }
        for (uintptr_t va = rangeBegin; va < rangeEnd && !ptr_; va += stride) {
            ptr_ = ::VirtualAlloc(reinterpret_cast<void*>(va), bytes, allocType, protect);
        }
        if (!ptr_) {
            return false;
        }
        sizeBytes_ = bytes;
        return true;
    }

    void Reset() noexcept
    {
        if (ptr_) {
            ::VirtualFree(ptr_, 0u, MEM_RELEASE);
            ptr_ = nullptr;
        }
        sizeBytes_ = 0u;
    }

    [[nodiscard]] void* Get() const noexcept { return ptr_; }
    template <typename T>
    [[nodiscard]] T* As() const noexcept { return static_cast<T*>(ptr_); }
    [[nodiscard]] uint8_t* Bytes() const noexcept { return static_cast<uint8_t*>(ptr_); }
    [[nodiscard]] std::byte* StdBytes() const noexcept { return static_cast<std::byte*>(ptr_); }
    [[nodiscard]] UINT64 Address() const noexcept
    {
        return static_cast<UINT64>(reinterpret_cast<uintptr_t>(ptr_));
    }
    [[nodiscard]] size_t SizeBytes() const noexcept { return sizeBytes_; }
    [[nodiscard]] explicit operator bool() const noexcept { return ptr_ != nullptr; }

private:
    void* ptr_ = nullptr;
    size_t sizeBytes_ = 0u;
};

} // namespace pc_compat::test_fixtures
