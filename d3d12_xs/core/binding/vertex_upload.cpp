#include "../../scarlett_vertex_binding.h"
#include "../d3d12_xs_internal.h"
#include "../../../common/reserve_for_append.h"

namespace pc_compat::scarlett_pipeline {

namespace {

std::atomic<uint64_t> g_vertexStagingReuseRejected{0ull};

void NoteVertexStagingReuseRejected(const char* reason) noexcept
{
    const uint64_t seq = g_vertexStagingReuseRejected.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    if (seq == 1ull || (seq & (seq - 1ull)) == 0ull) {
        pc_compat::Trace("[pc_compat][vertex-staging] reuse rejected reason=%s seq=%llu",
            reason, static_cast<unsigned long long>(seq));
    }
}

} // namespace

HRESULT VertexBufferStagingPool::ReserveUploadSlice(
    ID3D12GraphicsCommandList* list, UINT64 byteCount, VertexUploadSlice& out)
{
    out = {};
    if (!list || byteCount == 0ull || byteCount > kMaxStagedVertexBytes) {
        return E_INVALIDARG;
    }
    UINT64 alignedOffset = (uploadCursor + 15ull) & ~15ull;
    if (uploads.empty() || activeMappedChunks.empty() ||
        !activeMappedChunks.back().mapped || alignedOffset > uploadCapacity ||
        byteCount > uploadCapacity - alignedOffset) {
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        HRESULT hr = list->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
        constexpr UINT64 kMinChunkBytes = 256ull * 1024ull;
        constexpr UINT64 kChunkAlign = 64ull * 1024ull;
        const UINT64 allocBytes = (std::max)(
            kMinChunkBytes,
            ((static_cast<UINT64>(byteCount) + kChunkAlign - 1ull) / kChunkAlign) * kChunkAlign);

        // Try to recycle an idle persistently-mapped chunk (COM refcount == 1 -> no in-flight keepAlive).
        const UINT64 maxReuseCap = (std::max)(allocBytes * 4ull, 4ull * 1024ull * 1024ull);
        size_t bestIdx = (std::numeric_limits<size_t>::max)();
        UINT64 bestCap = (std::numeric_limits<UINT64>::max)();
        for (size_t i = 0u; i < recycledChunks.size(); ++i) {
            auto& cand = recycledChunks[i];
            if (!cand.resource || !cand.mapped || cand.ownerDevice != device.Get() ||
                cand.capacity < allocBytes || cand.capacity > maxReuseCap) {
                continue;
            }
            if (pool_core::IsComExclusivelyOwned(cand.resource.Get()) && cand.capacity < bestCap) {
                bestIdx = i;
                bestCap = cand.capacity;
            }
        }

        if (bestIdx != (std::numeric_limits<size_t>::max)()) {
            try {
                ReserveForAppend(uploads, 1u);
                ReserveForAppend(activeMappedChunks, 1u);
            } catch (const std::bad_alloc&) {
                return E_OUTOFMEMORY;
            } catch (const std::length_error&) {
                return E_OUTOFMEMORY;
            }
            MappedVertexUploadChunk reused = std::move(recycledChunks[bestIdx]);
            recycledChunks.erase(recycledChunks.begin() + static_cast<std::ptrdiff_t>(bestIdx));
            const UINT64 reusedCap = reused.capacity;
            uploads.emplace_back(reused.resource);
            activeMappedChunks.emplace_back(std::move(reused));
            uploadCursor = 0;
            uploadCapacity = reusedCap;
            alignedOffset = 0;
        } else {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_UPLOAD;
            heap.CreationNodeMask = heap.VisibleNodeMask = 1;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = allocBytes;
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.Format = DXGI_FORMAT_UNKNOWN;
            desc.SampleDesc = {1, 0};
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            Microsoft::WRL::ComPtr<ID3D12Resource> chunk;
            hr = device->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                IID_PPV_ARGS(chunk.GetAddressOf()));
            if (FAILED(hr)) {
                return hr;
            }
            void* mapped = nullptr;
            const D3D12_RANGE emptyRange{0, 0};
            hr = chunk->Map(0, &emptyRange, &mapped);
            if (FAILED(hr) || !mapped) {
                return FAILED(hr) ? hr : E_FAIL;
            }
            try {
                ReserveForAppend(uploads, 1u);
                ReserveForAppend(activeMappedChunks, 1u);
            } catch (const std::bad_alloc&) {
                chunk->Unmap(0, &emptyRange);
                return E_OUTOFMEMORY;
            } catch (const std::length_error&) {
                chunk->Unmap(0, &emptyRange);
                return E_OUTOFMEMORY;
            }
            uploads.emplace_back(chunk);
            activeMappedChunks.push_back(MappedVertexUploadChunk{
                std::move(chunk), device.Get(), static_cast<std::byte*>(mapped), allocBytes});
            NotifyStagingAlloc(allocBytes);
            uploadCursor = 0;
            uploadCapacity = allocBytes;
            alignedOffset = 0;
        }
    }

    const auto& active = activeMappedChunks.back();
    const UINT64 baseGpu = active.resource ? active.resource->GetGPUVirtualAddress() : 0ull;
    if (!active.mapped || !baseGpu || alignedOffset > UINT64_MAX - baseGpu) {
        return E_FAIL;
    }
    out = {active.mapped + alignedOffset, baseGpu + alignedOffset, alignedOffset};
    uploadCursor = alignedOffset + byteCount;
    return S_OK;
}

HRESULT VertexBufferStagingPool::StageQuadListIndices(
    ID3D12GraphicsCommandList* list, UINT quadCount, D3D12_INDEX_BUFFER_VIEW& outIbView)
{
    outIbView = {};
    if (!list || quadCount == 0u || quadCount > 0x00FFFFFFu / 6u) {
        return E_INVALIDARG;
    }
    const UINT bytes = quadCount * 6u * sizeof(uint32_t);
    auto& cached = quadListIndexView;
    const bool cachedValid = cached.BufferLocation != 0ull &&
        cached.Format == DXGI_FORMAT_R32_UINT && (cached.SizeInBytes % 24u) == 0u;
    if (cached.BufferLocation != 0ull && !cachedValid) {
        NoteVertexStagingReuseRejected("quad-index-view-invalid");
        cached = {};
    }
    if (cached.SizeInBytes < bytes || !cached.BufferLocation) {
        // Grow only within this recording. Submission retains the upload chunks,
        // so older draws remain valid and no device-private COM cycle is needed.
        const UINT cachedQuads = cached.SizeInBytes / (6u * sizeof(uint32_t));
        const UINT capacity = (std::max)(quadCount,
            (std::min)(0x00FFFFFFu / 6u, (std::max)(256u, cachedQuads * 2u)));
        const UINT capacityBytes = capacity * 6u * sizeof(uint32_t);
        VertexUploadSlice slice{};
        const HRESULT hr = ReserveUploadSlice(list, capacityBytes, slice);
        if (FAILED(hr)) {
            return hr;
        }
        auto* dst = reinterpret_cast<uint32_t*>(slice.mapped);
        for (UINT q = 0u; q < capacity; ++q) {
            const uint32_t base = q * 4u;
            const uint32_t indices[]{base, base + 1u, base + 2u, base, base + 2u, base + 3u};
            std::memcpy(dst + q * 6u, indices, sizeof(indices));
        }
        cached = {slice.gpuVa, capacityBytes, DXGI_FORMAT_R32_UINT};
    }
    outIbView = cached;
    outIbView.SizeInBytes = bytes;
    return S_OK;
}

HRESULT VertexBufferStagingPool::StageSingleView(ID3D12GraphicsCommandList* list, const D3D12_VERTEX_BUFFER_VIEW& view,
                        D3D12_VERTEX_BUFFER_VIEW& nativeViewOut, bool& reusedOut)
{
    nativeViewOut = {};
    reusedOut = false;
    if (view.BufferLocation == 0u && view.SizeInBytes == 0u) {
        nativeViewOut.StrideInBytes = view.StrideInBytes;
        return S_OK;
    }
    constexpr auto kMaxPtr = (std::numeric_limits<UINT_PTR>::max)();
    if (!view.BufferLocation || !view.SizeInBytes || view.SizeInBytes > kMaxStagedVertexBytes ||
        view.BufferLocation > kMaxPtr ||
        view.SizeInBytes > kMaxPtr - static_cast<UINT_PTR>(view.BufferLocation)) {
        return S_FALSE;
    }

    for (auto& region : regions) {
        if (region.resource && view.BufferLocation >= region.titleBase &&
            view.BufferLocation <= region.titleBase + region.sizeInBytes &&
            view.SizeInBytes <= (region.titleBase + region.sizeInBytes) - view.BufferLocation) {
            const UINT64 delta = view.BufferLocation - region.titleBase;
            if (view.StrideInBytes != 0u && (delta % view.StrideInBytes) != 0u) {
                NoteVertexStagingReuseRejected("stride-misaligned-region");
                continue;
            }
            const UINT64 baseGpu = region.resource->GetGPUVirtualAddress();
            if (!baseGpu) {
                return E_FAIL;
            }
            nativeViewOut.BufferLocation = baseGpu + region.resourceOffset + delta;
            nativeViewOut.SizeInBytes = view.SizeInBytes;
            nativeViewOut.StrideInBytes = view.StrideInBytes;
            region.needsCloseRefresh = true;
            reusedOut = true;
            return S_OK;
        }
    }

    const auto* srcHead = reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(view.BufferLocation));
    std::byte probe = std::byte{0};
    if (!detail::CopyBytesSafeSeh(&probe, srcHead, 1u)) {
        return S_FALSE;
    }
    if (view.SizeInBytes > 1u) {
        const auto* srcTail = srcHead + (view.SizeInBytes - 1u);
        if (!detail::CopyBytesSafeSeh(&probe, srcTail, 1u)) {
            return S_FALSE;
        }
    }

    VertexUploadSlice slice{};
    const HRESULT hr = ReserveUploadSlice(list, view.SizeInBytes, slice);
    if (FAILED(hr)) {
        return hr;
    }
    if (!detail::CopyBytesSafeSeh(slice.mapped, srcHead, view.SizeInBytes)) {
        return S_FALSE;
    }
    try {
        regions.push_back(StagedVertexRegion{
            view.BufferLocation, view.SizeInBytes, slice.offset, uploads.back(), false,
            activeMappedChunks.back().mapped, view.StrideInBytes});
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (const std::length_error&) {
        return E_OUTOFMEMORY;
    }
    nativeViewOut = {slice.gpuVa, view.SizeInBytes, view.StrideInBytes};
    return S_OK;
}

} // namespace pc_compat::scarlett_pipeline
