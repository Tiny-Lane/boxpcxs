#pragma once

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "../scarlett_vram_budget.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

namespace pc_compat::pool_core {

// Single authoritative DLL-teardown probe so static pools never invoke
// D3D12 Release()/Unmap() under the Windows loader lock during process exit.
inline bool IsProcessShuttingDown() noexcept
{
    using RtlDllShutdownInProgressFn = BOOLEAN(NTAPI*)();
    static const RtlDllShutdownInProgressFn s_fn = []() noexcept -> RtlDllShutdownInProgressFn {
        const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        return ntdll ? reinterpret_cast<RtlDllShutdownInProgressFn>(
                           ::GetProcAddress(ntdll, "RtlDllShutdownInProgress"))
                     : nullptr;
    }();
    return s_fn != nullptr && s_fn() != FALSE;
}

// Single authoritative COM sole-ownership check (refcount == 1).
// Supplements ScarlettCommandSubmission's fence-retired keepAlive ownership
// contract: an object retained by in-flight recordings or queue submissions
// has refcount > 1 and is never eligible for reuse until its fence retires.
inline bool IsComExclusivelyOwned(IUnknown* object) noexcept
{
    if (!object) {
        return false;
    }
    const ULONG refsAfterAdd = object->AddRef();
    object->Release();
    return refsAfterAdd == 2u;
}

inline void SafeUnmapIfSoleOwner(ID3D12Resource* resource, void* mapped) noexcept
{
    if (!resource || !mapped || IsProcessShuttingDown()) {
        return;
    }
    if (IsComExclusivelyOwned(resource)) {
        constexpr D3D12_RANGE kEmptyRange{0u, 0u};
        resource->Unmap(0u, &kEmptyRange);
    }
}

template <typename T>
inline void SafeReleaseComOnTeardown(Microsoft::WRL::ComPtr<T>& ptr) noexcept
{
    if (!ptr) {
        return;
    }
    if (IsProcessShuttingDown()) {
        static_cast<void>(ptr.Detach());
    } else {
        ptr.Reset();
    }
}

// Lightweight COM lease token placed into ScarlettCommandSubmission keepAlive
// vectors alongside pooled command allocators, command lists, and buffers.
// Unlike probing driver-internal COM refcounts on D3D12 objects (where a closed
// CommandList may hold an internal ref on its CommandAllocator), this token's
// refcount drops to 1 if and only if every caller and fence-backed keepAlive
// submission referencing it has retired. Optional explicit fence attachment
// adds an independent GPU fence completion check on top of keepAlive ownership.
class ResourcePoolLeaseToken final : public IUnknown {
public:
    ResourcePoolLeaseToken() noexcept = default;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) noexcept override
    {
        if (!ppvObject) {
            return E_POINTER;
        }
        if (IsEqualIID(riid, IID_IUnknown)) {
            *ppvObject = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG remaining = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (remaining == 0u) {
            delete this;
        }
        return remaining;
    }

    [[nodiscard]] ULONG RefCount() const noexcept
    {
        return refs_.load(std::memory_order_acquire);
    }

    void AttachFence(ID3D12Fence* fence, UINT64 value) noexcept
    {
        std::lock_guard<std::mutex> lock(fenceMutex_);
        fence_ = fence;
        fenceValue_ = (fence != nullptr) ? value : 0ull;
    }

    void ClearFence() noexcept
    {
        std::lock_guard<std::mutex> lock(fenceMutex_);
        fence_.Reset();
        fenceValue_ = 0ull;
    }

    [[nodiscard]] bool IsFenceCompleted() const noexcept
    {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        UINT64 target = 0ull;
        {
            std::lock_guard<std::mutex> lock(fenceMutex_);
            fence = fence_;
            target = fenceValue_;
        }
        if (!fence || target == 0ull) {
            return true;
        }
        const UINT64 completed = fence->GetCompletedValue();
        return completed != UINT64_MAX && completed >= target;
    }

    // Idle means the pool holds the sole reference AND any explicit GPU fence has completed.
    [[nodiscard]] bool IsIdle() const noexcept
    {
        return RefCount() == 1u && IsFenceCompleted();
    }

    void MarkClosed(bool closed) noexcept
    {
        closed_.store(closed, std::memory_order_release);
    }

    [[nodiscard]] bool IsClosed() const noexcept
    {
        return closed_.load(std::memory_order_acquire);
    }

private:
    ~ResourcePoolLeaseToken() noexcept
    {
        if (IsProcessShuttingDown()) {
            static_cast<void>(fence_.Detach());
        }
    }

    std::atomic<ULONG> refs_{1u};
    std::atomic<bool> closed_{true};
    mutable std::mutex fenceMutex_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    UINT64 fenceValue_ = 0ull;
};

enum class PoolBudgetKind : uint8_t {
    None = 0u,
    Staging = 1u,
    PooledGpuUpload = 2u,
    Internal = 3u,
};

struct PoolBudgetPolicy {
    size_t maxEntries = 16u;
    UINT64 maxTotalBytes = 16ull * 1024ull * 1024ull;
    UINT64 maxEntryBytes = 8ull * 1024ull * 1024ull;
    UINT64 bucketAlignBytes = 64ull * 1024ull;
    UINT64 maxReuseMultiplier = 2u;
    PoolBudgetKind budgetKind = PoolBudgetKind::None;
};

struct PoolMetrics {
    UINT64 liveEntries = 0ull;
    UINT64 liveBytes = 0ull;
    UINT64 hits = 0ull;
    UINT64 misses = 0ull;
    UINT64 allocations = 0ull;
    UINT64 evictions = 0ull;
    UINT64 trims = 0ull;
};

inline void RecordBudgetAlloc(
    PoolBudgetKind kind,
    UINT64 bytes,
    std::weak_ptr<ScarlettVramBudget>& outBudgetWeak,
    bool& outAccounted) noexcept
{
    outAccounted = false;
    outBudgetWeak.reset();
    if (kind == PoolBudgetKind::None || bytes == 0ull) {
        return;
    }
    const auto budget = ScarlettVramBudget::GetPrimaryInstance();
    if (!budget) {
        return;
    }
    switch (kind) {
    case PoolBudgetKind::Staging:
        budget->RecordStagingAlloc(bytes);
        break;
    case PoolBudgetKind::PooledGpuUpload:
        budget->RecordPooledGpuUploadAlloc(bytes);
        break;
    case PoolBudgetKind::Internal:
        budget->RecordInternalL1Alloc(bytes);
        break;
    default:
        return;
    }
    outBudgetWeak = budget;
    outAccounted = true;
}

inline void RecordBudgetFree(
    PoolBudgetKind kind,
    UINT64 bytes,
    std::weak_ptr<ScarlettVramBudget>& budgetWeak,
    bool& accounted) noexcept
{
    if (!accounted || kind == PoolBudgetKind::None || bytes == 0ull) {
        accounted = false;
        budgetWeak.reset();
        return;
    }
    if (const auto budget = budgetWeak.lock()) {
        switch (kind) {
        case PoolBudgetKind::Staging:
            budget->RecordStagingFree(bytes);
            break;
        case PoolBudgetKind::PooledGpuUpload:
            budget->RecordPooledGpuUploadFree(bytes);
            break;
        case PoolBudgetKind::Internal:
            budget->RecordInternalL1Free(bytes);
            break;
        default:
            break;
        }
    }
    accounted = false;
    budgetWeak.reset();
}

// Unified best-fit buffer recycler for Upload (persistently mapped), Readback,
// and Default buffers. Reuses entries only when both the lease token and the
// underlying COM resource have no active external/in-flight holders.
class PooledBufferRecycler final {
public:
    struct Config {
        D3D12_HEAP_TYPE heapType = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_STATES initialState = D3D12_RESOURCE_STATE_GENERIC_READ;
        D3D12_RESOURCE_FLAGS resourceFlags = D3D12_RESOURCE_FLAG_NONE;
        bool persistentMap = false;
        PoolBudgetPolicy policy{};
    };

    struct AcquiredBuffer {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        Microsoft::WRL::ComPtr<ResourcePoolLeaseToken> lease;
        std::byte* mapped = nullptr;
        UINT64 capacityBytes = 0ull;
        bool pooled = false;
        bool reused = false;
    };

    explicit PooledBufferRecycler(const Config& config) noexcept
        : config_(config)
    {
    }

    ~PooledBufferRecycler() noexcept
    {
        Clear();
    }

    PooledBufferRecycler(const PooledBufferRecycler&) = delete;
    PooledBufferRecycler& operator=(const PooledBufferRecycler&) = delete;

    HRESULT Acquire(
        ID3D12Device* device,
        UINT64 minBytes,
        AcquiredBuffer& out) noexcept
    {
        out = {};
        if (!device || minBytes == 0ull) {
            return E_INVALIDARG;
        }
        const UINT64 align = (config_.policy.bucketAlignBytes > 256ull)
            ? config_.policy.bucketAlignBytes
            : 256ull;
        if (minBytes > UINT64_MAX - (align - 1ull)) {
            return E_INVALIDARG;
        }
        const UINT64 allocBytes = (minBytes + (align - 1ull)) & ~(align - 1ull);
        const UINT64 maxRatio = (config_.policy.maxReuseMultiplier >= 1u)
            ? config_.policy.maxReuseMultiplier
            : 2u;
        const UINT64 maxCap = (allocBytes <= UINT64_MAX / maxRatio)
            ? (allocBytes * maxRatio)
            : UINT64_MAX;

        if (allocBytes <= config_.policy.maxEntryBytes && config_.policy.maxEntries > 0u) {
            std::lock_guard<std::mutex> lock(mutex_);
            size_t bestIdx = entries_.size();
            UINT64 bestCap = UINT64_MAX;
            for (size_t i = 0u; i < entries_.size(); ++i) {
                const auto& e = entries_[i];
                if (!e.resource || !e.lease || e.deviceKey != device) {
                    continue;
                }
                if (e.capacityBytes < minBytes || e.capacityBytes > maxCap) {
                    continue;
                }
                if (e.lease->IsIdle() && IsComExclusivelyOwned(e.resource.Get())) {
                    if (e.capacityBytes < bestCap) {
                        bestCap = e.capacityBytes;
                        bestIdx = i;
                    }
                }
            }
            if (bestIdx < entries_.size()) {
                auto& chosen = entries_[bestIdx];
                chosen.lastUsedSeq = ++useSeq_;
                chosen.lease->ClearFence();
                out.resource = chosen.resource;
                out.lease = chosen.lease;
                out.mapped = chosen.mapped;
                out.capacityBytes = chosen.capacityBytes;
                out.pooled = true;
                out.reused = true;
                ++hits_;
                return S_OK;
            }
        }

        // Allocate outside lock so concurrent threads do not stall on D3D12 allocation.
        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = config_.heapType;
        heapProps.CreationNodeMask = 1u;
        heapProps.VisibleNodeMask = 1u;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Alignment = 0ull;
        desc.Width = allocBytes;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1u, 0u};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = config_.resourceFlags;

        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        HRESULT hr = device->CreateCommittedResource(
            &heapProps,
            D3D12_HEAP_FLAG_NONE,
            &desc,
            config_.initialState,
            nullptr,
            IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(hr) || !created) {
            return FAILED(hr) ? hr : E_OUTOFMEMORY;
        }

        std::byte* mappedPtr = nullptr;
        if (config_.persistentMap) {
            void* rawMapped = nullptr;
            constexpr D3D12_RANGE kNoRead{0u, 0u};
            hr = created->Map(0u, &kNoRead, &rawMapped);
            if (FAILED(hr) || !rawMapped) {
                return FAILED(hr) ? hr : E_FAIL;
            }
            mappedPtr = static_cast<std::byte*>(rawMapped);
        }

        Microsoft::WRL::ComPtr<ResourcePoolLeaseToken> lease;
        lease.Attach(new (std::nothrow) ResourcePoolLeaseToken());
        if (!lease) {
            if (mappedPtr) {
                constexpr D3D12_RANGE kEmptyRange{0u, 0u};
                created->Unmap(0u, &kEmptyRange);
            }
            return E_OUTOFMEMORY;
        }

        out.resource = created;
        out.lease = lease;
        out.mapped = mappedPtr;
        out.capacityBytes = allocBytes;
        out.reused = false;

        std::vector<Entry> evicted;
        const bool poolEligible =
            config_.policy.maxEntries > 0u &&
            allocBytes <= config_.policy.maxEntryBytes &&
            allocBytes <= config_.policy.maxTotalBytes;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++misses_;
            ++allocations_;
            if (poolEligible) {
                EvictIdleForHeadroomLocked(allocBytes, evicted);
                if (entries_.size() < config_.policy.maxEntries &&
                    totalBytes_ + allocBytes <= config_.policy.maxTotalBytes) {
                    Entry entry{};
                    entry.deviceKey = device;
                    entry.resource = std::move(created);
                    entry.lease = std::move(lease);
                    entry.mapped = mappedPtr;
                    entry.capacityBytes = allocBytes;
                    entry.lastUsedSeq = ++useSeq_;
                    entry.budgetKind = config_.policy.budgetKind;
                    RecordBudgetAlloc(
                        entry.budgetKind, entry.capacityBytes,
                        entry.budgetWeak, entry.accountedInBudget);
                    try {
                        entries_.push_back(std::move(entry));
                        totalBytes_ += allocBytes;
                        out.pooled = true;
                    } catch (...) {
                        RecordBudgetFree(
                            entry.budgetKind, entry.capacityBytes,
                            entry.budgetWeak, entry.accountedInBudget);
                    }
                }
            }
        }
        ReleaseEntriesOutsideLock(evicted);
        return S_OK;
    }

    // Evicts oldest idle entries until total pooled bytes <= targetBytes.
    // Returns total bytes freed. Active/in-flight entries are left intact.
    UINT64 TrimToBytes(UINT64 targetBytes) noexcept
    {
        std::vector<Entry> dropped;
        UINT64 freedBytes = 0ull;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (totalBytes_ <= targetBytes || entries_.empty()) {
                return 0ull;
            }
            while (totalBytes_ > targetBytes) {
                const size_t victimIdx = FindOldestIdleLocked();
                if (victimIdx == entries_.size()) {
                    break;
                }
                const UINT64 bytes = entries_[victimIdx].capacityBytes;
                totalBytes_ = (totalBytes_ >= bytes) ? (totalBytes_ - bytes) : 0ull;
                freedBytes += bytes;
                try {
                    dropped.push_back(std::move(entries_[victimIdx]));
                } catch (...) {
                    totalBytes_ += bytes;
                    freedBytes -= bytes;
                    break;
                }
                entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(victimIdx));
                ++evictions_;
            }
            if (freedBytes > 0ull) {
                ++trims_;
            }
        }
        ReleaseEntriesOutsideLock(dropped);
        return freedBytes;
    }

    void Clear() noexcept
    {
        std::vector<Entry> dropped;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            dropped.swap(entries_);
            totalBytes_ = 0ull;
        }
        ReleaseEntriesOutsideLock(dropped);
    }

    [[nodiscard]] PoolMetrics Metrics() const noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        PoolMetrics m{};
        m.liveEntries = entries_.size();
        m.liveBytes = totalBytes_;
        m.hits = hits_;
        m.misses = misses_;
        m.allocations = allocations_;
        m.evictions = evictions_;
        m.trims = trims_;
        return m;
    }

private:
    struct Entry {
        ID3D12Device* deviceKey = nullptr;
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        Microsoft::WRL::ComPtr<ResourcePoolLeaseToken> lease;
        std::byte* mapped = nullptr;
        UINT64 capacityBytes = 0ull;
        UINT64 lastUsedSeq = 0ull;
        PoolBudgetKind budgetKind = PoolBudgetKind::None;
        std::weak_ptr<ScarlettVramBudget> budgetWeak;
        bool accountedInBudget = false;
    };

    [[nodiscard]] size_t FindOldestIdleLocked() const noexcept
    {
        size_t bestIdx = entries_.size();
        UINT64 oldestSeq = UINT64_MAX;
        for (size_t i = 0u; i < entries_.size(); ++i) {
            const auto& e = entries_[i];
            if (!e.resource || !e.lease) {
                return i;
            }
            if (e.lease->IsIdle() && IsComExclusivelyOwned(e.resource.Get())) {
                if (e.lastUsedSeq < oldestSeq) {
                    oldestSeq = e.lastUsedSeq;
                    bestIdx = i;
                }
            }
        }
        return bestIdx;
    }

    void EvictIdleForHeadroomLocked(UINT64 incomingBytes, std::vector<Entry>& outEvicted) noexcept
    {
        while ((entries_.size() >= config_.policy.maxEntries ||
                totalBytes_ + incomingBytes > config_.policy.maxTotalBytes) &&
               !entries_.empty()) {
            const size_t victimIdx = FindOldestIdleLocked();
            if (victimIdx == entries_.size()) {
                break;
            }
            const UINT64 bytes = entries_[victimIdx].capacityBytes;
            totalBytes_ = (totalBytes_ >= bytes) ? (totalBytes_ - bytes) : 0ull;
            try {
                outEvicted.push_back(std::move(entries_[victimIdx]));
            } catch (...) {
                totalBytes_ += bytes;
                break;
            }
            entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(victimIdx));
            ++evictions_;
        }
    }

    static void ReleaseEntriesOutsideLock(std::vector<Entry>& entries) noexcept
    {
        const bool shuttingDown = IsProcessShuttingDown();
        for (auto& e : entries) {
            if (!shuttingDown) {
                SafeUnmapIfSoleOwner(e.resource.Get(), e.mapped);
                RecordBudgetFree(e.budgetKind, e.capacityBytes, e.budgetWeak, e.accountedInBudget);
                e.resource.Reset();
                e.lease.Reset();
            } else {
                static_cast<void>(e.resource.Detach());
                static_cast<void>(e.lease.Detach());
            }
            e.mapped = nullptr;
        }
        entries.clear();
    }

    Config config_{};
    mutable std::mutex mutex_;
    std::vector<Entry> entries_;
    UINT64 totalBytes_ = 0ull;
    UINT64 useSeq_ = 0ull;
    UINT64 hits_ = 0ull;
    UINT64 misses_ = 0ull;
    UINT64 allocations_ = 0ull;
    UINT64 evictions_ = 0ull;
    UINT64 trims_ = 0ull;
};

// Unified pool of paired (ID3D12CommandAllocator, ID3D12GraphicsCommandList)
// recorders keyed by (ID3D12Device*, D3D12_COMMAND_LIST_TYPE).
// Reuse is strictly gated by ResourcePoolLeaseToken::IsIdle() (both keepAlive
// refcount == 1 AND optional explicit fence completion) plus IsClosed() so an
// unclosed error-path command list is discarded rather than illegally Reset().
class CommandRecorderPool final {
public:
    explicit CommandRecorderPool(size_t maxRecorders = 16u) noexcept
        : maxRecorders_(maxRecorders)
    {
    }

    ~CommandRecorderPool() noexcept
    {
        Clear();
    }

    CommandRecorderPool(const CommandRecorderPool&) = delete;
    CommandRecorderPool& operator=(const CommandRecorderPool&) = delete;

    // Returns an open command list ready for recording plus its lease token.
    // Callers MUST store outLease in keepAlive/SubmissionUpload until GPU fence
    // retirement and call outLease->MarkClosed(true) immediately after Close().
    HRESULT Acquire(
        ID3D12Device* device,
        D3D12_COMMAND_LIST_TYPE type,
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator>& outAllocator,
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>& outList,
        Microsoft::WRL::ComPtr<ResourcePoolLeaseToken>& outLease,
        bool* outReused = nullptr) noexcept
    {
        outAllocator.Reset();
        outList.Reset();
        outLease.Reset();
        if (outReused) {
            *outReused = false;
        }
        if (!device) {
            return E_INVALIDARG;
        }

        // Step 1: Checkout a candidate idle recorder under lock (bumping lease refcount).
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> candAlloc;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> candList;
        Microsoft::WRL::ComPtr<ResourcePoolLeaseToken> candLease;
        std::vector<Entry> discardedPoisoned;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (size_t i = 0u; i < entries_.size();) {
                auto& e = entries_[i];
                if (!e.allocator || !e.list || !e.lease) {
                    entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
                    continue;
                }
                if (e.lease->IsIdle() && !e.lease->IsClosed()) {
                    // Previous recording failed before Close(); discard so Reset() is never called on an open list.
                    try {
                        discardedPoisoned.push_back(std::move(e));
                    } catch (...) {
                    }
                    entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
                    ++evictions_;
                    continue;
                }
                if (!candLease && e.deviceKey == device && e.type == type &&
                    e.lease->IsIdle() &&
                    IsComExclusivelyOwned(e.allocator.Get()) &&
                    IsComExclusivelyOwned(e.list.Get())) {
                    e.lastUsedSeq = ++useSeq_;
                    e.lease->ClearFence();
                    e.lease->MarkClosed(false);
                    candAlloc = e.allocator;
                    candList = e.list;
                    candLease = e.lease;
                }
                ++i;
            }
        }
        ReleaseEntriesOutsideLock(discardedPoisoned);

        // Step 2: Reset outside mutex; if Reset fails, remove poisoned slot and create fresh.
        if (candAlloc && candList && candLease) {
            HRESULT hr = candAlloc->Reset();
            if (SUCCEEDED(hr)) {
                hr = candList->Reset(candAlloc.Get(), nullptr);
            }
            if (SUCCEEDED(hr)) {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    ++hits_;
                }
                outAllocator = std::move(candAlloc);
                outList = std::move(candList);
                outLease = std::move(candLease);
                if (outReused) {
                    *outReused = true;
                }
                return S_OK;
            }
            std::vector<Entry> failedDrop;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (auto it = entries_.begin(); it != entries_.end(); ++it) {
                    if (it->lease.Get() == candLease.Get()) {
                        try {
                            failedDrop.push_back(std::move(*it));
                        } catch (...) {
                        }
                        entries_.erase(it);
                        ++evictions_;
                        break;
                    }
                }
            }
            candAlloc.Reset();
            candList.Reset();
            candLease.Reset();
            ReleaseEntriesOutsideLock(failedDrop);
        }

        // Step 3: Create fresh (allocator, list, lease) outside mutex.
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> freshAlloc;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> freshList;
        HRESULT hr = device->CreateCommandAllocator(type, IID_PPV_ARGS(freshAlloc.GetAddressOf()));
        if (SUCCEEDED(hr)) {
            hr = device->CreateCommandList(
                0u, type, freshAlloc.Get(), nullptr, IID_PPV_ARGS(freshList.GetAddressOf()));
        }
        if (FAILED(hr) || !freshAlloc || !freshList) {
            return FAILED(hr) ? hr : E_OUTOFMEMORY;
        }
        Microsoft::WRL::ComPtr<ResourcePoolLeaseToken> freshLease;
        freshLease.Attach(new (std::nothrow) ResourcePoolLeaseToken());
        if (!freshLease) {
            return E_OUTOFMEMORY;
        }
        freshLease->MarkClosed(false);

        outAllocator = freshAlloc;
        outList = freshList;
        outLease = freshLease;

        std::vector<Entry> evicted;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++misses_;
            ++allocations_;
            if (maxRecorders_ > 0u) {
                while (entries_.size() >= maxRecorders_) {
                    size_t victimIdx = entries_.size();
                    UINT64 oldestSeq = UINT64_MAX;
                    for (size_t i = 0u; i < entries_.size(); ++i) {
                        if (entries_[i].lease && entries_[i].lease->IsIdle() &&
                            IsComExclusivelyOwned(entries_[i].allocator.Get()) &&
                            IsComExclusivelyOwned(entries_[i].list.Get()) &&
                            entries_[i].lastUsedSeq < oldestSeq) {
                            oldestSeq = entries_[i].lastUsedSeq;
                            victimIdx = i;
                        }
                    }
                    if (victimIdx == entries_.size()) {
                        break;
                    }
                    try {
                        evicted.push_back(std::move(entries_[victimIdx]));
                    } catch (...) {
                        break;
                    }
                    entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(victimIdx));
                    ++evictions_;
                }
                if (entries_.size() < maxRecorders_) {
                    try {
                        entries_.push_back(Entry{
                            device, type, std::move(freshAlloc), std::move(freshList),
                            std::move(freshLease), ++useSeq_});
                    } catch (...) {
                    }
                }
            }
        }
        ReleaseEntriesOutsideLock(evicted);
        return S_OK;
    }

    size_t TrimIdle(size_t maxIdleKeep = 0u) noexcept
    {
        std::vector<Entry> dropped;
        size_t removed = 0u;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            size_t idleCount = 0u;
            for (const auto& e : entries_) {
                if (e.lease && e.lease->IsIdle() &&
                    IsComExclusivelyOwned(e.allocator.Get()) &&
                    IsComExclusivelyOwned(e.list.Get())) {
                    ++idleCount;
                }
            }
            while (idleCount > maxIdleKeep) {
                size_t victimIdx = entries_.size();
                UINT64 oldestSeq = UINT64_MAX;
                for (size_t i = 0u; i < entries_.size(); ++i) {
                    if (entries_[i].lease && entries_[i].lease->IsIdle() &&
                        IsComExclusivelyOwned(entries_[i].allocator.Get()) &&
                        IsComExclusivelyOwned(entries_[i].list.Get()) &&
                        entries_[i].lastUsedSeq < oldestSeq) {
                        oldestSeq = entries_[i].lastUsedSeq;
                        victimIdx = i;
                    }
                }
                if (victimIdx == entries_.size()) {
                    break;
                }
                try {
                    dropped.push_back(std::move(entries_[victimIdx]));
                } catch (...) {
                    break;
                }
                entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(victimIdx));
                --idleCount;
                ++removed;
                ++evictions_;
            }
            if (removed > 0u) {
                ++trims_;
            }
        }
        ReleaseEntriesOutsideLock(dropped);
        return removed;
    }

    void Clear() noexcept
    {
        std::vector<Entry> dropped;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            dropped.swap(entries_);
        }
        ReleaseEntriesOutsideLock(dropped);
    }

    [[nodiscard]] PoolMetrics Metrics() const noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        PoolMetrics m{};
        m.liveEntries = entries_.size();
        m.hits = hits_;
        m.misses = misses_;
        m.allocations = allocations_;
        m.evictions = evictions_;
        m.trims = trims_;
        return m;
    }

private:
    struct Entry {
        ID3D12Device* deviceKey = nullptr;
        D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        Microsoft::WRL::ComPtr<ResourcePoolLeaseToken> lease;
        UINT64 lastUsedSeq = 0ull;
    };

    static void ReleaseEntriesOutsideLock(std::vector<Entry>& entries) noexcept
    {
        const bool shuttingDown = IsProcessShuttingDown();
        for (auto& e : entries) {
            if (!shuttingDown) {
                e.list.Reset();
                e.allocator.Reset();
                e.lease.Reset();
            } else {
                static_cast<void>(e.list.Detach());
                static_cast<void>(e.allocator.Detach());
                static_cast<void>(e.lease.Detach());
            }
        }
        entries.clear();
    }

    size_t maxRecorders_ = 16u;
    mutable std::mutex mutex_;
    std::vector<Entry> entries_;
    UINT64 useSeq_ = 0ull;
    UINT64 hits_ = 0ull;
    UINT64 misses_ = 0ull;
    UINT64 allocations_ = 0ull;
    UINT64 evictions_ = 0ull;
    UINT64 trims_ = 0ull;
};

} // namespace pc_compat::pool_core
