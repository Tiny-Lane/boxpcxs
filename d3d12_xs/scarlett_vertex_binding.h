#pragma once

#include "scarlett_pipeline_binding.h"
#include "scarlett_vram_budget.h"
#include "memory/scarlett_resource_pool_core.h"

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

struct VertexUploadSlice {
    std::byte* mapped = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull;
    UINT64 offset = 0ull;
};

struct VertexBufferStagingPool {
    static constexpr UINT64 kMaxStagedVertexBytes = 64ull * 1024ull * 1024ull;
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
    // Generated vertex-ID quad indices share the recording's upload ownership.
    D3D12_INDEX_BUFFER_VIEW quadListIndexView{};

    // Pending title IA vertex/index buffer views (materialized on demand by translated graphics).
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
        pool_core::SafeUnmapIfSoleOwner(chunk.resource.Get(), chunk.mapped);
        if (chunk.capacity != 0u) {
            NotifyStagingFree(chunk.capacity);
        }
        pool_core::SafeReleaseComOnTeardown(chunk.resource);
        chunk.ownerDevice = nullptr;
        chunk.mapped = nullptr;
        chunk.capacity = 0;
    }

    UINT64 TrimRecycledChunks(size_t maxKeep = 0u) noexcept
    {
        UINT64 freedBytes = 0ull;
        while (recycledChunks.size() > maxKeep) {
            freedBytes += recycledChunks.front().capacity;
            ReleaseChunk(recycledChunks.front());
            recycledChunks.erase(recycledChunks.begin());
        }
        return freedBytes;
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
        quadListIndexView = {};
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

    HRESULT ReserveUploadSlice(ID3D12GraphicsCommandList* list, UINT64 byteCount, VertexUploadSlice& out);
    HRESULT StageQuadListIndices(ID3D12GraphicsCommandList* list, UINT quadCount,
                                 D3D12_INDEX_BUFFER_VIEW& outIbView);
    HRESULT StageSingleView(ID3D12GraphicsCommandList* list, const D3D12_VERTEX_BUFFER_VIEW& view,
                            D3D12_VERTEX_BUFFER_VIEW& nativeViewOut, bool& reusedOut);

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
