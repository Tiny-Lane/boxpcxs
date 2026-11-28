#pragma once

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cwchar>
#include <vector>

namespace pc_compat::srv_backing {

inline constexpr UINT64 kDefaultTexReclaimDeferMs = 10000ull;
inline constexpr UINT64 kMinDescReuseAgeMs = 250ull;
inline constexpr UINT64 kDefaultMaxDeadPoolBytes = 256ull * 1024ull * 1024ull;
inline constexpr size_t kMaxDeadPoolEntries = 2048u;

inline UINT64 QueryTexReclaimDeferMs() noexcept
{
    static const UINT64 s_deferMs = []() noexcept -> UINT64 {
        wchar_t buf[32]{};
        const DWORD len = ::GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_TEX_RECLAIM_DEFER_MS",
            buf,
            static_cast<DWORD>(std::size(buf)));
        if (len > 0u && len < std::size(buf)) {
            wchar_t* end = nullptr;
            const unsigned long long parsed = std::wcstoull(buf, &end, 10);
            if (end && end != buf && *end == L'\0') {
                return (std::min)(static_cast<UINT64>(parsed), 60000ull);
            }
        }
        return kDefaultTexReclaimDeferMs;
    }();
    return s_deferMs;
}

struct DeferredReclaimStats {
    uint64_t pushed = 0ull;
    uint64_t revivedExact = 0ull;
    uint64_t revivedByDesc = 0ull;
    uint64_t reclaimedExpired = 0ull;
    uint64_t reclaimedPressure = 0ull;
    uint64_t liveDeadBytes = 0ull;
    uint64_t liveDeadCount = 0ull;
};

inline bool SameTextureNativeDesc(
    const D3D12_RESOURCE_DESC& a,
    const D3D12_RESOURCE_DESC& b) noexcept
{
    return a.Dimension == b.Dimension &&
           a.Width == b.Width &&
           a.Height == b.Height &&
           a.DepthOrArraySize == b.DepthOrArraySize &&
           a.MipLevels == b.MipLevels &&
           a.Format == b.Format &&
           a.SampleDesc.Count == b.SampleDesc.Count &&
           a.SampleDesc.Quality == b.SampleDesc.Quality &&
           a.Layout == b.Layout &&
           a.Flags == b.Flags;
}

// Deferred texture reclaim pool (~10s TTL) preventing slab thrashing when streaming
// textures are briefly evicted/freed and rapidly re-created. Under VRAM pressure
// (or explicit DrainRetiredResources / OOM / Clear), dead entries are reclaimed
// immediately so physical VRAM is returned without delay.
//
// Note: Expects UmaTextureLookupKey and UmaTextureCoherencyEntry to be defined
// before inclusion (included from srv_backing_uma_texture.h).
class DeferredTextureReclaimPool final {
public:
    struct DeadTextureEntry {
        const void* owner = nullptr;
        ID3D12Device* device = nullptr;
        UmaTextureLookupKey lookupKey{};
        D3D12_RESOURCE_DESC nativeDesc{};
        UINT allocatedBaseMip = 0u;
        UINT64 vramBytes = 0ull;
        UINT64 deadSinceMs = 0ull;
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        UmaTextureCoherencyEntry coherency{};
    };

    static DeferredTextureReclaimPool& Instance() noexcept
    {
        static auto* s_instance = new DeferredTextureReclaimPool();
        return *s_instance;
    }

    static UINT64 ComputeCapBytesForSrvBudget(UINT64 srvCapBytes) noexcept
    {
        if (srvCapBytes == 0ull) {
            return 0ull;
        }
        const UINT64 pct15 = (srvCapBytes / 20ull) * 3ull;
        return (std::min)(kDefaultMaxDeadPoolBytes, pct15);
    }

    void PushDead(
        DeadTextureEntry&& entry,
        UINT64 maxDeadPoolBytes,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& outDropped,
        UINT64& outDroppedTexBytes) noexcept
    {
        if (!entry.resource) {
            return;
        }
        const UINT64 deferMs = QueryTexReclaimDeferMs();
        if (deferMs == 0ull || maxDeadPoolBytes == 0ull || entry.vramBytes > maxDeadPoolBytes) {
            try {
                outDropped.push_back(std::move(entry.resource));
            } catch (...) {
                entry.resource.Reset();
            }
            outDroppedTexBytes += entry.vramBytes;
            return;
        }

        const UINT64 nowMs = ::GetTickCount64();
        entry.deadSinceMs = nowMs;

        AcquireSRWLockExclusive(&lock_);
        try {
            entries_.push_back(std::move(entry));
            liveDeadBytes_ += entries_.back().vramBytes;
            pushed_.fetch_add(1ull, std::memory_order_relaxed);
        } catch (...) {
            ReleaseSRWLockExclusive(&lock_);
            try {
                outDropped.push_back(std::move(entry.resource));
            } catch (...) {
                entry.resource.Reset();
            }
            outDroppedTexBytes += entry.vramBytes;
            return;
        }

        ReclaimLocked(nullptr, nowMs, deferMs, maxDeadPoolBytes, outDropped, outDroppedTexBytes);
        liveDeadBytesAtomic_.store(liveDeadBytes_, std::memory_order_relaxed);
        liveDeadCountAtomic_.store(entries_.size(), std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&lock_);
    }

    // Instant exact-key resurrection when the same streaming texture is requested again
    // before its 10s dead-pool TTL expires (zero D3D12 allocation, zero slab churn).
    bool TryReviveExact(
        const void* owner,
        const UmaTextureLookupKey& lookupKey,
        UINT desiredBaseMip,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outRes,
        UINT64& outVramBytes,
        UINT& outAllocatedBaseMip,
        UmaTextureCoherencyEntry& outCoherency) noexcept
    {
        outRes.Reset();
        outVramBytes = 0ull;
        outAllocatedBaseMip = 0u;
        if (!owner || liveDeadCountAtomic_.load(std::memory_order_relaxed) == 0ull) {
            return false;
        }
        AcquireSRWLockExclusive(&lock_);
        for (size_t i = entries_.size(); i-- > 0u;) {
            auto& e = entries_[i];
            if (e.owner == owner &&
                e.lookupKey == lookupKey &&
                e.allocatedBaseMip <= desiredBaseMip &&
                e.resource != nullptr) {
                outRes = std::move(e.resource);
                outVramBytes = e.vramBytes;
                outAllocatedBaseMip = e.allocatedBaseMip;
                outCoherency = e.coherency;
                liveDeadBytes_ = (liveDeadBytes_ >= e.vramBytes) ? (liveDeadBytes_ - e.vramBytes) : 0ull;
                entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
                liveDeadBytesAtomic_.store(liveDeadBytes_, std::memory_order_relaxed);
                liveDeadCountAtomic_.store(entries_.size(), std::memory_order_relaxed);
                ReleaseSRWLockExclusive(&lock_);
                revivedExact_.fetch_add(1ull, std::memory_order_relaxed);
                return true;
            }
        }
        ReleaseSRWLockExclusive(&lock_);
        return false;
    }

    // Shape-matched slab reuse for textures aged past kMinDescReuseAgeMs (250 ms) so
    // any prior GPU frames referencing the old resource have completed.
    bool TryReviveByNativeDesc(
        const void* owner,
        ID3D12Device* device,
        const D3D12_RESOURCE_DESC& nativeDesc,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outRes,
        UINT64& outVramBytes) noexcept
    {
        outRes.Reset();
        outVramBytes = 0ull;
        if (!owner || !device || liveDeadCountAtomic_.load(std::memory_order_relaxed) == 0ull) {
            return false;
        }
        const UINT64 nowMs = ::GetTickCount64();
        AcquireSRWLockExclusive(&lock_);
        for (size_t i = 0u; i < entries_.size(); ++i) {
            auto& e = entries_[i];
            if (e.owner == owner &&
                e.device == device &&
                e.resource != nullptr &&
                nowMs >= e.deadSinceMs &&
                (nowMs - e.deadSinceMs) >= kMinDescReuseAgeMs &&
                SameTextureNativeDesc(e.nativeDesc, nativeDesc)) {
                outRes = std::move(e.resource);
                outVramBytes = e.vramBytes;
                liveDeadBytes_ = (liveDeadBytes_ >= e.vramBytes) ? (liveDeadBytes_ - e.vramBytes) : 0ull;
                entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
                liveDeadBytesAtomic_.store(liveDeadBytes_, std::memory_order_relaxed);
                liveDeadCountAtomic_.store(entries_.size(), std::memory_order_relaxed);
                ReleaseSRWLockExclusive(&lock_);
                revivedByDesc_.fetch_add(1ull, std::memory_order_relaxed);
                return true;
            }
        }
        ReleaseSRWLockExclusive(&lock_);
        return false;
    }

    void ReclaimExpired(
        const void* owner,
        UINT64 maxBytesToKeep,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& outDropped,
        UINT64& outDroppedTexBytes) noexcept
    {
        if (liveDeadCountAtomic_.load(std::memory_order_relaxed) == 0ull) {
            return;
        }
        const UINT64 nowMs = ::GetTickCount64();
        const UINT64 deferMs = QueryTexReclaimDeferMs();
        AcquireSRWLockExclusive(&lock_);
        ReclaimLocked(owner, nowMs, deferMs, maxBytesToKeep, outDropped, outDroppedTexBytes);
        liveDeadBytesAtomic_.store(liveDeadBytes_, std::memory_order_relaxed);
        liveDeadCountAtomic_.store(entries_.size(), std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&lock_);
    }

    void DrainForOwner(
        const void* owner,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& outDropped,
        UINT64& outDroppedTexBytes) noexcept
    {
        if (!owner || liveDeadCountAtomic_.load(std::memory_order_relaxed) == 0ull) {
            return;
        }
        AcquireSRWLockExclusive(&lock_);
        size_t writeIdx = 0u;
        for (size_t i = 0u; i < entries_.size(); ++i) {
            auto& e = entries_[i];
            if (e.owner == owner) {
                liveDeadBytes_ = (liveDeadBytes_ >= e.vramBytes) ? (liveDeadBytes_ - e.vramBytes) : 0ull;
                outDroppedTexBytes += e.vramBytes;
                if (e.resource) {
                    try {
                        outDropped.push_back(std::move(e.resource));
                    } catch (...) {
                        e.resource.Reset();
                    }
                }
                reclaimedPressure_.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                if (writeIdx != i) {
                    entries_[writeIdx] = std::move(e);
                }
                ++writeIdx;
            }
        }
        entries_.resize(writeIdx);
        liveDeadBytesAtomic_.store(liveDeadBytes_, std::memory_order_relaxed);
        liveDeadCountAtomic_.store(entries_.size(), std::memory_order_relaxed);
        ReleaseSRWLockExclusive(&lock_);
    }

    UINT64 LiveDeadBytes() const noexcept
    {
        return liveDeadBytesAtomic_.load(std::memory_order_relaxed);
    }

    DeferredReclaimStats SnapshotStats() const noexcept
    {
        return DeferredReclaimStats{
            pushed_.load(std::memory_order_relaxed),
            revivedExact_.load(std::memory_order_relaxed),
            revivedByDesc_.load(std::memory_order_relaxed),
            reclaimedExpired_.load(std::memory_order_relaxed),
            reclaimedPressure_.load(std::memory_order_relaxed),
            liveDeadBytesAtomic_.load(std::memory_order_relaxed),
            liveDeadCountAtomic_.load(std::memory_order_relaxed),
        };
    }

private:
    DeferredTextureReclaimPool() noexcept = default;

    void ReclaimLocked(
        const void* ownerFilter,
        UINT64 nowMs,
        UINT64 deferMs,
        UINT64 maxBytesToKeep,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& outDropped,
        UINT64& outDroppedTexBytes) noexcept
    {
        // Pass 1: expire entries past TTL.
        size_t writeIdx = 0u;
        for (size_t i = 0u; i < entries_.size(); ++i) {
            auto& e = entries_[i];
            const bool matchOwner = (ownerFilter == nullptr || e.owner == ownerFilter);
            const bool expired = matchOwner && (nowMs >= e.deadSinceMs) && ((nowMs - e.deadSinceMs) >= deferMs);
            if (expired) {
                liveDeadBytes_ = (liveDeadBytes_ >= e.vramBytes) ? (liveDeadBytes_ - e.vramBytes) : 0ull;
                outDroppedTexBytes += e.vramBytes;
                if (e.resource) {
                    try {
                        outDropped.push_back(std::move(e.resource));
                    } catch (...) {
                        e.resource.Reset();
                    }
                }
                reclaimedExpired_.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                if (writeIdx != i) {
                    entries_[writeIdx] = std::move(e);
                }
                ++writeIdx;
            }
        }
        entries_.resize(writeIdx);

        // Pass 2: pressure eviction (oldest first) when dead pool exceeds budget or entry cap.
        size_t popPrefix = 0u;
        while (popPrefix < entries_.size() &&
               (liveDeadBytes_ > maxBytesToKeep || (entries_.size() - popPrefix) > kMaxDeadPoolEntries)) {
            auto& e = entries_[popPrefix];
            if (ownerFilter != nullptr && e.owner != ownerFilter) {
                break;
            }
            liveDeadBytes_ = (liveDeadBytes_ >= e.vramBytes) ? (liveDeadBytes_ - e.vramBytes) : 0ull;
            outDroppedTexBytes += e.vramBytes;
            if (e.resource) {
                try {
                    outDropped.push_back(std::move(e.resource));
                } catch (...) {
                    e.resource.Reset();
                }
            }
            reclaimedPressure_.fetch_add(1ull, std::memory_order_relaxed);
            ++popPrefix;
        }
        if (popPrefix > 0u) {
            entries_.erase(entries_.begin(), entries_.begin() + static_cast<std::ptrdiff_t>(popPrefix));
        }
    }

    SRWLOCK lock_ = SRWLOCK_INIT;
    std::vector<DeadTextureEntry> entries_;
    UINT64 liveDeadBytes_ = 0ull;
    std::atomic<UINT64> liveDeadBytesAtomic_{0ull};
    std::atomic<UINT64> liveDeadCountAtomic_{0ull};
    std::atomic<uint64_t> pushed_{0ull};
    std::atomic<uint64_t> revivedExact_{0ull};
    std::atomic<uint64_t> revivedByDesc_{0ull};
    std::atomic<uint64_t> reclaimedExpired_{0ull};
    std::atomic<uint64_t> reclaimedPressure_{0ull};
};

} // namespace pc_compat::srv_backing
