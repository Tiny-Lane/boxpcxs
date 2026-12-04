// Out-of-line unaligned raw buffer shadow pool, UAV/clear-view, copy/clear, and Heap helpers.
#include "../scarlett_descriptor_bridge.h"
#include "../memory/scarlett_resource_pool_core.h"

namespace pc_compat {

// --- UnalignedRawBufferShadowPool ---

bool ScarlettDescriptorBridge::UnalignedRawBufferShadowPool::GetOrCreate(ID3D12Device* device,
                 ID3D12Resource* srcRes,
                 UINT64 startBytes,
                 UINT64 spanBytes,
                 bool allowUav,
                 ComPtr<ID3D12Resource>& outShadow, bool poolOwned) noexcept
{
    outShadow.Reset();
    if (!device || !srcRes || spanBytes == 0ull || spanBytes > kMaxSingleBytes) {
        return false;
    }
    const UINT64 alignedBytes = (spanBytes + 255ull) & ~255ull;
    if (alignedBytes == 0ull || alignedBytes > kMaxSingleBytes) {
        return false;
    }
    const Key key{srcRes, startBytes, alignedBytes};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(key);
        if (it != entries_.end() && it->second.shadow) {
            it->second.lastUse = ++clock_;
            it->second.poolOwned |= poolOwned;
            outShadow = it->second.shadow;
            return true;
        }
    }
    D3D12_HEAP_PROPERTIES heapProps{};
    heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Alignment = 0ull;
    desc.Width = alignedBytes;
    desc.Height = 1u;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc = {1u, 0u};
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    // Always set ALLOW_UNORDERED_ACCESS so existing buffer-shadow callers
    // transitioning COMMON <-> UNORDERED_ACCESS stay valid on D3D12.
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    (void)allowUav;
    ComPtr<ID3D12Resource> created;
    if (FAILED(device->CreateCommittedResource(
            &heapProps, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(created.GetAddressOf()))) || !created) {
        return false;
    }
    static_cast<void>(created->SetName(L"Scarlett unaligned raw buffer shadow"));
    std::array<ComPtr<ID3D12Resource>, kMaxEntries> evicted{};
    size_t evictedCount = 0u;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = entries_.find(key);
        if (it != entries_.end() && it->second.shadow) {
            it->second.lastUse = ++clock_;
            it->second.poolOwned |= poolOwned;
            outShadow = it->second.shadow;
            return true;
        }
        const UINT64 budget = kMaxTotalBytes - alignedBytes;
        EvictLocked(budget, kMaxEntries - 1u, evicted, evictedCount);
        if (entries_.size() + detachedCount_ < kMaxEntries && LiveBytes() <= budget) {
            try {
                // Allocate the node before giving it a COM reference.
                auto& entry = entries_.try_emplace(key).first->second;
                entry.shadow = created;
                entry.lastUse = ++clock_;
                entry.poolOwned = poolOwned;
                liveBytes_.fetch_add(alignedBytes, std::memory_order_release);
            } catch (const std::bad_alloc&) {
                if (poolOwned) {
                    return false;
                }
            }
        } else if (poolOwned) {
            return false;
        }
    }
    outShadow = std::move(created);
    return true;
}

void ScarlettDescriptorBridge::UnalignedRawBufferShadowPool::EvictLocked(
    UINT64 targetBytes, size_t targetEntries,
    std::array<ComPtr<ID3D12Resource>, kMaxEntries>& retired, size_t& retiredCount) noexcept
{
    while (LiveBytes() > targetBytes || entries_.size() + detachedCount_ > targetEntries) {
        const auto oldest = descriptor_bridge_detail::FindOldestIdleShadow(
            entries_, [](const Entry& entry) noexcept {
                if (entry.poolOwned) {
                    return false;
                }
                // The lock excludes a concurrent cache acquisition. A count
                // of one leaves no descriptor, recording or queue owner.
                entry.shadow->AddRef();
                return entry.shadow->Release() == 1u;
            });
        if (oldest == entries_.end()) {
            break;
        }
        retired[retiredCount++] = std::move(oldest->second.shadow);
        liveBytes_.fetch_sub(oldest->first.alignedBytes, std::memory_order_release);
        entries_.erase(oldest);
    }
}

UINT64 ScarlettDescriptorBridge::UnalignedRawBufferShadowPool::TrimTo(UINT64 targetBytes) noexcept
{
    std::array<ComPtr<ID3D12Resource>, kMaxEntries> retired{};
    size_t count = 0u;
    UINT64 removed = 0ull;
    {
        std::lock_guard lock(mutex_);
        const UINT64 before = LiveBytes();
        EvictLocked(targetBytes, kMaxEntries, retired, count);
        removed = before - LiveBytes();
    }
    return removed;
}

UINT64 ScarlettDescriptorBridge::TrimUnalignedRawBufferShadows(UINT64 targetBytes) const noexcept
{
    return unalignedRawShadows_.TrimTo(targetBytes);
}

bool ScarlettDescriptorBridge::UnalignedRawBufferShadowPool::ForgetResource(ID3D12Resource* srcRes, bool allowComDeref) noexcept
{
    if (!srcRes) {
        return false;
    }
    bool removedAny = false;
    ID3D12Resource* unwrapped =
        allowComDeref ? ScarlettResource::UnwrapIfMaterialized(srcRes) : nullptr;
    std::array<ComPtr<ID3D12Resource>, kMaxEntries> dropped{};
    size_t count = 0u;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->first.srcRes == srcRes ||
                (unwrapped != nullptr && it->first.srcRes == unwrapped)) {
                if (it->second.poolOwned) {
                    detached_[detachedCount_++] = std::move(it->second.shadow);
                } else {
                    liveBytes_.fetch_sub(it->first.alignedBytes, std::memory_order_release);
                    dropped[count++] = std::move(it->second.shadow);
                }
                it = entries_.erase(it);
                removedAny = true;
            } else {
                ++it;
            }
        }
    }
    return removedAny;
}

// --- Heap lifecycle and non-trivial metadata helpers ---

ScarlettDescriptorBridge::Heap::~Heap()
{
    if (owner_) {
        owner_->Unregister(this);
    }
    if (liveStrideBuffer_ && liveStrideMapped_.load(std::memory_order_acquire) != nullptr) {
        if (dynamicPool_) {
            std::lock_guard<std::mutex> strideLock(dynamicPool_->strideMapMutex);
            dynamicPool_->liveStrideMapped.store(nullptr, std::memory_order_release);
            liveStrideMapped_.store(nullptr, std::memory_order_release);
            liveStrideBuffer_->Unmap(0u, nullptr);
        } else {
            liveStrideMapped_.store(nullptr, std::memory_order_release);
            liveStrideBuffer_->Unmap(0u, nullptr);
        }
    }
    if (liveViewAddressBuffer_) {
        liveViewAddressReady_.store(false, std::memory_order_release);
        uint64_t* const mappedVa = liveViewAddressMapped_.exchange(nullptr, std::memory_order_acq_rel);
        pool_core::SafeUnmapIfSoleOwner(liveViewAddressBuffer_.Get(), mappedVa);
        pool_core::SafeReleaseComOnTeardown(liveViewAddressBuffer_);
    }
    if (pendingRawPages_) {
        for (UINT p = 0u; p < pendingRawPageCount_; ++p) {
            PendingRawSlot* page = pendingRawPages_[p].exchange(nullptr, std::memory_order_acq_rel);
            delete[] page;
        }
    }
}

HRESULT ScarlettDescriptorBridge::Heap::ResolveGpu(UINT64 handle, UINT count, D3D12_GPU_DESCRIPTOR_HANDLE& out,
                   bool requireInitialized) const
{
    out = {};
    if (!visible_) {
        return E_NOTIMPL;
    }
    UINT index = 0;
    for (const auto& range : gpuRanges_) {
        if (range.Index(handle, count, index) && index < VisibleCount() &&
            count <= VisibleCount() - index) {
            if (requireInitialized) {
                if (!GpuInitialized(*this, index, count)) {
                    return E_NOTIMPL;
                }
            }
            out.ptr = gpuRanges_[1].At(index);
            return S_OK;
        }
    }
    return E_INVALIDARG;
}

void ScarlettDescriptorBridge::Heap::SetPendingRawDirty(UINT index) const noexcept
{
    const UINT word = index >> 6u;
    if (!pendingRawDirtyBits_ || word >= pendingRawDirtyWordCount_) {
        return;
    }
    const uint64_t bit = uint64_t{1} << (index & 63u);
    const uint64_t prev = pendingRawDirtyBits_[word].fetch_or(bit, std::memory_order_acq_rel);
    descriptor_bridge_detail::PublishDirtyWord(pendingRawDirtyL0Bits_.get(), pendingRawDirtyL0WordCount_, word);
    if ((prev & bit) == 0ull) {
        pendingRawDirtyCount_.fetch_add(1ull, std::memory_order_release);
        if (shaderVisibleDirtyCounter_ != nullptr && index < DirectVisibleCount()) {
            directVisiblePendingRawDirtyCount_.fetch_add(1ull, std::memory_order_release);
            shaderVisibleDirtyCounter_->fetch_add(1ull, std::memory_order_release);
        }
    }
    if (visibleWorkEpochs_ && index < DirectVisibleCount()) {
        // Publish after the bit, summary word and counts, including for a
        // replacement write to an already-dirty slot.
        visibleWorkEpochs_->directVisiblePendingRawEpoch_.fetch_add(1ull, std::memory_order_release);
    }
}

bool ScarlettDescriptorBridge::Heap::ClearPendingRawDirty(UINT index) const noexcept
{
    const UINT word = index >> 6u;
    if (!pendingRawDirtyBits_ || word >= pendingRawDirtyWordCount_) {
        return false;
    }
    const uint64_t bit = uint64_t{1} << (index & 63u);
    if ((pendingRawDirtyBits_[word].load(std::memory_order_relaxed) & bit) == 0ull) {
        return false;
    }
    const uint64_t prev = pendingRawDirtyBits_[word].fetch_and(~bit, std::memory_order_acq_rel);
    if ((prev & bit) != 0ull) {
        pendingRawDirtyCount_.fetch_sub(1ull, std::memory_order_release);
        if (shaderVisibleDirtyCounter_ != nullptr && index < DirectVisibleCount()) {
            directVisiblePendingRawDirtyCount_.fetch_sub(1ull, std::memory_order_release);
            shaderVisibleDirtyCounter_->fetch_sub(1ull, std::memory_order_release);
        }
        if ((prev & ~bit) == 0ull) {
            descriptor_bridge_detail::PruneDirtyWord(pendingRawDirtyL0Bits_.get(),
                pendingRawDirtyL0WordCount_, word, pendingRawDirtyBits_[word]);
        }
        return true;
    }
    return false;
}

void ScarlettDescriptorBridge::Heap::SetDeferredTexPending(UINT index) const noexcept
{
    const UINT directSlots = DirectVisibleCount();
    if (index >= directSlots) {
        return;
    }
    const UINT word = index >> 6u;
    if (!deferredTexPendingBits_ || word >= deferredTexPendingWordCount_) {
        return;
    }
    const uint64_t bit = uint64_t{1} << (index & 63u);
    const uint64_t prev = deferredTexPendingBits_[word].fetch_or(bit, std::memory_order_acq_rel);
    descriptor_bridge_detail::PublishDirtyWord(deferredTexPendingL0Bits_.get(), deferredTexPendingL0WordCount_, word);
    if ((prev & bit) == 0ull) {
        deferredTexPendingCount_.fetch_add(1ull, std::memory_order_release);
        if (shaderVisibleDeferredTexCounter_ != nullptr) {
            shaderVisibleDeferredTexCounter_->fetch_add(1ull, std::memory_order_release);
        }
    }
}

void ScarlettDescriptorBridge::Heap::ClearDeferredTexPending(UINT index) const noexcept
{
    const UINT word = index >> 6u;
    if (!deferredTexPendingBits_ || word >= deferredTexPendingWordCount_) {
        return;
    }
    const uint64_t bit = uint64_t{1} << (index & 63u);
    if ((deferredTexPendingBits_[word].load(std::memory_order_relaxed) & bit) == 0ull) {
        return;
    }
    const uint64_t prev = deferredTexPendingBits_[word].fetch_and(~bit, std::memory_order_acq_rel);
    if ((prev & bit) != 0ull) {
        deferredTexPendingCount_.fetch_sub(1ull, std::memory_order_release);
        if (shaderVisibleDeferredTexCounter_ != nullptr) {
            shaderVisibleDeferredTexCounter_->fetch_sub(1ull, std::memory_order_release);
        }
        if ((prev & ~bit) == 0ull) {
            descriptor_bridge_detail::PruneDirtyWord(deferredTexPendingL0Bits_.get(),
                deferredTexPendingL0WordCount_, word, deferredTexPendingBits_[word]);
        }
    }
}

uint64_t ScarlettDescriptorBridge::Heap::ClaimDeferredTexPendingWord(UINT word, uint64_t mask) const noexcept
{
    if (!deferredTexPendingBits_ || word >= deferredTexPendingWordCount_ || mask == 0ull) {
        return 0ull;
    }
    const uint64_t cur = deferredTexPendingBits_[word].load(std::memory_order_acquire);
    if ((cur & mask) == 0ull) {
        if (cur == 0ull) {
            descriptor_bridge_detail::PruneDirtyWord(deferredTexPendingL0Bits_.get(), deferredTexPendingL0WordCount_,
                word, deferredTexPendingBits_[word]);
        }
        return 0ull;
    }
    const uint64_t prev = deferredTexPendingBits_[word].fetch_and(~mask, std::memory_order_acq_rel);
    const uint64_t claimed = prev & mask;
    if (claimed != 0ull) {
        const uint64_t cleared = static_cast<uint64_t>(std::popcount(claimed));
        deferredTexPendingCount_.fetch_sub(cleared, std::memory_order_release);
        if (shaderVisibleDeferredTexCounter_ != nullptr) {
            shaderVisibleDeferredTexCounter_->fetch_sub(cleared, std::memory_order_release);
        }
    }
    if ((prev & ~mask) == 0ull) {
        descriptor_bridge_detail::PruneDirtyWord(deferredTexPendingL0Bits_.get(), deferredTexPendingL0WordCount_,
            word, deferredTexPendingBits_[word]);
    }
    return claimed;
}

void ScarlettDescriptorBridge::Heap::RestoreDeferredTexPendingBits(UINT word, uint64_t bits) const noexcept
{
    if (!deferredTexPendingBits_ || word >= deferredTexPendingWordCount_ || bits == 0ull) {
        return;
    }
    const UINT directSlots = DirectVisibleCount();
    const UINT wordBase = word << 6u;
    if (wordBase >= directSlots) {
        return;
    }
    const UINT rem = directSlots - wordBase;
    const uint64_t validMask = (rem >= 64u) ? ~0ull : ((uint64_t{1} << rem) - 1ull);
    bits &= validMask;
    if (bits == 0ull) {
        return;
    }
    const uint64_t prev = deferredTexPendingBits_[word].fetch_or(bits, std::memory_order_acq_rel);
    descriptor_bridge_detail::PublishDirtyWord(deferredTexPendingL0Bits_.get(), deferredTexPendingL0WordCount_, word);
    const uint64_t added = static_cast<uint64_t>(std::popcount(bits & ~prev));
    if (added != 0ull) {
        deferredTexPendingCount_.fetch_add(added, std::memory_order_release);
        if (shaderVisibleDeferredTexCounter_ != nullptr) {
            shaderVisibleDeferredTexCounter_->fetch_add(added, std::memory_order_release);
        }
    }
}

auto ScarlettDescriptorBridge::Heap::EnsurePendingRawSlot(UINT index) const noexcept -> PendingRawSlot*
{
    const UINT pageIdx = index >> kPendingPageShift;
    if (!pendingRawPages_ || pageIdx >= pendingRawPageCount_) {
        return nullptr;
    }
    PendingRawSlot* page = pendingRawPages_[pageIdx].load(std::memory_order_acquire);
    if (!page) {
        std::lock_guard<std::mutex> allocLock(pendingRawPageAllocMutex_);
        page = pendingRawPages_[pageIdx].load(std::memory_order_relaxed);
        if (!page) {
            page = new (std::nothrow) PendingRawSlot[kPendingPageSize]{};
            if (!page) {
                return nullptr;
            }
            pendingRawPages_[pageIdx].store(page, std::memory_order_release);
        }
    }
    return &page[index & kPendingPageMask];
}

namespace {

// Allocates a permanently CPU-mapped shader-read table buffer (stride table t255/t252
// or view-address table t251). Prefers ReBAR D3D12_HEAP_TYPE_GPU_UPLOAD on discrete GPUs
// to eliminate PCIe L0 read stalls on every translated shader access, with automatic
// fallback to D3D12_HEAP_TYPE_UPLOAD.
bool CreateMappedShaderTableBuffer(
    ID3D12Device* device,
    UINT64 widthBytes,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outBuf,
    void*& outMapped) noexcept
{
    outBuf.Reset();
    outMapped = nullptr;
    if (!device || widthBytes == 0ull) {
        return false;
    }
    static const bool s_allowGpuUpload = []() noexcept -> bool {
        char buf[16]{};
        const DWORD len = GetEnvironmentVariableA(
            "PC_COMPAT_GPU_UPLOAD_HEAP", buf, static_cast<DWORD>(sizeof(buf)));
        return len == 0u || buf[0] != '0';
    }();
    bool tryGpuUpload = false;
    if (s_allowGpuUpload) {
        D3D12_FEATURE_DATA_ARCHITECTURE1 arch1{};
        D3D12_FEATURE_DATA_D3D12_OPTIONS16 opt16{};
        const bool gotArch = SUCCEEDED(device->CheckFeatureSupport(
            D3D12_FEATURE_ARCHITECTURE1, &arch1, sizeof(arch1)));
        const bool gotOpt16 = SUCCEEDED(device->CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS16, &opt16, sizeof(opt16)));
        tryGpuUpload = gotArch && gotOpt16 && !arch1.UMA && (opt16.GPUUploadHeapSupported != FALSE);
    }

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = widthBytes;
    desc.Height = 1u;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.SampleDesc.Count = 1u;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    const D3D12_RANGE noRead{0u, 0u};
    auto tryCreate = [&](D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_STATES initState) noexcept -> bool {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = heapType;
        heap.CreationNodeMask = 1u;
        heap.VisibleNodeMask = 1u;
        Microsoft::WRL::ComPtr<ID3D12Resource> candidate;
        if (FAILED(device->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &desc, initState, nullptr,
                IID_PPV_ARGS(candidate.GetAddressOf())))) {
            return false;
        }
        void* mapped = nullptr;
        if (FAILED(candidate->Map(0u, &noRead, &mapped)) || !mapped) {
            return false;
        }
        outBuf = std::move(candidate);
        outMapped = mapped;
        return true;
    };

    if (tryGpuUpload && tryCreate(D3D12_HEAP_TYPE_GPU_UPLOAD, D3D12_RESOURCE_STATE_COMMON)) {
        return true;
    }
    return tryCreate(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
}

} // namespace

ID3D12Resource* ScarlettDescriptorBridge::Heap::AcquireLiveStrideBuffer(ID3D12Device* device) const noexcept
{
    if (type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !visible_) {
        return nullptr;
    }
    if (liveStrideMapped_.load(std::memory_order_acquire) != nullptr) {
        return liveStrideBuffer_.Get();
    }
    if (!device) {
        return nullptr;
    }
    const std::lock_guard<std::mutex> lock(liveStrideMutex_);
    if (liveStrideMapped_.load(std::memory_order_acquire) != nullptr) {
        return liveStrideBuffer_.Get();
    }
    const UINT64 widthBytes = UINT64{kLiveStrideTableDwords} * sizeof(uint32_t);
    ComPtr<ID3D12Resource> buf;
    void* mapped = nullptr;
    if (!CreateMappedShaderTableBuffer(device, widthBytes, buf, mapped)) {
        return nullptr;
    }
    auto* dst = static_cast<uint32_t*>(mapped);
    std::memset(dst, 0, static_cast<size_t>(widthBytes));
    const size_t copyCount = (std::min)(static_cast<size_t>(DirectVisibleCount()), static_cast<size_t>(kLiveStrideTableDwords));
    const uint64_t genBefore = strideGeneration_.load(std::memory_order_seq_cst);
    for (size_t i = 0u; i < copyCount; ++i) {
        const uint32_t v = slotEncodedStrides_[i].load(std::memory_order_acquire);
        if (v != 0u) {
            dst[i] = v;
        }
    }
    liveStrideBuffer_ = std::move(buf);
    liveStrideMapped_.store(dst, std::memory_order_seq_cst);
    if (dynamicPool_) {
        std::lock_guard<std::mutex> poolStrideLock(dynamicPool_->strideMapMutex);
        dynamicPool_->liveStrideMapped.store(dst, std::memory_order_release);
    }
    if (strideGeneration_.load(std::memory_order_seq_cst) != genBefore) {
        for (size_t i = 0u; i < copyCount; ++i) {
            dst[i] = slotEncodedStrides_[i].load(std::memory_order_acquire);
        }
    }
    return liveStrideBuffer_.Get();
}

ID3D12Resource* ScarlettDescriptorBridge::Heap::AcquireLiveViewAddressBuffer(
    ID3D12Device* device,
    const ScarlettResourceAddressRegistry* resourceRegistry) const noexcept
{
    if (type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !visible_) {
        return nullptr;
    }
    if (liveViewAddressReady_.load(std::memory_order_acquire)) {
        return liveViewAddressBuffer_.Get();
    }
    if (!device) {
        return nullptr;
    }
    const std::lock_guard<std::mutex> lock(liveViewAddressMutex_);
    if (liveViewAddressReady_.load(std::memory_order_acquire)) {
        return liveViewAddressBuffer_.Get();
    }
    const UINT64 widthBytes = UINT64{kLiveViewAddressEntries} * sizeof(uint64_t);
    ComPtr<ID3D12Resource> buf;
    void* mapped = nullptr;
    if (!CreateMappedShaderTableBuffer(device, widthBytes, buf, mapped)) {
        return nullptr;
    }
    auto* const dst = static_cast<uint64_t*>(mapped);
    std::memset(dst, 0, static_cast<size_t>(widthBytes));
    liveViewAddressBuffer_ = std::move(buf);
    // Publish the mapped pointer before scanning stripes so any concurrent
    // CommitNativeViewSlotLocked / ResetNativeViewLocked acquiring a stripe
    // lock after our scan writes directly to dst; liveViewAddressReady_ stays
    // false until every stripe backfill finishes.
    liveViewAddressMapped_.store(dst, std::memory_order_release);
    if (viewStripes_) {
        const UINT directCount = (std::min)(DirectVisibleCount(), kLiveViewAddressEntries);
        for (UINT s = 0u; s < kNativeViewStripeCount; ++s) {
            auto& stripe = viewStripes_[s];
            std::lock_guard<std::recursive_mutex> viewLock(stripe.mutex);
            for (const auto& kv : stripe.views) {
                if (kv.first < directCount && kv.second) {
                    dst[kv.first] = ScarlettDescriptorBridge::ComputeNativeViewTitleVa(
                        *kv.second, resourceRegistry);
                }
            }
        }
    }
    liveViewAddressReady_.store(true, std::memory_order_release);
    return liveViewAddressBuffer_.Get();
}

bool ScarlettDescriptorBridge::Heap::HasAnyMetaBitInRange(UINT index, UINT count) const noexcept
{
    if (!metaBits_ || count == 0u || index >= initializedCount_) {
        return false;
    }
    const UINT clampedCount = (std::min)(count, initializedCount_ - index);
    const UINT end = index + clampedCount;
    UINT word = index >> 6u;
    const UINT lastWord = (end - 1u) >> 6u;
    if (lastWord >= metaWordCount_) {
        return false;
    }
    const UINT startBit = index & 63u;
    const UINT endBit = end & 63u;
    if (word == lastWord) {
        uint64_t mask = ~0ull << startBit;
        if (endBit != 0u) {
            mask &= (1ull << endBit) - 1ull;
        }
        return (metaBits_[word].load(std::memory_order_acquire) & mask) != 0ull;
    }
    const uint64_t firstMask = ~0ull << startBit;
    if ((metaBits_[word].load(std::memory_order_acquire) & firstMask) != 0ull) {
        return true;
    }
    for (++word; word < lastWord; ++word) {
        if (metaBits_[word].load(std::memory_order_acquire) != 0ull) {
            return true;
        }
    }
    const uint64_t lastMask = (endBit != 0u) ? ((1ull << endBit) - 1ull) : ~0ull;
    return (metaBits_[lastWord].load(std::memory_order_acquire) & lastMask) != 0ull;
}

void ScarlettDescriptorBridge::Heap::ClearSlotViewMetadata(UINT index) noexcept
{
    if (!HasMetaBit(index)) {
        return;
    }
    std::unique_lock heapLock(heapMutex_);
    if (EraseUavShadowLocked(index)) {
        SyncUavShadowCountLocked();
    }
    if (lazyUavSlots_.erase(index) != 0u) {
        lazyUavCount_.store(static_cast<uint32_t>(lazyUavSlots_.size()), std::memory_order_release);
    }
    if (lazySrvSlots_.erase(index) != 0u) {
        lazySrvCount_.store(static_cast<uint32_t>(lazySrvSlots_.size()), std::memory_order_release);
    }
    ClearMetaBit(index);
    InvalidateWriteMemo(index);
}

std::atomic<uint64_t>* ScarlettDescriptorBridge::Heap::EnsureLastSyncedTokenSigs() const noexcept
{
    if (auto* existing = lastSyncedTokenSigPtr_.load(std::memory_order_acquire)) {
        return existing;
    }
    const UINT count = LogicalCount();
    if (count == 0u) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(lastSyncedSigMutex_);
    if (auto* existing = lastSyncedTokenSigPtr_.load(std::memory_order_acquire)) {
        return existing;
    }
    std::unique_ptr<std::atomic<uint64_t>[]> alloc(new (std::nothrow) std::atomic<uint64_t>[count]{});
    if (!alloc) {
        return nullptr;
    }
    const UINT nzWords = (count + 63u) >> 6u;
    std::unique_ptr<std::atomic<uint64_t>[]> nzAlloc(new (std::nothrow) std::atomic<uint64_t>[nzWords]{});
    if (nzAlloc) {
        std::atomic<uint64_t>* nzRaw = nzAlloc.get();
        lastSyncedTokenNonZeroBits_ = std::move(nzAlloc);
        lastSyncedTokenNonZeroWords_ = nzWords;
        lastSyncedTokenNonZeroBitsPtr_.store(nzRaw, std::memory_order_release);
    }
    std::unique_ptr<std::atomic<uint64_t>[]> cbvBoundAlloc0(
        new (std::nothrow) std::atomic<uint64_t>[nzWords]{});
    std::unique_ptr<std::atomic<uint64_t>[]> cbvBoundAlloc1(
        new (std::nothrow) std::atomic<uint64_t>[nzWords]{});
    if (cbvBoundAlloc0 && cbvBoundAlloc1) {
        std::atomic<uint64_t>* raw0 = cbvBoundAlloc0.get();
        std::atomic<uint64_t>* raw1 = cbvBoundAlloc1.get();
        directCbvBoundBits_[0] = std::move(cbvBoundAlloc0);
        directCbvBoundBits_[1] = std::move(cbvBoundAlloc1);
        directCbvBoundWords_ = nzWords;
        directCbvBoundBitsPtr_[0].store(raw0, std::memory_order_release);
        directCbvBoundBitsPtr_[1].store(raw1, std::memory_order_release);
    }
    std::atomic<uint64_t>* raw = alloc.get();
    lastSyncedTokenSig_ = std::move(alloc);
    lastSyncedTokenSigCount_ = count;
    lastSyncedTokenSigPtr_.store(raw, std::memory_order_release);
    return raw;
}

void ScarlettDescriptorBridge::Heap::ClearDirectCbvSlotBoundRange(UINT startSlot, UINT count) const noexcept
{
    if (count == 0u) {
        return;
    }
    auto* bits0 = directCbvBoundBitsPtr_[0].load(std::memory_order_acquire);
    auto* bits1 = directCbvBoundBitsPtr_[1].load(std::memory_order_acquire);
    if (!bits0 || !bits1 || directCbvBoundWords_ == 0u) {
        return;
    }
    const UINT totalBits = directCbvBoundWords_ << 6u;
    if (startSlot >= totalBits) {
        return;
    }
    const UINT clamped = (std::min)(count, totalBits - startSlot);
    const UINT endSlot = startSlot + clamped;
    UINT cur = startSlot;
    while (cur < endSlot) {
        const UINT w = cur >> 6u;
        const UINT bitStart = cur & 63u;
        const UINT run = (std::min)(64u - bitStart, endSlot - cur);
        const uint64_t mask = (run == 64u) ? ~0ull : (((uint64_t{1} << run) - 1ull) << bitStart);
        if ((bits0[w].load(std::memory_order_relaxed) & mask) != 0ull) {
            bits0[w].fetch_and(~mask, std::memory_order_release);
        }
        if ((bits1[w].load(std::memory_order_relaxed) & mask) != 0ull) {
            bits1[w].fetch_and(~mask, std::memory_order_release);
        }
        cur += run;
    }
}

void ScarlettDescriptorBridge::Heap::ClearDirectCbvBoundGeneration(uint32_t gen) const noexcept
{
    const uint32_t g = gen & 1u;
    if (directCbvGenHasBits_[g].load(std::memory_order_acquire) == 0u) {
        return;
    }
    auto* bits = directCbvBoundBitsPtr_[g].load(std::memory_order_acquire);
    if (!bits || directCbvBoundWords_ == 0u) {
        directCbvGenHasBits_[g].store(0u, std::memory_order_release);
        return;
    }
    for (UINT w = 0u; w < directCbvBoundWords_; ++w) {
        if (bits[w].load(std::memory_order_relaxed) != 0ull) {
            bits[w].store(0ull, std::memory_order_release);
        }
    }
    directCbvGenHasBits_[g].store(0u, std::memory_order_release);
}

void ScarlettDescriptorBridge::Heap::StoreLastSyncedTokenSig(UINT slot, uint64_t sig, bool markCbvBound) const noexcept
{
    auto* sigs = lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
    if (!sigs || slot >= lastSyncedTokenSigCount_) {
        return;
    }
    if (markCbvBound) {
        MarkDirectCbvSlotBound(slot);
    } else {
        ClearDirectCbvSlotBound(slot);
    }
    StoreLastSyncedTokenSigNoClear(slot, sig);
}

void ScarlettDescriptorBridge::Heap::StoreLastSyncedTokenSigNoClear(UINT slot, uint64_t sig) const noexcept
{
    auto* sigs = lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
    if (!sigs || slot >= lastSyncedTokenSigCount_) {
        return;
    }
    auto* const nz = lastSyncedTokenNonZeroBitsPtr_.load(std::memory_order_acquire);
    const UINT w = slot >> 6u;
    const uint64_t bit = uint64_t{1} << (slot & 63u);
    if (sig != 0ull) {
        sigs[slot].store(sig, std::memory_order_seq_cst);
        if (nz && w < lastSyncedTokenNonZeroWords_) {
            if ((nz[w].load(std::memory_order_seq_cst) & bit) == 0ull) {
                nz[w].fetch_or(bit, std::memory_order_release);
            }
        }
    } else {
        sigs[slot].store(0ull, std::memory_order_seq_cst);
        if (nz && w < lastSyncedTokenNonZeroWords_) {
            if ((nz[w].load(std::memory_order_acquire) & bit) != 0ull) {
                nz[w].fetch_and(~bit, std::memory_order_seq_cst);
                // Re-check sig in case a concurrent non-zero store raced with clearing.
                if (sigs[slot].load(std::memory_order_seq_cst) != 0ull) {
                    nz[w].fetch_or(bit, std::memory_order_release);
                }
            }
        }
    }
}

void ScarlettDescriptorBridge::Heap::FinalizeLastSyncedTokenNonZeroRange(UINT startSlot, UINT count) const noexcept
{
    if (count == 0u) {
        return;
    }
    auto* const sigs = lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
    auto* const nz = lastSyncedTokenNonZeroBitsPtr_.load(std::memory_order_acquire);
    if (!sigs || !nz || startSlot >= lastSyncedTokenSigCount_ || lastSyncedTokenNonZeroWords_ == 0u) {
        return;
    }
    const UINT clampedCount = (std::min)(count, lastSyncedTokenSigCount_ - startSlot);
    if (clampedCount == 0u) {
        return;
    }
    // Single seq_cst fence orders all preceding release stores to sigs[startSlot..end)
    // before the non-zero bitmap checks below (preserving the Dekker invariant per slot).
    std::atomic_thread_fence(std::memory_order_seq_cst);
    const UINT endSlot = startSlot + clampedCount;
    const UINT firstWord = startSlot >> 6u;
    const UINT lastWord = (std::min)((endSlot - 1u) >> 6u, lastSyncedTokenNonZeroWords_ - 1u);
    for (UINT w = firstWord; w <= lastWord; ++w) {
        const UINT wordBase = w << 6u;
        const UINT sBegin = (std::max)(startSlot, wordBase);
        const UINT sEnd = (std::min)(endSlot, wordBase + 64u);
        uint64_t setMask = 0ull;
        uint64_t clearMask = 0ull;
        for (UINT s = sBegin; s < sEnd; ++s) {
            const uint64_t bit = uint64_t{1} << (s & 63u);
            if (sigs[s].load(std::memory_order_relaxed) != 0ull) {
                setMask |= bit;
            } else {
                clearMask |= bit;
            }
        }
        if (setMask != 0ull && (nz[w].load(std::memory_order_seq_cst) & setMask) != setMask) {
            nz[w].fetch_or(setMask, std::memory_order_release);
        }
        if (clearMask != 0ull && (nz[w].load(std::memory_order_acquire) & clearMask) != 0ull) {
            nz[w].fetch_and(~clearMask, std::memory_order_seq_cst);
            uint64_t reSetMask = 0ull;
            uint64_t cm = clearMask;
            while (cm != 0ull) {
                const UINT bitIdx = static_cast<UINT>(std::countr_zero(cm));
                cm &= cm - 1ull;
                const UINT s = wordBase + bitIdx;
                if (s < lastSyncedTokenSigCount_ &&
                    sigs[s].load(std::memory_order_seq_cst) != 0ull) {
                    reSetMask |= (uint64_t{1} << bitIdx);
                }
            }
            if (reSetMask != 0ull) {
                nz[w].fetch_or(reSetMask, std::memory_order_release);
            }
        }
    }
}

void ScarlettDescriptorBridge::Heap::EnqueueDirectBufferRefreshSlot(UINT slot) const noexcept
{
    if (!visible_ || type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
        slot >= DirectVisibleCount()) {
        return;
    }
    if (dirtyDirectBufferOverflow_.load(std::memory_order_relaxed)) {
        return;
    }
    try {
        std::lock_guard<std::mutex> lock(dirtyDirectBufferMutex_);
        if (dirtyDirectBufferOverflow_.load(std::memory_order_relaxed)) {
            return;
        }
        if (dirtyDirectBufferBits_.empty()) {
            const size_t words = (static_cast<size_t>(DirectVisibleCount()) + 63u) / 64u;
            dirtyDirectBufferBits_.resize(words, 0ull);
        }
        uint64_t& word = dirtyDirectBufferBits_[slot / 64u];
        const uint64_t bit = uint64_t{1} << (slot % 64u);
        if ((word & bit) != 0ull) {
            return;
        }
        constexpr size_t kMaxIncrementalSlots = 4096u;
        if (dirtyDirectBufferSlots_.size() >= kMaxIncrementalSlots) {
            ClearQueuedDirectBufferSlots();
            dirtyDirectBufferSlots_.clear();
            dirtyDirectBufferOverflow_.store(true, std::memory_order_release);
            if (visibleWorkEpochs_) {
                visibleWorkEpochs_->bindlessDirectBufferEpoch_.fetch_add(1ull, std::memory_order_release);
            }
            return;
        }
        dirtyDirectBufferSlots_.push_back(slot);
        word |= bit;
        dirtyDirectBufferCount_.store(
            static_cast<uint32_t>(dirtyDirectBufferSlots_.size()), std::memory_order_release);
        if (visibleWorkEpochs_) {
            visibleWorkEpochs_->bindlessDirectBufferEpoch_.fetch_add(1ull, std::memory_order_release);
        }
    } catch (const std::bad_alloc&) {
        dirtyDirectBufferOverflow_.store(true, std::memory_order_release);
        if (visibleWorkEpochs_) {
            visibleWorkEpochs_->bindlessDirectBufferEpoch_.fetch_add(1ull, std::memory_order_release);
        }
    }
}

// --- Shadow, UAV sync, bridge destruction, and layout helpers ---

UINT ScarlettDescriptorBridge::EncodeBufferStride(DXGI_FORMAT format, UINT structuredStride, bool raw) noexcept
{
    constexpr UINT integer = 1u << 31u;
    constexpr UINT signedInteger = integer | (1u << 30u);
    if (structuredStride != 0u) {
        return structuredStride & 0x3FFFFFFFu;
    }
    if (raw) {
        // Translated shaders expect raw ByteAddressBuffer views to carry byte
        // stride 1 with kind 0 (no VIEW_INTEGER bit).
        return 1u;
    }
    const UINT stride = srv_backing::TypedBufferElementBytes(format);
    switch (format) {
    case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R10G10B10A2_UINT: case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R8_UINT:
        return stride | integer;
    case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R16G16B16A16_SINT: case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_SINT: case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R8_SINT:
        return stride | signedInteger;
    default:
        return stride;
    }
}

bool ScarlettDescriptorBridge::AcquireUnalignedRawBufferShadow(ID3D12Resource* srcRes,
                                     UINT64 startBytes,
                                     UINT64 spanBytes,
                                     bool allowUav,
                                     ComPtr<ID3D12Resource>& outShadow) const noexcept
{
    return GetOrCreateUnalignedRawBufferShadow(srcRes, startBytes, spanBytes, allowUav, outShadow);
}

HRESULT ScarlettDescriptorBridge::WriteShadowedUnorderedAccessView(D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                         UavShadowEntry shadowEntry,
                                         ID3D12Resource* counter,
                                         const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                         UINT encodedStrideOverride)
{
    return WriteUavWithShadow(
        dest, std::move(shadowEntry), counter, desc, encodedStrideOverride);
}

void ScarlettDescriptorBridge::ForgetMirroredResource(
    ID3D12Resource* resource,
    bool allowComDeref,
    bool enqueueRebind) noexcept
{
    if (!resource) {
        return;
    }
    if (!enqueueRebind) {
        // Linearize cold UMA texture evictions/mip-upgrades with concurrent
        // PreMaterializeDeferredUmaTexToken callers before purging views/leases.
        deferredTexEvictEpoch_.fetch_add(1ull, std::memory_order_acq_rel);
    }
    ID3D12Resource* const unwrapped =
        allowComDeref ? ScarlettResource::UnwrapIfMaterialized(resource) : nullptr;
    const bool removedShadow = unalignedRawShadows_.ForgetResource(resource, allowComDeref);
    bool removedMirror = false;
    bool removedPendingRawMirror = false;
    if (CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire)) {
        removedMirror = store->ForgetResource(resource, allowComDeref, &removedPendingRawMirror);
        if (removedMirror) {
            cpuMirrorRecordEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
        }
    }
    const bool removedNative = PurgeNativeViewResource(resource, allowComDeref, enqueueRebind);
    (void)unwrapped;
    if (!(removedShadow || removedMirror || removedNative)) {
        return;
    }
    directMirrorCacheEpoch_.fetch_add(1ull, std::memory_order_release);
    const bool affectsPendingRaw =
        removedPendingRawMirror || removedShadow ||
        (!cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && removedNative);
    if (affectsPendingRaw) {
        // Only invalidate PendingRaw decodes when a PendingRaw-referenced mirror
        // record, an unaligned raw shadow, or an unmirrored native view matched.
        BumpPendingRawInvalidationEpoch();
    }
}

bool ScarlettDescriptorBridge::RecordUavShadowPreSync(
    ID3D12GraphicsCommandList* list,
    const UavShadowEntry& entry,
    D3D12_RESOURCE_STATES sourceCurrentState,
    D3D12_RESOURCE_STATES shadowCurrentState,
    std::vector<ComPtr<ID3D12Resource>>* outKeepAlive,
    bool* outClobberedComputeAndHeaps) const noexcept
{
    return RecordUavShadowSyncImpl(
        list, entry, /*isPreSync=*/true, sourceCurrentState, shadowCurrentState,
        outKeepAlive, outClobberedComputeAndHeaps);
}

bool ScarlettDescriptorBridge::RecordUavShadowPostSync(
    ID3D12GraphicsCommandList* list,
    const UavShadowEntry& entry,
    D3D12_RESOURCE_STATES sourceCurrentState,
    D3D12_RESOURCE_STATES shadowCurrentState,
    std::vector<ComPtr<ID3D12Resource>>* outKeepAlive,
    bool* outClobberedGraphicsAndHeaps) const noexcept
{
    return RecordUavShadowSyncImpl(
        list, entry, /*isPreSync=*/false, sourceCurrentState, shadowCurrentState,
        outKeepAlive, outClobberedGraphicsAndHeaps);
}

UINT ScarlettDescriptorBridge::RecordUavShadowPreSync(
    ID3D12GraphicsCommandList* list,
    const DynamicTableLease* lease,
    D3D12_RESOURCE_STATES sourceCurrentState,
    D3D12_RESOURCE_STATES shadowCurrentState,
    std::vector<ComPtr<ID3D12Resource>>* outKeepAlive) const noexcept
{
    if (!list || !lease || lease->uavShadows_.empty()) {
        return 0u;
    }
    UINT synced = 0u;
    for (const UavShadowEntry& entry : lease->uavShadows_) {
        if (RecordUavShadowSyncImpl(
                list, entry, /*isPreSync=*/true, sourceCurrentState, shadowCurrentState, outKeepAlive)) {
            ++synced;
        }
    }
    return synced;
}

UINT ScarlettDescriptorBridge::RecordUavShadowPostSync(
    ID3D12GraphicsCommandList* list,
    const DynamicTableLease* lease,
    D3D12_RESOURCE_STATES sourceCurrentState,
    D3D12_RESOURCE_STATES shadowCurrentState,
    std::vector<ComPtr<ID3D12Resource>>* outKeepAlive,
    bool* outClobberedGraphicsAndHeaps) const noexcept
{
    if (!list || !lease || lease->uavShadows_.empty()) {
        return 0u;
    }
    UINT synced = 0u;
    for (const UavShadowEntry& entry : lease->uavShadows_) {
        if (RecordUavShadowSyncImpl(
                list, entry, /*isPreSync=*/false, sourceCurrentState, shadowCurrentState,
                outKeepAlive, outClobberedGraphicsAndHeaps)) {
            ++synced;
        }
    }
    return synced;
}

UINT ScarlettDescriptorBridge::CollectUavShadowsForGpuRange(
    D3D12_GPU_DESCRIPTOR_HANDLE tableGpu,
    UINT count,
    std::vector<UavShadowEntry>& outEntries) const noexcept
{
    outEntries.clear();
    if (tableGpu.ptr == 0ull || count == 0u ||
        totalUavShadowCount_.load(std::memory_order_acquire) <= 0) {
        return 0u;
    }
    BridgeSharedLockGuard lock(*this);
    const auto& viewHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)];
    for (const Heap* heap : viewHeaps) {
        if (!heap || heap->uavShadowCount_.load(std::memory_order_acquire) == 0u) {
            continue;
        }
        UINT index = 0u;
        bool matched = false;
        for (const Range& range : heap->gpuRanges_) {
            if (range.Index(tableGpu.ptr, 1u, index)) {
                matched = true;
                break;
            }
        }
        if (!matched || index >= heap->LogicalCount()) {
            continue;
        }
        const UINT clamped = (std::min)(count, heap->LogicalCount() - index);
        if (!heap->HasAnyMetaBitInRange(index, clamped)) {
            return 0u;
        }
        std::shared_lock heapLock(heap->heapMutex_);
        const UINT last = (std::min)(index + clamped, heap->initializedCount_) - 1u;
        try {
            for (UINT word = index >> 6u; word <= (last >> 6u); ++word) {
                uint64_t bits = heap->metaBits_[word].load(std::memory_order_acquire);
                while (bits) {
                    const UINT slot = (word << 6u) + static_cast<UINT>(std::countr_zero(bits));
                    bits &= bits - 1u;
                    if (slot < index || slot > last) {
                        continue;
                    }
                    const auto found = heap->uavShadowSlots_.find(slot);
                    if (found == heap->uavShadowSlots_.end() || !found->second.shadowResource) {
                        continue;
                    }
                    outEntries.push_back(found->second);
                }
            }
        } catch (const std::bad_alloc&) {
        }
        return static_cast<UINT>(outEntries.size());
    }
    return 0u;
}

ScarlettDescriptorBridge::~ScarlettDescriptorBridge() noexcept
{
    UnregisterVisibleViewHeapsForBridge(this);
    descriptor_bridge_detail::NoteHeapChanged();
}

void ScarlettDescriptorBridge::SetTranslatedHeapLayout(UINT viewHeapLimit, UINT rawViewsBase) noexcept
{
    if (rawViewsBase != 0u) {
        const UINT effectiveLimit = (viewHeapLimit != 0u) ? viewHeapLimit : (rawViewsBase - 1u);
        if (rawViewsBase > (1u << 30u) || rawViewsBase <= effectiveLimit ||
            UINT64{rawViewsBase} + UINT64{effectiveLimit} + 1ull > UINT64{UINT_MAX}) {
            return;
        }
        translatedViewHeapLimit_.store(effectiveLimit, std::memory_order_release);
        translatedRawViewsBase_.store(rawViewsBase, std::memory_order_release);
    } else {
        translatedViewHeapLimit_.store(viewHeapLimit, std::memory_order_release);
        translatedRawViewsBase_.store(0u, std::memory_order_release);
    }
}

// --- Clear-view, RTV/DSV, and handle materialization ---

template<auto Method, class Desc>
HRESULT ScarlettDescriptorBridge::WriteClearView(D3D12_DESCRIPTOR_HEAP_TYPE type, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                       ClearMetadata metadata, ID3D12Resource* resource, const Desc* desc)
{
    std::shared_lock lock(mutex_);
    const Span slot = FindCpu(type, dest.ptr, 1);
    if (!slot.heap) {
        return E_INVALIDARG;
    }
    if (!CanMirror(slot)) {
        return E_ACCESSDENIED;
    }
    std::unique_lock heapLock(slot.heap->heapMutex_);
    if (slot.heap->HasMetaBit(slot.index)) {
        if (slot.heap->EraseUavShadowLocked(slot.index)) {
            slot.heap->SyncUavShadowCountLocked();
        }
        slot.heap->ClearMetaBit(slot.index);
    }
    (device_.Get()->*Method)(resource, desc, slot.heap->CpuAt(slot.index));
    ClearMetadata previous = std::move(slot.heap->clearViews_[slot.index]);
    slot.heap->clearViews_[slot.index] = std::move(metadata);
    if (!Publish(slot)) {
        slot.heap->clearViews_[slot.index] = std::move(previous);
        return E_ACCESSDENIED;
    }
    return S_OK;
}

HRESULT ScarlettDescriptorBridge::RecordLazyRenderTargetView(ScarlettResource* sr, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                                   D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    if (!sr) {
        return E_INVALIDARG;
    }
    const D3D12_RESOURCE_DESC& plannedDesc = sr->PlannedNativeDesc();
    if (!(plannedDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, dest.ptr, 1);
        return DXGI_ERROR_UNSUPPORTED;
    }
    D3D12_RENDER_TARGET_VIEW_DESC rawCopy{};
    const bool hasRawDesc = desc && view_reconcile_detail::ReadDescSafe(desc, rawCopy);
    if (desc && !hasRawDesc) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, dest.ptr, 1);
        return E_INVALIDARG;
    }
    D3D12_RENDER_TARGET_VIEW_DESC reconciled{};
    const D3D12_RENDER_TARGET_VIEW_DESC* effDesc = ReconcileDesktopRtvDesc(
        *device_.Get(), sr, hasRawDesc ? &rawCopy : nullptr, reconciled);

    ClearMetadata metadata{};
    metadata.lazyHandle = sr->GetLazyHandle();
    if (!metadata.lazyHandle) {
        return E_OUTOFMEMORY;
    }
    metadata.hasLazyDesc = hasRawDesc;
    if (hasRawDesc) {
        metadata.lazyRtvDesc = rawCopy;
    }
    metadata.lazyMaterialized = false;
    metadata.format = (effDesc && effDesc->Format != DXGI_FORMAT_UNKNOWN) ? effDesc->Format : plannedDesc.Format;
    if (effDesc) {
        PopulateRtvClearSlice(metadata, *effDesc);
    }

    const D3D12_RENDER_TARGET_VIEW_DESC nullRtv = MakeNullRtvDesc(effDesc);
    return WriteClearView<&ID3D12Device::CreateRenderTargetView>(
        D3D12_DESCRIPTOR_HEAP_TYPE_RTV, dest, std::move(metadata), nullptr, &nullRtv);
}

HRESULT ScarlettDescriptorBridge::RecordLazyDepthStencilView(ScarlettResource* sr, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                                   D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    if (!sr) {
        return E_INVALIDARG;
    }
    const D3D12_RESOURCE_DESC& plannedDesc = sr->PlannedNativeDesc();
    if (!(plannedDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, dest.ptr, 1);
        return DXGI_ERROR_UNSUPPORTED;
    }
    D3D12_DEPTH_STENCIL_VIEW_DESC rawCopy{};
    const bool hasRawDesc = desc && view_reconcile_detail::ReadDescSafe(desc, rawCopy);
    if (desc && !hasRawDesc) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, dest.ptr, 1);
        return E_INVALIDARG;
    }
    D3D12_DEPTH_STENCIL_VIEW_DESC reconciled{};
    const D3D12_DEPTH_STENCIL_VIEW_DESC* effDesc = ReconcileDesktopDsvDesc(
        *device_.Get(), sr, hasRawDesc ? &rawCopy : nullptr, reconciled);

    ClearMetadata metadata{};
    metadata.lazyHandle = sr->GetLazyHandle();
    if (!metadata.lazyHandle) {
        return E_OUTOFMEMORY;
    }
    metadata.hasLazyDesc = hasRawDesc;
    if (hasRawDesc) {
        metadata.lazyDsvDesc = rawCopy;
    }
    metadata.lazyMaterialized = false;
    metadata.format = (effDesc && effDesc->Format != DXGI_FORMAT_UNKNOWN) ? effDesc->Format : plannedDesc.Format;
    if (effDesc) {
        PopulateDsvClearSlice(metadata, *effDesc);
    }

    const D3D12_DEPTH_STENCIL_VIEW_DESC nullDsv = MakeNullDsvDesc(effDesc);
    return WriteClearView<&ID3D12Device::CreateDepthStencilView>(
        D3D12_DESCRIPTOR_HEAP_TYPE_DSV, dest, std::move(metadata), nullptr, &nullDsv);
}

HRESULT ScarlettDescriptorBridge::CreateRenderTargetView(ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    if (auto* sr = ScarlettResource::TryFromResource(resource); sr && !sr->IsMaterialized()) {
        return RecordLazyRenderTargetView(sr, desc, dest);
    }
    auto* original = resource;
    resource = ScarlettResource::Unwrap(resource);
    if (!resource && !desc) {
        return E_INVALIDARG;
    }
    if (resource && !(resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, dest.ptr, 1);
        return DXGI_ERROR_UNSUPPORTED;
    }
    D3D12_RENDER_TARGET_VIEW_DESC reconciled{};
    desc = ReconcileDesktopRtvDesc(*device_.Get(), original, desc, reconciled);
    if (!resource && !desc) {
        return E_INVALIDARG;
    }
    ClearMetadata metadata = BuildRtvClearMetadata(resource, desc);
    return WriteClearView<&ID3D12Device::CreateRenderTargetView>(D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
        dest, std::move(metadata), resource, desc);
}

HRESULT ScarlettDescriptorBridge::CreateDepthStencilView(ID3D12Resource* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    if (auto* sr = ScarlettResource::TryFromResource(resource); sr && !sr->IsMaterialized()) {
        return RecordLazyDepthStencilView(sr, desc, dest);
    }
    auto* original = resource;
    resource = ScarlettResource::Unwrap(resource);
    if (!resource && !desc) {
        return E_INVALIDARG;
    }
    if (resource && !(resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, dest.ptr, 1);
        return DXGI_ERROR_UNSUPPORTED;
    }
    D3D12_DEPTH_STENCIL_VIEW_DESC reconciled{};
    desc = ReconcileDesktopDsvDesc(*device_.Get(), original, desc, reconciled);
    if (!resource && !desc) {
        return E_INVALIDARG;
    }
    ClearMetadata metadata = BuildDsvClearMetadata(resource, desc);
    return WriteClearView<&ID3D12Device::CreateDepthStencilView>(D3D12_DESCRIPTOR_HEAP_TYPE_DSV,
        dest, std::move(metadata), resource, desc);
}

HRESULT ScarlettDescriptorBridge::MaterializeHandle(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T scarlettHandle,
                          D3D12_CPU_DESCRIPTOR_HANDLE* outNativeHandle)
{
    if (outNativeHandle) {
        *outNativeHandle = {};
    }
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
        ScarlettClearView view{};
        const HRESULT hr = EnsureClearViewMaterialized(type, scarlettHandle, view, nullptr);
        if (SUCCEEDED(hr) && outNativeHandle) {
            *outNativeHandle = view.handle;
        }
        return hr;
    }
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        LazyUavSlot lazyUavSlot{};
        LazySrvSlot lazySrvSlot{};
        bool hasLazyUav = false;
        bool hasLazySrv = false;
        D3D12_CPU_DESCRIPTOR_HANDLE nativeHandle{};
        {
            std::shared_lock lock(mutex_);
            const Span slot = FindCpu(type, scarlettHandle, 1);
            if (!slot.heap) {
                return E_INVALIDARG;
            }
            if (!Initialized(*slot.heap, slot.index, 1)) {
                return E_INVALIDARG;
            }
            MaterializeRange(*slot.heap, slot.index, 1u);
            nativeHandle = slot.heap->CpuAt(slot.index);
            if (slot.heap->HasMetaBit(slot.index)) {
                const bool checkUav = slot.heap->lazyUavCount_.load(std::memory_order_acquire) != 0u;
                const bool checkSrv = slot.heap->lazySrvCount_.load(std::memory_order_acquire) != 0u;
                if (checkUav || checkSrv) {
                    std::shared_lock heapLock(slot.heap->heapMutex_);
                    if (checkUav) {
                        const auto it = slot.heap->lazyUavSlots_.find(slot.index);
                        if (it != slot.heap->lazyUavSlots_.end()) {
                            lazyUavSlot = it->second;
                            hasLazyUav = true;
                        }
                    }
                    if (!hasLazyUav && checkSrv) {
                        const auto it = slot.heap->lazySrvSlots_.find(slot.index);
                        if (it != slot.heap->lazySrvSlots_.end()) {
                            lazySrvSlot = it->second;
                            hasLazySrv = true;
                        }
                    }
                }
            }
        }
        if (!hasLazyUav && !hasLazySrv) {
            if (outNativeHandle) {
                *outNativeHandle = nativeHandle;
            }
            return S_OK;
        }
        if (hasLazySrv) {
            if (!lazySrvSlot.resourceHandle) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            ComPtr<ScarlettResource> sr = lazySrvSlot.resourceHandle->AcquireStrong();
            if (!sr) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            if (!sr->EnsureNative()) {
                return E_OUTOFMEMORY;
            }
            const HRESULT hr = CreateShaderResourceView(
                sr.Get(), lazySrvSlot.hasRawDesc ? &lazySrvSlot.rawDesc : nullptr, {scarlettHandle});
            if (SUCCEEDED(hr) && outNativeHandle) {
                *outNativeHandle = nativeHandle;
            }
            return hr;
        }
        if (!lazyUavSlot.resourceHandle) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        ComPtr<ScarlettResource> sr = lazyUavSlot.resourceHandle->AcquireStrong();
        if (!sr) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        if (!sr->EnsureNative()) {
            return E_OUTOFMEMORY;
        }
        ComPtr<ScarlettResource> counterSr;
        ID3D12Resource* counterRes = lazyUavSlot.eagerCounter.Get();
        if (lazyUavSlot.counterHandle) {
            counterSr = lazyUavSlot.counterHandle->AcquireStrong();
            if (!counterSr) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            if (!counterSr->EnsureNative()) {
                return E_OUTOFMEMORY;
            }
            counterRes = counterSr.Get();
        }
        const HRESULT hr = CreateUnorderedAccessView(
            sr.Get(), counterRes, lazyUavSlot.hasRawDesc ? &lazyUavSlot.rawDesc : nullptr, {scarlettHandle});
        if (SUCCEEDED(hr) && outNativeHandle) {
            *outNativeHandle = nativeHandle;
        }
        return hr;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE resolved{};
    const HRESULT hr = ResolveCpu(type, scarlettHandle, 1, resolved, true);
    if (SUCCEEDED(hr) && outNativeHandle) {
        *outNativeHandle = resolved;
    }
    return hr;
}

bool ScarlettDescriptorBridge::TryGetCachedClearMetadata(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T destination,
                               CachedClearMetadata& out) const noexcept
{
    out = {};
    std::shared_lock lock(mutex_);
    const Span slot = FindCpu(type, destination, 1);
    if (!slot.heap || slot.heap->clearViews_.empty() || !Initialized(*slot.heap, slot.index, 1)) {
        return false;
    }
    std::shared_lock heapLock(slot.heap->heapMutex_);
    const auto& entry = slot.heap->clearViews_[slot.index];
    out.resource = entry.resource.Get();
    out.stagingHeap = slot.heap->staging_.Get();
    out.nativeHandle = slot.heap->CpuAt(slot.index);
    out.format = entry.format;
    out.mipSlice = entry.mip;
    out.planeSlice = entry.plane;
    out.dsvFlags = entry.depthFlags;
    out.clearRestoreCommon = (entry.clearRestoreCommon == ClearMetadata::kClearRestoreTrue);
    out.lazyMaterialized = entry.lazyMaterialized;
    return true;
}

size_t ScarlettDescriptorBridge::PurgeClearViewResource(ID3D12Resource* nativeResource) noexcept
{
    if (!nativeResource) {
        return 0u;
    }
    std::vector<ComPtr<ID3D12Resource>> toRelease;
    size_t purged = 0u;
    {
        std::unique_lock lock(mutex_);
        for (Heap* heap : heaps_) {
            if (heap->clearViews_.empty()) {
                continue;
            }
            std::unique_lock heapLock(heap->heapMutex_);
            for (auto& entry : heap->clearViews_) {
                if (entry.resource.Get() == nativeResource) {
                    try {
                        toRelease.push_back(std::move(entry.resource));
                    } catch (...) {
                        entry.resource.Reset();
                    }
                    entry = ClearMetadata{};
                    ++purged;
                }
            }
        }
    }
    return purged;
}

void ScarlettDescriptorBridge::PopulateRtvClearSlice(ClearMetadata& metadata, const D3D12_RENDER_TARGET_VIEW_DESC& desc) noexcept
{
    switch (desc.ViewDimension) {
    case D3D12_RTV_DIMENSION_TEXTURE1D:
        metadata.mip = desc.Texture1D.MipSlice;
        break;
    case D3D12_RTV_DIMENSION_TEXTURE1DARRAY:
        metadata.mip = desc.Texture1DArray.MipSlice;
        break;
    case D3D12_RTV_DIMENSION_TEXTURE2D:
        metadata.mip = desc.Texture2D.MipSlice;
        metadata.plane = desc.Texture2D.PlaneSlice;
        break;
    case D3D12_RTV_DIMENSION_TEXTURE2DARRAY:
        metadata.mip = desc.Texture2DArray.MipSlice;
        metadata.plane = desc.Texture2DArray.PlaneSlice;
        break;
    case D3D12_RTV_DIMENSION_TEXTURE3D:
        metadata.mip = desc.Texture3D.MipSlice;
        break;
    default:
        break;
    }
}

void ScarlettDescriptorBridge::PopulateDsvClearSlice(ClearMetadata& metadata, const D3D12_DEPTH_STENCIL_VIEW_DESC& desc) noexcept
{
    switch (desc.ViewDimension) {
    case D3D12_DSV_DIMENSION_TEXTURE1D:
        metadata.mip = desc.Texture1D.MipSlice;
        break;
    case D3D12_DSV_DIMENSION_TEXTURE1DARRAY:
        metadata.mip = desc.Texture1DArray.MipSlice;
        break;
    case D3D12_DSV_DIMENSION_TEXTURE2D:
        metadata.mip = desc.Texture2D.MipSlice;
        break;
    case D3D12_DSV_DIMENSION_TEXTURE2DARRAY:
        metadata.mip = desc.Texture2DArray.MipSlice;
        break;
    default:
        break;
    }
    metadata.depthFlags = desc.Flags;
}

uint8_t ScarlettDescriptorBridge::ProbeClearRestoreCommon(ID3D12Resource* resource) noexcept
{
    if (!resource) {
        return ClearMetadata::kClearRestoreFalse;
    }
    UINT tag = 0u;
    UINT bytes = sizeof(tag);
    if (SUCCEEDED(resource->GetPrivateData(kScarlettClearRestoreCommonGuid, &bytes, &tag)) &&
        bytes == sizeof(tag) && tag == 1u) {
        return ClearMetadata::kClearRestoreTrue;
    }
    return ClearMetadata::kClearRestoreFalse;
}

auto ScarlettDescriptorBridge::BuildRtvClearMetadata(ID3D12Resource* resource,
                                           const D3D12_RENDER_TARGET_VIEW_DESC* desc) noexcept -> ClearMetadata
{
    ClearMetadata metadata{};
    if (resource && (!desc ||
                     desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE1D ||
                     desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE1DARRAY ||
                     desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D ||
                     desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY ||
                     desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMS ||
                     desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY ||
                     desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE3D)) {
        metadata.resource = resource;
        metadata.format = desc && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : resource->GetDesc().Format;
        if (desc) {
            PopulateRtvClearSlice(metadata, *desc);
        }
        metadata.clearRestoreCommon = ProbeClearRestoreCommon(resource);
    }
    return metadata;
}

auto ScarlettDescriptorBridge::BuildDsvClearMetadata(ID3D12Resource* resource,
                                           const D3D12_DEPTH_STENCIL_VIEW_DESC* desc) noexcept -> ClearMetadata
{
    ClearMetadata metadata{};
    if (resource && (!desc ||
                     desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE1D ||
                     desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE1DARRAY ||
                     desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D ||
                     desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DARRAY ||
                     desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DMS ||
                     desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY)) {
        metadata.resource = resource;
        metadata.format = desc && desc->Format != DXGI_FORMAT_UNKNOWN ? desc->Format : resource->GetDesc().Format;
        if (desc) {
            PopulateDsvClearSlice(metadata, *desc);
        }
        metadata.clearRestoreCommon = ProbeClearRestoreCommon(resource);
    }
    return metadata;
}

D3D12_RENDER_TARGET_VIEW_DESC ScarlettDescriptorBridge::MakeNullRtvDesc(const D3D12_RENDER_TARGET_VIEW_DESC* reconciled) const noexcept
{
    D3D12_RENDER_TARGET_VIEW_DESC nullDesc{};
    nullDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    DXGI_FORMAT fmt = (reconciled && reconciled->Format != DXGI_FORMAT_UNKNOWN)
        ? reconciled->Format : DXGI_FORMAT_R8G8B8A8_UNORM;
    if (IsTypelessDxgiFormat(fmt) ||
        IsDepthStencilDxgiFormat(fmt) ||
        !view_reconcile_detail::SupportsRenderTarget(*device_.Get(), fmt)) {
        fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    nullDesc.Format = fmt;
    nullDesc.Texture2D = {0u, 0u};
    return nullDesc;
}

D3D12_DEPTH_STENCIL_VIEW_DESC ScarlettDescriptorBridge::MakeNullDsvDesc(const D3D12_DEPTH_STENCIL_VIEW_DESC* reconciled) const noexcept
{
    D3D12_DEPTH_STENCIL_VIEW_DESC nullDesc{};
    nullDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    DXGI_FORMAT fmt = (reconciled && reconciled->Format != DXGI_FORMAT_UNKNOWN)
        ? reconciled->Format : DXGI_FORMAT_D32_FLOAT;
    if (IsTypelessDxgiFormat(fmt) ||
        !view_reconcile_detail::SupportsDepthStencil(*device_.Get(), fmt)) {
        fmt = DXGI_FORMAT_D32_FLOAT;
    }
    nullDesc.Format = fmt;
    nullDesc.Flags = D3D12_DSV_FLAG_NONE;
    nullDesc.Texture2D = {0u};
    return nullDesc;
}

D3D12_UNORDERED_ACCESS_VIEW_DESC ScarlettDescriptorBridge::MakeNullUavDesc(
    const D3D12_RESOURCE_DESC& plannedDesc,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* reconciled) const noexcept
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC nullDesc{};
    if (plannedDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        (reconciled && reconciled->ViewDimension == D3D12_UAV_DIMENSION_BUFFER)) {
        nullDesc.Format = DXGI_FORMAT_R32_UINT;
        nullDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        nullDesc.Buffer = {0ull, 1u, 0u, 0ull, D3D12_BUFFER_UAV_FLAG_NONE};
        return nullDesc;
    }
    DXGI_FORMAT fmt = (reconciled && reconciled->Format != DXGI_FORMAT_UNKNOWN)
        ? reconciled->Format : DXGI_FORMAT_R8G8B8A8_UNORM;
    if (IsTypelessDxgiFormat(fmt) ||
        view_reconcile_detail::IsSrgbDxgiFormat(fmt) ||
        IsDepthStencilDxgiFormat(fmt) ||
        !view_reconcile_detail::SupportsTypedUavStore(*device_.Get(), fmt)) {
        fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    nullDesc.Format = fmt;
    nullDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    nullDesc.Texture2D = {0u, 0u};
    return nullDesc;
}

D3D12_SHADER_RESOURCE_VIEW_DESC ScarlettDescriptorBridge::MakeNullSrvDesc(
    const D3D12_RESOURCE_DESC& plannedDesc,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* reconciled) const noexcept
{
    D3D12_SHADER_RESOURCE_VIEW_DESC nullDesc{};
    nullDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (plannedDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        (reconciled && reconciled->ViewDimension == D3D12_SRV_DIMENSION_BUFFER)) {
        nullDesc.Format = DXGI_FORMAT_R32_UINT;
        nullDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        nullDesc.Buffer = {0ull, 1u, 0u, D3D12_BUFFER_SRV_FLAG_NONE};
        return nullDesc;
    }
    DXGI_FORMAT fmt = (reconciled && reconciled->Format != DXGI_FORMAT_UNKNOWN)
        ? reconciled->Format : plannedDesc.Format;
    if (fmt == DXGI_FORMAT_UNKNOWN ||
        IsTypelessDxgiFormat(fmt) ||
        IsDepthStencilDxgiFormat(fmt) ||
        !view_reconcile_detail::SupportsShaderResource(*device_.Get(), fmt)) {
        fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    nullDesc.Format = fmt;
    nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    nullDesc.Texture2D = {0u, 1u, 0u, 0.0f};
    return nullDesc;
}

D3D12_SHADER_RESOURCE_VIEW_DESC ScarlettDescriptorBridge::MakeNullDeferredTexSrvDesc(
    const DeferredUmaTexMirrorDesc& d) noexcept
{
    D3D12_SHADER_RESOURCE_VIEW_DESC nullDesc{};
    nullDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    nullDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    D3D12_SRV_DIMENSION dim = d.viewDim;
    if (dim == D3D12_SRV_DIMENSION_UNKNOWN) {
        switch (d.expectedDim) {
            case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
                dim = (d.depthOrArray > 1u)
                    ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY
                    : D3D12_SRV_DIMENSION_TEXTURE1D;
                break;
            case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
                dim = D3D12_SRV_DIMENSION_TEXTURE3D;
                break;
            default:
                dim = (d.depthOrArray > 1u)
                    ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY
                    : D3D12_SRV_DIMENSION_TEXTURE2D;
                break;
        }
    }
    switch (dim) {
        case D3D12_SRV_DIMENSION_TEXTURE1D:
            nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
            nullDesc.Texture1D = {0u, 1u, 0.0f};
            break;
        case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
            nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
            nullDesc.Texture1DArray = {0u, 1u, 0u, 1u, 0.0f};
            break;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
            nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            nullDesc.Texture2DArray = {0u, 1u, 0u, 1u, 0u, 0.0f};
            break;
        case D3D12_SRV_DIMENSION_TEXTURE3D:
            nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            nullDesc.Texture3D = {0u, 1u, 0.0f};
            break;
        case D3D12_SRV_DIMENSION_TEXTURECUBE:
            nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
            nullDesc.TextureCube = {0u, 1u, 0.0f};
            break;
        case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
            nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
            nullDesc.TextureCubeArray = {0u, 1u, 0u, 1u, 0.0f};
            break;
        default:
            nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            nullDesc.Texture2D = {0u, 1u, 0u, 0.0f};
            break;
    }
    return nullDesc;
}

ID3D12Resource* ScarlettDescriptorBridge::ResolveNeutralDeferredTexResource(
    D3D12_SRV_DIMENSION dim) const noexcept
{
    if (!device_) {
        return nullptr;
    }
    if (!neutralTexInit_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(neutralTexMutex_);
        if (!neutralTexInit_.load(std::memory_order_relaxed)) {
            static const bool s_magenta = []() noexcept -> bool {
                char buf[16]{};
                const DWORD len = GetEnvironmentVariableA(
                    "PC_COMPAT_D3D12_NULL_MAGENTA", buf, static_cast<DWORD>(sizeof(buf)));
                return len > 0u && buf[0] != '0';
            }();
            const uint8_t pixel[4] = {
                s_magenta ? uint8_t{0xFFu} : uint8_t{0x80u},
                s_magenta ? uint8_t{0x00u} : uint8_t{0x80u},
                s_magenta ? uint8_t{0xFFu} : uint8_t{0x80u},
                uint8_t{0xFFu},
            };
            auto createTinyTex = [&](D3D12_RESOURCE_DIMENSION resDim, UINT16 depthOrArray) noexcept
                -> ComPtr<ID3D12Resource> {
                D3D12_RESOURCE_DESC desc{};
                desc.Dimension = resDim;
                desc.Width = 1ull;
                desc.Height = 1u;
                desc.DepthOrArraySize = depthOrArray;
                desc.MipLevels = 1u;
                desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                desc.SampleDesc = {1u, 0u};
                desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                desc.Flags = D3D12_RESOURCE_FLAG_NONE;
                const D3D12_CPU_PAGE_PROPERTY props[2] = {
                    D3D12_CPU_PAGE_PROPERTY_WRITE_BACK,
                    D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE,
                };
                for (D3D12_CPU_PAGE_PROPERTY cpuProp : props) {
                    D3D12_HEAP_PROPERTIES heap{};
                    heap.Type = D3D12_HEAP_TYPE_CUSTOM;
                    heap.CPUPageProperty = cpuProp;
                    heap.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
                    heap.CreationNodeMask = 1u;
                    heap.VisibleNodeMask = 1u;
                    ComPtr<ID3D12Resource> tex;
                    if (FAILED(device_->CreateCommittedResource(
                            &heap, D3D12_HEAP_FLAG_NONE, &desc,
                            D3D12_RESOURCE_STATE_COMMON, nullptr,
                            IID_PPV_ARGS(tex.GetAddressOf()))) || !tex) {
                        continue;
                    }
                    const UINT subCount = (resDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
                        ? 1u : static_cast<UINT>(depthOrArray);
                    const D3D12_RANGE noRead{0u, 0u};
                    bool allWritten = true;
                    for (UINT sub = 0u; sub < subCount; ++sub) {
                        if (FAILED(tex->Map(sub, &noRead, nullptr))) {
                            allWritten = false;
                            break;
                        }
                        const HRESULT wrHr = tex->WriteToSubresource(sub, nullptr, pixel, 4u, 4u);
                        tex->Unmap(sub, nullptr);
                        if (FAILED(wrHr)) {
                            allWritten = false;
                            break;
                        }
                    }
                    if (allWritten) {
                        return tex;
                    }
                }
                return {};
            };
            neutralTex1D_ = createTinyTex(D3D12_RESOURCE_DIMENSION_TEXTURE1D, 1u);
            neutralTex2DArray6_ = createTinyTex(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 6u);
            neutralTex3D_ = createTinyTex(D3D12_RESOURCE_DIMENSION_TEXTURE3D, 1u);
            neutralTexInit_.store(true, std::memory_order_release);
        }
    }
    switch (dim) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
        return neutralTex1D_.Get();
    case D3D12_SRV_DIMENSION_TEXTURE3D:
        return neutralTex3D_.Get();
    case D3D12_SRV_DIMENSION_TEXTURE2D:
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
        return neutralTex2DArray6_.Get();
    default:
        return nullptr;
    }
}

const D3D12_UNORDERED_ACCESS_VIEW_DESC* ScarlettDescriptorBridge::ClampUavDescToResource(
    const D3D12_RESOURCE_DESC& resDesc,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* inDesc,
    D3D12_UNORDERED_ACCESS_VIEW_DESC& outDesc) noexcept
{
    if (!inDesc) {
        return nullptr;
    }
    outDesc = *inDesc;
    if (resDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return &outDesc;
    }
    if (outDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
        view_reconcile_detail::SynthesizeUavDesc(resDesc, outDesc.Format, outDesc);
        return &outDesc;
    }
    const UINT mips = resDesc.MipLevels ? static_cast<UINT>(resDesc.MipLevels) : 1u;
    const UINT arraySize = resDesc.DepthOrArraySize ? static_cast<UINT>(resDesc.DepthOrArraySize) : 1u;
    const bool singlePlane = resDesc.Format != DXGI_FORMAT_R24G8_TYPELESS &&
                             resDesc.Format != DXGI_FORMAT_R32G8X24_TYPELESS &&
                             resDesc.Format != DXGI_FORMAT_NV12;
    switch (outDesc.ViewDimension) {
    case D3D12_UAV_DIMENSION_TEXTURE1D:
        if (outDesc.Texture1D.MipSlice >= mips) {
            outDesc.Texture1D.MipSlice = mips - 1u;
        }
        break;
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
        if (outDesc.Texture1DArray.MipSlice >= mips) {
            outDesc.Texture1DArray.MipSlice = mips - 1u;
        }
        if (outDesc.Texture1DArray.FirstArraySlice >= arraySize) {
            outDesc.Texture1DArray.FirstArraySlice = arraySize - 1u;
        }
        if (outDesc.Texture1DArray.ArraySize == 0u) {
            outDesc.Texture1DArray.ArraySize = 1u;
        }
        if (outDesc.Texture1DArray.ArraySize != UINT_MAX &&
            UINT64{outDesc.Texture1DArray.FirstArraySlice} + UINT64{outDesc.Texture1DArray.ArraySize} > arraySize) {
            outDesc.Texture1DArray.ArraySize = arraySize - outDesc.Texture1DArray.FirstArraySlice;
        }
        break;
    case D3D12_UAV_DIMENSION_TEXTURE2D:
        if (outDesc.Texture2D.MipSlice >= mips) {
            outDesc.Texture2D.MipSlice = mips - 1u;
        }
        if (singlePlane) {
            outDesc.Texture2D.PlaneSlice = 0u;
        }
        break;
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
        if (outDesc.Texture2DArray.MipSlice >= mips) {
            outDesc.Texture2DArray.MipSlice = mips - 1u;
        }
        if (outDesc.Texture2DArray.FirstArraySlice >= arraySize) {
            outDesc.Texture2DArray.FirstArraySlice = arraySize - 1u;
        }
        if (outDesc.Texture2DArray.ArraySize == 0u) {
            outDesc.Texture2DArray.ArraySize = 1u;
        }
        if (outDesc.Texture2DArray.ArraySize != UINT_MAX &&
            UINT64{outDesc.Texture2DArray.FirstArraySlice} + UINT64{outDesc.Texture2DArray.ArraySize} > arraySize) {
            outDesc.Texture2DArray.ArraySize = arraySize - outDesc.Texture2DArray.FirstArraySlice;
        }
        if (singlePlane) {
            outDesc.Texture2DArray.PlaneSlice = 0u;
        }
        break;
    case D3D12_UAV_DIMENSION_TEXTURE3D: {
        if (outDesc.Texture3D.MipSlice >= mips) {
            outDesc.Texture3D.MipSlice = mips - 1u;
        }
        const UINT mipDepth = (std::max)(1u, arraySize >> outDesc.Texture3D.MipSlice);
        if (outDesc.Texture3D.FirstWSlice >= mipDepth) {
            outDesc.Texture3D.FirstWSlice = mipDepth - 1u;
        }
        if (outDesc.Texture3D.WSize == 0u) {
            outDesc.Texture3D.WSize = 1u;
        }
        if (outDesc.Texture3D.WSize != UINT_MAX &&
            UINT64{outDesc.Texture3D.FirstWSlice} + UINT64{outDesc.Texture3D.WSize} > mipDepth) {
            outDesc.Texture3D.WSize = mipDepth - outDesc.Texture3D.FirstWSlice;
        }
        break;
    }
    default:
        break;
    }
    return &outDesc;
}

// --- Copy, clear, fallback, tracked view, and UAV-shadow write helpers ---

HRESULT ScarlettDescriptorBridge::WriteSamplerX(const void* samplerInfo, SIZE_T dest, DecodeSampler decode,
                      void* context)
{
    D3D12_SAMPLER_DESC desc{};
    HRESULT hr = decode ? decode(context, samplerInfo, desc) : E_NOTIMPL;
    if (hr == S_OK) {
        hr = CreateSampler(&desc, {dest});
    }
    if (hr != S_OK) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, dest, 1);
    }
    return hr;
}

HRESULT ScarlettDescriptorBridge::CopyDescriptorsX(UINT count, SIZE_T dest, UINT64 source, UINT type, bool allowRawMirrorCopy)
{
    if (type >= D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES ||
        source > (std::numeric_limits<SIZE_T>::max)()) {
        return E_INVALIDARG;
    }
    const auto heapType = static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(type);
    return CopySimple(count, dest, static_cast<SIZE_T>(source), heapType, true, allowRawMirrorCopy);
}

HRESULT ScarlettDescriptorBridge::CopyFromExternalRaw(UINT count, SIZE_T dest, UINT64 source, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    if (!ValidType(type) || source > (std::numeric_limits<SIZE_T>::max)()) {
        return E_INVALIDARG;
    }
    if (!count) {
        return S_OK;
    }
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
        return E_NOTIMPL;
    }
    std::shared_lock lock(mutex_);
    const Span to = FindCpu(type, dest, count);
    if (!to.heap) {
        return E_INVALIDARG;
    }
    const UINT stride = to.heap->mirrorXboxCpu_
        ? to.heap->cpuRanges_[0].increment
        : to.heap->cpuRanges_[1].increment;
    const UINT64 bytes64 = UINT64{stride} * count;
    if (bytes64 > (std::numeric_limits<SIZE_T>::max)()) {
        return E_ACCESSDENIED;
    }
    const SIZE_T bytes = static_cast<SIZE_T>(bytes64);
    if (!descriptor_bridge_detail::SehProbeReadable(source, bytes) || !CanMirror(to, count > 1u)) {
        return E_ACCESSDENIED;
    }
    for (UINT i = 0; i < count; ++i) {
        if (!WriteFallbackSlot(*to.heap, to.index + i, source + UINT64{i} * stride, stride)) {
            return E_ACCESSDENIED;
        }
    }
    return S_OK;
}

HRESULT ScarlettDescriptorBridge::CopyDescriptors(UINT destCount, const D3D12_CPU_DESCRIPTOR_HANDLE* destStarts, const UINT* destSizes,
                         UINT sourceCount, const D3D12_CPU_DESCRIPTOR_HANDLE* sourceStarts,
                         const UINT* sourceSizes, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    if (!ValidType(type) || (destCount && !destStarts) || (sourceCount && !sourceStarts)) {
        return E_INVALIDARG;
    }
    try {
        std::vector<Span> dest;
        std::vector<Span> source;
        UINT64 destTotal = 0;
        UINT64 sourceTotal = 0;
        BridgeSharedLockGuard lock(*this);
        if (!FindRanges(type, destCount, destStarts, destSizes, dest, destTotal) ||
            !FindRanges(type, sourceCount, sourceStarts, sourceSizes, source, sourceTotal) ||
            destTotal != sourceTotal) {
            return E_INVALIDARG;
        }
        for (size_t i = 0; i < dest.size(); ++i) {
            for (size_t j = 0; j < i; ++j) {
                if (Overlaps(dest[i], dest[j])) {
                    return E_INVALIDARG;
                }
            }
            for (const Span& from : source) {
                if (Overlaps(dest[i], from)) {
                    return E_INVALIDARG;
                }
            }
        }
        for (const Span& from : source) {
            if (!Initialized(*from.heap, from.index, from.count)) {
                return E_NOTIMPL;
            }
        }
        // Validate every pair before mutating any destination.
        auto walk = [&](auto visit) {
            size_t from = 0;
            UINT consumed = 0;
            for (Span to : dest) {
                while (to.count) {
                    const Span& current = source[from];
                    const UINT count = (std::min)(to.count, current.count - consumed);
                    if (!visit(Span{to.heap, to.index, count},
                               Span{current.heap, current.index + consumed, count})) {
                        return false;
                    }
                    to.index += count;
                    to.count -= count;
                    consumed += count;
                    if (consumed == current.count) {
                        ++from;
                        consumed = 0;
                    }
                }
            }
            return true;
        };
        if (!walk([](const Span& to, const Span& from) { return to.heap->nodeMask_ == from.heap->nodeMask_; })) {
            return E_INVALIDARG;
        }
        const bool requireBatchPreProbe = (dest.size() > 1u);
        for (const Span& to : dest) {
            if (!CanMirror(to, requireBatchPreProbe)) {
                return E_ACCESSDENIED;
            }
        }
        if (!walk([&](const Span& to, const Span& from) { return Copy(to, from); })) {
            return E_ACCESSDENIED;
        }
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

void ScarlettDescriptorBridge::Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T start, UINT count)
{
    BridgeSharedLockGuard lock(*this);
    ClearInitialized(FindCpu(type, start, count));
}

void ScarlettDescriptorBridge::CopyNullRawTwinRange(const Heap& heap, D3D12_CPU_DESCRIPTOR_HANDLE dstStart, UINT count) const noexcept
{
    if (dstStart.ptr == 0u || count == 0u || heap.nullRawDescriptor_.ptr == 0u ||
        heap.nullRawHeapCount_ == 0u) {
        return;
    }
    const UINT inc = heap.cpuRanges_[1].increment;
    UINT offset = 0u;
    UINT remaining = count;
    while (remaining > 0u) {
        const UINT chunk = (std::min)(remaining, heap.nullRawHeapCount_);
        const D3D12_CPU_DESCRIPTOR_HANDLE dst{dstStart.ptr + SIZE_T{offset} * inc};
        device_->CopyDescriptorsSimple(
            chunk, dst, heap.nullRawDescriptor_, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        offset += chunk;
        remaining -= chunk;
    }
}

void ScarlettDescriptorBridge::WriteRawTwinCbvToHandles(const Heap& heap,
                              const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                              D3D12_CPU_DESCRIPTOR_HANDLE dstRawStaging,
                              D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis) const noexcept
{
    static_cast<void>(heap);
    if (dstRawStaging.ptr == 0u && dstRawVis.ptr == 0u) {
        return;
    }
    // Raw-twin CBV slots are read as DXIL CONSTANT (kind 13) when stride == 0,
    // so null CBVs must write a native NULL CBV rather than a NULL raw buffer SRV.
    const D3D12_CONSTANT_BUFFER_VIEW_DESC* const effectiveDesc =
        (desc != nullptr && desc->BufferLocation != 0ull) ? desc : nullptr;
    if (dstRawStaging.ptr != 0u) {
        device_->CreateConstantBufferView(effectiveDesc, dstRawStaging);
        if (dstRawVis.ptr != 0u) {
            device_->CopyDescriptorsSimple(
                1u, dstRawVis, dstRawStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
    } else {
        device_->CreateConstantBufferView(effectiveDesc, dstRawVis);
    }
}

void ScarlettDescriptorBridge::CopyViewMetadata(const Span& dest, const Span& source) const
{
    if (!dest.heap->viewStripes_) {
        return;
    }
    for (UINT i = 0; i < dest.count; ++i) {
        const UINT from = source.index + i;
        const UINT to = dest.index + i;
        const UINT64 sourceKey = source.heap->slotQuickKeys_[from].load(std::memory_order_acquire);
        const UINT64 destKey = dest.heap->slotQuickKeys_[to].load(std::memory_order_acquire);
        if ((sourceKey & kUniqueNativeViewKeyBit) != 0ull && sourceKey == destKey) {
            dest.heap->SetEncodedStride(to, source.heap->GetSlotEncodedStride(from));
            continue;
        }
        if (sourceKey || destKey) {
            std::shared_ptr<const NativeView> view;
            if (sourceKey) {
                auto& stripe = source.heap->ViewStripe(from);
                std::lock_guard lock(stripe.mutex);
                const auto found = stripe.views.find(from);
                if (found != stripe.views.end()) {
                    view = found->second;
                }
            }
            std::shared_ptr<const NativeView> displaced;
            {
                auto& stripe = dest.heap->ViewStripe(to);
                std::lock_guard lock(stripe.mutex);
                if (view) {
                    const auto existing = stripe.views.find(to);
                    if (existing != stripe.views.end() && existing->second.get() == view.get()) {
                        const uint64_t expectedKey = view->key ? view->key : 1u;
                        if (destKey != expectedKey) {
                            dest.heap->slotQuickKeys_[to].store(expectedKey, std::memory_order_release);
                        }
                    } else {
                        try {
                            displaced = StoreNativeViewLocked(*dest.heap, to, view);
                            dest.heap->slotQuickKeys_[to].store(
                                view->key ? view->key : 1u, std::memory_order_release);
                        } catch (const std::bad_alloc&) {
                            displaced = ResetNativeViewLocked(*dest.heap, to);
                        }
                    }
                } else {
                    displaced = ResetNativeViewLocked(*dest.heap, to);
                }
            }
            displaced.reset();
        }
        dest.heap->SetEncodedStride(to, source.heap->GetSlotEncodedStride(from));
    }
}

template<class Desc>
HRESULT ScarlettDescriptorBridge::WriteTrackedViewImpl(const Span& span,
                         ID3D12Resource* resource, ID3D12Resource* counter, const Desc* desc)
{
    constexpr bool unordered = std::is_same_v<Desc, D3D12_UNORDERED_ACCESS_VIEW_DESC>;
    const UINT encodedStride = ViewStride(desc);
    Desc rawConvertedDesc{};
    UavShadowEntry unalignedShadowEntry{};
    if (!unordered || !counter) {
        PrepareRawBufferView(resource, desc, rawConvertedDesc, unalignedShadowEntry);
    }
    struct RecentViewEntry {
        uint64_t key = 0ull;
        std::weak_ptr<const NativeView> view;
    };
    constexpr size_t kRecentViewSlots = 64u;
    thread_local std::array<RecentViewEntry, kRecentViewSlots> recentViews;
    auto& heap = *span.heap;
    const UINT index = span.index;
    auto& recentSlot = recentViews[(index ^ static_cast<UINT>(heap.heapId_ * 17u)) & (kRecentViewSlots - 1u)];
    const UINT byteCount = heap.cpuRanges_[1].increment;
    ClearPendingRawSlot(heap, index);
    const auto native = heap.CpuAt(index);
    auto& stripe = heap.ViewStripe(index);
    const bool useCpuMirror =
        cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
        heap.mirrorXboxCpu_ &&
        heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    CpuMirrorToken mirrorToken{};
    bool hasMirrorToken = false;
    bool zeroMirrorAlias = false;
    uint64_t mirrorEvictEpoch = 0ull;
    auto ensureMirrorToken = [&]() {
        if (!useCpuMirror || hasMirrorToken || zeroMirrorAlias) {
            return;
        }
        if (!resource && !desc) {
            zeroMirrorAlias = true;
            return;
        }
        if constexpr (unordered) {
            hasMirrorToken = InternUavMirrorToken(
                resource, counter, desc, encodedStride, mirrorToken,
                unalignedShadowEntry.shadowResource ? &unalignedShadowEntry : nullptr);
        } else {
            hasMirrorToken = InternSrvMirrorToken(
                resource, desc, encodedStride, mirrorToken,
                unalignedShadowEntry.shadowResource ? &unalignedShadowEntry : nullptr);
        }
        if (hasMirrorToken) {
            mirrorEvictEpoch = cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire);
        } else {
            zeroMirrorAlias = true;
        }
    };
    // Normalize SRV/UAV descriptors so union tail bytes and internal padding are
    // zeroed before comparing or caching in NativeView.
    Desc normalizedDesc{};
    if (desc) {
        if constexpr (unordered) {
            normalizedDesc = NormalizeUavDesc(*desc);
        } else {
            normalizedDesc = NormalizeSrvDesc(*desc);
        }
    }
    auto matches = [&](const NativeView& view) {
        if (view.resource.Get() != resource || view.counter.Get() != counter ||
            view.unordered != unordered || !desc) {
            return false;
        }
        if constexpr (unordered) {
            const D3D12_UNORDERED_ACCESS_VIEW_DESC normView = NormalizeUavDesc(view.uav);
            return std::memcmp(&normView, &normalizedDesc, sizeof(normalizedDesc)) == 0;
        } else {
            const D3D12_SHADER_RESOURCE_VIEW_DESC normView = NormalizeSrvDesc(view.srv);
            return std::memcmp(&normView, &normalizedDesc, sizeof(normalizedDesc)) == 0;
        }
    };
    auto publishBytes = [&](const NativeView& view) {
        if (heap.mirrorXboxCpu_) {
            auto* mirror = reinterpret_cast<void*>(static_cast<SIZE_T>(heap.cpuRanges_[0].At(index)));
            if (useCpuMirror) {
                const UINT aliasInc = heap.cpuRanges_[0].increment;
                if (view.hasMirrorToken && !unalignedShadowEntry.shadowResource &&
                    aliasInc >= sizeof(CpuMirrorToken) &&
                    cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire) == view.mirrorRecordEvictEpoch) {
                    CpuMirrorToken currentTok{};
                    auto* const sigs = heap.lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
                    const bool sigMatches = (!sigs || index >= heap.lastSyncedTokenSigCount_ ||
                        sigs[index].load(std::memory_order_acquire) == view.mirrorTokenSig);
                    if (sigMatches && ReadCpuMirrorSlotToken(heap, index, currentTok) &&
                        std::memcmp(&currentTok, view.mirrorTokenBytes.data(), sizeof(CpuMirrorToken)) == 0) {
                        if (heap.deferredTexPendingCount_.load(std::memory_order_acquire) != 0ull) {
                            heap.ClearDeferredTexPending(index);
                        }
                        return true;
                    }
                    CpuMirrorToken cachedTok{};
                    std::memcpy(&cachedTok, view.mirrorTokenBytes.data(), sizeof(CpuMirrorToken));
                    if (!WriteCpuMirrorSlotToken(heap, index, cachedTok)) {
                        return false;
                    }
                    if (index < heap.lastSyncedTokenSigCount_) {
                        heap.StoreLastSyncedTokenSig(index, view.mirrorTokenSig);
                    }
                    if (heap.deferredTexPendingCount_.load(std::memory_order_acquire) != 0ull) {
                        heap.ClearDeferredTexPending(index);
                    }
                    return true;
                }
                ensureMirrorToken();
                if (hasMirrorToken && aliasInc >= sizeof(CpuMirrorToken)) {
                    if (!WriteCpuMirrorSlotToken(heap, index, mirrorToken)) {
                        return false;
                    }
                } else if (zeroMirrorAlias) {
                    if (!descriptor_bridge_detail::SehZeroMemory(mirror, aliasInc)) {
                        return false;
                    }
                } else if (!descriptor_bridge_detail::SehCopyMemory(mirror, view.bytes.data(), byteCount)) {
                    return false;
                }
                if (index < heap.lastSyncedTokenSigCount_) {
                    heap.StoreLastSyncedTokenSig(
                        index, hasMirrorToken ? ComputeCpuMirrorTokenSig(mirrorToken) : 0ull);
                }
                if (heap.deferredTexPendingCount_.load(std::memory_order_acquire) != 0ull) {
                    heap.ClearDeferredTexPending(index);
                }
            } else {
                if (!descriptor_bridge_detail::SehCopyMemory(mirror, view.bytes.data(), byteCount)) {
                    return false;
                }
            }
        }
        return true;
    };
    const bool lazy = desc && byteCount <= 64u;
    const uint64_t curQuickKey = lazy
        ? heap.slotQuickKeys_[index].load(std::memory_order_acquire)
        : 0ull;
    auto cached = (curQuickKey != 0ull && curQuickKey == recentSlot.key)
        ? recentSlot.view.lock()
        : nullptr;
    if (cached &&
        curQuickKey == cached->key &&
        !heap.IsDirty(index) &&
        heap.initialized_[index].load(std::memory_order_acquire) == Heap::kSlotStateNative &&
        matches(*cached)) {
        if (!heap.mirrorXboxCpu_) {
            if (!publishBytes(*cached)) {
                return E_ACCESSDENIED;
            }
            descriptor_bridge_detail::CountBridgeSrvWriteDedupHit();
            return S_OK;
        }
        if (useCpuMirror && cached->hasMirrorToken && !unalignedShadowEntry.shadowResource &&
            heap.cpuRanges_[0].increment >= sizeof(CpuMirrorToken) &&
            cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire) == cached->mirrorRecordEvictEpoch) {
            auto* const sigs = heap.lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
            const bool sigMatches = (!sigs || index >= heap.lastSyncedTokenSigCount_ ||
                sigs[index].load(std::memory_order_acquire) == cached->mirrorTokenSig);
            CpuMirrorToken currentTok{};
            if (sigMatches && ReadCpuMirrorSlotToken(heap, index, currentTok) &&
                std::memcmp(&currentTok, cached->mirrorTokenBytes.data(), sizeof(CpuMirrorToken)) == 0) {
                if (heap.deferredTexPendingCount_.load(std::memory_order_acquire) != 0ull) {
                    heap.ClearDeferredTexPending(index);
                }
                descriptor_bridge_detail::CountBridgeSrvWriteDedupHit();
                return S_OK;
            }
        }
    }
    std::shared_ptr<const NativeView> displacedView;
    HRESULT writeHr = S_OK;
    {
        std::lock_guard lock(stripe.mutex);
        const auto old = stripe.views.find(index);
        if (lazy && old != stripe.views.end() && old->second->key && !heap.IsDirty(index) &&
            heap.initialized_[index].load(std::memory_order_acquire) == Heap::kSlotStateNative &&
            matches(*old->second)) {
            if (!publishBytes(*old->second)) {
                return E_ACCESSDENIED;
            }
            recentSlot.key = old->second->key;
            recentSlot.view = old->second;
            descriptor_bridge_detail::CountBridgeSrvWriteDedupHit();
            return S_OK;
        }
        const bool retain = lazy || ((index < heap.DirectVisibleCount() || heap.dynamicPool_) &&
                                     (resource || counter));
        std::shared_ptr<NativeView> view;
        if (retain) {
            try {
                view = std::make_shared<NativeView>();
                view->resource = resource;
                view->counter = counter;
                view->unordered = unordered;
            } catch (const std::bad_alloc&) {
                return E_OUTOFMEMORY;
            }
            heap.slotQuickKeys_[index].store(0u, std::memory_order_release);
            heap.SetDirty(index, false);
        } else {
            displacedView = ResetNativeViewLocked(heap, index);
        }
        if constexpr (unordered) {
            device_->CreateUnorderedAccessView(resource, counter, desc, native);
            if (heap.HasRawTwinStaging()) {
                WriteRawTwinUavToHandles(
                    heap, resource, desc, heap.RawTwinStagingCpuAt(index), {},
                    nullptr, &unalignedShadowEntry);
            }
        } else {
            device_->CreateShaderResourceView(resource, desc, native);
            if (heap.HasRawTwinStaging()) {
                WriteRawTwinSrvToHandles(
                    heap, resource, desc, heap.RawTwinStagingCpuAt(index), {},
                    nullptr, &unalignedShadowEntry);
            }
        }
        ensureMirrorToken();
        const bool published = Publish(
            span,
            (useCpuMirror && hasMirrorToken) ? &mirrorToken : nullptr,
            useCpuMirror && zeroMirrorAlias);
        heap.SetEncodedStride(index, published ? encodedStride : 0u);
        if (published && unalignedShadowEntry.shadowResource) {
            std::unique_lock heapLock(heap.heapMutex_);
            try {
                heap.SetUavShadowLocked(index, std::move(unalignedShadowEntry));
                heap.SetMetaBit(index);
            } catch (const std::bad_alloc&) {
            }
        } else if (published && heap.HasMetaBit(index) &&
                   heap.uavShadowCount_.load(std::memory_order_acquire) != 0u) {
            std::unique_lock heapLock(heap.heapMutex_);
            if (!heap.uavShadowSlots_.empty() && heap.EraseUavShadowLocked(index)) {
                heap.SyncUavShadowCountLocked();
            }
        }
        if (view) {
            if (!published) {
                displacedView = ResetNativeViewLocked(heap, index);
                heap.initialized_[index].store(Heap::kSlotStateUninitialized, std::memory_order_release);
                writeHr = E_ACCESSDENIED;
            } else {
                if constexpr (unordered) {
                    if (desc) {
                        view->uav = normalizedDesc;
                    }
                } else if (desc) {
                    view->srv = normalizedDesc;
                }
                if (useCpuMirror && hasMirrorToken) {
                    std::memcpy(view->mirrorTokenBytes.data(), &mirrorToken, sizeof(CpuMirrorToken));
                    view->mirrorTokenSig = ComputeCpuMirrorTokenSig(mirrorToken);
                    view->mirrorRecordEvictEpoch = mirrorEvictEpoch;
                    view->hasMirrorToken = true;
                }
                bool bytesCopied = false;
                if (lazy) {
                    if (heap.mirrorRangeValidated_) {
                        std::memcpy(view->bytes.data(), reinterpret_cast<const void*>(native.ptr), byteCount);
                        bytesCopied = true;
                    } else {
                        bytesCopied = descriptor_bridge_detail::SehCopyMemory(
                            view->bytes.data(), reinterpret_cast<const void*>(native.ptr), byteCount);
                    }
                }
                if (bytesCopied) {
                    view->key = nextNativeViewKey_.fetch_add(1u, std::memory_order_relaxed);
                    recentSlot.key = view->key;
                    recentSlot.view = view;
                }
                const uint64_t quickKey = view->key ? view->key : 1u;
                try {
                    displacedView = StoreNativeViewLocked(heap, index, std::move(view));
                    heap.slotQuickKeys_[index].store(quickKey, std::memory_order_release);
                } catch (const std::bad_alloc&) {
                    displacedView = ResetNativeViewLocked(heap, index);
                    writeHr = E_OUTOFMEMORY;
                }
            }
        } else if (!published) {
            heap.initialized_[index].store(Heap::kSlotStateUninitialized, std::memory_order_release);
            writeHr = E_ACCESSDENIED;
        }
    }
    displacedView.reset();
    if (FAILED(writeHr)) {
        return writeHr;
    }
    return S_OK;
}

HRESULT ScarlettDescriptorBridge::WriteTrackedView(const Span& span,
                                                   ID3D12Resource* resource, ID3D12Resource* counter,
                                                   const D3D12_SHADER_RESOURCE_VIEW_DESC* desc)
{
    return WriteTrackedViewImpl(span, resource, counter, desc);
}

HRESULT ScarlettDescriptorBridge::WriteTrackedView(const Span& span,
                                                   ID3D12Resource* resource, ID3D12Resource* counter,
                                                   const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc)
{
    return WriteTrackedViewImpl(span, resource, counter, desc);
}

void ScarlettDescriptorBridge::MaterializeRange(Heap& heap, UINT index, UINT count) const
{
    if (count == 0u || index >= heap.LogicalCount()) {
        return;
    }
    const UINT clampedCount = (std::min)(count, heap.LogicalCount() - index);
    if (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        heap.pendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull) {
        (void)MaterializePendingRawRangeLocked(heap, index, clampedCount);
    }
    const UINT last = index + clampedCount - 1u;
    if (!heap.dirtySlots_.empty()) {
        for (UINT word = index >> 6u; word <= (last >> 6u); ++word) {
            uint64_t dirty = heap.dirtySlots_[word].load(std::memory_order_acquire);
            while (dirty) {
                const UINT slot = (word << 6u) + static_cast<UINT>(std::countr_zero(dirty));
                dirty &= dirty - 1u;
                if (slot < index || slot > last) {
                    continue;
                }
                auto& stripe = heap.ViewStripe(slot);
                std::lock_guard lock(stripe.mutex);
                if (!heap.IsDirty(slot)) {
                    continue;
                }
                const auto found = stripe.views.find(slot);
                if (found == stripe.views.end() || !found->second) {
                    heap.SetDirty(slot, false);
                    continue;
                }
                const auto& view = *found->second;
                if (view.cbvSnapshot) {
                    device_->CreateConstantBufferView(&view.cbvSnapshot->desc, heap.CpuAt(slot));
                } else if (view.unordered) {
                    device_->CreateUnorderedAccessView(view.resource.Get(), view.counter.Get(),
                                                       &view.uav, heap.CpuAt(slot));
                } else {
                    device_->CreateShaderResourceView(view.resource.Get(), &view.srv, heap.CpuAt(slot));
                }
                if (slot < heap.DirectVisibleCount()) {
                    device_->CopyDescriptorsSimple(
                        1u, {static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))},
                        heap.CpuAt(slot), heap.type_);
                }
                if (heap.HasRawTwinStaging() || (slot < heap.DirectVisibleCount() && heap.HasRawTwinSlot(slot))) {
                    const D3D12_CPU_DESCRIPTOR_HANDLE rawStg = heap.RawTwinStagingCpuAt(slot);
                    const D3D12_CPU_DESCRIPTOR_HANDLE rawVis =
                        (slot < heap.DirectVisibleCount()) ? heap.RawTwinVisibleCpuAt(slot) : D3D12_CPU_DESCRIPTOR_HANDLE{};
                    if (view.cbvSnapshot) {
                        WriteRawTwinCbvToHandles(heap, &view.cbvSnapshot->desc, rawStg, rawVis);
                    } else if (view.unordered) {
                        WriteRawTwinUavToHandles(heap, view.resource.Get(), &view.uav, rawStg, rawVis);
                    } else {
                        WriteRawTwinSrvToHandles(heap, view.resource.Get(), &view.srv, rawStg, rawVis);
                    }
                }
                heap.SetDirty(slot, false);
            }
        }
    }
    if (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        (heap.lazySrvCount_.load(std::memory_order_acquire) != 0u ||
         heap.lazyUavCount_.load(std::memory_order_acquire) != 0u) &&
        heap.HasAnyMetaBitInRange(index, clampedCount)) {
        UpgradeMaterializedLazySlotsInRange(heap, index, clampedCount);
    }
}

void ScarlettDescriptorBridge::Unregister(Heap* heap)
{
    std::unique_lock lock(mutex_);
    if (heap && heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        heap->visible_ && heap->NativeVisibleHeap() != nullptr) {
        UnregisterVisibleViewHeap(heap->NativeVisibleHeap());
    }
    if (heap && heap->shaderVisibleDirtyCounter_ != nullptr) {
        const uint64_t remaining =
            heap->directVisiblePendingRawDirtyCount_.exchange(0ull, std::memory_order_acq_rel);
        if (remaining != 0ull) {
            heap->shaderVisibleDirtyCounter_->fetch_sub(remaining, std::memory_order_release);
        }
        heap->shaderVisibleDirtyCounter_ = nullptr;
        heap->visibleWorkEpochs_->directVisiblePendingRawEpoch_.fetch_add(1ull, std::memory_order_release);
        heap->visibleWorkEpochs_->bindlessDirectBufferEpoch_.fetch_add(1ull, std::memory_order_release);
    }
    if (heap && heap->shaderVisibleDeferredTexCounter_ != nullptr) {
        const uint64_t remainingDef =
            heap->deferredTexPendingCount_.exchange(0ull, std::memory_order_acq_rel);
        if (remainingDef != 0ull) {
            heap->shaderVisibleDeferredTexCounter_->fetch_sub(remainingDef, std::memory_order_release);
        }
        heap->shaderVisibleDeferredTexCounter_ = nullptr;
    }
    if (heap && heap->bridgeUavShadowCounter_ != nullptr) {
        std::unique_lock heapLock(heap->heapMutex_);
        const uint32_t remainingShadows = heap->uavShadowCount_.exchange(0u, std::memory_order_acq_rel);
        if (remainingShadows != 0u) {
            heap->bridgeUavShadowCounter_->fetch_sub(
                static_cast<int64_t>(remainingShadows), std::memory_order_release);
        }
        heap->bridgeUavShadowCounter_ = nullptr;
    }
    if (heap && heap->viewStripes_) {
        for (UINT s = 0u; s < kNativeViewStripeCount; ++s) {
            auto& stripe = heap->viewStripes_[s];
            std::lock_guard viewLock(stripe.mutex);
            for (const auto& kv : stripe.views) {
                if (kv.second) {
                    UnindexNativeViewLocked(heap, kv.first, *kv.second);
                }
            }
        }
    }
    std::erase(heaps_, heap);
    if (heap && ValidType(heap->type_)) {
        std::erase(heapsByType_[static_cast<size_t>(heap->type_)], heap);
    }
    descriptor_bridge_detail::NoteHeapChanged();
}

auto ScarlettDescriptorBridge::FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T handle, UINT count) const -> Span
{
    if (!ValidType(type)) {
        return {};
    }
    struct TlCpuHeapCacheEntry {
        const ScarlettDescriptorBridge* owner = nullptr;
        uint64_t generation = 0ull;
        D3D12_DESCRIPTOR_HEAP_TYPE type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        Heap* heap = nullptr;
    };
    static constexpr size_t kTlCpuHeapCacheSize = 4u;
    static thread_local std::array<TlCpuHeapCacheEntry, kTlCpuHeapCacheSize> tlCache{};
    const uint64_t gen = descriptor_bridge_detail::HeapGeneration();
    for (size_t i = 0u; i < kTlCpuHeapCacheSize; ++i) {
        const auto& entry = tlCache[i];
        if (entry.generation == gen && entry.owner == this && entry.type == type && entry.heap != nullptr) {
            for (const auto& range : entry.heap->cpuRanges_) {
                UINT index = 0;
                if (range.Index(handle, count, index)) {
                    Heap* hitHeap = entry.heap;
                    if (i > 0u) {
                        const TlCpuHeapCacheEntry promoted = entry;
                        for (size_t j = i; j > 0u; --j) {
                            tlCache[j] = tlCache[j - 1u];
                        }
                        tlCache[0] = promoted;
                    }
                    return {hitHeap, index, count};
                }
            }
        }
    }
    for (Heap* heap : heapsByType_[static_cast<size_t>(type)]) {
        for (const auto& range : heap->cpuRanges_) {
            UINT index = 0;
            if (range.Index(handle, count, index)) {
                for (size_t j = kTlCpuHeapCacheSize - 1u; j > 0u; --j) {
                    tlCache[j] = tlCache[j - 1u];
                }
                tlCache[0] = TlCpuHeapCacheEntry{this, gen, type, heap};
                return {heap, index, count};
            }
        }
    }
    return {};
}

bool ScarlettDescriptorBridge::FindRanges(D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* starts,
                const UINT* sizes, std::vector<Span>& spans, UINT64& total) const
{
    for (UINT i = 0; i < count; ++i) {
        const UINT size = sizes ? sizes[i] : 1;
        if (size) {
            const Span span = FindCpu(type, starts[i].ptr, size);
            if (!span.heap) {
                return false;
            }
            spans.push_back(span);
            total += size;
        }
    }
    return true;
}

bool ScarlettDescriptorBridge::Accessible(UINT64 address, UINT64 bytes, bool writable)
{
    while (bytes) {
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(reinterpret_cast<const void*>(static_cast<SIZE_T>(address)), &region, sizeof(region)) ||
            region.State != MEM_COMMIT || (region.Protect & PAGE_GUARD)) {
            return false;
        }
        const DWORD protection = region.Protect & 0xff;
        const bool canWrite = protection == PAGE_READWRITE || protection == PAGE_WRITECOPY ||
                              protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
        if (!canWrite && (writable || (protection != PAGE_READONLY && protection != PAGE_EXECUTE_READ))) {
            return false;
        }
        const UINT64 available = region.RegionSize - (address - reinterpret_cast<SIZE_T>(region.BaseAddress));
        if (available >= bytes) {
            return true;
        }
        bytes -= available;
        address += available;
    }
    return true;
}

bool ScarlettDescriptorBridge::CanMirror(const Span& span, bool requirePreProbe) noexcept
{
    const Heap& heap = *span.heap;
    if (!heap.mirrorXboxCpu_) {
        return true;
    }
    const UINT64 bytes64 = UINT64{heap.cpuRanges_[0].increment} * span.count;
    if (bytes64 > (std::numeric_limits<SIZE_T>::max)()) {
        return false;
    }
    const SIZE_T bytes = static_cast<SIZE_T>(bytes64);
    const UINT64 destAddr = heap.cpuRanges_[0].At(span.index);
    // Skip redundant volatile read-modify-write SehProbeWritable on single-slot writes
    // when CreateHeap already validated the heap's mirror range and the slot does not
    // straddle a 4 KiB page boundary; Publish()'s SehCopyMemory catches revoked page rights.
    if (!requirePreProbe && heap.mirrorRangeValidated_ && span.count == 1u &&
        ((destAddr & 4095ull) + bytes <= 4096ull)) {
        return true;
    }
    if (!descriptor_bridge_detail::SehProbeWritable(destAddr, bytes)) {
        return false;
    }
    if (!heap.mirrorRangeValidated_ &&
        !descriptor_bridge_detail::SehProbeReadable(heap.CpuAt(span.index).ptr, bytes)) {
        return false;
    }
    return true;
}

void ScarlettDescriptorBridge::ClearNativeViewSlot(Heap& heap, UINT index) const
{
    const uint8_t slotState = heap.initialized_[index].load(std::memory_order_acquire);
    if (!heap.nullDescriptor_.ptr ||
        (slotState != Heap::kSlotStateNative && slotState != Heap::kSlotStateLazyPlaceholder)) {
        return;
    }
    if (index < heap.DirectVisibleCount()) {
        device_->CopyDescriptorsSimple(1u, {static_cast<SIZE_T>(heap.cpuRanges_[2].At(index))},
                                       heap.nullDescriptor_, heap.type_);
        if (heap.HasRawTwinSlot(index)) {
            CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(index));
        }
    }
    device_->CopyDescriptorsSimple(1u, heap.CpuAt(index), heap.nullDescriptor_, heap.type_);
    if (heap.HasRawTwinStaging()) {
        CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(index));
    }
}

void ScarlettDescriptorBridge::ClearInitialized(const Span& span) const
{
    if (span.heap) {
        ClearPendingRawRange(*span.heap, span.index, span.count);
        const bool isSampler = (span.heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        const bool zeroMirror =
            cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
            span.heap->mirrorXboxCpu_ &&
            (span.heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || isSampler) &&
            span.heap->cpuRanges_[0].increment > 0u;
        {
            std::unique_lock<std::mutex> samplerLock;
            if (isSampler) {
                samplerLock = std::unique_lock<std::mutex>(samplerSyncMutex_);
            }
            if (zeroMirror) {
                const UINT64 bytes64 = UINT64{span.heap->cpuRanges_[0].increment} * span.count;
                if (bytes64 <= (std::numeric_limits<SIZE_T>::max)()) {
                    void* aliasDst = reinterpret_cast<void*>(
                        static_cast<SIZE_T>(span.heap->cpuRanges_[0].At(span.index)));
                    (void)descriptor_bridge_detail::SehZeroMemory(aliasDst, static_cast<SIZE_T>(bytes64));
                }
            }
            for (UINT i = 0; i < span.count; ++i) {
                const UINT index = span.index + i;
                if (span.heap->viewStripes_) {
                    std::shared_ptr<const NativeView> removedView;
                    {
                        std::lock_guard viewLock(span.heap->ViewStripe(index).mutex);
                        ClearNativeViewSlot(*span.heap, index);
                        removedView = ResetNativeViewLocked(*span.heap, index);
                        span.heap->SetEncodedStride(index, 0u);
                        span.heap->StoreLastSyncedTokenSig(index, 0ull);
                    }
                    removedView.reset();
                } else {
                    ClearNativeViewSlot(*span.heap, index);
                    span.heap->StoreLastSyncedTokenSig(index, 0ull);
                }
                span.heap->ClearDirectCbvSlotBound(index);
                span.heap->ClearDeferredTexPending(index);
                span.heap->initialized_[index].store(0u, std::memory_order_release);
                span.heap->InvalidateWriteMemo(index);
            }
        }
        const bool hasClear = !span.heap->clearViews_.empty();
        const bool hasMeta = span.heap->HasAnyMetaBitInRange(span.index, span.count);
        if (hasClear || hasMeta) {
            std::unique_lock heapLock(span.heap->heapMutex_);
            if (hasClear) {
                std::fill_n(span.heap->clearViews_.begin() + span.index, span.count, ClearMetadata{});
            }
            if (hasMeta) {
                bool erasedShadow = false;
                bool erasedLazyUav = false;
                bool erasedLazySrv = false;
                for (UINT i = 0; i < span.count; ++i) {
                    const UINT slotIdx = span.index + i;
                    if (!span.heap->HasMetaBit(slotIdx)) {
                        continue;
                    }
                    if (!span.heap->uavShadowSlots_.empty() &&
                        span.heap->EraseUavShadowLocked(slotIdx)) {
                        erasedShadow = true;
                    }
                    if (!span.heap->lazyUavSlots_.empty() &&
                        span.heap->lazyUavSlots_.erase(slotIdx) != 0u) {
                        erasedLazyUav = true;
                    }
                    if (!span.heap->lazySrvSlots_.empty() &&
                        span.heap->lazySrvSlots_.erase(slotIdx) != 0u) {
                        erasedLazySrv = true;
                    }
                    span.heap->ClearMetaBit(slotIdx);
                }
                if (erasedShadow) {
                    span.heap->SyncUavShadowCountLocked();
                }
                if (erasedLazyUav) {
                    span.heap->lazyUavCount_.store(
                        static_cast<uint32_t>(span.heap->lazyUavSlots_.size()), std::memory_order_release);
                }
                if (erasedLazySrv) {
                    span.heap->lazySrvCount_.store(
                        static_cast<uint32_t>(span.heap->lazySrvSlots_.size()), std::memory_order_release);
                }
            }
        }
    }
}

void ScarlettDescriptorBridge::InitializeEmptyDesktopSlot(Heap& heap, UINT index) const
{
    const D3D12_CPU_DESCRIPTOR_HANDLE stagingSlot = heap.CpuAt(index);
    if (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        device_->CreateConstantBufferView(nullptr, stagingSlot);
    } else if (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
        const auto defaultSampler = DefaultSampler();
        device_->CreateSampler(&defaultSampler, stagingSlot);
    }
    if (index < heap.DirectVisibleCount()) {
        const auto visibleSlot = static_cast<SIZE_T>(heap.cpuRanges_[2].At(index));
        device_->CopyDescriptorsSimple(1u, {visibleSlot}, stagingSlot, heap.type_);
        if (heap.HasRawTwinSlot(index)) {
            CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(index));
        }
    }
    if (heap.HasRawTwinStaging()) {
        CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(index));
    }
}

bool ScarlettDescriptorBridge::WriteFallbackSlot(Heap& destHeap, UINT destIndex, UINT64 rawSourceAddr, UINT rawStride) const
{
    ClearInitialized({&destHeap, destIndex, 1u});
    InitializeEmptyDesktopSlot(destHeap, destIndex);
    if (destHeap.mirrorXboxCpu_) {
        const auto& alias = destHeap.cpuRanges_[0];
        auto* aliasSlot = reinterpret_cast<void*>(static_cast<SIZE_T>(alias.At(destIndex)));
        if (rawSourceAddr) {
            const UINT copyBytes = (std::min)(rawStride, alias.increment);
            if (!descriptor_bridge_detail::SehMoveMemory(
                    aliasSlot, reinterpret_cast<const void*>(static_cast<SIZE_T>(rawSourceAddr)), copyBytes)) {
                return false;
            }
        } else {
            if (!descriptor_bridge_detail::SehZeroMemory(aliasSlot, alias.increment)) {
                return false;
            }
        }
    }
    destHeap.initialized_[destIndex].store(Heap::kSlotStateNative, std::memory_order_release);
    return true;
}

HRESULT ScarlettDescriptorBridge::CopySimple(UINT count, SIZE_T dest, SIZE_T source, D3D12_DESCRIPTOR_HEAP_TYPE type,
                   bool privateCopy, bool allowRawMirrorCopy)
{
    if (!ValidType(type)) {
        return E_INVALIDARG;
    }
    if (!count) {
        return S_OK;
    }
    BridgeSharedLockGuard lock(*this);
    const Span to = FindCpu(type, dest, count);
    const Span from = FindCpu(type, source, count);
    if (!to.heap || !from.heap || Overlaps(to, from) || to.heap->nodeMask_ != from.heap->nodeMask_) {
        return E_INVALIDARG;
    }
    const bool allInitialized = Initialized(*from.heap, from.index, from.count);
    if (!allInitialized) {
        const bool canFallback = allowRawMirrorCopy &&
            (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        if (!canFallback) {
            if (privateCopy) {
                ClearInitialized(to);
            }
            return E_NOTIMPL;
        }
        if (!CanMirror(to)) {
            return E_ACCESSDENIED;
        }
        const auto& sourceAlias = from.heap->cpuRanges_[0];
        for (UINT i = 0; i < count; ++i) {
            const UINT sourceIndex = from.index + i;
            const UINT destIndex = to.index + i;
            if (from.heap->initialized_[sourceIndex].load(std::memory_order_acquire) != 0u) {
                if (!Copy(Span{to.heap, destIndex, 1u}, Span{from.heap, sourceIndex, 1u})) {
                    return E_ACCESSDENIED;
                }
            } else {
                const UINT64 rawAddress = from.heap->mirrorXboxCpu_ ? sourceAlias.At(sourceIndex) : 0u;
                const bool rawReadable = rawAddress &&
                    descriptor_bridge_detail::SehProbeReadable(rawAddress, sourceAlias.increment);
                if (!WriteFallbackSlot(*to.heap, destIndex, rawReadable ? rawAddress : 0u, sourceAlias.increment)) {
                    return E_ACCESSDENIED;
                }
            }
        }
        return S_OK;
    }
    if (!CanMirror(to)) {
        return E_ACCESSDENIED;
    }
    if (!Copy(to, from)) {
        return E_ACCESSDENIED;
    }
    return S_OK;
}

void ScarlettDescriptorBridge::CopyHeapMetadata(const Span& dest, const Span& source)
{
    const bool copyClear = !dest.heap->clearViews_.empty();
    const bool srcHasMeta = source.heap->HasAnyMetaBitInRange(source.index, source.count);
    const bool dstHasMeta = dest.heap->HasAnyMetaBitInRange(dest.index, dest.count);
    if (!copyClear && !srcHasMeta && !dstHasMeta) {
        return;
    }
    auto doCopy = [&]() {
        if (copyClear) {
            std::copy_n(source.heap->clearViews_.begin() + source.index, source.count,
                        dest.heap->clearViews_.begin() + dest.index);
        }
        if (srcHasMeta || dstHasMeta) {
            const bool checkUav =
                !source.heap->uavShadowSlots_.empty() || !dest.heap->uavShadowSlots_.empty();
            const bool checkLazyUav =
                !source.heap->lazyUavSlots_.empty() || !dest.heap->lazyUavSlots_.empty();
            const bool checkLazySrv =
                !source.heap->lazySrvSlots_.empty() || !dest.heap->lazySrvSlots_.empty();
            bool uavModified = false;
            bool lazyUavModified = false;
            bool lazySrvModified = false;
            for (UINT i = 0; i < dest.count; ++i) {
                const UINT srcIdx = source.index + i;
                const UINT dstIdx = dest.index + i;
                const bool sBit = source.heap->HasMetaBit(srcIdx);
                const bool dBit = dest.heap->HasMetaBit(dstIdx);
                if (!sBit && !dBit) {
                    continue;
                }
                bool dstNowHasMeta = false;
                if (checkUav) {
                    const auto it = sBit ? source.heap->uavShadowSlots_.find(srcIdx)
                                         : source.heap->uavShadowSlots_.end();
                    if (it != source.heap->uavShadowSlots_.end()) {
                        auto value = it->second;
                        dest.heap->SetUavShadowLocked(dstIdx, std::move(value));
                        dstNowHasMeta = true;
                        uavModified = true;
                    } else if (dBit && !dest.heap->uavShadowSlots_.empty()) {
                        if (dest.heap->EraseUavShadowLocked(dstIdx)) {
                            uavModified = true;
                        }
                    }
                }
                if (checkLazyUav) {
                    const auto it = sBit ? source.heap->lazyUavSlots_.find(srcIdx)
                                         : source.heap->lazyUavSlots_.end();
                    if (it != source.heap->lazyUavSlots_.end()) {
                        auto value = it->second;
                        dest.heap->lazyUavSlots_[dstIdx] = std::move(value);
                        dstNowHasMeta = true;
                        lazyUavModified = true;
                    } else if (dBit && !dest.heap->lazyUavSlots_.empty()) {
                        if (dest.heap->lazyUavSlots_.erase(dstIdx) != 0u) {
                            lazyUavModified = true;
                        }
                    }
                }
                if (checkLazySrv) {
                    const auto it = sBit ? source.heap->lazySrvSlots_.find(srcIdx)
                                         : source.heap->lazySrvSlots_.end();
                    if (it != source.heap->lazySrvSlots_.end()) {
                        auto value = it->second;
                        dest.heap->lazySrvSlots_[dstIdx] = std::move(value);
                        dstNowHasMeta = true;
                        lazySrvModified = true;
                    } else if (dBit && !dest.heap->lazySrvSlots_.empty()) {
                        if (dest.heap->lazySrvSlots_.erase(dstIdx) != 0u) {
                            lazySrvModified = true;
                        }
                    }
                }
                if (dstNowHasMeta) {
                    dest.heap->SetMetaBit(dstIdx);
                } else if (dBit) {
                    dest.heap->ClearMetaBit(dstIdx);
                }
            }
            if (uavModified) {
                dest.heap->SyncUavShadowCountLocked();
            }
            if (lazyUavModified) {
                dest.heap->lazyUavCount_.store(
                    static_cast<uint32_t>(dest.heap->lazyUavSlots_.size()), std::memory_order_release);
            }
            if (lazySrvModified) {
                dest.heap->lazySrvCount_.store(
                    static_cast<uint32_t>(dest.heap->lazySrvSlots_.size()), std::memory_order_release);
            }
        }
    };
    if (dest.heap == source.heap) {
        std::unique_lock lock(dest.heap->heapMutex_);
        doCopy();
    } else {
        Heap* first = (dest.heap < source.heap) ? dest.heap : source.heap;
        Heap* second = (dest.heap < source.heap) ? source.heap : dest.heap;
        std::unique_lock lockFirst(first->heapMutex_);
        std::unique_lock lockSecond(second->heapMutex_);
        doCopy();
    }
}

bool ScarlettDescriptorBridge::Copy(const Span& dest, const Span& source)
{
    MaterializeRange(*source.heap, source.index, source.count);
    ClearPendingRawRange(*dest.heap, dest.index, dest.count);
    const bool isSampler = (dest.heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    const bool preserveMirrorTokens =
        cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
        (dest.heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || isSampler) &&
        dest.heap->mirrorXboxCpu_ &&
        source.heap->mirrorXboxCpu_ &&
        dest.heap->cpuRanges_[0].increment == source.heap->cpuRanges_[0].increment;
    {
        std::unique_lock<std::mutex> samplerLock;
        if (isSampler) {
            samplerLock = std::unique_lock<std::mutex>(samplerSyncMutex_);
            if (preserveMirrorTokens && dest.index < dest.heap->DirectVisibleCount()) {
                (void)dest.heap->EnsureLastSyncedTokenSigs();
            }
        }
        device_->CopyDescriptorsSimple(dest.count, dest.heap->CpuAt(dest.index),
                                       source.heap->CpuAt(source.index), dest.heap->type_);
        if (dest.heap->HasRawTwinStaging()) {
            if (source.heap->HasRawTwinStaging()) {
                device_->CopyDescriptorsSimple(
                    dest.count, dest.heap->RawTwinStagingCpuAt(dest.index),
                    source.heap->RawTwinStagingCpuAt(source.index), dest.heap->type_);
            } else {
                CopyNullRawTwinRange(*dest.heap, dest.heap->RawTwinStagingCpuAt(dest.index), dest.count);
            }
        }
        const void* rawSrc = preserveMirrorTokens
            ? reinterpret_cast<const void*>(static_cast<SIZE_T>(source.heap->cpuRanges_[0].At(source.index)))
            : nullptr;
        if (!Publish(dest, nullptr, false, rawSrc, preserveMirrorTokens && source.heap->mirrorRangeValidated_)) {
            return false;
        }
    }
    if (dest.heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        for (UINT i = 0u; i < dest.count; ++i) {
            dest.heap->InvalidateWriteMemo(dest.index + i);
        }
    }
    CopyHeapMetadata(dest, source);
    CopyViewMetadata(dest, source);
    return true;
}

HRESULT ScarlettDescriptorBridge::WriteUavWithShadow(D3D12_CPU_DESCRIPTOR_HANDLE dest, UavShadowEntry shadowEntry,
                           ID3D12Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                           UINT encodedStrideOverride)
{
    BridgeSharedLockGuard lock(*this);
    const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
    if (!span.heap) {
        return E_INVALIDARG;
    }
    if (!CanMirror(span)) {
        return E_ACCESSDENIED;
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = span.heap->CpuAt(span.index);
    std::lock_guard viewLock(span.heap->ViewStripe(span.index).mutex);
    ClearPendingRawSlot(*span.heap, span.index);
    span.heap->InvalidateWriteMemo(span.index);
    (void)ResetNativeViewLocked(*span.heap, span.index);
    const UINT encodedStride = (encodedStrideOverride != 0u) ? encodedStrideOverride : ViewStride(desc);
    span.heap->SetEncodedStride(span.index, encodedStride);
    device_->CreateUnorderedAccessView(shadowEntry.shadowResource.Get(), counter, desc, nativeSlot);
    if (span.heap->HasRawTwinStaging()) {
        WriteRawTwinUavToHandles(
            *span.heap, shadowEntry.shadowResource.Get(), desc,
            span.heap->RawTwinStagingCpuAt(span.index), {});
    }
    if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && span.heap->mirrorXboxCpu_) {
        CpuMirrorToken mirrorTok{};
        const bool hasTok = InternUavMirrorToken(
            shadowEntry.shadowResource.Get(), counter, desc, encodedStride, mirrorTok, &shadowEntry);
        if (!Publish(span, hasTok ? &mirrorTok : nullptr, !hasTok)) {
            return E_ACCESSDENIED;
        }
    } else {
        if (!Publish(span)) {
            return E_ACCESSDENIED;
        }
    }
    {
        std::unique_lock heapLock(span.heap->heapMutex_);
        span.heap->SetUavShadowLocked(span.index, std::move(shadowEntry));
        if (!span.heap->lazyUavSlots_.empty()) {
            if (span.heap->lazyUavSlots_.erase(span.index) != 0u) {
                span.heap->lazyUavCount_.store(
                    static_cast<uint32_t>(span.heap->lazyUavSlots_.size()), std::memory_order_release);
            }
        }
        if (!span.heap->lazySrvSlots_.empty()) {
            if (span.heap->lazySrvSlots_.erase(span.index) != 0u) {
                span.heap->lazySrvCount_.store(
                    static_cast<uint32_t>(span.heap->lazySrvSlots_.size()), std::memory_order_release);
            }
        }
        span.heap->SetMetaBit(span.index);
    }
    return S_OK;
}

} // namespace pc_compat
