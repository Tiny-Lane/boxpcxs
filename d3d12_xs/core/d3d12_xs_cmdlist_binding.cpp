#include "binding/binding_internal.h"
#include "binding/compute_pso_demand.h"
#include "../translated/compute_resource_access.h"
#include "uma/uma_buffer_refresh.h"
#include "../memory/scarlett_translated_page_directory.h"
#include "../translated/translated_ambient_pass.h"

#include <bit>
#include <shared_mutex>

namespace pc_compat::d3d12_internal {

namespace binding_detail {

void SetActiveComputeRefreshList(ScarlettCommandList* list, UINT64 listGeneration) noexcept;
void RefreshComputeTableUmaBuffersSmart(
    const UmaBufferRefreshContext& ctx,
    const ScarlettCommandList* list,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount) noexcept;
} // namespace binding_detail

using namespace binding_detail;

namespace {

struct ScopedActiveComputeRefreshList {
    ScopedActiveComputeRefreshList(ScarlettCommandList* list, UINT64 gen) noexcept
    {
        SetActiveComputeRefreshList(list, gen);
    }
    ~ScopedActiveComputeRefreshList() noexcept
    {
        SetActiveComputeRefreshList(nullptr, 0ull);
    }
};

struct ScopedFallbackComputeUavShadowSync {
    struct SyncedEntry {
        pc_compat::ScarlettDescriptorBridge::UavShadowEntry entry{};
        bool isBufferShadow = false;
    };

    ScarlettCommandList* list = nullptr;
    const pc_compat::ScarlettDescriptorBridge* descriptors = nullptr;
    ScopedFallbackComputeUavShadowSync* prev = nullptr;
    std::array<SyncedEntry, 16u> synced{};
    UINT syncedCount = 0u;
    bool finished = false;

    static thread_local ScopedFallbackComputeUavShadowSync* s_current;
    static thread_local std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry> s_scratch;

    ScopedFallbackComputeUavShadowSync(
        ScarlettCommandList* inList,
        const pc_compat::ScarlettDescriptorBridge* inDescriptors) noexcept
        : list(inList)
        , descriptors(inDescriptors)
        , prev(s_current)
    {
        s_current = this;
    }

    ~ScopedFallbackComputeUavShadowSync() noexcept
    {
        if (!finished && syncedCount > 0u) {
            Finish(false);
        }
        s_current = prev;
    }

    void CollectAndPreSync(
        const pc_compat::ScarlettDescriptorBridge* bridge,
        UINT64 titleHandle,
        UINT tableCount) noexcept
    {
        if (!list || !list->desktop || !bridge || titleHandle == 0ull || tableCount == 0u) {
            return;
        }
        const UINT found = bridge->CollectUavShadowsForGpuRange(
            D3D12_GPU_DESCRIPTOR_HANDLE{titleHandle}, tableCount, s_scratch);
        if (found == 0u) {
            return;
        }
        ID3D12GraphicsCommandList* const desktop = list->desktop.Get();
        const bool isComputeList = (desktop->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE);
        for (const auto& entry : s_scratch) {
            ID3D12Resource* const shadowRes = entry.shadowResource.Get();
            ID3D12Resource* const srcRes = entry.sourceNativeResource.Get();
            if (!shadowRes || !srcRes || shadowRes == srcRes) {
                continue;
            }
            if (isComputeList) {
                if (entry.isDepthStencil) {
                    // Depth-stencil texture copies/transitions are invalid on COMPUTE queues.
                    continue;
                }
                const D3D12_RESOURCE_DESC srcDesc = srcRes->GetDesc();
                if ((srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
                    srcDesc.SampleDesc.Count > 1u) {
                    continue;
                }
            }
            bool dup = false;
            for (UINT k = 0u; k < syncedCount; ++k) {
                const auto& p = synced[k].entry;
                if (pc_compat::scarlett_compute::IsSameComputeShadowCopy(p, entry)) {
                    dup = true;
                    break;
                }
            }
            if (dup || syncedCount >= synced.size()) {
                continue;
            }
            const bool isBufShadow =
                (shadowRes->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
            const bool transitionBufToUav = isBufShadow && !entry.readOnly;
            if (pc_compat::scarlett_compute::RecordComputeShadowCopy(
                    *bridge, desktop, entry, list->computeRecording.UmaPoolStateBeforeCopy(srcRes),
                    true, list->transferResources)) {
                synced[syncedCount++] = SyncedEntry{entry, transitionBufToUav};
            }
        }
        s_scratch.clear();
    }

    void Finish(bool recordedNative) noexcept
    {
        finished = true;
        if (syncedCount == 0u || !list || !list->desktop || !descriptors) {
            syncedCount = 0u;
            return;
        }
        ID3D12GraphicsCommandList* const desktop = list->desktop.Get();
        bool anyClobbered = false;
        std::array<D3D12_RESOURCE_BARRIER, 32u> restores{};
        UINT restoreCount = 0u;
        for (UINT k = 0u; k < syncedCount; ++k) {
            const auto& item = synced[k];
            if (recordedNative && !item.entry.readOnly) {
                if (item.entry.isDepthStencil && desktop->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
                    pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop);
                }
                auto* const source = item.entry.sourceNativeResource.Get();
                if (pc_compat::scarlett_compute::RecordComputeShadowCopy(
                        *descriptors, desktop, item.entry, list->computeRecording.UmaPoolStateBeforeCopy(source),
                        false, list->transferResources, &anyClobbered)) {
                    pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(source);
                    continue;
                }
            }
            if (item.isBufferShadow) {
                auto& b = restores[restoreCount++];
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition = {
                    item.entry.shadowResource.Get(),
                    D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_COMMON};
            }
        }
        if (restoreCount > 0u) {
            desktop->ResourceBarrier(restoreCount, restores.data());
        }
        if (anyClobbered) {
            list->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
        }
        syncedCount = 0u;
    }
};
thread_local ScopedFallbackComputeUavShadowSync* ScopedFallbackComputeUavShadowSync::s_current = nullptr;
thread_local std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry>
    ScopedFallbackComputeUavShadowSync::s_scratch{};

constexpr UINT64 kSharedIndexRingBytes = 8ull * 1024ull * 1024ull;
constexpr UINT64 kSharedIndexRingMaxSliceBytes = 2ull * 1024ull * 1024ull;
constexpr UINT64 kSharedIndexRingAlign = 16ull;
constexpr size_t kMaxIdleSharedIndexRings = 4u;
constexpr size_t kMaxStagedIndexSlices = 128u;

void RefreshComputeTableUmaBuffersTrampoline(
    void* context,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount) noexcept
{
    const auto* refreshCtx = static_cast<const UmaBufferRefreshContext*>(context);
    if (!refreshCtx) {
        return;
    }
    if (refreshCtx->resourceRegistry) {
        const auto* list = static_cast<const ScarlettCommandList*>(refreshCtx->listKey);
        RefreshComputeTableUmaBuffersSmart(*refreshCtx, list, descriptors, titleHandle, tableCount);
    }
    if (ScopedFallbackComputeUavShadowSync::s_current && descriptors) {
        ScopedFallbackComputeUavShadowSync::s_current->CollectAndPreSync(
            descriptors, titleHandle, tableCount);
    }
}

void NotifyComputeUmaGpuBufferCopyForIndirectClamp(
    const void* listKey, ID3D12Resource* dstBuffer) noexcept
{
    if (listKey && dstBuffer) {
        const_cast<ScarlettCommandList*>(static_cast<const ScarlettCommandList*>(listKey))
            ->NotifyIndirectClampBarrierOrWrite(dstBuffer);
    }
}

bool ResolveComputeTableViewTitleVaTrampoline(
    void* context,
    UINT64 titleHandle,
    UINT32 dwordOffset,
    UINT64& outTitleVa) noexcept
{
    return ResolveTableViewTitleVaFromHandle(
        static_cast<const ScarlettCommandList*>(context), titleHandle, dwordOffset, outTitleVa);
}

ULONG ProbeComRefCount(ID3D12Resource* resource) noexcept
{
    if (!resource) {
        return 0u;
    }
    const ULONG refsAfterAdd = resource->AddRef();
    resource->Release();
    return (refsAfterAdd > 0u) ? (refsAfterAdd - 1u) : 0u;
}

__declspec(noinline) bool HashUmaBytesFast64Guarded(
    const std::byte* src, size_t bytes, UINT64& outHash) noexcept
{
    constexpr UINT64 kP1 = 0x9E3779B185EBCA87ull;
    constexpr UINT64 kP2 = 0xC2B2AE3D27D4EB4Full;
    constexpr UINT64 kP3 = 0x165667B19E3779F9ull;
    constexpr UINT64 kP4 = 0x85EBCA77C2B2AE63ull;
    __try {
        UINT64 h0 = kP1 ^ static_cast<UINT64>(bytes);
        UINT64 h1 = kP2;
        UINT64 h2 = kP3;
        UINT64 h3 = kP4;
        size_t off = 0u;
        while (bytes - off >= 32u) {
            UINT64 v0 = 0ull;
            UINT64 v1 = 0ull;
            UINT64 v2 = 0ull;
            UINT64 v3 = 0ull;
            std::memcpy(&v0, src + off, 8u);
            std::memcpy(&v1, src + off + 8u, 8u);
            std::memcpy(&v2, src + off + 16u, 8u);
            std::memcpy(&v3, src + off + 24u, 8u);
            const UINT64 x0 = h0 ^ (v0 * kP2);
            const UINT64 x1 = h1 ^ (v1 * kP3);
            const UINT64 x2 = h2 ^ (v2 * kP4);
            const UINT64 x3 = h3 ^ (v3 * kP1);
            h0 = ((x0 << 31u) | (x0 >> 33u)) * kP1;
            h1 = ((x1 << 29u) | (x1 >> 35u)) * kP2;
            h2 = ((x2 << 27u) | (x2 >> 37u)) * kP3;
            h3 = ((x3 << 25u) | (x3 >> 39u)) * kP4;
            off += 32u;
        }
        while (bytes - off >= 8u) {
            UINT64 v = 0ull;
            std::memcpy(&v, src + off, 8u);
            const UINT64 x = h0 ^ (v * kP2);
            h0 = ((x << 31u) | (x >> 33u)) * kP1;
            off += 8u;
        }
        if (off < bytes) {
            UINT64 tail = 0ull;
            std::memcpy(&tail, src + off, bytes - off);
            const UINT64 x = h1 ^ (tail * kP3);
            h1 = ((x << 29u) | (x >> 35u)) * kP2;
        }
        UINT64 h = (h0 ^ ((h1 << 13u) | (h1 >> 51u))) +
                   (h2 ^ ((h3 << 19u) | (h3 >> 45u))) +
                   static_cast<UINT64>(bytes) * kP1;
        h ^= h >> 30u;
        h *= 0xBF58476D1CE4E5B9ull;
        h ^= h >> 27u;
        h *= 0x94D049BB133111EBull;
        h ^= h >> 31u;
        outHash = (h == 0ull) ? 1ull : h;
        return true;
    } __except (pc_compat::uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        return false;
    }
}

bool ComputeFastFullContentHash64(
    UINT64 titleVa, size_t bytes, UINT64& outHash, uint64_t* outCpuVa = nullptr) noexcept
{
    outHash = 0ull;
    if (outCpuVa) {
        *outCpuVa = 0ull;
    }
    if (titleVa == 0ull || bytes == 0u) {
        return false;
    }
    uint64_t cpuVa = 0ull;
    if (!pc_compat::uma_upload::FastIsUmaRangeReadableZeroExcept(titleVa, bytes, &cpuVa) ||
        cpuVa == 0ull) {
        return false;
    }
    const auto* src = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(cpuVa));
    if (!HashUmaBytesFast64Guarded(src, bytes, outHash)) {
        pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(titleVa);
        if (cpuVa != titleVa) {
            pc_compat::uma_upload_detail::InvalidateUmaIntervalCacheSlot(cpuVa);
        }
        outHash = 0ull;
        return false;
    }
    if (outCpuVa) {
        *outCpuVa = cpuVa;
    }
    return true;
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

struct OptTranslatedComputeExec {
    bool isIndirect = false;
    UINT groupsX = 0u;
    UINT groupsY = 0u;
    UINT groupsZ = 0u;
    UINT dispatchFlags = 0u;
    ID3D12CommandSignature* cmdSig = nullptr;
    UINT maxCount = 0u;
    ID3D12Resource* argBuffer = nullptr;
    UINT64 argOffset = 0ull;
    ID3D12Resource* countBuffer = nullptr;
    UINT64 countOffset = 0ull;
};

struct OptTrackedCbvSlice {
    UINT64 titleAddr = 0ull;
    UINT bytes = 0u;
};

struct OptComputeTableScan {
    bool valid = false;
    bool hasAnyToken = false;
    bool hasCbvToken = false;
    bool hasUavToken = false;
    bool hasSrvOrLazySrvToken = false;
    bool hasLazyToken = false;
    bool hasPendingRawToken = false;
    bool hasDeferredUmaTexToken = false;
    bool hasNonTokenNonZero = false;
    bool cbvPayloadsHashed = false;
    bool cacheable = false;
    bool uavSlotsOverflow = false;
    bool srvTokensOverflow = false;
    bool earlyStopped = false;
    UINT scannedCount = 0u;
    UINT populatedEnd = 0u;
    UINT uavSlotCount = 0u;
    UINT srvTokenCount = 0u;
    UINT cbvSliceCount = 0u;
    UINT umaSrv64Count = 0u;
    UINT umaSrv128Count = 0u;
    UINT umaSrvLastSlot64 = 0u;
    UINT umaSrvLastSlot128 = 0u;
    uint64_t tokenDigestLo = 0ull;
    uint64_t tokenDigestHi = 0ull;
    uint64_t populatedDigestLo = 0ull;
    uint64_t populatedDigestHi = 0ull;
    uint64_t nonCbvPopulatedDigestLo = 0ull;
    uint64_t nonCbvPopulatedDigestHi = 0ull;
    uint64_t prefix64Lo = 0ull;
    uint64_t prefix64Hi = 0ull;
    uint64_t umaSrv64DigestLo = 0ull;
    uint64_t umaSrv64DigestHi = 0ull;
    uint64_t umaSrv128DigestLo = 0ull;
    uint64_t umaSrv128DigestHi = 0ull;
    uint64_t cbvDigestLo = 0ull;
    uint64_t cbvDigestHi = 0ull;
    std::array<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken, 8u> uavTokens{};
    std::array<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken, 64u> srvTokens{};
    std::array<OptTrackedCbvSlice, 16u> cbvSlices{};
};

bool CopyOptTableBytesFast(void* dst, const void* src, SIZE_T bytes) noexcept
{
    if (bytes == 0u) {
        return true;
    }
    if (!dst || !src) {
        return false;
    }
    const UINT64 srcAddr = static_cast<UINT64>(reinterpret_cast<uintptr_t>(src));
    uint64_t cpuVa = 0ull;
    if (pc_compat::uma_upload::FastIsUmaRangeReadableZeroExcept(srcAddr, bytes, &cpuVa) &&
        cpuVa != 0ull) {
        std::memcpy(dst, reinterpret_cast<const void*>(static_cast<uintptr_t>(cpuVa)), bytes);
        return true;
    }
    return pc_compat::detail::SehCopyCurrentProcessMemory(dst, src, bytes);
}

bool HashOptCbvSlices(
    const OptTrackedCbvSlice* slices,
    UINT count,
    uint64_t& outLo,
    uint64_t& outHi) noexcept
{
    uint64_t h0 = 0x9E3779B185EBCA87ull ^ static_cast<uint64_t>(count);
    uint64_t h1 = 0xC2B2AE3D27D4EB4Full;
    for (UINT i = 0u; i < count; ++i) {
        UINT64 sliceHash = 0ull;
        if (!ComputeFastFullContentHash64(slices[i].titleAddr, slices[i].bytes, sliceHash)) {
            outLo = 0ull;
            outHi = 0ull;
            return false;
        }
        h0 ^= sliceHash + 0x9E3779B97F4A7C15ull + (h0 << 6u) + (h0 >> 2u);
        h1 ^= (sliceHash ^ slices[i].titleAddr ^ static_cast<uint64_t>(slices[i].bytes)) * 0x100000001B3ull;
    }
    outLo = h0;
    outHi = h1;
    return true;
}

void HashOptTokenStep(const uint64_t q[4], uint64_t& h0, uint64_t& h1) noexcept
{
    if ((q[0] | q[1] | q[2] | q[3]) == 0ull) {
        h0 *= 0x100000001B3ull;
        h1 ^= 0x9E3779B97F4A7C15ull + (h1 << 6u) + (h1 >> 2u);
        return;
    }
    for (size_t k = 0u; k < 4u; ++k) {
        h0 ^= q[k];
        h0 *= 0x100000001B3ull;
        h1 ^= q[k] + 0x9E3779B97F4A7C15ull + (h1 << 6u) + (h1 >> 2u);
    }
}

void FinalizeOptTokenDigest(
    uint64_t h0, uint64_t h1, UINT count, uint64_t& outLo, uint64_t& outHi) noexcept
{
    outLo = h0 ^ (static_cast<uint64_t>(count) * 0x9E3779B185EBCA87ull);
    outHi = h1 ^ (static_cast<uint64_t>(count) * 0xC2B2AE3D27D4EB4Full);
}

bool HashOptTableTokenPrefix(
    UINT64 titleHandle,
    UINT count,
    uint64_t& outLo,
    uint64_t& outHi) noexcept
{
    outLo = 0ull;
    outHi = 0ull;
    if (titleHandle < 0x10000ull || count == 0u || count > 256u) {
        return false;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    constexpr size_t kQwordsPerToken = sizeof(Bridge::CpuMirrorToken) / sizeof(uint64_t);
    Bridge::CpuMirrorToken buf[256u];
    const SIZE_T byteCount = static_cast<SIZE_T>(count) * sizeof(Bridge::CpuMirrorToken);
    if (!CopyOptTableBytesFast(buf, reinterpret_cast<const void*>(static_cast<UINT_PTR>(titleHandle)), byteCount)) {
        return false;
    }
    uint64_t h0 = 0xCBF29CE484222325ull;
    uint64_t h1 = 0x9E3779B97F4A7C15ull ^ titleHandle;
    for (UINT i = 0u; i < count; ++i) {
        uint64_t q[kQwordsPerToken];
        std::memcpy(q, &buf[i], sizeof(q));
        HashOptTokenStep(q, h0, h1);
    }
    FinalizeOptTokenDigest(h0, h1, count, outLo, outHi);
    return true;
}

OptComputeTableScan ScanOptComputeTableTokens(
    UINT64 titleHandle,
    UINT tableCount,
    bool allowZeroRunEarlyStop) noexcept
{
    OptComputeTableScan res{};
    if (titleHandle < 0x10000ull || tableCount == 0u || tableCount > 4096u) {
        return res;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    constexpr UINT kChunkTokens = 256u;
    constexpr UINT kMaxTrackedCbvSlots = 16u;
    constexpr UINT kMaxTotalCbvHashBytes = 65536u;
    constexpr size_t kQwordsPerToken = sizeof(Bridge::CpuMirrorToken) / sizeof(uint64_t);
    Bridge::CpuMirrorToken chunk[kChunkTokens];
    const auto* const srcBase = reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle));

    uint64_t h0 = 0xCBF29CE484222325ull;
    uint64_t h1 = 0x9E3779B97F4A7C15ull ^ titleHandle;
    uint64_t nonCbvH0 = 0xCBF29CE484222325ull;
    uint64_t nonCbvH1 = 0x9E3779B97F4A7C15ull ^ titleHandle;
    uint64_t srv64H0 = 0xCBF29CE484222325ull;
    uint64_t srv64H1 = 0x9E3779B97F4A7C15ull;
    uint64_t srv128H0 = 0xCBF29CE484222325ull;
    uint64_t srv128H1 = 0x9E3779B97F4A7C15ull;
    UINT totalCbvBytes = 0u;
    bool cbvHashEligible = true;
    UINT zeroRun = 0u;
    UINT scanned = 0u;

    for (UINT offset = 0u; offset < tableCount; offset += kChunkTokens) {
        const UINT chunkCount = (std::min)(kChunkTokens, tableCount - offset);
        const SIZE_T byteCount = static_cast<SIZE_T>(chunkCount) * sizeof(Bridge::CpuMirrorToken);
        if (!CopyOptTableBytesFast(
                chunk, srcBase + static_cast<SIZE_T>(offset) * sizeof(Bridge::CpuMirrorToken), byteCount)) {
            return OptComputeTableScan{};
        }
        bool stopped = false;
        for (UINT i = 0u; i < chunkCount; ++i) {
            const auto& tok = chunk[i];
            const UINT slotIdx = offset + i;
            uint64_t q[kQwordsPerToken];
            std::memcpy(q, &tok, sizeof(q));
            const uint64_t anyBits = q[0] | q[1] | q[2] | q[3];
            HashOptTokenStep(q, h0, h1);
            if (slotIdx + 1u == 64u) {
                FinalizeOptTokenDigest(h0, h1, 64u, res.prefix64Lo, res.prefix64Hi);
            }
            if (anyBits == 0ull) {
                HashOptTokenStep(q, nonCbvH0, nonCbvH1);
                ++zeroRun;
                scanned = slotIdx + 1u;
                if (allowZeroRunEarlyStop && tableCount > 256u && scanned >= 256u && zeroRun >= 256u) {
                    res.earlyStopped = true;
                    stopped = true;
                    break;
                }
                continue;
            }
            zeroRun = 0u;
            scanned = slotIdx + 1u;
            res.populatedEnd = scanned;
            FinalizeOptTokenDigest(h0, h1, res.populatedEnd, res.populatedDigestLo, res.populatedDigestHi);
            const bool isCbvSlot =
                (tok.magic == Bridge::kCpuMirrorTokenMagic) &&
                (static_cast<uint8_t>(tok.kindAndGen & 0xFu) == Bridge::kCpuMirrorKindCbv);
            if (isCbvSlot) {
                const uint64_t cbvTag[4] = {0x434256534C4F5431ull, static_cast<uint64_t>(slotIdx), 0ull, 0ull};
                HashOptTokenStep(cbvTag, nonCbvH0, nonCbvH1);
            } else {
                HashOptTokenStep(q, nonCbvH0, nonCbvH1);
            }
            FinalizeOptTokenDigest(
                nonCbvH0, nonCbvH1, res.populatedEnd, res.nonCbvPopulatedDigestLo, res.nonCbvPopulatedDigestHi);
            if (tok.magic == Bridge::kCpuMirrorTokenMagic) {
                const uint8_t kind = static_cast<uint8_t>(tok.kindAndGen & 0xFu);
                res.hasAnyToken = true;
                if (Bridge::IsPendingRawToken(tok)) {
                    res.hasPendingRawToken = true;
                }
                if (kind == Bridge::kCpuMirrorKindLazySrv ||
                    kind == Bridge::kCpuMirrorKindLazyUav) {
                    res.hasLazyToken = true;
                }
                if (kind == Bridge::kCpuMirrorKindCbv && tok.cbv.titleAddr != 0ull) {
                    res.hasCbvToken = true;
                    if (cbvHashEligible) {
                        const UINT cbvBytes = (tok.cbv.titleSize != 0u)
                            ? tok.cbv.titleSize
                            : tok.cbv.alignedSize;
                        if (cbvBytes == 0u) {
                            // Empty CBV carries no payload bytes to hash.
                        } else if (res.cbvSliceCount < kMaxTrackedCbvSlots &&
                            cbvBytes <= 16384u &&
                            totalCbvBytes + cbvBytes <= kMaxTotalCbvHashBytes) {
                            res.cbvSlices[res.cbvSliceCount++] = OptTrackedCbvSlice{tok.cbv.titleAddr, cbvBytes};
                            totalCbvBytes += cbvBytes;
                        } else {
                            cbvHashEligible = false;
                        }
                    }
                } else if (kind == Bridge::kCpuMirrorKindUav || kind == Bridge::kCpuMirrorKindLazyUav) {
                    res.hasUavToken = true;
                    if (res.uavSlotCount < res.uavTokens.size()) {
                        res.uavTokens[res.uavSlotCount++] = tok;
                    } else {
                        res.uavSlotsOverflow = true;
                    }
                } else if (kind == Bridge::kCpuMirrorKindSrv || kind == Bridge::kCpuMirrorKindLazySrv) {
                    res.hasSrvOrLazySrvToken = true;
                    if (res.srvTokenCount < res.srvTokens.size()) {
                        res.srvTokens[res.srvTokenCount++] = tok;
                    } else {
                        res.srvTokensOverflow = true;
                    }
                    if (slotIdx < 128u) {
                        const uint64_t srvQ[4] = {
                            (static_cast<uint64_t>(tok.kindAndGen) << 32u) | static_cast<uint64_t>(tok.view.recordId),
                            static_cast<uint64_t>(tok.view.encodedStride),
                            tok.view.contentHash,
                            tok.view.reserved};
                        ++res.umaSrv128Count;
                        res.umaSrvLastSlot128 = slotIdx + 1u;
                        HashOptTokenStep(srvQ, srv128H0, srv128H1);
                        if (slotIdx < 64u) {
                            ++res.umaSrv64Count;
                            res.umaSrvLastSlot64 = slotIdx + 1u;
                            HashOptTokenStep(srvQ, srv64H0, srv64H1);
                        }
                    }
                } else if (kind == Bridge::kCpuMirrorKindDeferredUmaTex) {
                    res.hasDeferredUmaTexToken = true;
                }
            } else {
                res.hasNonTokenNonZero = true;
            }
        }
        if (stopped) {
            break;
        }
    }

    if (res.hasCbvToken && cbvHashEligible) {
        if (res.cbvSliceCount > 0u) {
        res.cbvPayloadsHashed = HashOptCbvSlices(
            res.cbvSlices.data(), res.cbvSliceCount, res.cbvDigestLo, res.cbvDigestHi);
        } else {
            res.cbvPayloadsHashed = true;
        }
    }
    res.valid = true;
    res.scannedCount = scanned;
    if (res.populatedEnd == 0u) {
        FinalizeOptTokenDigest(
            0xCBF29CE484222325ull, 0x9E3779B97F4A7C15ull ^ titleHandle,
            0u, res.populatedDigestLo, res.populatedDigestHi);
        res.nonCbvPopulatedDigestLo = res.populatedDigestLo;
        res.nonCbvPopulatedDigestHi = res.populatedDigestHi;
    }
    FinalizeOptTokenDigest(h0, h1, scanned, res.tokenDigestLo, res.tokenDigestHi);
    if (res.umaSrv64Count > 0u) {
        FinalizeOptTokenDigest(srv64H0, srv64H1, res.umaSrv64Count, res.umaSrv64DigestLo, res.umaSrv64DigestHi);
    }
    if (res.umaSrv128Count > 0u) {
        FinalizeOptTokenDigest(srv128H0, srv128H1, res.umaSrv128Count, res.umaSrv128DigestLo, res.umaSrv128DigestHi);
    }
    res.cacheable = (!res.hasCbvToken || res.cbvPayloadsHashed);
    return res;
}

struct OptComputeListState {
    using Lease = pc_compat::ScarlettDescriptorBridge::DynamicTableLease;
    static constexpr size_t kTableCacheSets = 32u;
    static constexpr size_t kTableCacheWays = 4u;
    static constexpr size_t kTableCacheSlots = kTableCacheSets * kTableCacheWays;
    static constexpr size_t kTokenMetaSets = 64u;
    static constexpr size_t kTokenMetaWays = 2u;
    static constexpr size_t kTokenMetaSlots = kTokenMetaSets * kTokenMetaWays;
    static constexpr size_t kUmaMemoSets = 128u;
    static constexpr size_t kUmaMemoWays = 2u;
    static constexpr size_t kUmaMemoSlots = kUmaMemoSets * kUmaMemoWays;
    static constexpr size_t kUavResCacheSlots = 64u;
    static constexpr size_t kMaxBindSameTables = 4u;
    static constexpr size_t kMaxBindSameCbvSlices = 8u;
    static constexpr size_t kMaxBindSameUavBarriers = 16u;

    struct TableCacheEntry {
        bool valid = false;
        bool isSampler = false;
        bool isDirectVisible = false;
        bool cbvVerified = false;
        bool hasAnyToken = false;
        bool hasUavToken = false;
        bool hasSrvOrLazySrvToken = false;
        bool hasCbvToken = false;
        bool hasLazyToken = false;
        bool hasPendingRawToken = false;
        bool hasNonTokenNonZero = false;
        bool uavResValid = false;
        bool uavResOverflow = false;
        bool uavShadowChecked = false;
        bool hasDirectUavShadows = true;
        UINT uavResCount = 0u;
        UINT requestedCount = 0u;
        UINT resolvedCount = 0u;
        UINT populatedEnd = 0u;
        UINT64 titleHandle = 0ull;
        uint64_t tokenDigestLo = 0ull;
        uint64_t tokenDigestHi = 0ull;
        uint64_t populatedDigestLo = 0ull;
        uint64_t populatedDigestHi = 0ull;
        uint64_t cbvDigestLo = 0ull;
        uint64_t cbvDigestHi = 0ull;
        uint64_t directMirrorEpoch = 0ull;
        UINT64 registryEpoch = 0ull;
        uint64_t halfViewSig = 0ull;
        size_t leaseIndex = SIZE_MAX;
        const Lease* leasePtr = nullptr;
        ID3D12DescriptorHeap* heap = nullptr;
        UINT heapIndex = 0u;
        std::array<ID3D12Resource*, 8u> uavRes{};
        UINT64 aliasTwinCreateSeq = 0ull;
        bool aliasScanValid = false;
        UINT boundAliasTwinCount = 0u;
        std::array<ID3D12Resource*, 8u> boundAliasTwins{};
        UINT writtenAliasSourceCount = 0u;
        std::array<ID3D12Resource*, 8u> writtenAliasSources{};
    };

    struct TokenMetaEntry {
        bool valid = false;
        bool uavResValid = false;
        bool uavResOverflow = false;
        bool aliasScanValid = false;
        UINT populatedEnd = 0u;
        UINT uavResCount = 0u;
        UINT boundAliasTwinCount = 0u;
        UINT writtenAliasSourceCount = 0u;
        UINT64 titleHandle = 0ull;
        uint64_t nonCbvDigestLo = 0ull;
        uint64_t nonCbvDigestHi = 0ull;
        uint64_t directMirrorEpoch = 0ull;
        UINT64 aliasTwinCreateSeq = 0ull;
        std::array<ID3D12Resource*, 8u> uavRes{};
        std::array<ID3D12Resource*, 8u> boundAliasTwins{};
        std::array<ID3D12Resource*, 8u> writtenAliasSources{};
    };

    struct UavResCacheEntry {
        bool valid = false;
        uint32_t recordId = 0u;
        uint32_t kindAndGen = 0u;
        uint32_t encodedStride = 0u;
        uint64_t reserved = 0ull;
        ID3D12Resource* resource = nullptr;
    };

    struct UmaMemoEntry {
        bool valid = false;
        bool isSrvDigestKey = false;
        UINT64 titleHandle = 0ull;
        UINT scanCount = 0u;
        uint64_t digestLo = 0ull;
        uint64_t digestHi = 0ull;
        uint64_t directMirrorEpoch = 0ull;
        UINT64 registryEpoch = 0ull;
    };

    struct BindSameTable {
        UINT64 titleHandle = 0ull;
        UINT verifyCount = 0u;
        uint64_t prefixDigestLo = 0ull;
        uint64_t prefixDigestHi = 0ull;
        size_t leaseIndex = SIZE_MAX;
        const Lease* leasePtr = nullptr;
        bool isDirectVisible = false;
        bool hasCbv = false;
        UINT cbvSliceCount = 0u;
        std::array<OptTrackedCbvSlice, kMaxBindSameCbvSlices> cbvSlices{};
        uint64_t cbvDigestLo = 0ull;
        uint64_t cbvDigestHi = 0ull;
    };

    struct BindSameSnap {
        bool valid = false;
        bool hasDispatchThreadsX = false;
        bool needsGlobalUavBarrier = false;
        UINT64 desktopEpoch = 0ull;
        UINT64 nonConstEpoch = 0ull;
        UINT64 constEpoch = 0ull;
        UINT64 registryEpoch = 0ull;
        uint64_t directMirrorEpoch = 0ull;
        UINT64 aliasTwinCreateSeq = 0ull;
        const void* titlePso = nullptr;
        const void* titleRoot = nullptr;
        const ID3D12PipelineState* psoPtr = nullptr;
        const ID3D12RootSignature* rootPtr = nullptr;
        const ID3D12DescriptorHeap* viewHeap = nullptr;
        const ID3D12DescriptorHeap* samplerHeap = nullptr;
        UINT rawThreadsX = 0u;
        UINT udParamIndex = UINT_MAX;
        UINT udCount = 0u;
        std::array<uint32_t, pc_compat::translated_shader_cache::kMaxUserDataDwords> udDwords{};
        UINT viewTableCount = 0u;
        std::array<BindSameTable, kMaxBindSameTables> viewTables{};
        UINT uavBarrierCount = 0u;
        std::array<ID3D12Resource*, kMaxBindSameUavBarriers> uavBarrierResources{};
        UINT boundAliasTwinCount = 0u;
        std::array<ID3D12Resource*, 16u> boundAliasTwins{};
        UINT writtenAliasSourceCount = 0u;
        std::array<ID3D12Resource*, 16u> writtenAliasSources{};
    };

    const ScarlettCommandList* list = nullptr;
    const ID3D12GraphicsCommandList* desktop = nullptr;
    UINT64 recGen = 0ull;
    UINT64 copyEpoch = 0ull;
    bool isComputeQueueList = false;

    UINT heapCount = 0u;
    ID3D12DescriptorHeap* heapKey0 = nullptr;
    ID3D12DescriptorHeap* heapKey1 = nullptr;
    ID3D12DescriptorHeap* viewHeap = nullptr;
    UINT viewHeapNumDescriptors = 0u;
    ID3D12DescriptorHeap* samplerHeap = nullptr;
    const pc_compat::ScarlettDescriptorBridge* strideBridge = nullptr;
    ID3D12Resource* liveStride = nullptr;
    ID3D12PipelineState* retainedPso = nullptr;
    ID3D12RootSignature* retainedRoot = nullptr;
    ID3D12DescriptorHeap* retainedViewHeap = nullptr;
    ID3D12DescriptorHeap* retainedSamplerHeap = nullptr;
    ID3D12Resource* retainedStride = nullptr;
    const pc_compat::ScarlettDescriptorBridge* uavResCacheBridge = nullptr;
    uint64_t uavResCacheEpoch = 0ull;

    UINT64 bindFilterEpoch = UINT64_MAX;
    ID3D12DescriptorHeap* lastFallbackViewHeap = nullptr;
    ID3D12DescriptorHeap* lastFallbackSamplerHeap = nullptr;
    ID3D12RootSignature* lastDesktopRoot = nullptr;
    ID3D12PipelineState* lastDesktopPso = nullptr;
    UINT lastUdParam = UINT_MAX;
    UINT lastUdCount = 0u;
    std::array<uint32_t, pc_compat::translated_shader_cache::kMaxUserDataDwords> lastUdDwords{};
    uint64_t lastRootVaValidMask = 0ull;
    std::array<D3D12_GPU_VIRTUAL_ADDRESS, 32u> lastRootVas{};

    std::array<TableCacheEntry, kTableCacheSlots> tableCache{};
    std::array<UINT8, kTableCacheSets> tableSetVictim{};
    std::array<TokenMetaEntry, kTokenMetaSlots> tokenMetaCache{};
    std::array<UINT8, kTokenMetaSets> tokenMetaSetVictim{};
    std::array<UmaMemoEntry, kUmaMemoSlots> umaMemo{};
    std::array<UINT8, kUmaMemoSets> umaSetVictim{};
    std::array<UavResCacheEntry, kUavResCacheSlots> uavResCache{};
    BindSameSnap bindSame{};

    void InvalidateBindFilter() noexcept
    {
        lastFallbackViewHeap = nullptr;
        lastFallbackSamplerHeap = nullptr;
        lastDesktopRoot = nullptr;
        lastDesktopPso = nullptr;
        lastUdParam = UINT_MAX;
        lastUdCount = 0u;
        lastRootVaValidMask = 0ull;
        bindSame.valid = false;
    }

    void ResetForGeneration(
        const ScarlettCommandList* inList,
        ID3D12GraphicsCommandList* inDesktop,
        UINT64 inRecGen,
        UINT64 inCopyEpoch) noexcept
    {
        list = inList;
        desktop = inDesktop;
        recGen = inRecGen;
        copyEpoch = inCopyEpoch;
        isComputeQueueList = (inDesktop != nullptr && inDesktop->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE);
        heapCount = 0u;
        heapKey0 = nullptr;
        heapKey1 = nullptr;
        viewHeap = nullptr;
        viewHeapNumDescriptors = 0u;
        samplerHeap = nullptr;
        strideBridge = nullptr;
        liveStride = nullptr;
        retainedPso = nullptr;
        retainedRoot = nullptr;
        retainedViewHeap = nullptr;
        retainedSamplerHeap = nullptr;
        retainedStride = nullptr;
        uavResCacheBridge = nullptr;
        uavResCacheEpoch = 0ull;
        bindFilterEpoch = UINT64_MAX;
        InvalidateBindFilter();
        for (auto& e : tableCache) {
            e.valid = false;
        }
        tableSetVictim.fill(0u);
        for (auto& tm : tokenMetaCache) {
            tm.valid = false;
        }
        tokenMetaSetVictim.fill(0u);
        for (auto& m : umaMemo) {
            m.valid = false;
        }
        umaSetVictim.fill(0u);
        for (auto& u : uavResCache) {
            u.valid = false;
        }
    }

    void OnCopyEpochChanged(UINT64 newCopyEpoch) noexcept
    {
        copyEpoch = newCopyEpoch;
        bindSame.valid = false;
        for (auto& e : tableCache) {
            if (e.valid && !e.isSampler) {
                e.valid = false;
            }
        }
        for (auto& tm : tokenMetaCache) {
            tm.valid = false;
        }
        for (auto& m : umaMemo) {
            m.valid = false;
        }
    }

    void EnsureUavResCacheEpoch(
        const pc_compat::ScarlettDescriptorBridge* bridge,
        uint64_t directMirrorEpoch) noexcept
    {
        if (uavResCacheBridge != bridge || uavResCacheEpoch != directMirrorEpoch) {
            uavResCacheBridge = bridge;
            uavResCacheEpoch = directMirrorEpoch;
            for (auto& u : uavResCache) {
                u.valid = false;
            }
        }
    }

    ID3D12Resource* FindCachedUavRes(
        const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken& tok) const noexcept
    {
        const size_t idx =
            ((static_cast<size_t>(tok.view.recordId) * 2654435761u) ^
             static_cast<size_t>(tok.view.reserved) ^
             (static_cast<size_t>(tok.kindAndGen) >> 4u)) & (kUavResCacheSlots - 1u);
        const auto& e = uavResCache[idx];
        if (e.valid && e.recordId == tok.view.recordId &&
            e.kindAndGen == tok.kindAndGen &&
            e.encodedStride == tok.view.encodedStride && e.reserved == tok.view.reserved) {
            return e.resource;
        }
        return nullptr;
    }

    void StoreCachedUavRes(
        const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken& tok,
        ID3D12Resource* resource) noexcept
    {
        if (!resource) {
            return;
        }
        const size_t idx =
            ((static_cast<size_t>(tok.view.recordId) * 2654435761u) ^
             static_cast<size_t>(tok.view.reserved) ^
             (static_cast<size_t>(tok.kindAndGen) >> 4u)) & (kUavResCacheSlots - 1u);
        uavResCache[idx] = UavResCacheEntry{
            true, tok.view.recordId, tok.kindAndGen, tok.view.encodedStride, tok.view.reserved, resource};
    }

    static size_t HashHandleSet(UINT64 titleHandle, size_t setMask) noexcept
    {
        uint64_t h = titleHandle >> 5u;
        h ^= h >> 33u;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33u;
        return static_cast<size_t>(h) & setMask;
    }

    static size_t HashUmaSet(uint64_t k0, uint64_t k1) noexcept
    {
        uint64_t h = k0 ^ (k1 * 0x9E3779B97F4A7C15ull);
        h ^= h >> 33u;
        return static_cast<size_t>(h) & (kUmaMemoSets - 1u);
    }

    const TableCacheEntry* FindTable(UINT64 titleHandle, UINT requestedCount) const noexcept
    {
        const size_t base = HashHandleSet(titleHandle, kTableCacheSets - 1u) * kTableCacheWays;
        for (size_t w = 0u; w < kTableCacheWays; ++w) {
            const auto& e = tableCache[base + w];
            if (e.valid && e.titleHandle == titleHandle && e.requestedCount == requestedCount) {
                return &e;
            }
        }
        return nullptr;
    }

    TableCacheEntry* FindTableForScan(
        UINT64 titleHandle,
        UINT requestedCount,
        const OptComputeTableScan& scan,
        uint64_t directMirrorEpoch,
        ID3D12DescriptorHeap* expectedHeap,
        uint64_t halfViewSig,
        bool needsVerifiedCbv,
        bool requireFullSpan) noexcept
    {
        const size_t base = HashHandleSet(titleHandle, kTableCacheSets - 1u) * kTableCacheWays;
        for (size_t w = 0u; w < kTableCacheWays; ++w) {
            auto& e = tableCache[base + w];
            if (!e.valid || e.isSampler || e.titleHandle != titleHandle ||
                e.heap != expectedHeap || e.directMirrorEpoch != directMirrorEpoch ||
                e.halfViewSig != halfViewSig ||
                (needsVerifiedCbv && !e.cbvVerified) ||
                (requireFullSpan && e.resolvedCount < requestedCount) ||
                e.cbvDigestLo != scan.cbvDigestLo || e.cbvDigestHi != scan.cbvDigestHi) {
                continue;
            }
            if (e.requestedCount == requestedCount &&
                e.tokenDigestLo == scan.tokenDigestLo &&
                e.tokenDigestHi == scan.tokenDigestHi) {
                return &e;
            }
            if (e.resolvedCount >= requestedCount &&
                scan.hasAnyToken && !scan.hasNonTokenNonZero && !e.hasNonTokenNonZero &&
                e.populatedEnd == scan.populatedEnd &&
                e.populatedEnd <= requestedCount &&
                e.populatedDigestLo == scan.populatedDigestLo &&
                e.populatedDigestHi == scan.populatedDigestHi) {
                return &e;
            }
        }
        return nullptr;
    }

    TableCacheEntry* InsertTable(const TableCacheEntry& entry) noexcept
    {
        const size_t setIdx = HashHandleSet(entry.titleHandle, kTableCacheSets - 1u);
        const size_t base = setIdx * kTableCacheWays;
        size_t emptyWay = kTableCacheWays;
        for (size_t w = 0u; w < kTableCacheWays; ++w) {
            auto& e = tableCache[base + w];
            if (e.valid && e.titleHandle == entry.titleHandle &&
                e.requestedCount == entry.requestedCount &&
                e.halfViewSig == entry.halfViewSig) {
                e = entry;
                return &e;
            }
            if (!e.valid && emptyWay == kTableCacheWays) {
                emptyWay = w;
            }
        }
        const size_t victimWay = (emptyWay < kTableCacheWays)
            ? emptyWay
            : static_cast<size_t>(tableSetVictim[setIdx]++ & (kTableCacheWays - 1u));
        auto& slot = tableCache[base + victimWay];
        slot = entry;
        return &slot;
    }

    TokenMetaEntry* FindTokenMeta(
        UINT64 titleHandle,
        UINT populatedEnd,
        uint64_t nonCbvDigestLo,
        uint64_t nonCbvDigestHi,
        uint64_t directMirrorEpoch) noexcept
    {
        const size_t base = HashHandleSet(titleHandle, kTokenMetaSets - 1u) * kTokenMetaWays;
        for (size_t w = 0u; w < kTokenMetaWays; ++w) {
            auto& tm = tokenMetaCache[base + w];
            if (tm.valid && tm.titleHandle == titleHandle &&
                tm.populatedEnd == populatedEnd &&
                tm.nonCbvDigestLo == nonCbvDigestLo &&
                tm.nonCbvDigestHi == nonCbvDigestHi &&
                tm.directMirrorEpoch == directMirrorEpoch) {
                return &tm;
            }
        }
        return nullptr;
    }

    TokenMetaEntry* UpsertTokenMeta(const TokenMetaEntry& entry) noexcept
    {
        const size_t setIdx = HashHandleSet(entry.titleHandle, kTokenMetaSets - 1u);
        const size_t base = setIdx * kTokenMetaWays;
        size_t emptyWay = kTokenMetaWays;
        for (size_t w = 0u; w < kTokenMetaWays; ++w) {
            auto& tm = tokenMetaCache[base + w];
            if (tm.valid && tm.titleHandle == entry.titleHandle &&
                tm.populatedEnd == entry.populatedEnd) {
                tm = entry;
                return &tm;
            }
            if (!tm.valid && emptyWay == kTokenMetaWays) {
                emptyWay = w;
            }
        }
        const size_t victimWay = (emptyWay < kTokenMetaWays)
            ? emptyWay
            : static_cast<size_t>(tokenMetaSetVictim[setIdx]++ & (kTokenMetaWays - 1u));
        auto& slot = tokenMetaCache[base + victimWay];
        slot = entry;
        return &slot;
    }

    bool AlreadyRefreshedUmaBySrvDigest(
        UINT srvCount, uint64_t dLo, uint64_t dHi,
        uint64_t directMirrorEpoch, UINT64 registryEpoch) const noexcept
    {
        const size_t base = HashUmaSet(dLo, dHi ^ static_cast<uint64_t>(srvCount)) * kUmaMemoWays;
        for (size_t w = 0u; w < kUmaMemoWays; ++w) {
            const auto& m = umaMemo[base + w];
            if (m.valid && m.isSrvDigestKey && m.scanCount == srvCount &&
                m.digestLo == dLo && m.digestHi == dHi &&
                m.directMirrorEpoch == directMirrorEpoch &&
                m.registryEpoch == registryEpoch) {
                return true;
            }
        }
        return false;
    }

    void RecordUmaRefreshBySrvDigest(
        UINT srvCount, uint64_t dLo, uint64_t dHi,
        uint64_t directMirrorEpoch, UINT64 registryEpoch) noexcept
    {
        const size_t setIdx = HashUmaSet(dLo, dHi ^ static_cast<uint64_t>(srvCount));
        const size_t base = setIdx * kUmaMemoWays;
        size_t emptyWay = kUmaMemoWays;
        for (size_t w = 0u; w < kUmaMemoWays; ++w) {
            auto& m = umaMemo[base + w];
            if (m.valid && m.isSrvDigestKey && m.scanCount == srvCount &&
                m.digestLo == dLo && m.digestHi == dHi) {
                m = UmaMemoEntry{true, true, 0ull, srvCount, dLo, dHi, directMirrorEpoch, registryEpoch};
                return;
            }
            if (!m.valid && emptyWay == kUmaMemoWays) {
                emptyWay = w;
            }
        }
        const size_t victimWay = (emptyWay < kUmaMemoWays)
            ? emptyWay
            : static_cast<size_t>(umaSetVictim[setIdx]++ & (kUmaMemoWays - 1u));
        umaMemo[base + victimWay] =
            UmaMemoEntry{true, true, 0ull, srvCount, dLo, dHi, directMirrorEpoch, registryEpoch};
    }

    bool AlreadyRefreshedUma(
        UINT64 titleHandle, UINT scanCount, uint64_t dLo, uint64_t dHi,
        uint64_t directMirrorEpoch, UINT64 registryEpoch) const noexcept
    {
        const size_t base = HashUmaSet(titleHandle >> 5u, static_cast<uint64_t>(scanCount)) * kUmaMemoWays;
        for (size_t w = 0u; w < kUmaMemoWays; ++w) {
            const auto& m = umaMemo[base + w];
            if (m.valid && !m.isSrvDigestKey && m.titleHandle == titleHandle &&
                m.scanCount >= scanCount && m.digestLo == dLo && m.digestHi == dHi &&
                m.directMirrorEpoch == directMirrorEpoch &&
                m.registryEpoch == registryEpoch) {
                return true;
            }
        }
        return false;
    }

    void RecordUmaRefresh(
        UINT64 titleHandle, UINT scanCount, uint64_t dLo, uint64_t dHi,
        uint64_t directMirrorEpoch, UINT64 registryEpoch) noexcept
    {
        const size_t setIdx = HashUmaSet(titleHandle >> 5u, static_cast<uint64_t>(scanCount));
        const size_t base = setIdx * kUmaMemoWays;
        size_t emptyWay = kUmaMemoWays;
        for (size_t w = 0u; w < kUmaMemoWays; ++w) {
            auto& m = umaMemo[base + w];
            if (m.valid && !m.isSrvDigestKey && m.titleHandle == titleHandle && m.scanCount == scanCount) {
                m = UmaMemoEntry{true, false, titleHandle, scanCount, dLo, dHi, directMirrorEpoch, registryEpoch};
                return;
            }
            if (!m.valid && emptyWay == kUmaMemoWays) {
                emptyWay = w;
            }
        }
        const size_t victimWay = (emptyWay < kUmaMemoWays)
            ? emptyWay
            : static_cast<size_t>(umaSetVictim[setIdx]++ & (kUmaMemoWays - 1u));
        umaMemo[base + victimWay] =
            UmaMemoEntry{true, false, titleHandle, scanCount, dLo, dHi, directMirrorEpoch, registryEpoch};
    }
};

struct OptSrvTwinCache {
    static constexpr size_t kSlots = 512u;
    struct Entry {
        bool valid = false;
        uint32_t recordId = 0u;
        uint32_t kindAndGen = 0u;
        uint32_t encodedStride = 0u;
        uint64_t reserved = 0ull;
        ID3D12Resource* twinOrNull = nullptr;
    };
    const pc_compat::ScarlettDescriptorBridge* bridge = nullptr;
    uint64_t directMirrorEpoch = 0ull;
    UINT64 aliasTwinCreateSeq = 0ull;
    std::array<Entry, kSlots> entries{};

    static OptSrvTwinCache* ThreadInstance(
        const pc_compat::ScarlettDescriptorBridge* inBridge,
        uint64_t inDirectEpoch,
        UINT64 inAliasSeq) noexcept
    {
        static thread_local std::unique_ptr<OptSrvTwinCache> s_cache;
        OptSrvTwinCache* c = s_cache.get();
        if (!c) {
            try {
                s_cache = std::make_unique<OptSrvTwinCache>();
                c = s_cache.get();
            } catch (...) {
                return nullptr;
            }
        }
        if (c->bridge != inBridge || c->directMirrorEpoch != inDirectEpoch ||
            c->aliasTwinCreateSeq != inAliasSeq) {
            c->bridge = inBridge;
            c->directMirrorEpoch = inDirectEpoch;
            c->aliasTwinCreateSeq = inAliasSeq;
            for (auto& e : c->entries) {
                e.valid = false;
            }
        }
        return c;
    }

    bool Lookup(
        const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken& tok,
        ID3D12Resource*& outTwinOrNull) const noexcept
    {
        const size_t idx =
            ((static_cast<size_t>(tok.view.recordId) * 2654435761u) ^
             static_cast<size_t>(tok.view.reserved) ^
             (static_cast<size_t>(tok.kindAndGen) >> 4u)) & (kSlots - 1u);
        const auto& e = entries[idx];
        if (e.valid && e.recordId == tok.view.recordId &&
            e.kindAndGen == tok.kindAndGen &&
            e.encodedStride == tok.view.encodedStride && e.reserved == tok.view.reserved) {
            outTwinOrNull = e.twinOrNull;
            return true;
        }
        return false;
    }

    void Store(
        const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken& tok,
        ID3D12Resource* twinOrNull) noexcept
    {
        const size_t idx =
            ((static_cast<size_t>(tok.view.recordId) * 2654435761u) ^
             static_cast<size_t>(tok.view.reserved) ^
             (static_cast<size_t>(tok.kindAndGen) >> 4u)) & (kSlots - 1u);
        entries[idx] = Entry{
            true, tok.view.recordId, tok.kindAndGen, tok.view.encodedStride, tok.view.reserved, twinOrNull};
    }
};

OptComputeListState* AcquireOptComputeListState(
    const ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop) noexcept
{
    static constexpr size_t kSlots = 16u;
    struct Pool {
        std::array<OptComputeListState, kSlots> states{};
        UINT nextVictim = 0u;
    };
    static thread_local std::unique_ptr<Pool> s_pool;
    Pool* pool = s_pool.get();
    if (!pool) {
        try {
            s_pool = std::make_unique<Pool>();
            pool = s_pool.get();
        } catch (...) {
            return nullptr;
        }
    }
    size_t emptyIdx = kSlots;
    for (size_t i = 0u; i < kSlots; ++i) {
        auto& st = pool->states[i];
        if (st.list == self) {
            if (st.desktop != desktop || st.recGen != self->recordingGeneration) {
                st.ResetForGeneration(self, desktop, self->recordingGeneration, self->cpuCopyMutationEpoch);
            } else if (st.copyEpoch != self->cpuCopyMutationEpoch) {
                st.OnCopyEpochChanged(self->cpuCopyMutationEpoch);
            }
            return &st;
        }
        if (emptyIdx == kSlots && st.list == nullptr) {
            emptyIdx = i;
        }
    }
    const size_t idx = (emptyIdx < kSlots)
        ? emptyIdx
        : static_cast<size_t>(pool->nextVictim++ & (kSlots - 1u));
    auto& state = pool->states[idx];
    state.ResetForGeneration(self, desktop, self->recordingGeneration, self->cpuCopyMutationEpoch);
    return &state;
}

void RetainExternalObjectForComputeTrampoline(void* ctx, IUnknown* obj) noexcept
{
    if (ctx && obj) {
        (void)static_cast<ScarlettCommandList*>(ctx)->computeRecording.RetainExternalObject(obj);
    }
}

void AppendUniqueAliasResource(
    ID3D12Resource* res,
    ID3D12Resource** outArr,
    UINT maxCount,
    UINT& ioCount) noexcept
{
    if (!res || !outArr || ioCount >= maxCount) {
        return;
    }
    for (UINT i = 0u; i < ioCount; ++i) {
        if (outArr[i] == res) {
            return;
        }
    }
    outArr[ioCount++] = res;
}

void ScanOptTableForAliasTwinsAndSources(
    const ScarlettCommandList* self,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    ID3D12Resource** outBoundTwins,
    UINT maxBoundTwins,
    UINT& ioBoundTwinCount,
    ID3D12Resource** outWrittenSources,
    UINT maxWrittenSources,
    UINT& ioWrittenSourceCount,
    const OptComputeTableScan* optScan = nullptr,
    ID3D12Resource* const* knownUavRes = nullptr,
    UINT knownUavCount = 0u,
    bool knownUavValid = false,
    bool* outAllSrvsResolved = nullptr) noexcept
{
    if (outAllSrvsResolved) {
        *outAllSrvsResolved = true;
    }
    auto& reg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (!self || !descriptors || !descriptors->CpuCopyMirrorEnabled() ||
        !reg.HasActiveTwins() || titleHandle < 0x10000ull || tableCount == 0u) {
        return;
    }
    if (knownUavValid && knownUavRes) {
        for (UINT k = 0u; k < knownUavCount; ++k) {
            ID3D12Resource* const uavRes = knownUavRes[k];
            if (uavRes && reg.MayBeTrackedSource(uavRes) && reg.IsTrackedSource(uavRes)) {
                AppendUniqueAliasResource(
                    uavRes, outWrittenSources, maxWrittenSources, ioWrittenSourceCount);
            }
        }
    }
    const bool hasValidScan = (optScan != nullptr && optScan->valid);
    const bool needSrvScan = !hasValidScan || optScan->hasSrvOrLazySrvToken;
    const bool needUavScan = !knownUavValid && (!hasValidScan || optScan->hasUavToken);
    if (!needSrvScan && !needUavScan) {
        return;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    const uint64_t curDirectEpoch = descriptors->DirectMirrorCacheEpoch();
    const UINT64 curAliasSeq = reg.CreationEpoch();
    OptSrvTwinCache* const srvCache =
        needSrvScan ? OptSrvTwinCache::ThreadInstance(descriptors, curDirectEpoch, curAliasSeq) : nullptr;
    auto inspectSrvToken = [&](const Bridge::CpuMirrorToken& tok) noexcept {
        ID3D12Resource* cachedTwin = nullptr;
        if (srvCache && srvCache->Lookup(tok, cachedTwin)) {
            if (cachedTwin) {
                AppendUniqueAliasResource(cachedTwin, outBoundTwins, maxBoundTwins, ioBoundTwinCount);
            }
            return;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        ComPtr<ID3D12Resource> res;
        descriptors->InspectCpuMirrorSrv(tok, srvDesc, res);
        if (!res) {
            if (outAllSrvsResolved) {
                *outAllSrvsResolved = false;
            }
            return;
        }
        ID3D12Resource* twinPtr = nullptr;
        if (reg.MayBeTrackedTwin(res.Get()) && reg.IsTrackedTwin(res.Get())) {
            twinPtr = res.Get();
            AppendUniqueAliasResource(twinPtr, outBoundTwins, maxBoundTwins, ioBoundTwinCount);
        }
        if (srvCache) {
            srvCache->Store(tok, twinPtr);
        }
    };
    if (hasValidScan && tableCount >= optScan->populatedEnd &&
        (!needSrvScan || !optScan->srvTokensOverflow) &&
        (!needUavScan || !optScan->uavSlotsOverflow)) {
        if (needSrvScan) {
            for (UINT i = 0u; i < optScan->srvTokenCount; ++i) {
                inspectSrvToken(optScan->srvTokens[i]);
            }
        }
        if (needUavScan) {
            for (UINT i = 0u; i < optScan->uavSlotCount; ++i) {
                ComPtr<ID3D12Resource> uavRes;
                bool isNull = false;
                if (pc_compat::scarlett_compute::ResolveComputeUavTokenResource(
                        descriptors, optScan->uavTokens[i], uavRes, isNull) &&
                    !isNull && uavRes &&
                    reg.MayBeTrackedSource(uavRes.Get()) && reg.IsTrackedSource(uavRes.Get())) {
                    AppendUniqueAliasResource(
                        uavRes.Get(), outWrittenSources, maxWrittenSources, ioWrittenSourceCount);
                }
            }
        }
        return;
    }
    constexpr UINT kMaxScanTokens = 4096u;
    constexpr UINT kChunkTokens = 64u;
    UINT scanLimit = (std::min)(tableCount, kMaxScanTokens);
    if (hasValidScan) {
        scanLimit = (std::min)(scanLimit, optScan->populatedEnd);
    }
    if (scanLimit == 0u) {
        return;
    }
    Bridge::CpuMirrorToken chunk[kChunkTokens];
    const auto* const srcBase = reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle));
    UINT zeroRun = 0u;
    for (UINT offset = 0u; offset < scanLimit; offset += kChunkTokens) {
        const UINT chunkCount = (std::min)(kChunkTokens, scanLimit - offset);
        const SIZE_T byteCount = static_cast<SIZE_T>(chunkCount) * sizeof(Bridge::CpuMirrorToken);
        if (!CopyOptTableBytesFast(
                chunk, srcBase + static_cast<SIZE_T>(offset) * sizeof(Bridge::CpuMirrorToken), byteCount)) {
            if (outAllSrvsResolved) {
                *outAllSrvsResolved = false;
            }
            break;
        }
        bool stopped = false;
        for (UINT i = 0u; i < chunkCount; ++i) {
            const auto& tok = chunk[i];
            uint64_t q[4]{};
            std::memcpy(q, &tok, sizeof(q));
            if ((q[0] | q[1] | q[2] | q[3]) == 0ull) {
                ++zeroRun;
                if (scanLimit > 256u && (offset + i + 1u) >= 256u && zeroRun >= 256u) {
                    stopped = true;
                    break;
                }
                continue;
            }
            zeroRun = 0u;
            if (tok.magic != Bridge::kCpuMirrorTokenMagic) {
                continue;
            }
            const uint8_t kind = static_cast<uint8_t>(tok.kindAndGen & 0xFu);
            if (needSrvScan &&
                (kind == Bridge::kCpuMirrorKindSrv || kind == Bridge::kCpuMirrorKindLazySrv)) {
                inspectSrvToken(tok);
            } else if (needUavScan &&
                       (kind == Bridge::kCpuMirrorKindUav || kind == Bridge::kCpuMirrorKindLazyUav)) {
                ComPtr<ID3D12Resource> uavRes;
                bool isNull = false;
                if (pc_compat::scarlett_compute::ResolveComputeUavTokenResource(
                        descriptors, tok, uavRes, isNull) &&
                    !isNull && uavRes &&
                    reg.MayBeTrackedSource(uavRes.Get()) && reg.IsTrackedSource(uavRes.Get())) {
                    AppendUniqueAliasResource(
                        uavRes.Get(), outWrittenSources, maxWrittenSources, ioWrittenSourceCount);
                }
            }
        }
        if (stopped) {
            break;
        }
    }
}

void CollectFallbackComputeStagedAliasResources(
    const ScarlettCommandList* self,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    ID3D12Resource** outBoundTwins,
    UINT maxBoundTwins,
    UINT& outBoundTwinCount,
    ID3D12Resource** outWrittenSources,
    UINT maxWrittenSources,
    UINT& outWrittenSourceCount) noexcept
{
    outBoundTwinCount = 0u;
    outWrittenSourceCount = 0u;
    auto& reg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (!self || !descriptors || !reg.HasActiveTwins()) {
        return;
    }
    constexpr UINT kMaxRootSlots = pc_compat::scarlett_compute::ComputeCommandRecording::kMaxRootTables;
    const auto& activeRoot = self->computeRecording.ActiveRoot();
    const UINT slotLimit = activeRoot
        ? static_cast<UINT>((std::min)(activeRoot->params.size(), static_cast<size_t>(kMaxRootSlots)))
        : kMaxRootSlots;
    std::array<UINT64, kMaxRootSlots> seenHandles{};
    UINT seenCount = 0u;
    for (UINT slot = 0u; slot < slotLimit; ++slot) {
        const auto staged = self->computeRecording.GetStagedTable(slot);
        if (!staged.bound || staged.titleHandle < 0x10000ull) {
            continue;
        }
        bool dup = false;
        for (UINT s = 0u; s < seenCount; ++s) {
            if (seenHandles[s] == staged.titleHandle) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        if (seenCount < seenHandles.size()) {
            seenHandles[seenCount++] = staged.titleHandle;
        }
        const UINT estCount = activeRoot
            ? activeRoot->EstimateTableDescriptorCount(slot, 64u, 4096u)
            : 64u;
        ScanOptTableForAliasTwinsAndSources(
            self, descriptors, staged.titleHandle, estCount,
            outBoundTwins, maxBoundTwins, outBoundTwinCount,
            outWrittenSources, maxWrittenSources, outWrittenSourceCount);
    }
}

void SyncCrossFormatAliasTwinsBeforeCompute(
    ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop,
    ID3D12Resource* const* boundTwinResources,
    UINT boundTwinCount,
    ID3D12Resource* const* uavResources,
    UINT uavCount) noexcept
{
    auto& reg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (!self || !desktop || !boundTwinResources || boundTwinCount == 0u || !reg.HasActiveTwins()) {
        return;
    }
    if (desktop->GetType() != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop);
    }
    (void)reg.SyncBoundTwins(
        self->cachedDesktopDevice.Get(),
        desktop,
        self->recordingGeneration,
        boundTwinResources,
        boundTwinCount,
        &self->transferResources,
        uavResources,
        uavCount,
        nullptr,
        nullptr,
        &RetainExternalObjectForComputeTrampoline,
        self);
}

void MarkCrossFormatAliasSourcesAfterCompute(
    ID3D12Resource* const* uavResources,
    UINT uavCount,
    ID3D12Resource* const* extraWrittenSources = nullptr,
    UINT extraWrittenCount = 0u) noexcept
{
    auto& reg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (!reg.HasActiveTwins()) {
        return;
    }
    for (UINT k = 0u; k < uavCount; ++k) {
        reg.MarkSourceWritten(uavResources[k]);
    }
    const std::span<ID3D12Resource* const> primary(uavResources, uavCount);
    for (UINT k = 0u; k < extraWrittenCount; ++k) {
        if (std::find(primary.begin(), primary.end(), extraWrittenSources[k]) == primary.end()) {
            reg.MarkSourceWritten(extraWrittenSources[k]);
        }
    }
}

bool TryDispatchBindSameFast(
    ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop,
    OptComputeListState& state,
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry& activePso,
    const pc_compat::scarlett_compute::RootSignatureCatalog::Entry& activeRoot,
    const pc_compat::translated_shader_cache::TranslatedComputePlan& plan,
    UINT groupsX,
    UINT groupsY,
    UINT groupsZ,
    UINT rawThreadsX,
    UINT64 curDesktopEpoch,
    UINT64 registryEpoch,
    uint64_t curDirectMirrorEpoch) noexcept
{
    auto& snap = state.bindSame;
    if (!snap.valid ||
        snap.desktopEpoch != curDesktopEpoch ||
        snap.nonConstEpoch != self->computeRecording.StageNonConstEpoch() ||
        snap.registryEpoch != registryEpoch ||
        snap.directMirrorEpoch != curDirectMirrorEpoch ||
        snap.aliasTwinCreateSeq != pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().CreationEpoch() ||
        snap.titlePso != self->computeRecording.ActiveTitlePso() ||
        snap.titleRoot != self->computeRecording.ActiveTitleRoot() ||
        snap.psoPtr != activePso.pipeline.Get() ||
        snap.rootPtr != activePso.translatedRoot.Get() ||
        snap.viewHeap != state.viewHeap ||
        snap.samplerHeap != state.samplerHeap ||
        (snap.hasDispatchThreadsX && snap.rawThreadsX != rawThreadsX)) {
        return false;
    }
    if (self->dynamicTableLeasesGeneration != self->recordingGeneration) {
        snap.valid = false;
        return false;
    }
    for (UINT ti = 0u; ti < snap.viewTableCount; ++ti) {
        const auto& vt = snap.viewTables[ti];
        if (!vt.isDirectVisible) {
            if (vt.leaseIndex >= self->dynamicTableLeases.size() ||
                self->dynamicTableLeases[vt.leaseIndex].Get() != vt.leasePtr) {
                snap.valid = false;
                return false;
            }
        }
        uint64_t pLo = 0ull;
        uint64_t pHi = 0ull;
        if (!HashOptTableTokenPrefix(vt.titleHandle, vt.verifyCount, pLo, pHi) ||
            pLo != vt.prefixDigestLo || pHi != vt.prefixDigestHi) {
            snap.valid = false;
            return false;
        }
        if (vt.hasCbv) {
            uint64_t cLo = 0ull;
            uint64_t cHi = 0ull;
            if (!HashOptCbvSlices(vt.cbvSlices.data(), vt.cbvSliceCount, cLo, cHi) ||
                cLo != vt.cbvDigestLo || cHi != vt.cbvDigestHi) {
                snap.valid = false;
                return false;
            }
        }
    }

    const UINT64 curConstEpoch = self->computeRecording.StageConstEpoch();
    if (curConstEpoch != snap.constEpoch) {
        bool anyChanged = false;
        for (const auto& u : plan.cs.userData) {
            if (u.rootKind != pc_compat::translated_shader_cache::kRootKindConstants) {
                continue;
            }
            if (u.index >= snap.udCount ||
                u.dword >= pc_compat::scarlett_compute::StagedRootConstants::kMaxDwordsPerParam) {
                snap.valid = false;
                return false;
            }
            UINT32 val = 0u;
            const UINT32* ptr = nullptr;
            UINT stagedCount = 0u;
            if (self->computeRecording.TryGetStagedConstantsPadded(u.slot, ptr, stagedCount) && ptr) {
                val = (u.dword < stagedCount) ? ptr[u.dword] : 0u;
            } else if (u.slot < activeRoot.params.size() &&
                       activeRoot.params[u.slot].type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
                       u.dword < activeRoot.params[u.slot].num32BitValues) {
                val = 0u;
            } else {
                snap.valid = false;
                return false;
            }
            if (snap.udDwords[u.index] != val) {
                snap.udDwords[u.index] = val;
                anyChanged = true;
            }
        }
        if (anyChanged && snap.udCount > 0u) {
            desktop->SetComputeRoot32BitConstants(snap.udParamIndex, snap.udCount, snap.udDwords.data(), 0u);
            state.lastUdParam = snap.udParamIndex;
            state.lastUdCount = snap.udCount;
            std::memcpy(state.lastUdDwords.data(), snap.udDwords.data(),
                        static_cast<size_t>(snap.udCount) * sizeof(uint32_t));
        }
        snap.constEpoch = curConstEpoch;
    }

    if (snap.boundAliasTwinCount > 0u) {
        // Resolve per-source writes on this list even when the descriptors have
        // not changed. Unrelated alias writes do not invalidate the bind cache.
        SyncCrossFormatAliasTwinsBeforeCompute(
            self, desktop,
            snap.boundAliasTwins.data(), snap.boundAliasTwinCount,
            snap.uavBarrierResources.data(), snap.uavBarrierCount);
    }
    desktop->Dispatch(groupsX, groupsY, groupsZ);
    if (snap.needsGlobalUavBarrier) {
        D3D12_RESOURCE_BARRIER uavBarrier{};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.UAV.pResource = nullptr;
        desktop->ResourceBarrier(1u, &uavBarrier);
    } else if (snap.uavBarrierCount > 0u) {
        std::array<D3D12_RESOURCE_BARRIER, OptComputeListState::kMaxBindSameUavBarriers> uavBarriers{};
        const UINT safeBarrierCount = (std::min)(
            snap.uavBarrierCount, static_cast<UINT>(uavBarriers.size()));
        for (UINT k = 0u; k < safeBarrierCount; ++k) {
            uavBarriers[k].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavBarriers[k].UAV.pResource = snap.uavBarrierResources[k];
        }
        desktop->ResourceBarrier(safeBarrierCount, uavBarriers.data());
    }
    MarkCrossFormatAliasSourcesAfterCompute(
        snap.uavBarrierResources.data(),
        snap.uavBarrierCount,
        snap.writtenAliasSources.data(),
        snap.writtenAliasSourceCount);
    self->computeRecording.NotifyFastTranslatedDesktopBind();
    pc_compat::scarlett_compute::GetComputeDispatchCounters()
        .nativeDispatches.fetch_add(1ull, std::memory_order_relaxed);
    pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters()
        .recorded.fetch_add(1ull, std::memory_order_relaxed);
    return true;
}

struct OptSpecialUdHelper {
    const ScarlettCommandList* self = nullptr;
    bool hasCachedViewAddr = false;
    uint8_t cachedTableSlot = 0u;
    uint32_t cachedDwordOffset = 0u;
    bool cachedViewOk = false;
    uint64_t cachedViewTitleVa = 0ull;

    static bool ResolveViewAddress(
        void* raw, uint8_t tableSlot, uint32_t dwordOffset, uint64_t& outTitleVa) noexcept
    {
        outTitleVa = 0ull;
        auto* h = static_cast<OptSpecialUdHelper*>(raw);
        if (!h || !h->self) {
            return false;
        }
        const auto staged = h->self->computeRecording.GetStagedTable(tableSlot);
        if (!staged.bound) {
            return false;
        }
        if (h->hasCachedViewAddr &&
            h->cachedTableSlot == tableSlot &&
            h->cachedDwordOffset == dwordOffset) {
            outTitleVa = h->cachedViewTitleVa;
            return h->cachedViewOk;
        }
        UINT64 resolvedVa = 0ull;
        const bool ok = ResolveTableViewTitleVaFromHandle(
            h->self, staged.titleHandle, dwordOffset, resolvedVa);
        h->hasCachedViewAddr = true;
        h->cachedTableSlot = tableSlot;
        h->cachedDwordOffset = dwordOffset;
        h->cachedViewOk = ok;
        h->cachedViewTitleVa = ok ? resolvedVa : 0ull;
        if (!ok) {
            return false;
        }
        outTitleVa = resolvedVa;
        return true;
    }

    static bool ResolveViewBias(
        void* raw, uint8_t rootSlot, uint32_t& outBiasBytes) noexcept
    {
        outBiasBytes = 0u;
        static_cast<void>(raw);
        static_cast<void>(rootSlot);
        return true;
    }

    static bool ResolveRootAddress(
        void* raw, uint8_t rootSlot, uint64_t& outTitleVa) noexcept
    {
        outTitleVa = 0ull;
        auto* h = static_cast<OptSpecialUdHelper*>(raw);
        if (!h || !h->self) {
            return false;
        }
        const auto staged = h->self->computeRecording.GetStagedRootDescriptor(rootSlot);
        if (!staged.bound) {
            return false;
        }
        outTitleVa = staged.titleVa;
        return true;
    }
};

bool IsOptComputeRootVaCompat(
    const pc_compat::scarlett_compute::ResolvedRootGpuVa& r,
    D3D12_ROOT_PARAMETER_TYPE ptype) noexcept
{
    if (!r.resource || r.gpuVirtualAddress == 0ull ||
        r.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || r.remainingBytes == 0ull) {
        return false;
    }
    if (ptype == D3D12_ROOT_PARAMETER_TYPE_CBV) {
        return (r.gpuVirtualAddress & 255ull) == 0ull;
    }
    if (ptype == D3D12_ROOT_PARAMETER_TYPE_SRV) {
        return (r.gpuVirtualAddress & 3ull) == 0ull &&
               (r.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0 &&
               r.remainingBytes >= 4ull;
    }
    return (r.gpuVirtualAddress & 3ull) == 0ull &&
           (r.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 &&
           r.remainingBytes >= 4ull;
}

struct OptResolvedTableInfo {
    UINT64 titleHandle = 0ull;
    UINT requestedCount = 0u;
    UINT heapIndex = 0u;
    bool isSampler = false;
    uint64_t halfViewSig = 0ull;
    UINT resolvedCount = 0u;
    bool cbvVerified = false;
};

struct AmbientBoundTable {
    bool bound = false;
    UINT64 titleHandle = 0ull;
    UINT heapIndex = 0u;
    UINT resolvedCount = 0u;
};

bool RetainObjectForAmbientPassTrampoline(void* ctx, IUnknown* obj) noexcept
{
    auto* self = static_cast<ScarlettCommandList*>(ctx);
    return self && obj && self->computeRecording.RetainExternalObject(obj);
}

bool IsTableSlotCpuMirrorUav(UINT64 titleHandle, UINT32 dwordOffset) noexcept
{
    if (titleHandle < 0x10000ull) {
        return false;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    Bridge::CpuMirrorToken tok{};
    const UINT64 descIdx = static_cast<UINT64>(dwordOffset / 8u);
    if (!pc_compat::detail::SehCopyCurrentProcessMemory(
            &tok,
            reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(titleHandle)) +
                static_cast<SIZE_T>(descIdx) * sizeof(Bridge::CpuMirrorToken),
            sizeof(tok))) {
        return false;
    }
    if (tok.magic != Bridge::kCpuMirrorTokenMagic) {
        return false;
    }
    const uint8_t kind = static_cast<uint8_t>(tok.kindAndGen & 0xFu);
    return kind == Bridge::kCpuMirrorKindUav || kind == Bridge::kCpuMirrorKindLazyUav;
}

bool IsBvh4Constructor(
    const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry& pso) noexcept
{
    // ConstructBVH4 and PT_ConstructBVH4 both use root 0 for the BVH header.
    constexpr std::array<unsigned char, 16> construct = {
        0x91, 0xCC, 0xA6, 0x4E, 0x97, 0x2B, 0xA7, 0xB9, 0xEB, 0x12, 0x6E, 0x12, 0xF3, 0x80, 0x66, 0xDC};
    constexpr std::array<unsigned char, 16> constructPt = {
        0xA7, 0xC7, 0xC9, 0xF8, 0xFD, 0xD4, 0x7D, 0x2B, 0x05, 0x21, 0x08, 0xF0, 0x8F, 0x19, 0xA9, 0xD0};
    return pso.hasHash && (pso.shaderHash == construct || pso.shaderHash == constructPt);
}

bool TryResolveAmbientTableView(
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    ID3D12DescriptorHeap* viewHeap,
    UINT descriptorIncrement,
    UINT viewHeapSize,
    const std::array<AmbientBoundTable, 4u>& ambientTables,
    pc_compat::ScarlettTranslatedAmbientPass::TableSlotRef slotRef,
    bool expectUav,
    D3D12_RESOURCE_DESC& outResDesc,
    DXGI_FORMAT& outViewFormat,
    D3D12_GPU_DESCRIPTOR_HANDLE& outGpuHandle,
    ComPtr<ID3D12Resource>* outResource = nullptr) noexcept
{
    outResDesc = {};
    outViewFormat = DXGI_FORMAT_UNKNOWN;
    outGpuHandle = {};
    if (outResource) {
        outResource->Reset();
    }
    if (!descriptors || !viewHeap || descriptorIncrement == 0u ||
        slotRef.rootParam >= ambientTables.size()) {
        return false;
    }
    const AmbientBoundTable& tbl = ambientTables[slotRef.rootParam];
    const UINT descIdx = slotRef.DescriptorIndex();
    if (!tbl.bound || tbl.titleHandle < 0x10000ull ||
        descIdx >= tbl.resolvedCount ||
        UINT64{tbl.heapIndex} + UINT64{descIdx} >= UINT64{viewHeapSize}) {
        return false;
    }
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    Bridge::CpuMirrorToken tok{};
    if (!pc_compat::detail::SehCopyCurrentProcessMemory(
            &tok,
            reinterpret_cast<const std::byte*>(static_cast<UINT_PTR>(tbl.titleHandle)) +
                static_cast<SIZE_T>(descIdx) * sizeof(Bridge::CpuMirrorToken),
            sizeof(tok))) {
        return false;
    }
    if (tok.magic != Bridge::kCpuMirrorTokenMagic) {
        return false;
    }
    ComPtr<ID3D12Resource> res;
    if (expectUav) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        descriptors->InspectCpuMirrorUav(tok, uavDesc, res);
        if (!res) {
            return false;
        }
        outResDesc = res->GetDesc();
        outViewFormat = (uavDesc.Format != DXGI_FORMAT_UNKNOWN) ? uavDesc.Format : outResDesc.Format;
    } else {
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        descriptors->InspectCpuMirrorSrv(tok, srvDesc, res);
        if (!res) {
            return false;
        }
        outResDesc = res->GetDesc();
        outViewFormat = (srvDesc.Format != DXGI_FORMAT_UNKNOWN) ? srvDesc.Format : outResDesc.Format;
    }
    if (outResource) {
        *outResource = res;
    }
    const D3D12_GPU_DESCRIPTOR_HANDLE heapStart = viewHeap->GetGPUDescriptorHandleForHeapStart();
    outGpuHandle.ptr =
        heapStart.ptr + UINT64{tbl.heapIndex + descIdx} * UINT64{descriptorIncrement};
    return outGpuHandle.ptr != 0ull;
}

struct OptDirectUavShadowTable {
    UINT64 titleHandle = 0ull;
    UINT count = 0u;
    OptComputeListState::TableCacheEntry* cacheEntry = nullptr;
};

void CollectAndSyncOptUavShadows(
    ScarlettCommandList* self,
    ID3D12GraphicsCommandList* desktop,
    const UmaBufferRefreshContext& tableRefreshCtx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    bool isComputeQueueList,
    const std::array<const pc_compat::ScarlettDescriptorBridge::DynamicTableLease*, 16u>& uavShadowLeases,
    UINT uavShadowLeaseCount,
    const std::array<OptDirectUavShadowTable, 16u>& directTables,
    UINT directTableCount,
    std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry>& directScratch,
    std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry>& directTmp,
    std::array<const pc_compat::ScarlettDescriptorBridge::UavShadowEntry*, 32u>& outEntries,
    UINT& outCount) noexcept
{
    outCount = 0u;
    directScratch.clear();
    directTmp.clear();
    if (!descriptors || (uavShadowLeaseCount == 0u && directTableCount == 0u)) {
        return;
    }
    for (UINT di = 0u; di < directTableCount; ++di) {
        const auto& table = directTables[di];
        auto& scratch = di == 0u ? directScratch : directTmp;
        const UINT found = descriptors->CollectUavShadowsForGpuRange(
            D3D12_GPU_DESCRIPTOR_HANDLE{table.titleHandle}, table.count, scratch);
        auto* const cached = table.cacheEntry;
        if (cached && cached->valid && cached->isDirectVisible &&
            cached->titleHandle == table.titleHandle && cached->resolvedCount == table.count) {
            cached->uavShadowChecked = true;
            cached->hasDirectUavShadows = found != 0u;
        }
        if (di != 0u && found > 0u) {
            try {
                for (auto& item : directTmp) {
                    directScratch.push_back(std::move(item));
                }
            } catch (...) {
            }
            directTmp.clear();
        }
    }
    auto preSyncEntry = [&](const pc_compat::ScarlettDescriptorBridge::UavShadowEntry& entry) noexcept {
        ID3D12Resource* const shadowRes = entry.shadowResource.Get();
        ID3D12Resource* const srcRes = entry.sourceNativeResource.Get();
        if (!shadowRes || !srcRes || shadowRes == srcRes) {
            return;
        }
        if (isComputeQueueList) {
            if (entry.isDepthStencil) {
                return;
            }
            const D3D12_RESOURCE_DESC srcDesc = srcRes->GetDesc();
            if ((srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
                srcDesc.SampleDesc.Count > 1u) {
                return;
            }
        }
        for (UINT k = 0u; k < outCount; ++k) {
            const auto* prev = outEntries[k];
            if (pc_compat::scarlett_compute::IsSameComputeShadowCopy(*prev, entry)) {
                return;
            }
        }
        if (outCount >= outEntries.size()) {
            return;
        }
        const bool isBufShadow = (shadowRes->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
        if (isBufShadow && self && self->resourceRegistry) {
            pc_compat::ScarlettResourceAddressRegistry::SpanMetadata srcMeta{};
            if (self->resourceRegistry->TryPeekByNativeMetadata(srcRes, srcMeta) &&
                srcMeta.baseAddress != 0ull && srcMeta.backingBytes != 0ull) {
                const UINT64 refreshLen = (entry.copyByteSize != 0ull)
                    ? entry.copyByteSize
                    : ((srcMeta.backingBytes > entry.srcByteOffset)
                           ? (srcMeta.backingBytes - entry.srcByteOffset)
                           : 0ull);
                // RefreshUmaBufferRange subtracts GPU-owned spans even when this
                // view straddles a GPU write and still has CPU-owned input bytes.
                if (refreshLen > 0ull && entry.srcByteOffset < srcMeta.backingBytes) {
                    (void)RefreshUmaBufferRange(
                        tableRefreshCtx, srcRes, srcMeta.baseAddress, srcMeta.backingBytes,
                        entry.srcByteOffset, refreshLen);
                }
            }
        }
        if (pc_compat::scarlett_compute::RecordComputeShadowCopy(
                *descriptors, desktop, entry, self->computeRecording.UmaPoolStateBeforeCopy(srcRes),
                true, self->transferResources)) {
            outEntries[outCount++] = &entry;
        }
    };
    for (UINT li = 0u; li < uavShadowLeaseCount; ++li) {
        for (const auto& entry : uavShadowLeases[li]->UavShadows()) {
            preSyncEntry(entry);
        }
    }
    for (const auto& entry : directScratch) {
        preSyncEntry(entry);
    }
}

bool TryRecordTranslatedComputeOptimized(
    ScarlettCommandList* self,
    std::span<ID3D12DescriptorHeap* const> activeDesktopHeaps,
    const OptTranslatedComputeExec& execIn,
    bool mockEnabled,
    ComputeRootVaResolveContext& resolveCtx,
    const UmaBufferRefreshContext& tableRefreshCtx,
    pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport& outReport,
    bool* outMayMutateLiveBatchInputs = nullptr) noexcept
{
    using Rec = pc_compat::scarlett_compute::ComputeCommandRecording;
    using Outcome = Rec::DispatchOutcome;
    if (!self || !self->desktop) {
        return false;
    }
    const auto& activePso = self->computeRecording.ActivePso();
    const auto& activeRoot = self->computeRecording.ActiveRoot();
    if (!activePso || activePso->pendingTranslation || !activePso->pipeline ||
        !activePso->translatedPlan || !activePso->translatedRoot ||
        !activeRoot || !activeRoot->root ||
        !activePso->root || activePso->root.Get() != activeRoot->root.Get()) {
        return false;
    }

    ID3D12GraphicsCommandList* const desktop = self->desktop.Get();
    const pc_compat::ScarlettDescriptorBridge* const descriptors = self->descriptors.get();
    const auto& plan = *activePso->translatedPlan;
    auto& counters = pc_compat::scarlett_compute::GetComputeDispatchCounters();
    auto& translatedCounters = pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters();

    auto traceEvent = [&plan, &translatedCounters](bool recorded, const char* reason) noexcept {
        auto& count = recorded ? translatedCounters.recorded : translatedCounters.skipped;
        const auto n = count.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
        if ((n <= 16ull || std::has_single_bit(n)) && pc_compat::TraceEnabled()) {
            const auto& hash = plan.sourceSha256;
            pc_compat::Trace(
                "[pc_compat][translated-compute] %s reason=%s sha256=%02X%02X%02X%02X%02X%02X%02X%02X",
                recorded ? "exec" : "skip", reason,
                unsigned(hash[0]), unsigned(hash[1]), unsigned(hash[2]), unsigned(hash[3]),
                unsigned(hash[4]), unsigned(hash[5]), unsigned(hash[6]), unsigned(hash[7]));
        }
    };
    auto rejectOrMock = [&](
        const char* reason,
        std::atomic<UINT64>* skipCounter = nullptr,
        UINT failedParamIndex = UINT_MAX,
        D3D12_ROOT_PARAMETER_TYPE failedParamType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
        UINT64 failedTitleVa = 0ull) noexcept -> bool {
        traceEvent(false, reason);
        const bool isUnbound = (skipCounter == &counters.skippedUnboundParam);
        const bool isRootVa = (skipCounter == &counters.skippedUnbackedRootVa);
        if (mockEnabled) {
            if (skipCounter) {
                skipCounter->fetch_add(1ull, std::memory_order_relaxed);
            }
            outReport = Rec::DispatchReport{
                Outcome::DiagnosticMock, S_OK, reason,
                failedParamIndex, failedParamType, failedTitleVa, isUnbound, isRootVa};
            return true;
        }
        counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
        outReport = Rec::DispatchReport{
            Outcome::StrictRejected, E_NOTIMPL, reason,
            failedParamIndex, failedParamType, failedTitleVa, isUnbound, isRootVa};
        return true;
    };

    UINT groupsX = execIn.groupsX;
    UINT groupsY = execIn.groupsY;
    UINT groupsZ = execIn.groupsZ;
    bool convertedThreadDims = false;
    if (execIn.isIndirect) {
        if (!execIn.cmdSig || !execIn.argBuffer || execIn.maxCount == 0u) {
            return rejectOrMock("translated-invalid-indirect-args", &counters.skippedUnbackedRootVa);
        }
    } else {
        if ((execIn.dispatchFlags & pc_compat::scarlett_compute::kScarlettDispatchFlagThreadDimensions) != 0u &&
            pc_compat::scarlett_compute::DispatchThreadDimensionsEnabled()) {
            const auto dims = pc_compat::scarlett_compute::ResolveTranslatedComputeThreadGroupDimensions(plan);
            if (dims[0] > 0u && dims[1] > 0u && dims[2] > 0u) {
                groupsX = pc_compat::scarlett_compute::DivideRoundUpU32(execIn.groupsX, dims[0]);
                groupsY = pc_compat::scarlett_compute::DivideRoundUpU32(execIn.groupsY, dims[1]);
                groupsZ = pc_compat::scarlett_compute::DivideRoundUpU32(execIn.groupsZ, dims[2]);
                convertedThreadDims = true;
                translatedCounters.threadDimensionsConverted.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                translatedCounters.threadDimensionsMissing.fetch_add(1ull, std::memory_order_relaxed);
                return rejectOrMock("translated-missing-thread-group-dimensions");
            }
        }
        // Do not truncate a dispatch: the omitted groups may produce data read
        // by the next pass. The caller must translate oversized grids exactly.
        if (groupsX == 0u || groupsY == 0u || groupsZ == 0u) {
            return rejectOrMock("translated-zero-thread-groups", &counters.skippedUnbackedRootVa);
        }
        if (groupsX > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION ||
            groupsY > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION ||
            groupsZ > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION) {
            return rejectOrMock("translated-group-dimension-limit", &counters.skippedUnbackedRootVa);
        }
        const UINT64 totalGroups =
            static_cast<UINT64>(groupsX) * static_cast<UINT64>(groupsY) * static_cast<UINT64>(groupsZ);
        if (totalGroups > 0x01000000ull) {
            return rejectOrMock("translated-excessive-thread-groups", &counters.skippedUnbackedRootVa);
        }
    }

    OptComputeListState* const statePtr = AcquireOptComputeListState(self, desktop);
    if (!statePtr) {
        return false;
    }
    OptComputeListState& state = *statePtr;
    const UINT heapCount = static_cast<UINT>(activeDesktopHeaps.size());
    ID3D12DescriptorHeap* const hk0 = (heapCount > 0u) ? activeDesktopHeaps[0] : nullptr;
    ID3D12DescriptorHeap* const hk1 = (heapCount > 1u) ? activeDesktopHeaps[1] : nullptr;
    if (heapCount != state.heapCount || hk0 != state.heapKey0 || hk1 != state.heapKey1) {
        ID3D12DescriptorHeap* newViewHeap = nullptr;
        UINT newViewHeapNumDescriptors = 0u;
        ID3D12DescriptorHeap* newSamplerHeap = nullptr;
        for (auto* heap : activeDesktopHeaps) {
            if (!heap) {
                continue;
            }
            const auto desc = heap->GetDesc();
            if ((desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0) {
                if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                    newViewHeap = heap;
                    newViewHeapNumDescriptors = desc.NumDescriptors;
                } else if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
                    newSamplerHeap = heap;
                }
            }
        }
        state.heapCount = heapCount;
        state.heapKey0 = hk0;
        state.heapKey1 = hk1;
        if (state.viewHeap != newViewHeap) {
            state.strideBridge = nullptr;
            state.liveStride = nullptr;
            state.bindSame.valid = false;
        }
        if (state.samplerHeap != newSamplerHeap) {
            state.bindSame.valid = false;
        }
        state.viewHeap = newViewHeap;
        state.viewHeapNumDescriptors = newViewHeapNumDescriptors;
        state.samplerHeap = newSamplerHeap;
    }
    if (!state.viewHeap) {
        translatedCounters.skipHeap.fetch_add(1ull, std::memory_order_relaxed);
        return rejectOrMock("translated-missing-bindless-heap", &counters.skippedUnresolvedTable);
    }
    if ((plan.viewHeapLimit != 0u && plan.viewHeapLimit >= state.viewHeapNumDescriptors) ||
        (plan.rawViewsBase != 0u &&
         (plan.rawViewsBase <= (plan.viewHeapLimit != 0u ? plan.viewHeapLimit : (plan.rawViewsBase - 1u)) ||
          UINT64{plan.rawViewsBase} + UINT64{plan.viewHeapLimit != 0u ? plan.viewHeapLimit : (plan.rawViewsBase - 1u)} >=
              UINT64{state.viewHeapNumDescriptors}))) {
        translatedCounters.skipHeap.fetch_add(1ull, std::memory_order_relaxed);
        return rejectOrMock("translated-incompatible-view-heap", &counters.skippedUnresolvedTable);
    }

    const bool isComputeQueueList = state.isComputeQueueList;
    const bool indexesGlobalHeap =
        (plan.cs.featureMask & pc_compat::translated_shader_cache::kFeatDirectHeap) != 0u;
    const UINT64 curDesktopEpoch = self->computeRecording.DesktopStateEpoch();
    const uint64_t curDirectMirrorEpoch = descriptors ? descriptors->DirectMirrorCacheEpoch() : 0ull;
    state.EnsureUavResCacheEpoch(descriptors, curDirectMirrorEpoch);
    const UINT rawThreadsX = (!execIn.isIndirect && convertedThreadDims) ? execIn.groupsX : 0u;
    const auto ambientRole =
        (activePso->ambientRole != pc_compat::translated_shader_cache::AmbientPassRole::None)
            ? activePso->ambientRole
            : plan.ambientRole;
    const bool hasAmbientHook =
        !execIn.isIndirect &&
        ambientRole != pc_compat::translated_shader_cache::AmbientPassRole::None &&
        pc_compat::ScarlettTranslatedAmbientPass::ShouldRunForBvhState(self->bvhRaytracingActive);
    const bool tracksBvhBuild = !execIn.isIndirect && self->bvhRaytracingActive &&
        self->translatedPageDirectory && IsBvh4Constructor(*activePso);
    const bool readsBvhState = self->bvhRaytracingActive &&
        std::any_of(plan.cs.userData.begin(), plan.cs.userData.end(), [](const auto& entry) {
            return entry.rootKind == pc_compat::translated_shader_cache::kRootKindOther &&
                   entry.otherCode == pc_compat::translated_shader_cache::kUserBvhEmpty;
        });
    if (!execIn.isIndirect && !indexesGlobalHeap && !plan.memory.Required() && !hasAmbientHook &&
        !tracksBvhBuild && !readsBvhState &&
        TryDispatchBindSameFast(
            self, desktop, state, *activePso, *activeRoot, plan,
            groupsX, groupsY, groupsZ, rawThreadsX,
            curDesktopEpoch, resolveCtx.registryEpoch, curDirectMirrorEpoch)) {
        const char* const okReason = plan.strides.Required()
            ? "zero-stride-fallback"
            : "translated-cache-dispatch";
        outReport = Rec::DispatchReport{
            Outcome::RecordedNative, S_OK, okReason,
            UINT_MAX, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, 0ull, false, false,
            groupsX, groupsY, groupsZ, convertedThreadDims};
        return true;
    }

    ID3D12DescriptorHeap* fallbackSamplerHeap = nullptr;
    if (!state.samplerHeap) {
        ID3D12Device* dev = resolveCtx.desktopDevice;
        ComPtr<ID3D12Device> fallbackDev;
        if (!dev && SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
            dev = fallbackDev.Get();
        }
        if (dev) {
            fallbackSamplerHeap = self->computeRecording.AcquireFallbackSamplerHeap(dev);
        }
        if (!fallbackSamplerHeap) {
            translatedCounters.skipHeap.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-missing-bindless-heap", &counters.skippedUnresolvedTable);
        }
    }

    if (self->dynamicTableLeasesGeneration != self->recordingGeneration) {
        self->dynamicTableLeases.clear();
        self->dynamicTableLeasesGeneration = self->recordingGeneration;
    }
    const size_t leasesBefore = self->dynamicTableLeases.size();
    const bool anyRootBindingStaged = self->computeRecording.HasAnyStagedRootBinding();

    enum class UdFailSubcase : UINT8 {
        None = 0u,
        Const,
        TableUnbound,
        TableResolve,
        TableHeapBound,
        TableLimit,
    };
    UdFailSubcase udFailSubcase = UdFailSubcase::None;
    std::array<uint32_t, pc_compat::translated_shader_cache::kMaxUserDataDwords> udDwords{};
    uint32_t udCount = 0u;
    uint8_t failedUdSlot = 0u;
    const char* udFailReason = "translated-userdata-failed";
    const char* tableFailure = nullptr;
    HRESULT udTableResolveHr = S_OK;
    UINT failedRequestedCount = 0u;
    UINT failedHalfSpan = 0u;

    std::array<OptResolvedTableInfo, 16u> dispatchTables{};
    UINT dispatchTableCount = 0u;
    std::array<AmbientBoundTable, 4u> ambientTables{};
    std::array<ID3D12Resource*, 32u> uavBarrierResources{};
    UINT uavBarrierResCount = 0u;
    bool uavResOverflow = false;
    bool hasUnresolvedTableUav = false;
    bool anyUnscannedViewTable = false;
    std::array<const pc_compat::ScarlettDescriptorBridge::DynamicTableLease*, 16u> uavShadowLeases{};
    UINT uavShadowLeaseCount = 0u;
    std::array<OptDirectUavShadowTable, 16u> directUavShadowTables{};
    UINT directUavShadowTableCount = 0u;
    std::array<ID3D12Resource*, 16u> dispatchBoundAliasTwins{};
    UINT dispatchBoundAliasTwinCount = 0u;
    std::array<ID3D12Resource*, 16u> dispatchWrittenAliasSources{};
    UINT dispatchWrittenAliasSourceCount = 0u;
    const auto& aliasReg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    const bool hasActiveAliasTwins = aliasReg.HasActiveTwins();
    const UINT64 curAliasCreateSeq = aliasReg.CreationEpoch();

    bool bindSameEligible =
        !execIn.isIndirect && !indexesGlobalHeap && fallbackSamplerHeap == nullptr && !hasAmbientHook;
    std::array<OptComputeListState::BindSameTable, OptComputeListState::kMaxBindSameTables> candBindSameTables{};
    UINT candBindSameTableCount = 0u;

    auto addUavBarrierResource = [&](ID3D12Resource* res) noexcept {
        if (!res) {
            return;
        }
        for (UINT k = 0u; k < uavBarrierResCount; ++k) {
            if (uavBarrierResources[k] == res) {
                return;
            }
        }
        if (uavBarrierResCount < uavBarrierResources.size()) {
            uavBarrierResources[uavBarrierResCount++] = res;
        } else {
            uavResOverflow = true;
        }
    };
    auto addUavShadowLease = [&](const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lp) noexcept {
        if (!lp || lp->UavShadows().empty()) {
            return;
        }
        for (UINT k = 0u; k < uavShadowLeaseCount; ++k) {
            if (uavShadowLeases[k] == lp) {
                return;
            }
        }
        if (uavShadowLeaseCount < uavShadowLeases.size()) {
            uavShadowLeases[uavShadowLeaseCount++] = lp;
        }
    };
    auto addDirectUavShadowTable = [&](UINT64 handle, UINT count,
                                       OptComputeListState::TableCacheEntry* cacheEntry = nullptr) noexcept {
        if (handle == 0ull || count == 0u) {
            return;
        }
        for (UINT k = 0u; k < directUavShadowTableCount; ++k) {
            if (directUavShadowTables[k].titleHandle == handle) {
                if (count > directUavShadowTables[k].count) {
                    directUavShadowTables[k].count = count;
                }
                if (!directUavShadowTables[k].cacheEntry && cacheEntry) {
                    directUavShadowTables[k].cacheEntry = cacheEntry;
                }
                return;
            }
        }
        if (directUavShadowTableCount < directUavShadowTables.size()) {
            directUavShadowTables[directUavShadowTableCount++] =
                OptDirectUavShadowTable{handle, count, cacheEntry};
        }
    };
    auto recordTableScanUavs = [&](const OptComputeTableScan& s,
                                   std::array<ID3D12Resource*, 8u>* outCachedRes = nullptr,
                                   UINT* outCachedCount = nullptr,
                                   bool* outCachedOverflow = nullptr,
                                   bool* outCachedValid = nullptr) noexcept {
        if (outCachedCount) {
            *outCachedCount = 0u;
        }
        if (outCachedOverflow) {
            *outCachedOverflow = false;
        }
        if (outCachedValid) {
            *outCachedValid = false;
        }
        if (!s.hasUavToken) {
            if (outCachedValid) {
                *outCachedValid = true;
            }
            return;
        }
        bool allResolved = !s.uavSlotsOverflow;
        if (s.uavSlotsOverflow) {
            hasUnresolvedTableUav = true;
            if (outCachedOverflow) {
                *outCachedOverflow = true;
            }
        }
        UINT cachedCount = 0u;
        for (UINT u = 0u; u < s.uavSlotCount; ++u) {
            const auto& tok = s.uavTokens[u];
            if (ID3D12Resource* const cachedUav = state.FindCachedUavRes(tok)) {
                addUavBarrierResource(cachedUav);
                if (outCachedRes && cachedCount < outCachedRes->size()) {
                    (*outCachedRes)[cachedCount++] = cachedUav;
                }
                continue;
            }
            ComPtr<ID3D12Resource> uavRes;
            bool isNull = false;
            if (!pc_compat::scarlett_compute::ResolveComputeUavTokenResource(
                    descriptors, tok, uavRes, isNull)) {
                hasUnresolvedTableUav = true;
                allResolved = false;
                continue;
            }
            if (!isNull && uavRes) {
                if (!self->computeRecording.RetainExternalObject(uavRes.Get())) {
                    hasUnresolvedTableUav = true;
                    allResolved = false;
                    continue;
                }
                state.StoreCachedUavRes(tok, uavRes.Get());
                addUavBarrierResource(uavRes.Get());
                if (outCachedRes && cachedCount < outCachedRes->size()) {
                    (*outCachedRes)[cachedCount++] = uavRes.Get();
                }
            }
        }
        if (outCachedCount) {
            *outCachedCount = cachedCount;
        }
        if (outCachedValid) {
            *outCachedValid = allResolved;
        }
    };
    auto maybeRefreshTableUma = [&](UINT64 titleHandle, UINT resolvedCount,
                                    const OptComputeTableScan* scan) noexcept {
        if (!tableRefreshCtx.resourceRegistry || !descriptors) {
            return;
        }
        UINT scanCount = resolvedCount;
        uint64_t dLo = 0ull;
        uint64_t dHi = 0ull;
        if (scan && scan->valid) {
            scanCount = (scan->populatedEnd > 0u) ? (std::min)(scan->populatedEnd, resolvedCount) : resolvedCount;
            if (scanCount == 0u) {
                return;
            }
            // RefreshTranslatedTableUmaBuffers only inspects kCpuMirrorKindSrv / kCpuMirrorKindLazySrv
            // tokens within [0, umaWindow), where umaWindow is 256 for tableCount > 1024 and
            // min(tableCount, 512) otherwise; non-token slots, CBVs, UAVs, and trailing slots are no-ops.
            const UINT umaWindow = (scanCount > 1024u) ? 256u : (std::min)(scanCount, 512u);
            if (!scan->hasSrvOrLazySrvToken && scan->scannedCount >= umaWindow) {
                return;
            }
            if (umaWindow <= 64u) {
                if (scan->umaSrv64Count == 0u) {
                    return;
                }
                if (umaWindow >= scan->umaSrvLastSlot64) {
                    if (state.AlreadyRefreshedUmaBySrvDigest(
                            scan->umaSrv64Count, scan->umaSrv64DigestLo, scan->umaSrv64DigestHi,
                            curDirectMirrorEpoch, resolveCtx.registryEpoch)) {
                        return;
                    }
                    ScopedPhaseTimer subTblUma(GetPhaseProfileCounters().computeSubTblUmaTicks);
                    (void)RefreshTranslatedTableUmaBuffers(
                        tableRefreshCtx, descriptors, titleHandle, scan->umaSrvLastSlot64);
                    state.RecordUmaRefreshBySrvDigest(
                        scan->umaSrv64Count, scan->umaSrv64DigestLo, scan->umaSrv64DigestHi,
                        curDirectMirrorEpoch, resolveCtx.registryEpoch);
                    return;
                }
            } else if (umaWindow <= 128u) {
                if (scan->umaSrv128Count == 0u) {
                    return;
                }
                if (umaWindow >= scan->umaSrvLastSlot128) {
                    if (state.AlreadyRefreshedUmaBySrvDigest(
                            scan->umaSrv128Count, scan->umaSrv128DigestLo, scan->umaSrv128DigestHi,
                            curDirectMirrorEpoch, resolveCtx.registryEpoch)) {
                        return;
                    }
                    ScopedPhaseTimer subTblUma(GetPhaseProfileCounters().computeSubTblUmaTicks);
                    (void)RefreshTranslatedTableUmaBuffers(
                        tableRefreshCtx, descriptors, titleHandle, scan->umaSrvLastSlot128);
                    state.RecordUmaRefreshBySrvDigest(
                        scan->umaSrv128Count, scan->umaSrv128DigestLo, scan->umaSrv128DigestHi,
                        curDirectMirrorEpoch, resolveCtx.registryEpoch);
                    return;
                }
            }
            if (scanCount == scan->populatedEnd && scan->populatedEnd > 0u) {
                dLo = scan->populatedDigestLo;
                dHi = scan->populatedDigestHi;
            } else {
                dLo = scan->tokenDigestLo;
                dHi = scan->tokenDigestHi;
            }
        }
        const bool canMemoize = scan && scan->valid;
        if (canMemoize && state.AlreadyRefreshedUma(
                titleHandle, scanCount, dLo, dHi, curDirectMirrorEpoch, resolveCtx.registryEpoch)) {
            return;
        }
        ScopedPhaseTimer subTblUma(GetPhaseProfileCounters().computeSubTblUmaTicks);
        (void)RefreshTranslatedTableUmaBuffers(tableRefreshCtx, descriptors, titleHandle, scanCount);
        if (canMemoize) {
            state.RecordUmaRefresh(
                titleHandle, scanCount, dLo, dHi, curDirectMirrorEpoch, resolveCtx.registryEpoch);
        }
    };
    auto recordBindSameTableCandidate = [&](UINT64 titleHandle, UINT resolvedCount,
                                            const OptComputeTableScan& scan,
                                            size_t leaseIdx,
                                            const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* leasePtr,
                                            bool isDirectVis) noexcept {
        if (!bindSameEligible) {
            return;
        }
        if (!scan.valid || !scan.cacheable ||
            (scan.hasCbvToken && scan.cbvSliceCount > OptComputeListState::kMaxBindSameCbvSlices) ||
            candBindSameTableCount >= OptComputeListState::kMaxBindSameTables) {
            bindSameEligible = false;
            return;
        }
        const UINT verifyCount = (resolvedCount <= 64u)
            ? resolvedCount
            : (std::min)(resolvedCount, (std::max)(scan.populatedEnd, 64u));
        if (verifyCount == 0u || verifyCount > 256u) {
            bindSameEligible = false;
            return;
        }
        uint64_t pLo = 0ull;
        uint64_t pHi = 0ull;
        if (verifyCount == scan.scannedCount) {
            pLo = scan.tokenDigestLo;
            pHi = scan.tokenDigestHi;
        } else if (verifyCount == 64u && scan.scannedCount >= 64u) {
            pLo = scan.prefix64Lo;
            pHi = scan.prefix64Hi;
        } else if (verifyCount == scan.populatedEnd && scan.populatedEnd > 0u) {
            pLo = scan.populatedDigestLo;
            pHi = scan.populatedDigestHi;
        } else if (!HashOptTableTokenPrefix(titleHandle, verifyCount, pLo, pHi)) {
            bindSameEligible = false;
            return;
        }
        auto& bt = candBindSameTables[candBindSameTableCount++];
        bt = {};
        bt.titleHandle = titleHandle;
        bt.verifyCount = verifyCount;
        bt.prefixDigestLo = pLo;
        bt.prefixDigestHi = pHi;
        bt.leaseIndex = leaseIdx;
        bt.leasePtr = leasePtr;
        bt.isDirectVisible = isDirectVis;
        bt.hasCbv = scan.hasCbvToken;
        if (scan.hasCbvToken) {
            bt.cbvSliceCount = scan.cbvSliceCount;
            for (UINT ci = 0u; ci < scan.cbvSliceCount; ++ci) {
                bt.cbvSlices[ci] = scan.cbvSlices[ci];
            }
            bt.cbvDigestLo = scan.cbvDigestLo;
            bt.cbvDigestHi = scan.cbvDigestHi;
        }
    };

    bool hasViewAddrSpecialUd = false;
    bool hasDispatchThreadsXUd = false;
    for (const auto& u : plan.cs.userData) {
        if (u.rootKind == pc_compat::translated_shader_cache::kRootKindOther) {
            if (u.otherCode == pc_compat::translated_shader_cache::kUserViewAddressLo ||
                u.otherCode == pc_compat::translated_shader_cache::kUserViewAddressHi) {
                hasViewAddrSpecialUd = true;
            } else if (u.otherCode == pc_compat::translated_shader_cache::kUserDispatchThreadsX) {
                hasDispatchThreadsXUd = true;
            }
        }
    }
    if (hasViewAddrSpecialUd) {
        bindSameEligible = false;
    }

    OptSpecialUdHelper specialHelper{self};
    pc_compat::translated_shader_cache::SpecialUserDataContext specialCtx{};
    specialCtx.context = &specialHelper;
    specialCtx.resolveViewAddress = &OptSpecialUdHelper::ResolveViewAddress;
    specialCtx.resolveViewBias = &OptSpecialUdHelper::ResolveViewBias;
    specialCtx.resolveRootAddress = &OptSpecialUdHelper::ResolveRootAddress;
    specialCtx.dispatchThreadsX = rawThreadsX;
    specialCtx.bvhEmpty = !readsBvhState || !self->translatedPageDirectory ||
        !self->translatedPageDirectory->HasCompletedBvhBuild();

    pc_compat::translated_shader_cache::TranslatedPageDirectoryBinding memBinding{};
    pc_compat::ScarlettTranslatedPageDirectory::BvhBuildCompletionTicket slotMemoryBvhCompletion{};
    uint64_t smallSlotMemoryWriteVa = 0ull;
    if (plan.memory.Required()) {
        bindSameEligible = false;
        auto* pageDir = self->translatedPageDirectory.get();
        if (!pageDir || !descriptors ||
            !EnsureHeapRegisteredWithPageDirectory(pageDir, self->descriptors.get(), state.viewHeap)) {
            if (execIn.isIndirect) {
                translatedCounters.skipSlotMemoryIndirect.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                translatedCounters.skipSlotMemoryDirect.fetch_add(1ull, std::memory_order_relaxed);
            }
            return rejectOrMock("slot-memory-heap-unavailable", &counters.skippedUnbackedRootVa);
        }
        std::array<uint64_t, 16u> rootAddrs{};
        size_t rootAddrCount = 0u;
        std::array<uint64_t, 16u> writtenAddrs{};
        size_t writtenAddrCount = 0u;
        auto appendUniqueAddr = [](std::array<uint64_t, 16u>& arr, size_t& count, uint64_t addr) noexcept {
            if (addr == 0ull || count >= arr.size()) {
                return;
            }
            for (size_t i = 0u; i < count; ++i) {
                if (arr[i] == addr) {
                    return;
                }
            }
            arr[count++] = addr;
        };
        auto isRootSlotUav = [&](uint8_t slot, D3D12_ROOT_PARAMETER_TYPE stagedType) noexcept -> bool {
            if (stagedType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                return true;
            }
            return activeRoot &&
                   slot < activeRoot->params.size() &&
                   activeRoot->params[slot].type == D3D12_ROOT_PARAMETER_TYPE_UAV;
        };
        for (const auto& rd : plan.rootDescriptors) {
            const auto staged = self->computeRecording.GetStagedRootDescriptor(rd.titleSlot);
            if (staged.bound && staged.titleVa != 0ull) {
                appendUniqueAddr(rootAddrs, rootAddrCount, staged.titleVa);
                if (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV ||
                    isRootSlotUav(rd.titleSlot, staged.type)) {
                    appendUniqueAddr(writtenAddrs, writtenAddrCount, staged.titleVa);
                }
            }
        }
        // Translated kFeatSlotMemory builders lower title root descriptors into
        // kUserRootAddressLo/Hi (and ray-traversal shaders lower table views into
        // kUserViewAddressLo/Hi), leaving plan.rootDescriptors empty. Inspect both
        // to open UAV bindings for writes and map referenced pages.
        bool hasRootAddrUd = false;
        bool hasViewAddrUd = false;
        bool hasTableUd = false;
        uint64_t seenRootAddrSlotMask = 0ull;
        for (const auto& u : plan.cs.userData) {
            if (u.rootKind == pc_compat::translated_shader_cache::kRootKindTable) {
                hasTableUd = true;
            } else if (u.rootKind == pc_compat::translated_shader_cache::kRootKindOther) {
                if (u.otherCode == pc_compat::translated_shader_cache::kUserRootAddressLo ||
                    u.otherCode == pc_compat::translated_shader_cache::kUserRootAddressHi) {
                    hasRootAddrUd = true;
                    const uint64_t slotBit = (u.slot < 64u) ? (uint64_t{1} << u.slot) : 0ull;
                    if (slotBit == 0ull || (seenRootAddrSlotMask & slotBit) == 0ull) {
                        seenRootAddrSlotMask |= slotBit;
                        const auto staged = self->computeRecording.GetStagedRootDescriptor(u.slot);
                        if (staged.bound && staged.titleVa != 0ull) {
                            appendUniqueAddr(rootAddrs, rootAddrCount, staged.titleVa);
                            if (isRootSlotUav(u.slot, staged.type)) {
                                appendUniqueAddr(writtenAddrs, writtenAddrCount, staged.titleVa);
                            }
                        }
                    }
                } else if (u.otherCode == pc_compat::translated_shader_cache::kUserViewAddressLo) {
                    hasViewAddrUd = true;
                    uint64_t viewVa = 0ull;
                    if (OptSpecialUdHelper::ResolveViewAddress(&specialHelper, u.slot, u.dword, viewVa) &&
                        viewVa != 0ull) {
                        appendUniqueAddr(rootAddrs, rootAddrCount, viewVa);
                        const auto stagedTbl = self->computeRecording.GetStagedTable(u.slot);
                        if (stagedTbl.bound && IsTableSlotCpuMirrorUav(stagedTbl.titleHandle, u.dword)) {
                            appendUniqueAddr(writtenAddrs, writtenAddrCount, viewVa);
                        }
                    }
                } else if (u.otherCode == pc_compat::translated_shader_cache::kUserViewAddressHi) {
                    hasViewAddrUd = true;
                }
            }
        }
        const bool isBuilderDispatch =
            (writtenAddrCount > 0u) ||
            (hasRootAddrUd && !hasViewAddrUd && !hasTableUd) ||
            (!hasTableUd && !hasViewAddrUd && plan.cs.tableSpans.empty());
        if (isBuilderDispatch && writtenAddrCount == 0u && activeRoot) {
            const UINT paramLimit = static_cast<UINT>((std::min)(
                activeRoot->params.size(),
                static_cast<size_t>(pc_compat::scarlett_compute::ComputeCommandRecording::kMaxRootTables)));
            for (UINT slot = 0u; slot < paramLimit; ++slot) {
                const auto staged = self->computeRecording.GetStagedRootDescriptor(slot);
                if (staged.bound && staged.titleVa != 0ull &&
                    isRootSlotUav(static_cast<uint8_t>(slot), staged.type)) {
                    appendUniqueAddr(rootAddrs, rootAddrCount, staged.titleVa);
                    appendUniqueAddr(writtenAddrs, writtenAddrCount, staged.titleVa);
                }
            }
        }
        std::array<uint32_t, 64u> rootConsts{};
        size_t rootConstCount = 0u;
        {
            for (UINT slot = 0u; slot < 8u && rootConstCount < rootConsts.size(); ++slot) {
                const UINT32* ptr = nullptr;
                UINT cnt = 0u;
                if (self->computeRecording.TryGetStagedConstantsPadded(static_cast<uint8_t>(slot), ptr, cnt) && ptr) {
                    // Separate root parameters: never synthesize a 64-bit
                    // pointer from the last dword of one and first of another.
                    const UINT take = (std::min)(cnt, static_cast<UINT>(rootConsts.size() - rootConstCount));
                    for (UINT ci = 0u; ci < take; ++ci) {
                        rootConsts[rootConstCount++] = ptr[ci];
                    }
                    if (rootConstCount < rootConsts.size()) rootConsts[rootConstCount++] = 0u;
                }
            }
        }
        pc_compat::ScarlettTranslatedPageDirectory::DispatchPrepareRequest memReq{};
        memReq.cmdList = desktop;
        memReq.visibleHeap = state.viewHeap;
        memReq.frameIndex = self->activePassShared
            ? (self->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
            : 0ull;
        memReq.rootAddresses = rootAddrs.data();
        memReq.rootAddressCount = rootAddrCount;
        memReq.writtenAddresses = writtenAddrs.data();
        memReq.writtenAddressCount = writtenAddrCount;
        memReq.rootConstants = rootConsts.data();
        memReq.rootConstantCount = rootConstCount;
        memReq.isBuilder = isBuilderDispatch;
        memReq.referencedArenaPages = &self->slotMemoryArenaPages;
        if (tracksBvhBuild) {
            memReq.bvhOutput = pc_compat::FindSlotMemoryBvhBuildOutput(self->computeRecording);
            if (memReq.bvhOutput.titleAddress != 0ull) {
                memReq.bvhCompletion = &slotMemoryBvhCompletion;
            }
        }
        memBinding = pageDir->PrepareForDispatch(memReq);
        const UINT viewHeapSize = state.viewHeapNumDescriptors;
        if (!memBinding.Satisfies(plan.memory, viewHeapSize)) {
            if (execIn.isIndirect) {
                translatedCounters.skipSlotMemoryIndirect.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                translatedCounters.skipSlotMemoryDirect.fetch_add(1ull, std::memory_order_relaxed);
            }
            return rejectOrMock("slot-memory-binding-unsatisfied", &counters.skippedUnbackedRootVa);
        }
        specialCtx.memoryHeapBaseSlot = memBinding.memoryHeapBaseSlot;
        specialCtx.hasMemoryHeapBase = true;
        if (ID3D12Resource* dirRes = pageDir->DirectoryGpuResourceForTesting()) {
            (void)self->computeRecording.RetainExternalObject(dirRes);
        }
        if (ID3D12Resource* faultRes = pageDir->FaultResourceForTesting()) {
            (void)self->computeRecording.RetainExternalObject(faultRes);
        }
        self->slotMemoryUsedInList = true;
        // Size/counter kernels have a single thread and a bounded output.
        // Do not read back large builder or traversal buffers on every dispatch.
        if (!execIn.isIndirect && isBuilderDispatch && writtenAddrCount == 1u &&
            groupsX == 1u && groupsY == 1u && groupsZ == 1u &&
            pc_compat::scarlett_compute::ResolveTranslatedComputeThreadGroupDimensions(plan) ==
                std::array<UINT, 3>{1u, 1u, 1u}) {
            smallSlotMemoryWriteVa = writtenAddrs[0];
            // A native resource uses the existing per-dispatch readback. Raw
            // pages are snapshotted at submission boundaries instead.
            self->slotMemoryRawWritePages.insert(smallSlotMemoryWriteVa >>
                pc_compat::ScarlettTranslatedPageDirectory::kPageShift);
        }
    }

    const bool planHasHalfViews =
        (((plan.featureMask | plan.cs.featureMask) & pc_compat::translated_shader_cache::kFeatHalfViews) != 0u) ||
        plan.cs.HasHalfViews();
    bool halfViewsPreValid = true;
    if (planHasHalfViews) {
        bindSameEligible = false;
        if (!plan.cs.HasHalfViews()) {
            halfViewsPreValid = false;
            udFailSubcase = UdFailSubcase::TableResolve;
            udTableResolveHr = E_INVALIDARG;
            udFailReason = "translated-half-views-missing-metadata";
        } else {
            constexpr UINT kMaxHalfViewSpan = 4096u;
            for (const auto& place : plan.cs.halfViews) {
                if (!place.IsDescriptorSlotAligned()) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    udFailReason = "translated-half-views-unaligned-place";
                    failedUdSlot = place.rootSlot;
                    break;
                }
                bool inUserDataTable = false;
                for (const auto& u : plan.cs.userData) {
                    if (u.rootKind == pc_compat::translated_shader_cache::kRootKindTable &&
                        u.slot == place.rootSlot) {
                        inUserDataTable = true;
                        break;
                    }
                }
                bool isRootDesc = false;
                for (const auto& rd : plan.rootDescriptors) {
                    if (rd.titleSlot == place.rootSlot) {
                        isRootDesc = true;
                        break;
                    }
                }
                const uint32_t relIdx = place.DescriptorIndex();
                if (place.rootSlot >= pc_compat::translated_shader_cache::kMinSyntheticRootSlot ||
                    !inUserDataTable || isRootDesc ||
                    !activeRoot->AcceptsDescriptorTable(place.rootSlot)) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    udFailReason = "translated-half-views-unsupported-slot";
                    failedUdSlot = place.rootSlot;
                    break;
                }
                if (relIdx == UINT32_MAX || relIdx + 1u > kMaxHalfViewSpan ||
                    (plan.viewHeapLimit != 0u && relIdx >= plan.viewHeapLimit)) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableLimit;
                    udFailReason = "translated-half-views-slot-oob";
                    failedUdSlot = place.rootSlot;
                    break;
                }
                const auto staged = self->computeRecording.GetStagedTable(place.rootSlot);
                if (!staged.bound || staged.titleHandle == 0ull) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableUnbound;
                    udFailReason = "translated-half-views-table-unbound";
                    failedUdSlot = place.rootSlot;
                    break;
                }
            }
        }
    }

    const bool udOk = halfViewsPreValid && pc_compat::translated_shader_cache::FillTranslatedUserDataDwords(
        plan.cs,
        [&](uint8_t titleSlot, uint32_t dwordIdx, uint32_t& outVal) noexcept -> bool {
            if (dwordIdx >= pc_compat::scarlett_compute::StagedRootConstants::kMaxDwordsPerParam) {
                udFailSubcase = UdFailSubcase::Const;
                return false;
            }
            const UINT32* ptr = nullptr;
            UINT stagedCount = 0u;
            if (self->computeRecording.TryGetStagedConstantsPadded(titleSlot, ptr, stagedCount) && ptr) {
                outVal = (dwordIdx < stagedCount) ? ptr[dwordIdx] : 0u;
                return true;
            }
            if (anyRootBindingStaged &&
                titleSlot < activeRoot->params.size() &&
                activeRoot->params[titleSlot].type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
                dwordIdx < activeRoot->params[titleSlot].num32BitValues) {
                outVal = 0u;
                return true;
            }
            udFailSubcase = UdFailSubcase::Const;
            return false;
        },
        [&](uint8_t titleSlot, uint32_t& outHeapIndex, bool& outIsSampler) noexcept -> bool {
            const auto stagedTable = self->computeRecording.GetStagedTable(titleSlot);
            if (!stagedTable.bound || !descriptors) {
                udFailSubcase = UdFailSubcase::TableUnbound;
                return false;
            }
            const UINT64 titleHandle = stagedTable.titleHandle;
            const bool boundedTable =
                activeRoot->AcceptsDescriptorTable(titleSlot) &&
                !activeRoot->params[titleSlot].tableHasUnboundedRange &&
                activeRoot->params[titleSlot].tableDescriptorCount != 0u;
            const bool rootHasCbv = activeRoot->TableHasCbvRange(titleSlot);
            const auto shaderSpan = plan.cs.TableSpan(titleSlot);
            constexpr UINT kMaxBoundedFullSpan = 4096u;
            const UINT rawBoundedCount = boundedTable
                ? activeRoot->params[titleSlot].tableDescriptorCount
                : 0u;
            std::array<uint32_t, 64u> halfViewSlots{};
            uint32_t halfViewCount = 0u;
            uint32_t halfRequiredSpan = 0u;
            uint32_t halfUnalignedCount = 0u;
            if (planHasHalfViews) {
                if (!pc_compat::CollectHalfViewRelativeSlotsForTable(
                        plan.cs.halfViews, titleSlot, 0u,
                        halfViewSlots.data(), static_cast<uint32_t>(halfViewSlots.size()),
                        halfViewCount, &halfRequiredSpan, &halfUnalignedCount) ||
                    halfUnalignedCount != 0u) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    tableFailure = "half-view-invalid-places";
                    return false;
                }
            }
            const std::span<const uint32_t> halfViewRelSlots(halfViewSlots.data(), halfViewCount);
            const bool slotHasHalfViews = !halfViewRelSlots.empty();
            if (slotHasHalfViews && (halfRequiredSpan == 0u || halfRequiredSpan > kMaxBoundedFullSpan)) {
                udFailSubcase = UdFailSubcase::TableResolve;
                udTableResolveHr = E_INVALIDARG;
                tableFailure = "half-view-invalid-span";
                return false;
            }
            const uint64_t halfViewSig = pc_compat::ComputeHalfViewOverrideSignature(halfViewRelSlots);
            UINT tableCount = 0u;
            if (shaderSpan.descriptors != 0u) {
                tableCount = (std::min)(shaderSpan.descriptors, kMaxBoundedFullSpan);
            } else if (boundedTable) {
                tableCount = (std::min)(rawBoundedCount, kMaxBoundedFullSpan);
            } else {
                tableCount = activeRoot->EstimateTableDescriptorCount(titleSlot, 64u, kMaxBoundedFullSpan);
            }
            if (slotHasHalfViews) {
                tableCount = (std::max)(tableCount, halfRequiredSpan);
            }
            if (hasAmbientHook) {
                using AP = pc_compat::ScarlettTranslatedAmbientPass;
                using AR = AP::Role;
                UINT minAmbientSlots = 0u;
                if (ambientRole == AR::ScreenSpaceRadiance && titleSlot == AP::kRadianceTarget.rootParam) {
                    minAmbientSlots = AP::kRadianceTarget.DescriptorIndex() + 1u;
                } else if (ambientRole == AR::ScreenProbesResolve) {
                    if (titleSlot == AP::kResolveLightTarget.rootParam) {
                        minAmbientSlots = AP::kResolveLightTarget.DescriptorIndex() + 1u;
                    } else if (titleSlot == AP::kResolveDepthSource.rootParam) {
                        minAmbientSlots = AP::kResolveDepthSource.DescriptorIndex() + 1u;
                    }
                } else if (ambientRole == AR::VolumetricInscattering && titleSlot == AP::kAirVolumeTarget.rootParam) {
                    minAmbientSlots = AP::kAirVolumeTarget.DescriptorIndex() + 1u;
                }
                if (minAmbientSlots > 0u) {
                    tableCount = (std::max)(tableCount, minAmbientSlots);
                }
            }
            const bool shaderMayReadCbv = shaderSpan.descriptors != 0u
                ? shaderSpan.hasCbv
                : rootHasCbv;
            const bool reqFullSpan =
                slotHasHalfViews ||
                (shaderSpan.descriptors != 0u && shaderSpan.descriptors <= kMaxBoundedFullSpan) ||
                (boundedTable && rawBoundedCount <= kMaxBoundedFullSpan);
            failedRequestedCount = tableCount;
            failedHalfSpan = halfRequiredSpan;
            for (UINT c = 0u; c < dispatchTableCount; ++c) {
                if (dispatchTables[c].titleHandle == titleHandle &&
                    dispatchTables[c].requestedCount == tableCount &&
                    dispatchTables[c].halfViewSig == halfViewSig &&
                    (!reqFullSpan || dispatchTables[c].resolvedCount >= tableCount) &&
                    (dispatchTables[c].isSampler || !shaderMayReadCbv || dispatchTables[c].cbvVerified)) {
                    outHeapIndex = dispatchTables[c].heapIndex;
                    outIsSampler = dispatchTables[c].isSampler;
                    if (hasAmbientHook && !outIsSampler && titleSlot < ambientTables.size()) {
                        ambientTables[titleSlot] = {
                            true, titleHandle, outHeapIndex, dispatchTables[c].resolvedCount};
                    }
                    return true;
                }
            }

            // L1 fast path for Sampler tables (direct-visible, immutable mapping per list).
            if (!slotHasHalfViews) {
                if (const auto* l1 = state.FindTable(titleHandle, tableCount)) {
                if (l1->isSampler && l1->heap == state.samplerHeap) {
                    outHeapIndex = l1->heapIndex;
                    outIsSampler = true;
                    if (dispatchTableCount < dispatchTables.size()) {
                        dispatchTables[dispatchTableCount++] =
                            OptResolvedTableInfo{titleHandle, tableCount, l1->heapIndex, true, 0ull, l1->resolvedCount};
                    }
                    return true;
                }
                }
            }

            const bool cpuMirrorOn = descriptors->CpuCopyMirrorEnabled();
            OptComputeTableScan scan{};
            if (cpuMirrorOn && tableCount <= kMaxBoundedFullSpan) {
                const bool allowEarlyStop = !reqFullSpan && !shaderMayReadCbv &&
                    shaderSpan.descriptors == 0u && !boundedTable;
                scan = ScanOptComputeTableTokens(titleHandle, tableCount, allowEarlyStop);
            }
            // Only a complete scan can prove that the table has no CBVs.
            const bool cbvsAbsent = scan.valid && scan.scannedCount == tableCount &&
                !scan.hasCbvToken && !scan.hasNonTokenNonZero;
            const bool effectiveRequireCbvSnapshot =
                (shaderMayReadCbv || (shaderSpan.descriptors == 0u && scan.hasCbvToken)) && !cbvsAbsent;
            const bool cbvVerified = cbvsAbsent || effectiveRequireCbvSnapshot;
            if (cpuMirrorOn && tableCount <= kMaxBoundedFullSpan) {
                if (scan.valid && scan.cacheable) {
                    if (auto* cached = state.FindTableForScan(
                            titleHandle, tableCount, scan, curDirectMirrorEpoch, state.viewHeap, halfViewSig,
                            effectiveRequireCbvSnapshot, reqFullSpan)) {
                        const bool directHit = cached->isDirectVisible;
                        const bool leaseHit = !cached->isDirectVisible &&
                            cached->leaseIndex < self->dynamicTableLeases.size() &&
                            self->dynamicTableLeases[cached->leaseIndex].Get() == cached->leasePtr;
                        const bool halfSpanOk = !slotHasHalfViews ||
                            (cached->resolvedCount >= halfRequiredSpan &&
                             (plan.viewHeapLimit == 0u ||
                              UINT64{cached->heapIndex} + UINT64{halfRequiredSpan} <= UINT64{plan.viewHeapLimit}));
                        if ((directHit || leaseHit) && halfSpanOk &&
                            (plan.viewHeapLimit == 0u || cached->heapIndex < plan.viewHeapLimit)) {
                            if (cached->uavResValid) {
                                if (cached->uavResOverflow) {
                                    hasUnresolvedTableUav = true;
                                } else {
                                    for (UINT u = 0u; u < cached->uavResCount; ++u) {
                                        addUavBarrierResource(cached->uavRes[u]);
                                    }
                                }
                            } else if (scan.hasUavToken) {
                                recordTableScanUavs(scan);
                            }
                            if (scan.hasNonTokenNonZero) {
                                anyUnscannedViewTable = true;
                            }
                            if (leaseHit) {
                                addUavShadowLease(self->dynamicTableLeases[cached->leaseIndex].Get());
                            } else if (directHit) {
                                const bool mayHaveNewPendingRaw =
                                    !scan.hasAnyToken || scan.hasNonTokenNonZero ||
                                    (scan.hasPendingRawToken &&
                                     cached->registryEpoch != resolveCtx.registryEpoch);
                                if (mayHaveNewPendingRaw && descriptors->HasAnyShaderVisiblePendingRawDirty()) {
                                    (void)descriptors->EnsureGpuRangeMaterialized(
                                        titleHandle, cached->resolvedCount);
                                    cached->registryEpoch = resolveCtx.registryEpoch;
                                    cached->uavShadowChecked = false;
                                    cached->hasDirectUavShadows = true;
                                }
                                const bool skipDirectShadowScan =
                                    cached->uavShadowChecked && !cached->hasDirectUavShadows &&
                                    scan.hasAnyToken && !scan.hasNonTokenNonZero &&
                                    !scan.hasLazyToken && !scan.hasPendingRawToken;
                                if (!skipDirectShadowScan &&
                                    (cached->hasUavToken || scan.hasUavToken ||
                                     scan.hasSrvOrLazySrvToken || scan.hasNonTokenNonZero)) {
                                    addDirectUavShadowTable(titleHandle, cached->resolvedCount, cached);
                                }
                            }
                            maybeRefreshTableUma(titleHandle, cached->resolvedCount, &scan);
                            if (hasActiveAliasTwins) {
                                if (!cached->aliasScanValid || cached->aliasTwinCreateSeq != curAliasCreateSeq) {
                                    cached->boundAliasTwinCount = 0u;
                                    cached->writtenAliasSourceCount = 0u;
                                    bool allSrvsResolved = false;
                                    ScanOptTableForAliasTwinsAndSources(
                                        self, descriptors, titleHandle, cached->resolvedCount,
                                        cached->boundAliasTwins.data(),
                                        static_cast<UINT>(cached->boundAliasTwins.size()),
                                        cached->boundAliasTwinCount,
                                        cached->writtenAliasSources.data(),
                                        static_cast<UINT>(cached->writtenAliasSources.size()),
                                        cached->writtenAliasSourceCount,
                                        &scan,
                                        cached->uavRes.data(),
                                        cached->uavResCount,
                                        cached->uavResValid && !cached->uavResOverflow,
                                        &allSrvsResolved);
                                    cached->aliasTwinCreateSeq = curAliasCreateSeq;
                                    cached->aliasScanValid = allSrvsResolved;
                                }
                                for (UINT ti = 0u; ti < cached->boundAliasTwinCount; ++ti) {
                                    AppendUniqueAliasResource(
                                        cached->boundAliasTwins[ti],
                                        dispatchBoundAliasTwins.data(),
                                        static_cast<UINT>(dispatchBoundAliasTwins.size()),
                                        dispatchBoundAliasTwinCount);
                                }
                                for (UINT si = 0u; si < cached->writtenAliasSourceCount; ++si) {
                                    AppendUniqueAliasResource(
                                        cached->writtenAliasSources[si],
                                        dispatchWrittenAliasSources.data(),
                                        static_cast<UINT>(dispatchWrittenAliasSources.size()),
                                        dispatchWrittenAliasSourceCount);
                                }
                            }
                            const UINT effectiveBindSameCount = (std::min)(cached->resolvedCount, tableCount);
                            if (hasActiveAliasTwins && !cached->aliasScanValid) {
                                bindSameEligible = false;
                            } else {
                                recordBindSameTableCandidate(
                                    titleHandle, effectiveBindSameCount, scan,
                                    cached->leaseIndex, cached->leasePtr, directHit);
                            }
                            outHeapIndex = cached->heapIndex;
                            outIsSampler = false;
                            if (hasAmbientHook && titleSlot < ambientTables.size()) {
                                ambientTables[titleSlot] = {
                                    true, titleHandle, cached->heapIndex, cached->resolvedCount};
                            }
                            if (dispatchTableCount < dispatchTables.size()) {
                                dispatchTables[dispatchTableCount++] = OptResolvedTableInfo{
                                    titleHandle, tableCount, cached->heapIndex, false,
                                    halfViewSig, cached->resolvedCount, cached->cbvVerified};
                            }
                            return true;
                        }
                    }
                }
            }

            D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle{};
            ID3D12DescriptorHeap* visibleHeap = nullptr;
            UINT heapIdx = 0u;
            D3D12_DESCRIPTOR_HEAP_TYPE heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease;
            UINT resolvedCount = tableCount;
            if (!reqFullSpan && scan.valid && scan.earlyStopped) {
                resolvedCount = (std::min)(tableCount, (std::max)(scan.populatedEnd, 256u));
            }
            {
            ScopedPhaseTimer subUdRes(GetPhaseProfileCounters().computeSubUdResolveTicks);
            udTableResolveHr = descriptors->ResolveGpuTableForTranslated(
                titleHandle, resolvedCount, gpuHandle,
                &visibleHeap, &heapIdx, &heapType, &lease,
                reqFullSpan, effectiveRequireCbvSnapshot, halfViewRelSlots);
            if (udTableResolveHr == E_OUTOFMEMORY) {
                pc_compat::scarlett_compute::NotifyBridgeLeaseOom(descriptors);
                udTableResolveHr = descriptors->ResolveGpuTableForTranslated(
                    titleHandle, resolvedCount, gpuHandle,
                    &visibleHeap, &heapIdx, &heapType, &lease,
                    reqFullSpan, effectiveRequireCbvSnapshot, halfViewRelSlots);
            }
            if (udTableResolveHr == E_OUTOFMEMORY && !reqFullSpan) {
                static constexpr UINT kStepDownCounts[] = {256u, 64u};
                for (const UINT stepCount : kStepDownCounts) {
                    if (stepCount >= resolvedCount) {
                        continue;
                    }
                    const HRESULT retryHr = descriptors->ResolveGpuTableForTranslated(
                        titleHandle, stepCount, gpuHandle,
                        &visibleHeap, &heapIdx, &heapType, &lease,
                        false, effectiveRequireCbvSnapshot, halfViewRelSlots);
                    if (SUCCEEDED(retryHr) && visibleHeap) {
                        udTableResolveHr = retryHr;
                        resolvedCount = stepCount;
                        break;
                    }
                    udTableResolveHr = retryHr;
                    if (retryHr != E_OUTOFMEMORY) {
                        break;
                    }
                }
            }
            }
            if (FAILED(udTableResolveHr) || !visibleHeap) {
                udFailSubcase = UdFailSubcase::TableResolve;
                tableFailure = udTableResolveHr == E_OUTOFMEMORY ? "descriptor-lease-oom" : "descriptor-resolve";
                return false;
            }
            const bool isSampler = (heapType == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            if (heapType != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && !isSampler) {
                udFailSubcase = UdFailSubcase::TableLimit;
                return false;
            }
            if (slotHasHalfViews && isSampler) {
                udFailSubcase = UdFailSubcase::TableLimit;
                return false;
            }
            const bool heapBound = isSampler
                ? (visibleHeap == state.samplerHeap)
                : (visibleHeap == state.viewHeap);
            if (!heapBound) {
                udFailSubcase = UdFailSubcase::TableHeapBound;
                return false;
            }
            if (!isSampler && plan.viewHeapLimit != 0u && heapIdx >= plan.viewHeapLimit) {
                udFailSubcase = UdFailSubcase::TableLimit;
                return false;
            }
            if (slotHasHalfViews) {
                D3D12_CPU_DESCRIPTOR_HANDLE staging{};
                const bool coversHalfViews = lease ? lease->Count() >= halfRequiredSpan :
                    descriptors->TryResolveGpuToStagingCpu(titleHandle, halfRequiredSpan, staging);
                if (resolvedCount < halfRequiredSpan || !coversHalfViews) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    tableFailure = "half-view-truncated-range";
                    return false;
                }
                if (plan.viewHeapLimit != 0u &&
                    UINT64{heapIdx} + UINT64{halfRequiredSpan} > UINT64{plan.viewHeapLimit}) {
                    udFailSubcase = UdFailSubcase::TableLimit;
                    return false;
                }
            }

            size_t storedLeaseIdx = SIZE_MAX;
            const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* storedLeasePtr = nullptr;
            if (lease) {
                try {
                    storedLeaseIdx = self->dynamicTableLeases.size();
                    storedLeasePtr = lease.Get();
                    self->dynamicTableLeases.push_back(std::move(lease));
                    addUavShadowLease(storedLeasePtr);
                } catch (...) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_OUTOFMEMORY;
                    return false;
                }
            }
            if (isSampler) {
                OptComputeListState::TableCacheEntry ce{};
                ce.valid = true;
                ce.isSampler = true;
                ce.isDirectVisible = true;
                ce.requestedCount = tableCount;
                ce.resolvedCount = resolvedCount;
                ce.titleHandle = titleHandle;
                ce.heap = visibleHeap;
                ce.heapIndex = heapIdx;
                state.InsertTable(ce);
            } else {
                const bool isDirectVis = (storedLeasePtr == nullptr);
                OptComputeListState::TableCacheEntry* insertedCacheEntry = nullptr;
                if (scan.valid) {
                    std::array<ID3D12Resource*, 8u> cachedUavRes{};
                    UINT cachedUavCount = 0u;
                    bool cachedUavOverflow = false;
                    bool cachedUavValid = false;
                    std::array<ID3D12Resource*, 8u> tableBoundTwins{};
                    UINT tableBoundTwinCount = 0u;
                    std::array<ID3D12Resource*, 8u> tableWrittenSources{};
                    UINT tableWrittenSourceCount = 0u;
                    bool tableAliasScanValid = false;

                    const bool canUseTokenMeta = (resolvedCount >= scan.populatedEnd);
                    OptComputeListState::TokenMetaEntry* tokenMeta = canUseTokenMeta
                        ? state.FindTokenMeta(
                              titleHandle, scan.populatedEnd,
                              scan.nonCbvPopulatedDigestLo, scan.nonCbvPopulatedDigestHi,
                              curDirectMirrorEpoch)
                        : nullptr;
                    const bool reusedUavs = (tokenMeta != nullptr && tokenMeta->uavResValid);
                    if (reusedUavs) {
                        cachedUavValid = true;
                        cachedUavOverflow = tokenMeta->uavResOverflow;
                        cachedUavCount = tokenMeta->uavResCount;
                        cachedUavRes = tokenMeta->uavRes;
                        if (cachedUavOverflow) {
                            hasUnresolvedTableUav = true;
                        } else {
                            for (UINT u = 0u; u < cachedUavCount; ++u) {
                                addUavBarrierResource(cachedUavRes[u]);
                            }
                        }
                    } else if (scan.hasUavToken) {
                        recordTableScanUavs(
                            scan,
                            &cachedUavRes, &cachedUavCount, &cachedUavOverflow, &cachedUavValid);
                    } else {
                        cachedUavValid = true;
                    }
                    if (scan.hasNonTokenNonZero) {
                        anyUnscannedViewTable = true;
                    }
                    bool reusedAlias = false;
                    if (hasActiveAliasTwins) {
                        if (tokenMeta && tokenMeta->aliasScanValid &&
                            tokenMeta->aliasTwinCreateSeq == curAliasCreateSeq) {
                            reusedAlias = true;
                            tableAliasScanValid = true;
                            tableBoundTwinCount = tokenMeta->boundAliasTwinCount;
                            tableBoundTwins = tokenMeta->boundAliasTwins;
                            tableWrittenSourceCount = tokenMeta->writtenAliasSourceCount;
                            tableWrittenSources = tokenMeta->writtenAliasSources;
                        } else {
                            bool allSrvsResolved = false;
                            ScanOptTableForAliasTwinsAndSources(
                                self, descriptors, titleHandle, resolvedCount,
                                tableBoundTwins.data(), static_cast<UINT>(tableBoundTwins.size()),
                                tableBoundTwinCount,
                                tableWrittenSources.data(), static_cast<UINT>(tableWrittenSources.size()),
                                tableWrittenSourceCount,
                                &scan,
                                cachedUavRes.data(),
                                cachedUavCount,
                                cachedUavValid && !cachedUavOverflow,
                                &allSrvsResolved);
                            tableAliasScanValid = allSrvsResolved;
                        }
                        for (UINT ti = 0u; ti < tableBoundTwinCount; ++ti) {
                            AppendUniqueAliasResource(
                                tableBoundTwins[ti],
                                dispatchBoundAliasTwins.data(),
                                static_cast<UINT>(dispatchBoundAliasTwins.size()),
                                dispatchBoundAliasTwinCount);
                        }
                        for (UINT si = 0u; si < tableWrittenSourceCount; ++si) {
                            AppendUniqueAliasResource(
                                tableWrittenSources[si],
                                dispatchWrittenAliasSources.data(),
                                static_cast<UINT>(dispatchWrittenAliasSources.size()),
                                dispatchWrittenAliasSourceCount);
                        }
                    }
                    const bool tokenMetaDirty =
                        (tokenMeta == nullptr) ||
                        (!reusedUavs && cachedUavValid) ||
                        (hasActiveAliasTwins && !reusedAlias && tableAliasScanValid);
                    if (canUseTokenMeta && tokenMetaDirty && (cachedUavValid || tableAliasScanValid)) {
                        OptComputeListState::TokenMetaEntry tm{};
                        tm.valid = true;
                        tm.uavResValid = cachedUavValid;
                        tm.uavResOverflow = cachedUavOverflow;
                        tm.aliasScanValid = hasActiveAliasTwins ? tableAliasScanValid : false;
                        tm.populatedEnd = scan.populatedEnd;
                        tm.uavResCount = cachedUavCount;
                        tm.boundAliasTwinCount = tableBoundTwinCount;
                        tm.writtenAliasSourceCount = tableWrittenSourceCount;
                        tm.titleHandle = titleHandle;
                        tm.nonCbvDigestLo = scan.nonCbvPopulatedDigestLo;
                        tm.nonCbvDigestHi = scan.nonCbvPopulatedDigestHi;
                        tm.directMirrorEpoch = curDirectMirrorEpoch;
                        tm.aliasTwinCreateSeq = hasActiveAliasTwins ? curAliasCreateSeq : 0ull;
                        tm.uavRes = cachedUavRes;
                        tm.boundAliasTwins = tableBoundTwins;
                        tm.writtenAliasSources = tableWrittenSources;
                        (void)state.UpsertTokenMeta(tm);
                    }
                    if (scan.cacheable) {
                        if (!isDirectVis || !scan.hasCbvToken || scan.cbvPayloadsHashed) {
                            OptComputeListState::TableCacheEntry ce{};
                            ce.valid = true;
                            ce.isSampler = false;
                            ce.isDirectVisible = isDirectVis;
                            ce.cbvVerified = cbvVerified;
                            ce.hasAnyToken = scan.hasAnyToken;
                            ce.hasUavToken = scan.hasUavToken;
                            ce.hasSrvOrLazySrvToken = scan.hasSrvOrLazySrvToken;
                            ce.hasCbvToken = scan.hasCbvToken;
                            ce.hasLazyToken = scan.hasLazyToken;
                            ce.hasPendingRawToken = scan.hasPendingRawToken;
                            ce.hasNonTokenNonZero = scan.hasNonTokenNonZero;
                            ce.uavResValid = cachedUavValid;
                            ce.uavResOverflow = cachedUavOverflow;
                            ce.uavShadowChecked = false;
                            ce.hasDirectUavShadows = true;
                            ce.uavResCount = cachedUavCount;
                            ce.requestedCount = tableCount;
                            ce.resolvedCount = resolvedCount;
                            ce.populatedEnd = scan.populatedEnd;
                            ce.titleHandle = titleHandle;
                            ce.tokenDigestLo = scan.tokenDigestLo;
                            ce.tokenDigestHi = scan.tokenDigestHi;
                            ce.populatedDigestLo = scan.populatedDigestLo;
                            ce.populatedDigestHi = scan.populatedDigestHi;
                            ce.cbvDigestLo = scan.cbvDigestLo;
                            ce.cbvDigestHi = scan.cbvDigestHi;
                            ce.directMirrorEpoch = curDirectMirrorEpoch;
                            ce.registryEpoch = resolveCtx.registryEpoch;
                            ce.halfViewSig = halfViewSig;
                            ce.leaseIndex = storedLeaseIdx;
                            ce.leasePtr = storedLeasePtr;
                            ce.heap = visibleHeap;
                            ce.heapIndex = heapIdx;
                            ce.uavRes = cachedUavRes;
                            ce.aliasTwinCreateSeq = hasActiveAliasTwins ? curAliasCreateSeq : 0ull;
                            ce.aliasScanValid = hasActiveAliasTwins ? tableAliasScanValid : false;
                            ce.boundAliasTwinCount = tableBoundTwinCount;
                            ce.boundAliasTwins = tableBoundTwins;
                            ce.writtenAliasSourceCount = tableWrittenSourceCount;
                            ce.writtenAliasSources = tableWrittenSources;
                            insertedCacheEntry = state.InsertTable(ce);
                        }
                        if (hasActiveAliasTwins && !tableAliasScanValid) {
                            bindSameEligible = false;
                        } else {
                            recordBindSameTableCandidate(
                                titleHandle, resolvedCount, scan,
                                storedLeaseIdx, storedLeasePtr, isDirectVis);
                        }
                    } else {
                        anyUnscannedViewTable = true;
                        bindSameEligible = false;
                    }
                } else {
                    anyUnscannedViewTable = true;
                    bindSameEligible = false;
                    if (hasActiveAliasTwins) {
                        ScanOptTableForAliasTwinsAndSources(
                            self, descriptors, titleHandle, resolvedCount,
                            dispatchBoundAliasTwins.data(),
                            static_cast<UINT>(dispatchBoundAliasTwins.size()),
                            dispatchBoundAliasTwinCount,
                            dispatchWrittenAliasSources.data(),
                            static_cast<UINT>(dispatchWrittenAliasSources.size()),
                            dispatchWrittenAliasSourceCount);
                    }
                }
                if (isDirectVis && (!scan.valid || scan.hasUavToken ||
                                    scan.hasSrvOrLazySrvToken || scan.hasNonTokenNonZero)) {
                    addDirectUavShadowTable(titleHandle, resolvedCount, insertedCacheEntry);
                }
                maybeRefreshTableUma(titleHandle, resolvedCount, scan.valid ? &scan : nullptr);
            }
            outHeapIndex = heapIdx;
            outIsSampler = isSampler;
            if (hasAmbientHook && !isSampler && titleSlot < ambientTables.size()) {
                ambientTables[titleSlot] = {true, titleHandle, heapIdx, resolvedCount};
            }
            if (dispatchTableCount < dispatchTables.size()) {
                dispatchTables[dispatchTableCount++] = OptResolvedTableInfo{
                    titleHandle, tableCount, heapIdx, isSampler, halfViewSig, resolvedCount, cbvVerified};
            }
            return true;
        },
        udDwords, udCount, &failedUdSlot, &udFailReason, &specialCtx);

    if (!udOk) {
        self->dynamicTableLeases.resize(leasesBefore);
        translatedCounters.skipUserData.fetch_add(1ull, std::memory_order_relaxed);
        switch (udFailSubcase) {
        case UdFailSubcase::Const:
            translatedCounters.skipUdConst.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableUnbound:
            translatedCounters.skipUdTableUnbound.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableResolve: {
            const auto sample = translatedCounters.skipUdTableResolve.fetch_add(
                1ull, std::memory_order_relaxed) + 1ull;
            if ((sample <= 16ull || std::has_single_bit(sample)) && pc_compat::TraceEnabled()) {
                const auto staged = self->computeRecording.GetStagedTable(failedUdSlot);
                const auto& hash = plan.sourceSha256;
                pc_compat::Trace(
                    "[pc_compat][translated-compute] table-resolve sample=%llu cs=%02X%02X%02X%02X "
                    "slot=%u handle=0x%llX "
                    "req=%u halfSpan=%u hr=0x%08lX reason=%s indirect=%u",
                    static_cast<unsigned long long>(sample),
                    static_cast<UINT>(hash[0]), static_cast<UINT>(hash[1]),
                    static_cast<UINT>(hash[2]), static_cast<UINT>(hash[3]),
                    static_cast<UINT>(failedUdSlot),
                    static_cast<unsigned long long>(staged.titleHandle),
                    failedRequestedCount, failedHalfSpan, static_cast<DWORD>(udTableResolveHr),
                    tableFailure ? tableFailure : udFailReason, execIn.isIndirect ? 1u : 0u);
            }
            break;
        }
        case UdFailSubcase::TableHeapBound:
            translatedCounters.skipUdTableHeapBound.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableLimit:
            translatedCounters.skipUdTableLimit.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::None:
            break;
        }
        return rejectOrMock(udFailReason, &counters.skippedUnresolvedTable, failedUdSlot);
    }

    constexpr size_t kMaxRootDescs = pc_compat::scarlett_compute::ComputeCommandRecording::kMaxRootTables;
    if (plan.rootDescriptors.size() > kMaxRootDescs) {
        self->dynamicTableLeases.resize(leasesBefore);
        return rejectOrMock("translated-too-many-root-descs", &counters.skippedMissingRootOrMismatch);
    }
    std::array<pc_compat::scarlett_compute::ResolvedRootGpuVa, kMaxRootDescs> resolvedVas{};
    bool hasUmaPoolRoots = false;
    for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
        const auto& rd = plan.rootDescriptors[i];
        if (rd.titleSlot >= pc_compat::translated_shader_cache::kMinSyntheticRootSlot ||
            rd.titleSlot >= kMaxRootDescs) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipRootDesc.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-unsupported-root-slot", &counters.skippedExtendedDisabled,
                                rd.titleSlot, rd.paramType, 0ull);
        }
        const auto staged = self->computeRecording.GetStagedRootDescriptor(rd.titleSlot);
        if (!staged.bound || staged.type != rd.paramType) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipRootDesc.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-unbound-root-desc", &counters.skippedUnboundParam,
                                rd.titleSlot, rd.paramType, 0ull);
        }
        if (staged.titleVa == 0ull) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipRootVa.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-null-root-va", &counters.skippedUnbackedRootVa,
                                rd.titleSlot, rd.paramType, 0ull);
        }
        pc_compat::scarlett_compute::ResolvedRootGpuVa resolved{};
        bool ok = ResolveComputeRootGpuVa(&resolveCtx, staged.titleVa, rd.paramType, resolved);
        if ((!ok || !IsOptComputeRootVaCompat(resolved, rd.paramType)) &&
            resolveCtx.umaPool != nullptr &&
            (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV ||
             rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV ||
             rd.paramType == D3D12_ROOT_PARAMETER_TYPE_CBV)) {
            ID3D12Device* dev = resolveCtx.desktopDevice;
            ComPtr<ID3D12Device> fallbackDev;
            if (!dev && SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
                dev = fallbackDev.Get();
            }
            pc_compat::scarlett_compute::ResolvedRootGpuVa umaRes{};
            if (dev && resolveCtx.umaPool->Resolve(dev, staged.titleVa, rd.paramType, umaRes)) {
                resolved = std::move(umaRes);
                ok = true;
            }
        }
        if (!ok || !IsOptComputeRootVaCompat(resolved, rd.paramType)) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipRootVa.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-unbacked-root-va", &counters.skippedUnbackedRootVa,
                                rd.titleSlot, rd.paramType, staged.titleVa);
        }
        if (resolved.isUmaPoolBacked) {
            hasUmaPoolRoots = true;
        }
        if (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            addUavBarrierResource(resolved.resource.Get());
        }
        resolvedVas[i] = std::move(resolved);
    }

    if (descriptors && state.viewHeap &&
        (plan.cs.featureMask & (pc_compat::translated_shader_cache::kFeatDirectHeap |
                                pc_compat::translated_shader_cache::kFeatSlotStrides)) != 0u) {
        // Only bindless compute shaders (kFeatDirectHeap) dynamically index
        // ResourceDescriptorHeap[computed_idx] outside bound root tables; non-bindless
        // dispatches already materialize their exact bound table ranges above.
        if (indexesGlobalHeap && descriptors->HasAnyShaderVisiblePendingRawDirty()) {
            ScopedPhaseTimer subMatDirty(GetPhaseProfileCounters().computeSubMatDirtyTicks);
            (void)descriptors->MaterializeDirtyForVisibleHeap(state.viewHeap);
        }
        if ((plan.cs.featureMask & pc_compat::translated_shader_cache::kFeatSlotStrides) != 0u) {
            ScopedPhaseTimer subBindless(GetPhaseProfileCounters().computeSubBindlessUmaTicks);
            const UINT64 curFrame = self->activePassShared
                ? (self->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
                : 0ull;
            (void)RefreshBindlessHeapUmaBuffers(
                tableRefreshCtx, descriptors, state.viewHeap, curFrame);
        }
    }

    D3D12_GPU_VIRTUAL_ADDRESS strideVa = 0ull;
    ID3D12Resource* chosenStride = nullptr;
    if (plan.strides.Required()) {
        ID3D12Resource* liveStride = nullptr;
        if (descriptors && state.viewHeap) {
            if (state.strideBridge == descriptors && state.liveStride != nullptr) {
                liveStride = state.liveStride;
            } else {
                liveStride = descriptors->AcquireLiveStrideBufferForNativeHeap(state.viewHeap);
                if (liveStride) {
                    state.strideBridge = descriptors;
                    state.liveStride = liveStride;
                }
            }
        }
        chosenStride = liveStride
            ? liveStride
            : (plan.zeroStrideBuffer ? plan.zeroStrideBuffer->Get() : nullptr);
        if (!chosenStride) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipStride.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-stride-buffer-unavailable", &counters.skippedUnbackedRootVa);
        }
        strideVa = chosenStride->GetGPUVirtualAddress();
        if (!strideVa ||
            (chosenStride != state.retainedStride &&
             !self->computeRecording.RetainExternalObject(chosenStride))) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipStride.fetch_add(1ull, std::memory_order_relaxed);
            return rejectOrMock("translated-stride-buffer-unavailable", &counters.skippedUnbackedRootVa);
        }
        state.retainedStride = chosenStride;
    }

    ID3D12PipelineState* const retainPsoPtr = activePso->pipeline.Get();
    ID3D12RootSignature* const retainRootPtr = activePso->translatedRoot.Get();
    if ((retainPsoPtr != state.retainedPso && !self->computeRecording.RetainExternalObject(retainPsoPtr)) ||
        (retainRootPtr != state.retainedRoot && !self->computeRecording.RetainExternalObject(retainRootPtr)) ||
        (state.viewHeap != state.retainedViewHeap && !self->computeRecording.RetainExternalObject(state.viewHeap)) ||
        (state.samplerHeap && state.samplerHeap != state.retainedSamplerHeap &&
         !self->computeRecording.RetainExternalObject(state.samplerHeap)) ||
        (fallbackSamplerHeap && !self->computeRecording.RetainExternalObject(fallbackSamplerHeap)) ||
        (execIn.isIndirect &&
         (!self->computeRecording.RetainExternalObject(execIn.cmdSig) ||
          !self->computeRecording.RetainExternalObject(execIn.argBuffer) ||
          (execIn.countBuffer && !self->computeRecording.RetainExternalObject(execIn.countBuffer))))) {
        self->dynamicTableLeases.resize(leasesBefore);
        counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
        outReport = {Outcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
        return true;
    }
    state.retainedPso = retainPsoPtr;
    state.retainedRoot = retainRootPtr;
    state.retainedViewHeap = state.viewHeap;
    if (state.samplerHeap) {
        state.retainedSamplerHeap = state.samplerHeap;
    }
    for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
        if (resolvedVas[i].resource &&
            !self->computeRecording.RetainExternalObject(resolvedVas[i].resource.Get())) {
            self->dynamicTableLeases.resize(leasesBefore);
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            outReport = {Outcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
            return true;
        }
    }

    std::array<ID3D12Resource*, kMaxRootDescs> umaRestoreResources{};
    UINT umaRestoreCount = 0u;
    if (hasUmaPoolRoots) {
        bindSameEligible = false;
        bool aliasConflict = false;
        if (!self->computeRecording.PrepareTranslatedUmaPoolBarriers(
                desktop, plan.rootDescriptors,
                std::span<const pc_compat::scarlett_compute::ResolvedRootGpuVa>(
                    resolvedVas.data(), plan.rootDescriptors.size()),
                umaRestoreResources, umaRestoreCount, aliasConflict)) {
            self->dynamicTableLeases.resize(leasesBefore);
            if (aliasConflict) {
                translatedCounters.skipAlias.fetch_add(1ull, std::memory_order_relaxed);
                return rejectOrMock("translated-uma-srv-uav-alias", &counters.skippedUnbackedRootVa);
            }
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            outReport = {Outcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
            return true;
        }
    }

    static thread_local std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry> s_optUavShadowScratch;
    static thread_local std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry> s_optUavShadowTmp;
    std::array<const pc_compat::ScarlettDescriptorBridge::UavShadowEntry*, 32u> syncedUavEntries{};
    UINT syncedUavShadowCount = 0u;
    {
    ScopedPhaseTimer subUavShadow(GetPhaseProfileCounters().computeSubUavShadowTicks);
    CollectAndSyncOptUavShadows(
        self, desktop, tableRefreshCtx, descriptors, isComputeQueueList,
        uavShadowLeases, uavShadowLeaseCount,
        directUavShadowTables, directUavShadowTableCount,
        s_optUavShadowScratch, s_optUavShadowTmp,
        syncedUavEntries, syncedUavShadowCount);
    }
    if (syncedUavShadowCount > 0u) {
        bindSameEligible = false;
        state.InvalidateBindFilter();
    }

    const UINT64 nativeBindEpoch = self->computeRecording.DesktopStateEpoch();
    if (execIn.isIndirect || state.bindFilterEpoch != nativeBindEpoch) {
        state.InvalidateBindFilter();
    }
    ScopedPhaseTimer subNativeRec(GetPhaseProfileCounters().computeSubNativeRecTicks);
    if (fallbackSamplerHeap && (state.lastFallbackViewHeap != state.viewHeap ||
                                state.lastFallbackSamplerHeap != fallbackSamplerHeap)) {
        ID3D12DescriptorHeap* const bindHeaps[2] = {state.viewHeap, fallbackSamplerHeap};
        desktop->SetDescriptorHeaps(2u, bindHeaps);
        state.InvalidateBindFilter();
        state.lastFallbackViewHeap = state.viewHeap;
        state.lastFallbackSamplerHeap = fallbackSamplerHeap;
    }
    ID3D12RootSignature* const targetRoot = activePso->translatedRoot.Get();
    ID3D12PipelineState* const targetPso = activePso->pipeline.Get();
    if (state.lastDesktopRoot != targetRoot) {
        desktop->SetComputeRootSignature(targetRoot);
        state.lastDesktopRoot = targetRoot;
        state.lastUdParam = UINT_MAX;
        state.lastUdCount = 0u;
        state.lastRootVaValidMask = 0ull;
    }
    if (state.lastDesktopPso != targetPso) {
        desktop->SetPipelineState(targetPso);
        state.lastDesktopPso = targetPso;
    }
    if (state.lastUdParam != plan.cs.desktopUserDataParamIndex ||
        state.lastUdCount != udCount ||
        (udCount > 0u &&
         std::memcmp(state.lastUdDwords.data(), udDwords.data(),
                     static_cast<size_t>(udCount) * sizeof(uint32_t)) != 0)) {
        desktop->SetComputeRoot32BitConstants(plan.cs.desktopUserDataParamIndex, udCount, udDwords.data(), 0u);
        state.lastUdParam = plan.cs.desktopUserDataParamIndex;
        state.lastUdCount = udCount;
        if (udCount > 0u) {
            std::memcpy(state.lastUdDwords.data(), udDwords.data(),
                        static_cast<size_t>(udCount) * sizeof(uint32_t));
        }
    }
    auto bindRootVaIfChanged = [&](UINT paramIdx, D3D12_ROOT_PARAMETER_TYPE ptype,
                                   D3D12_GPU_VIRTUAL_ADDRESS gpuVa) noexcept {
        const bool canFilter = (paramIdx < state.lastRootVas.size());
        const uint64_t bit = canFilter ? (1ull << paramIdx) : 0ull;
        if (canFilter && (state.lastRootVaValidMask & bit) != 0ull &&
            state.lastRootVas[paramIdx] == gpuVa) {
            return;
        }
        if (ptype == D3D12_ROOT_PARAMETER_TYPE_CBV) {
            desktop->SetComputeRootConstantBufferView(paramIdx, gpuVa);
        } else if (ptype == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            desktop->SetComputeRootShaderResourceView(paramIdx, gpuVa);
        } else if (ptype == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            desktop->SetComputeRootUnorderedAccessView(paramIdx, gpuVa);
        }
        if (canFilter) {
            state.lastRootVas[paramIdx] = gpuVa;
            state.lastRootVaValidMask |= bit;
        }
    };
    if (plan.strides.slotStridesParamIndex != UINT_MAX) {
        bindRootVaIfChanged(plan.strides.slotStridesParamIndex, D3D12_ROOT_PARAMETER_TYPE_SRV, strideVa);
    }
    if (plan.strides.slotTableStridesParamIndex != UINT_MAX) {
        bindRootVaIfChanged(plan.strides.slotTableStridesParamIndex, D3D12_ROOT_PARAMETER_TYPE_SRV, strideVa);
    }
    if (plan.memory.Required()) {
        if (plan.memory.slotMemoryParamIndex != UINT_MAX) {
            bindRootVaIfChanged(plan.memory.slotMemoryParamIndex, D3D12_ROOT_PARAMETER_TYPE_SRV,
                                memBinding.pageDirectoryVa);
        }
        if (plan.memory.slotFaultsParamIndex != UINT_MAX) {
            bindRootVaIfChanged(plan.memory.slotFaultsParamIndex, D3D12_ROOT_PARAMETER_TYPE_UAV,
                                memBinding.faultBufferVa);
        }
    }
    for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
        const auto& rd = plan.rootDescriptors[i];
        bindRootVaIfChanged(rd.desktopParamIndex, rd.paramType, resolvedVas[i].gpuVirtualAddress);
    }
    if (dispatchBoundAliasTwinCount > 0u) {
        SyncCrossFormatAliasTwinsBeforeCompute(
            self, desktop,
            dispatchBoundAliasTwins.data(), dispatchBoundAliasTwinCount,
            uavBarrierResources.data(), uavBarrierResCount);
    }
    const size_t smallReadbackIndex = smallSlotMemoryWriteVa
        ? BeginSmallSlotMemoryReadback(self, smallSlotMemoryWriteVa) : SIZE_MAX;
    if (execIn.isIndirect) {
        desktop->ExecuteIndirect(
            execIn.cmdSig, execIn.maxCount,
            execIn.argBuffer, execIn.argOffset,
            execIn.countBuffer, execIn.countOffset);
    } else {
        desktop->Dispatch(groupsX, groupsY, groupsZ);
    }

    subNativeRec.Stop();
    const auto access = pc_compat::scarlett_compute::ClassifyComputeResourceAccess(plan, activePso->psv0);
    const bool hasUnknownUavWrites = access.HasUnknownWrites(
        anyUnscannedViewTable, uavResOverflow || hasUnresolvedTableUav);
    const bool needsGlobalUavBarrier = access.NeedsGlobalBarrier(
        execIn.isIndirect, anyUnscannedViewTable, uavResOverflow || hasUnresolvedTableUav);
    auto enqueueBvhCompletion = [&](IUnknown* ticket, UINT64 address) noexcept {
        if (ticket && address != 0ull && self->computeRecording.RetainExternalObject(ticket)) {
            const auto marker = std::pair<UINT64, UINT64>{address, 1ull};
            if (std::find(self->deferredCompletionWrites.begin(), self->deferredCompletionWrites.end(), marker) ==
                self->deferredCompletionWrites.end()) {
                try {
                    self->deferredCompletionWrites.push_back(marker);
                } catch (...) {
                    // The next build for this output may retry attaching the marker.
                }
            }
        }
    };
    if (slotMemoryBvhCompletion.keepAlive) {
        enqueueBvhCompletion(slotMemoryBvhCompletion.keepAlive.Get(), slotMemoryBvhCompletion.address);
    } else if (tracksBvhBuild && !plan.memory.Required()) {
        const auto output = self->computeRecording.GetStagedRootDescriptor(0u);
        if (output.bound && output.type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            for (size_t i = 0; i < plan.rootDescriptors.size(); ++i) {
                const auto& rd = plan.rootDescriptors[i];
                if (rd.titleSlot == 0u && rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV &&
                    !resolvedVas[i].isUmaPoolBacked) {
                    uint64_t completionAddr = 0ull;
                    const auto completion = self->translatedPageDirectory->PrepareBvhBuildCompletion(
                        resolvedVas[i].resource.Get(), output.titleVa, completionAddr);
                    static std::atomic<uint64_t> bvhBuildSamples{0ull};
                    const auto sample = bvhBuildSamples.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                    if ((sample <= 8ull || std::has_single_bit(sample)) && pc_compat::TraceEnabled()) {
                        pc_compat::Trace(
                            "[pc_compat][translated-compute] bvh-build sample=%llu titleVa=0x%llX "
                            "completionTicket=%u alreadyCompleted=%u",
                            static_cast<unsigned long long>(sample),
                            static_cast<unsigned long long>(output.titleVa), completion ? 1u : 0u,
                            self->translatedPageDirectory->HasCompletedBvhBuild() ? 1u : 0u);
                    }
                    enqueueBvhCompletion(completion.Get(), completionAddr);
                    break;
                }
            }
        }
    }
    ComPtr<ID3D12Resource> ambientWrittenResource;
    bool recordedAmbient = false;
    if (hasAmbientHook && state.viewHeap && descriptors) {
        pc_compat::ScarlettTranslatedAmbientPass::NoteDispatchSeen(execIn.isIndirect);
        // When traversal is enabled, leave the title's lighting outputs intact
        // while GPU-side BVH completion and hit coverage are still unknown.
        const bool bvhEnabled = self->bvhRaytracingActive;
        if (pc_compat::ScarlettTranslatedAmbientPass::ShouldRunForBvhState(bvhEnabled)) {
            ID3D12Device* dev = resolveCtx.desktopDevice;
            ComPtr<ID3D12Device> fallbackDev;
            if (!dev && SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
                dev = fallbackDev.Get();
            }
            if (dev) {
                const UINT descInc = dev->GetDescriptorHandleIncrementSize(
                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                const UINT viewHeapSize = state.viewHeap->GetDesc().NumDescriptors;
                using AmbientPass = pc_compat::ScarlettTranslatedAmbientPass;
                using Role = AmbientPass::Role;
                const AmbientPass::TableSlotRef imageRef =
                    (ambientRole == Role::ScreenSpaceRadiance) ? AmbientPass::kRadianceTarget :
                    (ambientRole == Role::ScreenProbesResolve) ? AmbientPass::kResolveLightTarget :
                                                                 AmbientPass::kAirVolumeTarget;
                D3D12_RESOURCE_DESC imageDesc{};
                DXGI_FORMAT imageFmt = DXGI_FORMAT_UNKNOWN;
                D3D12_GPU_DESCRIPTOR_HANDLE imageHandle{};
                ComPtr<ID3D12Resource> imageRes;
                bool viewsValid = TryResolveAmbientTableView(
                    descriptors, state.viewHeap, descInc, viewHeapSize,
                    ambientTables, imageRef, /*expectUav=*/true,
                    imageDesc, imageFmt, imageHandle, &imageRes);
                D3D12_RESOURCE_DESC depthDesc{};
                DXGI_FORMAT depthFmt = DXGI_FORMAT_UNKNOWN;
                D3D12_GPU_DESCRIPTOR_HANDLE depthHandle{};
                if (viewsValid && ambientRole == Role::ScreenProbesResolve) {
                    viewsValid = TryResolveAmbientTableView(
                        descriptors, state.viewHeap, descInc, viewHeapSize,
                        ambientTables, AmbientPass::kResolveDepthSource, /*expectUav=*/false,
                        depthDesc, depthFmt, depthHandle);
                }
                if (!viewsValid) {
                    AmbientPass::NoteResolveFail();
                }
                if (viewsValid) {
                    const bool is3D = (imageDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D);
                    const bool is2D = (imageDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D);
                    bool shapeOk = false;
                    if (ambientRole == Role::ScreenSpaceRadiance) {
                        shapeOk = is2D && imageFmt == DXGI_FORMAT_R11G11B10_FLOAT;
                    } else if (ambientRole == Role::ScreenProbesResolve) {
                        shapeOk = is2D &&
                            (imageFmt == DXGI_FORMAT_R32_UINT || imageFmt == DXGI_FORMAT_R32_TYPELESS) &&
                            depthDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                            depthDesc.Width == imageDesc.Width &&
                            depthDesc.Height == imageDesc.Height;
                    } else if (ambientRole == Role::VolumetricInscattering) {
                        shapeOk = is3D && imageFmt == DXGI_FORMAT_R11G11B10_FLOAT;
                    }
                    if (!shapeOk) {
                        AmbientPass::NoteShapeFail();
                    }
                    if (shapeOk && imageDesc.Width > 0ull && imageDesc.Width <= 16384ull &&
                        imageDesc.Height > 0u && imageDesc.Height <= 16384u) {
                        if (auto ambientPass = AmbientPass::AcquireForDevice(dev)) {
                            AmbientPass::Views v{};
                            v.imageHandle = imageHandle;
                            v.depthHandle = depthHandle;
                            v.width = static_cast<uint32_t>(imageDesc.Width);
                            v.height = imageDesc.Height;
                            v.depthSlices = is3D ? static_cast<uint32_t>(imageDesc.DepthOrArraySize) : 1u;
                            // The hook uses the UAV handle bound by the dispatch. Keep it
                            // before copy-back so any shadow carries the final lighting.
                            if (ambientPass->RecordAfterDispatch(
                                    desktop, ambientRole, v, bvhEnabled,
                                    &RetainObjectForAmbientPassTrampoline, self)) {
                                recordedAmbient = true;
                                if (ambientRole != Role::ScreenSpaceRadiance) {
                                    ambientWrittenResource = std::move(imageRes);
                                }
                                state.InvalidateBindFilter();
                                bindSameEligible = false;
                            }
                        }
                    }
                }
            }
        }
    }
    // The ambient hook already orders the title dispatch's writes with its
    // entry UAV barrier. Otherwise order them here before shadow copy-back.
    if (!recordedAmbient) {
        if (needsGlobalUavBarrier) {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            desktop->ResourceBarrier(1u, &barrier);
        } else if (uavBarrierResCount > 0u) {
            std::array<D3D12_RESOURCE_BARRIER, 32u> barriers{};
            for (UINT k = 0u; k < uavBarrierResCount; ++k) {
                barriers[k].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                barriers[k].UAV.pResource = uavBarrierResources[k];
            }
            desktop->ResourceBarrier(uavBarrierResCount, barriers.data());
        }
    }
    if (syncedUavShadowCount > 0u && descriptors) {
        bool anyDepthBlitClobbered = false;
        for (UINT k = 0u; k < syncedUavShadowCount; ++k) {
            const auto& entry = *syncedUavEntries[k];
            if (entry.readOnly) {
                continue;
            }
            if (entry.isDepthStencil && !isComputeQueueList) {
                pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop);
            }
            auto* const source = entry.sourceNativeResource.Get();
            if (pc_compat::scarlett_compute::RecordComputeShadowCopy(
                    *descriptors, desktop, entry, self->computeRecording.UmaPoolStateBeforeCopy(source),
                    false, self->transferResources, &anyDepthBlitClobbered)) {
                if (dispatchWrittenAliasSourceCount == dispatchWrittenAliasSources.size()) {
                    pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(source);
                } else {
                    AppendUniqueAliasResource(
                        source, dispatchWrittenAliasSources.data(),
                        static_cast<UINT>(dispatchWrittenAliasSources.size()), dispatchWrittenAliasSourceCount);
                }
            }
        }
        if (anyDepthBlitClobbered) {
            self->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
            state.InvalidateBindFilter();
            bindSameEligible = false;
        }
    }
    FinishSmallSlotMemoryReadback(self, smallReadbackIndex);
    MarkCrossFormatAliasSourcesAfterCompute(
        uavBarrierResources.data(),
        uavBarrierResCount,
        dispatchWrittenAliasSources.data(),
        dispatchWrittenAliasSourceCount);
    if (ambientWrittenResource) {
        auto* const image = ambientWrittenResource.Get();
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(image);
        // A direct ambient UAV write must publish even when the alias-source
        // scratch table is full. A shadow's source is published by copy-back.
        const auto primary = std::span(uavBarrierResources).first(uavBarrierResCount);
        const auto extra = std::span(dispatchWrittenAliasSources).first(dispatchWrittenAliasSourceCount);
        if (std::find(primary.begin(), primary.end(), image) == primary.end() &&
            std::find(extra.begin(), extra.end(), image) == extra.end()) {
            pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(image);
        }
    }
    if (outMayMutateLiveBatchInputs) {
        bool mayMutate = false;
        if (self->indirectClampScratch &&
            self->indirectClampScratch->HasOpenLiveBatch() &&
            !self->indirectClampScratch->IsLiveBatchGpuImmutableInputsOnly()) {
            if (hasUnknownUavWrites) {
                mayMutate = true;
            } else {
                for (UINT k = 0u; k < uavBarrierResCount; ++k) {
                    if (self->indirectClampScratch->LiveBatchTracksResource(uavBarrierResources[k])) {
                        mayMutate = true;
                        break;
                    }
                }
                if (!mayMutate) {
                    for (UINT k = 0u; k < syncedUavShadowCount; ++k) {
                        if (syncedUavEntries[k] && !syncedUavEntries[k]->readOnly &&
                            self->indirectClampScratch->LiveBatchTracksResource(
                                syncedUavEntries[k]->sourceNativeResource.Get())) {
                            mayMutate = true;
                            break;
                        }
                    }
                }
            }
        }
        *outMayMutateLiveBatchInputs = mayMutate;
    }
    s_optUavShadowScratch.clear();
    s_optUavShadowTmp.clear();
    if (umaRestoreCount > 0u) {
        self->computeRecording.RestoreTranslatedUmaPoolBarriers(
            desktop, umaRestoreResources, umaRestoreCount);
    }

    state.bindFilterEpoch = nativeBindEpoch;
    if (self->computeRecording.DesktopStateEpoch() != nativeBindEpoch) {
        state.InvalidateBindFilter();
        bindSameEligible = false;
    }
    if (bindSameEligible && uavBarrierResCount <= OptComputeListState::kMaxBindSameUavBarriers) {
        auto& snap = state.bindSame;
        snap.valid = true;
        snap.hasDispatchThreadsX = hasDispatchThreadsXUd;
        snap.needsGlobalUavBarrier = needsGlobalUavBarrier;
        snap.desktopEpoch = nativeBindEpoch;
        snap.nonConstEpoch = self->computeRecording.StageNonConstEpoch();
        snap.constEpoch = self->computeRecording.StageConstEpoch();
        snap.registryEpoch = resolveCtx.registryEpoch;
        snap.directMirrorEpoch = curDirectMirrorEpoch;
        snap.aliasTwinCreateSeq = curAliasCreateSeq;
        snap.titlePso = self->computeRecording.ActiveTitlePso();
        snap.titleRoot = self->computeRecording.ActiveTitleRoot();
        snap.psoPtr = targetPso;
        snap.rootPtr = targetRoot;
        snap.viewHeap = state.viewHeap;
        snap.samplerHeap = state.samplerHeap;
        snap.rawThreadsX = rawThreadsX;
        snap.udParamIndex = plan.cs.desktopUserDataParamIndex;
        snap.udCount = udCount;
        if (udCount > 0u) {
            std::memcpy(snap.udDwords.data(), udDwords.data(),
                        static_cast<size_t>(udCount) * sizeof(uint32_t));
        }
        snap.viewTableCount = candBindSameTableCount;
        for (UINT ti = 0u; ti < candBindSameTableCount; ++ti) {
            snap.viewTables[ti] = candBindSameTables[ti];
        }
        // Global ordering replaces per-resource barriers, not the set of
        // known written resources used by alias synchronization on reuse.
        snap.uavBarrierCount = uavBarrierResCount;
        for (UINT k = 0u; k < snap.uavBarrierCount; ++k) {
            snap.uavBarrierResources[k] = uavBarrierResources[k];
        }
        snap.boundAliasTwinCount = dispatchBoundAliasTwinCount;
        for (UINT k = 0u; k < snap.boundAliasTwinCount; ++k) {
            snap.boundAliasTwins[k] = dispatchBoundAliasTwins[k];
        }
        snap.writtenAliasSourceCount = dispatchWrittenAliasSourceCount;
        for (UINT k = 0u; k < snap.writtenAliasSourceCount; ++k) {
            snap.writtenAliasSources[k] = dispatchWrittenAliasSources[k];
        }
    } else {
        state.bindSame.valid = false;
    }

    self->computeRecording.NotifyFastTranslatedDesktopBind();
    counters.nativeDispatches.fetch_add(1ull, std::memory_order_relaxed);
    const char* const okReason = execIn.isIndirect
        ? "translated-indirect-dispatch"
        : (plan.strides.Required() ? "zero-stride-fallback" : "translated-cache-dispatch");
    traceEvent(true, okReason);
    outReport = Rec::DispatchReport{
        Outcome::RecordedNative, S_OK, okReason,
        UINT_MAX, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, 0ull, false, false,
        groupsX, groupsY, groupsZ, convertedThreadDims};
    return true;
}

} // namespace

void STDMETHODCALLTYPE ScarlettCommandList::SetGraphicsPipelineX(ScarlettCommandList* self, const void* titlePipeline)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            TraceArgValue(titlePipeline));
        return;
    }
    // Hot fast-path: re-binding the already-active compute PSO skips both pipelineRegistry
    // and computeRegistry mutex lookups.
    if (titlePipeline != nullptr &&
        self->lastPipelineWasCompute &&
        self->computeRecording.ActiveTitlePso() == titlePipeline &&
        self->computeRecording.ActivePso() != nullptr &&
        !self->computeRecording.ActivePso()->pendingTranslation &&
        !pc_compat::TraceEnabled()) {
        const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
        if (FAILED(streamHr)) {
            self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), streamHr,
                                TraceArgValue(titlePipeline));
            return;
        }
        return;
    }
    HRESULT hr = E_NOINTERFACE;
    const bool isComputeQueue =
        (self->desktop != nullptr && self->desktop->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE);
    if (self->pipelineRegistry && !isComputeQueue) {
        hr = self->graphicsRecording.RecordPipeline(self->desktop.Get(), self->stream, *self->pipelineRegistry,
                                                  titlePipeline);
        if (SUCCEEDED(hr)) {
            self->graphicsPipelineIdentity = titlePipeline;
            self->lastPipelineWasCompute = false;
            self->computeRecording.OnGraphicsPipelineBound();
            const auto& binding = self->graphicsRecording.Active();
            if (!binding->pipeline && binding->titleRoot &&
                binding->titleRoot == self->lastBoundTitleRoot) {
                (void)binding->translatedOverlay.TriggerLazyCompile();
            }
            if (pc_compat::TraceEnabled()) {
                static std::atomic<uint64_t> s_bindC8Trace{0};
                if (pc_compat::ShouldSampleHotTrace(s_bindC8Trace, false)) {
                    pc_compat::Trace("[pc_compat] Scarlett graphics bind 0xC8 list=%p pso=%p -> 0x00000000",
                                     self, titlePipeline);
                }
            }
            return;
        }
        if (hr != E_NOINTERFACE) {
            self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), hr, TraceArgValue(titlePipeline));
            return;
        }
    } else {
        const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
        if (FAILED(streamHr)) {
            self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), streamHr,
                                TraceArgValue(titlePipeline));
            return;
        }
    }
    if (auto computeEntry = LookupCachedComputePipeline(self->computeRegistry.get(), titlePipeline)) {
        // Begin foreground-priority prewarm at bind, but leave blocking
        // resolution to dispatch. Staging a PSO must not consume its wait.
        if (computeEntry->pendingTranslation &&
            computeEntry->leftOutFamily == pc_compat::translated_shader_cache::LeftOutComputeFamily::None) {
            pc_compat::translated_shader_cache::LazyComputePsoRegistry::Global()
                .PromotePrewarmOnBind(titlePipeline);
        }
        self->graphicsPipelineIdentity = nullptr;
        self->lastPipelineWasCompute = true;
        self->computeRecording.BindComputePipeline(computeEntry, titlePipeline);
        if (pc_compat::TraceEnabled()) {
            AcquireComputeProbeSlot(self).lastUnregisteredPso = nullptr;
            static std::atomic<UINT64> computeBindCount{0};
            static std::mutex computeDistinctMutex;
            static std::array<const void*, 32> distinctComputePsos{};
            static size_t distinctComputeCount = 0;
            static std::atomic<size_t> distinctComputeCountAtomic{0};
            bool isNewDistinct = false;
            if (distinctComputeCountAtomic.load(std::memory_order_relaxed) < distinctComputePsos.size()) {
                std::lock_guard lock(computeDistinctMutex);
                const auto end = distinctComputePsos.begin() + static_cast<std::ptrdiff_t>(distinctComputeCount);
                if (std::find(distinctComputePsos.begin(), end, titlePipeline) == end &&
                    distinctComputeCount < distinctComputePsos.size()) {
                    distinctComputePsos[distinctComputeCount++] = titlePipeline;
                    distinctComputeCountAtomic.store(distinctComputeCount, std::memory_order_relaxed);
                    isNewDistinct = true;
                }
            }
            UINT64 sample = 0;
            if (ShouldSampleTrace(computeBindCount, sample) || isNewDistinct) {
                pc_compat::Trace("[pc_compat] Scarlett compute bind 0xC8 list=%p pso=%p pending=%u slot=0x%X "
                                 "distinct=%u -> 0x00000000 (sample=%llu)",
                                 self, titlePipeline, computeEntry->pendingTranslation ? 1u : 0u,
                                 computeEntry->creationSlot,
                                 isNewDistinct ? 1u : 0u, static_cast<unsigned long long>(sample));
            }
        }
        return;
    }
    self->computeRecording.ClearActivePipeline();
    if (hr == E_NOINTERFACE) {
        self->graphicsPipelineIdentity = nullptr;
        self->lastPipelineWasCompute = false;
        if (pc_compat::TraceEnabled()) {
            AcquireComputeProbeSlot(self).lastUnregisteredPso = titlePipeline;
            static std::atomic<UINT64> mockBindCount{0};
            static std::mutex distinctMutex;
            static std::array<const void*, 16> distinctPsos{};
            static size_t distinctCount = 0;
            static std::atomic<size_t> distinctCountAtomic{0};
            bool isNewDistinct = false;
            if (distinctCountAtomic.load(std::memory_order_relaxed) < distinctPsos.size()) {
                std::lock_guard lock(distinctMutex);
                const auto end = distinctPsos.begin() + static_cast<std::ptrdiff_t>(distinctCount);
                if (std::find(distinctPsos.begin(), end, titlePipeline) == end &&
                    distinctCount < distinctPsos.size()) {
                    distinctPsos[distinctCount++] = titlePipeline;
                    distinctCountAtomic.store(distinctCount, std::memory_order_relaxed);
                    isNewDistinct = true;
                }
            }
            UINT64 sample = 0;
            if (ShouldSampleTrace(mockBindCount, sample) || isNewDistinct) {
                pc_compat::Trace("[pc_compat] Scarlett graphics mock bind 0xC8 unregistered/compute list=%p pso=%p distinct=%u -> 0x00000000 (sample=%llu)",
                                 self, titlePipeline, isNewDistinct ? 1u : 0u,
                                 static_cast<unsigned long long>(sample));
            }
        }
        return;
    }
    self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), hr, TraceArgValue(titlePipeline));
    static std::atomic<uint64_t> s_bindC8Trace{0};
    if (pc_compat::ShouldSampleHotTrace(s_bindC8Trace, true)) {
        pc_compat::Trace("[pc_compat] Scarlett graphics bind 0xC8 list=%p pso=%p -> 0x%08lX",
                         self, titlePipeline, static_cast<DWORD>(hr));
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetGraphicsRootSignatureX(ScarlettCommandList* self, const void* titleRoot)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    // Graphics and compute root signatures are independent state slots in D3D12.
    // Never let an interleaved SetGraphicsRootSignature clear lastPipelineWasCompute while
    // a compute PSO is bound or before a graphics PSO has been bound.
    if (!self->closed && self->graphicsPipelineIdentity != nullptr &&
        !self->computeRecording.ActiveTitlePso()) {
        self->lastPipelineWasCompute = false;
    }
    if (!self->closed && titleRoot != self->lastBoundTitleRoot) {
        // Per D3D12 spec, switching to a different graphics root signature invalidates
        // all previously bound graphics root arguments; re-setting the identical root
        // signature preserves existing bindings.
        self->stagedGraphicsRootConstants.Reset();
        self->lastRootSrv160Va = 0ull;
        self->lastRootSrv160VaByParam = {};
        self->lastRootSrv160Mask = 0u;
        self->lastRootSrv160LastParam = 0u;
        self->hasLastRootC32 = false;
        self->lastRootC32Dw0 = 0u;
        self->lastRootC32Dw1 = 0u;
        self->lastRootTableArg = {};
    }
    HRESULT hr = !self->closed && self->pipelineRegistry
        ? self->graphicsRecording.RecordRootSignature(self->desktop.Get(), titleRoot)
        : DXGI_ERROR_INVALID_CALL;
    const auto& binding = self->graphicsRecording.Active();
    ID3D12RootSignature* nativeRoot = SUCCEEDED(hr) ? binding->root.Get() : nullptr;
    if (hr == E_NOINTERFACE) {
        // Root signature binding is valid before a PSO is selected.
        if (const auto entry = LookupCachedRootSignature(self->rootSignatureCatalog.get(), titleRoot);
            entry && entry->root) {
            hr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
            if (SUCCEEDED(hr)) {
                hr = pipeline_binding::BindGraphicsRootSignature(self->desktop.Get(), entry->root.Get());
                nativeRoot = SUCCEEDED(hr) ? entry->root.Get() : nullptr;
            }
        }
    }
    if (hr == E_NOINTERFACE) {
        self->lastBoundTitleRoot = titleRoot;
        self->activeDesktopGraphicsRoot = nullptr;
        self->desktopGraphicsRootClobbered = true;
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT> mockRootCount{0};
            const UINT sample = mockRootCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (sample <= 8u) {
                pc_compat::Trace("[pc_compat] Scarlett graphics mock bind 0x110 non-matching root list=%p root=%p -> 0x00000000 (sample %u/8)",
                                 self, titleRoot, sample);
            }
        }
        return;
    }
    if (FAILED(hr)) {
        self->activeDesktopGraphicsRoot = nullptr;
        self->desktopGraphicsRootClobbered = true;
        self->RecordFailure("SetGraphicsRootSignatureX", 0x110, _ReturnAddress(), hr, TraceArgValue(titleRoot));
    } else {
        self->lastBoundTitleRoot = titleRoot;
        self->activeDesktopGraphicsRoot = nativeRoot;
        self->desktopGraphicsRootClobbered = false;
        if (!self->lastPipelineWasCompute && self->graphicsPipelineIdentity &&
            binding && binding->titleRoot == titleRoot && !binding->pipeline) {
            (void)binding->translatedOverlay.TriggerLazyCompile();
        }
    }
    if (pc_compat::TraceEnabled()) {
        static std::atomic<uint64_t> s_bind110Trace{0};
        if (pc_compat::ShouldSampleHotTrace(s_bind110Trace, FAILED(hr))) {
            pc_compat::Trace("[pc_compat] Scarlett graphics bind 0x110 list=%p root=%p -> 0x%08lX",
                             self, titleRoot, static_cast<DWORD>(hr));
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetGraphicsRoot32BitConstantsX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT num32BitValues,
    const void* pSrcData, UINT destOffsetIn32BitValues)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetGraphicsRoot32BitConstantsX", 0x140, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetGraphicsRoot32BitConstantsX", 0x140, _ReturnAddress(),
                            streamHr, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    constexpr UINT kStackConstantDwords = 64u;
    UINT32 stackValues[kStackConstantDwords];
    std::vector<UINT32> heapValues;
    const UINT32* stagedPtr = nullptr;
    if (num32BitValues > 0u) {
        if (!pSrcData || num32BitValues > (std::numeric_limits<SIZE_T>::max)() / sizeof(UINT32)) {
            self->RecordFailure("SetGraphicsRoot32BitConstantsX", 0x140, _ReturnAddress(),
                                E_INVALIDARG, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
            return;
        }
        UINT32* dst = stackValues;
        if (num32BitValues > kStackConstantDwords) {
            try {
                heapValues.resize(num32BitValues);
                dst = heapValues.data();
            } catch (const std::bad_alloc&) {
                self->RecordFailure("SetGraphicsRoot32BitConstantsX", 0x140, _ReturnAddress(),
                                    E_OUTOFMEMORY, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
                return;
            }
        }
        const SIZE_T want = static_cast<SIZE_T>(num32BitValues) * sizeof(UINT32);
        if (!pc_compat::detail::SehCopyCurrentProcessMemory(dst, pSrcData, want)) {
            self->RecordFailure("SetGraphicsRoot32BitConstantsX", 0x140, _ReturnAddress(),
                                E_INVALIDARG, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
            return;
        }
        stagedPtr = dst;
    }

    self->stagedGraphicsRootConstants.Stage(
        rootParameterIndex,
        std::span<const UINT32>(stagedPtr, num32BitValues),
        destOffsetIn32BitValues);
    if (rootParameterIndex == 4u || rootParameterIndex == 3u) {
        for (UINT i = 0u; i < num32BitValues; ++i) {
            const UINT slot = destOffsetIn32BitValues + i;
            if (slot == 0u) {
                self->lastRootC32Dw0 = stagedPtr[i];
                self->hasLastRootC32 = true;
            } else if (slot == 1u) {
                self->lastRootC32Dw1 = stagedPtr[i];
                self->hasLastRootC32 = true;
            }
        }
    }

    bool canForwardNative = false;
    if (!self->desktopGraphicsRootClobbered && self->activeDesktopGraphicsRoot &&
        self->rootSignatureCatalog && self->desktop &&
        self->desktop->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        if (const auto rsEntry = LookupCachedRootSignature(
                self->rootSignatureCatalog.get(), self->activeDesktopGraphicsRoot)) {
            canForwardNative = rsEntry->Accepts32BitConstants(
                rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        }
    }
    if (canForwardNative) {
        self->desktop->SetGraphicsRoot32BitConstants(
            rootParameterIndex, num32BitValues, stagedPtr, destOffsetIn32BitValues);
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> native140Count{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(native140Count, sample)) {
                pc_compat::Trace("[pc_compat] Scarlett graphics native slot=0x140 list=%p pso=%p root=%p "
                                 "p=%u n=%u off=%u (sample=%llu)",
                                 self, self->graphicsPipelineIdentity, self->activeDesktopGraphicsRoot,
                                 rootParameterIndex, num32BitValues, destOffsetIn32BitValues,
                                 static_cast<unsigned long long>(sample));
            }
        }
        return;
    }
    if (pc_compat::TraceEnabled()) {
        static std::atomic<UINT64> staged140Count{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(staged140Count, sample)) {
            const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
            pc_compat::Trace("[pc_compat] Scarlett graphics staged slot=0x140 list=%p pso=%p rva=0x%llX "
                             "p=%u n=%u off=%u clobbered=%u -> 0x00000000 (sample=%llu)",
                             self, self->graphicsPipelineIdentity, static_cast<unsigned long long>(rva),
                             rootParameterIndex, num32BitValues, destOffsetIn32BitValues,
                             self->desktopGraphicsRootClobbered ? 1u : 0u,
                             static_cast<unsigned long long>(sample));
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootSignatureX(ScarlettCommandList* self, const void* titleRoot)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetComputeRootSignatureX", 0x108, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, TraceArgValue(titleRoot));
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetComputeRootSignatureX", 0x108, _ReturnAddress(),
                            streamHr, TraceArgValue(titleRoot));
        return;
    }
    // Per D3D12 spec, re-binding the identical registered compute root signature is a no-op
    // that preserves staged root arguments and avoids cache/probe churn.
    if (titleRoot != nullptr &&
        titleRoot == self->computeRecording.ActiveTitleRoot() &&
        self->computeRecording.ActiveRoot() != nullptr) {
        if (self->computeRecording.ActiveTitlePso() != nullptr || self->graphicsPipelineIdentity == nullptr) {
            self->lastPipelineWasCompute = true;
        }
        return;
    }
    auto rsEntry = LookupCachedRootSignature(self->rootSignatureCatalog.get(), titleRoot);
    if (self->computeRecording.ActiveTitlePso() != nullptr || self->graphicsPipelineIdentity == nullptr) {
        self->lastPipelineWasCompute = true;
    }
    self->computeRecording.BindComputeRootSignature(titleRoot, rsEntry);
    if (pc_compat::TraceEnabled()) {
        auto& probe = AcquireComputeProbeSlot(self);
        if (probe.root != titleRoot) {
            probe.root = titleRoot;
            probe.params = {};
        }
    }
    if (!rsEntry) {
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> mock108Count{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(mock108Count, sample)) {
                const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
                pc_compat::Trace("[pc_compat] Scarlett compute mock slot=0x108 list=%p pso=%p rva=0x%llX "
                                 "root=%p -> 0x00000000 (sample=%llu)",
                                 self, self->computeRecording.ActiveTitlePso(),
                                 static_cast<unsigned long long>(rva), titleRoot,
                                 static_cast<unsigned long long>(sample));
            }
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootDescriptorTableX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 baseDescriptor)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetComputeRootDescriptorTableX", 0x118, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, rootParameterIndex, baseDescriptor);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetComputeRootDescriptorTableX", 0x118, _ReturnAddress(),
                            streamHr, rootParameterIndex, baseDescriptor);
        return;
    }
    self->computeRecording.StageDescriptorTable(rootParameterIndex, baseDescriptor);
    const bool traceEnabled = pc_compat::TraceEnabled();
    if (traceEnabled) {
        auto& probe = AcquireComputeProbeSlot(self);
        if (rootParameterIndex < probe.params.size()) {
            auto& slotParam = probe.params[rootParameterIndex];
            if (slotParam.kind != ComputeRootProbeSlot::Kind::Table || slotParam.value != baseDescriptor) {
                slotParam = {ComputeRootProbeSlot::Kind::Table, baseDescriptor, 0u};
            }
        }
    }
    if (!traceEnabled) {
        return;
    }
    const auto& activeRoot = self->computeRecording.ActiveRoot();
    D3D12_GPU_DESCRIPTOR_HANDLE nativeGpu{};
    ID3D12DescriptorHeap* visibleHeap = nullptr;
    const bool resolved = self->descriptors &&
        SUCCEEDED(self->descriptors->ResolveGpu(baseDescriptor, 1u, nativeGpu, &visibleHeap)) &&
        visibleHeap != nullptr;
    if (!activeRoot || !resolved) {
        static std::atomic<UINT64> mock118Count{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(mock118Count, sample)) {
            const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
            pc_compat::Trace("[pc_compat] Scarlett compute mock slot=0x118 list=%p pso=%p rva=0x%llX "
                             "p=%u desc=0x%llX resolved=%u -> 0x00000000 (sample=%llu)",
                             self, self->computeRecording.ActiveTitlePso(),
                             static_cast<unsigned long long>(rva), rootParameterIndex,
                             static_cast<unsigned long long>(baseDescriptor), resolved ? 1u : 0u,
                             static_cast<unsigned long long>(sample));
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRoot32BitConstantX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT srcData, UINT destOffsetIn32BitValues)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetComputeRoot32BitConstantX", 0x128, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, rootParameterIndex, srcData, destOffsetIn32BitValues);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetComputeRoot32BitConstantX", 0x128, _ReturnAddress(),
                            streamHr, rootParameterIndex, srcData, destOffsetIn32BitValues);
        return;
    }
    self->computeRecording.StageRoot32BitConstant(rootParameterIndex, srcData, destOffsetIn32BitValues);
    const bool traceEnabled = pc_compat::TraceEnabled();
    if (traceEnabled) {
        const UINT32 val = srcData;
        StageComputeProbeC32(self, rootParameterIndex, &val, 1u, destOffsetIn32BitValues);
    }
    if (traceEnabled) {
        const auto& activeRoot = self->computeRecording.ActiveRoot();
        const bool accepted =
            activeRoot && activeRoot->Accepts32BitConstants(rootParameterIndex, 1u, destOffsetIn32BitValues);
        if (!accepted) {
            static std::atomic<UINT64> mock128Count{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(mock128Count, sample)) {
                const UINT_PTR rva = ResolveCallerRvaCached(_ReturnAddress());
                pc_compat::Trace("[pc_compat] Scarlett compute mock slot=0x128 list=%p pso=%p rva=0x%llX "
                                 "p=%u val=0x%08X off=%u -> 0x00000000 (sample=%llu)",
                                 self, self->computeRecording.ActiveTitlePso(),
                                 static_cast<unsigned long long>(rva), rootParameterIndex,
                                 srcData, destOffsetIn32BitValues,
                                 static_cast<unsigned long long>(sample));
            }
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRoot32BitConstantsX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT num32BitValues,
    const void* pSrcData, UINT destOffsetIn32BitValues)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetComputeRoot32BitConstantsX", 0x138, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetComputeRoot32BitConstantsX", 0x138, _ReturnAddress(),
                            streamHr, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    constexpr UINT kMaxDwords = pc_compat::scarlett_compute::StagedRootConstants::kMaxDwordsPerParam;
    if (num32BitValues > kMaxDwords) {
        self->RecordFailure("SetComputeRoot32BitConstantsX", 0x138, _ReturnAddress(),
                            E_INVALIDARG, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    UINT32 values[kMaxDwords];
    if (num32BitValues > 0u) {
        const SIZE_T wantBytes = static_cast<SIZE_T>(num32BitValues) * sizeof(UINT32);
        if (!pSrcData || !pc_compat::detail::SehCopyCurrentProcessMemory(values, pSrcData, wantBytes)) {
            self->RecordFailure("SetComputeRoot32BitConstantsX", 0x138, _ReturnAddress(),
                                E_INVALIDARG, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
            return;
        }
    }
    self->computeRecording.StageRoot32BitConstants(
        rootParameterIndex,
        std::span<const UINT32>(values, num32BitValues),
        destOffsetIn32BitValues);
    const bool traceEnabled = pc_compat::TraceEnabled();
    if (traceEnabled) {
        StageComputeProbeC32(self, rootParameterIndex, values, num32BitValues, destOffsetIn32BitValues);
    }
    if (traceEnabled) {
        const auto& activeRoot = self->computeRecording.ActiveRoot();
        const bool accepted =
            activeRoot && activeRoot->Accepts32BitConstants(rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        if (!accepted) {
            static std::atomic<UINT64> mock138Count{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(mock138Count, sample)) {
                const UINT_PTR rva = ResolveCallerRvaCached(_ReturnAddress());
                pc_compat::Trace("[pc_compat] Scarlett compute mock slot=0x138 list=%p pso=%p rva=0x%llX "
                                 "p=%u n=%u off=%u -> 0x00000000 (sample=%llu)",
                                 self, self->computeRecording.ActiveTitlePso(),
                                 static_cast<unsigned long long>(rva), rootParameterIndex,
                                 num32BitValues, destOffsetIn32BitValues,
                                 static_cast<unsigned long long>(sample));
            }
        }
    }
}

namespace {

template<UINT Slot, ComputeRootProbeSlot::Kind Kind, auto Stage, auto Accepts>
void SetComputeRootView(
    ScarlettCommandList* list, UINT rootParameterIndex, UINT64 bufferLocation,
    const char* operation, void* caller)
{
    if (FAILED(list->recordingStatus)) {
        return;
    }
    if (list->closed) {
        list->RecordFailure(operation, Slot, caller, DXGI_ERROR_INVALID_CALL,
                            rootParameterIndex, bufferLocation);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(list->stream);
    if (FAILED(streamHr)) {
        list->RecordFailure(operation, Slot, caller, streamHr, rootParameterIndex, bufferLocation);
        return;
    }
    (list->computeRecording.*Stage)(rootParameterIndex, bufferLocation);
    const bool traceEnabled = pc_compat::TraceEnabled();
    if (traceEnabled) {
        auto& probe = AcquireComputeProbeSlot(list);
        if (rootParameterIndex < probe.params.size()) {
            auto& slotParam = probe.params[rootParameterIndex];
            if (slotParam.kind != Kind || slotParam.value != bufferLocation) {
                slotParam = {Kind, bufferLocation, 0u};
            }
        }
    }
    if (!traceEnabled) {
        return;
    }
    const auto& activeRoot = list->computeRecording.ActiveRoot();
    if (activeRoot && (activeRoot.get()->*Accepts)(rootParameterIndex)) {
        return;
    }
    static std::atomic<UINT64> mockCount{0};
    UINT64 sample = 0;
    if (ShouldSampleTrace(mockCount, sample)) {
        const UINT_PTR rva = ResolveCallerRvaCached(caller);
        pc_compat::Trace("[pc_compat] Scarlett compute mock slot=0x%X list=%p pso=%p rva=0x%llX "
                         "p=%u va=0x%llX -> 0x00000000 (sample=%llu)",
                         Slot, list, list->computeRecording.ActiveTitlePso(),
                         static_cast<unsigned long long>(rva), rootParameterIndex,
                         static_cast<unsigned long long>(bufferLocation),
                         static_cast<unsigned long long>(sample));
    }
}

} // namespace

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootCbvX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation)
{
    SetComputeRootView<0x148, ComputeRootProbeSlot::Kind::Cbv,
                       &pc_compat::scarlett_compute::ComputeCommandRecording::StageRootCbv,
                       &pc_compat::scarlett_compute::RootSignatureCatalog::Entry::AcceptsRootCbv>(
        self, rootParameterIndex, bufferLocation, "SetComputeRootCbvX", _ReturnAddress());
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootSrvX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation)
{
    SetComputeRootView<0x158, ComputeRootProbeSlot::Kind::Srv,
                       &pc_compat::scarlett_compute::ComputeCommandRecording::StageRootSrv,
                       &pc_compat::scarlett_compute::RootSignatureCatalog::Entry::AcceptsRootSrv>(
        self, rootParameterIndex, bufferLocation, "SetComputeRootSrvX", _ReturnAddress());
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootUavX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation)
{
    SetComputeRootView<0x168, ComputeRootProbeSlot::Kind::Uav,
                       &pc_compat::scarlett_compute::ComputeCommandRecording::StageRootUav,
                       &pc_compat::scarlett_compute::RootSignatureCatalog::Entry::AcceptsRootUav>(
        self, rootParameterIndex, bufferLocation, "SetComputeRootUavX", _ReturnAddress());
}

template<UINT Slot>
void ScarlettCommandList::DispatchCommon(
    ScarlettCommandList* self, const char* opName,
    UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ, UINT flags, void* caller)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure(opName, Slot, caller,
                            DXGI_ERROR_INVALID_CALL, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure(opName, Slot, caller,
                            streamHr, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }
    GetPhaseProfileCounters().computeRecordingAttempts.fetch_add(1ull);
    // A zero group count is a legal no-op, not a missing producer.
    if (threadGroupCountX == 0u || threadGroupCountY == 0u || threadGroupCountZ == 0u) {
        return;
    }
    if (self->desktop != nullptr && self->desktop->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    const void* const curTitlePso = self->computeRecording.ActiveTitlePso();
    const void* const curTitleRoot = self->computeRecording.ActiveTitleRoot();
    auto emitMockComputeTrace = [&](const char* reason) noexcept {
        if (!pc_compat::TraceEnabled()) {
            return;
        }
        static std::atomic<UINT64> fastMockCount{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(fastMockCount, sample)) {
            const UINT_PTR rva = ResolveCallerRvaCached(caller);
            pc_compat::Trace("[pc_compat] Scarlett compute mock slot=0x%X list=%p pso=%p root=%p reason=%s "
                             "rva=0x%llX groups=(%u,%u,%u) flags=0x%X -> 0x00000000 (sample=%llu)",
                             Slot, self, curTitlePso, curTitleRoot, reason,
                             static_cast<unsigned long long>(rva),
                             threadGroupCountX, threadGroupCountY, threadGroupCountZ,
                             flags, static_cast<unsigned long long>(sample));
            if (sample == 1u || sample == 16u || (sample >= 64u && (sample & (sample - 1u)) == 0u)) {
                TraceComputeDispatchCountersSummary("mock", sample);
            }
        }
    };

    HRESULT demandPsoHr = S_FALSE;
    const auto* activeComputePso = self->computeRecording.ActivePso().get();
    if (activeComputePso && (activeComputePso->dropOnly || activeComputePso->unavailableTranslation)) {
        pc_compat::d3d12_internal::AccumulateTranslatedComputePsoDropSample(
            activeComputePso, curTitlePso, /*indirect=*/false);
        self->RecordFailure("DispatchX: missing compute translation", Slot, caller,
                            E_NOTIMPL, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }
    demandPsoHr = ResolveDemandedComputePipeline(*self);
    activeComputePso = self->computeRecording.ActivePso().get();
    if (activeComputePso && activeComputePso->translatedPlan &&
        activeComputePso->translatedPlan->memory.Required() &&
        !self->translatedPageDirectory) {
        auto& counters = pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters();
        counters.skipped.fetch_add(1ull, std::memory_order_relaxed);
        counters.skipSlotMemoryDirect.fetch_add(1ull, std::memory_order_relaxed);
        self->RecordFailure("DispatchX: slot-memory backing unavailable", Slot, caller,
                            E_NOTIMPL, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }
    const bool computePipelineUnavailable =
        (!activeComputePso || activeComputePso->pendingTranslation || !activeComputePso->pipeline);
    const auto activeHeaps = std::span<ID3D12DescriptorHeap* const>(
        self->activeDesktopDescriptorHeaps.data(), self->activeDesktopDescriptorHeapCount);

    if (computePipelineUnavailable &&
        pc_compat::translated_shader_cache::StrictComputePsoDemand()) {
        self->RecordFailure("DispatchX: demanded compute PSO unavailable", Slot, caller,
                            FAILED(demandPsoHr) ? demandPsoHr : E_FAIL,
                            threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }
    if (computePipelineUnavailable && self->desktop != nullptr) {
        const char* const mockReason = activeComputePso ? "pending-compute-pso" : "missing-compute-pso";
        const D3D12_COMMAND_LIST_TYPE listType = self->desktop->GetType();
        if (listType == D3D12_COMMAND_LIST_TYPE_DIRECT ||
            listType == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
            pc_compat::scarlett_compute::GetComputeDispatchCounters()
                .skippedMockPso.fetch_add(1ull, std::memory_order_relaxed);
            if (pc_compat::TraceEnabled()) {
                const pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport mockReport{
                    pc_compat::scarlett_compute::ComputeCommandRecording::DispatchOutcome::DiagnosticMock,
                    S_OK, mockReason};
                TraceSampledPedSkinningComputeProbe(
                    Slot, self, mockReport,
                    threadGroupCountX, threadGroupCountY, threadGroupCountZ, caller);
                emitMockComputeTrace(mockReason);
            }
            return;
        }
    }

    pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport report{};
    {
        auto& phase = GetPhaseProfileCounters();
        ScopedPhaseTimer timer(phase.computeDispatchTicks, &phase.computeDispatchCount);
        ComputeRootVaResolveContext resolveCtx{};
        resolveCtx.registry = self->resourceRegistry.get();
        resolveCtx.desktopDevice = self->cachedDesktopDevice.Get();
        resolveCtx.desktopList = self->desktop.Get();
        resolveCtx.umaPool = self->computeRegistry ? &self->computeRegistry->UmaRootBuffers() : nullptr;
        resolveCtx.ownerToken = self->computeRegistry;
        resolveCtx.registryEpoch = resolveCtx.registry ? resolveCtx.registry->MutationEpoch() : 0ull;

        UmaBufferRefreshContext tableRefreshCtx{};
        tableRefreshCtx.device = self->cachedDesktopDevice.Get();
        tableRefreshCtx.cmdList = self->desktop.Get();
        tableRefreshCtx.transferResources = &self->transferResources;
        tableRefreshCtx.resourceRegistry = self->resourceRegistry.get();
        tableRefreshCtx.listKey = self;
        tableRefreshCtx.computeRecording = &self->computeRecording;
        tableRefreshCtx.listGeneration =
            (self->recordingGeneration * 0x9E3779B185EBCA87ull) ^ self->cpuCopyMutationEpoch;
        tableRefreshCtx.frameKey = self->activePassShared
            ? (self->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
            : 0ull;
        tableRefreshCtx.onGpuBufferCopy = &NotifyComputeUmaGpuBufferCopyForIndirectClamp;
        ScopedActiveComputeRefreshList activeRefreshGuard(self, tableRefreshCtx.listGeneration);

        const bool mockEnabled = !pc_compat::translated_shader_cache::StrictComputePsoDemand();
        auto invokeTryRecord = [&]() noexcept {
            const bool isTranslatedPso =
                (activeComputePso && activeComputePso->translatedPlan && activeComputePso->translatedRoot);
            if (isTranslatedPso) {
                OptTranslatedComputeExec optExec{};
                optExec.isIndirect = false;
                optExec.groupsX = threadGroupCountX;
                optExec.groupsY = threadGroupCountY;
                optExec.groupsZ = threadGroupCountZ;
                optExec.dispatchFlags = pc_compat::scarlett_compute::DispatchThreadDimensionsEnabled()
                    ? flags
                    : (flags & ~pc_compat::scarlett_compute::kScarlettDispatchFlagThreadDimensions);
                pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport optReport{};
                if (TryRecordTranslatedComputeOptimized(
                        self, activeHeaps, optExec, mockEnabled,
                        resolveCtx, tableRefreshCtx, optReport)) {
                    return optReport;
                }
            }
            // Only attach ScopedFallbackComputeUavShadowSync for non-translated compute PSOs;
            // TryRecordTranslatedCacheDispatchImpl already syncs lease UAV shadows internally.
            ScopedPhaseTimer subFallback(GetPhaseProfileCounters().computeSubFallbackTicks);
            ScopedFallbackComputeUavShadowSync fallbackShadowSync(
                isTranslatedPso ? nullptr : self,
                isTranslatedPso ? nullptr : self->descriptors.get());
            std::array<ID3D12Resource*, 16u> fallbackBoundTwins{};
            UINT fallbackBoundTwinCount = 0u;
            std::array<ID3D12Resource*, 16u> fallbackWrittenSources{};
            UINT fallbackWrittenSourceCount = 0u;
            if (pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().HasActiveTwins()) {
                CollectFallbackComputeStagedAliasResources(
                    self, self->descriptors.get(),
                    fallbackBoundTwins.data(), static_cast<UINT>(fallbackBoundTwins.size()),
                    fallbackBoundTwinCount,
                    fallbackWrittenSources.data(), static_cast<UINT>(fallbackWrittenSources.size()),
                    fallbackWrittenSourceCount);
                if (fallbackBoundTwinCount > 0u) {
                    SyncCrossFormatAliasTwinsBeforeCompute(
                        self, self->desktop.Get(),
                        fallbackBoundTwins.data(), fallbackBoundTwinCount,
                        fallbackWrittenSources.data(), fallbackWrittenSourceCount);
                }
            }
            const auto fallbackReport = self->computeRecording.TryRecordDispatch(
                self->desktop.Get(), self->descriptors.get(), activeHeaps,
                threadGroupCountX, threadGroupCountY, threadGroupCountZ, mockEnabled,
                (resolveCtx.registry || resolveCtx.umaPool) ? &ResolveComputeRootGpuVa : nullptr,
                &resolveCtx, resolveCtx.umaPool, flags,
                (tableRefreshCtx.resourceRegistry || self->descriptors)
                    ? &RefreshComputeTableUmaBuffersTrampoline
                    : nullptr,
                &tableRefreshCtx,
                &ResolveComputeTableViewTitleVaTrampoline, self);
            const bool fallbackOk =
                (fallbackReport.outcome ==
                 pc_compat::scarlett_compute::ComputeCommandRecording::DispatchOutcome::RecordedNative);
            fallbackShadowSync.Finish(fallbackOk);
            if (fallbackOk) {
                MarkCrossFormatAliasSourcesAfterCompute(
                    fallbackWrittenSources.data(), fallbackWrittenSourceCount,
                    nullptr, 0u);
            }
            return fallbackReport;
        };

        report = invokeTryRecord();

        // Safe bounds recovery for UMA-backed compute scratch buffers (regHit=0):
        // when a BVH / RadixSort / PrefixSum kernel hits root-va-insufficient-bounds because
        // a UMA root VA sat near a fragmented pool boundary or MEM_RESERVE tail (e.g. 0xCB9C5E680),
        // coalesce/expand a contiguous DEFAULT ALLOW_UNORDERED_ACCESS backing buffer in
        // ComputeRootUmaFastPool (capped at 64 MiB and only for valid mapped process VAs) and retry.
        if (report.outcome != pc_compat::scarlett_compute::ComputeCommandRecording::DispatchOutcome::RecordedNative &&
            report.isSkipRootVa &&
            report.reason != nullptr &&
            std::strcmp(report.reason, "root-va-insufficient-bounds") == 0 &&
            resolveCtx.umaPool != nullptr &&
            self->desktop != nullptr) {
            ComPtr<ID3D12Device> fallbackDev;
            ID3D12Device* dev = resolveCtx.desktopDevice;
            if (!dev && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
                dev = fallbackDev.Get();
            }
            UINT lastRecoveredParam = UINT_MAX;
            UINT64 lastRecoveredVa = 0ull;
            for (UINT attempt = 0u; attempt < 4u && dev != nullptr; ++attempt) {
                if (report.outcome == pc_compat::scarlett_compute::ComputeCommandRecording::DispatchOutcome::RecordedNative ||
                    !report.isSkipRootVa ||
                    !report.reason ||
                    std::strcmp(report.reason, "root-va-insufficient-bounds") != 0 ||
                    report.failedTitleVa == 0ull ||
                    (report.failedParamType != D3D12_ROOT_PARAMETER_TYPE_UAV &&
                     report.failedParamType != D3D12_ROOT_PARAMETER_TYPE_SRV)) {
                    break;
                }
                if (report.failedParamIndex == lastRecoveredParam &&
                    report.failedTitleVa == lastRecoveredVa) {
                    break;
                }
                // Never override a genuinely smaller registered native resource buffer.
                bool ownedByRegistry = false;
                if (resolveCtx.registry) {
                    pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
                    if (resolveCtx.registry->TryPeekAnyMetadata(
                            report.failedTitleVa, meta, D3D12_RESOURCE_DIMENSION_BUFFER) &&
                        CanSatisfyComputeBufferParam(
                            report.failedParamType, meta.desc, meta.offset, meta.backingBytes)) {
                        ownedByRegistry = true;
                    }
                }
                if (ownedByRegistry) {
                    break;
                }
                const auto& probeSlot = AcquireComputeProbeSlot(self);
                UINT64 neededBytes = EstimateKnownKernelMinRootBytes(
                    activeComputePso, report.failedParamIndex, threadGroupCountX, probeSlot);
                if (neededBytes == 0ull || neededBytes > kComputeUmaMaxBoundsExpandBytes) {
                    break;
                }
                pc_compat::scarlett_compute::ResolvedRootGpuVa recovered{};
                bool didRecover = false;
                if (!resolveCtx.umaPool->ResolveWithBounds(
                        resolveCtx.registry, resolveCtx.registryEpoch,
                        dev, report.failedTitleVa, report.failedParamType,
                        neededBytes, recovered, nullptr, &didRecover) ||
                    recovered.remainingBytes < neededBytes) {
                    break;
                }
                lastRecoveredParam = report.failedParamIndex;
                lastRecoveredVa = report.failedTitleVa;
                if (pc_compat::TraceEnabled()) {
                    static std::atomic<UINT64> s_boundsRecSamples{0ull};
                    UINT64 sample = 0ull;
                    if (ShouldSampleTrace(s_boundsRecSamples, sample)) {
                        pc_compat::Trace(
                            "[pc_compat][compute-uma-root] bounds-recovered sample=%llu p=%u ptype=%u "
                            "titleVa=0x%llX needed=%llu rem=%llu width=%llu gx=%u",
                            static_cast<unsigned long long>(sample),
                            report.failedParamIndex,
                            static_cast<UINT>(report.failedParamType),
                            static_cast<unsigned long long>(report.failedTitleVa),
                            static_cast<unsigned long long>(neededBytes),
                            static_cast<unsigned long long>(recovered.remainingBytes),
                            static_cast<unsigned long long>(recovered.desc.Width),
                            threadGroupCountX);
                    }
                }
                report = invokeTryRecord();
            }
        }
    }
    if (report.outcome == pc_compat::scarlett_compute::ComputeCommandRecording::DispatchOutcome::RecordedNative) {
        self->desktopGraphicsRootClobbered = true;
        self->activeDesktopGraphicsRoot = nullptr;
        // A direct compute dispatch may produce indirect argument buffers consumed later.
        self->NotifyIndirectClampBarrierOrWrite(nullptr);
        const UINT effectiveX = report.convertedThreadDimensions ? report.effectiveGroupsX : threadGroupCountX;
        const UINT effectiveY = report.convertedThreadDimensions ? report.effectiveGroupsY : threadGroupCountY;
        const UINT effectiveZ = report.convertedThreadDimensions ? report.effectiveGroupsZ : threadGroupCountZ;
        {
            const auto& activePso = self->computeRecording.ActivePso();
            const uint8_t* shaPtr = (activePso && activePso->translatedPlan)
                ? activePso->translatedPlan->sourceSha256.data()
                : nullptr;
            self->PushRecentOpTrace(1u, shaPtr, effectiveX, effectiveY, effectiveZ,
                                    static_cast<UINT64>(flags));
        }
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> nativeCount{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(nativeCount, sample)) {
                pc_compat::Trace("[pc_compat] Scarlett compute native dispatch 0x%X list=%p pso=%p root=%p "
                                 "groups=(%u,%u,%u) threads=(%u,%u,%u) threadDims=%u flags=0x%X (sample=%llu)",
                                 Slot, self, self->computeRecording.ActiveTitlePso(),
                                 self->computeRecording.ActiveTitleRoot(),
                                 effectiveX, effectiveY, effectiveZ,
                                 threadGroupCountX, threadGroupCountY, threadGroupCountZ,
                                 report.convertedThreadDimensions ? 1u : 0u,
                                 flags, static_cast<unsigned long long>(sample));
                TraceComputeDispatchCountersSummary("native", sample);
            }
        }
        return;
    }
    if (report.outcome == pc_compat::scarlett_compute::ComputeCommandRecording::DispatchOutcome::DiagnosticMock) {
        if (pc_compat::TraceEnabled()) {
            TraceSampledComputeSkipDiagnostic(Slot, self, report, caller);
            TraceSampledPedSkinningComputeProbe(
                Slot, self, report, threadGroupCountX, threadGroupCountY, threadGroupCountZ, caller);
            static std::atomic<UINT64> mockCount{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(mockCount, sample)) {
                const UINT_PTR rva = ResolveCallerRvaCached(caller);
                pc_compat::Trace("[pc_compat] Scarlett compute mock slot=0x%X list=%p pso=%p root=%p reason=%s "
                                 "rva=0x%llX groups=(%u,%u,%u) flags=0x%X -> 0x00000000 (sample=%llu)",
                                 Slot, self, self->computeRecording.ActiveTitlePso(),
                                 self->computeRecording.ActiveTitleRoot(),
                                 report.reason, static_cast<unsigned long long>(rva),
                                 threadGroupCountX, threadGroupCountY, threadGroupCountZ,
                                 flags, static_cast<unsigned long long>(sample));
                if (sample == 1u || sample == 16u || (sample >= 64u && (sample & (sample - 1u)) == 0u)) {
                    TraceComputeDispatchCountersSummary("mock", sample);
                }
            }
        }
        return;
    }
    self->RecordFailure(report.reason ? report.reason : opName, Slot, caller,
                        FAILED(report.status) ? report.status : E_NOTIMPL,
                        threadGroupCountX, threadGroupCountY, threadGroupCountZ);
}

void STDMETHODCALLTYPE ScarlettCommandList::DispatchX(
    ScarlettCommandList* self, UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ)
{
    DispatchCommon<0x70>(
        self, "DispatchX", threadGroupCountX, threadGroupCountY, threadGroupCountZ, 0u, _ReturnAddress());
}

void STDMETHODCALLTYPE ScarlettCommandList::DispatchWithFlagsX(
    ScarlettCommandList* self, UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ, UINT flags)
{
    DispatchCommon<0x280>(
        self, "DispatchWithFlagsX", threadGroupCountX, threadGroupCountY, threadGroupCountZ, flags, _ReturnAddress());
}

HRESULT ResolveDemandedComputePipeline(ScarlettCommandList& list, bool* attemptedLazyResolve) noexcept
{
    namespace cache = pc_compat::translated_shader_cache;
    auto& recording = list.computeRecording;
    const auto& registry = list.computeRegistry;
    if (attemptedLazyResolve) {
        *attemptedLazyResolve = false;
    }
    const auto& active = recording.ActivePso();
    if (active && (active->dropOnly || active->unavailableTranslation)) {
        return E_NOTIMPL;
    }
    if (active && !active->pendingTranslation && active->pipeline) {
        return S_OK;
    }
    const void* const titlePso = recording.ActiveTitlePso();
    if (!titlePso || !registry) {
        return S_FALSE;
    }

    // Another recording thread may have published the PSO while this list was bound.
    const auto bindReady = [&]() noexcept {
        auto latest = registry->Find(titlePso);
        if (!latest || latest->pendingTranslation || !latest->pipeline ||
            latest->dropOnly || latest->unavailableTranslation) {
            return false;
        }
        recording.BindComputePipeline(latest, titlePso);
        return true;
    };
    if (bindReady()) {
        return S_OK;
    }
    if (attemptedLazyResolve) {
        *attemptedLazyResolve = true;
    }
    HRESULT hr = S_FALSE;
    auto& lazy = cache::LazyComputePsoRegistry::Global();
    if (auto mat = lazy.ResolveOnBind(titlePso, !cache::LazyComputePsoAsyncOnMiss(),
                                      nullptr, &hr, /*unregisterOnResolve=*/false)) {
        hr = registry->AttachTranslatedOverlay(
            titlePso, mat->pipeline.Get(), mat->rootSignature.Get(), mat->plan);
        if (SUCCEEDED(hr)) {
            lazy.Unregister(titlePso);
        }
    }
    return bindReady() ? S_OK : (hr == S_OK ? E_FAIL : hr);
}

bool ScarlettCommandList::TryRecordTranslatedIndirectCompute(
    ID3D12CommandSignature* cmdSig, UINT maxCount, ID3D12Resource* clampedArgs,
    UINT64 clampedArgOffset, ID3D12Resource* countBuf, UINT64 countOffset,
    bool* outMayMutateLiveBatchInputs) noexcept
{
    if (outMayMutateLiveBatchInputs) {
        *outMayMutateLiveBatchInputs = true;
    }
    using namespace binding_detail;
    if (FAILED(recordingStatus) || closed || !desktop || !cmdSig || !clampedArgs || maxCount == 0u) {
        return false;
    }
    const D3D12_COMMAND_LIST_TYPE listType = desktop->GetType();
    if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
        listType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        return false;
    }
    if (listType == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop.Get());
    }
    // ScarlettIndirectClampPass just ran its own compute shader on desktop;
    // force the translated compute bind filter to rebind root/PSO cleanly.
    computeRecording.InvalidateDesktopPipeline();
    const HRESULT demandPsoHr = ResolveDemandedComputePipeline(*this);
    const auto* activeComputePso = computeRecording.ActivePso().get();
    if (!activeComputePso || activeComputePso->pendingTranslation || !activeComputePso->pipeline ||
        !activeComputePso->translatedPlan || !activeComputePso->translatedRoot) {
        if (pc_compat::translated_shader_cache::StrictComputePsoDemand()) {
            RecordFailure("ExecuteIndirectX: demanded compute PSO unavailable", 0x1E8,
                          _ReturnAddress(), FAILED(demandPsoHr) ? demandPsoHr : E_FAIL, maxCount);
        }
        return false;
    }
    const auto activeHeaps = std::span<ID3D12DescriptorHeap* const>(
        activeDesktopDescriptorHeaps.data(), activeDesktopDescriptorHeapCount);
    auto& phase = GetPhaseProfileCounters();
    ScopedPhaseTimer timer(phase.computeDispatchTicks, &phase.computeDispatchCount);
    ComputeRootVaResolveContext resolveCtx{};
    resolveCtx.registry = resourceRegistry.get();
    resolveCtx.desktopDevice = cachedDesktopDevice.Get();
    resolveCtx.desktopList = desktop.Get();
    resolveCtx.umaPool = computeRegistry ? &computeRegistry->UmaRootBuffers() : nullptr;
    resolveCtx.ownerToken = computeRegistry;
    resolveCtx.registryEpoch = resolveCtx.registry ? resolveCtx.registry->MutationEpoch() : 0ull;

    UmaBufferRefreshContext tableRefreshCtx{};
    tableRefreshCtx.device = cachedDesktopDevice.Get();
    tableRefreshCtx.cmdList = desktop.Get();
    tableRefreshCtx.transferResources = &transferResources;
    tableRefreshCtx.resourceRegistry = resourceRegistry.get();
    tableRefreshCtx.listKey = this;
    tableRefreshCtx.computeRecording = &computeRecording;
    tableRefreshCtx.listGeneration =
        (recordingGeneration * 0x9E3779B185EBCA87ull) ^ cpuCopyMutationEpoch;
    tableRefreshCtx.frameKey = activePassShared
        ? (activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
        : 0ull;
    tableRefreshCtx.onGpuBufferCopy = &NotifyComputeUmaGpuBufferCopyForIndirectClamp;
    ScopedActiveComputeRefreshList activeRefreshGuard(this, tableRefreshCtx.listGeneration);

    pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport report{};
    OptTranslatedComputeExec optExec{};
    optExec.isIndirect = true;
    optExec.cmdSig = cmdSig;
    optExec.maxCount = maxCount;
    optExec.argBuffer = clampedArgs;
    optExec.argOffset = clampedArgOffset;
    optExec.countBuffer = countBuf;
    optExec.countOffset = countOffset;
    const bool mockEnabled = !pc_compat::translated_shader_cache::StrictComputePsoDemand();
    if (!TryRecordTranslatedComputeOptimized(
            this, activeHeaps, optExec,
            mockEnabled,
            resolveCtx, tableRefreshCtx, report, outMayMutateLiveBatchInputs)) {
        if (outMayMutateLiveBatchInputs) {
            *outMayMutateLiveBatchInputs = true;
        }
        std::array<ID3D12Resource*, 16u> fallbackBoundTwins{};
        UINT fallbackBoundTwinCount = 0u;
        std::array<ID3D12Resource*, 16u> fallbackWrittenSources{};
        UINT fallbackWrittenSourceCount = 0u;
        if (pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().HasActiveTwins()) {
            CollectFallbackComputeStagedAliasResources(
                this, descriptors.get(),
                fallbackBoundTwins.data(), static_cast<UINT>(fallbackBoundTwins.size()),
                fallbackBoundTwinCount,
                fallbackWrittenSources.data(), static_cast<UINT>(fallbackWrittenSources.size()),
                fallbackWrittenSourceCount);
            if (fallbackBoundTwinCount > 0u) {
                SyncCrossFormatAliasTwinsBeforeCompute(
                    this, desktop.Get(),
                    fallbackBoundTwins.data(), fallbackBoundTwinCount,
                    fallbackWrittenSources.data(), fallbackWrittenSourceCount);
            }
        }
        report = computeRecording.TryRecordTranslatedIndirectDispatch(
            desktop.Get(), descriptors.get(), activeHeaps,
            cmdSig, maxCount, clampedArgs, clampedArgOffset, countBuf, countOffset,
            mockEnabled,
            (resolveCtx.registry || resolveCtx.umaPool) ? &ResolveComputeRootGpuVa : nullptr,
            &resolveCtx, resolveCtx.umaPool,
            (tableRefreshCtx.resourceRegistry || descriptors)
                ? &RefreshComputeTableUmaBuffersTrampoline
                : nullptr,
            &tableRefreshCtx,
            &ResolveComputeTableViewTitleVaTrampoline, this);
        if (report.outcome ==
            pc_compat::scarlett_compute::ComputeCommandRecording::DispatchOutcome::RecordedNative) {
            MarkCrossFormatAliasSourcesAfterCompute(
                fallbackWrittenSources.data(), fallbackWrittenSourceCount,
                nullptr, 0u);
        }
    }
    if (report.outcome == pc_compat::scarlett_compute::ComputeCommandRecording::DispatchOutcome::RecordedNative) {
        {
            const uint8_t* shaPtr = (activeComputePso && activeComputePso->translatedPlan)
                ? activeComputePso->translatedPlan->sourceSha256.data()
                : nullptr;
            PushRecentOpTrace(2u, shaPtr, maxCount, static_cast<UINT32>(clampedArgOffset),
                              static_cast<UINT32>(countOffset), countBuf ? 1ull : 0ull);
        }
        desktopGraphicsRootClobbered = true;
        activeDesktopGraphicsRoot = nullptr;
        return true;
    }
    if (pc_compat::TraceEnabled()) {
        static std::atomic<UINT64> s_indirectSkipCount{0ull};
        UINT64 sample = 0ull;
        if (ShouldSampleTrace(s_indirectSkipCount, sample)) {
            pc_compat::Trace(
                "[pc_compat][translated-compute] indirect-skip reason=%s list=%p pso=%p maxCount=%u (sample=%llu)",
                report.reason ? report.reason : "unknown", this,
                computeRecording.ActiveTitlePso(), maxCount,
                static_cast<unsigned long long>(sample));
        }
    }
    if (pc_compat::translated_shader_cache::StrictComputePsoDemand()) {
        RecordFailure("ExecuteIndirectX: compute recording rejected", 0x1E8,
                      _ReturnAddress(), FAILED(report.status) ? report.status : E_NOTIMPL, maxCount);
    }
    return false;
}

// EXE+0x3299B passes the 32-bit reference from context+0x12368.
void STDMETHODCALLTYPE ScarlettCommandList::SetStencilRefX(ScarlettCommandList* self, UINT ref)
{
    self->lastStencilRef = ref;
    self->RecordGraphicsState("SetStencilRefX", 0xC0, _ReturnAddress(), [ref](ID3D12GraphicsCommandList& list) {
        list.OMSetStencilRef(ref);
        return S_OK;
    }, ref);
}

// EXE+0x32A06 passes four floats from context+0x12310.
void STDMETHODCALLTYPE ScarlettCommandList::SetBlendFactorX(ScarlettCommandList* self, const FLOAT* factors)
{
    self->RecordGraphicsState("SetBlendFactorX", 0xB8, _ReturnAddress(), [self, factors](ID3D12GraphicsCommandList& list) {
        std::array<FLOAT, 4> values{1.0f, 1.0f, 1.0f, 1.0f};
        if (factors && !pc_compat::detail::SehCopyCurrentProcessMemory(values.data(), factors, sizeof(values))) {
            return E_INVALIDARG;
        }
        list.OMSetBlendFactor(factors ? values.data() : nullptr);
        if (factors) {
            std::array<FLOAT, 4> sanitized = values;
            for (FLOAT& v : sanitized) {
                if (!std::isfinite(v)) {
                    v = 0.0f;
                }
            }
            self->hasLastBlendFactor = true;
            self->lastBlendFactor = sanitized;
        } else {
            self->hasLastBlendFactor = false;
            self->lastBlendFactor = {1.0f, 1.0f, 1.0f, 1.0f};
        }
        return S_OK;
    }, TraceArgValue(factors));
}

// EXE+0x33403 passes a stack array of rectangles.
void STDMETHODCALLTYPE ScarlettCommandList::SetScissorRectsX(ScarlettCommandList* self, UINT count, const D3D12_RECT* rects)
{
    self->RecordGraphicsState("SetScissorRectsX", 0xB0, _ReturnAddress(), [self, count, rects](ID3D12GraphicsCommandList& list) {
        std::array<D3D12_RECT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> values{};
        if (count > values.size() ||
            (count && (!rects || !pc_compat::detail::SehCopyCurrentProcessMemory(
                                     values.data(), rects,
                                     static_cast<SIZE_T>(count) * sizeof(values[0]))))) {
            return E_INVALIDARG;
        }
        for (UINT i = 0; i < count; ++i) {
            if (values[i].left > values[i].right || values[i].top > values[i].bottom) {
                return E_INVALIDARG;
            }
        }
        list.RSSetScissorRects(count, count ? values.data() : nullptr);
        self->hasLastScissor = count > 0;
        self->lastScissorCount = count;
        if (count > 0) {
            self->lastScissor = values[0];
            for (UINT i = 0; i < count; ++i) {
                self->lastScissors[i] = values[i];
            }
        }
        return S_OK;
    }, count, TraceArgValue(rects));
}

// EXE+0x33431 passes the six floats at context+0x12338.
void STDMETHODCALLTYPE ScarlettCommandList::SetViewportsX(ScarlettCommandList* self, UINT count, const D3D12_VIEWPORT* viewports)
{
    self->RecordGraphicsState("SetViewportsX", 0xA8, _ReturnAddress(), [self, count, viewports](ID3D12GraphicsCommandList& list) {
        std::array<D3D12_VIEWPORT, D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> values{};
        if (count > values.size() ||
            (count && (!viewports || !pc_compat::detail::SehCopyCurrentProcessMemory(
                                         values.data(), viewports,
                                         static_cast<SIZE_T>(count) * sizeof(values[0]))))) {
            return E_INVALIDARG;
        }
        for (UINT i = 0; i < count; ++i) {
            const auto& v = values[i];
            if (!std::isfinite(v.TopLeftX) || !std::isfinite(v.TopLeftY) ||
                !std::isfinite(v.Width) || !std::isfinite(v.Height) ||
                !std::isfinite(v.MinDepth) || !std::isfinite(v.MaxDepth) ||
                v.Width < 0 || v.Height < 0 ||
                v.TopLeftX < D3D12_VIEWPORT_BOUNDS_MIN || v.TopLeftY < D3D12_VIEWPORT_BOUNDS_MIN ||
                v.TopLeftX + v.Width > D3D12_VIEWPORT_BOUNDS_MAX ||
                v.TopLeftY + v.Height > D3D12_VIEWPORT_BOUNDS_MAX ||
                v.MinDepth < 0 || v.MinDepth > 1 || v.MaxDepth < 0 || v.MaxDepth > 1) {
                return E_INVALIDARG;
            }
        }
        list.RSSetViewports(count, count ? values.data() : nullptr);
        self->hasLastViewport = count > 0;
        self->lastViewportCount = count;
        if (count > 0) {
            self->lastViewport = values[0];
            for (UINT i = 0; i < count; ++i) {
                self->lastViewports[i] = values[i];
            }
        }
        return S_OK;
    }, count, TraceArgValue(viewports));
}

// EXE+0x33390 passes the low and high depth bounds in XMM1 and XMM2.
void STDMETHODCALLTYPE ScarlettCommandList::SetDepthBoundsX(ScarlettCommandList* self, FLOAT minimum, FLOAT maximum)
{
    self->RecordGraphicsState("SetDepthBoundsX", 0x230, _ReturnAddress(), [self, minimum, maximum](ID3D12GraphicsCommandList& list) -> HRESULT {
        if (!(minimum >= 0 && minimum <= maximum && maximum <= 1)) {
            return E_INVALIDARG;
        }
        if (!self->cachedFeatures.initialized) {
            ComPtr<ID3D12Device> device;
            const HRESULT devHr = list.GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
            if (FAILED(devHr)) {
                return devHr;
            }
            self->cachedFeatures = CachedDeviceFeatures::Query(device.Get());
        }
        if (!self->cachedFeatures.depthBoundsSupported) {
            // Every PSO on this device has the bounds test disabled. The
            // full interval imposes no additional restriction.
            return minimum == 0 && maximum == 1 ? S_OK : DXGI_ERROR_UNSUPPORTED;
        }
        ComPtr<ID3D12GraphicsCommandList1> list1;
        const HRESULT hr = list.QueryInterface(IID_PPV_ARGS(list1.GetAddressOf()));
        if (SUCCEEDED(hr)) {
            list1->OMSetDepthBounds(minimum, maximum);
            self->hasLastDepthBounds = true;
            self->lastDepthBoundsMin = minimum;
            self->lastDepthBoundsMax = maximum;
        }
        return hr;
    }, std::bit_cast<UINT32>(minimum), std::bit_cast<UINT32>(maximum));
}

UINT64 ScarlettCommandList::ComputeEdgeHash(const std::byte* head, size_t headBytes,
                                            const std::byte* tail, size_t tailBytes) noexcept
{
    UINT64 hash = 14695981039346656037ull;
    const auto mix = [&](const std::byte* data, size_t count) {
        for (size_t i = 0; i < count; ++i) {
            hash ^= static_cast<unsigned char>(data[i]);
            hash *= 1099511628211ull;
        }
    };
    mix(head, headBytes);
    mix(tail, tailBytes);
    return hash;
}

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

// The caller at 0x3281A passes a scalar and ignores the return register.
// Report the recording failure through Close and queue validation.
void STDMETHODCALLTYPE ScarlettCommandList::SetGraphicsState258X(ScarlettCommandList* self, UINT value)
{
    if (value <= 1) {
        if (pc_compat::TraceEnabled()) {
            static std::atomic<uint64_t> s_state258NoopTrace{0};
            if (pc_compat::ShouldSampleHotTrace(s_state258NoopTrace, FAILED(self->recordingStatus))) {
                pc_compat::Trace("[pc_compat] Scarlett graphics state 0x258 diagnostic-noop list=%p pso=%p value=%u status=0x%08lX",
                                 self, self->graphicsPipelineIdentity, value, static_cast<DWORD>(self->recordingStatus));
            }
        }
        return;
    }
    const HRESULT hr = E_INVALIDARG;
    if (SUCCEEDED(self->recordingStatus)) {
        self->RecordFailure("SetGraphicsState258X", 0x258, _ReturnAddress(), hr, value);
    }
    if (Enabled(L"PC_COMPAT_D3D12_DIAG_SLOT_258")) {
        pc_compat::Trace("[pc_compat] Scarlett graphics state 0x258 list=%p pso=%p value=%u -> 0x%08lX",
                         self, self->graphicsPipelineIdentity, value, static_cast<DWORD>(self->recordingStatus));
    }
}

// EXE+0x329E3 passes four packed 16-bit coverage masks in RDX.
void STDMETHODCALLTYPE ScarlettCommandList::SetSampleCoverageMaskX(ScarlettCommandList* self, UINT64 mask)
{
    const char* action = "skipped";
    self->RecordGraphicsState("SetSampleCoverageMaskX", 0x470, _ReturnAddress(), [&](ID3D12GraphicsCommandList&) -> HRESULT {
        // A full mask does not restrict the sample mask baked into the desktop PSO.
        if (mask == UINT64_MAX) {
            action = "full-coverage";
            return S_OK;
        }
        // Desktop D3D12 has a PSO-wide mask. Xbox can specify a separate
        // mask for each pixel of a quad. Preserve the PSO's coverage until
        // translated shaders can express the non-uniform mask.
        action = "quad-mask-unapplied";
        return S_FALSE;
    }, mask);
    if (pc_compat::TraceEnabled()) {
        static std::atomic<uint64_t> s_state470Trace{0};
        if (pc_compat::ShouldSampleHotTrace(s_state470Trace, FAILED(self->recordingStatus))) {
            pc_compat::Trace("[pc_compat] Scarlett graphics state 0x470 %s list=%p pso=%p mask=0x%016llX status=0x%08lX",
                             action, self, self->graphicsPipelineIdentity, static_cast<unsigned long long>(mask),
                             static_cast<DWORD>(self->recordingStatus));
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetRenderTargetsX(ScarlettCommandList* self, UINT count,
    const D3D12_CPU_DESCRIPTOR_HANDLE* targets, BOOL contiguous, const D3D12_CPU_DESCRIPTOR_HANDLE* depth)
{
    const char* stage = FAILED(self->recordingStatus) ? "recording-already-failed" : "list-state";
    SIZE_T firstRtv = 0;
    SIZE_T dsvHandle = 0;
    self->RecordGraphicsState("SetRenderTargetsX", 0x190, _ReturnAddress(), [&](ID3D12GraphicsCommandList& list) -> HRESULT {
        if (!self->descriptors) {
            stage = "missing-bridge";
            return E_NOTIMPL;
        }
        std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> handles{};
        D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
        stage = "rtv-input";
        const UINT handleCount = contiguous && count > 0u ? 1u : count;
        if (count > handles.size() || (handleCount && (!targets ||
            !pc_compat::detail::SehCopyCurrentProcessMemory(
                handles.data(), targets, static_cast<SIZE_T>(handleCount) * sizeof(handles[0]))))) {
            return E_INVALIDARG;
        }
        firstRtv = handles[0].ptr;
        if (contiguous && count > 1u) {
            // This bridge exposes RTV heap addresses with the desktop increment.
            const UINT stride = self->cachedDesktopDevice
                ? self->cachedDesktopDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
                : 0u;
            const SIZE_T endOffset = static_cast<SIZE_T>(count - 1u) * stride;
            if (stride == 0u || firstRtv == 0u || firstRtv > SIZE_MAX - endOffset) {
                return E_INVALIDARG;
            }
            D3D12_CPU_DESCRIPTOR_HANDLE nativeStart{};
            const HRESULT hr = self->descriptors->ResolveCpu(
                D3D12_DESCRIPTOR_HEAP_TYPE_RTV, firstRtv, count, nativeStart);
            if (FAILED(hr)) {
                return hr;
            }
            for (UINT i = 1u; i < count; ++i) {
                handles[i].ptr = firstRtv + static_cast<SIZE_T>(i) * stride;
            }
        }
        stage = "dsv-input";
        if (depth && !pc_compat::detail::SehCopyCurrentProcessMemory(&dsv, depth, sizeof(dsv))) {
            return E_INVALIDARG;
        }
        dsvHandle = dsv.ptr;
        stage = "attachments";
        return pc_compat::BindScarlettAttachments(list, *self->descriptors, {handles.data(), count},
            dsv.ptr ? &dsv : nullptr, self->clearResources, &self->clearAttachments, &stage,
            &self->attachmentScratch);
    }, count, TraceArgValue(targets), TraceArgValue(depth));
    if (pc_compat::TraceEnabled()) {
        static std::atomic<uint64_t> s_state190Trace{0};
        if (pc_compat::ShouldSampleHotTrace(s_state190Trace, FAILED(self->recordingStatus))) {
            pc_compat::Trace("[pc_compat] Scarlett graphics state 0x190 list=%p rec=%llu count=%u contiguous=%d "
                             "rtvArg=%p dsvArg=%p firstRtv=0x%llX dsv=0x%llX stage=%s status=0x%08lX",
                             self, self->recordingGeneration, count, contiguous, targets, depth,
                             firstRtv, dsvHandle, stage, static_cast<DWORD>(self->recordingStatus));
        }
    }
    if (SUCCEEDED(self->recordingStatus)) {
        if (self->activePassShared && count >= 3u &&
            self->clearAttachments.color[0].resource && self->clearAttachments.depth.resource) {
            self->activePassShared->RecordGBufferTargets(
                self->clearAttachments.color[0].resource.Get(), self->clearAttachments.color[0].format,
                self->clearAttachments.color[1].resource.Get(), self->clearAttachments.color[1].format,
                self->clearAttachments.color[2].resource.Get(), self->clearAttachments.color[2].format,
                self->clearAttachments.depth.resource.Get(), self->clearAttachments.depth.format,
                count);
        } else if (self->activePassShared && count == 1u && self->clearAttachments.color[0].resource) {
            ID3D12Resource* const rt0 = self->clearAttachments.color[0].resource.Get();
            const DXGI_FORMAT rtFmt = self->clearAttachments.color[0].format;
            if (rtFmt == DXGI_FORMAT_R16G16B16A16_FLOAT || rtFmt == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
                rtFmt == DXGI_FORMAT_R11G11B10_FLOAT) {
                const D3D12_RESOURCE_DESC d = rt0->GetDesc();
                if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width >= 1280u && d.Height >= 720u) {
                    self->activePassShared->RecordHdrSceneTarget(rt0, rtFmt);
                }
            } else if (rtFmt == DXGI_FORMAT_R10G10B10A2_UNORM || rtFmt == DXGI_FORMAT_R10G10B10A2_TYPELESS) {
                const D3D12_RESOURCE_DESC d = rt0->GetDesc();
                if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width >= 1280u && d.Height >= 720u) {
                    self->activePassShared->RecordLdrTonemapTarget(rt0, rtFmt);
                }
            }
        }
    }
}

__declspec(noinline) void STDMETHODCALLTYPE ScarlettCommandList::SetGraphicsRootSrvX(ScarlettCommandList* self,
                                                                                     UINT parameter, UINT64 titleVA)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetGraphicsRootSrvX", 0x160, _ReturnAddress(), DXGI_ERROR_INVALID_CALL, parameter, titleVA);
        return;
    }
    if (parameter < self->lastRootSrv160VaByParam.size()) {
        self->lastRootSrv160VaByParam[parameter] = titleVA;
        const UINT8 paramBit = static_cast<UINT8>(1u << parameter);
        if (titleVA >= 0x10000ull) {
            self->lastRootSrv160Mask = static_cast<UINT8>(self->lastRootSrv160Mask | paramBit);
        } else {
            self->lastRootSrv160Mask = static_cast<UINT8>(self->lastRootSrv160Mask & static_cast<UINT8>(~paramBit));
        }
        self->lastRootSrv160LastParam = static_cast<UINT8>(parameter);
    }
    if (parameter == 3u || parameter == 2u) {
        self->lastRootSrv160Va = titleVA;
    }
    if (pc_compat::TraceEnabled()) {
        static std::atomic<UINT64> srvMockCount{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(srvMockCount, sample)) {
            pc_compat::Trace("[pc_compat] Scarlett graphics mock slot=0x160 list=%p pso=%p p=%u titleVA=0x%llX -> 0x00000000 (sample=%llu)",
                             self, self->graphicsPipelineIdentity, parameter,
                             static_cast<unsigned long long>(titleVA), static_cast<unsigned long long>(sample));
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetGraphicsRootDescriptorTableX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 baseDescriptor)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetGraphicsRootDescriptorTableX", 0x120, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, rootParameterIndex, baseDescriptor);
        return;
    }
    if (rootParameterIndex < self->lastRootTableArg.size()) {
        self->lastRootTableArg[rootParameterIndex] = baseDescriptor;
    }
    if (pc_compat::TraceEnabled()) {
        static std::atomic<UINT64> mock120Count{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(mock120Count, sample)) {
            const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
            pc_compat::Trace("[pc_compat] Scarlett graphics mock slot=0x120 list=%p pso=%p rva=0x%llX "
                             "argc=2 args=%016llX,%016llX -> 0x00000000 (sample=%llu)",
                             self, self->graphicsPipelineIdentity, static_cast<unsigned long long>(rva),
                             static_cast<unsigned long long>(rootParameterIndex),
                             static_cast<unsigned long long>(baseDescriptor),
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
