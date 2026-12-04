#pragma once

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "../../common/pc_compat_config.h"
#include "../memory/scarlett_resource_pool_core.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cwchar>
#include <list>
#include <vector>

namespace pc_compat::srv_backing {

inline constexpr UINT64 kDefaultTexReclaimDeferMs = 3000ull;
inline constexpr UINT64 kDefaultMaxDeadPoolBytes = 64ull * 1024ull * 1024ull;
inline constexpr size_t kMaxDeadPoolEntries = 1024u;

inline UINT64 QueryTexReclaimDeferMs() noexcept
{
    static const UINT64 s_deferMs = []() noexcept -> UINT64 {
        std::wstring val;
        if (pc_compat::ReadEnvString(L"PC_COMPAT_D3D12_TEX_RECLAIM_DEFER_MS", val) && !val.empty()) {
            wchar_t* end = nullptr;
            const unsigned long long parsed = std::wcstoull(val.c_str(), &end, 10);
            if (end && end != val.c_str() && *end == L'\0') return (std::min)(static_cast<UINT64>(parsed), 60000ull);
        }
        return kDefaultTexReclaimDeferMs;
    }();
    return s_deferMs;
}

inline bool SameTextureNativeDesc(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) noexcept
{
    return a.Dimension == b.Dimension && a.Alignment == b.Alignment &&
           a.Width == b.Width && a.Height == b.Height &&
           a.DepthOrArraySize == b.DepthOrArraySize && a.MipLevels == b.MipLevels &&
           a.Format == b.Format && a.SampleDesc.Count == b.SampleDesc.Count &&
           a.SampleDesc.Quality == b.SampleDesc.Quality && a.Layout == b.Layout && a.Flags == b.Flags;
}

// Deferred texture reclaim pool preventing slab thrashing on rapid evict/recreate.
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
        return srvCapBytes ? (std::min)(kDefaultMaxDeadPoolBytes, (srvCapBytes / 20ull) * 3ull) : 0ull;
    }

    void PushDead(DeadTextureEntry&& entry, UINT64 maxDeadPoolBytes,
                  std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& outDropped,
                  UINT64& outDroppedTexBytes) noexcept
    {
        if (!entry.resource) return;
        const UINT64 deferMs = QueryTexReclaimDeferMs();
        if (deferMs == 0ull || maxDeadPoolBytes == 0ull || entry.vramBytes > maxDeadPoolBytes) {
            DropEntry(entry, outDropped, outDroppedTexBytes);
            return;
        }
        const UINT64 nowMs = ::GetTickCount64();
        entry.deadSinceMs = nowMs;
        const void* const owner = entry.owner;
        std::list<DeadTextureEntry> dropped;
        AcquireSRWLockExclusive(&lock_);
        try {
            entries_.push_back(std::move(entry));
        } catch (...) {
            ReleaseSRWLockExclusive(&lock_);
            DropEntry(entry, outDropped, outDroppedTexBytes);
            return;
        }
        ReclaimLocked(owner, nowMs, deferMs, maxDeadPoolBytes, dropped);
        liveDeadCountAtomic_.store(entries_.size(), std::memory_order_release);
        ReleaseSRWLockExclusive(&lock_);
        for (auto& e : dropped) DropEntry(e, outDropped, outDroppedTexBytes);
    }

    bool TryReviveExact(const void* owner, const UmaTextureLookupKey& lookupKey, UINT desiredBaseMip,
                        Microsoft::WRL::ComPtr<ID3D12Resource>& outRes, UINT64& outVramBytes,
                        UINT& outAllocatedBaseMip, UmaTextureCoherencyEntry& outCoherency) noexcept
    {
        outRes.Reset();
        outVramBytes = 0ull;
        outAllocatedBaseMip = 0u;
        if (!owner || liveDeadCountAtomic_.load(std::memory_order_relaxed) == 0ull) return false;
        AcquireSRWLockExclusive(&lock_);
        for (auto it = entries_.end(); it != entries_.begin();) {
            --it;
            auto& e = *it;
            if (e.owner == owner && e.lookupKey == lookupKey && e.allocatedBaseMip <= desiredBaseMip &&
                pool_core::IsComExclusivelyOwned(e.resource.Get())) {
                outRes = std::move(e.resource);
                outVramBytes = e.vramBytes;
                outAllocatedBaseMip = e.allocatedBaseMip;
                outCoherency = e.coherency;
                entries_.erase(it);
                liveDeadCountAtomic_.store(entries_.size(), std::memory_order_release);
                ReleaseSRWLockExclusive(&lock_);
                return true;
            }
        }
        ReleaseSRWLockExclusive(&lock_);
        return false;
    }

    bool TryReviveByNativeDesc(const void* owner, ID3D12Device* device, const D3D12_RESOURCE_DESC& nativeDesc,
                               Microsoft::WRL::ComPtr<ID3D12Resource>& outRes, UINT64& outVramBytes) noexcept
    {
        outRes.Reset();
        outVramBytes = 0ull;
        if (!owner || !device || liveDeadCountAtomic_.load(std::memory_order_relaxed) == 0ull) return false;
        AcquireSRWLockExclusive(&lock_);
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            auto& e = *it;
            if (e.owner == owner && e.device == device && SameTextureNativeDesc(e.nativeDesc, nativeDesc) &&
                pool_core::IsComExclusivelyOwned(e.resource.Get())) {
                outRes = std::move(e.resource);
                outVramBytes = e.vramBytes;
                entries_.erase(it);
                liveDeadCountAtomic_.store(entries_.size(), std::memory_order_release);
                ReleaseSRWLockExclusive(&lock_);
                return true;
            }
        }
        ReleaseSRWLockExclusive(&lock_);
        return false;
    }

    void DrainForOwner(const void* owner, std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& outDropped,
                       UINT64& outDroppedTexBytes) noexcept
    {
        if (!owner || liveDeadCountAtomic_.load(std::memory_order_relaxed) == 0ull) return;
        std::list<DeadTextureEntry> dropped;
        AcquireSRWLockExclusive(&lock_);
        for (auto it = entries_.begin(); it != entries_.end();) {
            auto cur = it++;
            if (cur->owner == owner) dropped.splice(dropped.end(), entries_, cur);
        }
        liveDeadCountAtomic_.store(entries_.size(), std::memory_order_release);
        ReleaseSRWLockExclusive(&lock_);
        for (auto& e : dropped) DropEntry(e, outDropped, outDroppedTexBytes);
    }

private:
    DeferredTextureReclaimPool() noexcept = default;

    static void DropEntry(DeadTextureEntry& e, std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& out,
                          UINT64& bytes) noexcept
    {
        bytes += e.vramBytes;
        if (e.resource) {
            try { out.push_back(std::move(e.resource)); } catch (...) { e.resource.Reset(); }
        }
    }

    void ReclaimLocked(const void* owner, UINT64 nowMs, UINT64 deferMs,
                       UINT64 capBytes, std::list<DeadTextureEntry>& dropped) noexcept
    {
        UINT64 ownerBytes = 0ull;
        size_t ownerCount = 0u;
        for (auto it = entries_.begin(); it != entries_.end();) {
            auto cur = it++;
            if (cur->owner != owner) continue;
            if (nowMs >= cur->deadSinceMs && nowMs - cur->deadSinceMs >= deferMs) {
                dropped.splice(dropped.end(), entries_, cur);
            } else {
                ownerBytes += cur->vramBytes;
                ++ownerCount;
            }
        }
        for (auto it = entries_.begin(); it != entries_.end() && (ownerBytes > capBytes || ownerCount > kMaxDeadPoolEntries);) {
            auto cur = it++;
            if (cur->owner != owner) continue;
            ownerBytes -= cur->vramBytes;
            --ownerCount;
            dropped.splice(dropped.end(), entries_, cur);
        }
    }

    SRWLOCK lock_ = SRWLOCK_INIT;
    std::list<DeadTextureEntry> entries_;
    std::atomic<UINT64> liveDeadCountAtomic_{0ull};
};

} // namespace pc_compat::srv_backing
