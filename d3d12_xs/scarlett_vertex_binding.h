#pragma once

#include "scarlett_pipeline_binding.h"
#include "scarlett_vram_budget.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace pc_compat::scarlett_pipeline {

namespace detail {

inline __declspec(noinline) bool CopyBytesSafeSeh(void* dst, const void* src, SIZE_T bytes) noexcept
{
    if (bytes == 0u) {
        return true;
    }
    if (!dst || !src) {
        return false;
    }
    const auto addr = reinterpret_cast<UINT_PTR>(src);
    constexpr UINT_PTR kMinValidPtr = static_cast<UINT_PTR>(0x10000u);
    constexpr UINT_PTR kMaxPtr = (std::numeric_limits<UINT_PTR>::max)();
    if (addr < kMinValidPtr || bytes > kMaxPtr - addr) {
        return false;
    }
    __try {
        std::memcpy(dst, src, bytes);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace detail

// Command-list slot 0x180 (IASetVertexBuffers).
// Stages readable Scarlett UMA CPU vertex buffers into per-recording Desktop
// D3D12_HEAP_TYPE_UPLOAD chunks with sub-range containment reuse so dynamic
// ring vertex buffers (e.g., 1.125 MiB UI rings sliced across dozens of draws)
// allocate once per recording and refresh atomically before Close().
struct StagedVertexRegion {
    UINT64 titleBase = 0;
    UINT64 sizeInBytes = 0;
    UINT64 resourceOffset = 0;
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    bool needsCloseRefresh = false;
    std::byte* mappedBase = nullptr;
};

struct MappedVertexUploadChunk {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    ID3D12Device* ownerDevice = nullptr;
    std::byte* mapped = nullptr;
    UINT64 capacity = 0;
};

struct VertexBufferStagingPool {
    static constexpr size_t kMaxRecycledChunks = 2u;
    static constexpr UINT64 kMaxRecycledChunkBytes = 2ull * 1024ull * 1024ull;

    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> uploads;
    std::vector<StagedVertexRegion> regions;
    std::vector<MappedVertexUploadChunk> activeMappedChunks;
    std::vector<MappedVertexUploadChunk> recycledChunks;
    UINT64 uploadCursor = 0;
    UINT64 uploadCapacity = 0;
    UINT64 totalChunkAllocations = 0;
    UINT64 totalChunkReuses = 0;
    UINT64 totalSubrangeHits = 0;
    UINT64 totalCloseRefreshes = 0;

    // Deferred native IA vertex/index buffer views (materialized on demand via EnsureNativeIaBuffersStaged).
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> pendingTitleVbViews{};
    uint32_t pendingVbValidMask = 0u;
    uint32_t pendingVbDirtyMask = 0u;
    D3D12_INDEX_BUFFER_VIEW pendingTitleIbView{};
    bool hasPendingIb = false;
    bool pendingIbDirty = false;
    bool pendingIbUnbindRequested = false;

    static void NotifyStagingAlloc(UINT64 bytes) noexcept
    {
        if (bytes == 0u) {
            return;
        }
        if (auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
            budget->RecordStagingAlloc(bytes);
        }
    }

    static void NotifyStagingFree(UINT64 bytes) noexcept
    {
        if (bytes == 0u) {
            return;
        }
        if (auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
            budget->RecordStagingFree(bytes);
        }
    }

    static void ReleaseChunk(MappedVertexUploadChunk& chunk) noexcept
    {
        if (chunk.resource && chunk.mapped) {
            const ULONG refsAfterAdd = chunk.resource->AddRef();
            chunk.resource->Release();
            if (refsAfterAdd == 2u) {
                chunk.resource->Unmap(0u, nullptr);
            }
        }
        if (chunk.capacity != 0u) {
            NotifyStagingFree(chunk.capacity);
        }
        chunk.resource.Reset();
        chunk.ownerDevice = nullptr;
        chunk.mapped = nullptr;
        chunk.capacity = 0;
    }

    void ClearPendingIaState() noexcept
    {
        pendingTitleVbViews = {};
        pendingVbValidMask = 0u;
        pendingVbDirtyMask = 0u;
        pendingTitleIbView = {};
        hasPendingIb = false;
        pendingIbDirty = false;
        pendingIbUnbindRequested = false;
    }

    void SetPendingVertexBuffers(UINT first, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views) noexcept
    {
        if (!views || count == 0u ||
            first >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT ||
            count > D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - first) {
            return;
        }
        for (UINT i = 0u; i < count; ++i) {
            const UINT slot = first + i;
            pendingTitleVbViews[slot] = views[i];
            const uint32_t bit = 1u << slot;
            pendingVbValidMask |= bit;
            pendingVbDirtyMask |= bit;
        }
    }

    void ClearPendingVertexBuffers(UINT first, UINT count) noexcept
    {
        if (count == 0u ||
            first >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT ||
            count > D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - first) {
            return;
        }
        for (UINT i = 0u; i < count; ++i) {
            const UINT slot = first + i;
            pendingTitleVbViews[slot] = {};
            const uint32_t bit = 1u << slot;
            pendingVbValidMask &= ~bit;
            pendingVbDirtyMask |= bit;
        }
    }

    void SetPendingIndexBuffer(const D3D12_INDEX_BUFFER_VIEW& view) noexcept
    {
        pendingTitleIbView = view;
        hasPendingIb = true;
        pendingIbUnbindRequested = false;
        pendingIbDirty = true;
    }

    void ClearPendingIndexBuffer(bool markDirty = true) noexcept
    {
        pendingTitleIbView = {};
        hasPendingIb = false;
        pendingIbUnbindRequested = markDirty;
        pendingIbDirty = markDirty;
    }

    bool HasPendingIaChanges() const noexcept
    {
        return pendingVbDirtyMask != 0u || pendingIbDirty;
    }

    ~VertexBufferStagingPool() noexcept
    {
        uploads.clear();
        regions.clear();
        auto releaseList = [](std::vector<MappedVertexUploadChunk>& chunks) noexcept {
            for (auto& chunk : chunks) {
                ReleaseChunk(chunk);
            }
            chunks.clear();
        };
        releaseList(activeMappedChunks);
        releaseList(recycledChunks);
    }

    void Reset(bool recycleActive = true) noexcept
    {
        uploads.clear();
        regions.clear();
        for (auto& chunk : activeMappedChunks) {
            // Submission keeps the resource alive, but not its contents immutable
            // if we put the same mapped memory back into the recording pool.
            if (!recycleActive || !chunk.resource || !chunk.mapped || chunk.capacity > kMaxRecycledChunkBytes) {
                ReleaseChunk(chunk);
                continue;
            }
            try {
                while (recycledChunks.size() >= kMaxRecycledChunks) {
                    ReleaseChunk(recycledChunks.front());
                    recycledChunks.erase(recycledChunks.begin());
                }
                recycledChunks.push_back(std::move(chunk));
            } catch (...) {
                ReleaseChunk(chunk);
            }
        }
        activeMappedChunks.clear();
        uploadCursor = 0;
        uploadCapacity = 0;
        ClearPendingIaState();
    }

    void AppendSubmissionObjects(std::vector<IUnknown*>& keepAlive) const
    {
        for (const auto& upload : uploads) {
            if (upload) {
                keepAlive.push_back(upload.Get());
            }
        }
    }

    HRESULT StageSingleView(ID3D12GraphicsCommandList* list, const D3D12_VERTEX_BUFFER_VIEW& view,
                            D3D12_VERTEX_BUFFER_VIEW& nativeViewOut, bool& reusedOut)
    {
        nativeViewOut = {};
        reusedOut = false;
        if (view.BufferLocation == 0u && view.SizeInBytes == 0u) {
            nativeViewOut.StrideInBytes = view.StrideInBytes;
            return S_OK;
        }
        constexpr UINT kMaxStagedVertexBytes = 64u * 1024u * 1024u;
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
                const UINT64 baseGpu = region.resource->GetGPUVirtualAddress();
                if (!baseGpu) {
                    return E_FAIL;
                }
                nativeViewOut.BufferLocation = baseGpu + region.resourceOffset + delta;
                nativeViewOut.SizeInBytes = view.SizeInBytes;
                nativeViewOut.StrideInBytes = view.StrideInBytes;
                region.needsCloseRefresh = true;
                reusedOut = true;
                ++totalSubrangeHits;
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

        UINT64 alignedOffset = (uploadCursor + 15ull) & ~15ull;
        if (uploads.empty() || alignedOffset > uploadCapacity ||
            view.SizeInBytes > uploadCapacity - alignedOffset) {
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            HRESULT hr = list->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
            if (FAILED(hr)) {
                return hr;
            }
            constexpr UINT64 kMinChunkBytes = 256ull * 1024ull;
            constexpr UINT64 kChunkAlign = 64ull * 1024ull;
            const UINT64 allocBytes = (std::max)(
                kMinChunkBytes,
                ((static_cast<UINT64>(view.SizeInBytes) + kChunkAlign - 1ull) / kChunkAlign) * kChunkAlign);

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
                const ULONG refsAfterAdd = cand.resource->AddRef();
                cand.resource->Release();
                if (refsAfterAdd == 2u && cand.capacity < bestCap) {
                    bestIdx = i;
                    bestCap = cand.capacity;
                }
            }

            if (bestIdx != (std::numeric_limits<size_t>::max)()) {
                try {
                    uploads.reserve(uploads.size() + 1u);
                    activeMappedChunks.reserve(activeMappedChunks.size() + 1u);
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
                ++totalChunkReuses;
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
                    uploads.reserve(uploads.size() + 1u);
                    activeMappedChunks.reserve(activeMappedChunks.size() + 1u);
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
                ++totalChunkAllocations;
            }
        }

        auto& activeChunk = activeMappedChunks.back();
        ID3D12Resource* chunk = activeChunk.resource.Get();
        if (!activeChunk.mapped ||
            !detail::CopyBytesSafeSeh(activeChunk.mapped + alignedOffset, srcHead, view.SizeInBytes)) {
            return S_FALSE;
        }
        uploadCursor = alignedOffset + view.SizeInBytes;

        try {
            regions.push_back(StagedVertexRegion{
                view.BufferLocation, view.SizeInBytes, alignedOffset, uploads.back(), false, activeChunk.mapped});
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (const std::length_error&) {
            return E_OUTOFMEMORY;
        }

        const UINT64 baseGpu = chunk->GetGPUVirtualAddress();
        if (!baseGpu) {
            return E_FAIL;
        }
        nativeViewOut.BufferLocation = baseGpu + alignedOffset;
        nativeViewOut.SizeInBytes = view.SizeInBytes;
        nativeViewOut.StrideInBytes = view.StrideInBytes;
        return S_OK;
    }

    HRESULT RecordVertexBuffers(ID3D12GraphicsCommandList* list, UINT first, UINT count,
                                const D3D12_VERTEX_BUFFER_VIEW* titleViews,
                                bool allowUnmappedMockFallback,
                                D3D12_VERTEX_BUFFER_VIEW* firstSnapshotOut = nullptr,
                                bool* stagedAnyOut = nullptr,
                                bool* reusedAnyOut = nullptr,
                                D3D12_VERTEX_BUFFER_VIEW* firstNativeOut = nullptr)
    {
        if (firstSnapshotOut) *firstSnapshotOut = {};
        if (stagedAnyOut) *stagedAnyOut = false;
        if (reusedAnyOut) *reusedAnyOut = false;
        if (firstNativeOut) *firstNativeOut = {};
        if (!list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
            return E_INVALIDARG;
        }
        if (first >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT ||
            count > D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - first) {
            return E_INVALIDARG;
        }
        if (count == 0u || !titleViews) {
            list->IASetVertexBuffers(first, count, nullptr);
            return S_OK;
        }

        std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> titleSnapshot{};
        const SIZE_T expectedBytes = static_cast<SIZE_T>(count) * sizeof(D3D12_VERTEX_BUFFER_VIEW);
        if (!detail::CopyBytesSafeSeh(titleSnapshot.data(), titleViews, expectedBytes)) {
            return E_INVALIDARG;
        }
        if (firstSnapshotOut) {
            *firstSnapshotOut = titleSnapshot[0];
        }

        std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> nativeViews{};
        bool anyStaged = false;
        bool anyReused = false;
        for (UINT i = 0; i < count; ++i) {
            bool slotReused = false;
            const HRESULT stageHr = StageSingleView(list, titleSnapshot[i], nativeViews[i], slotReused);
            if (stageHr == S_FALSE) {
                return allowUnmappedMockFallback ? S_FALSE : E_NOINTERFACE;
            }
            if (FAILED(stageHr)) {
                return stageHr;
            }
            if (titleSnapshot[i].BufferLocation != 0u && titleSnapshot[i].SizeInBytes != 0u) {
                anyStaged = true;
            }
            anyReused = anyReused || slotReused;
        }

        list->IASetVertexBuffers(first, count, nativeViews.data());
        if (stagedAnyOut) *stagedAnyOut = anyStaged;
        if (reusedAnyOut) *reusedAnyOut = anyReused;
        if (firstNativeOut) *firstNativeOut = nativeViews[0];
        return S_OK;
    }

    void RefreshBeforeClose() noexcept
    {
        for (auto& region : regions) {
            if (!region.needsCloseRefresh || !region.resource || !region.sizeInBytes) {
                continue;
            }
            const auto* src = reinterpret_cast<const void*>(static_cast<UINT_PTR>(region.titleBase));
            if (region.mappedBase != nullptr) {
                if (detail::CopyBytesSafeSeh(region.mappedBase + region.resourceOffset, src,
                                             static_cast<SIZE_T>(region.sizeInBytes))) {
                    ++totalCloseRefreshes;
                }
            } else {
                void* mapped = nullptr;
                const D3D12_RANGE emptyRange{0, 0};
                if (SUCCEEDED(region.resource->Map(0, &emptyRange, &mapped))) {
                    if (detail::CopyBytesSafeSeh(static_cast<std::byte*>(mapped) + region.resourceOffset, src,
                                                 static_cast<SIZE_T>(region.sizeInBytes))) {
                        const D3D12_RANGE writtenRange{
                            static_cast<SIZE_T>(region.resourceOffset),
                            static_cast<SIZE_T>(region.resourceOffset + region.sizeInBytes)
                        };
                        region.resource->Unmap(0, &writtenRange);
                        ++totalCloseRefreshes;
                    } else {
                        region.resource->Unmap(0, &emptyRange);
                    }
                }
            }
            region.needsCloseRefresh = false;
        }
    }
};

static_assert(std::is_standard_layout_v<StagedVertexRegion>);
static_assert(std::is_standard_layout_v<MappedVertexUploadChunk>);
static_assert(std::is_standard_layout_v<VertexBufferStagingPool>);

} // namespace pc_compat::scarlett_pipeline
