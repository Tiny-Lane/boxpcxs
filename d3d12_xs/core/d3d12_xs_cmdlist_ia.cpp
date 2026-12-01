#include "binding/binding_internal.h"
#include "binding/uma_content_hash.h"

namespace pc_compat::d3d12_internal {

using namespace binding_detail;

namespace {

constexpr UINT64 kSharedIndexRingBytes = 8ull * 1024ull * 1024ull;
constexpr UINT64 kSharedIndexRingMaxSliceBytes = 2ull * 1024ull * 1024ull;
constexpr UINT64 kSharedIndexRingAlign = 16ull;
constexpr size_t kMaxIdleSharedIndexRings = 4u;
constexpr size_t kMaxStagedIndexSlices = 128u;

ULONG ProbeComRefCount(ID3D12Resource* resource) noexcept
{
    if (!resource) {
        return 0u;
    }
    const ULONG refsAfterAdd = resource->AddRef();
    resource->Release();
    return (refsAfterAdd > 0u) ? (refsAfterAdd - 1u) : 0u;
}

struct SharedIndexUploadRing {
    ID3D12Device* deviceKey = nullptr;
    std::weak_ptr<const void> ownerToken;
    const void* ownerKey = nullptr;
    ComPtr<ID3D12Resource> buffer;
    std::byte* mapped = nullptr;
    UINT64 capacity = 0;
    UINT64 cursor = 0;
    UINT64 lastUsedSeq = 0;

    ~SharedIndexUploadRing() noexcept
    {
        if (IsProcessShuttingDown()) {
            mapped = nullptr;
            static_cast<void>(buffer.Detach());
            return;
        }
        if (buffer && mapped) {
            const D3D12_RANGE emptyRange{0, 0};
            buffer->Unmap(0, &emptyRange);
        }
        mapped = nullptr;
        buffer.Reset();
    }
};

struct SharedIndexUploadRingPool {
    std::mutex mutex;
    std::vector<std::shared_ptr<SharedIndexUploadRing>> rings;
    UINT64 useSeq = 0;

    static SharedIndexUploadRingPool& Instance() noexcept
    {
        static SharedIndexUploadRingPool s_pool;
        return s_pool;
    }

    static bool IsExclusivelyIdle(const std::shared_ptr<SharedIndexUploadRing>& r) noexcept
    {
        // Safe to reset cursor = 0 or release ONLY when no caller thread holds a copy
        // (use_count() == 1) AND no recording command list or in-flight GPU keepAlive
        // retains a COM reference to r->buffer (ProbeComRefCount == 1).
        return r && r->buffer && r->mapped &&
               r.use_count() == 1 &&
               ProbeComRefCount(r->buffer.Get()) == 1u;
    }

    static std::shared_ptr<SharedIndexUploadRing> CreateRing(
        ID3D12Device* device,
        const std::shared_ptr<const void>& ownerShared,
        const void* ownerKey) noexcept
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        heap.CreationNodeMask = 1u;
        heap.VisibleNodeMask = 1u;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = kSharedIndexRingBytes;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1u, 0u};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        ComPtr<ID3D12Resource> buffer;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                   IID_PPV_ARGS(buffer.GetAddressOf())))) {
            return nullptr;
        }
        void* mappedPtr = nullptr;
        const D3D12_RANGE emptyRange{0, 0};
        if (FAILED(buffer->Map(0, &emptyRange, &mappedPtr)) || !mappedPtr) {
            return nullptr;
        }
        std::shared_ptr<SharedIndexUploadRing> ring;
        try {
            ring = std::make_shared<SharedIndexUploadRing>();
        } catch (...) {
            buffer->Unmap(0, &emptyRange);
            return nullptr;
        }
        ring->deviceKey = device;
        ring->ownerToken = ownerShared;
        ring->ownerKey = ownerKey;
        ring->buffer = std::move(buffer);
        ring->mapped = static_cast<std::byte*>(mappedPtr);
        ring->capacity = kSharedIndexRingBytes;
        ring->cursor = 0u;
        return ring;
    }

    bool TryReserve(ID3D12Device* device, const std::shared_ptr<const void>& ownerShared,
                    UINT64 sizeInBytes, std::shared_ptr<SharedIndexUploadRing>& outRing,
                    UINT64& outOffset) noexcept
    {
        outRing.reset();
        outOffset = 0;
        if (!device || sizeInBytes == 0u || sizeInBytes > kSharedIndexRingMaxSliceBytes) {
            return false;
        }
        const UINT64 alignedSize = (sizeInBytes + (kSharedIndexRingAlign - 1ull)) & ~(kSharedIndexRingAlign - 1ull);
        if (alignedSize > kSharedIndexRingBytes) {
            return false;
        }
        const void* const ownerKey = ownerShared.get();

        // Declare owners before the lock so every return destroys them after
        // unlocking. Driver allocation, Unmap and final Release must not
        // serialize unrelated recording threads using this shared pool.
        std::vector<std::shared_ptr<SharedIndexUploadRing>> dropped;
        std::shared_ptr<SharedIndexUploadRing> chosen;
        std::shared_ptr<SharedIndexUploadRing> fresh;
        std::unique_lock<std::mutex> lock(mutex);
        const auto detachRing = [&](size_t index) noexcept {
            try {
                dropped.push_back(std::move(rings[index]));
            } catch (...) {
                return false; // Retry the eviction on a later reservation.
            }
            rings.erase(rings.begin() + static_cast<std::ptrdiff_t>(index));
            return true;
        };

        // Purge any ring whose owning ScarlettDevice / descriptor bridge has already been destroyed.
        for (size_t i = rings.size(); i-- > 0u;) {
            const auto& r = rings[i];
            if (!r || (r->ownerKey != nullptr && r->ownerToken.expired())) {
                static_cast<void>(detachRing(i));
            }
        }

        const auto chooseAvailable = [&]() noexcept {
            UINT64 bestSpaceSeq = 0ull;
            for (const auto& r : rings) {
                if (r && r->deviceKey == device && r->ownerKey == ownerKey && r->buffer && r->mapped &&
                    r->cursor <= r->capacity && alignedSize <= r->capacity - r->cursor) {
                    if (!chosen || r->lastUsedSeq >= bestSpaceSeq) {
                        chosen = r;
                        bestSpaceSeq = r->lastUsedSeq;
                    }
                }
            }
            // Wrap only when recording and GPU keep-alive references are gone.
            if (!chosen) {
                for (const auto& r : rings) {
                    if (r && r->deviceKey == device && r->ownerKey == ownerKey && IsExclusivelyIdle(r)) {
                        r->cursor = 0u;
                        chosen = r;
                        break;
                    }
                }
            }
        };
        chooseAvailable();

        if (!chosen) {
            lock.unlock();
            fresh = CreateRing(device, ownerShared, ownerKey);
            lock.lock();
            // A competing recorder or GPU retirement may have made space
            // while the driver allocation was in progress. Prefer that ring.
            chooseAvailable();
            if (!chosen) {
                if (!fresh) {
                    return false;
                }
                try {
                    rings.push_back(fresh);
                } catch (...) {
                    return false;
                }
                chosen = std::move(fresh);
            }
        }

        // Bound steady-state VRAM by trimming excess exclusively-idle rings (oldest first).
        size_t idleCount = 0u;
        for (const auto& r : rings) {
            if (r != chosen && IsExclusivelyIdle(r)) {
                ++idleCount;
            }
        }
        while (idleCount > kMaxIdleSharedIndexRings) {
            size_t oldestIdx = rings.size();
            UINT64 oldestSeq = (std::numeric_limits<UINT64>::max)();
            for (size_t i = 0u; i < rings.size(); ++i) {
                const auto& r = rings[i];
                if (r != chosen && IsExclusivelyIdle(r) && r->lastUsedSeq < oldestSeq) {
                    oldestSeq = r->lastUsedSeq;
                    oldestIdx = i;
                }
            }
            if (oldestIdx >= rings.size()) {
                break;
            }
            if (!detachRing(oldestIdx)) {
                break;
            }
            --idleCount;
        }

        outOffset = chosen->cursor;
        chosen->cursor += alignedSize;
        chosen->lastUsedSeq = ++useSeq;
        outRing = std::move(chosen);
        return true;
    }
};

HRESULT StageIndexBufferUploadImpl(
    ScarlettCommandList* self,
    const D3D12_INDEX_BUFFER_VIEW& view,
    pipeline_binding::ResolvedIndexBuffer& resolved,
    const UINT64* precomputedHash,
    uint64_t precomputedCpuVa)
{
    resolved = {};
    if (!self || !self->desktop || self->desktop->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return S_FALSE;
    }
    UINT indexSize = 0u;
    if (view.Format == DXGI_FORMAT_R16_UINT) {
        indexSize = 2u;
    } else if (view.Format == DXGI_FORMAT_R32_UINT) {
        indexSize = 4u;
    } else {
        return S_FALSE;
    }
    constexpr UINT kMaxStagedIndexBytes = 64u * 1024u * 1024u;
    constexpr auto kMaxPtr = (std::numeric_limits<UINT_PTR>::max)();
    if (!view.BufferLocation || !view.SizeInBytes || view.SizeInBytes > kMaxStagedIndexBytes ||
        (view.BufferLocation % indexSize) != 0u || (view.SizeInBytes % indexSize) != 0u ||
        view.BufferLocation > kMaxPtr ||
        view.SizeInBytes > kMaxPtr - static_cast<UINT_PTR>(view.BufferLocation)) {
        return S_FALSE;
    }

    UINT64 contentHash = 0ull;
    uint64_t cpuVa = 0ull;
    if (precomputedHash && precomputedCpuVa != 0ull) {
        contentHash = *precomputedHash;
        cpuVa = precomputedCpuVa;
    } else if (!ComputeFastFullContentHash64(view.BufferLocation, view.SizeInBytes, contentHash, &cpuVa)) {
        return S_FALSE;
    }
    const auto* srcHead = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(cpuVa));

    // Search back-to-front so the hottest dynamic IB hits on the first check.
    size_t matchingAddrIdx = self->stagedIndexSlices.size();
    for (size_t i = self->stagedIndexSlices.size(); i-- > 0u;) {
        const auto& slice = self->stagedIndexSlices[i];
        if (slice.titleAddress == view.BufferLocation && slice.sizeInBytes == view.SizeInBytes && slice.resource) {
            if (slice.edgeHash == contentHash) {
                resolved.titleAddress = view.BufferLocation;
                resolved.availableBytes = view.SizeInBytes;
                resolved.resource = slice.resource;
                resolved.resourceOffset = slice.offset;
                resolved.state = D3D12_RESOURCE_STATE_GENERIC_READ;
                return S_OK;
            }
            matchingAddrIdx = i;
            break;
        }
    }

    const auto recordStagedSlice = [&](UINT64 sliceOffset, const ComPtr<ID3D12Resource>& sliceRes) noexcept {
        if (matchingAddrIdx < self->stagedIndexSlices.size()) {
            auto& entry = self->stagedIndexSlices[matchingAddrIdx];
            entry.offset = sliceOffset;
            entry.edgeHash = contentHash;
            entry.resource = sliceRes;
            return;
        }
        try {
            if (self->stagedIndexSlices.size() >= kMaxStagedIndexSlices) {
                self->stagedIndexSlices.erase(self->stagedIndexSlices.begin());
            }
            self->stagedIndexSlices.push_back(ScarlettCommandList::StagedIndexSlice{
                view.BufferLocation, view.SizeInBytes, sliceOffset, contentHash, sliceRes});
        } catch (const std::bad_alloc&) {
            // Cache miss is harmless; the staged slice is still valid.
        } catch (const std::length_error&) {
        }
    };

    if (view.SizeInBytes <= kSharedIndexRingMaxSliceBytes) {
        ComPtr<ID3D12Device> fallbackDevice;
        ID3D12Device* devPtr = self->cachedDesktopDevice.Get();
        if (!devPtr && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fallbackDevice.GetAddressOf())))) {
            devPtr = fallbackDevice.Get();
        }
        if (devPtr) {
            const std::shared_ptr<const void> ownerShared = self->descriptors
                ? std::static_pointer_cast<const void>(self->descriptors)
                : std::static_pointer_cast<const void>(self->activePassShared);
            std::shared_ptr<SharedIndexUploadRing> ring;
            UINT64 ringOffset = 0u;
            if (SharedIndexUploadRingPool::Instance().TryReserve(
                    devPtr, ownerShared, view.SizeInBytes, ring, ringOffset)) {
                if (!pc_compat::detail::SehCopyCurrentProcessMemory(
                        ring->mapped + ringOffset, srcHead, view.SizeInBytes)) {
                    return S_FALSE;
                }
                ID3D12Resource* ringRaw = ring->buffer.Get();
                const bool alreadyRetained = std::any_of(
                    self->indexBufferUploads.begin(), self->indexBufferUploads.end(),
                    [ringRaw](const ComPtr<ID3D12Resource>& existing) {
                        return existing.Get() == ringRaw;
                    });
                if (!alreadyRetained) {
                    try {
                        // Insert at front so indexBufferUploads.back() remains reserved for
                        // any dedicated fallback chunk tracked by indexUploadCursor/Capacity.
                        self->indexBufferUploads.insert(self->indexBufferUploads.begin(), ring->buffer);
                    } catch (const std::bad_alloc&) {
                        return E_OUTOFMEMORY;
                    } catch (const std::length_error&) {
                        return E_OUTOFMEMORY;
                    }
                }
                recordStagedSlice(ringOffset, ring->buffer);
                resolved.titleAddress = view.BufferLocation;
                resolved.availableBytes = view.SizeInBytes;
                resolved.resource = ring->buffer;
                resolved.resourceOffset = ringOffset;
                resolved.state = D3D12_RESOURCE_STATE_GENERIC_READ;
                return S_OK;
            }
        }
    }

    UINT64 alignedOffset = (self->indexUploadCursor + 3ull) & ~3ull;
    if (self->indexBufferUploads.empty() || self->indexUploadCapacity == 0u ||
        alignedOffset > self->indexUploadCapacity ||
        view.SizeInBytes > self->indexUploadCapacity - alignedOffset) {
        ComPtr<ID3D12Device> device;
        HRESULT hr = self->desktop->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
        constexpr UINT64 kMinChunkBytes = 128ull * 1024ull;
        constexpr UINT64 kChunkAlign = 64ull * 1024ull;
        const UINT64 allocBytes = (std::max)(
            kMinChunkBytes,
            ((static_cast<UINT64>(view.SizeInBytes) + kChunkAlign - 1ull) / kChunkAlign) * kChunkAlign);
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = allocBytes;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1u, 0u};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> chunk;
        hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                             D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                             IID_PPV_ARGS(chunk.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
        try {
            self->indexBufferUploads.emplace_back(std::move(chunk));
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (const std::length_error&) {
            return E_OUTOFMEMORY;
        }
        self->indexUploadCursor = 0u;
        self->indexUploadCapacity = allocBytes;
        alignedOffset = 0u;
    }

    ID3D12Resource* chunk = self->indexBufferUploads.back().Get();
    void* mapped = nullptr;
    const D3D12_RANGE emptyRange{0u, 0u};
    const HRESULT mapHr = chunk->Map(0u, &emptyRange, &mapped);
    if (FAILED(mapHr)) {
        return mapHr;
    }
    if (!pc_compat::detail::SehCopyCurrentProcessMemory(
            static_cast<std::byte*>(mapped) + alignedOffset, srcHead, view.SizeInBytes)) {
        chunk->Unmap(0u, &emptyRange);
        return S_FALSE;
    }
    const D3D12_RANGE writtenRange{
        static_cast<SIZE_T>(alignedOffset),
        static_cast<SIZE_T>(alignedOffset + view.SizeInBytes)
    };
    chunk->Unmap(0u, &writtenRange);
    self->indexUploadCursor = alignedOffset + view.SizeInBytes;

    recordStagedSlice(alignedOffset, self->indexBufferUploads.back());

    resolved.titleAddress = view.BufferLocation;
    resolved.availableBytes = view.SizeInBytes;
    resolved.resource = self->indexBufferUploads.back();
    resolved.resourceOffset = alignedOffset;
    resolved.state = D3D12_RESOURCE_STATE_GENERIC_READ;
    return S_OK;
}

} // namespace

HRESULT ScarlettCommandList::StageIndexBufferUpload(const D3D12_INDEX_BUFFER_VIEW& view,
                                                    pipeline_binding::ResolvedIndexBuffer& resolved)
{
    return StageIndexBufferUploadImpl(this, view, resolved, nullptr, 0ull);
}

void STDMETHODCALLTYPE ScarlettCommandList::SetIndexBufferX(ScarlettCommandList* self, const D3D12_INDEX_BUFFER_VIEW* titleView)
{
    if (FAILED(self->recordingStatus)) {
        static std::atomic<UINT64> skippedCount{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(skippedCount, sample)) {
            pc_compat::Trace("[pc_compat] Scarlett graphics index 0x178 list=%p view=%p skipped -> 0x%08lX (sample=%llu)",
                             self, titleView, static_cast<DWORD>(self->recordingStatus),
                             static_cast<unsigned long long>(sample));
        }
        return;
    }

    D3D12_INDEX_BUFFER_VIEW view{};
    HRESULT hr = DXGI_ERROR_INVALID_CALL;
    if (!self->closed) {
        if (!self->desktop || self->desktop->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
            hr = E_INVALIDARG;
        } else {
            hr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
        }
        if (SUCCEEDED(hr)) {
            if (titleView && !pc_compat::detail::SehCopyCurrentProcessMemory(&view, titleView, sizeof(view))) {
                hr = E_INVALIDARG;
            } else {
                if (!titleView) {
                    self->vertexBufferStaging.ClearPendingIndexBuffer(/*markDirty=*/true);
                } else {
                    UINT indexSize = 0u;
                    switch (view.Format) {
                    case DXGI_FORMAT_R16_UINT: indexSize = 2u; break;
                    case DXGI_FORMAT_R32_UINT: indexSize = 4u; break;
                    default: hr = E_INVALIDARG; break;
                    }
                    if (SUCCEEDED(hr)) {
                        constexpr auto maxAddress = (std::numeric_limits<D3D12_GPU_VIRTUAL_ADDRESS>::max)();
                        if (!view.BufferLocation || !view.SizeInBytes ||
                            (view.BufferLocation % indexSize) != 0u ||
                            (view.SizeInBytes % indexSize) != 0u ||
                            view.SizeInBytes > maxAddress - view.BufferLocation) {
                            hr = E_INVALIDARG;
                        } else {
                            uint64_t umaCpuVa = 0ull;
                            const bool readableUma = pc_compat::uma_upload::FastIsUmaRangeReadableZeroExcept(
                                view.BufferLocation, view.SizeInBytes, &umaCpuVa);
                            bool resolved = readableUma;
                            if (!resolved && self->resourceRegistry) {
                                ComPtr<ID3D12Resource> regBuf;
                                resolved = SUCCEEDED(self->resourceRegistry->ResolveBuffer(
                                    view.BufferLocation, view.SizeInBytes, regBuf));
                            }
                            if (!resolved) {
                                hr = E_NOINTERFACE;
                            } else {
                                self->vertexBufferStaging.SetPendingIndexBuffer(view);
                            }
                        }
                    }
                }
            }
        }
    }
    if (FAILED(hr)) {
        self->RecordFailure("SetIndexBufferX", 0x178, _ReturnAddress(), hr, TraceArgValue(titleView),
                            view.BufferLocation, view.SizeInBytes);
        pc_compat::Trace("[pc_compat] Scarlett graphics index 0x178 list=%p view=%p address=0x%llX bytes=%u format=%u -> 0x%08lX",
                         self, titleView, static_cast<unsigned long long>(view.BufferLocation), view.SizeInBytes,
                         static_cast<UINT>(view.Format), static_cast<DWORD>(hr));
    } else {
        if (titleView) {
            self->lastStagedIbVa = view.BufferLocation;
            self->lastStagedIbBytes = view.SizeInBytes;
            // Preserve Format/SizeInBytes immediately for CPU geometry readers while leaving
            // BufferLocation == 0 until EnsureNativeIaBuffersStaged() materializes the UPLOAD view.
            self->lastNativeIbView = {};
            self->lastNativeIbView.SizeInBytes = view.SizeInBytes;
            self->lastNativeIbView.Format = view.Format;
        } else {
            self->lastStagedIbVa = 0;
            self->lastStagedIbBytes = 0;
            self->lastNativeIbView = {};
        }
        static std::atomic<UINT64> okCount{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(okCount, sample)) {
            pc_compat::Trace("[pc_compat] Scarlett graphics index 0x178 list=%p view=%p address=0x%llX bytes=%u format=%u staged=%u -> 0x%08lX (sample=%llu)",
                             self, titleView, static_cast<unsigned long long>(view.BufferLocation), view.SizeInBytes,
                             static_cast<UINT>(view.Format), 0u, static_cast<DWORD>(hr),
                             static_cast<unsigned long long>(sample));
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetVertexBuffersX(ScarlettCommandList* self, UINT first, UINT count,
                                                              const D3D12_VERTEX_BUFFER_VIEW* views)
{
    const bool validRange = first < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT &&
        count <= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - first;
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetVertexBuffersX", 0x180, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            first, count, TraceArgValue(views));
        return;
    }
    if (!validRange) {
        self->RecordFailure("SetVertexBuffersX", 0x180, _ReturnAddress(), E_INVALIDARG,
                            first, count, TraceArgValue(views));
        return;
    }
    if (!self->desktop || self->desktop->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        self->RecordFailure("SetVertexBuffersX", 0x180, _ReturnAddress(), E_INVALIDARG,
                            first, count, TraceArgValue(views));
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetVertexBuffersX", 0x180, _ReturnAddress(), streamHr,
                            first, count, TraceArgValue(views));
        return;
    }
    if (count == 0u || !views) {
        if (count > 0u) {
            self->vertexBufferStaging.ClearPendingVertexBuffers(first, count);
            for (UINT i = 0u; i < count; ++i) {
                const UINT slot = first + i;
                if (slot < ScarlettCommandList::kMaxTrackedClassicVbSlots) {
                    self->lastStagedVbViews[slot] = {};
                }
            }
            if (first == 0u) {
                self->lastStagedVbVa = 0;
                self->lastStagedVbBytes = 0;
                self->lastStagedVbStride = 0;
                self->lastNativeVbView = {};
            }
        }
        return;
    }
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> titleSnapshot{};
    const SIZE_T expectedBytes = static_cast<SIZE_T>(count) * sizeof(D3D12_VERTEX_BUFFER_VIEW);
    if (!pc_compat::detail::SehCopyCurrentProcessMemory(titleSnapshot.data(), views, expectedBytes)) {
        self->RecordFailure("SetVertexBuffersX", 0x180, _ReturnAddress(), E_INVALIDARG,
                            first, count, TraceArgValue(views));
        return;
    }
    self->vertexBufferStaging.SetPendingVertexBuffers(first, count, titleSnapshot.data());
    for (UINT i = 0u; i < count; ++i) {
        const UINT slot = first + i;
        if (slot < ScarlettCommandList::kMaxTrackedClassicVbSlots) {
            self->lastStagedVbViews[slot] = titleSnapshot[i];
        }
    }
    const D3D12_VERTEX_BUFFER_VIEW& firstView = titleSnapshot[0];
    if (first == 0u) {
        self->lastStagedVbVa = firstView.BufferLocation;
        self->lastStagedVbBytes = firstView.SizeInBytes;
        self->lastStagedVbStride = firstView.StrideInBytes;
        self->lastNativeVbView = {};
    }
    if (pc_compat::TraceEnabled()) {
        static std::atomic<UINT64> vbMockCount{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(vbMockCount, sample)) {
            pc_compat::Trace("[pc_compat] Scarlett graphics vertex 0x180 list=%p pso=%p first=%u count=%u "
                             "va=0x%llX bytes=%u stride=%u staged=%u reused=%u -> 0x00000000 (sample=%llu)",
                             self, self->graphicsPipelineIdentity, first, count,
                             static_cast<unsigned long long>(firstView.BufferLocation),
                             firstView.SizeInBytes, firstView.StrideInBytes,
                             0u, 0u,
                             static_cast<unsigned long long>(sample));
        }
    }
}

void EnsureNativeIaBuffersStaged(ScarlettCommandList* self) noexcept
{
    if (!self || self->closed || FAILED(self->recordingStatus) || !self->desktop) {
        return;
    }
    auto& staging = self->vertexBufferStaging;
    const bool hasActiveBoundIb =
        staging.hasPendingIb && !staging.pendingIbUnbindRequested &&
        staging.pendingTitleIbView.BufferLocation != 0ull &&
        staging.pendingTitleIbView.SizeInBytes != 0u;
    if (!staging.HasPendingIaChanges() && !hasActiveBoundIb) {
        return;
    }
    if (self->desktop->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return;
    }

    try {
        const uint32_t vbDirty = staging.pendingVbDirtyMask;
        if (vbDirty != 0u) {
            const uint32_t vbValid = staging.pendingVbValidMask;
            UINT slot = 0u;
            while (slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
                const uint32_t bit = 1u << slot;
                if ((vbDirty & bit) == 0u) {
                    ++slot;
                    continue;
                }
                const bool isBound = (vbValid & bit) != 0u;
                const UINT runStart = slot;
                UINT runCount = 1u;
                while (runStart + runCount < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) {
                    const uint32_t nextBit = 1u << (runStart + runCount);
                    if ((vbDirty & nextBit) == 0u || ((vbValid & nextBit) != 0u) != isBound) {
                        break;
                    }
                    ++runCount;
                }
                if (!isBound) {
                    self->desktop->IASetVertexBuffers(runStart, runCount, nullptr);
                    if (runStart == 0u) {
                        self->lastNativeVbView = {};
                    }
                } else {
                    D3D12_VERTEX_BUFFER_VIEW firstNativeView{};
                    bool staged = false;
                    const HRESULT hr = staging.RecordVertexBuffers(
                        self->desktop.Get(), runStart, runCount,
                        &staging.pendingTitleVbViews[runStart],
                        /*allowUnmappedMockFallback=*/true,
                        nullptr, &staged, nullptr, &firstNativeView);
                    if (hr == S_FALSE && runCount > 1u) {
                        // One or more slots in a multi-slot run were unmapped; stage each
                        // slot individually so valid slots (especially slot 0) still bind.
                        for (UINT i = 0u; i < runCount; ++i) {
                            const UINT s = runStart + i;
                            D3D12_VERTEX_BUFFER_VIEW slotNative{};
                            bool slotStaged = false;
                            const HRESULT slotHr = staging.RecordVertexBuffers(
                                self->desktop.Get(), s, 1u,
                                &staging.pendingTitleVbViews[s],
                                /*allowUnmappedMockFallback=*/true,
                                nullptr, &slotStaged, nullptr, &slotNative);
                            if (s == 0u) {
                                self->lastNativeVbView =
                                    (slotHr == S_OK && slotStaged && slotNative.BufferLocation != 0u)
                                        ? slotNative
                                        : D3D12_VERTEX_BUFFER_VIEW{};
                            }
                        }
                    } else if (runStart == 0u) {
                        self->lastNativeVbView =
                            (hr == S_OK && staged && firstNativeView.BufferLocation != 0u)
                                ? firstNativeView
                                : D3D12_VERTEX_BUFFER_VIEW{};
                    }
                }
                slot = runStart + runCount;
            }
            staging.pendingVbDirtyMask = 0u;
        }

        if (staging.pendingIbDirty) {
            if (staging.pendingIbUnbindRequested || !staging.hasPendingIb) {
                static_cast<void>(pipeline_binding::RecordIndexBuffer(
                    self->desktop.Get(), nullptr, nullptr, self->indexBufferUploads));
                self->lastNativeIbView = {};
            } else {
                const D3D12_INDEX_BUFFER_VIEW view = staging.pendingTitleIbView;
                pipeline_binding::ResolvedIndexBuffer resolved{};
                const HRESULT stageHr = StageIndexBufferUploadImpl(self, view, resolved, nullptr, 0ull);
                if (stageHr == S_OK && resolved.resource) {
                    const HRESULT recHr = pipeline_binding::RecordIndexBuffer(
                        self->desktop.Get(), &view, &resolved, self->indexBufferUploads);
                    if (SUCCEEDED(recHr)) {
                        D3D12_INDEX_BUFFER_VIEW nativeIbSnapshot{};
                        nativeIbSnapshot.BufferLocation =
                            resolved.resource->GetGPUVirtualAddress() + resolved.resourceOffset;
                        nativeIbSnapshot.SizeInBytes = view.SizeInBytes;
                        nativeIbSnapshot.Format = view.Format;
                        self->lastNativeIbView = nativeIbSnapshot;
                    } else {
                        self->lastNativeIbView = {};
                        self->lastNativeIbView.SizeInBytes = view.SizeInBytes;
                        self->lastNativeIbView.Format = view.Format;
                    }
                } else {
                    self->lastNativeIbView = {};
                    self->lastNativeIbView.SizeInBytes = view.SizeInBytes;
                    self->lastNativeIbView.Format = view.Format;
                }
            }
            staging.pendingIbDirty = false;
            staging.pendingIbUnbindRequested = false;
        } else if (hasActiveBoundIb) {
            // Re-validate dynamic UMA-written index buffers even when SetIndexBufferX was not
            // re-called between draws (e.g. Scaleform writing new indices into a shared 393 KiB IB).
            const D3D12_INDEX_BUFFER_VIEW view = staging.pendingTitleIbView;
            UINT64 liveHash = 0ull;
            uint64_t liveCpuVa = 0ull;
            if (ComputeFastFullContentHash64(view.BufferLocation, view.SizeInBytes, liveHash, &liveCpuVa)) {
                bool alreadyUpToDate = false;
                for (size_t i = self->stagedIndexSlices.size(); i-- > 0u;) {
                    const auto& slice = self->stagedIndexSlices[i];
                    if (slice.titleAddress == view.BufferLocation && slice.sizeInBytes == view.SizeInBytes &&
                        slice.resource) {
                        if (slice.edgeHash == liveHash &&
                            self->lastNativeIbView.BufferLocation ==
                                slice.resource->GetGPUVirtualAddress() + slice.offset) {
                            alreadyUpToDate = true;
                        }
                        break;
                    }
                }
                if (!alreadyUpToDate) {
                    pipeline_binding::ResolvedIndexBuffer resolved{};
                    const HRESULT stageHr =
                        StageIndexBufferUploadImpl(self, view, resolved, &liveHash, liveCpuVa);
                    if (stageHr == S_OK && resolved.resource) {
                        const HRESULT recHr = pipeline_binding::RecordIndexBuffer(
                            self->desktop.Get(), &view, &resolved, self->indexBufferUploads);
                        if (SUCCEEDED(recHr)) {
                            D3D12_INDEX_BUFFER_VIEW nativeIbSnapshot{};
                            nativeIbSnapshot.BufferLocation =
                                resolved.resource->GetGPUVirtualAddress() + resolved.resourceOffset;
                            nativeIbSnapshot.SizeInBytes = view.SizeInBytes;
                            nativeIbSnapshot.Format = view.Format;
                            self->lastNativeIbView = nativeIbSnapshot;
                        }
                    }
                }
            }
        }
    } catch (...) {
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetPrimitiveTopologyX(ScarlettCommandList* self, UINT topology)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    // Scarlett D3D topology values include RECTLIST and two QUADLIST encodings.
    constexpr UINT firstPatch = D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST;
    constexpr UINT lastPatch = D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST;
    constexpr UINT kScarlettTriangleFanTopology = 6u;
    constexpr UINT kScarlettRectListTopology = 17u;
    constexpr UINT kScarlettLineLoopTopology = 18u;
    constexpr UINT kScarlettQuadListTopology19 = 19u;
    constexpr UINT kScarlettQuadStripTopology = 20u;
    constexpr UINT kScarlettQuadListTopology32 = 32u;
    const bool desktopSupported = (topology >= D3D_PRIMITIVE_TOPOLOGY_POINTLIST &&
                                   topology <= D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP) ||
                                  (topology >= D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ &&
                                   topology <= D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ) ||
                                  (topology >= firstPatch && topology <= lastPatch);
    const bool isEmulatedConsoleTopology = (topology == kScarlettTriangleFanTopology ||
                                            topology == kScarlettLineLoopTopology ||
                                            topology == kScarlettQuadStripTopology);
    const bool isConsolePoly = (topology == kScarlettRectListTopology ||
                                topology == kScarlettQuadListTopology19 ||
                                topology == kScarlettQuadListTopology32);
    const bool mockConsolePoly = isEmulatedConsoleTopology || isConsolePoly;
    if ((!desktopSupported && !mockConsolePoly) || self->closed ||
        self->desktop->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        self->RecordFailure("SetPrimitiveTopologyX", 0xA0, _ReturnAddress(), E_INVALIDARG,
                            topology, self->closed ? 1u : 0u, 1u);
        return;
    }
    self->topology = static_cast<D3D_PRIMITIVE_TOPOLOGY>(topology);
    if (mockConsolePoly) {
        // Keep desktop D3D12 Debug Layer valid while preserving the exact
        // Xbox enum in self->topology so console topology expansion stays exact.
        const D3D_PRIMITIVE_TOPOLOGY desktopFallbackTopology =
            (topology == kScarlettLineLoopTopology)
                ? D3D_PRIMITIVE_TOPOLOGY_LINESTRIP
                : ((topology == kScarlettQuadStripTopology)
                       ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP
                       : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        self->desktop->IASetPrimitiveTopology(desktopFallbackTopology);
        static std::atomic<UINT> consolePolyTraceCount{0};
        const UINT sample = consolePolyTraceCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (sample <= 4u) {
            pc_compat::Trace("[pc_compat] Scarlett topology 0xA0 mock CONSOLE_POLY(%u)->TRIANGLELIST list=%p "
                             "pso=%p (sample %u/4)",
                             topology, self, self->graphicsPipelineIdentity, sample);
        }
        return;
    }
    self->desktop->IASetPrimitiveTopology(self->topology);
}

} // namespace pc_compat::d3d12_internal
