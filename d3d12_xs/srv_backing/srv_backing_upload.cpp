#include "../scarlett_srv_backing.h"
#include "../uma_upload/uma_auxiliary_queue_wait.h"
#include "../../common/pc_compat_hash.h"
#include "../../debug_trace.h"
#include "../memory/scarlett_upload_policy.h"
#include "../memory/scarlett_mapped_identity.h"
#include "../scarlett_fence_wait.h"
#include "../scarlett_resource_format_policy.h"
#include "../uma_upload/upload_owner_registry.h"

#include <limits>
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
        ScarlettResourcePlacementRequest placementReq{};
        placementReq.dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        placementReq.byteSize = capacityBytes;
        placementReq.cpuWriteFrequent = true;
        placementReq.isLongLivedPool = true;
        placementReq.uploadPathOnly = true;
        const auto placement = EvaluateScarlettResourcePlacement(
            device, placementReq, budget.get(), capacityBytes);
        HRESULT hr = E_FAIL;
        if (placement.strategy == ScarlettBackingStrategy::DiscreteGpuUploadBar &&
            (!budget || budget->HasLocalUploadRoom(capacityBytes))) {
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
    if (!device_ || !titleAddr || !titleSizeBytes || titleSizeBytes > kMaxCbvBytes) return E_INVALIDARG;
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
            if (!tlsBytes) return E_OUTOFMEMORY;
            copyBuf = tlsBytes.get();
        } else {
            heapBytes.reset(static_cast<std::byte*>(::operator new[](alignedSize, std::align_val_t{64}, std::nothrow)));
            if (!heapBytes) return E_OUTOFMEMORY;
            copyBuf = heapBytes.get();
        }
    }
    uint64_t lo = 0, hi = 0, head = 0;
    uint32_t tail = 0;
    if (!srv_backing::SafeCopyAndHashCbv128(titleAddr, copyBuf, titleSizeBytes, alignedSize, lo, hi, head, tail)) {
        return E_NOINTERFACE;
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
                    if (FAILED(hr)) return hr;
                    lock.lock();
                    if (!cbvState_) cbvState_ = std::make_unique<srv_backing::CbvUploadState>();
                    if (srv_backing::TryLockCbvMemo(cbvState_->memo[memoIdx], titleAddr, titleSizeBytes, lo, hi, head, tail, resultDesc, resultSnapshot)) {
                        discardedSlab = std::move(newSlab);
                    } else if (!newSlab->Allocate(count, lease->first)) {
                        discardedSlab = std::move(newSlab);
                        return E_UNEXPECTED;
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
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

bool ScarlettSrvBackingResolver::QueryFormatSupport1(DXGI_FORMAT fmt, UINT& outSupport1) const noexcept
{
    outSupport1 = 0u;
    ID3D12Device* const dev = device_.Get();
    if (!dev) return false;
    const UINT idx = static_cast<UINT>(fmt);
    if (idx < 256u) {
        struct TlFormatSupportCache {
            const ID3D12Device* dev = nullptr;
            UINT64 resolverEpoch = 0ull;
            uint8_t state[256u]{};
            UINT support1[256u]{};
        };
        static thread_local TlFormatSupportCache s_tlCache{};
        const UINT64 curEpoch = umaTextureResolverEpoch_.load(std::memory_order_relaxed);
        if (s_tlCache.dev != dev || s_tlCache.resolverEpoch != curEpoch) {
            s_tlCache.dev = dev;
            s_tlCache.resolverEpoch = curEpoch;
            std::memset(s_tlCache.state, 0, sizeof(s_tlCache.state));
        }
        const uint8_t st = s_tlCache.state[idx];
        if (st != 0u) {
            if (st == 1u) {
                outSupport1 = s_tlCache.support1[idx];
                return true;
            }
            return false;
        }
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
        if (!scarlett_format_policy_detail::QueryFormatSupport(*dev, fmt, support)) {
            s_tlCache.state[idx] = 2u;
            return false;
        }
        const UINT s1 = static_cast<UINT>(support.Support1);
        s_tlCache.support1[idx] = s1;
        s_tlCache.state[idx] = 1u;
        outSupport1 = s1;
        return true;
    }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
    if (!scarlett_format_policy_detail::QueryFormatSupport(*dev, fmt, support)) return false;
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
    LiveNativeViewCountsFn liveCountsFn = nullptr;
    void* liveCountsCtx = nullptr;
    std::shared_ptr<ScarlettVramBudget> budget;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> evictedKeepAlive, droppedRetired;
    UINT64 evictedBytes = 0ull, droppedTexBytes = 0ull, droppedBufBytes = 0ull;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> probeRes;
    std::vector<ID3D12Resource*> protectedLiveResources;
    if (targetBytes > 0ull) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (umaUploadBytes_ > targetBytes && liveNativeViewCountsFn_ != nullptr) {
                liveCountsFn = liveNativeViewCountsFn_;
                liveCountsCtx = liveNativeViewCountsCtx_;
                try {
                    probeRes.reserve(umaBuffers_.size());
                    for (const auto& [k, node] : umaBuffers_) {
                        if (node.resource) {
                            probeRes.push_back(node.resource);
                        }
                    }
                } catch (...) {
                    probeRes.clear();
                }
            }
        }
        if (liveCountsFn != nullptr && !probeRes.empty()) {
            try {
                protectedLiveResources.reserve(probeRes.size());
                for (const auto& res : probeRes) {
                    uint32_t directCnt = 0u;
                    uint32_t totalCnt = 0u;
                    if (res && liveCountsFn(liveCountsCtx, res.Get(), directCnt, totalCnt) && totalCnt > 0u) {
                        protectedLiveResources.push_back(res.Get());
                    }
                }
                std::sort(protectedLiveResources.begin(), protectedLiveResources.end());
            } catch (...) {
                protectedLiveResources.clear();
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        evictionFn = textureEvictionFn_;
        evictionCtx = textureEvictionCtx_;
        budget = vramBudget_;
        for (auto lruIt = umaBufferLru_.end(); lruIt != umaBufferLru_.begin() && umaUploadBytes_ > targetBytes; ) {
            --lruIt;
            const auto vit = umaBuffers_.find(*lruIt);
            if (vit == umaBuffers_.end()) {
                lruIt = umaBufferLru_.erase(lruIt);
                continue;
            }
            if (!protectedLiveResources.empty() && vit->second.resource &&
                std::binary_search(protectedLiveResources.begin(), protectedLiveResources.end(),
                                   vit->second.resource.Get())) {
                continue;
            }
            const UINT64 vb = vit->second.bytes;
            umaUploadBytes_ = (umaUploadBytes_ >= vb) ? (umaUploadBytes_ - vb) : 0ull;
            evictedBytes += vb;
            auto victimRes = std::move(vit->second.resource);
            umaBuffers_.erase(vit);
            lruIt = umaBufferLru_.erase(lruIt);
            if (victimRes) {
                if (evictionFn) { try { evictedKeepAlive.push_back(victimRes); } catch (...) {} }
                RetireResourceLocked(std::move(victimRes), vb, false, &droppedRetired, &droppedTexBytes, &droppedBufBytes);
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
    probeRes.clear();
    evictedKeepAlive.clear();
    srv_backing::UmaUploadRecyclePool::Instance().ForgetDropped(droppedRetired);
    srv_backing::UmaUploadRecyclePool::Instance().TrimTo(this, targetBytes == 0ull ? 0ull : (targetBytes / 2ull));
    const bool hardSlabTrim = (targetBytes == 0ull);
    const bool urgentDetachedFlush = (targetBytes <= 32ull * 1024ull * 1024ull);
    evictedBytes += srv_backing::TrimUmaBufferSlabPoolForOwner(this, false, hardSlabTrim, urgentDetachedFlush);
    droppedRetired.clear();
    if (budget) {
        if (droppedTexBytes) budget->RecordSrvTextureFree(droppedTexBytes);
        if (droppedBufBytes) budget->RecordStagingFree(droppedBufBytes);
    }
    return evictedBytes;
}

namespace {

struct UploadBufBoundarySampleSlot {
    std::atomic<uintptr_t> key{0u};
    std::atomic<uint64_t> headWord{0ull};
    std::atomic<uint64_t> midWord{0ull};
    std::atomic<uint64_t> tailWord{0ull};
    std::atomic<UINT64> copyBytes{0ull};
};

// Lightweight lock-free boundary sample sidecar for GetOrCreateUploadBuffer so mutated
// multi-MB upload buffers fail fast in ~15 ns instead of hashing megabytes before copying.
std::array<UploadBufBoundarySampleSlot, 512u> g_uploadBufBoundarySamples{};

inline size_t UploadBufBoundarySlotIdx(const ID3D12Resource* res) noexcept
{
    const UINT64 h = pc_compat::hash::SplitMix64(static_cast<UINT64>(reinterpret_cast<uintptr_t>(res)));
    return static_cast<size_t>(h) & (g_uploadBufBoundarySamples.size() - 1u);
}

__declspec(noinline) bool ReadUploadBufBoundaryWordsSeh(
    UINT64 addr, UINT64 copyBytes, uint64_t& outHead, uint64_t& outMid, uint64_t& outTail) noexcept
{
    outHead = outMid = outTail = 0ull;
    if (addr == 0ull || copyBytes < 24ull || copyBytes - 1ull > UINT64_MAX - addr) {
        return false;
    }
    const auto* src = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(addr));
    __try {
        std::memcpy(&outHead, src, 8u);
        std::memcpy(&outMid, src + ((copyBytes / 2ull) & ~7ull), 8u);
        std::memcpy(&outTail, src + (copyBytes - 8ull), 8u);
        return true;
    } __except (uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        return false;
    }
}

inline void StoreUploadBufBoundaryWords(
    const ID3D12Resource* res, UINT64 copyBytes, uint64_t head, uint64_t mid, uint64_t tail) noexcept
{
    if (!res || copyBytes < 24ull) return;
    auto& slot = g_uploadBufBoundarySamples[UploadBufBoundarySlotIdx(res)];
    // Invalidate tag first so concurrent readers never observe torn samples.
    slot.key.store(0u, std::memory_order_release);
    slot.headWord.store(head, std::memory_order_relaxed);
    slot.midWord.store(mid, std::memory_order_relaxed);
    slot.tailWord.store(tail, std::memory_order_relaxed);
    slot.copyBytes.store(copyBytes, std::memory_order_relaxed);
    slot.key.store(reinterpret_cast<uintptr_t>(res), std::memory_order_release);
}

inline bool CheckUploadBufBoundaryUnchanged(
    const ID3D12Resource* res, UINT64 addr, UINT64 copyBytes) noexcept
{
    if (!res || copyBytes <= 4096ull) return true;
    const auto& slot = g_uploadBufBoundarySamples[UploadBufBoundarySlotIdx(res)];
    const uintptr_t expected = reinterpret_cast<uintptr_t>(res);
    if (slot.key.load(std::memory_order_acquire) != expected ||
        slot.copyBytes.load(std::memory_order_relaxed) != copyBytes) {
        return true; // No sample recorded; let full hash decide.
    }
    const uint64_t sHead = slot.headWord.load(std::memory_order_relaxed);
    const uint64_t sMid = slot.midWord.load(std::memory_order_relaxed);
    const uint64_t sTail = slot.tailWord.load(std::memory_order_relaxed);
    if (slot.key.load(std::memory_order_acquire) != expected) {
        return true;
    }
    uint64_t curHead = 0ull, curMid = 0ull, curTail = 0ull;
    if (!ReadUploadBufBoundaryWordsSeh(addr, copyBytes, curHead, curMid, curTail)) {
        return true;
    }
    return curHead == sHead && curMid == sMid && curTail == sTail;
}

} // namespace

HRESULT ScarlettSrvBackingResolver::GetOrCreateUploadBuffer(
    UINT64 titleAddr, UINT64 copyBytes,
    Microsoft::WRL::ComPtr<ID3D12Resource>& out, bool allowPhysical,
    const UploadBufferCacheTestHooks* testHooks) noexcept
{
    out.Reset();
    auto& xray = srv_backing::GetPendDecXrayCounters();
    const bool xrayOn = xray.enabled.load(std::memory_order_relaxed);
    const INT64 t0 = xrayOn ? srv_backing::QueryPendDecQpcNow() : 0LL;
    const auto recordXray = [&](bool hit) noexcept {
        if (xrayOn) {
            const INT64 dt = srv_backing::QueryPendDecQpcNow() - t0;
            xray.bufUpCnt.fetch_add(1ull, std::memory_order_relaxed);
            if (hit) xray.bufUpHitCnt.fetch_add(1ull, std::memory_order_relaxed);
            if (dt > 0LL) xray.bufUpTicks.fetch_add(static_cast<UINT64>(dt), std::memory_order_relaxed);
        }
    };
    const UINT64 allocBytes = srv_backing::AlignUp256(copyBytes);
    if (!allocBytes || allocBytes > kMaxSingleUmaBufferBytes || allocBytes > kMaxTotalUmaBufferBytes) return E_OUTOFMEMORY;
    const UINT64 backingBytes = srv_backing::RoundUploadRecycleBucketBytes(allocBytes);
    const UINT64 accountedBytes = (std::max)(backingBytes, 64ull * 1024ull);
    const bool usePersistentPool = (backingBytes >= srv_backing::UmaUploadRecyclePool::kMinRecycleBytes);
    const auto physical = allowPhysical
        ? srv_backing::QueryDirectPhysicalSpanCached(titleAddr, static_cast<SIZE_T>(copyBytes))
        : mapped_identity::DirectPhysicalSpan{};
    const UmaBufferKey key = physical.Valid()
        ? UmaBufferKey{physical.firstPfn, copyBytes, physical.byteOffset, true}
        : UmaBufferKey{titleAddr, allocBytes, 0ull, false};
    const auto shard = (key.address ^ (key.address >> 12u) ^ (key.bytes >> 8u) ^ key.physicalByteOffset) % umaBufferCreationLocks_.size();
    std::unique_lock creationLock(umaBufferCreationLocks_[shard]);
    const auto mappingCurrent = [&]() noexcept {
        if (!key.physical) return true;
        UINT64 currentGeneration = 0ull;
        return mapped_identity::TryGetStableMappingGeneration(currentGeneration) &&
            currentGeneration == physical.mappingGeneration;
    };
    const auto retryUnshared = [&]() noexcept {
        creationLock.unlock();
        return GetOrCreateUploadBuffer(titleAddr, copyBytes, out, false, testHooks);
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
    bool hasDigest = false;
    if (buffer && cachedHasDigest && cachedCopyBytes == copyBytes &&
        CheckUploadBufBoundaryUnchanged(buffer.Get(), titleAddr, copyBytes)) {
        hasDigest = srv_backing::SafeHashUmaBytes128(titleAddr, copyBytes, fullDigest, digestLo, digestHi);
        if (key.physical && (!hasDigest || !mappingCurrent())) return retryUnshared();
        if (hasDigest && cachedDigestLo == digestLo && cachedDigestHi == digestHi) {
            out = std::move(buffer);
            recordXray(true);
            return S_OK;
        }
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
    uint64_t newHead = 0ull, newMid = 0ull, newTail = 0ull;
    bool hasNewBoundary = false;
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
                hasDigest = copied;
                if (copied && allocBytes > copyBytes) std::memset(dstBytes + copyBytes, 0, static_cast<size_t>(allocBytes - copyBytes));
            } else {
                hasDigest = srv_backing::SafeHashUmaBytes128(titleAddr, copyBytes, fullDigest, digestLo, digestHi, dstBytes);
                if (hasDigest) {
                    if (allocBytes > copyBytes) std::memset(dstBytes + copyBytes, 0, static_cast<size_t>(allocBytes - copyBytes));
                } else {
                    srv_backing::CopyUmaBytesWithPageFallback(titleAddr, dstBytes, copyBytes, allocBytes);
                }
            }
            if (hasDigest && copyBytes > 4096ull) {
                hasNewBoundary = ReadUploadBufBoundaryWordsSeh(titleAddr, copyBytes, newHead, newMid, newTail);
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

    if (testHooks && testHooks->beforePublication) {
        testHooks->beforePublication(*this);
    }

    TextureEvictionFn evictionFn = nullptr;
    void* evictionCtx = nullptr;
    std::shared_ptr<ScarlettVramBudget> budget;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> evictedKeepAlive, droppedRetired;
    UINT64 droppedTexBytes = 0ull, droppedBufBytes = 0ull;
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
            try {
                umaBufferLru_.push_front(key);
            } catch (...) {
                return false;
            }
            try {
                if (testHooks && testHooks->beforeCacheMapInsert) testHooks->beforeCacheMapInsert();
                const bool inserted = umaBuffers_.emplace(key, UmaBufferCacheNode{
                    created, accountedBytes, umaBufferLru_.begin(),
                    hasDigest ? copyBytes : 0ull, hasDigest ? digestLo : 0ull, hasDigest ? digestHi : 0ull, hasDigest}).second;
                if (!inserted) {
                    umaBufferLru_.pop_front();
                    return false;
                }
            } catch (...) {
                umaBufferLru_.pop_front();
                return false;
            }
            umaUploadBytes_ += accountedBytes;
            return true;
        };
        const auto it = umaBuffers_.find(key);
        bool recordAlloc = false;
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
                umaBufferLru_.splice(umaBufferLru_.begin(), umaBufferLru_, it->second.lruIt);
                retireOld(std::move(oldRes), oldBytes);
                recordAlloc = true;
            } else {
                recordAlloc = insertNewEntryLocked();
            }
            buffer = std::move(created);
        } else if (it != umaBuffers_.end()) {
            if (it->second.lruIt != umaBufferLru_.begin()) umaBufferLru_.splice(umaBufferLru_.begin(), umaBufferLru_, it->second.lruIt);
            buffer = it->second.resource;
            unusedCreated = std::move(created);
        } else {
            const bool nonLocalPressure = budget && budget->IsNonLocalUnderPressure();
            const bool stagingPressure = budget && (budget->StagingBytes() >= 96ull * 1024ull * 1024ull);
            const UINT64 effectiveBufCap = (std::min)(
                kMaxTotalUmaBufferBytes,
                nonLocalPressure ? (8ull * 1024ull * 1024ull)
                                 : (stagingPressure ? (16ull * 1024ull * 1024ull)
                                                    : (32ull * 1024ull * 1024ull)));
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
        liveUmaBufferBytes_.store(umaUploadBytes_, std::memory_order_relaxed);
        if (budget) {
            // Charge only published cache ownership, before another thread can
            // trim the new node or move the accounting to another budget.
            if (recordAlloc) budget->RecordStagingAlloc(accountedBytes);
            if (droppedBufBytes) budget->RecordStagingFree(droppedBufBytes);
        }
    }
    if (hasNewBoundary && buffer) {
        StoreUploadBufBoundaryWords(buffer.Get(), copyBytes, newHead, newMid, newTail);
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
    if (budget && droppedTexBytes) budget->RecordSrvTextureFree(droppedTexBytes);
    out = std::move(buffer);
    recordXray(false);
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
    std::shared_ptr<ScarlettVramBudget> budget;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        budget = vramBudget_;
    }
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
    if (budget) {
        // Fallback textures use native storage but are outside the hosted SRV cache.
        (void)PhysicalAllocationLeaseTag::TagCommittedResource(
            budget->Account(), device_.Get(), tex.Get(), heap,
            PhysicalMemoryPool::Streamed, 0ull, PhysicalBackingConsumer::StreamedTexture);
    }
    (void)srv_backing::UploadNeutralGrayTextureMips(
        this, device_.Get(), tex.Get(), desc, 0u, desc.MipLevels, actualFmt);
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

constexpr std::array<uint8_t, 16u> MakeBc7NeutralGrayBlock(uint32_t rgb7 = 64u) noexcept
{
    // BC7 Mode 6 (1 subset, 7-bit RGBA endpoints, unique P-bits, 4-bit indices):
    // mode=0b1000000 (7b), R0=R1=G0=G1=B0=B1=rgb7 (7b each), A0=A1=0 (7b each),
    // P0=P1=0 (1b each), all 63 index bits = 0 -> every texel decodes to
    // (rgb7*2, rgb7*2, rgb7*2, 0):
    //   rgb7=64 -> (128, 128, 128, 0) = linear 0.5020 for BC7_UNORM
    //   rgb7=94 -> (188, 188, 188, 0) = sRGB->linear 0.5029 for BC7_UNORM_SRGB.
    // Alpha=0 keeps un-uploaded cutout foliage and decals transparent instead of
    // rendering solid opaque cardboard quads while keeping RGB neutral mid-gray.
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
    writeBits(rgb7, 7u);  // R0
    writeBits(rgb7, 7u);  // R1
    writeBits(rgb7, 7u);  // G0
    writeBits(rgb7, 7u);  // G1
    writeBits(rgb7, 7u);  // B0
    writeBits(rgb7, 7u);  // B1
    writeBits(0u, 7u);    // A0
    writeBits(0u, 7u);    // A1
    writeBits(0u, 1u);    // P0
    writeBits(0u, 1u);    // P1
    return out;
}

std::atomic<bool> g_neutralGrayAnySubmitted{false};

#ifdef BOXPCXS_TEST_FAULT_INJECTION
// Explicit test-only Signal failure state for initial and recovery Signals.
// No state is installed unless ArmSrvBackingSignalFailureForTest is called
// (only the UMA copy completion oracle calls it), so production submits and
// recovery waits call ID3D12CommandQueue::Signal directly. When a state is
// installed, the armed call returns before the native Signal, leaving a real
// submitted tail, exactly as before.
struct SrvBackingSignalFailureForTestState {
    std::atomic<int64_t> countdown{0};
    std::atomic<LONG> failureHr{S_OK};

    bool TryConsume(HRESULT& outHr) noexcept
    {
        if (countdown.load(std::memory_order_relaxed) > 0 &&
            countdown.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            outHr = static_cast<HRESULT>(failureHr.load(std::memory_order_relaxed));
            return true;
        }
        return false;
    }
};
SrvBackingSignalFailureForTestState g_srvBackingSignalFailureForTestState{};
std::atomic<SrvBackingSignalFailureForTestState*> g_srvBackingSignalFailureForTest{nullptr};
#endif

HRESULT SignalSrvBackingFence(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value) noexcept
{
#ifdef BOXPCXS_TEST_FAULT_INJECTION
    if (auto* testState = g_srvBackingSignalFailureForTest.load(std::memory_order_acquire)) {
        HRESULT injectedHr = S_OK;
        if (testState->TryConsume(injectedHr)) return injectedHr;
    }
#endif
    return queue->Signal(fence, value);
}

const IUnknown* ResolveComIdentityPtr(IUnknown* obj) noexcept
{
    if (!obj) return nullptr;
    Microsoft::WRL::ComPtr<IUnknown> unk;
    if (SUCCEEDED(obj->QueryInterface(IID_PPV_ARGS(unk.GetAddressOf()))) && unk) {
        return unk.Get();
    }
    return obj;
}

struct NeutralGrayUploadCtx {
    static constexpr UINT64 kStagingBytes = 256ull * 1024ull;
    static constexpr size_t kRingSlots = 32u;
    static constexpr DWORD kDrainTimeoutMs = 5000u;

    struct RingSlot {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmdList;
        Microsoft::WRL::ComPtr<ID3D12Resource> srcKeepAlive;
        Microsoft::WRL::ComPtr<ID3D12Resource> destKeepAlive;
        UINT64 fenceVal = 0ull;
    };

    struct PatternStaging {
        std::array<std::byte, 16u> pattern{};
        UINT patternBytes = 0u;
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    };

    std::mutex mutex;
    bool closing = false;
    ID3D12Device* device = nullptr;
    const IUnknown* deviceIdentity = nullptr;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_LIST_TYPE queueType = D3D12_COMMAND_LIST_TYPE_COPY;
    std::array<RingSlot, kRingSlots> ringSlots{};
    size_t nextRingSlot = 0u;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    // Every Execute consumes a value. Only an accepted Signal makes a value waitable.
    UINT64 fenceVal = 0ull;
    UINT64 lastSignaledFenceVal = 0ull;
    std::vector<PatternStaging> patternStagings;

    // The fence, its value and its Signal result belong to one publication.
    // The consumer never takes the recording mutex, including for self-waits.
    struct PublishedSlotInfo {
        const ID3D12Resource* src = nullptr;
        const ID3D12Resource* dst = nullptr;
        UINT64 fenceVal = 0ull;
    };

    mutable SRWLOCK publishLock = SRWLOCK_INIT;
    ID3D12Device* publishedDeviceRaw = nullptr;
    ID3D12CommandQueue* publishedQueueRaw = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Fence> publishedFence;
    UINT64 publishedTarget = 0ull;
    HRESULT publishedStatus = S_OK;
    std::array<PublishedSlotInfo, kRingSlots> publishedSlots{};
    mutable std::atomic<bool> publishedPending{false};

    ~NeutralGrayUploadCtx() noexcept { (void)ResetLocked(/*abandon=*/true); }

    HRESULT SignalTailLocked(
        size_t slotIdx = kRingSlots,
        const ID3D12Resource* src = nullptr,
        const ID3D12Resource* dst = nullptr,
        UINT64 slotFenceVal = 0ull) noexcept
    {
        const HRESULT hr = SignalSrvBackingFence(queue.Get(), fence.Get(), fenceVal);
        if (SUCCEEDED(hr)) lastSignaledFenceVal = fenceVal;
        {
            ExclusiveSrwLockGuard g(publishLock);
            if (slotIdx < kRingSlots) {
                publishedSlots[slotIdx] = PublishedSlotInfo{src, dst, slotFenceVal};
            }
            publishedTarget = fenceVal;
            publishedStatus = hr;
            publishedPending.store(true, std::memory_order_release);
        }
        // Failed Signals must also invalidate the global async-upload wait shortcut.
        g_neutralGrayAnySubmitted.store(true, std::memory_order_release);
        uma_upload_detail::GlobalAsyncCopyQueueSubmittedCount().fetch_add(1ull, std::memory_order_release);
        return hr;
    }

    HRESULT WaitFenceLocked(UINT64 targetVal, DWORD timeoutMs) noexcept
    {
        if (targetVal == 0ull) return S_OK;
        const HRESULT progress = CheckFenceProgress(fence.Get(), targetVal, device);
        if (progress != S_FALSE) return progress;
        if (targetVal > lastSignaledFenceVal) {
            // A new marker on the same queue covers every earlier Execute,
            // including any slots that never got their own marker.
            const HRESULT signalHr = SignalTailLocked();
            if (FAILED(signalHr)) return signalHr;
        }
        return WaitForFenceProgress(fence.Get(), targetVal, timeoutMs, device);
    }

    void SweepCompletedSlotsLocked() noexcept
    {
        if (!fence) return;
        const UINT64 completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX) return;
        if (completed >= fenceVal) {
            publishedPending.store(false, std::memory_order_release);
        }
        for (auto& s : ringSlots) {
            if (s.fenceVal != 0ull && s.fenceVal <= completed) {
                s.srcKeepAlive.Reset();
                s.destKeepAlive.Reset();
                s.fenceVal = 0ull;
            }
        }
        {
            ExclusiveSrwLockGuard g(publishLock);
            for (auto& ps : publishedSlots) {
                if (ps.fenceVal != 0ull && ps.fenceVal <= completed) {
                    ps = {};
                }
            }
        }
    }

    void ClearPublishedLocked() noexcept
    {
        Microsoft::WRL::ComPtr<ID3D12Fence> oldPublished;
        {
            ExclusiveSrwLockGuard g(publishLock);
            publishedDeviceRaw = nullptr;
            publishedQueueRaw = nullptr;
            oldPublished = std::move(publishedFence);
            publishedTarget = 0ull;
            publishedStatus = S_OK;
            publishedSlots.fill({});
            publishedPending.store(false, std::memory_order_release);
        }
        if (pool_core::IsProcessShuttingDown()) {
            (void)oldPublished.Detach();
        }
    }

    bool ResetLocked(bool abandon = false) noexcept
    {
        const bool shuttingDown = pool_core::IsProcessShuttingDown();
        bool releaseResources = !shuttingDown;
        if (!shuttingDown && fenceVal > 0ull) {
            const HRESULT hr = WaitFenceLocked(fenceVal, kDrainTimeoutMs);
            const bool deviceRemoved = (fence && fence->GetCompletedValue() == UINT64_MAX) ||
                (device && FAILED(device->GetDeviceRemovedReason()));
            releaseResources = hr == S_OK || deviceRemoved;
            if (!releaseResources) {
                if (!abandon) return false;
                pc_compat::Trace("[pc_compat][xcrdapi] retaining unretired texture upload objects hr=%08lX",
                    static_cast<unsigned long>(hr));
            }
        }
        ClearPublishedLocked();
        if (releaseResources) {
            patternStagings.clear();
            for (auto& s : ringSlots) {
                s.srcKeepAlive.Reset();
                s.destKeepAlive.Reset();
                s.cmdList.Reset();
                s.alloc.Reset();
                s.fenceVal = 0ull;
            }
            fence.Reset();
            queue.Reset();
        } else {
            // At final teardown there is no safe owner to release these objects.
            // Keep the driver references until the process ends.
            for (auto& p : patternStagings) (void)p.buffer.Detach();
            patternStagings.clear();
            for (auto& s : ringSlots) {
                (void)s.srcKeepAlive.Detach();
                (void)s.destKeepAlive.Detach();
                (void)s.cmdList.Detach();
                (void)s.alloc.Detach();
                s.fenceVal = 0ull;
            }
            (void)fence.Detach();
            (void)queue.Detach();
        }
        device = nullptr;
        deviceIdentity = nullptr;
        nextRingSlot = 0u;
        fenceVal = 0ull;
        lastSignaledFenceVal = 0ull;
        return true;
    }

    bool EnsureInitializedLocked(ID3D12Device* dev) noexcept
    {
        if (!dev || closing) return false;
        if (device == dev && queue && fence) {
            return true;
        }
        if (!ResetLocked()) return false;
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        HRESULT hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.ReleaseAndGetAddressOf()));
        if (SUCCEEDED(hr) && queue) {
            queueType = D3D12_COMMAND_LIST_TYPE_COPY;
        } else {
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(queue.ReleaseAndGetAddressOf()));
            if (FAILED(hr) || !queue) {
                (void)ResetLocked();
                return false;
            }
            queueType = D3D12_COMMAND_LIST_TYPE_DIRECT;
        }
        if (FAILED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.ReleaseAndGetAddressOf()))) || !fence) {
            (void)ResetLocked();
            return false;
        }
        device = dev;
        deviceIdentity = ResolveComIdentityPtr(dev);
        fenceVal = 0ull;
        nextRingSlot = 0u;
        {
            ExclusiveSrwLockGuard g(publishLock);
            publishedDeviceRaw = dev;
            publishedQueueRaw = queue.Get();
            publishedFence = fence;
        }
        return true;
    }

    bool EnsureRingSlotLocked(RingSlot& slot) noexcept
    {
        if (slot.alloc && slot.cmdList) return true;
        if (!device) return false;
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        if (FAILED(device->CreateCommandAllocator(queueType, IID_PPV_ARGS(alloc.GetAddressOf()))) || !alloc ||
            FAILED(device->CreateCommandList(0u, queueType, alloc.Get(), nullptr,
                                             IID_PPV_ARGS(list.GetAddressOf()))) || !list ||
            FAILED(list->Close())) {
            return false;
        }
        slot.alloc = std::move(alloc);
        slot.cmdList = std::move(list);
        return true;
    }

    HRESULT BeginRecordingLocked(size_t& chosen) noexcept
    {
        if (fenceVal >= UINT64_MAX - 1ull) return E_UNEXPECTED;
        SweepCompletedSlotsLocked();
        chosen = nextRingSlot;
        for (size_t probe = 0u; probe < kRingSlots; ++probe) {
            const size_t idx = (nextRingSlot + probe) % kRingSlots;
            if (ringSlots[idx].fenceVal == 0ull) {
                chosen = idx;
                break;
            }
            if (ringSlots[idx].fenceVal < ringSlots[chosen].fenceVal) chosen = idx;
        }
        RingSlot& slot = ringSlots[chosen];
        if (slot.fenceVal != 0ull) {
            const HRESULT waitHr = WaitFenceLocked(slot.fenceVal, kDrainTimeoutMs);
            if (FAILED(waitHr)) return waitHr;
            SweepCompletedSlotsLocked();
            if (slot.fenceVal != 0ull) return DXGI_ERROR_DEVICE_REMOVED;
        }
        if (!EnsureRingSlotLocked(slot)) return S_FALSE;
        const HRESULT hr = slot.alloc->Reset();
        return FAILED(hr) ? hr : slot.cmdList->Reset(slot.alloc.Get(), nullptr);
    }

    HRESULT SubmitRecordedSlotLocked(
        size_t chosen, ID3D12Resource* src, ID3D12Resource* dest, bool* queued = nullptr) noexcept
    {
        RingSlot& slot = ringSlots[chosen];
        slot.srcKeepAlive = src;
        slot.destKeepAlive = dest;
        slot.fenceVal = ++fenceVal;
        nextRingSlot = (chosen + 1u) % kRingSlots;
        ID3D12CommandList* lists[] = {slot.cmdList.Get()};
        queue->ExecuteCommandLists(1u, lists);
        if (queued) *queued = true;
        return SignalTailLocked(chosen, src, dest, slot.fenceVal);
    }

    ID3D12Resource* GetOrCreatePatternStagingLocked(const std::byte pattern[16], UINT patternBytes) noexcept
    {
        for (const auto& entry : patternStagings) {
            if (entry.patternBytes == patternBytes &&
                std::memcmp(entry.pattern.data(), pattern, patternBytes) == 0 &&
                entry.buffer) {
                return entry.buffer.Get();
            }
        }
        if (!device || patternBytes == 0u || patternBytes > 16u) return nullptr;
        const D3D12_HEAP_PROPERTIES upHeap{
            D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC upDesc{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, kStagingBytes, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        Microsoft::WRL::ComPtr<ID3D12Resource> buf;
        if (FAILED(device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &upDesc,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                   IID_PPV_ARGS(buf.GetAddressOf()))) || !buf) {
            return nullptr;
        }
        const D3D12_RANGE noRead{0u, 0u};
        void* rawPtr = nullptr;
        if (FAILED(buf->Map(0u, &noRead, &rawPtr)) || !rawPtr) {
            return nullptr;
        }
        auto* dst = static_cast<std::byte*>(rawPtr);
        if (patternBytes == 1u) {
            std::memset(dst, static_cast<int>(std::to_integer<uint8_t>(pattern[0])),
                        static_cast<size_t>(kStagingBytes));
        } else {
            std::byte tile256[256u];
            for (size_t off = 0u; off < sizeof(tile256); off += patternBytes) {
                std::memcpy(tile256 + off, pattern, patternBytes);
            }
            for (size_t pos = 0u; pos < static_cast<size_t>(kStagingBytes); pos += sizeof(tile256)) {
                std::memcpy(dst + pos, tile256, sizeof(tile256));
            }
        }
        const D3D12_RANGE written{0u, static_cast<SIZE_T>(kStagingBytes)};
        buf->Unmap(0u, &written);
        PatternStaging created{};
        std::memcpy(created.pattern.data(), pattern, patternBytes);
        created.patternBytes = patternBytes;
        created.buffer = std::move(buf);
        try {
            patternStagings.push_back(std::move(created));
            return patternStagings.back().buffer.Get();
        } catch (...) {
            return nullptr;
        }
    }

    HRESULT UploadLocked(
        ID3D12Device* dev, ID3D12Resource* tex, const D3D12_RESOURCE_DESC& desc,
        DXGI_FORMAT concreteCopyFmt, UINT firstMip, UINT mipCount,
        const std::byte blockBytes[16], UINT blockByteSize, UINT blockDim,
        bool waitSynchronously) noexcept
    {
        if (!EnsureInitializedLocked(dev)) return S_FALSE;
        const UINT totalMips = desc.MipLevels ? static_cast<UINT>(desc.MipLevels) : 1u;
        if (firstMip >= totalMips) return S_FALSE;
        const UINT endMip = (mipCount >= totalMips - firstMip) ? totalMips : (firstMip + mipCount);
        const UINT slices = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
            ? 1u : (std::max)(1u, static_cast<UINT>(desc.DepthOrArraySize));

        // Validate pitch bounds before touching ring slots or allocating staging.
        // The compact stack plan produced by pre-check is reused by recording below, without early heap or staging allocation.
        struct MipFootprintPlan {
            UINT mipD = 1u;
            UINT alignedW = 1u;
            UINT blocksY = 0u;
            UINT rowPitch = 0u;
        };
        constexpr size_t kMaxPlannedMips = 32u;
        MipFootprintPlan mipPlans[kMaxPlannedMips]{};
        size_t plannedMips = 0u;
        for (UINT mip = firstMip; mip < endMip; ++mip) {
            if (plannedMips >= kMaxPlannedMips) return S_FALSE;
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
            if (rowPitch == 0ull || rowPitch > kStagingBytes || blocksY == 0u) return S_FALSE;
            const UINT mipD = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
                ? (std::max)(1u, static_cast<UINT>(desc.DepthOrArraySize) >> mip) : 1u;
            mipPlans[plannedMips++] = MipFootprintPlan{
                mipD, alignedW, blocksY, static_cast<UINT>(rowPitch)};
        }
        if (plannedMips == 0u) return S_FALSE;

        ID3D12Resource* const patternBuf = GetOrCreatePatternStagingLocked(blockBytes, blockByteSize);
        if (!patternBuf) return S_FALSE;

        size_t chosen = 0u;
        HRESULT hr = BeginRecordingLocked(chosen);
        if (hr != S_OK) return hr;
        RingSlot& slot = ringSlots[chosen];

        if (queueType == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            D3D12_RESOURCE_BARRIER pre{};
            pre.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            pre.Transition.pResource = tex;
            pre.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            pre.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            pre.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            slot.cmdList->ResourceBarrier(1u, &pre);
        }

        for (UINT mip = firstMip; mip < endMip; ++mip) {
            const MipFootprintPlan& plan = mipPlans[mip - firstMip];
            const UINT mipD = plan.mipD;
            const UINT alignedW = plan.alignedW;
            const UINT blocksY = plan.blocksY;
            const UINT rowPitch = plan.rowPitch;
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
                        srcLoc.pResource = patternBuf;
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
                            slot.cmdList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
                        } else {
                            const D3D12_BOX srcBox{0u, 0u, 0u, alignedW, stripH, 1u};
                            const UINT dstY = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
                                ? 0u : (by * blockDim);
                            slot.cmdList->CopyTextureRegion(&dstLoc, 0u, dstY, z, &srcLoc, &srcBox);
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
            slot.cmdList->ResourceBarrier(1u, &post);
        }

        hr = slot.cmdList->Close();
        if (FAILED(hr)) return hr;

        hr = SubmitRecordedSlotLocked(chosen, patternBuf, tex);
        if (waitSynchronously) {
            hr = WaitFenceLocked(fenceVal, kDrainTimeoutMs);
            SweepCompletedSlotsLocked();
        }
        return hr;
    }

    HRESULT CopyOverlappingMipsLocked(
        ID3D12Device* dev,
        ID3D12Resource* srcTex,
        UINT srcBaseMip,
        ID3D12Resource* dstTex,
        UINT dstBaseMip,
        UINT fullMipLevels,
        UINT slices,
        bool isVolume,
        bool* queued) noexcept
    {
        const UINT overlapStart = (std::max)(srcBaseMip, dstBaseMip);
        const UINT srcMips = fullMipLevels - srcBaseMip;
        const UINT dstMips = fullMipLevels - dstBaseMip;
        const UINT effSlices = isVolume ? 1u : (std::max)(1u, slices);
        if (!EnsureInitializedLocked(dev)) return S_FALSE;

        size_t chosen = 0u;
        HRESULT hr = BeginRecordingLocked(chosen);
        if (hr != S_OK) return hr;
        RingSlot& slot = ringSlots[chosen];

        if (queueType == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            D3D12_RESOURCE_BARRIER pre[2]{};
            pre[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            pre[0].Transition.pResource = srcTex;
            pre[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            pre[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            pre[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            pre[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            pre[1].Transition.pResource = dstTex;
            pre[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            pre[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
            pre[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            slot.cmdList->ResourceBarrier(2u, pre);
        }

        for (UINT s = 0u; s < effSlices; ++s) {
            for (UINT m = overlapStart; m < fullMipLevels; ++m) {
                D3D12_TEXTURE_COPY_LOCATION srcLoc{};
                srcLoc.pResource = srcTex;
                srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                srcLoc.SubresourceIndex = s * srcMips + (m - srcBaseMip);

                D3D12_TEXTURE_COPY_LOCATION dstLoc{};
                dstLoc.pResource = dstTex;
                dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dstLoc.SubresourceIndex = s * dstMips + (m - dstBaseMip);

                slot.cmdList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
            }
        }

        if (queueType == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            D3D12_RESOURCE_BARRIER post[2]{};
            post[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            post[0].Transition.pResource = srcTex;
            post[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            post[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            post[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            post[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            post[1].Transition.pResource = dstTex;
            post[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            post[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            post[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            slot.cmdList->ResourceBarrier(2u, post);
        }

        hr = slot.cmdList->Close();
        if (FAILED(hr)) return hr;

        hr = uma_upload::WaitPendingAsyncUploadsOnQueue(queue.Get(), uma_upload::kDomainTexture);
        if (FAILED(hr)) return hr;

        return SubmitRecordedSlotLocked(chosen, srcTex, dstTex, queued);
    }

    HRESULT QueueGpuWaitIfPending(
        ID3D12CommandQueue* consumerQueue,
        const uma_upload::ConsumerResourceWaitFilter* filter = nullptr) const noexcept
    {
        if (!consumerQueue || !publishedPending.load(std::memory_order_acquire)) return S_OK;
        Microsoft::WRL::ComPtr<ID3D12Device> producerDevice;
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> producerQueue;
        Microsoft::WRL::ComPtr<ID3D12Fence> producerFence;
        UINT64 target = 0ull;
        HRESULT signalHr = S_OK;
        std::array<PublishedSlotInfo, kRingSlots> slotsSnap{};
        {
            SharedSrwLockGuard g(publishLock);
            if (!publishedPending.load(std::memory_order_relaxed) ||
                !publishedFence || publishedQueueRaw == consumerQueue) return S_OK;
            producerDevice = publishedDeviceRaw;
            producerQueue = publishedQueueRaw;
            producerFence = publishedFence;
            target = publishedTarget;
            signalHr = publishedStatus;
            if (filter && filter->CanNarrowToResources()) {
                slotsSnap = publishedSlots;
            }
        }
        if (FAILED(signalHr)) {
            // Only the producer queue can order work behind an unmarked Execute.
            // A related consumer must stop until a real marker has been accepted.
            Microsoft::WRL::ComPtr<ID3D12Device> consumerDevice;
            const HRESULT devHr = consumerQueue->GetDevice(IID_PPV_ARGS(consumerDevice.GetAddressOf()));
            if (FAILED(devHr)) return devHr;
            const HRESULT match = CheckFenceDeviceIdentity(consumerDevice.Get(), producerDevice.Get());
            return match == S_OK ? signalHr : match;
        }
        const UINT64 completed = producerFence->GetCompletedValue();
        if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        if (completed >= target) {
            ExclusiveSrwLockGuard g(publishLock);
            if (publishedFence.Get() == producerFence.Get() && publishedTarget == target) {
                publishedPending.store(false, std::memory_order_release);
            }
            return S_OK;
        }

        auto& waitReg = uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance();
        UINT64 waitTarget = target;
        std::array<ID3D12Resource*, kRingSlots * 2u> matchedCallerOwned{};
        size_t matchedCallerOwnedCount = 0u;
        if (!filter || !filter->CanNarrowToResources()) {
            waitReg.NoteTailFallbackWait();
        } else {
            UINT64 needed = 0ull;
            UINT64 maxSlotFence = 0ull;
            const auto noteMatched = [&](const ID3D12Resource* res) noexcept {
                if (!res || !filter->callerHoldsStrongRefs) return;
                auto* mut = const_cast<ID3D12Resource*>(res);
                for (size_t i = 0u; i < matchedCallerOwnedCount; ++i) {
                    if (matchedCallerOwned[i] == mut) return;
                }
                if (matchedCallerOwnedCount < matchedCallerOwned.size()) {
                    matchedCallerOwned[matchedCallerOwnedCount++] = mut;
                }
            };
            for (const auto& s : slotsSnap) {
                if (s.fenceVal == 0ull) continue;
                maxSlotFence = (std::max)(maxSlotFence, s.fenceVal);
                if (s.fenceVal > completed) {
                    const bool matchSrc = filter->Contains(s.src);
                    const bool matchDst = filter->Contains(s.dst);
                    if (matchSrc || matchDst) {
                        needed = (std::max)(needed, s.fenceVal);
                        if (matchSrc) noteMatched(s.src);
                        if (matchDst) noteMatched(s.dst);
                    }
                }
            }
            if (target > maxSlotFence) {
                waitReg.NoteTailFallbackWait();
                waitTarget = target;
            } else if (needed == 0ull) {
                waitReg.NoteNarrowedDisjointSkip(target > completed ? (target - completed) : 0ull);
                return S_OK;
            } else if (needed < target) {
                waitReg.NoteNarrowedSubTailWait(target - needed);
                waitTarget = needed;
            } else {
                waitReg.NoteTailFallbackWait();
                waitTarget = target;
            }
        }
        const HRESULT waitHr = waitReg.QueueGpuWaitOnce(
            consumerQueue, producerFence.Get(), waitTarget, producerDevice.Get(), producerQueue.Get(), false);
        if (waitHr == S_OK && waitTarget > completed) {
            for (size_t i = 0u; i < matchedCallerOwnedCount; ++i) {
                waitReg.NoteProvenWaitedResource(matchedCallerOwned[i]);
            }
        }
        return waitHr;
    }

    HRESULT WaitForIdleIfDevice(ID3D12Device* targetDevRaw, const IUnknown* targetDevIdentity) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex);
        const bool devMatch = (device == targetDevRaw) ||
            (targetDevIdentity != nullptr && deviceIdentity == targetDevIdentity);
        if (!devMatch || !fence || fenceVal == 0ull) return S_OK;
        const HRESULT hr = WaitFenceLocked(fenceVal, kDrainTimeoutMs);
        SweepCompletedSlotsLocked();
        return hr;
    }
};

class NeutralGrayUploaderPool;

} // namespace

HRESULT QueueNeutralGrayGpuWaitFiltered(
    ID3D12CommandQueue* consumerQueue,
    const uma_upload::ConsumerResourceWaitFilter* filter) noexcept;

namespace {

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
        if (!waitHookRegistered_.load(std::memory_order_acquire)) {
            uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance().RegisterAuxiliaryQueueWait(
                &QueueNeutralGrayGpuWaitLatest, uma_upload::kDomainTexture,
                &QueueNeutralGrayGpuWaitFiltered);
            EnsureReservedTileAsyncSubmitHook();
            waitHookRegistered_.store(true, std::memory_order_release);
        }
        return owners_.GetOrCreate(owner);
    }

    void Release(const void* owner) noexcept
    {
        auto ctx = owners_.Find(owner);
        if (!ctx) return;
        std::lock_guard<std::mutex> ctxLock(ctx->mutex);
        if (ctx->closing) return;
        // Keep the dependency visible until the last submitted slot is drained.
        ctx->closing = true;
        (void)ctx->ResetLocked(/*abandon=*/true);
        owners_.Remove(owner);
    }

    HRESULT QueueGpuWaitLatest(ID3D12CommandQueue* consumerQueue) const noexcept
    {
        if (!consumerQueue || !g_neutralGrayAnySubmitted.load(std::memory_order_acquire)) return S_OK;
        return owners_.Visit([&](NeutralGrayUploadCtx& ctx) noexcept {
            return ctx.QueueGpuWaitIfPending(consumerQueue);
        });
    }

    HRESULT QueueGpuWaitFiltered(
        ID3D12CommandQueue* consumerQueue,
        const uma_upload::ConsumerResourceWaitFilter* filter) const noexcept
    {
        if (!consumerQueue || !g_neutralGrayAnySubmitted.load(std::memory_order_acquire)) return S_OK;
        return owners_.Visit([&](NeutralGrayUploadCtx& ctx) noexcept {
            return ctx.QueueGpuWaitIfPending(consumerQueue, filter);
        });
    }

    HRESULT WaitForIdle(ID3D12Device* device) noexcept
    {
        if (!device || !g_neutralGrayAnySubmitted.load(std::memory_order_acquire)) return S_OK;
        const IUnknown* const devId = ResolveComIdentityPtr(device);
        return owners_.Visit([&](NeutralGrayUploadCtx& ctx) noexcept {
            return ctx.WaitForIdleIfDevice(device, devId);
        });
    }

private:
    NeutralGrayUploaderPool() noexcept = default;
    uma_upload::UploadOwnerRegistry<NeutralGrayUploadCtx> owners_;
    std::atomic<bool> waitHookRegistered_{false};
};

} // namespace

#ifdef BOXPCXS_TEST_FAULT_INJECTION
void ArmSrvBackingSignalFailureForTest(UINT64 nthSignal, HRESULT failureHr) noexcept
{
    auto& state = g_srvBackingSignalFailureForTestState;
    state.failureHr.store(failureHr, std::memory_order_relaxed);
    const int64_t countdown = nthSignal == 0ull ? int64_t{0}
        : nthSignal > static_cast<UINT64>((std::numeric_limits<int64_t>::max)())
            ? (std::numeric_limits<int64_t>::max)()
            : static_cast<int64_t>(nthSignal);
    state.countdown.store(countdown, std::memory_order_release);
    g_srvBackingSignalFailureForTest.store(countdown == 0 ? nullptr : &state, std::memory_order_release);
}
#endif

bool FillNeutralGrayBlockBytes(
    DXGI_FORMAT fmt, std::byte outBlock[16], UINT& outBlockBytes, UINT& outBlockDim) noexcept
{
    outBlockBytes = 0u;
    outBlockDim = 1u;
    if (!outBlock) return false;
    std::memset(outBlock, 0, 16u);
    static constexpr uint8_t kBc1Gray[8u] = {0x10u, 0x84u, 0xEFu, 0x7Bu, 0xAAu, 0xAAu, 0xAAu, 0xAAu};
    // sRGB-encoded BC1 neutral mid-gray: c0=0xBDF7=(189,190,189) > c1=0xBDD7=(189,186,189)
    // (4-color opaque mode), index 2 = (2*c0 + c1)/3 = (189,188..189,189) -> sRGB->linear ~0.5089.
    static constexpr uint8_t kBc1SrgbGray[8u] = {0xF7u, 0xBDu, 0xD7u, 0xBDu, 0xAAu, 0xAAu, 0xAAu, 0xAAu};
    static constexpr uint8_t kBc4Gray[8u] = {0x80u, 0x80u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    static constexpr auto kBc7Gray = MakeBc7NeutralGrayBlock(64u);
    static constexpr auto kBc7SrgbGray = MakeBc7NeutralGrayBlock(94u);
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM: {
        static constexpr uint8_t kRgba8[4u] = {0x80u, 0x80u, 0x80u, 0x00u};
        std::memcpy(outBlock, kRgba8, 4u);
        outBlockBytes = 4u;
        return true;
    }
    case DXGI_FORMAT_B8G8R8X8_UNORM: {
        static constexpr uint8_t kBgrx8[4u] = {0x80u, 0x80u, 0x80u, 0xFFu};
        std::memcpy(outBlock, kBgrx8, 4u);
        outBlockBytes = 4u;
        return true;
    }
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: {
        // 0xBC (188/255) hardware sRGB->linear decodes to 0.50289 (matching 128/255 linear); alpha=0.
        static constexpr uint8_t kRgba8Srgb[4u] = {0xBCu, 0xBCu, 0xBCu, 0x00u};
        std::memcpy(outBlock, kRgba8Srgb, 4u);
        outBlockBytes = 4u;
        return true;
    }
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: {
        static constexpr uint8_t kBgrx8Srgb[4u] = {0xBCu, 0xBCu, 0xBCu, 0xFFu};
        std::memcpy(outBlock, kBgrx8Srgb, 4u);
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
        const uint32_t packed = (512u << 20u) | (512u << 10u) | 512u;
        std::memcpy(outBlock, &packed, 4u);
        outBlockBytes = 4u;
        return true;
    }
    case DXGI_FORMAT_R16G16B16A16_UNORM: {
        static constexpr uint16_t kRgba16[4u] = {0x8000u, 0x8000u, 0x8000u, 0x0000u};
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
        std::memcpy(outBlock, kBc1Gray, 8u);
        outBlockBytes = 8u;
        outBlockDim = 4u;
        return true;
    case DXGI_FORMAT_BC1_UNORM_SRGB:
        std::memcpy(outBlock, kBc1SrgbGray, 8u);
        outBlockBytes = 8u;
        outBlockDim = 4u;
        return true;
    case DXGI_FORMAT_BC2_UNORM:
        std::memset(outBlock, 0x00, 8u);
        std::memcpy(outBlock + 8u, kBc1Gray, 8u);
        outBlockBytes = 16u;
        outBlockDim = 4u;
        return true;
    case DXGI_FORMAT_BC2_UNORM_SRGB:
        std::memset(outBlock, 0x00, 8u);
        std::memcpy(outBlock + 8u, kBc1SrgbGray, 8u);
        outBlockBytes = 16u;
        outBlockDim = 4u;
        return true;
    case DXGI_FORMAT_BC3_UNORM: {
        static constexpr uint8_t kBc3AlphaZero[8u] = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
        std::memcpy(outBlock, kBc3AlphaZero, 8u);
        std::memcpy(outBlock + 8u, kBc1Gray, 8u);
        outBlockBytes = 16u;
        outBlockDim = 4u;
        return true;
    }
    case DXGI_FORMAT_BC3_UNORM_SRGB: {
        static constexpr uint8_t kBc3AlphaZero[8u] = {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
        std::memcpy(outBlock, kBc3AlphaZero, 8u);
        std::memcpy(outBlock + 8u, kBc1SrgbGray, 8u);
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
        std::memcpy(outBlock, kBc7Gray.data(), 16u);
        outBlockBytes = 16u;
        outBlockDim = 4u;
        return true;
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        std::memcpy(outBlock, kBc7SrgbGray.data(), 16u);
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
    // Honor concrete typed view/resource hints FIRST across ALL typeless families
    // (including BC1/BC2/BC3/BC7/BGRA8/BGRX8_TYPELESS) so _UNORM_SRGB views receive
    // sRGB-encoded mid-gray (~187..188 -> linear 0.50) instead of 0x80 (-> linear 0.216,
    // which YCbCr decoders turn into bright neon green).
    if (semanticHintFmt != DXGI_FORMAT_UNKNOWN && !IsTypelessFormat(semanticHintFmt)) {
        std::byte unusedBlock[16u]{};
        UINT unusedBytes = 0u, unusedDim = 1u;
        if (IsCompatibleWithTypeless(resourceFmt, semanticHintFmt) &&
            FillNeutralGrayBlockBytes(semanticHintFmt, unusedBlock, unusedBytes, unusedDim)) {
            return semanticHintFmt;
        }
        return DXGI_FORMAT_UNKNOWN;
    }
    // Pure UNORM/SRGB typeless families have no float/integer/SNORM members:
    // default to UNORM when no concrete typed hint is known yet.
    switch (resourceFmt) {
    case DXGI_FORMAT_BC1_TYPELESS:      return DXGI_FORMAT_BC1_UNORM;
    case DXGI_FORMAT_BC2_TYPELESS:      return DXGI_FORMAT_BC2_UNORM;
    case DXGI_FORMAT_BC3_TYPELESS:      return DXGI_FORMAT_BC3_UNORM;
    case DXGI_FORMAT_BC7_TYPELESS:      return DXGI_FORMAT_BC7_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
    default: break;
    }
    if (resourceFmt == DXGI_FORMAT_R8G8B8A8_TYPELESS) {
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    // BC4_TYPELESS / BC5_TYPELESS only contain UNORM/SNORM (zero integer/float
    // members) and back streaming YCbCr/luma/chroma/normal atlases; default to
    // UNORM when no typed view hint is known yet (e.g. placed resource creation).
    if (resourceFmt == DXGI_FORMAT_BC4_TYPELESS) {
        return DXGI_FORMAT_BC4_UNORM;
    }
    if (resourceFmt == DXGI_FORMAT_BC5_TYPELESS) {
        return DXGI_FORMAT_BC5_UNORM;
    }
    // 1/2-channel typeless chroma/luma textures (e.g. placed R8G8_TYPELESS YCbCr
    // octahedral imposter chroma atlases created before any typed SRV view hint):
    // concrete non-UNORM hints (UINT/SNORM/FLOAT) already exited above at line 1705.
    if (resourceFmt == DXGI_FORMAT_R8G8_TYPELESS) {
        return DXGI_FORMAT_R8G8_UNORM;
    }
    if (resourceFmt == DXGI_FORMAT_R16G16_TYPELESS) {
        return DXGI_FORMAT_R16G16_UNORM;
    }
    if (resourceFmt == DXGI_FORMAT_R8_TYPELESS) {
        return DXGI_FORMAT_R8_UNORM;
    }
    if (resourceFmt == DXGI_FORMAT_R16_TYPELESS) {
        return DXGI_FORMAT_R16_UNORM;
    }
    return DXGI_FORMAT_UNKNOWN;
}

// With typeless plus a valid concrete format hint, reuse the neutral-gray block built during validation directly for upload,
// avoiding ResolveNeutralGrayCopyFormat discarding it and upload rebuilding it.
static bool ResolveNeutralGrayCopyPlan(
    DXGI_FORMAT resourceFmt, DXGI_FORMAT semanticHintFmt,
    DXGI_FORMAT& outFmt, std::byte outBlock[16], UINT& outBlockBytes, UINT& outBlockDim) noexcept
{
    if (IsTypelessFormat(resourceFmt) && semanticHintFmt != DXGI_FORMAT_UNKNOWN &&
        !IsTypelessFormat(semanticHintFmt)) {
        if (IsCompatibleWithTypeless(resourceFmt, semanticHintFmt) &&
            FillNeutralGrayBlockBytes(semanticHintFmt, outBlock, outBlockBytes, outBlockDim)) {
            outFmt = semanticHintFmt;
            return true;
        }
        return false;
    }
    outFmt = ResolveNeutralGrayCopyFormat(resourceFmt, semanticHintFmt);
    if (outFmt == DXGI_FORMAT_UNKNOWN) return false;
    return FillNeutralGrayBlockBytes(outFmt, outBlock, outBlockBytes, outBlockDim);
}

HRESULT UploadNeutralGrayTextureMips(
    const void* ownerResolver, ID3D12Device* device, ID3D12Resource* tex,
    const D3D12_RESOURCE_DESC& desc, UINT firstMip, UINT mipCount,
    DXGI_FORMAT semanticHintFmt) noexcept
{
    if (!device || !tex || mipCount == 0u || desc.SampleDesc.Count > 1u ||
        (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
         desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
         desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)) {
        return S_FALSE;
    }
    const UINT totalMips = desc.MipLevels ? static_cast<UINT>(desc.MipLevels) : 1u;
    if (firstMip >= totalMips) return S_FALSE;
    DXGI_FORMAT concreteCopyFmt = DXGI_FORMAT_UNKNOWN;
    std::byte blockBytes[16u]{};
    UINT blockByteSize = 0u;
    UINT blockDim = 1u;
    if (!ResolveNeutralGrayCopyPlan(desc.Format, semanticHintFmt,
                                      concreteCopyFmt, blockBytes, blockByteSize, blockDim)) {
        return S_FALSE;
    }
    if (ownerResolver) {
        auto ctx = NeutralGrayUploaderPool::Instance().Acquire(ownerResolver);
        if (!ctx) return S_FALSE;
        std::lock_guard<std::mutex> lock(ctx->mutex);
        return ctx->UploadLocked(device, tex, desc, concreteCopyFmt, firstMip, mipCount,
                                 blockBytes, blockByteSize, blockDim, /*waitSynchronously=*/false);
    }
    NeutralGrayUploadCtx oneShot;
    return oneShot.UploadLocked(device, tex, desc, concreteCopyFmt, firstMip, mipCount,
                                blockBytes, blockByteSize, blockDim, /*waitSynchronously=*/true);
}

void ReleaseNeutralGrayUploaderForOwner(const void* ownerResolver) noexcept
{
    NeutralGrayUploaderPool::Instance().Release(ownerResolver);
}

HRESULT QueueNeutralGrayGpuWaitLatest(ID3D12CommandQueue* consumerQueue) noexcept
{
    return NeutralGrayUploaderPool::Instance().QueueGpuWaitLatest(consumerQueue);
}

HRESULT QueueNeutralGrayGpuWaitFiltered(
    ID3D12CommandQueue* consumerQueue,
    const uma_upload::ConsumerResourceWaitFilter* filter) noexcept
{
    return NeutralGrayUploaderPool::Instance().QueueGpuWaitFiltered(consumerQueue, filter);
}

void EnsureReservedTileAsyncSubmitHook() noexcept
{
    static std::atomic<bool> s_registered{false};
    if (!s_registered.load(std::memory_order_acquire)) {
        uma_upload::UmaAuxiliaryQueueWaitRegistry::Instance().RegisterAsyncSubmitNotify([]() noexcept {
            uma_upload_detail::GlobalAsyncCopyQueueSubmittedCount().fetch_add(1ull, std::memory_order_release);
        });
        s_registered.store(true, std::memory_order_release);
    }
}

HRESULT CopyOverlappingTextureMips(
    const ScarlettSrvBackingResolver& ownerResolver,
    ID3D12Device* device,
    ID3D12Resource* srcTex,
    UINT srcBaseMip,
    ID3D12Resource* dstTex,
    UINT dstBaseMip,
    UINT fullMipLevels,
    UINT slices,
    bool isVolume,
    bool* queued) noexcept
{
    if (queued) *queued = false;
    if (!device || !srcTex || !dstTex || fullMipLevels == 0u ||
        srcBaseMip >= fullMipLevels || dstBaseMip >= fullMipLevels) {
        return S_FALSE;
    }
    auto ctx = NeutralGrayUploaderPool::Instance().Acquire(&ownerResolver);
    if (!ctx) return S_FALSE;
    std::lock_guard<std::mutex> lock(ctx->mutex);
    return ctx->CopyOverlappingMipsLocked(
        device, srcTex, srcBaseMip, dstTex, dstBaseMip, fullMipLevels, slices, isVolume, queued);
}

HRESULT WaitForNeutralGrayIdle(ID3D12Device* device) noexcept
{
    return NeutralGrayUploaderPool::Instance().WaitForIdle(device);
}

} // namespace srv_backing

} // namespace pc_compat
