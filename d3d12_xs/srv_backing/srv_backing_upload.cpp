#include "../scarlett_srv_backing.h"
#include "uma_reserved_tile_pool.h"
#include "../../common/pc_compat_hash.h"
#include "../memory/scarlett_upload_policy.h"
#include "../memory/scarlett_mapped_identity.h"
#include "../scarlett_resource_format_policy.h"

#include <new>

namespace pc_compat {

namespace srv_backing {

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
    bool gpuUpload = false, accounted = false;
    std::mutex mutex;
    std::vector<Range> free;

    ~CbvUploadSlab() noexcept
    {
        if (resource && mapped) resource->Unmap(0u, nullptr);
        resource.Reset();
        if (accounted && budget) {
            if (gpuUpload) budget->RecordPooledGpuUploadFree(capacityBytes);
            else budget->RecordStagingFree(capacityBytes);
        }
    }

    HRESULT Init(ID3D12Device* device, std::shared_ptr<ScarlettVramBudget> b, UINT desiredBytes)
    {
        capacityBytes = (std::min)(kMaxBytes, (std::max)(kMinBytes, static_cast<UINT>(AlignUp256(desiredBytes))));
        const UINT totalBlocks = capacityBytes / kBlockBytes;
        free.reserve(totalBlocks + 1u);
        free.push_back({0u, totalBlocks});
        budget = std::move(b);
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, capacityBytes, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        const D3D12_RANGE noRead{0, 0};
        const auto create = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state) noexcept {
            const D3D12_HEAP_PROPERTIES hp{type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            HRESULT hr = device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                         IID_PPV_ARGS(resource.ReleaseAndGetAddressOf()));
            if (FAILED(hr) || !resource) return FAILED(hr) ? hr : E_FAIL;
            void* ptr = nullptr;
            hr = resource->Map(0u, &noRead, &ptr);
            if (FAILED(hr) || !ptr) { resource.Reset(); return FAILED(hr) ? hr : E_FAIL; }
            mapped = static_cast<std::byte*>(ptr);
            gpuBase = resource->GetGPUVirtualAddress();
            if (!gpuBase || (gpuBase & 255u)) {
                resource->Unmap(0u, &noRead); mapped = nullptr; resource.Reset(); return E_FAIL;
            }
            return S_OK;
        };
        HRESULT hr = E_FAIL;
        if (UseGpuUploadForDynamicBuffer(device) && (!budget || budget->HasLocalUploadRoom(capacityBytes))) {
            hr = create(D3D12_HEAP_TYPE_GPU_UPLOAD, D3D12_RESOURCE_STATE_COMMON);
            gpuUpload = SUCCEEDED(hr);
        }
        if (FAILED(hr)) hr = create(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (FAILED(hr)) return hr;
        if (budget) {
            if (gpuUpload) budget->RecordPooledGpuUploadAlloc(capacityBytes);
            else budget->RecordStagingAlloc(capacityBytes);
            accounted = true;
        }
        return S_OK;
    }

    bool Allocate(UINT count, UINT& first) noexcept
    {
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

    void Release(UINT first, UINT count) noexcept
    {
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
        if (it != free.end() && first + count == it->first) { it->first = first; it->count += count; }
        else free.insert(it, Range{first, count});
    }

    bool Empty() noexcept
    {
        std::lock_guard lock(mutex);
        return free.size() == 1u && free.front().count == capacityBytes / kBlockBytes;
    }
};

struct CbvRangeLease {
    std::shared_ptr<CbvUploadSlab> slab;
    UINT first = 0, count = 0;
    ~CbvRangeLease() noexcept { if (slab) slab->Release(first, count); }
};

struct FastCbvMemoEntry {
    const ScarlettSrvBackingResolver* owner = nullptr;
    ID3D12Device* device = nullptr;
    uint64_t titleAddr = 0ull;
    uint32_t titleSize = 0u, tail = 0u;
    uint64_t hashLo = 0ull, hashHi = 0ull, head = 0ull;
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
    static FastCbvMemoTable* TryGet() noexcept
    {
        static std::once_flag initOnce;
        static std::unique_ptr<FastCbvMemoTable> instance;
        std::call_once(initOnce, []() noexcept { instance.reset(new (std::nothrow) FastCbvMemoTable()); });
        return instance.get();
    }
};

struct AlignedCbvBufferDeleter {
    void operator()(std::byte* ptr) const noexcept { if (ptr) ::operator delete[](ptr, std::align_val_t{64}); }
};

template <typename MemoT>
inline bool TryLockCbvMemo(
    const MemoT& memo, uint64_t titleAddr, uint32_t titleSize,
    uint64_t lo, uint64_t hi, uint64_t head, uint32_t tail,
    D3D12_CONSTANT_BUFFER_VIEW_DESC& outDesc,
    ScarlettDescriptorBridge::CbvSnapshotPtr& outSnap) noexcept
{
    if (memo.titleAddr != titleAddr || memo.titleSize != titleSize ||
        memo.hashLo != lo || memo.hashHi != hi || memo.head != head || memo.tail != tail) {
        return false;
    }
    if (auto hit = memo.snapshot.lock()) {
        outDesc = hit->desc;
        outSnap = std::move(hit);
        return true;
    }
    return false;
}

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
    if (!device_ || !titleAddr || !titleSizeBytes || titleSizeBytes > kMaxCbvBytes) return fail(E_INVALIDARG);
    const UINT alignedSize = static_cast<UINT>(srv_backing::AlignUp256(titleSizeBytes));
    constexpr UINT kInlineCbvBytes = 1024u, kTlsCbvBytes = 4096u;
    alignas(64) std::byte inlineBytes[kInlineCbvBytes];
    std::unique_ptr<std::byte[], srv_backing::AlignedCbvBufferDeleter> heapBytes;
    std::byte* copyBuf = inlineBytes;
    if (alignedSize > kInlineCbvBytes) {
        if (alignedSize <= kTlsCbvBytes) {
            static thread_local std::unique_ptr<std::byte[], srv_backing::AlignedCbvBufferDeleter> tlsBytes;
            if (!tlsBytes) {
                tlsBytes.reset(static_cast<std::byte*>(::operator new[](kTlsCbvBytes, std::align_val_t{64}, std::nothrow)));
            }
            if (!tlsBytes) return fail(E_OUTOFMEMORY);
            copyBuf = tlsBytes.get();
        } else {
            heapBytes.reset(static_cast<std::byte*>(::operator new[](alignedSize, std::align_val_t{64}, std::nothrow)));
            if (!heapBytes) return fail(E_OUTOFMEMORY);
            copyBuf = heapBytes.get();
        }
    }
    uint64_t lo = 0, hi = 0, head = 0;
    uint32_t tail = 0;
    if (!srv_backing::SafeCopyAndHashCbv128(titleAddr, copyBuf, titleSizeBytes, alignedSize, lo, hi, head, tail)) {
        return fail(E_NOINTERFACE);
    }

    const uint64_t key = pc_compat::hash::SplitMix64(
        titleAddr ^ (uint64_t{titleSizeBytes} * pc_compat::hash::kFibHash64Multiplier));
    const uint64_t fastKey = key ^ pc_compat::hash::SplitMix64(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(this)));
    auto* const fastTable = srv_backing::FastCbvMemoTable::TryGet();
    auto* const fastShard = fastTable
        ? &fastTable->shards[(fastKey >> 7u) & (srv_backing::FastCbvMemoTable::kShardCount - 1u)] : nullptr;
    const size_t fastSlot0 = static_cast<size_t>(fastKey) & (srv_backing::FastCbvMemoShard::kSlotsPerShard - 2u);
    const size_t fastSlot1 = fastSlot0 | 1u;
    ID3D12Device* const rawDevice = device_.Get();
    if (fastShard) {
        ScarlettDescriptorBridge::CbvSnapshotPtr fastHit;
        D3D12_CONSTANT_BUFFER_VIEW_DESC fastDesc{};
        AcquireSRWLockShared(&fastShard->lock);
        for (const size_t slot : {fastSlot0, fastSlot1}) {
            const auto& fe = fastShard->entries[slot];
            if (fe.owner == this && fe.device == rawDevice &&
                srv_backing::TryLockCbvMemo(fe, titleAddr, titleSizeBytes, lo, hi, head, tail, fastDesc, fastHit)) {
                break;
            }
        }
        ReleaseSRWLockShared(&fastShard->lock);
        if (fastHit) {
            outDesc = fastDesc;
            outSnapshot = std::move(fastHit);
            cbvStaged_.fetch_add(1u, std::memory_order_relaxed);
            return S_OK;
        }
    }

    const auto publishFastMemo = [&](const ScarlettDescriptorBridge::CbvSnapshotPtr& snap) noexcept {
        if (!fastShard || !snap) return;
        AcquireSRWLockExclusive(&fastShard->lock);
        const auto& e0 = fastShard->entries[fastSlot0];
        const auto& e1 = fastShard->entries[fastSlot1];
        size_t target = fastSlot0;
        if (e0.owner == this && e0.device == rawDevice && e0.titleAddr == titleAddr && e0.titleSize == titleSizeBytes) {
            target = fastSlot0;
        } else if (e1.owner == this && e1.device == rawDevice && e1.titleAddr == titleAddr && e1.titleSize == titleSizeBytes) {
            target = fastSlot1;
        } else if (e0.owner != nullptr && !e0.snapshot.expired()) {
            target = (e1.owner == nullptr || e1.snapshot.expired()) ? fastSlot1 : ((fastKey & 1u) ? fastSlot1 : fastSlot0);
        }
        fastShard->entries[target] = srv_backing::FastCbvMemoEntry{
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
            const size_t memoIdx = static_cast<size_t>(key & (srv_backing::kSharedCbvMemoSlots - 1u));
            if (!srv_backing::TryLockCbvMemo(state.memo[memoIdx], titleAddr, titleSizeBytes, lo, hi, head, tail, resultDesc, resultSnapshot)) {
                if (state.slabs.size() > 1u) {
                    bool keptEmpty = false;
                    state.slabs.erase(std::remove_if(state.slabs.begin(), state.slabs.end(),
                        [&](const auto& s) {
                            if (!s->Empty()) return false;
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
                    if (slab->Allocate(count, lease->first)) { lease->slab = slab; break; }
                }
                if (!lease->slab) {
                    UINT desiredSlabBytes = (std::max)(srv_backing::CbvUploadSlab::kMinBytes, alignedSize);
                    for (const auto& ex : state.slabs) {
                        const UINT doubled = (ex->capacityBytes <= srv_backing::CbvUploadSlab::kMaxBytes / 2u)
                            ? (ex->capacityBytes * 2u) : srv_backing::CbvUploadSlab::kMaxBytes;
                        desiredSlabBytes = (std::max)(desiredSlabBytes, doubled);
                    }
                    lock.unlock();
                    std::shared_ptr<ScarlettVramBudget> budget;
                    { std::lock_guard<std::mutex> rLock(mutex_); budget = vramBudget_; }
                    auto newSlab = std::make_shared<srv_backing::CbvUploadSlab>();
                    const HRESULT hr = newSlab->Init(rawDevice, std::move(budget), desiredSlabBytes);
                    if (FAILED(hr)) return fail(hr);
                    lock.lock();
                    if (!cbvState_) cbvState_ = std::make_unique<srv_backing::CbvUploadState>();
                    if (srv_backing::TryLockCbvMemo(cbvState_->memo[memoIdx], titleAddr, titleSizeBytes, lo, hi, head, tail, resultDesc, resultSnapshot)) {
                        discardedSlab = std::move(newSlab);
                    } else if (!newSlab->Allocate(count, lease->first)) {
                        discardedSlab = std::move(newSlab);
                        return fail(E_UNEXPECTED);
                    } else {
                        lease->slab = newSlab;
                        cbvState_->slabs.push_back(std::move(newSlab));
                    }
                }
                if (!resultSnapshot) {
                    lease->count = count;
                    auto& slab = *lease->slab;
                    const UINT offset = lease->first * block;
                    std::memcpy(slab.mapped + offset, copyBuf, alignedSize);
                    _mm_sfence();
                    snapshot->desc = {slab.gpuBase + offset, alignedSize};
                    snapshot->backing = std::move(lease);
                    cbvState_->memo[memoIdx] = {titleAddr, titleSizeBytes, lo, hi, head, tail, snapshot};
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
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
    if (!device_ || !scarlett_format_policy_detail::QueryFormatSupport(*device_.Get(), fmt, support)) return false;
    outSupport1 = static_cast<UINT>(support.Support1);
    return true;
}

bool ScarlettSrvBackingResolver::SupportsTypedBufferSrv(DXGI_FORMAT fmt) const noexcept
{
    UINT s1 = 0u;
    return fmt != DXGI_FORMAT_UNKNOWN && QueryFormatSupport1(fmt, s1) &&
           (s1 & D3D12_FORMAT_SUPPORT1_BUFFER) != 0u && (s1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD) != 0u;
}

bool ScarlettSrvBackingResolver::SupportsTextureSrv(D3D12_RESOURCE_DIMENSION dim, DXGI_FORMAT fmt) const noexcept
{
    if (fmt == DXGI_FORMAT_UNKNOWN || srv_backing::IsTypelessFormat(fmt)) return false;
    UINT dimBit = 0u;
    switch (dim) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D: dimBit = D3D12_FORMAT_SUPPORT1_TEXTURE1D; break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D: dimBit = D3D12_FORMAT_SUPPORT1_TEXTURE2D; break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D: dimBit = D3D12_FORMAT_SUPPORT1_TEXTURE3D; break;
    default: return false;
    }
    UINT s1 = 0u;
    return QueryFormatSupport1(fmt, s1) && (s1 & dimBit) != 0u &&
           (s1 & (D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE | D3D12_FORMAT_SUPPORT1_SHADER_LOAD)) != 0u;
}

bool ScarlettSrvBackingResolver::SupportsMsaaTextureSrv(DXGI_FORMAT fmt) const noexcept
{
    UINT s1 = 0u;
    return fmt != DXGI_FORMAT_UNKNOWN && !srv_backing::IsTypelessFormat(fmt) &&
           !srv_backing::IsBlockCompressedFormat(fmt) && QueryFormatSupport1(fmt, s1) &&
           (s1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) != 0u && (s1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_LOAD) != 0u;
}

void ScarlettSrvBackingResolver::RetireResourceLocked(
    Microsoft::WRL::ComPtr<ID3D12Resource>&& res, UINT64 bytes, bool isTexture,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* droppedOut,
    UINT64* droppedTexBytesOut, UINT64* droppedBufBytesOut) noexcept
{
    if (!res) return;
    const auto pushDropped = [&](Microsoft::WRL::ComPtr<ID3D12Resource>&& r) noexcept {
        if (droppedOut && r) { try { droppedOut->push_back(std::move(r)); } catch (...) {} }
    };
    try {
        retiredResources_.push_back(RetiredResource{std::move(res), bytes, isTexture});
        retiredBytes_ += bytes;
        (isTexture ? retiredTextureBytes_ : retiredBufferBytes_) += bytes;
        if (!isTexture && retiredBufferBytes_ > 8ull * 1024ull * 1024ull) {
            for (auto it = retiredResources_.begin(); it != retiredResources_.end();) {
                if (!it->isTexture && (!it->resource || pool_core::IsComExclusivelyOwned(it->resource.Get()))) {
                    const UINT64 b = it->bytes;
                    retiredBytes_ = (retiredBytes_ >= b) ? (retiredBytes_ - b) : 0ull;
                    retiredBufferBytes_ = (retiredBufferBytes_ >= b) ? (retiredBufferBytes_ - b) : 0ull;
                    if (droppedBufBytesOut) *droppedBufBytesOut += b;
                    pushDropped(std::move(it->resource));
                    it = retiredResources_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        while (retiredResources_.size() > kRetiredRingMaxCount ||
               (retiredResources_.size() > 1u && retiredBytes_ > kRetiredRingMaxBytes)) {
            auto& front = retiredResources_.front();
            const UINT64 b = front.bytes;
            retiredBytes_ = (retiredBytes_ >= b) ? (retiredBytes_ - b) : 0ull;
            UINT64& kindBytes = front.isTexture ? retiredTextureBytes_ : retiredBufferBytes_;
            kindBytes = (kindBytes >= b) ? (kindBytes - b) : 0ull;
            if (UINT64* outB = front.isTexture ? droppedTexBytesOut : droppedBufBytesOut) *outB += b;
            pushDropped(std::move(front.resource));
            retiredResources_.pop_front();
        }
    } catch (...) {
        res.Reset();
        if (UINT64* outB = isTexture ? droppedTexBytesOut : droppedBufBytesOut) *outB += bytes;
    }
}

UINT64 ScarlettSrvBackingResolver::TrimUmaBuffersTo(UINT64 targetBytes) noexcept
{
    TextureEvictionFn evictionFn = nullptr;
    void* evictionCtx = nullptr;
    std::shared_ptr<ScarlettVramBudget> budget;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> evictedKeepAlive, droppedRetired;
    UINT64 evictedBytes = 0ull, droppedTexBytes = 0ull, droppedBufBytes = 0ull;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        evictionFn = textureEvictionFn_;
        evictionCtx = textureEvictionCtx_;
        budget = vramBudget_;
        while (!umaBufferLru_.empty() && umaUploadBytes_ > targetBytes) {
            const UmaBufferKey victimKey = umaBufferLru_.back();
            umaBufferLru_.pop_back();
            if (const auto vit = umaBuffers_.find(victimKey); vit != umaBuffers_.end()) {
                const UINT64 vb = vit->second.bytes;
                umaUploadBytes_ = (umaUploadBytes_ >= vb) ? (umaUploadBytes_ - vb) : 0ull;
                evictedBytes += vb;
                auto victimRes = std::move(vit->second.resource);
                umaBuffers_.erase(vit);
                if (victimRes) {
                    if (evictionFn) { try { evictedKeepAlive.push_back(victimRes); } catch (...) {} }
                    RetireResourceLocked(std::move(victimRes), vb, false, &droppedRetired, &droppedTexBytes, &droppedBufBytes);
                }
            }
        }
        liveUmaBufferBytes_.store(umaUploadBytes_, std::memory_order_relaxed);
        for (auto it = retiredResources_.begin(); it != retiredResources_.end();) {
            if (!it->isTexture && (!it->resource || pool_core::IsComExclusivelyOwned(it->resource.Get()))) {
                const UINT64 b = it->bytes;
                retiredBytes_ = (retiredBytes_ >= b) ? (retiredBytes_ - b) : 0ull;
                retiredBufferBytes_ = (retiredBufferBytes_ >= b) ? (retiredBufferBytes_ - b) : 0ull;
                droppedBufBytes += b;
                if (it->resource) { try { droppedRetired.push_back(std::move(it->resource)); } catch (...) {} }
                it = retiredResources_.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (evictionFn) {
        for (const auto& r : evictedKeepAlive) if (r) evictionFn(evictionCtx, r.Get());
    }
    evictedKeepAlive.clear();
    srv_backing::UmaUploadRecyclePool::Instance().ForgetDropped(droppedRetired);
    srv_backing::UmaUploadRecyclePool::Instance().TrimTo(this, targetBytes == 0ull ? 0ull : (targetBytes / 2ull));
    srv_backing::TrimUmaBufferSlabPoolForOwner(this);
    droppedRetired.clear();
    if (budget) {
        if (droppedTexBytes) budget->RecordSrvTextureFree(droppedTexBytes);
        if (droppedBufBytes) budget->RecordStagingFree(droppedBufBytes);
    }
    return evictedBytes;
}

HRESULT ScarlettSrvBackingResolver::GetOrCreateUploadBuffer(
    UINT64 titleAddr, UINT64 copyBytes,
    Microsoft::WRL::ComPtr<ID3D12Resource>& out, bool allowPhysical) noexcept
{
    out.Reset();
    const UINT64 allocBytes = srv_backing::AlignUp256(copyBytes);
    if (!allocBytes || allocBytes > kMaxSingleUmaBufferBytes || allocBytes > kMaxTotalUmaBufferBytes) return E_OUTOFMEMORY;
    const UINT64 backingBytes = srv_backing::RoundUploadRecycleBucketBytes(allocBytes);
    const UINT64 accountedBytes = (std::max)(backingBytes, 64ull * 1024ull);
    const bool usePersistentPool = (backingBytes >= srv_backing::UmaUploadRecyclePool::kMinRecycleBytes);
    const auto physical = allowPhysical
        ? mapped_identity::QueryDirectPhysicalSpan(titleAddr, static_cast<SIZE_T>(copyBytes))
        : mapped_identity::DirectPhysicalSpan{};
    const UmaBufferKey key = physical.Valid()
        ? UmaBufferKey{physical.firstPfn, copyBytes, physical.byteOffset, true}
        : UmaBufferKey{titleAddr, allocBytes, 0ull, false};
    const auto shard = (key.address ^ (key.address >> 12u) ^ (key.bytes >> 8u) ^ key.physicalByteOffset) % umaBufferCreationLocks_.size();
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
    uint64_t cachedDigestLo = 0ull, cachedDigestHi = 0ull;
    bool cachedHasDigest = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = umaBuffers_.find(key); it != umaBuffers_.end()) {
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

    const bool fullDigest = key.physical || (copyBytes <= 256ull * 1024ull);
    uint64_t digestLo = 0ull, digestHi = 0ull;
    const bool hasDigest = srv_backing::SafeHashUmaBytes128(titleAddr, copyBytes, fullDigest, digestLo, digestHi);
    if (key.physical && (!hasDigest || !mappingCurrent())) return retryUnshared();
    if (buffer && hasDigest && cachedHasDigest && cachedCopyBytes == copyBytes &&
        cachedDigestLo == digestLo && cachedDigestHi == digestHi) {
        out = std::move(buffer);
        return S_OK;
    }

    auto& recyclePool = srv_backing::UmaUploadRecyclePool::Instance();
    const bool replacingExisting = (buffer != nullptr);
    buffer.Reset();
    std::byte* createdMapped = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Resource> created;
    if (!(usePersistentPool && recyclePool.Acquire(this, device_.Get(), ownerEpoch, backingBytes, created, createdMapped) && created && createdMapped)) {
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, backingBytes, 1, 1, 1,
                                       DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        const HRESULT hr = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(hr) || !created) return FAILED(hr) ? hr : E_FAIL;
        if (usePersistentPool) {
            void* mappedRaw = nullptr;
            const D3D12_RANGE noRead{0, 0};
            if (SUCCEEDED(created->Map(0, &noRead, &mappedRaw)) && mappedRaw) {
                createdMapped = static_cast<std::byte*>(mappedRaw);
                recyclePool.RegisterMapped(this, device_.Get(), ownerEpoch, created.Get(), createdMapped, backingBytes);
            }
        }
    }

    bool copiedOk = false;
    {
        std::byte* dstBytes = createdMapped;
        bool mappedLocally = false;
        if (!dstBytes) {
            void* mapped = nullptr;
            const D3D12_RANGE noRead{0, 0};
            if (SUCCEEDED(created->Map(0, &noRead, &mapped)) && mapped) {
                dstBytes = static_cast<std::byte*>(mapped);
                mappedLocally = true;
            }
        }
        if (dstBytes) {
            bool copied = true;
            if (key.physical) {
                copied = srv_backing::SafeHashUmaBytes128(titleAddr, copyBytes, true, digestLo, digestHi, dstBytes);
                if (copied && allocBytes > copyBytes) std::memset(dstBytes + copyBytes, 0, static_cast<size_t>(allocBytes - copyBytes));
            } else {
                srv_backing::CopyUmaBytesWithPageFallback(titleAddr, dstBytes, copyBytes, allocBytes);
            }
            if (mappedLocally) {
                const D3D12_RANGE written{0, static_cast<SIZE_T>(allocBytes)};
                created->Unmap(0, &written);
            }
            copiedOk = copied && mappingCurrent();
        }
    }
    if (!copiedOk) {
        (void)recyclePool.TryRecycleOrForget(this, device_.Get(), ownerEpoch, created);
        created.Reset();
        return key.physical ? retryUnshared() : E_FAIL;
    }

    TextureEvictionFn evictionFn = nullptr;
    void* evictionCtx = nullptr;
    std::shared_ptr<ScarlettVramBudget> budget;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> evictedKeepAlive, droppedRetired;
    UINT64 droppedTexBytes = 0ull, droppedBufBytes = 0ull;
    bool recordAlloc = replacingExisting;
    Microsoft::WRL::ComPtr<ID3D12Resource> unusedCreated;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        evictionFn = textureEvictionFn_;
        evictionCtx = textureEvictionCtx_;
        budget = vramBudget_;
        const auto retireOld = [&](Microsoft::WRL::ComPtr<ID3D12Resource>&& oldRes, UINT64 oldBytes) noexcept {
            if (!oldRes) return;
            if (evictionFn) { try { evictedKeepAlive.push_back(oldRes); } catch (...) {} }
            RetireResourceLocked(std::move(oldRes), oldBytes, false, &droppedRetired, &droppedTexBytes, &droppedBufBytes);
        };
        const auto insertNewEntryLocked = [&]() noexcept -> bool {
            bool inserted = false;
            try {
                umaBufferLru_.push_front(key);
                umaBuffers_.emplace(key, UmaBufferCacheNode{
                    created, accountedBytes, umaBufferLru_.begin(),
                    hasDigest ? copyBytes : 0ull, hasDigest ? digestLo : 0ull, hasDigest ? digestHi : 0ull, hasDigest});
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
                auto oldRes = std::move(it->second.resource);
                const UINT64 oldBytes = it->second.bytes;
                it->second.resource = created;
                it->second.bytes = accountedBytes;
                it->second.copyBytes = hasDigest ? copyBytes : 0ull;
                it->second.digestLo = hasDigest ? digestLo : 0ull;
                it->second.digestHi = hasDigest ? digestHi : 0ull;
                it->second.hasDigest = hasDigest;
                if (accountedBytes >= oldBytes) umaUploadBytes_ += (accountedBytes - oldBytes);
                else umaUploadBytes_ = (umaUploadBytes_ >= (oldBytes - accountedBytes)) ? (umaUploadBytes_ - (oldBytes - accountedBytes)) : 0ull;
                liveUmaBufferBytes_.store(umaUploadBytes_, std::memory_order_relaxed);
                umaBufferLru_.splice(umaBufferLru_.begin(), umaBufferLru_, it->second.lruIt);
                retireOld(std::move(oldRes), oldBytes);
            } else {
                (void)insertNewEntryLocked();
            }
            buffer = std::move(created);
        } else if (it != umaBuffers_.end()) {
            if (it->second.lruIt != umaBufferLru_.begin()) umaBufferLru_.splice(umaBufferLru_.begin(), umaBufferLru_, it->second.lruIt);
            buffer = it->second.resource;
            unusedCreated = std::move(created);
        } else {
            const bool stagingPressure = budget && (budget->StagingBytes() >= 64ull * 1024ull * 1024ull);
            const UINT64 effectiveBufCap = (std::min)(
                kMaxTotalUmaBufferBytes, stagingPressure ? (16ull * 1024ull * 1024ull) : (32ull * 1024ull * 1024ull));
            while (!umaBufferLru_.empty() && umaUploadBytes_ + accountedBytes > effectiveBufCap) {
                const UmaBufferKey vk = umaBufferLru_.back();
                umaBufferLru_.pop_back();
                if (const auto vit = umaBuffers_.find(vk); vit != umaBuffers_.end()) {
                    const UINT64 vb = vit->second.bytes;
                    umaUploadBytes_ = (umaUploadBytes_ >= vb) ? (umaUploadBytes_ - vb) : 0ull;
                    auto vr = std::move(vit->second.resource);
                    umaBuffers_.erase(vit);
                    retireOld(std::move(vr), vb);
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
    if (evictionFn) {
        for (const auto& r : evictedKeepAlive) if (r) evictionFn(evictionCtx, r.Get());
    }
    evictedKeepAlive.clear();
    for (auto& r : droppedRetired) if (r) (void)recyclePool.TryRecycleOrForget(this, device_.Get(), ownerEpoch, r);
    droppedRetired.clear();
    if (budget) {
        if (recordAlloc) budget->RecordStagingAlloc(accountedBytes);
        if (droppedTexBytes) budget->RecordSrvTextureFree(droppedTexBytes);
        if (droppedBufBytes) budget->RecordStagingFree(droppedBufBytes);
    }
    out = std::move(buffer);
    return S_OK;
}

HRESULT ScarlettSrvBackingResolver::GetOrCreateFallbackBuffer(Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept
{
    out.Reset();
    if (ID3D12Resource* existing = std::atomic_ref<ID3D12Resource*>(*fallbackBuffer_.GetAddressOf()).load(std::memory_order_acquire)) {
        out = existing;
        return S_OK;
    }
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kFallbackBufferBytes, 1, 1, 1,
                                   DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    Microsoft::WRL::ComPtr<ID3D12Resource> created;
    const HRESULT hr = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(created.GetAddressOf()));
    if (FAILED(hr) || !created) return FAILED(hr) ? hr : E_FAIL;
    pool_core::AttachVramBudgetTag(created.Get(), (std::max)(kFallbackBufferBytes, 64ull * 1024ull), pool_core::PoolBudgetKind::Staging);
    void* mapped = nullptr;
    const D3D12_RANGE noRead{0, 0};
    if (SUCCEEDED(created->Map(0, &noRead, &mapped)) && mapped) {
        std::memset(mapped, 0, static_cast<size_t>(kFallbackBufferBytes));
        const D3D12_RANGE written{0, static_cast<SIZE_T>(kFallbackBufferBytes)};
        created->Unmap(0, &written);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!fallbackBuffer_) {
        std::atomic_ref<ID3D12Resource*>(*fallbackBuffer_.GetAddressOf()).store(created.Detach(), std::memory_order_release);
    }
    out = fallbackBuffer_;
    return S_OK;
}

HRESULT ScarlettSrvBackingResolver::CreateZeroVramTagBuffer(
    UINT64 byteSize, Microsoft::WRL::ComPtr<ID3D12Resource>& out, TagBufferCreation& result) noexcept
{
    out.Reset();
    result = {};
    if (!device_ || byteSize == 0ull) return E_INVALIDARG;
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, byteSize, 1, 1, 1,
                                   DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    HRESULT hr = device_->CreateReservedResource(&desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(out.GetAddressOf()));
    result.reservedHr = (SUCCEEDED(hr) && !out) ? E_FAIL : hr;
    if (SUCCEEDED(hr) && out) { result.kind = TagBufferKind::Reserved; return S_OK; }

    const D3D12_HEAP_PROPERTIES l0{D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE, D3D12_MEMORY_POOL_L0, 1u, 1u};
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const auto tryCommitted = [&](const D3D12_HEAP_PROPERTIES& hp, TagBufferKind kind, HRESULT& outHr) noexcept {
        out.Reset();
        hr = device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(out.GetAddressOf()));
        outHr = (SUCCEEDED(hr) && !out) ? E_FAIL : hr;
        if (SUCCEEDED(hr) && out) { result.kind = kind; return true; }
        return false;
    };
    if (tryCommitted(l0, TagBufferKind::CommittedL0, result.l0Hr)) return S_OK;
    if (tryCommitted(def, TagBufferKind::CommittedDefault, result.defaultHr)) return S_OK;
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
    const UINT64 allocBytes = (published && !reserved) ? device_->GetResourceAllocationInfo(0u, 1u, &actualDesc).SizeInBytes : 0ull;
    const bool allocValid = published && allocBytes != UINT64_MAX;
    char msg[384]{};
    std::snprintf(msg, sizeof(msg),
        "[pc_compat][srv_backing] tag buffer bytes=%llu reserved=%u hr=0x%08lX kind=%s publishedBytes=%llu "
        "committedAllocationBytes=%llu allocationInfoValid=%u resource=%p reservedHr=0x%08lX l0Hr=0x%08lX defaultHr=0x%08lX\n",
        static_cast<unsigned long long>(kTagBufferBytes), reserved ? 1u : 0u, static_cast<unsigned long>(hr), kind,
        static_cast<unsigned long long>(actualDesc.Width), static_cast<unsigned long long>(allocValid ? allocBytes : 0ull),
        allocValid ? 1u : 0u, static_cast<void*>(created.Get()), static_cast<unsigned long>(result.reservedHr),
        static_cast<unsigned long>(result.l0Hr), static_cast<unsigned long>(result.defaultHr));
    OutputDebugStringA(msg);
    if (FAILED(hr) || !created) return FAILED(hr) ? hr : E_FAIL;
    tagBuffer_ = std::move(created);
    srv_backing::g_tagBufCreationEpoch.fetch_add(1ull, std::memory_order_release);
    return S_OK;
}

HRESULT ScarlettSrvBackingResolver::GetOrCreatePlaceholderTexture(
    D3D12_RESOURCE_DIMENSION dim, DXGI_FORMAT fmt, UINT arraySlices,
    Microsoft::WRL::ComPtr<ID3D12Resource>& out, DXGI_FORMAT& actualFmt) noexcept
{
    out.Reset();
    actualFmt = SupportsTextureSrv(dim, fmt) ? fmt : DXGI_FORMAT_R8G8B8A8_UNORM;
    DXGI_FORMAT createFmt = srv_backing::ResolvePlaceholderCreateFormat(dim, actualFmt);
    const UINT slices = (dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? 1u : (std::max)(1u, (std::min)(arraySlices, kMaxPlaceholderArraySlices));
    const auto shardIdx = [](const PlaceholderKey& k) noexcept -> size_t {
        UINT64 h = static_cast<UINT64>(k.format) * 0x9E3779B185EBCA87ull ^
                   (static_cast<UINT64>(k.dimension) << 32u) ^
                   (static_cast<UINT64>(k.arraySlices) * 0xC2B2AE3D27D4EB4Full);
        return static_cast<size_t>(h ^ (h >> 33u)) & (srv_backing::kPlaceholderShardCount - 1u);
    };
    const PlaceholderKey key{static_cast<UINT>(dim), static_cast<UINT>(createFmt), slices};
    {
        auto& shard = placeholderShards_[shardIdx(key)];
        srv_backing::SharedSrwLockGuard lock(shard.lock);
        if (const auto it = shard.entries.find(key); it != shard.entries.end()) { out = it->second; return S_OK; }
    }
    const bool isBc = srv_backing::IsBlockCompressedFormat(createFmt);
    const bool isDepthTypeless = (createFmt == DXGI_FORMAT_R24G8_TYPELESS || createFmt == DXGI_FORMAT_R32G8X24_TYPELESS);
    D3D12_RESOURCE_DESC desc{
        dim, 0, isBc ? 4ull : 1ull, (dim == D3D12_RESOURCE_DIMENSION_TEXTURE1D) ? 1u : (isBc ? 4u : 1u),
        static_cast<UINT16>(slices), 1, createFmt, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
        isDepthTypeless ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_NONE};
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    Microsoft::WRL::ComPtr<ID3D12Resource> tex;
    HRESULT hr = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(tex.GetAddressOf()));
    if (FAILED(hr) && createFmt != DXGI_FORMAT_R8G8B8A8_UNORM) {
        actualFmt = createFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.Format = createFmt; desc.Flags = D3D12_RESOURCE_FLAG_NONE; desc.Width = 1ull; desc.Height = 1u;
        hr = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(tex.GetAddressOf()));
    }
    if (FAILED(hr) || !tex) return FAILED(hr) ? hr : E_FAIL;
    (void)srv_backing::UploadNeutralGrayTextureMips(
        this, device_.Get(), tex.Get(), desc, 0u, desc.MipLevels, /*waitReservedTilePool=*/false);
    const PlaceholderKey finalKey{static_cast<UINT>(dim), static_cast<UINT>(createFmt), slices};
    {
        auto& shard = placeholderShards_[shardIdx(finalKey)];
        srv_backing::ExclusiveSrwLockGuard lock(shard.lock);
        if (const auto it = shard.entries.find(finalKey); it != shard.entries.end()) {
            out = it->second;
        } else {
            try { shard.entries.emplace(finalKey, tex); } catch (...) {}
            out = std::move(tex);
        }
    }
    return S_OK;
}

namespace srv_backing {
namespace {

constexpr std::array<uint8_t, 16u> MakeBc7NeutralGrayBlock() noexcept
{
    // BC7 Mode 6 (1 subset, 7-bit RGBA endpoints, unique P-bits, 4-bit indices):
    // mode=0b1000000 (7b), R0=R1=G0=G1=B0=B1=64 (7b each), A0=A1=127 (7b each),
    // P0=P1=1 (1b each), all 63 index bits = 0 -> every texel decodes to (129, 129, 129, 255).
    std::array<uint8_t, 16u> out{};
    UINT bitPos = 0u;
    const auto writeBits = [&](uint32_t value, UINT count) noexcept {
        for (UINT i = 0u; i < count; ++i, ++bitPos) {
            if ((value >> i) & 1u) {
                out[bitPos >> 3u] = static_cast<uint8_t>(out[bitPos >> 3u] | (1u << (bitPos & 7u)));
            }
        }
    };
    writeBits(0x40u, 7u); // Mode 6: bit 6 set
    writeBits(64u, 7u);   // R0
    writeBits(64u, 7u);   // R1
    writeBits(64u, 7u);   // G0
    writeBits(64u, 7u);   // G1
    writeBits(64u, 7u);   // B0
    writeBits(64u, 7u);   // B1
    writeBits(127u, 7u);  // A0
    writeBits(127u, 7u);  // A1
    writeBits(1u, 1u);    // P0 -> (129, 129, 129, 255)
    writeBits(1u, 1u);    // P1 -> (129, 129, 129, 255)
    return out;
}

struct NeutralGrayUploadCtx {
    static constexpr UINT64 kStagingBytes = 256ull * 1024ull;

    std::mutex mutex;
    ID3D12Device* device = nullptr;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_LIST_TYPE queueType = D3D12_COMMAND_LIST_TYPE_COPY;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmdList;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    HANDLE eventHandle = nullptr;
    UINT64 fenceVal = 0ull;
    Microsoft::WRL::ComPtr<ID3D12Resource> stagingBuf;
    std::byte* stagingMapped = nullptr;
    std::array<std::byte, 16u> cachedPattern{};
    UINT cachedPatternBytes = 0u;
    size_t cachedFilledBytes = 0u;

    ~NeutralGrayUploadCtx() noexcept { ResetLocked(); }

    void ResetLocked() noexcept
    {
        if (stagingBuf && stagingMapped && !pool_core::IsProcessShuttingDown()) {
            const D3D12_RANGE written{0u, 0u};
            stagingBuf->Unmap(0u, &written);
        }
        stagingMapped = nullptr;
        cachedPatternBytes = 0u;
        cachedFilledBytes = 0u;
        if (!pool_core::IsProcessShuttingDown()) {
            stagingBuf.Reset();
            cmdList.Reset();
            alloc.Reset();
            fence.Reset();
            queue.Reset();
        } else {
            (void)stagingBuf.Detach();
            (void)cmdList.Detach();
            (void)alloc.Detach();
            (void)fence.Detach();
            (void)queue.Detach();
        }
        if (eventHandle) {
            ::CloseHandle(eventHandle);
            eventHandle = nullptr;
        }
        device = nullptr;
        fenceVal = 0ull;
    }

    bool EnsureInitializedLocked(ID3D12Device* dev) noexcept
    {
        if (!dev) return false;
        if (device == dev && queue && alloc && cmdList && fence && eventHandle && stagingBuf && stagingMapped) {
            return true;
        }
        ResetLocked();
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        HRESULT hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.ReleaseAndGetAddressOf()));
        if (SUCCEEDED(hr) && queue) {
            queueType = D3D12_COMMAND_LIST_TYPE_COPY;
        } else {
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.ReleaseAndGetAddressOf()));
            if (FAILED(hr) || !queue) {
                ResetLocked();
                return false;
            }
            queueType = D3D12_COMMAND_LIST_TYPE_DIRECT;
        }
        if (FAILED(dev->CreateCommandAllocator(queueType, IID_PPV_ARGS(alloc.ReleaseAndGetAddressOf()))) || !alloc ||
            FAILED(dev->CreateCommandList(0u, queueType, alloc.Get(), nullptr,
                                          IID_PPV_ARGS(cmdList.ReleaseAndGetAddressOf()))) || !cmdList ||
            FAILED(cmdList->Close()) ||
            FAILED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.ReleaseAndGetAddressOf()))) || !fence) {
            ResetLocked();
            return false;
        }
        eventHandle = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!eventHandle) {
            ResetLocked();
            return false;
        }
        const D3D12_HEAP_PROPERTIES upHeap{
            D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC upDesc{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kStagingBytes, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        if (FAILED(dev->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
                                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                IID_PPV_ARGS(stagingBuf.ReleaseAndGetAddressOf()))) || !stagingBuf) {
            ResetLocked();
            return false;
        }
        const D3D12_RANGE noRead{0u, 0u};
        void* ptr = nullptr;
        if (FAILED(stagingBuf->Map(0u, &noRead, &ptr)) || !ptr) {
            ResetLocked();
            return false;
        }
        stagingMapped = static_cast<std::byte*>(ptr);
        device = dev;
        fenceVal = 0ull;
        return true;
    }

    void EnsurePatternFilledLocked(const std::byte pattern[16], UINT patternBytes, size_t needBytes) noexcept
    {
        const size_t clampedNeed = (std::min)(needBytes, static_cast<size_t>(kStagingBytes));
        if (cachedPatternBytes == patternBytes &&
            std::memcmp(cachedPattern.data(), pattern, patternBytes) == 0 &&
            cachedFilledBytes >= clampedNeed) {
            return;
        }
        size_t startOff = 0u;
        if (cachedPatternBytes == patternBytes &&
            std::memcmp(cachedPattern.data(), pattern, patternBytes) == 0) {
            startOff = cachedFilledBytes;
        } else {
            std::memcpy(cachedPattern.data(), pattern, patternBytes);
            cachedPatternBytes = patternBytes;
            cachedFilledBytes = 0u;
        }
        // Round up to a multiple of patternBytes (power of 2 in {1,2,4,8,16}, divides 256).
        const size_t alignedTarget = (std::min)(
            static_cast<size_t>(kStagingBytes),
            (clampedNeed + static_cast<size_t>(patternBytes) - 1u) & ~(static_cast<size_t>(patternBytes) - 1u));
        if (patternBytes == 1u) {
            std::memset(stagingMapped + startOff, static_cast<int>(std::to_integer<uint8_t>(pattern[0])),
                        alignedTarget - startOff);
        } else {
            // Seed a 256-byte tile once, then blast 256-byte chunks into write-combined UPLOAD memory.
            std::byte tile256[256u];
            for (size_t off = 0u; off < sizeof(tile256); off += patternBytes) {
                std::memcpy(tile256 + off, pattern, patternBytes);
            }
            size_t pos = startOff;
            while (pos < alignedTarget) {
                const size_t rem = alignedTarget - pos;
                const size_t tileOff = pos & 255u;
                const size_t chunk = (std::min)(rem, sizeof(tile256) - tileOff);
                std::memcpy(stagingMapped + pos, tile256 + tileOff, chunk);
                pos += chunk;
            }
        }
        cachedFilledBytes = alignedTarget;
    }

    HRESULT UploadLocked(
        ID3D12Device* dev, ID3D12Resource* tex, const D3D12_RESOURCE_DESC& desc,
        DXGI_FORMAT concreteCopyFmt, UINT firstMip, UINT mipCount, bool waitReservedTilePool,
        const std::byte blockBytes[16], UINT blockByteSize, UINT blockDim) noexcept
    {
        if (!EnsureInitializedLocked(dev)) return S_FALSE;
        const UINT totalMips = desc.MipLevels ? static_cast<UINT>(desc.MipLevels) : 1u;
        const UINT endMip = (std::min)(firstMip + mipCount, totalMips);
        const UINT slices = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
            ? 1u : (std::max)(1u, static_cast<UINT>(desc.DepthOrArraySize));

        // Precompute maximum staging span needed across the requested mip range.
        size_t maxNeededBytes = 0u;
        for (UINT mip = firstMip; mip < endMip; ++mip) {
            const UINT64 mipW = (std::max)(UINT64{1u}, desc.Width >> mip);
            const UINT mipH = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
                ? 1u : (std::max)(1u, desc.Height >> mip);
            if (mipW > static_cast<UINT64>(UINT_MAX - blockDim)) return E_INVALIDARG;
            const UINT alignedW = ((static_cast<UINT>(mipW) + blockDim - 1u) / blockDim) * blockDim;
            const UINT alignedH = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
                ? 1u : (((mipH + blockDim - 1u) / blockDim) * blockDim);
            const UINT blocksX = alignedW / blockDim;
            const UINT blocksY = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) ? 1u : (alignedH / blockDim);
            const UINT64 rowBytes = UINT64{blocksX} * UINT64{blockByteSize};
            const UINT64 rowPitch = (rowBytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1ull) &
                ~static_cast<UINT64>(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u);
            if (rowPitch == 0ull || rowPitch > kStagingBytes) return S_FALSE;
            const UINT64 subBytes = rowPitch * UINT64{blocksY};
            const size_t clamped = static_cast<size_t>((std::min)(subBytes, kStagingBytes));
            if (clamped > maxNeededBytes) maxNeededBytes = clamped;
        }
        if (maxNeededBytes == 0u) return S_FALSE;
        EnsurePatternFilledLocked(blockBytes, blockByteSize, maxNeededBytes);

        HRESULT hr = alloc->Reset();
        if (SUCCEEDED(hr)) hr = cmdList->Reset(alloc.Get(), nullptr);
        if (FAILED(hr)) return hr;

        if (queueType == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            D3D12_RESOURCE_BARRIER pre{};
            pre.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            pre.Transition.pResource = tex;
            pre.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            pre.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            pre.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            cmdList->ResourceBarrier(1u, &pre);
        }

        for (UINT mip = firstMip; mip < endMip; ++mip) {
            const UINT mipW = static_cast<UINT>((std::max)(UINT64{1u}, desc.Width >> mip));
            const UINT mipH = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
                ? 1u : (std::max)(1u, desc.Height >> mip);
            const UINT mipD = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
                ? (std::max)(1u, static_cast<UINT>(desc.DepthOrArraySize) >> mip) : 1u;
            const UINT alignedW = ((mipW + blockDim - 1u) / blockDim) * blockDim;
            const UINT alignedH = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
                ? 1u : (((mipH + blockDim - 1u) / blockDim) * blockDim);
            const UINT blocksX = alignedW / blockDim;
            const UINT blocksY = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) ? 1u : (alignedH / blockDim);
            const UINT rowBytes = blocksX * blockByteSize;
            const UINT rowPitch = (rowBytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u) &
                ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u);
            const UINT maxStripBlockRows = (std::max)(1u, static_cast<UINT>(kStagingBytes / rowPitch));

            for (UINT s = 0u; s < slices; ++s) {
                D3D12_TEXTURE_COPY_LOCATION dstLoc{};
                dstLoc.pResource = tex;
                dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dstLoc.SubresourceIndex = s * totalMips + mip;

                for (UINT z = 0u; z < mipD; ++z) {
                    for (UINT by = 0u; by < blocksY; by += maxStripBlockRows) {
                        const UINT stripBlockRows = (std::min)(blocksY - by, maxStripBlockRows);
                        const UINT stripH = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
                            ? 1u : (stripBlockRows * blockDim);
                        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
                        srcLoc.pResource = stagingBuf.Get();
                        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                        srcLoc.PlacedFootprint.Offset = 0ull;
                        srcLoc.PlacedFootprint.Footprint.Format = concreteCopyFmt;
                        srcLoc.PlacedFootprint.Footprint.Width = alignedW;
                        srcLoc.PlacedFootprint.Footprint.Height = stripH;
                        srcLoc.PlacedFootprint.Footprint.Depth = 1u;
                        srcLoc.PlacedFootprint.Footprint.RowPitch = rowPitch;

                        const bool fullSubresource =
                            (by == 0u && stripBlockRows == blocksY && mipD == 1u);
                        if (fullSubresource) {
                            cmdList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
                        } else {
                            const D3D12_BOX srcBox{0u, 0u, 0u, alignedW, stripH, 1u};
                            const UINT dstY = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
                                ? 0u : (by * blockDim);
                            cmdList->CopyTextureRegion(&dstLoc, 0u, dstY, z, &srcLoc, &srcBox);
                        }
                    }
                }
            }
        }

        if (queueType == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            D3D12_RESOURCE_BARRIER post{};
            post.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            post.Transition.pResource = tex;
            post.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            post.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            post.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            cmdList->ResourceBarrier(1u, &post);
        }

        hr = cmdList->Close();
        if (FAILED(hr)) return hr;

        if (waitReservedTilePool) {
            (void)UmaReservedTilePool::Instance().QueueGpuWaitForResource(tex, queue.Get());
        }
        ID3D12CommandList* lists[] = {cmdList.Get()};
        queue->ExecuteCommandLists(1u, lists);
        const UINT64 targetVal = ++fenceVal;
        hr = queue->Signal(fence.Get(), targetVal);
        if (FAILED(hr)) return hr;
        if (fence->GetCompletedValue() < targetVal) {
            hr = fence->SetEventOnCompletion(targetVal, eventHandle);
            if (FAILED(hr)) return hr;
            ::WaitForSingleObject(eventHandle, INFINITE);
        }
        return S_OK;
    }
};

class NeutralGrayUploaderPool final {
public:
    static NeutralGrayUploaderPool& Instance() noexcept
    {
        static auto* s_inst = new NeutralGrayUploaderPool();
        return *s_inst;
    }

    std::shared_ptr<NeutralGrayUploadCtx> Acquire(const void* owner) noexcept
    {
        if (!owner || pool_core::IsProcessShuttingDown()) return nullptr;
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = byOwner_.find(owner);
        if (it != byOwner_.end()) return it->second;
        auto created = std::make_shared<NeutralGrayUploadCtx>();
        try {
            byOwner_.emplace(owner, created);
            return created;
        } catch (...) {
            return nullptr;
        }
    }

    void Release(const void* owner) noexcept
    {
        if (!owner) return;
        std::shared_ptr<NeutralGrayUploadCtx> doomed;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = byOwner_.find(owner);
            if (it != byOwner_.end()) {
                doomed = std::move(it->second);
                byOwner_.erase(it);
            }
        }
        if (doomed) {
            std::lock_guard<std::mutex> ctxLock(doomed->mutex);
            doomed->ResetLocked();
        }
    }

private:
    NeutralGrayUploaderPool() noexcept = default;
    std::mutex mutex_;
    std::unordered_map<const void*, std::shared_ptr<NeutralGrayUploadCtx>> byOwner_;
};

} // namespace

bool FillNeutralGrayBlockBytes(
    DXGI_FORMAT fmt, std::byte outBlock[16], UINT& outBlockBytes, UINT& outBlockDim) noexcept
{
    outBlockBytes = 0u;
    outBlockDim = 1u;
    if (!outBlock) return false;
    std::memset(outBlock, 0, 16u);
    static constexpr uint8_t kBc1Gray[8u] = {0x10u, 0x84u, 0xEFu, 0x7Bu, 0xAAu, 0xAAu, 0xAAu, 0xAAu};
    static constexpr uint8_t kBc4Gray[8u] = {0x80u, 0x80u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr auto kBc7Gray = MakeBc7NeutralGrayBlock();
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: {
        static constexpr uint8_t kRgba8[4u] = {0x80u, 0x80u, 0x80u, 0xFFu};
        std::memcpy(outBlock, kRgba8, 4u);
        outBlockBytes = 4u;
        return true;
    }
    case DXGI_FORMAT_R8G8_UNORM: {
        static constexpr uint8_t kRg8[2u] = {0x80u, 0x80u};
        std::memcpy(outBlock, kRg8, 2u);
        outBlockBytes = 2u;
        return true;
    }
    case DXGI_FORMAT_R8_UNORM: {
        outBlock[0] = std::byte{0x80u};
        outBlockBytes = 1u;
        return true;
    }
    case DXGI_FORMAT_R10G10B10A2_UNORM: {
        const uint32_t packed = (3u << 30u) | (512u << 20u) | (512u << 10u) | 512u;
        std::memcpy(outBlock, &packed, 4u);
        outBlockBytes = 4u;
        return true;
    }
    case DXGI_FORMAT_R16G16B16A16_UNORM: {
        static constexpr uint16_t kRgba16[4u] = {0x8000u, 0x8000u, 0x8000u, 0xFFFFu};
        std::memcpy(outBlock, kRgba16, 8u);
        outBlockBytes = 8u;
        return true;
    }
    case DXGI_FORMAT_R16G16_UNORM: {
        static constexpr uint16_t kRg16[2u] = {0x8000u, 0x8000u};
        std::memcpy(outBlock, kRg16, 4u);
        outBlockBytes = 4u;
        return true;
    }
    case DXGI_FORMAT_R16_UNORM: {
        const uint16_t r16 = 0x8000u;
        std::memcpy(outBlock, &r16, 2u);
        outBlockBytes = 2u;
        return true;
    }
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
        std::memcpy(outBlock, kBc1Gray, 8u);
        outBlockBytes = 8u;
        outBlockDim = 4u;
        return true;
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
        std::memset(outBlock, 0xFF, 8u);
        std::memcpy(outBlock + 8u, kBc1Gray, 8u);
        outBlockBytes = 16u;
        outBlockDim = 4u;
        return true;
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB: {
        static constexpr uint8_t kBc3Alpha[8u] = {0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
        std::memcpy(outBlock, kBc3Alpha, 8u);
        std::memcpy(outBlock + 8u, kBc1Gray, 8u);
        outBlockBytes = 16u;
        outBlockDim = 4u;
        return true;
    }
    case DXGI_FORMAT_BC4_UNORM:
        std::memcpy(outBlock, kBc4Gray, 8u);
        outBlockBytes = 8u;
        outBlockDim = 4u;
        return true;
    case DXGI_FORMAT_BC5_UNORM:
        std::memcpy(outBlock, kBc4Gray, 8u);
        std::memcpy(outBlock + 8u, kBc4Gray, 8u);
        outBlockBytes = 16u;
        outBlockDim = 4u;
        return true;
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        std::memcpy(outBlock, kBc7Gray.data(), 16u);
        outBlockBytes = 16u;
        outBlockDim = 4u;
        return true;
    default:
        return false;
    }
}

DXGI_FORMAT ResolveNeutralGrayCopyFormat(DXGI_FORMAT resourceFmt, DXGI_FORMAT semanticHintFmt) noexcept
{
    if (!IsTypelessFormat(resourceFmt)) {
        return resourceFmt;
    }
    // Pure UNORM/SRGB typeless families have no float/integer/SNORM members.
    switch (resourceFmt) {
    case DXGI_FORMAT_BC1_TYPELESS:      return DXGI_FORMAT_BC1_UNORM;
    case DXGI_FORMAT_BC2_TYPELESS:      return DXGI_FORMAT_BC2_UNORM;
    case DXGI_FORMAT_BC3_TYPELESS:      return DXGI_FORMAT_BC3_UNORM;
    case DXGI_FORMAT_BC7_TYPELESS:      return DXGI_FORMAT_BC7_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
    default: break;
    }
    // Mixed typeless families (could be UNORM/SRGB or SNORM/UINT/SINT/FLOAT):
    // require semanticHintFmt to confirm UNORM/SRGB (or R8G8B8A8_TYPELESS default).
    if (semanticHintFmt != DXGI_FORMAT_UNKNOWN && !IsTypelessFormat(semanticHintFmt)) {
        std::byte unusedBlock[16u]{};
        UINT unusedBytes = 0u, unusedDim = 1u;
        if (IsCompatibleWithTypeless(resourceFmt, semanticHintFmt) &&
            FillNeutralGrayBlockBytes(semanticHintFmt, unusedBlock, unusedBytes, unusedDim)) {
            return semanticHintFmt;
        }
        return DXGI_FORMAT_UNKNOWN;
    }
    if (resourceFmt == DXGI_FORMAT_R8G8B8A8_TYPELESS) {
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    return DXGI_FORMAT_UNKNOWN;
}

HRESULT UploadNeutralGrayTextureMips(
    const void* ownerResolver, ID3D12Device* device, ID3D12Resource* tex,
    const D3D12_RESOURCE_DESC& desc, UINT firstMip, UINT mipCount,
    bool waitReservedTilePool, DXGI_FORMAT semanticHintFmt) noexcept
{
    if (!device || !tex || mipCount == 0u || desc.SampleDesc.Count > 1u ||
        (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
         desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
         desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)) {
        return S_FALSE;
    }
    const UINT totalMips = desc.MipLevels ? static_cast<UINT>(desc.MipLevels) : 1u;
    if (firstMip >= totalMips) return S_FALSE;
    const DXGI_FORMAT concreteCopyFmt = ResolveNeutralGrayCopyFormat(desc.Format, semanticHintFmt);
    if (concreteCopyFmt == DXGI_FORMAT_UNKNOWN) return S_FALSE;
    std::byte blockBytes[16u]{};
    UINT blockByteSize = 0u;
    UINT blockDim = 1u;
    if (!FillNeutralGrayBlockBytes(concreteCopyFmt, blockBytes, blockByteSize, blockDim)) {
        return S_FALSE;
    }
    if (ownerResolver) {
        auto ctx = NeutralGrayUploaderPool::Instance().Acquire(ownerResolver);
        if (!ctx) return S_FALSE;
        std::lock_guard<std::mutex> lock(ctx->mutex);
        return ctx->UploadLocked(device, tex, desc, concreteCopyFmt, firstMip, mipCount, waitReservedTilePool,
                                 blockBytes, blockByteSize, blockDim);
    }
    NeutralGrayUploadCtx oneShot;
    return oneShot.UploadLocked(device, tex, desc, concreteCopyFmt, firstMip, mipCount, waitReservedTilePool,
                                blockBytes, blockByteSize, blockDim);
}

void ReleaseNeutralGrayUploaderForOwner(const void* ownerResolver) noexcept
{
    NeutralGrayUploaderPool::Instance().Release(ownerResolver);
}

} // namespace srv_backing

} // namespace pc_compat
