#include "../scarlett_srv_backing.h"
#include "../../common/pc_compat_hash.h"
#include "../memory/scarlett_upload_policy.h"
#include "../memory/scarlett_mapped_identity.h"
#include "../scarlett_resource_format_policy.h"

#include <new>

namespace pc_compat {

namespace srv_backing {

// Each slab owns its native resource and budget charge until the last range
// is released. Free-list metadata is preallocated, so lease destruction cannot
// fail or silently lose free space.
struct CbvUploadSlab {
    static constexpr UINT kMinBytes = 512u * 1024u;
    static constexpr UINT kMaxBytes = 2u * 1024u * 1024u;
    static constexpr UINT kBlockBytes = 256u;
    struct Range { UINT first; UINT count; };
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    std::byte* mapped = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS gpuBase = 0;
    UINT capacityBytes = kMinBytes;
    std::shared_ptr<ScarlettVramBudget> budget;
    bool gpuUpload = false;
    bool accounted = false;
    std::mutex mutex;
    std::vector<Range> free;

    ~CbvUploadSlab() noexcept {
        if (resource && mapped) resource->Unmap(0u, nullptr);
        resource.Reset();
        if (accounted && budget) {
            if (gpuUpload) budget->RecordPooledGpuUploadFree(capacityBytes);
            else budget->RecordStagingFree(capacityBytes);
        }
    }
    HRESULT Init(ID3D12Device* device, std::shared_ptr<ScarlettVramBudget> b, UINT desiredBytes) {
        const UINT clampedBytes = (std::min)(
            kMaxBytes,
            (std::max)(kMinBytes, static_cast<UINT>(AlignUp256(desiredBytes))));
        capacityBytes = clampedBytes;
        const UINT totalBlocks = capacityBytes / kBlockBytes;
        free.reserve(totalBlocks + 1u);
        free.push_back({0u, totalBlocks});
        budget = std::move(b);
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, capacityBytes, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        const D3D12_RANGE noRead{0, 0};
        const auto create = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state) noexcept {
            const D3D12_HEAP_PROPERTIES hp{type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            HRESULT hr = device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE,
                &desc, state, nullptr, IID_PPV_ARGS(resource.ReleaseAndGetAddressOf()));
            if (FAILED(hr)) return hr;
            if (!resource) return E_FAIL;
            void* ptr = nullptr;
            hr = resource->Map(0u, &noRead, &ptr);
            if (FAILED(hr) || !ptr) {
                resource.Reset();
                return FAILED(hr) ? hr : E_FAIL;
            }
            mapped = static_cast<std::byte*>(ptr);
            gpuBase = resource->GetGPUVirtualAddress();
            if (!gpuBase || (gpuBase & 255u)) {
                resource->Unmap(0u, &noRead);
                mapped = nullptr;
                resource.Reset();
                return E_FAIL;
            }
            return S_OK;
        };
        HRESULT hr = E_FAIL;
        if (UseGpuUploadForDynamicBuffer(device) &&
            (!budget || budget->HasLocalUploadRoom(capacityBytes))) {
            hr = create(D3D12_HEAP_TYPE_GPU_UPLOAD, D3D12_RESOURCE_STATE_COMMON);
            gpuUpload = SUCCEEDED(hr);
        }
        if (FAILED(hr)) {
            hr = create(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        }
        if (FAILED(hr)) return hr;
        if (budget) {
            if (gpuUpload) budget->RecordPooledGpuUploadAlloc(capacityBytes);
            else budget->RecordStagingAlloc(capacityBytes);
            accounted = true;
        }
        return S_OK;
    }
    bool Allocate(UINT count, UINT& first) noexcept {
        std::lock_guard lock(mutex);
        for (auto it = free.begin(); it != free.end(); ++it) {
            if (it->count < count) continue;
            first = it->first;
            it->first += count;
            it->count -= count;
            if (!it->count) free.erase(it);
            return true;
        }
        return false;
    }
    void Release(UINT first, UINT count) noexcept {
        std::lock_guard lock(mutex);
        auto it = std::lower_bound(free.begin(), free.end(), first,
            [](const Range& r, UINT pos) { return r.first < pos; });
        if (it != free.begin()) {
            auto prev = it - 1;
            if (prev->first + prev->count == first) {
                prev->count += count;
                if (it != free.end() && prev->first + prev->count == it->first) {
                    prev->count += it->count;
                    free.erase(it);
                }
                return;
            }
        }
        if (it != free.end() && first + count == it->first) {
            it->first = first;
            it->count += count;
        } else {
            free.insert(it, Range{first, count});
        }
    }
    bool Empty() noexcept {
        std::lock_guard lock(mutex);
        return free.size() == 1u && free.front().count == capacityBytes / kBlockBytes;
    }
};

struct CbvRangeLease {
    std::shared_ptr<CbvUploadSlab> slab;
    UINT first = 0;
    UINT count = 0;
    ~CbvRangeLease() noexcept {
        if (slab) slab->Release(first, count);
    }
};

// Sharded shared-lock read-through weak cache so repeated CBV staging hits
// across parallel workers never contend on cbvStagingMutex_ or mutex_.
// Holds only weak_ptr entries so no COM/D3D12 object lifetimes are extended.
struct FastCbvMemoEntry {
    const ScarlettSrvBackingResolver* owner = nullptr;
    ID3D12Device* device = nullptr;
    uint64_t titleAddr = 0ull;
    uint32_t titleSize = 0u;
    uint32_t tail = 0u;
    uint64_t hashLo = 0ull;
    uint64_t hashHi = 0ull;
    uint64_t head = 0ull;
    std::weak_ptr<const ScarlettDescriptorBridge::CbvSnapshot> snapshot;
};

struct FastCbvMemoShard {
    static constexpr size_t kSlotsPerShard = 128u;
    SRWLOCK lock = SRWLOCK_INIT;
    std::array<FastCbvMemoEntry, kSlotsPerShard> entries{};
};

struct FastCbvMemoTable {
    static constexpr size_t kShardCount = 64u;
    std::array<FastCbvMemoShard, kShardCount> shards{};

    static FastCbvMemoTable* TryGet() noexcept {
        static std::once_flag initOnce;
        static std::unique_ptr<FastCbvMemoTable> instance;
        std::call_once(initOnce, []() noexcept {
            instance.reset(new (std::nothrow) FastCbvMemoTable());
        });
        return instance.get();
    }
};

struct AlignedCbvBufferDeleter {
    void operator()(std::byte* ptr) const noexcept {
        if (ptr) {
            ::operator delete[](ptr, std::align_val_t{64});
        }
    }
};

} // namespace srv_backing

HRESULT ScarlettSrvBackingResolver::StageConstantBufferView(
    UINT64 titleAddr, UINT titleSizeBytes, D3D12_CONSTANT_BUFFER_VIEW_DESC& outDesc,
    ScarlettDescriptorBridge::CbvSnapshotPtr& outSnapshot) noexcept
{
    outDesc = {};
    outSnapshot.reset();
    const auto fail = [&](HRESULT hr) noexcept {
        cbvFailed_.fetch_add(1u, std::memory_order_relaxed);
        return hr;
    };
    if (!device_ || !titleAddr || !titleSizeBytes || titleSizeBytes > kMaxCbvBytes)
        return fail(E_INVALIDARG);
    const UINT alignedSize = static_cast<UINT>(srv_backing::AlignUp256(titleSizeBytes));
    // Capture the title bytes once, outside allocator locks. Use a 1 KiB inline
    // stack buffer so standard CBVs avoid _chkstk stack probes, a lazy 4 KiB
    // thread-local buffer (8 B in .tls$) for 1..4 KiB CBVs, and an aligned heap
    // buffer only for oversized CBVs (> 4 KiB).
    constexpr UINT kInlineCbvBytes = 1024u;
    constexpr UINT kTlsCbvBytes = 4096u;
    alignas(64) std::byte inlineBytes[kInlineCbvBytes];
    std::unique_ptr<std::byte[], srv_backing::AlignedCbvBufferDeleter> heapBytes;
    std::byte* copyBuf = inlineBytes;
    if (alignedSize > kInlineCbvBytes) {
        if (alignedSize <= kTlsCbvBytes) {
            static thread_local std::unique_ptr<std::byte[], srv_backing::AlignedCbvBufferDeleter> tlsBytes;
            if (!tlsBytes) {
                tlsBytes.reset(static_cast<std::byte*>(
                    ::operator new[](kTlsCbvBytes, std::align_val_t{64}, std::nothrow)));
            }
            if (tlsBytes) {
                copyBuf = tlsBytes.get();
            } else {
                return fail(E_OUTOFMEMORY);
            }
        } else {
            heapBytes.reset(static_cast<std::byte*>(
                ::operator new[](alignedSize, std::align_val_t{64}, std::nothrow)));
            if (!heapBytes) {
                return fail(E_OUTOFMEMORY);
            }
            copyBuf = heapBytes.get();
        }
    }
    uint64_t lo = 0, hi = 0, head = 0;
    uint32_t tail = 0;
    if (!srv_backing::SafeCopyAndHashCbv128(titleAddr, copyBuf, titleSizeBytes,
            alignedSize, lo, hi, head, tail))
        return fail(E_NOINTERFACE);

    const uint64_t key = pc_compat::hash::SplitMix64(
        titleAddr ^ (uint64_t{titleSizeBytes} * pc_compat::hash::kFibHash64Multiplier));
    const uint64_t fastKey = key ^ pc_compat::hash::SplitMix64(
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(this)));
    srv_backing::FastCbvMemoTable* const fastTable = srv_backing::FastCbvMemoTable::TryGet();
    srv_backing::FastCbvMemoShard* const fastShard = fastTable
        ? &fastTable->shards[(fastKey >> 7u) & (srv_backing::FastCbvMemoTable::kShardCount - 1u)]
        : nullptr;
    const size_t fastSlot0 = static_cast<size_t>(fastKey) & (srv_backing::FastCbvMemoShard::kSlotsPerShard - 2u);
    const size_t fastSlot1 = fastSlot0 | 1u;
    ID3D12Device* const rawDevice = device_.Get();
    if (fastShard) {
        ScarlettDescriptorBridge::CbvSnapshotPtr fastHit;
        AcquireSRWLockShared(&fastShard->lock);
        for (const size_t probeSlot : {fastSlot0, fastSlot1}) {
            const auto& fe = fastShard->entries[probeSlot];
            if (fe.owner == this && fe.device == rawDevice &&
                fe.titleAddr == titleAddr && fe.titleSize == titleSizeBytes &&
                fe.hashLo == lo && fe.hashHi == hi && fe.head == head && fe.tail == tail) {
                fastHit = fe.snapshot.lock();
                if (fastHit) {
                    break;
                }
            }
        }
        ReleaseSRWLockShared(&fastShard->lock);
        if (fastHit) {
            outDesc = fastHit->desc;
            outSnapshot = std::move(fastHit);
            cbvStaged_.fetch_add(1u, std::memory_order_relaxed);
            return S_OK;
        }
    }

    const auto publishFastMemo = [&](const ScarlettDescriptorBridge::CbvSnapshotPtr& snap) noexcept {
        if (!fastShard || !snap) {
            return;
        }
        AcquireSRWLockExclusive(&fastShard->lock);
        size_t targetSlot = fastSlot0;
        const auto& e0 = fastShard->entries[fastSlot0];
        const auto& e1 = fastShard->entries[fastSlot1];
        if (e0.owner == this && e0.device == rawDevice &&
            e0.titleAddr == titleAddr && e0.titleSize == titleSizeBytes) {
            targetSlot = fastSlot0;
        } else if (e1.owner == this && e1.device == rawDevice &&
                   e1.titleAddr == titleAddr && e1.titleSize == titleSizeBytes) {
            targetSlot = fastSlot1;
        } else if (e0.owner != nullptr && !e0.snapshot.expired()) {
            targetSlot = (e1.owner == nullptr || e1.snapshot.expired())
                ? fastSlot1
                : ((fastKey & 1u) ? fastSlot1 : fastSlot0);
        }
        fastShard->entries[targetSlot] = srv_backing::FastCbvMemoEntry{
            this, rawDevice, titleAddr, titleSizeBytes, tail, lo, hi, head, snap};
        ReleaseSRWLockExclusive(&fastShard->lock);
    };

    try {
        ScarlettDescriptorBridge::CbvSnapshotPtr resultSnapshot;
        D3D12_CONSTANT_BUFFER_VIEW_DESC resultDesc{};
        std::shared_ptr<srv_backing::CbvUploadSlab> discardedSlab;
        {
            std::unique_lock<std::mutex> lock(cbvStagingMutex_);
            if (!cbvState_) cbvState_ = std::make_unique<srv_backing::CbvUploadState>();
            auto& state = *cbvState_;
            auto& memo = state.memo[key & (srv_backing::kSharedCbvMemoSlots - 1u)];
            if (memo.titleAddr == titleAddr && memo.titleSize == titleSizeBytes &&
                memo.hashLo == lo && memo.hashHi == hi && memo.head == head && memo.tail == tail) {
                if (auto hit = memo.snapshot.lock()) {
                    resultDesc = hit->desc;
                    resultSnapshot = std::move(hit);
                }
            }
            if (!resultSnapshot) {
                // A memo is weak. Only descriptors/recordings (and current staging)
                // keep ranges alive. Keep one empty slab for reuse; return the rest.
                if (state.slabs.size() > 1u) {
                    bool keptEmpty = false;
                    state.slabs.erase(std::remove_if(state.slabs.begin(), state.slabs.end(),
                        [&](const auto& slab) {
                            if (!slab->Empty()) return false;
                            if (keptEmpty) return true;
                            keptEmpty = true;
                            return false;
                        }), state.slabs.end());
                }
                auto lease = std::make_shared<srv_backing::CbvRangeLease>();
                auto snapshot = std::make_shared<ScarlettDescriptorBridge::CbvSnapshot>();
                constexpr UINT block = srv_backing::CbvUploadSlab::kBlockBytes;
                const UINT count = alignedSize / block;
                for (const auto& slab : state.slabs) {
                    if (slab->Allocate(count, lease->first)) {
                        lease->slab = slab;
                        break;
                    }
                }
                if (!lease->slab) {
                    UINT desiredSlabBytes = srv_backing::CbvUploadSlab::kMinBytes;
                    for (const auto& existing : state.slabs) {
                        const UINT doubled = (existing->capacityBytes <= srv_backing::CbvUploadSlab::kMaxBytes / 2u)
                            ? (existing->capacityBytes * 2u)
                            : srv_backing::CbvUploadSlab::kMaxBytes;
                        desiredSlabBytes = (std::max)(desiredSlabBytes, doubled);
                    }
                    desiredSlabBytes = (std::max)(desiredSlabBytes, alignedSize);
                    // Release cbvStagingMutex_ before acquiring mutex_ or calling
                    // CreateCommittedResource/Map to keep lock ordering clean and
                    // avoid stalling other threads on D3D12 resource creation.
                    lock.unlock();
                    std::shared_ptr<ScarlettVramBudget> budget;
                    {
                        std::lock_guard<std::mutex> resolverLock(mutex_);
                        budget = vramBudget_;
                    }
                    auto newSlab = std::make_shared<srv_backing::CbvUploadSlab>();
                    const HRESULT hr = newSlab->Init(rawDevice, std::move(budget), desiredSlabBytes);
                    if (FAILED(hr)) return fail(hr);
                    lock.lock();
                    if (!cbvState_) cbvState_ = std::make_unique<srv_backing::CbvUploadState>();
                    auto& memoAfter = cbvState_->memo[key & (srv_backing::kSharedCbvMemoSlots - 1u)];
                    if (memoAfter.titleAddr == titleAddr && memoAfter.titleSize == titleSizeBytes &&
                        memoAfter.hashLo == lo && memoAfter.hashHi == hi &&
                        memoAfter.head == head && memoAfter.tail == tail) {
                        if (auto hit = memoAfter.snapshot.lock()) {
                            discardedSlab = std::move(newSlab);
                            resultDesc = hit->desc;
                            resultSnapshot = std::move(hit);
                        }
                    }
                    if (!resultSnapshot) {
                        if (!newSlab->Allocate(count, lease->first)) {
                            discardedSlab = std::move(newSlab);
                            return fail(E_UNEXPECTED);
                        }
                        lease->slab = newSlab;
                        cbvState_->slabs.push_back(std::move(newSlab));
                    }
                }
                if (!resultSnapshot) {
                    lease->count = count;
                    auto& slab = *lease->slab;
                    const UINT offset = lease->first * block;
                    std::memcpy(slab.mapped + offset, copyBuf, alignedSize);
                    // Publish only after WC upload writes are visible.
                    _mm_sfence();
                    snapshot->desc = {slab.gpuBase + offset, alignedSize};
                    snapshot->backing = std::move(lease);
                    cbvState_->memo[key & (srv_backing::kSharedCbvMemoSlots - 1u)] = {
                        titleAddr, titleSizeBytes, lo, hi, head, tail, snapshot};
                    resultDesc = snapshot->desc;
                    resultSnapshot = std::move(snapshot);
                }
            }
        }
        discardedSlab.reset();
        publishFastMemo(resultSnapshot);
        outDesc = resultDesc;
        outSnapshot = std::move(resultSnapshot);
        cbvStaged_.fetch_add(1u, std::memory_order_relaxed);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return fail(E_OUTOFMEMORY);
    } catch (...) {
        return fail(E_FAIL);
    }
}

bool ScarlettSrvBackingResolver::QueryFormatSupport1(DXGI_FORMAT fmt, UINT& outSupport1) const noexcept
{
    outSupport1 = 0u;
    if (!device_) {
        return false;
    }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
    if (!scarlett_format_policy_detail::QueryFormatSupport(*device_.Get(), fmt, support)) {
        return false;
    }
    outSupport1 = static_cast<UINT>(support.Support1);
    return true;
}

bool ScarlettSrvBackingResolver::SupportsTypedBufferSrv(DXGI_FORMAT fmt) const noexcept
{
    if (fmt == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    UINT support1 = 0u;
    return QueryFormatSupport1(fmt, support1) &&
           (support1 & D3D12_FORMAT_SUPPORT1_BUFFER) != 0u &&
           (support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD) != 0u;
}

bool ScarlettSrvBackingResolver::SupportsTextureSrv(D3D12_RESOURCE_DIMENSION dim, DXGI_FORMAT fmt) const noexcept
{
    if (fmt == DXGI_FORMAT_UNKNOWN || srv_backing::IsTypelessFormat(fmt)) {
        return false;
    }
    UINT dimBit = 0u;
    switch (dim) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D: dimBit = D3D12_FORMAT_SUPPORT1_TEXTURE1D; break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D: dimBit = D3D12_FORMAT_SUPPORT1_TEXTURE2D; break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D: dimBit = D3D12_FORMAT_SUPPORT1_TEXTURE3D; break;
    default: return false;
    }
    UINT support1 = 0u;
    if (!QueryFormatSupport1(fmt, support1)) {
        return false;
    }
    return (support1 & dimBit) != 0u &&
           (support1 & (D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE | D3D12_FORMAT_SUPPORT1_SHADER_LOAD)) != 0u;
}

bool ScarlettSrvBackingResolver::SupportsMsaaTextureSrv(DXGI_FORMAT fmt) const noexcept
{
    if (fmt == DXGI_FORMAT_UNKNOWN || srv_backing::IsTypelessFormat(fmt) || srv_backing::IsBlockCompressedFormat(fmt)) {
        return false;
    }
    UINT support1 = 0u;
    if (!QueryFormatSupport1(fmt, support1)) {
        return false;
    }
    return (support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) != 0u &&
           (support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_LOAD) != 0u;
}

void ScarlettSrvBackingResolver::RetireResourceLocked(
    Microsoft::WRL::ComPtr<ID3D12Resource>&& res, UINT64 bytes,
    bool isTexture,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* droppedOut,
    UINT64* droppedTexBytesOut,
    UINT64* droppedBufBytesOut) noexcept
{
    if (!res) {
        return;
    }
    try {
        retiredResources_.push_back(RetiredResource{std::move(res), bytes, isTexture});
        retiredBytes_ += bytes;
        if (isTexture) {
            retiredTextureBytes_ += bytes;
        } else {
            retiredBufferBytes_ += bytes;
            // Proactively shed exclusively-owned dead UPLOAD buffers so retired staging
            // does not linger up to kRetiredRingMaxBytes when no texture drain is pending.
            constexpr UINT64 kRetiredBufReclaimThreshold = 8ull * 1024ull * 1024ull;
            if (retiredBufferBytes_ > kRetiredBufReclaimThreshold) {
                for (auto it = retiredResources_.begin(); it != retiredResources_.end(); ) {
                    if (!it->isTexture &&
                        (!it->resource || pc_compat::pool_core::IsComExclusivelyOwned(it->resource.Get()))) {
                        const UINT64 b = it->bytes;
                        retiredBytes_ = (retiredBytes_ >= b) ? (retiredBytes_ - b) : 0ull;
                        retiredBufferBytes_ = (retiredBufferBytes_ >= b) ? (retiredBufferBytes_ - b) : 0ull;
                        if (droppedBufBytesOut) {
                            *droppedBufBytesOut += b;
                        }
                        if (droppedOut && it->resource) {
                            try {
                                droppedOut->push_back(std::move(it->resource));
                            } catch (...) {
                            }
                        }
                        it = retiredResources_.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
        }
        while (retiredResources_.size() > kRetiredRingMaxCount ||
               (retiredResources_.size() > 1u && retiredBytes_ > kRetiredRingMaxBytes)) {
            const UINT64 frontBytes = retiredResources_.front().bytes;
            const bool frontIsTex = retiredResources_.front().isTexture;
            retiredBytes_ = (retiredBytes_ >= frontBytes)
                ? (retiredBytes_ - frontBytes)
                : 0ull;
            if (frontIsTex) {
                retiredTextureBytes_ = (retiredTextureBytes_ >= frontBytes)
                    ? (retiredTextureBytes_ - frontBytes)
                    : 0ull;
                if (droppedTexBytesOut) {
                    *droppedTexBytesOut += frontBytes;
                }
            } else {
                retiredBufferBytes_ = (retiredBufferBytes_ >= frontBytes)
                    ? (retiredBufferBytes_ - frontBytes)
                    : 0ull;
                if (droppedBufBytesOut) {
                    *droppedBufBytesOut += frontBytes;
                }
            }
            if (droppedOut && retiredResources_.front().resource) {
                try {
                    droppedOut->push_back(std::move(retiredResources_.front().resource));
                } catch (...) {
                }
            }
            retiredResources_.pop_front();
        }
    } catch (...) {
        // If deque growth fails, drop the evicted resource safely.
        res.Reset();
        if (isTexture) {
            if (droppedTexBytesOut) {
                *droppedTexBytesOut += bytes;
            }
        } else {
            if (droppedBufBytesOut) {
                *droppedBufBytesOut += bytes;
            }
        }
    }
}

UINT64 ScarlettSrvBackingResolver::TrimUmaBuffersTo(UINT64 targetBytes) noexcept
{
    TextureEvictionFn evictionFn = nullptr;
    void* evictionCtx = nullptr;
    std::shared_ptr<ScarlettVramBudget> budget;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> evictedKeepAlive;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedRetired;
    UINT64 evictedBytes = 0ull;
    UINT64 droppedTexBytes = 0ull;
    UINT64 droppedBufBytes = 0ull;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        evictionFn = textureEvictionFn_;
        evictionCtx = textureEvictionCtx_;
        budget = vramBudget_;
        while (!umaBufferLru_.empty() && umaUploadBytes_ > targetBytes) {
            const UmaBufferKey victimKey = umaBufferLru_.back();
            umaBufferLru_.pop_back();
            const auto vit = umaBuffers_.find(victimKey);
            if (vit != umaBuffers_.end()) {
                const UINT64 victimBytes = vit->second.bytes;
                umaUploadBytes_ = (umaUploadBytes_ >= victimBytes)
                    ? (umaUploadBytes_ - victimBytes)
                    : 0ull;
                evictedBytes += victimBytes;
                Microsoft::WRL::ComPtr<ID3D12Resource> victimRes = std::move(vit->second.resource);
                umaBuffers_.erase(vit);
                if (victimRes) {
                    if (evictionFn) {
                        try {
                            evictedKeepAlive.push_back(victimRes);
                        } catch (...) {
                        }
                    }
                    RetireResourceLocked(std::move(victimRes), victimBytes, /*isTexture=*/false,
                                         &droppedRetired, &droppedTexBytes, &droppedBufBytes);
                }
            }
        }
        liveUmaBufferBytes_.store(umaUploadBytes_, std::memory_order_relaxed);
        // Also reclaim exclusively owned retired UPLOAD buffers immediately so dead
        // buffers do not sit in retiredResources_ holding L0 staging commitment.
        for (auto it = retiredResources_.begin(); it != retiredResources_.end(); ) {
            if (!it->isTexture &&
                (!it->resource || pc_compat::pool_core::IsComExclusivelyOwned(it->resource.Get()))) {
                const UINT64 b = it->bytes;
                retiredBytes_ = (retiredBytes_ >= b) ? (retiredBytes_ - b) : 0ull;
                retiredBufferBytes_ = (retiredBufferBytes_ >= b) ? (retiredBufferBytes_ - b) : 0ull;
                droppedBufBytes += b;
                if (it->resource) {
                    try {
                        droppedRetired.push_back(std::move(it->resource));
                    } catch (...) {
                    }
                }
                it = retiredResources_.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (evictionFn) {
        for (const auto& evictedRes : evictedKeepAlive) {
            if (evictedRes) {
                evictionFn(evictionCtx, evictedRes.Get());
            }
        }
    }
    evictedKeepAlive.clear();
    srv_backing::UmaUploadRecyclePool::Instance().ForgetDropped(droppedRetired);
    srv_backing::UmaUploadRecyclePool::Instance().TrimTo(
        this, targetBytes == 0ull ? 0ull : (targetBytes / 2ull));
    srv_backing::TrimUmaBufferSlabPoolForOwner(this);
    droppedRetired.clear();
    if (budget) {
        if (droppedTexBytes > 0ull) {
            budget->RecordSrvTextureFree(droppedTexBytes);
        }
        if (droppedBufBytes > 0ull) {
            budget->RecordStagingFree(droppedBufBytes);
        }
    }
    return evictedBytes;
}

HRESULT ScarlettSrvBackingResolver::GetOrCreateUploadBuffer(
    UINT64 titleAddr, UINT64 copyBytes,
    Microsoft::WRL::ComPtr<ID3D12Resource>& out, bool allowPhysical) noexcept
{
    out.Reset();
    const UINT64 allocBytes = srv_backing::AlignUp256(copyBytes);
    if (allocBytes == 0ull || allocBytes > kMaxSingleUmaBufferBytes || allocBytes > kMaxTotalUmaBufferBytes) {
        return E_OUTOFMEMORY;
    }
    const UINT64 backingBytes = srv_backing::RoundUploadRecycleBucketBytes(allocBytes);
    // D3D12 committed UPLOAD buffers allocate at least a 64 KiB WDDM segment
    // page even when Width < 64 KiB; charge actual NonLocal commitment.
    const UINT64 accountedBytes = (std::max)(backingBytes, 64ull * 1024ull);
    const bool usePersistentPool = (backingBytes >= srv_backing::UmaUploadRecyclePool::kMinRecycleBytes);
    // Only explicit, fully committed physical spans can share immutable snapshots.
    const auto physical = allowPhysical
        ? mapped_identity::QueryDirectPhysicalSpan(titleAddr, static_cast<SIZE_T>(copyBytes))
        : mapped_identity::DirectPhysicalSpan{};
    const UmaBufferKey key = physical.Valid()
        ? UmaBufferKey{physical.firstPfn, copyBytes, physical.byteOffset, true}
        : UmaBufferKey{titleAddr, allocBytes, 0ull, false};
    const auto shard = (key.address ^ (key.address >> 12u) ^
                        (key.bytes >> 8u) ^ key.physicalByteOffset) % umaBufferCreationLocks_.size();
    std::unique_lock creationLock(umaBufferCreationLocks_[shard]);
    const auto mappingCurrent = [&]() noexcept {
        return !key.physical || physical.SameObservation(
            mapped_identity::QueryDirectPhysicalSpan(titleAddr, static_cast<SIZE_T>(copyBytes)));
    };
    const auto retryUnshared = [&]() noexcept {
        creationLock.unlock();
        return GetOrCreateUploadBuffer(titleAddr, copyBytes, out, false);
    };
    if (!mappingCurrent()) return retryUnshared();
    const UINT64 ownerEpoch = umaTextureResolverEpoch_.load(std::memory_order_acquire);
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    UINT64 cachedCopyBytes = 0ull;
    uint64_t cachedDigestLo = 0ull;
    uint64_t cachedDigestHi = 0ull;
    bool cachedHasDigest = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = umaBuffers_.find(key);
        if (it != umaBuffers_.end()) {
            if (it->second.lruIt != umaBufferLru_.begin()) {
                umaBufferLru_.splice(umaBufferLru_.begin(), umaBufferLru_, it->second.lruIt);
            }
            buffer = it->second.resource;
            cachedCopyBytes = it->second.copyBytes;
            cachedDigestLo = it->second.digestLo;
            cachedDigestHi = it->second.digestHi;
            cachedHasDigest = it->second.hasDigest;
        }
    }

    // Coherency check before allocating or overwriting: skip Map/memcpy/Unmap when cached
    // buffer bytes are unchanged. If cached bytes changed, allocate a fresh UPLOAD buffer
    // and retire the previous one so in-flight GPU draws never read torn or overwritten data.
    constexpr UINT64 kFullDigestMaxBytes = 256ull * 1024ull;
    // Sampling cannot establish equivalence of different virtual aliases.
    const bool fullDigest = key.physical || (copyBytes <= kFullDigestMaxBytes);
    uint64_t digestLo = 0ull;
    uint64_t digestHi = 0ull;
    const bool hasDigest = srv_backing::SafeHashUmaBytes128(
        titleAddr, copyBytes, fullDigest, digestLo, digestHi);
    if (key.physical && (!hasDigest || !mappingCurrent())) return retryUnshared();
    if (buffer && hasDigest && cachedHasDigest &&
        cachedCopyBytes == copyBytes &&
        cachedDigestLo == digestLo &&
        cachedDigestHi == digestHi) {
        out = std::move(buffer);
        return S_OK;
    }

    auto& recyclePool = srv_backing::UmaUploadRecyclePool::Instance();

    const auto acquireOrCreateUploadResource = [&](Microsoft::WRL::ComPtr<ID3D12Resource>& outRes,
                                                   std::byte*& outMapped) noexcept -> HRESULT {
        outRes.Reset();
        outMapped = nullptr;
        if (usePersistentPool &&
            recyclePool.Acquire(this, device_.Get(), ownerEpoch, backingBytes, outRes, outMapped) &&
            outRes && outMapped) {
            return S_OK;
        }
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                         D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, backingBytes, 1, 1, 1,
                                       DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                       D3D12_RESOURCE_FLAG_NONE};
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        const HRESULT hr = device_->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(hr) || !created) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        if (usePersistentPool) {
            void* mappedRaw = nullptr;
            const D3D12_RANGE noRead{0, 0};
            if (SUCCEEDED(created->Map(0, &noRead, &mappedRaw)) && mappedRaw) {
                outMapped = static_cast<std::byte*>(mappedRaw);
                recyclePool.RegisterMapped(
                    this, device_.Get(), ownerEpoch, created.Get(), outMapped, backingBytes);
            }
        }
        outRes = std::move(created);
        return S_OK;
    };

    const auto copyIntoUploadResource = [&](ID3D12Resource& dstRes, std::byte* persistentMapped) noexcept -> bool {
        std::byte* dstBytes = persistentMapped;
        bool mappedLocally = false;
        if (!dstBytes) {
            void* mapped = nullptr;
            const D3D12_RANGE noRead{0, 0};
            if (FAILED(dstRes.Map(0, &noRead, &mapped)) || !mapped) {
                return false;
            }
            dstBytes = static_cast<std::byte*>(mapped);
            mappedLocally = true;
        }
        bool copied = true;
        if (key.physical) {
            // The cache digest describes the bytes actually copied, not an earlier observation.
            copied = srv_backing::SafeHashUmaBytes128(
                titleAddr, copyBytes, true, digestLo, digestHi, dstBytes);
            if (copied && allocBytes > copyBytes) {
                std::memset(dstBytes + copyBytes, 0, static_cast<size_t>(allocBytes - copyBytes));
            }
        } else {
            srv_backing::CopyUmaBytesWithPageFallback(titleAddr, dstBytes, copyBytes, allocBytes);
        }
        if (mappedLocally) {
            const D3D12_RANGE written{0, static_cast<SIZE_T>(allocBytes)};
            dstRes.Unmap(0, &written);
        }
        return copied && mappingCurrent();
    };

    const auto finishEvictionAndBudget = [&](
        TextureEvictionFn evictionFn,
        void* evictionCtx,
        const std::shared_ptr<ScarlettVramBudget>& budget,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& evictedKeepAlive,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& dropped,
        bool recordAlloc,
        UINT64 droppedTexBytes,
        UINT64 droppedBufBytes) noexcept {
        if (evictionFn) {
            for (const auto& evictedRes : evictedKeepAlive) {
                if (evictedRes) {
                    evictionFn(evictionCtx, evictedRes.Get());
                }
            }
        }
        evictedKeepAlive.clear();
        for (auto& res : dropped) {
            if (res) {
                (void)recyclePool.TryRecycleOrForget(this, device_.Get(), ownerEpoch, res);
            }
        }
        dropped.clear();
        if (budget) {
            if (recordAlloc) {
                budget->RecordStagingAlloc(accountedBytes);
            }
            if (droppedTexBytes > 0ull) {
                budget->RecordSrvTextureFree(droppedTexBytes);
            }
            if (droppedBufBytes > 0ull) {
                budget->RecordStagingFree(droppedBufBytes);
            }
        }
    };

    const bool replacingExisting = (buffer != nullptr);
    buffer.Reset();
    std::byte* createdMapped = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Resource> created;
    const HRESULT hr = acquireOrCreateUploadResource(created, createdMapped);
    if (FAILED(hr) || !created) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    if (!copyIntoUploadResource(*created.Get(), createdMapped)) {
        (void)recyclePool.TryRecycleOrForget(this, device_.Get(), ownerEpoch, created);
        created.Reset();
        return key.physical ? retryUnshared() : E_FAIL;
    }
    const bool storeDigest = hasDigest;

    TextureEvictionFn evictionFn = nullptr;
    void* evictionCtx = nullptr;
    std::shared_ptr<ScarlettVramBudget> budget;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> evictedKeepAlive;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedRetired;
    UINT64 droppedTexBytes = 0ull;
    UINT64 droppedBufBytes = 0ull;
    bool recordAlloc = replacingExisting;
    Microsoft::WRL::ComPtr<ID3D12Resource> unusedCreated;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        evictionFn = textureEvictionFn_;
        evictionCtx = textureEvictionCtx_;
        budget = vramBudget_;
        const auto insertNewEntryLocked = [&]() noexcept -> bool {
            bool inserted = false;
            try {
                umaBufferLru_.push_front(key);
                umaBuffers_.emplace(
                    key,
                    UmaBufferCacheNode{
                        created,
                        accountedBytes,
                        umaBufferLru_.begin(),
                        storeDigest ? copyBytes : 0ull,
                        storeDigest ? digestLo : 0ull,
                        storeDigest ? digestHi : 0ull,
                        storeDigest});
                umaUploadBytes_ += accountedBytes;
                inserted = true;
            } catch (...) {
                if (!umaBufferLru_.empty() && !(umaBufferLru_.front() < key) && !(key < umaBufferLru_.front())) {
                    umaBufferLru_.pop_front();
                }
            }
            liveUmaBufferBytes_.store(umaUploadBytes_, std::memory_order_relaxed);
            return inserted;
        };
        const auto it = umaBuffers_.find(key);
        if (replacingExisting) {
            if (it != umaBuffers_.end()) {
                Microsoft::WRL::ComPtr<ID3D12Resource> oldRes = std::move(it->second.resource);
                const UINT64 oldBytes = it->second.bytes;
                it->second.resource = created;
                it->second.bytes = accountedBytes;
                it->second.copyBytes = storeDigest ? copyBytes : 0ull;
                it->second.digestLo = storeDigest ? digestLo : 0ull;
                it->second.digestHi = storeDigest ? digestHi : 0ull;
                it->second.hasDigest = storeDigest;
                if (accountedBytes >= oldBytes) {
                    umaUploadBytes_ += (accountedBytes - oldBytes);
                } else {
                    umaUploadBytes_ = (umaUploadBytes_ >= (oldBytes - accountedBytes))
                        ? (umaUploadBytes_ - (oldBytes - accountedBytes))
                        : 0ull;
                }
                liveUmaBufferBytes_.store(umaUploadBytes_, std::memory_order_relaxed);
                umaBufferLru_.splice(umaBufferLru_.begin(), umaBufferLru_, it->second.lruIt);
                if (oldRes) {
                    if (evictionFn) {
                        try {
                            evictedKeepAlive.push_back(oldRes);
                        } catch (...) {
                        }
                    }
                    RetireResourceLocked(std::move(oldRes), oldBytes, /*isTexture=*/false,
                                         &droppedRetired, &droppedTexBytes, &droppedBufBytes);
                }
            } else {
                (void)insertNewEntryLocked();
            }
            buffer = std::move(created);
        } else if (it != umaBuffers_.end()) {
            if (it->second.lruIt != umaBufferLru_.begin()) {
                umaBufferLru_.splice(umaBufferLru_.begin(), umaBufferLru_, it->second.lruIt);
            }
            buffer = it->second.resource;
            unusedCreated = std::move(created);
        } else {
            // Keep UMA upload buffer retention bounded (32 MiB default, tightening to
            // 16 MiB once total staging reaches 64 MiB) so cached upload buffers shed promptly.
            constexpr UINT64 kSoftUmaBufferCapBytes = 32ull * 1024ull * 1024ull;
            constexpr UINT64 kTightUmaBufferCapBytes = 16ull * 1024ull * 1024ull;
            constexpr UINT64 kStagingSoftTightenBytes = 64ull * 1024ull * 1024ull;
            const bool stagingUnderPressure =
                budget && (budget->StagingBytes() >= kStagingSoftTightenBytes);
            const UINT64 effectiveBufCap = stagingUnderPressure
                ? (std::min)(kMaxTotalUmaBufferBytes, kTightUmaBufferCapBytes)
                : (std::min)(kMaxTotalUmaBufferBytes, kSoftUmaBufferCapBytes);
            // Evict strictly against live umaUploadBytes_ (not retiredBufferBytes_) so
            // the 32 MiB retired ring does not shrink live cache capacity down to 96 MiB.
            while (!umaBufferLru_.empty() &&
                   umaUploadBytes_ + accountedBytes > effectiveBufCap) {
                const UmaBufferKey victimKey = umaBufferLru_.back();
                umaBufferLru_.pop_back();
                const auto vit = umaBuffers_.find(victimKey);
                if (vit != umaBuffers_.end()) {
                    const UINT64 victimBytes = vit->second.bytes;
                    umaUploadBytes_ = (umaUploadBytes_ >= victimBytes)
                        ? (umaUploadBytes_ - victimBytes)
                        : 0ull;
                    Microsoft::WRL::ComPtr<ID3D12Resource> victimRes = std::move(vit->second.resource);
                    umaBuffers_.erase(vit);
                    if (victimRes) {
                        if (evictionFn) {
                            try {
                                evictedKeepAlive.push_back(victimRes);
                            } catch (...) {
                            }
                        }
                        RetireResourceLocked(std::move(victimRes), victimBytes, /*isTexture=*/false,
                                             &droppedRetired, &droppedTexBytes, &droppedBufBytes);
                    }
                }
            }
            recordAlloc = insertNewEntryLocked();
            buffer = std::move(created);
        }
    }
    if (unusedCreated) {
        (void)recyclePool.TryRecycleOrForget(this, device_.Get(), ownerEpoch, unusedCreated);
        unusedCreated.Reset();
    }
    creationLock.unlock();
    finishEvictionAndBudget(
        evictionFn, evictionCtx, budget, evictedKeepAlive, droppedRetired,
        recordAlloc, droppedTexBytes, droppedBufBytes);

    out = std::move(buffer);
    return S_OK;
}

HRESULT ScarlettSrvBackingResolver::GetOrCreateFallbackBuffer(
    Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept
{
    out.Reset();
    if (ID3D12Resource* existing =
            std::atomic_ref<ID3D12Resource*>(*fallbackBuffer_.GetAddressOf()).load(std::memory_order_acquire)) {
        out = existing;
        return S_OK;
    }
    // Create and zero-initialize the fallback upload buffer OUTSIDE mutex_.
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                     D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kFallbackBufferBytes, 1, 1, 1,
                                   DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                   D3D12_RESOURCE_FLAG_NONE};
    Microsoft::WRL::ComPtr<ID3D12Resource> created;
    const HRESULT hr = device_->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
        IID_PPV_ARGS(created.GetAddressOf()));
    if (FAILED(hr) || !created) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    pc_compat::pool_core::AttachVramBudgetTag(
        created.Get(), (std::max)(kFallbackBufferBytes, 64ull * 1024ull),
        pc_compat::pool_core::PoolBudgetKind::Staging);
    void* mapped = nullptr;
    const D3D12_RANGE noRead{0, 0};
    if (SUCCEEDED(created->Map(0, &noRead, &mapped)) && mapped) {
        std::memset(mapped, 0, static_cast<size_t>(kFallbackBufferBytes));
        const D3D12_RANGE written{0, static_cast<SIZE_T>(kFallbackBufferBytes)};
        created->Unmap(0, &written);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!fallbackBuffer_) {
            std::atomic_ref<ID3D12Resource*>(*fallbackBuffer_.GetAddressOf()).store(
                created.Detach(), std::memory_order_release);
        }
        out = fallbackBuffer_;
    }
    return S_OK;
}

HRESULT ScarlettSrvBackingResolver::CreateZeroVramTagBuffer(
    UINT64 byteSize,
    Microsoft::WRL::ComPtr<ID3D12Resource>& out, TagBufferCreation& result) noexcept
{
    out.Reset();
    result = {};
    if (!device_ || byteSize == 0ull) {
        return E_INVALIDARG;
    }
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, byteSize, 1, 1, 1,
                                   DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                   D3D12_RESOURCE_FLAG_NONE};
    // Tag buffers are never read by the GPU (used solely for unique SRV FirstElement tags).
    // A reserved buffer with 0 mapped tiles consumes 0 bytes of physical L1 VRAM or L0 RAM.
    HRESULT hr = device_->CreateReservedResource(
        &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(out.GetAddressOf()));
    result.reservedHr = SUCCEEDED(hr) && !out ? E_FAIL : hr;
    if (SUCCEEDED(hr) && out) {
        result.kind = TagBufferKind::Reserved;
        return S_OK;
    }

    // Fallback for adapters without tiled/reserved buffer support: prefer L0 custom, then DEFAULT.
    out.Reset();
    const D3D12_HEAP_PROPERTIES l0Heap{D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE,
                                       D3D12_MEMORY_POOL_L0, 1u, 1u};
    hr = device_->CreateCommittedResource(
        &l0Heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(out.GetAddressOf()));
    result.l0Hr = SUCCEEDED(hr) && !out ? E_FAIL : hr;
    if (SUCCEEDED(hr) && out) {
        result.kind = TagBufferKind::CommittedL0;
        return S_OK;
    }

    out.Reset();
    const D3D12_HEAP_PROPERTIES defaultHeap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    hr = device_->CreateCommittedResource(
        &defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(out.GetAddressOf()));
    result.defaultHr = SUCCEEDED(hr) && !out ? E_FAIL : hr;
    if (SUCCEEDED(hr) && out) {
        result.kind = TagBufferKind::CommittedDefault;
        return S_OK;
    }
    out.Reset();
    return FAILED(hr) ? hr : E_FAIL;
}

HRESULT ScarlettSrvBackingResolver::EnsureTagBufferLocked() noexcept
{
    if (tagBuffer_) return S_OK;
    Microsoft::WRL::ComPtr<ID3D12Resource> created;
    TagBufferCreation result{};
    const HRESULT hr = CreateZeroVramTagBuffer(kTagBufferBytes, created, result);
    const bool published = SUCCEEDED(hr) && created;
    const bool reserved = result.kind == TagBufferKind::Reserved;
    const char* kind = reserved ? "reserved" : result.kind == TagBufferKind::CommittedL0 ? "L0"
        : result.kind == TagBufferKind::CommittedDefault ? "DEFAULT" : "none";
    const D3D12_RESOURCE_DESC actualDesc = published ? created->GetDesc() : D3D12_RESOURCE_DESC{};
    // AllocationInfo measures committed allocation size, not residency. Reserved tags have no mapped tiles.
    const UINT64 allocBytes = published && !reserved
        ? device_->GetResourceAllocationInfo(0u, 1u, &actualDesc).SizeInBytes : 0ull;
    const bool allocationInfoValid = published && allocBytes != UINT64_MAX;
    char message[384]{};
    std::snprintf(message, sizeof(message),
        "[pc_compat][srv_backing] tag buffer bytes=%llu reserved=%u hr=0x%08lX "
        "kind=%s publishedBytes=%llu committedAllocationBytes=%llu allocationInfoValid=%u resource=%p "
        "reservedHr=0x%08lX l0Hr=0x%08lX defaultHr=0x%08lX\n",
        static_cast<unsigned long long>(kTagBufferBytes), reserved ? 1u : 0u,
        static_cast<unsigned long>(hr), kind, static_cast<unsigned long long>(actualDesc.Width),
        static_cast<unsigned long long>(allocationInfoValid ? allocBytes : 0ull),
        allocationInfoValid ? 1u : 0u, static_cast<void*>(created.Get()),
        static_cast<unsigned long>(result.reservedHr), static_cast<unsigned long>(result.l0Hr),
        static_cast<unsigned long>(result.defaultHr));
    OutputDebugStringA(message);
    if (FAILED(hr) || !created) return FAILED(hr) ? hr : E_FAIL;
    tagBuffer_ = std::move(created);
    srv_backing::g_tagBufCreationEpoch.fetch_add(1ull, std::memory_order_release);
    return S_OK;
}

HRESULT ScarlettSrvBackingResolver::GetOrCreatePlaceholderTexture(
    D3D12_RESOURCE_DIMENSION dim, DXGI_FORMAT fmt, UINT arraySlices,
    Microsoft::WRL::ComPtr<ID3D12Resource>& out,
    DXGI_FORMAT& actualFmt) noexcept
{
    out.Reset();
    actualFmt = fmt;
    if (!SupportsTextureSrv(dim, actualFmt)) {
        actualFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    DXGI_FORMAT createFmt = srv_backing::ResolvePlaceholderCreateFormat(dim, actualFmt);
    const UINT slices = (dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? 1u
        : (std::max)(1u, (std::min)(arraySlices, kMaxPlaceholderArraySlices));
    const PlaceholderKey key{static_cast<UINT>(dim), static_cast<UINT>(createFmt), slices};
    auto shardIndexFor = [](const PlaceholderKey& k) noexcept -> size_t {
        UINT64 h = static_cast<UINT64>(k.format) * 0x9E3779B185EBCA87ull ^
                   (static_cast<UINT64>(k.dimension) << 32u) ^
                   (static_cast<UINT64>(k.arraySlices) * 0xC2B2AE3D27D4EB4Full);
        h ^= h >> 33u;
        return static_cast<size_t>(h) & (srv_backing::kPlaceholderShardCount - 1u);
    };

    {
        auto& shard = placeholderShards_[shardIndexFor(key)];
        srv_backing::SharedSrwLockGuard lock(shard.lock);
        const auto it = shard.entries.find(key);
        if (it != shard.entries.end()) {
            out = it->second;
            return S_OK;
        }
    }

    // Create placeholder texture OUTSIDE mutex_ so concurrent worker threads never stall.
    const bool isBc = srv_backing::IsBlockCompressedFormat(createFmt);
    const bool isDepthTypeless = (createFmt == DXGI_FORMAT_R24G8_TYPELESS ||
                                  createFmt == DXGI_FORMAT_R32G8X24_TYPELESS);
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = dim;
    desc.Alignment = 0;
    desc.Width = isBc ? 4ull : 1ull;
    desc.Height = (dim == D3D12_RESOURCE_DIMENSION_TEXTURE1D) ? 1u : (isBc ? 4u : 1u);
    desc.DepthOrArraySize = static_cast<UINT16>(slices);
    desc.MipLevels = 1;
    desc.Format = createFmt;
    desc.SampleDesc = {1u, 0u};
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = isDepthTypeless ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_NONE;

    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                     D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    Microsoft::WRL::ComPtr<ID3D12Resource> tex;
    HRESULT hr = device_->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(tex.GetAddressOf()));
    if (FAILED(hr) && createFmt != DXGI_FORMAT_R8G8B8A8_UNORM) {
        actualFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        createFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.Format = createFmt;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        desc.Width = 1ull;
        desc.Height = 1u;
        hr = device_->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(tex.GetAddressOf()));
    }
    if (FAILED(hr) || !tex) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    const PlaceholderKey finalKey{static_cast<UINT>(dim), static_cast<UINT>(createFmt), slices};
    {
        auto& shard = placeholderShards_[shardIndexFor(finalKey)];
        srv_backing::ExclusiveSrwLockGuard lock(shard.lock);
        const auto it = shard.entries.find(finalKey);
        if (it != shard.entries.end()) {
            out = it->second;
        } else {
            try {
                shard.entries.emplace(finalKey, tex);
            } catch (...) {
                // Even on cache insert OOM, return the created resource cleanly.
            }
            out = std::move(tex);
        }
    }
    return S_OK;
}

} // namespace pc_compat
