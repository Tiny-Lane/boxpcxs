#pragma once

#include "../../common/pc_compat_hash.h"
#include "../scarlett_resource_format_policy.h"
#include "../scarlett_resource_registry.h"
#include "../scarlett_vram_budget.h"
#include "scarlett_resource_pool_core.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace pc_compat::memory {

// Unified alias/shadow/twin entry with optional VRAM L1 budget accounting,
// persistent CPU mapping, and address-registry registration.
struct AliasResourceEntry {
    ID3D12Device* desktopDevice = nullptr;
    std::weak_ptr<void> lifeWeak;
    std::weak_ptr<ScarlettVramBudget> budgetWeak;
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    ScarlettResourceAddressRegistry::Registration registration;
    void* mapped = nullptr;
    UINT64 bytes = 0ull, validBytes = 0ull;
    uint64_t contentHash = 0ull;
    bool accountedInBudget = false;

    AliasResourceEntry() noexcept = default;
    AliasResourceEntry(const AliasResourceEntry&) = delete;
    AliasResourceEntry& operator=(const AliasResourceEntry&) = delete;

    AliasResourceEntry(AliasResourceEntry&& o) noexcept
        : desktopDevice(std::exchange(o.desktopDevice, nullptr)), lifeWeak(std::move(o.lifeWeak)),
          budgetWeak(std::move(o.budgetWeak)), resource(std::move(o.resource)),
          registration(std::move(o.registration)), mapped(std::exchange(o.mapped, nullptr)),
          bytes(std::exchange(o.bytes, 0ull)), validBytes(std::exchange(o.validBytes, 0ull)),
          contentHash(o.contentHash), accountedInBudget(std::exchange(o.accountedInBudget, false)) {}

    AliasResourceEntry& operator=(AliasResourceEntry&& o) noexcept
    {
        if (this != &o) {
            Reset();
            desktopDevice = std::exchange(o.desktopDevice, nullptr);
            lifeWeak = std::move(o.lifeWeak);
            budgetWeak = std::move(o.budgetWeak);
            resource = std::move(o.resource);
            registration = std::move(o.registration);
            mapped = std::exchange(o.mapped, nullptr);
            bytes = std::exchange(o.bytes, 0ull);
            validBytes = std::exchange(o.validBytes, 0ull);
            contentHash = o.contentHash;
            accountedInBudget = std::exchange(o.accountedInBudget, false);
        }
        return *this;
    }

    ~AliasResourceEntry() noexcept { Reset(); }

    [[nodiscard]] bool IsExpired() const noexcept { return lifeWeak.expired(); }
    [[nodiscard]] ID3D12Device* DeviceKey() const noexcept { return desktopDevice; }
    [[nodiscard]] UINT64 ByteSize() const noexcept { return bytes; }

    void Reset() noexcept
    {
        static_cast<void>(registration.Reset());
        if (accountedInBudget && bytes > 0ull) {
            if (auto b = budgetWeak.lock()) b->RecordInternalL1Free(bytes);
        }
        accountedInBudget = false;
        if (resource && mapped) {
            pool_core::SafeUnmapIfSoleOwner(resource.Get(), mapped);
            mapped = nullptr;
        }
        pool_core::SafeReleaseComOnTeardown(resource);
    }
};

// Bounded pool of offset-0 DEFAULT shadow buffers for unaligned RAW/structured views.
class UnalignedRawShadowCache final {
public:
    static constexpr UINT64 kMaxSingleBytes = 16ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxTotalBytes = 128ull * 1024ull * 1024ull;
    static constexpr size_t kMaxEntries = 512u;

    bool GetOrCreate(ID3D12Device* device, ID3D12Resource* srcRes, UINT64 startBytes, UINT64 spanBytes,
                     bool allowUav, Microsoft::WRL::ComPtr<ID3D12Resource>& outShadow, bool poolOwned) noexcept
    {
        outShadow.Reset();
        (void)allowUav;
        if (!device || !srcRes || !spanBytes || spanBytes > kMaxSingleBytes) return false;
        const UINT64 aligned = (spanBytes + 255ull) & ~255ull;
        if (!aligned || aligned > kMaxSingleBytes) return false;
        const Key key{srcRes, startBytes, aligned};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (auto it = entries_.find(key); it != entries_.end() && it->second.shadow) {
                it->second.lastUse = ++clock_;
                it->second.poolOwned |= poolOwned;
                outShadow = it->second.shadow;
                return true;
            }
        }
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                         D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, aligned, 1u, 1u, 1u,
                                       DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(created.GetAddressOf()))) || !created) {
            return false;
        }
        static_cast<void>(created->SetName(L"Scarlett unaligned raw buffer shadow"));
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kMaxEntries> evicted{};
        size_t evictedCount = 0u;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (auto it = entries_.find(key); it != entries_.end() && it->second.shadow) {
                it->second.lastUse = ++clock_;
                it->second.poolOwned |= poolOwned;
                outShadow = it->second.shadow;
                return true;
            }
            const UINT64 budget = kMaxTotalBytes - aligned;
            EvictLocked(budget, kMaxEntries - 1u, evicted, evictedCount);
            if (entries_.size() + detachedCount_ < kMaxEntries && LiveBytes() <= budget) {
                try {
                    auto& e = entries_.try_emplace(key).first->second;
                    e = Entry{created, ++clock_, poolOwned};
                    liveBytes_.fetch_add(aligned, std::memory_order_release);
                } catch (...) {
                    if (poolOwned) return false;
                }
            } else if (poolOwned) {
                return false;
            }
        }
        outShadow = std::move(created);
        return true;
    }

    bool ForgetResource(ID3D12Resource* srcRes, ID3D12Resource* unwrappedAlt = nullptr) noexcept
    {
        if (!srcRes) return false;
        bool removed = false;
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kMaxEntries> dropped{};
        size_t count = 0u;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto it = entries_.begin(); it != entries_.end();) {
                if (it->first.srcRes == srcRes || (unwrappedAlt && it->first.srcRes == unwrappedAlt)) {
                    if (it->second.poolOwned && detachedCount_ < kMaxEntries) {
                        detached_[detachedCount_++] = std::move(it->second.shadow);
                    } else {
                        liveBytes_.fetch_sub(it->first.alignedBytes, std::memory_order_release);
                        dropped[count++] = std::move(it->second.shadow);
                    }
                    it = entries_.erase(it);
                    removed = true;
                } else {
                    ++it;
                }
            }
        }
        return removed;
    }

    UINT64 TrimTo(UINT64 targetBytes) noexcept
    {
        std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kMaxEntries> retired{};
        size_t count = 0u;
        std::lock_guard<std::mutex> lock(mutex_);
        const UINT64 before = LiveBytes();
        EvictLocked(targetBytes, kMaxEntries, retired, count);
        return before - LiveBytes();
    }

    UINT64 LiveBytes() const noexcept { return liveBytes_.load(std::memory_order_acquire); }

private:
    struct Key {
        ID3D12Resource* srcRes = nullptr;
        UINT64 startBytes = 0ull, alignedBytes = 0ull;
        bool operator==(const Key&) const noexcept = default;
    };
    struct KeyHash {
        size_t operator()(const Key& k) const noexcept
        {
            uint64_t h = hash::SplitMix64(reinterpret_cast<uintptr_t>(k.srcRes));
            return static_cast<size_t>(hash::SplitMix64(hash::SplitMix64(h ^ k.startBytes) ^ k.alignedBytes));
        }
    };
    struct Entry { Microsoft::WRL::ComPtr<ID3D12Resource> shadow; uint64_t lastUse = 0ull; bool poolOwned = false; };

    void EvictLocked(UINT64 targetBytes, size_t targetEntries,
                     std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kMaxEntries>& retired,
                     size_t& retiredCount) noexcept
    {
        while (LiveBytes() > targetBytes || entries_.size() + detachedCount_ > targetEntries) {
            auto oldest = entries_.end();
            for (auto it = entries_.begin(); it != entries_.end(); ++it) {
                if (!it->second.poolOwned && it->second.shadow &&
                    pool_core::IsComExclusivelyOwned(it->second.shadow.Get()) &&
                    (oldest == entries_.end() || it->second.lastUse < oldest->second.lastUse)) {
                    oldest = it;
                }
            }
            if (oldest == entries_.end()) break;
            retired[retiredCount++] = std::move(oldest->second.shadow);
            liveBytes_.fetch_sub(oldest->first.alignedBytes, std::memory_order_release);
            entries_.erase(oldest);
        }
    }

    mutable std::mutex mutex_;
    std::unordered_map<Key, Entry, KeyHash> entries_;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, kMaxEntries> detached_{};
    size_t detachedCount_ = 0u;
    std::atomic<UINT64> liveBytes_{0ull};
    uint64_t clock_ = 0ull;
};

// Unified manager for device-scoped UAV backing buffers/textures, UAV colour twins,
// and CPU-uploaded unaligned RAW SRV shadows.
class ResourceAliasManager final {
public:
    static constexpr UINT64 kMaxUavBufBytes = 32ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxUavTexBytes = 64ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxShadowTwinBytes = 64ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxCpuRawShadowBytes = 16ull * 1024ull * 1024ull;

    static ResourceAliasManager& Instance() noexcept
    {
        static auto* s_mgr = new ResourceAliasManager();
        return *s_mgr;
    }

    template <typename InitUploadFn>
    bool MaterializeUmaUavBacking(
        ID3D12Device* device, const std::shared_ptr<void>& lifeGuard,
        const std::shared_ptr<ScarlettVramBudget>& budget, ScarlettResourceAddressRegistry* registry,
        UINT64 titleAddr, D3D12_RESOURCE_DIMENSION expectedDim, const D3D12_RESOURCE_DESC& desc,
        UINT64 allocBytes, const wchar_t* debugName, InitUploadFn&& initUpload, bool* outReused = nullptr) noexcept
    {
        if (outReused) *outReused = false;
        const bool isBuf = (expectedDim == D3D12_RESOURCE_DIMENSION_BUFFER);
        if (!device || !lifeGuard || !registry || !titleAddr || !allocBytes ||
            allocBytes > (isBuf ? kMaxUavBufBytes : kMaxUavTexBytes)) {
            return false;
        }
        const auto isReg = [&]() noexcept {
            ScarlettResourceAddressRegistry::SpanMetadata ex{};
            return registry->TryPeekAnyMetadata(titleAddr, ex, expectedDim) &&
                   (isBuf || (ex.exactBase && ex.desc.Dimension == expectedDim));
        };
        auto guard = (isBuf ? uavBufGate_ : uavTexGate_).TryEnter(titleAddr, isReg);
        if (!guard.Active()) return isReg();

        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                         D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        const HRESULT createHr = isBuf
            ? device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(created.GetAddressOf()))
            : pc_compat::CreateCommittedResourcePreferPackedHdrCast(*device, heap, D3D12_HEAP_FLAG_NONE, desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, desc.Format, IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(createHr) || !created) {
            return false;
        }
        if (debugName) static_cast<void>(created->SetName(debugName));
        initUpload(*created.Get());
        return (isBuf ? uavBufCache_ : uavTexCache_).Upsert(
            DevAddrKey{device, titleAddr}, allocBytes,
            [&](AliasResourceEntry*) noexcept { return isReg(); },
            [&](AliasResourceEntry& out) noexcept -> bool {
                auto reg = registry->Register(titleAddr, allocBytes, created.Get(), &desc);
                if (!reg.Valid()) return false;
                if (budget) budget->RecordInternalL1Alloc(allocBytes);
                out.desktopDevice = device; out.lifeWeak = lifeGuard; out.budgetWeak = budget;
                out.resource = std::move(created); out.registration = std::move(reg);
                out.bytes = allocBytes; out.accountedInBudget = (budget != nullptr);
                return true;
            },
            outReused);
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> GetOrCreateShadowUavTwin(
        ID3D12Device* device, const std::shared_ptr<void>& lifeGuard,
        const std::shared_ptr<ScarlettVramBudget>& budget,
        ID3D12Resource* sourceNative, const D3D12_RESOURCE_DESC& shadowDesc) noexcept
    {
        if (!device || !sourceNative) return nullptr;
        const TwinKey key{sourceNative, shadowDesc.Dimension, shadowDesc.Format, shadowDesc.Width,
                          shadowDesc.Height, shadowDesc.DepthOrArraySize, shadowDesc.MipLevels};
        Microsoft::WRL::ComPtr<ID3D12Resource> cached;
        if (shadowTwinCache_.Find(key, [&](const AliasResourceEntry& e) noexcept {
                return e.resource ? (cached = e.resource, true) : false;
            })) {
            return cached;
        }
        const auto info = device->GetResourceAllocationInfo(0u, 1u, &shadowDesc);
        const UINT64 allocBytes = (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
            ? shadowDesc.Width : ((info.SizeInBytes && info.SizeInBytes != UINT64_MAX) ? info.SizeInBytes : 0ull);
        if (!allocBytes || allocBytes > kMaxShadowTwinBytes) return nullptr;
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                         D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const bool isBuf = (shadowDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
        const D3D12_RESOURCE_STATES st = isBuf
            ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        const HRESULT createHr = isBuf
            ? device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &shadowDesc,
                st, nullptr, IID_PPV_ARGS(created.GetAddressOf()))
            : pc_compat::CreateCommittedResourcePreferPackedHdrCast(*device, heap, D3D12_HEAP_FLAG_NONE, shadowDesc,
                st, nullptr, shadowDesc.Format, IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(createHr) || !created) {
            return nullptr;
        }
        static_cast<void>(created->SetName(L"Scarlett UAV colour twin"));
        Microsoft::WRL::ComPtr<ID3D12Resource> existing;
        shadowTwinCache_.Upsert(
            key, allocBytes,
            [&](AliasResourceEntry* cur) noexcept { return (cur && cur->resource) ? (existing = cur->resource, true) : false; },
            [&](AliasResourceEntry& out) noexcept -> bool {
                if (budget) budget->RecordInternalL1Alloc(allocBytes);
                out.desktopDevice = device; out.lifeWeak = lifeGuard; out.budgetWeak = budget;
                out.resource = created; out.bytes = allocBytes; out.accountedInBudget = (budget != nullptr);
                return true;
            });
        return existing ? existing : created;
    }

    void EraseShadowTwinsForSource(ID3D12Resource* sourceNative) noexcept
    {
        if (sourceNative) {
            shadowTwinCache_.EraseIf([sourceNative](const TwinKey& k, const AliasResourceEntry&) noexcept {
                return k.source == sourceNative;
            });
        }
    }

    template <typename ReadChunkFn>
    bool StageUnalignedRawCpuShadow(
        ID3D12Device* device, const std::shared_ptr<void>& lifeGuard, UINT64 titleStartAddr,
        UINT64 spanBytes, ReadChunkFn&& readChunk, Microsoft::WRL::ComPtr<ID3D12Resource>& outResource) noexcept
    {
        outResource.Reset();
        if (!device || !lifeGuard || titleStartAddr < 0x10000ull ||
            titleStartAddr >= 0x800000000000ull || !spanBytes || spanBytes > kMaxCpuRawShadowBytes) {
            return false;
        }
        const UINT64 aligned = (spanBytes + 255ull) & ~255ull;
        if (!aligned || aligned > kMaxCpuRawShadowBytes) return false;
        constexpr UINT64 kPageBytes = 65536ull;
        constexpr size_t kScratchBytes = 4096u;
        alignas(16) uint8_t scratch[kScratchBytes];
        hash::StreamFnv1a64 probeHasher{};
        const bool inScratch = (spanBytes <= kScratchBytes);
        for (UINT64 cur = titleStartAddr, rem = spanBytes, off = 0u; rem > 0ull;) {
            const UINT64 chunk = (std::min)(rem, (std::min)(kPageBytes - (cur & (kPageBytes - 1ull)),
                                 static_cast<UINT64>(inScratch ? (kScratchBytes - static_cast<size_t>(off)) : kScratchBytes)));
            uint8_t* dst = inScratch ? (scratch + off) : scratch;
            if (!readChunk(cur, dst, static_cast<SIZE_T>(chunk))) return false;
            probeHasher.Update(dst, static_cast<size_t>(chunk));
            cur += chunk; rem -= chunk;
            if (inScratch) off += chunk;
        }
        uint64_t contentHash = probeHasher.Digest();
        const CpuShadowKey key{device, titleStartAddr, aligned};
        if (cpuRawShadowCache_.Find(key, [&](const AliasResourceEntry& e) noexcept {
                return (e.resource && e.mapped && e.contentHash == contentHash && e.validBytes == spanBytes)
                    ? (outResource = e.resource, true) : false;
            })) {
            return true;
        }
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                         D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, aligned, 1u, 1u, 1u,
                                       DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                       D3D12_RESOURCE_FLAG_NONE};
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(created.GetAddressOf()))) || !created) {
            return false;
        }
        static_cast<void>(created->SetName(L"Scarlett unaligned raw CPU SRV shadow"));
        void* mapped = nullptr;
        constexpr D3D12_RANGE kNoRead{0u, 0u};
        if (FAILED(created->Map(0u, &kNoRead, &mapped)) || !mapped) return false;
        if (inScratch) {
            std::memcpy(mapped, scratch, static_cast<size_t>(spanBytes));
        } else {
            hash::StreamFnv1a64 upHasher{};
            for (UINT64 cur = titleStartAddr, rem = spanBytes, dOff = 0u; rem > 0ull;) {
                const UINT64 chunk = (std::min)(rem, (std::min)(kPageBytes - (cur & (kPageBytes - 1ull)), static_cast<UINT64>(kScratchBytes)));
                if (!readChunk(cur, scratch, static_cast<SIZE_T>(chunk))) { created->Unmap(0u, nullptr); return false; }
                upHasher.Update(scratch, static_cast<size_t>(chunk));
                std::memcpy(static_cast<uint8_t*>(mapped) + dOff, scratch, static_cast<size_t>(chunk));
                cur += chunk; rem -= chunk; dOff += chunk;
            }
            contentHash = upHasher.Digest();
        }
        if (aligned > spanBytes) std::memset(static_cast<uint8_t*>(mapped) + spanBytes, 0, static_cast<size_t>(aligned - spanBytes));
        bool reused = false;
        const bool committed = cpuRawShadowCache_.Upsert(
            key, aligned,
            [&](AliasResourceEntry* cur) noexcept {
                return (cur && cur->resource && cur->mapped && cur->contentHash == contentHash && cur->validBytes == spanBytes)
                    ? (outResource = cur->resource, true) : false;
            },
            [&](AliasResourceEntry& out) noexcept -> bool {
                out.desktopDevice = device; out.lifeWeak = lifeGuard; out.resource = created;
                out.mapped = mapped; out.bytes = aligned; out.validBytes = spanBytes; out.contentHash = contentHash;
                return true;
            },
            &reused);
        if (reused) { created->Unmap(0u, nullptr); return true; }
        if (!committed) pool_core::SafeUnmapIfSoleOwner(created.Get(), mapped);
        outResource = std::move(created);
        return true;
    }

    void ReleaseForDevice(ID3D12Device* dev) noexcept
    {
        uavBufCache_.ReleaseForDevice(dev);
        uavTexCache_.ReleaseForDevice(dev);
        shadowTwinCache_.ReleaseForDevice(dev);
        cpuRawShadowCache_.ReleaseForDevice(dev);
    }

private:
    struct DevAddrKey {
        ID3D12Device* device = nullptr;
        UINT64 addr = 0ull;
        bool operator==(const DevAddrKey&) const noexcept = default;
    };
    struct DevAddrKeyHash {
        size_t operator()(const DevAddrKey& k) const noexcept
        {
            return static_cast<size_t>(hash::SplitMix64(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(k.device)) ^ hash::FibHash64(k.addr)));
        }
    };
    struct TwinKey {
        ID3D12Resource* source = nullptr;
        D3D12_RESOURCE_DIMENSION dim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        UINT64 width = 0ull;
        UINT height = 0u;
        UINT16 depthOrArray = 0u, mipLevels = 0u;
        bool operator==(const TwinKey&) const noexcept = default;
    };
    struct TwinKeyHash {
        size_t operator()(const TwinKey& k) const noexcept
        {
            uint64_t h = hash::kFnv1a64OffsetBasis;
            h = hash::Fnv1a64Value(h, reinterpret_cast<uintptr_t>(k.source));
            h = hash::Fnv1a64Value(h, k.dim); h = hash::Fnv1a64Value(h, k.format);
            h = hash::Fnv1a64Value(h, k.width); h = hash::Fnv1a64Value(h, k.height);
            h = hash::Fnv1a64Value(h, k.depthOrArray); h = hash::Fnv1a64Value(h, k.mipLevels);
            return static_cast<size_t>(h);
        }
    };
    struct CpuShadowKey {
        ID3D12Device* device = nullptr;
        UINT64 titleAddr = 0ull, alignedBytes = 0ull;
        bool operator==(const CpuShadowKey&) const noexcept = default;
    };
    struct CpuShadowKeyHash {
        size_t operator()(const CpuShadowKey& k) const noexcept
        {
            uint64_t h = reinterpret_cast<uintptr_t>(k.device) ^ hash::FibHash64(k.titleAddr);
            return static_cast<size_t>(h ^ (k.alignedBytes + hash::kFibHash64Multiplier + (h << 6u) + (h >> 2u)));
        }
    };

    pool_core::InFlightKeyGate<UINT64> uavBufGate_, uavTexGate_;
    pool_core::KeyedResourceCache<DevAddrKey, AliasResourceEntry, DevAddrKeyHash> uavBufCache_{256u, 64ull * 1024ull * 1024ull};
    pool_core::KeyedResourceCache<DevAddrKey, AliasResourceEntry, DevAddrKeyHash> uavTexCache_{128u, 128ull * 1024ull * 1024ull};
    pool_core::KeyedResourceCache<TwinKey, AliasResourceEntry, TwinKeyHash> shadowTwinCache_{128u, 128ull * 1024ull * 1024ull};
    pool_core::KeyedResourceCache<CpuShadowKey, AliasResourceEntry, CpuShadowKeyHash> cpuRawShadowCache_{512u, 64ull * 1024ull * 1024ull};
};

} // namespace pc_compat::memory
