#pragma once

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "scarlett_resource_proxy.h"
#include "uma_upload/uma_upload_memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#if defined(_MSC_VER) && defined(_M_X64)
#include <intrin.h>
#endif

namespace pc_compat {

inline constexpr UINT kMaxTrackedDescriptorBytes = 64u;

namespace detail {

// Zero-exception memory copy backed by Tier-1 xmem lock-free bitmap + Tier-2 interval cache.
// SEH is only entered after residency/protection validation passes (guards concurrent unmap races).
inline bool SehCopyCurrentProcessMemory(
    void* dest, const void* src, SIZE_T byteCount) noexcept
{
    if (!dest || !src || byteCount == 0u) {
        return false;
    }
    return pc_compat::uma_upload::FastSafeCopyUmaBytesZeroExcept(
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(src)),
        dest,
        static_cast<size_t>(byteCount));
}

} // namespace detail

enum class DescriptorProvenanceKind : uint8_t {
    Unknown = 0,
    Cbv = 1,
    Srv = 2,
    Uav = 3,
};

// Fields are ordered by alignment (8/16B -> 4B -> 1B) to avoid 24B of padding per struct.
struct DescriptorProvenance {
    // 8/16-byte aligned members:
    Microsoft::WRL::ComPtr<ID3D12Resource> srvResource;
    std::shared_ptr<ScarlettResourceLazyHandle> srvLazyHandle;
    D3D12_RESOURCE_DESC srvDeferredScarlettDesc{};
    UINT64 titleDestCpuHandle = 0;
    UINT64 nativeStagingCpuHandle = 0;
    // CBV metadata:
    UINT64 cbvTitleAddr = 0;
    UINT64 cbvDesktopGpuVa = 0;
    // SRV metadata:
    UINT64 srvTitleAddr = 0;
    // Buffer SRV title metadata (A4):
    UINT64 srvTitleByteSize = 0u;
    UINT64 srvTitleFirstElement = 0u;
    UINT64 srvResolvedOffsetBytes = 0u;
    // Deferred UMA texture metadata (W3):
    UINT64 srvDeferredTitleAddr = 0u;
    UINT64 srvDeferredBackingBytes = 0u;
    // 4-byte aligned members:
    UINT descriptorBytes = 0;
    UINT cbvTitleSize = 0;
    UINT cbvDesktopSize = 0;
    DXGI_FORMAT srvFormat = DXGI_FORMAT_UNKNOWN;
    D3D12_SRV_DIMENSION srvDimension = D3D12_SRV_DIMENSION_UNKNOWN;
    UINT srvWidth = 0;
    UINT srvHeight = 0;
    // Texture SRV mip residency constraints (A3):
    UINT srvMostDetailedMip = 0u;
    UINT srvMipLevels = 0u;
    float srvMinLodClamp = 0.0f;
    UINT srvTitleNumElements = 0u;
    UINT srvTitleStride = 0u;
    UINT srvBufferFlags = 0u;
    UINT uavDepth = 0u;
    UINT uavFirstWSlice = 0u;
    UINT uavWSize = 0u;
    DXGI_FORMAT srvDeferredCreateFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT srvDeferredViewFmt = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_DIMENSION srvDeferredExpectedDim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
    UINT srvComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    // 1-byte aligned members:
    DescriptorProvenanceKind kind = DescriptorProvenanceKind::Unknown;
    bool srvIsTaggedFallback = false;
    bool srvIsDeferredUmaTexture = false;
    // Cached texture RT/DS/UAV tier hint (0=unknown, 1=texture non-RT/DS/UAV, 2=texture RT/DS/UAV).
    // Fits in existing trailing struct padding with zero size increase.
    uint8_t srvCachedRtDsUavFlags = 0u;
};
static_assert(sizeof(DescriptorProvenance) <= 248u,
              "DescriptorProvenance should stay tightly packed without unnecessary padding");

// Maps opaque Desktop D3D12 CPU descriptor bytes written into a non-shader-visible
// staging heap back to their recorded Scarlett CBV/SRV/UAV provenance.
//
// Thread-safe with bounded FIFO eviction. Call Clear() before releasing the
// owning ID3D12Device so cached ComPtr<ID3D12Resource> references drop cleanly.
#pragma warning(push)
#pragma warning(disable : 4324)
class ScarlettDescriptorReverseMap {
public:
    static constexpr size_t kShardCount = 64u;
    static constexpr size_t kDefaultTransientBufferSrvCapacity = 65536u;
    static constexpr size_t kDefaultUavCapacity = 8192u;
    static constexpr UINT64 kTransientFrameBufMinBytes = 64ull * 1024ull * 1024ull;
    static constexpr uint32_t kPendingRawMirrorMagic = 0x53434D54u;
    static constexpr uint32_t kPendingRawMirrorRecordFlag = 0x80000000u;
    static constexpr uint8_t kPendingRawMirrorKindSrv = 4u;
    static constexpr uint8_t kPendingRawMirrorKindUav = 5u;

    using PendingRawResolveFn = bool (*)(
        void* context,
        const void* tokenBytes,
        UINT byteCount,
        DescriptorProvenance& outProv) noexcept;

    static constexpr uint8_t CachedRtDsUavFlagFromDesc(
        const D3D12_RESOURCE_DESC& desc, DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN) noexcept
    {
        if (!IsTextureResourceDimension(desc.Dimension)) {
            return 0u;
        }
        return IsRtDsUavDesc(desc, viewFormat) ? 2u : 1u;
    }

    static bool IsPendingRawMirrorTokenBytes(const void* bytes, UINT byteCount, bool& outIsUav) noexcept
    {
        outIsUav = false;
        if (!bytes || byteCount < 32u) {
            return false;
        }
        uint32_t w0 = 0u;
        uint32_t w1 = 0u;
        uint32_t w2 = 0u;
        std::memcpy(&w0, bytes, 4u);
        if (w0 != kPendingRawMirrorMagic) {
            return false;
        }
        const auto* p = static_cast<const uint8_t*>(bytes);
        std::memcpy(&w1, p + 4u, 4u);
        std::memcpy(&w2, p + 8u, 4u);
        if ((w2 & kPendingRawMirrorRecordFlag) == 0u || (w1 >> 4u) == 0u) {
            return false;
        }
        const uint8_t kind = static_cast<uint8_t>(w1 & 0xFu);
        if (kind == kPendingRawMirrorKindSrv) {
            outIsUav = false;
            return true;
        }
        if (kind == kPendingRawMirrorKindUav) {
            outIsUav = true;
            return true;
        }
        return false;
    }

    void SetPendingRawResolveCallback(PendingRawResolveFn fn, void* context) noexcept
    {
        SrwExclusiveLock lock(pendingResolveLock_);
        pendingResolveCtx_ = fn ? context : nullptr;
        pendingResolveFn_.store(fn, std::memory_order_release);
    }

    bool HasPendingRawResolveCallback() const noexcept
    {
        return pendingResolveFn_.load(std::memory_order_acquire) != nullptr;
    }

    struct Stats {
        uint64_t recordedCbv = 0;
        uint64_t recordedSrv = 0;
        uint64_t recordedUav = 0;
        uint64_t lookupHits = 0;
        uint64_t lookupMisses = 0;
        uint64_t evictions = 0;
        size_t activeEntries = 0;
        uint64_t purged = 0;
        size_t activeBufferSrvEntries = 0;
        uint64_t bufferSrvEvictions = 0;
        size_t activeTransientBufferSrvEntries = 0;
        uint64_t transientBufferSrvEvictions = 0;
        size_t activeUavEntries = 0;
        uint64_t uavEvictions = 0;
    };

    // A nonzero textureSrvCapacity gives resource-backed texture SRVs their own
    // FIFO. A nonzero rtTextureSrvCapacity further isolates RT/DS/UAV texture
    // SRVs into a dedicated FIFO so streaming textures cannot evict them.
    // A nonzero bufferSrvCapacity gives Buffer SRVs (D3D12_SRV_DIMENSION_BUFFER)
    // a dedicated FIFO tier isolated from CBVs and texture SRVs.
    // A nonzero transientBufferSrvCapacity (active when bufferSrvCapacity > 0)
    // isolates huge (>=64 MiB, non-bone-pool) per-frame scratch buffer SRVs
    // so transient frame churn never evicts persistent Buffer SRVs.
    // A nonzero uavCapacity (active when rtTextureSrvCapacity > 0) gives UAV
    // descriptors (DescriptorProvenanceKind::Uav) a dedicated Second-Chance tier
    // so transient CBV/Buffer SRV churn never evicts active UAVs mid-frame.
    // Each byte key has one record, even when its kind changes.
    explicit ScarlettDescriptorReverseMap(UINT descriptorIncrementBytes,
                                          size_t maxEntries = 8192u,
                                          size_t textureSrvCapacity = 0u,
                                          size_t rtTextureSrvCapacity = 0u,
                                          size_t bufferSrvCapacity = 0u,
                                          size_t transientBufferSrvCapacity = kDefaultTransientBufferSrvCapacity,
                                          size_t uavCapacity = kDefaultUavCapacity)
        : descriptorStrideBytes_(descriptorIncrementBytes),
          trackedBytes_((std::min)(descriptorIncrementBytes, kMaxTrackedDescriptorBytes)),
          maxEntries_(maxEntries),
          textureSrvCapacity_(textureSrvCapacity),
          rtTextureSrvCapacity_(rtTextureSrvCapacity),
          bufferSrvCapacity_(bufferSrvCapacity),
          transientBufferSrvCapacity_(bufferSrvCapacity > 0u ? transientBufferSrvCapacity : 0u),
          uavCapacity_(rtTextureSrvCapacity > 0u ? uavCapacity : 0u)
    {
        const bool canShard =
            (maxEntries_ == 0u || maxEntries_ >= kShardCount) &&
            (textureSrvCapacity_ == 0u || textureSrvCapacity_ >= kShardCount) &&
            (rtTextureSrvCapacity_ == 0u || rtTextureSrvCapacity_ >= kShardCount) &&
            (bufferSrvCapacity_ == 0u || bufferSrvCapacity_ >= kShardCount) &&
            (transientBufferSrvCapacity_ == 0u || transientBufferSrvCapacity_ >= kShardCount) &&
            (uavCapacity_ == 0u || uavCapacity_ >= kShardCount) &&
            (maxEntries_ > 0u || textureSrvCapacity_ > 0u ||
             rtTextureSrvCapacity_ > 0u || bufferSrvCapacity_ > 0u ||
             transientBufferSrvCapacity_ > 0u || uavCapacity_ > 0u);
        activeShardCount_ = canShard ? kShardCount : 1u;
        shardMask_ = activeShardCount_ - 1u;
    }

    ScarlettDescriptorReverseMap(const ScarlettDescriptorReverseMap&) = delete;
    ScarlettDescriptorReverseMap& operator=(const ScarlettDescriptorReverseMap&) = delete;

    UINT DescriptorBytes() const noexcept { return trackedBytes_; }
    UINT DescriptorStrideBytes() const noexcept { return descriptorStrideBytes_; }
    size_t ActiveShardCount() const noexcept { return activeShardCount_; }

    enum class EvictionEpochKind : uint8_t {
        Global = 0,
        Texture = 1,
        Buffer = 2,
        Transient = 3,
        Uav = 4,
    };

    // Pure-POD lightweight metadata snapshot for zero-copy, zero-COM-AddRef/Release
    // hot-path descriptor inspection. srvResourceRaw is non-owning.
    struct LightProvenanceView {
        ID3D12Resource* srvResourceRaw = nullptr;
        UINT64 titleDestCpuHandle = 0u;
        UINT64 nativeStagingCpuHandle = 0u;
        UINT64 cbvTitleAddr = 0u;
        UINT64 cbvDesktopGpuVa = 0u;
        UINT64 srvTitleAddr = 0u;
        UINT64 srvTitleByteSize = 0u;
        UINT64 srvResolvedOffsetBytes = 0u;
        UINT cbvTitleSize = 0u;
        UINT cbvDesktopSize = 0u;
        DXGI_FORMAT srvFormat = DXGI_FORMAT_UNKNOWN;
        D3D12_SRV_DIMENSION srvDimension = D3D12_SRV_DIMENSION_UNKNOWN;
        UINT srvWidth = 0u;
        UINT srvHeight = 0u;
        UINT srvTitleNumElements = 0u;
        UINT srvTitleStride = 0u;
        UINT srvBufferFlags = 0u;
        DescriptorProvenanceKind kind = DescriptorProvenanceKind::Unknown;
        EvictionEpochKind epochKind = EvictionEpochKind::Global;
        bool hasLazyHandle = false;
        bool srvIsTaggedFallback = false;
        bool srvIsDeferredUmaTexture = false;
    };

    UINT64 EvictionEpoch() const noexcept { return evictionEpoch_.load(std::memory_order_acquire); }
    UINT64 TextureEvictionEpoch() const noexcept { return textureEvictionEpoch_.load(std::memory_order_acquire); }
    UINT64 BufferEvictionEpoch() const noexcept { return bufferEvictionEpoch_.load(std::memory_order_acquire); }
    UINT64 TransientEvictionEpoch() const noexcept { return transientEvictionEpoch_.load(std::memory_order_acquire); }
    UINT64 UavEvictionEpoch() const noexcept { return uavEvictionEpoch_.load(std::memory_order_acquire); }
    UINT64 GetSrvRecordEpoch() const noexcept { return srvRecordEpoch_.load(std::memory_order_acquire); }
    UINT64 EvictionEpochForKind(EvictionEpochKind kind) const noexcept
    {
        switch (kind) {
        case EvictionEpochKind::Texture:
            return TextureEvictionEpoch();
        case EvictionEpochKind::Buffer:
            return BufferEvictionEpoch();
        case EvictionEpochKind::Transient:
            return TransientEvictionEpoch();
        case EvictionEpochKind::Uav:
            return UavEvictionEpoch();
        case EvictionEpochKind::Global:
        default:
            return EvictionEpoch();
        }
    }
    EvictionEpochKind EpochKindForProvenance(const DescriptorProvenance& prov) const noexcept
    {
        return EpochKindForTier(DetermineTier(prov));
    }

    bool RecordFromCpuSlot(SIZE_T nativeCpuHandlePtr, const DescriptorProvenance& prov,
                           UINT srvComponentMapping) noexcept
    {
        DescriptorProvenance withMapping = prov;
        withMapping.srvComponentMapping = srvComponentMapping;
        return RecordFromCpuSlot(nativeCpuHandlePtr, withMapping);
    }

    bool RecordFromCpuSlot(SIZE_T nativeCpuHandlePtr, const DescriptorProvenance& prov) noexcept
    {
        return RecordFromCpuSlotWithEpoch(nativeCpuHandlePtr, prov, nullptr, nullptr);
    }

    bool RecordFromCpuSlotWithEpoch(SIZE_T nativeCpuHandlePtr, const DescriptorProvenance& prov,
                                    UINT64* outTierEvictionEpoch,
                                    EvictionEpochKind* outEpochKind = nullptr) noexcept
    {
        if (trackedBytes_ == 0u || nativeCpuHandlePtr == 0u ||
            (maxEntries_ == 0u && textureSrvCapacity_ == 0u &&
             rtTextureSrvCapacity_ == 0u && bufferSrvCapacity_ == 0u &&
             transientBufferSrvCapacity_ == 0u && uavCapacity_ == 0u)) {
            return false;
        }

        alignas(8) uint8_t rawBytes[kMaxTrackedDescriptorBytes];
        SIZE_T bytesRead = 0;
        if (!SafeReadCurrentProcess(static_cast<UINT64>(nativeCpuHandlePtr),
                                    rawBytes, trackedBytes_, bytesRead) ||
            bytesRead != trackedBytes_) {
            return false;
        }

        return RecordFromBytes(rawBytes, trackedBytes_, nativeCpuHandlePtr, prov,
                               outTierEvictionEpoch, outEpochKind);
    }

    bool RecordFromBytes(const void* descriptorBytesPtr, UINT byteCount,
                         SIZE_T nativeCpuHandlePtr, const DescriptorProvenance& prov,
                         UINT64* outTierEvictionEpoch = nullptr,
                         EvictionEpochKind* outEpochKind = nullptr) noexcept
    {
        if (trackedBytes_ == 0u || !descriptorBytesPtr || byteCount < trackedBytes_ ||
            (maxEntries_ == 0u && textureSrvCapacity_ == 0u &&
             rtTextureSrvCapacity_ == 0u && bufferSrvCapacity_ == 0u &&
             transientBufferSrvCapacity_ == 0u && uavCapacity_ == 0u)) {
            return false;
        }

        uint64_t keyHash = 0ull;
        if (!HashAndCheckNonZero(descriptorBytesPtr, trackedBytes_, keyHash)) {
            return false;
        }

        const size_t shardIdx = ShardIndexForHash(keyHash);
        Shard& shard = shards_[shardIdx];
        const auto* rawBytes = static_cast<const uint8_t*>(descriptorBytesPtr);
        const UINT64 fallbackNativeHandle = static_cast<UINT64>(nativeCpuHandlePtr);

        // Fast no-op re-record short-circuit under shared lock: avoids exclusive lock,
        // StoredProvenance construction, DeferredUmaExtra heap alloc, and ComPtr AddRef/Release.
        // For non-deferred non-buffer SRVs, check the shared-lock fast path BEFORE
        // DetermineTier(prov) so identical texture re-records skip GetDesc()/AcquireStrong().
        // Skip for Tier::TransientFrameBufSrv where per-frame scratch keys are overwhelmingly new.
        const bool deferTierForTextureNoop =
            (prov.kind == DescriptorProvenanceKind::Srv &&
             prov.srvDimension != D3D12_SRV_DIMENSION_BUFFER &&
             !prov.srvIsDeferredUmaTexture &&
             (textureSrvCapacity_ != 0u || rtTextureSrvCapacity_ != 0u || maxEntries_ != 0u));

        auto trySharedNoopFastPath = [&](bool checkTierMatch, Tier expectedTier) noexcept -> bool {
            if (shard.entryCount.load(std::memory_order_acquire) == 0u) {
                return false;
            }
            bool hitNoop = false;
            Tier hitTier = expectedTier;
            {
                SrwSharedLock sharedLock(shard.mutex);
                if (shard.storage) {
                    EntryList::iterator existingSlot{};
                    if (shard.storage->indexByKey.Find(rawBytes, trackedBytes_, keyHash, existingSlot) &&
                        (checkTierMatch ? (existingSlot->tier == expectedTier)
                                        : (existingSlot->tier != Tier::TransientFrameBufSrv)) &&
                        existingSlot->provenance.SemanticMatches(prov, trackedBytes_, fallbackNativeHandle)) {
                        hitTier = existingSlot->tier;
                        if (UsesSecondChance(hitTier) &&
                            !existingSlot->referenced.load(std::memory_order_relaxed)) {
                            existingSlot->referenced.store(true, std::memory_order_relaxed);
                        }
                        hitNoop = true;
                    }
                }
            }
            if (!hitNoop) {
                return false;
            }
            IncrementRecordedCounter(shard, prov.kind);
            if (outEpochKind || outTierEvictionEpoch) {
                const EvictionEpochKind epochKind = EpochKindForTier(hitTier);
                if (outEpochKind) {
                    *outEpochKind = epochKind;
                }
                if (outTierEvictionEpoch) {
                    *outTierEvictionEpoch = EvictionEpochForKind(epochKind);
                }
            }
            return true;
        };

        if (deferTierForTextureNoop && trySharedNoopFastPath(false, Tier::General)) {
            return true;
        }

        const Tier tier = DetermineTier(prov);
        const size_t capacity = ShardCapacityForTier(tier, shardIdx);
        if (!deferTierForTextureNoop && capacity != 0u && tier != Tier::TransientFrameBufSrv &&
            trySharedNoopFastPath(true, tier)) {
            return true;
        }

        // Tagged fallback Buffer SRVs, deferred UMA textures, and >=64 MiB Transient
        // frame-scratch buffers skip indexByResource to prevent bucket pileups and
        // per-record unordered_multimap heap node alloc/free churn.
        ID3D12Resource* const indexedResource =
            (prov.srvIsTaggedFallback ||
             prov.srvIsDeferredUmaTexture ||
             tier == Tier::TransientFrameBufSrv)
                ? nullptr
                : prov.srvResource.Get();
        ID3D12Resource* const transientTrackedResource =
            (tier == Tier::TransientFrameBufSrv &&
             !prov.srvIsTaggedFallback &&
             !prov.srvIsDeferredUmaTexture)
                ? prov.srvResource.Get()
                : nullptr;

        Microsoft::WRL::ComPtr<ID3D12Resource> releasedResource;
        std::shared_ptr<ScarlettResourceLazyHandle> releasedLazy;
        std::unique_ptr<DeferredUmaExtra> releasedDeferred;
        StoredProvenance evictedProvenance{};
        {
            SrwExclusiveLock lock(shard.mutex);
            try {
                if (!shard.storage) {
                    if (capacity == 0u) {
                        return false;
                    }
                    shard.storage = std::make_unique<Storage>();
                    const size_t initCap = InitialIndexCapacityForShard(shardIdx);
                    if (initCap > 0u) {
                        shard.storage->indexByKey.ReserveInitial(initCap);
                    }
                }
                Storage& storage = *shard.storage;
                auto& index = storage.indexByKey;
                auto& fifo = FifoForTier(storage, tier);
                EntryList::iterator existingSlot{};
                const bool foundExisting = index.Find(rawBytes, trackedBytes_, keyHash, existingSlot);
                if (capacity == 0u) {
                    // The new record cannot be retained, but overlapping bytes
                    // must no longer resolve to the previous texture record.
                    if (foundExisting) {
                        auto slot = existingSlot;
                        const Tier evictedTier = slot->tier;
                        index.Erase(slot->keyHash, slot);
                        if (slot->hasResourceIndex) {
                            storage.indexByResource.erase(slot->resourceIndexIt);
                            slot->hasResourceIndex = false;
                        }
                        if (evictedTier == Tier::TransientFrameBufSrv &&
                            !slot->provenance.srvIsTaggedFallback &&
                            !slot->provenance.srvIsDeferredUmaTexture &&
                            slot->provenance.srvResource) {
                            TrackTransientResourceRemoveLocked(storage, slot->provenance.srvResource.Get());
                        }
                        evictedProvenance = std::move(slot->provenance);
                        FifoForTier(storage, evictedTier).erase(slot);
                        BumpEvictionEpochForTier(evictedTier);
                        srvRecordEpoch_.fetch_add(1ull, std::memory_order_release);
                        SyncShardAtomicCountsLocked(shard);
                    }
                    return false;
                }
                EntryList::iterator slot;
                bool hitExistingNoop = false;
                if (foundExisting) {
                    slot = existingSlot;
                    if (slot->tier == tier &&
                        slot->provenance.SemanticMatches(prov, trackedBytes_, fallbackNativeHandle)) {
                        if (UsesSecondChance(tier) &&
                            !slot->referenced.load(std::memory_order_relaxed)) {
                            slot->referenced.store(true, std::memory_order_relaxed);
                        }
                        hitExistingNoop = true;
                    }
                    if (!hitExistingNoop) {
                        const Tier previousTier = slot->tier;
                        const ID3D12Resource* const prevTransientRes =
                            (previousTier == Tier::TransientFrameBufSrv &&
                             !slot->provenance.srvIsTaggedFallback &&
                             !slot->provenance.srvIsDeferredUmaTexture)
                                ? slot->provenance.srvResource.Get()
                                : nullptr;
                        UpdateResourceIndexLocked(storage, slot, indexedResource);
                        slot->provenance.AssignFromPublic(
                            prov, trackedBytes_, fallbackNativeHandle,
                            releasedResource, releasedLazy, releasedDeferred);
                        slot->hotKind = prov.kind;
                        if (prevTransientRes != transientTrackedResource) {
                            if (prevTransientRes != nullptr) {
                                TrackTransientResourceRemoveLocked(storage, prevTransientRes);
                            }
                            if (transientTrackedResource != nullptr) {
                                TrackTransientResourceAddLocked(storage, transientTrackedResource);
                            }
                        }
                        if (previousTier != tier) {
                            auto& previousFifo = FifoForTier(storage, previousTier);
                            fifo.splice(fifo.end(), previousFifo, slot);
                            slot->tier = tier;
                            slot->referenced.store(false, std::memory_order_relaxed);
                            BumpEvictionEpochForTier(previousTier);
                        }
                        srvRecordEpoch_.fetch_add(1ull, std::memory_order_release);
                    }
                } else if (fifo.size() == capacity) {
                    // Recycle the selected victim entry (Second-Chance for TextureSrv/RtTextureSrv,
                    // FIFO for other tiers) and its index slot on the hot path (zero heap alloc).
                    slot = SelectEvictionVictimLocked(fifo, tier, fifo.end());
                    const ID3D12Resource* const prevTransientRes =
                        (tier == Tier::TransientFrameBufSrv &&
                         !slot->provenance.srvIsTaggedFallback &&
                         !slot->provenance.srvIsDeferredUmaTexture)
                            ? slot->provenance.srvResource.Get()
                            : nullptr;
                    UpdateResourceIndexLocked(storage, slot, indexedResource);
                    slot->provenance.AssignFromPublic(
                        prov, trackedBytes_, fallbackNativeHandle,
                        releasedResource, releasedLazy, releasedDeferred);
                    slot->hotKind = prov.kind;
                    if (prevTransientRes != transientTrackedResource) {
                        if (prevTransientRes != nullptr) {
                            TrackTransientResourceRemoveLocked(storage, prevTransientRes);
                        }
                        if (transientTrackedResource != nullptr) {
                            TrackTransientResourceAddLocked(storage, transientTrackedResource);
                        }
                    }
                    const uint64_t oldHash = slot->keyHash;
                    std::memcpy(slot->keyBytes.data(), rawBytes, trackedBytes_);
                    slot->keyLen = static_cast<uint8_t>(trackedBytes_);
                    slot->keyHash = keyHash;
                    index.ReplaceKey(oldHash, slot, keyHash);
                    slot->referenced.store(false, std::memory_order_relaxed);
                    fifo.splice(fifo.end(), fifo, slot);
                    ++shard.evictions;
                    BumpEvictionEpochForTier(tier);
                    if (tier == Tier::BufferSrv) {
                        ++shard.bufferSrvEvictions;
                    } else if (tier == Tier::TransientFrameBufSrv) {
                        ++shard.transientBufferSrvEvictions;
                    } else if (tier == Tier::Uav) {
                        ++shard.uavEvictions;
                    }
                } else {
                    slot = fifo.emplace(fifo.end(), rawBytes, trackedBytes_, keyHash, tier, prov.kind);
                    try {
                        slot->provenance.AssignFromPublic(
                            prov, trackedBytes_, fallbackNativeHandle,
                            releasedResource, releasedLazy, releasedDeferred);
                        index.InsertNew(keyHash, slot);
                        if (indexedResource != nullptr) {
                            slot->resourceIndexIt =
                                storage.indexByResource.emplace(indexedResource, slot);
                            slot->hasResourceIndex = true;
                        }
                        if (transientTrackedResource != nullptr) {
                            TrackTransientResourceAddLocked(storage, transientTrackedResource);
                        }
                    } catch (...) {
                        index.Erase(keyHash, slot);
                        evictedProvenance = std::move(slot->provenance);
                        fifo.erase(slot);
                        SyncShardAtomicCountsLocked(shard);
                        return false;
                    }
                }

                if (!hitExistingNoop && fifo.size() > capacity) {
                    const EntryList::iterator victim = SelectEvictionVictimLocked(fifo, tier, slot);
                    index.Erase(victim->keyHash, victim);
                    if (victim->hasResourceIndex) {
                        storage.indexByResource.erase(victim->resourceIndexIt);
                        victim->hasResourceIndex = false;
                    }
                    if (tier == Tier::TransientFrameBufSrv &&
                        !victim->provenance.srvIsTaggedFallback &&
                        !victim->provenance.srvIsDeferredUmaTexture &&
                        victim->provenance.srvResource) {
                        TrackTransientResourceRemoveLocked(storage, victim->provenance.srvResource.Get());
                    }
                    evictedProvenance = std::move(victim->provenance);
                    fifo.erase(victim);
                    ++shard.evictions;
                    BumpEvictionEpochForTier(tier);
                    if (tier == Tier::BufferSrv) {
                        ++shard.bufferSrvEvictions;
                    } else if (tier == Tier::TransientFrameBufSrv) {
                        ++shard.transientBufferSrvEvictions;
                    } else if (tier == Tier::Uav) {
                        ++shard.uavEvictions;
                    }
                }

                if (!hitExistingNoop) {
                    SyncShardAtomicCountsLocked(shard);
                }

                if (outEpochKind || outTierEvictionEpoch) {
                    const EvictionEpochKind epochKind = EpochKindForTier(tier);
                    if (outEpochKind) {
                        *outEpochKind = epochKind;
                    }
                    if (outTierEvictionEpoch) {
                        *outTierEvictionEpoch = EvictionEpochForKind(epochKind);
                    }
                }
            } catch (...) {
                return false;
            }
        }

        IncrementRecordedCounter(shard, prov.kind);
        return true;
    }

    // Lightweight zero-copy, zero-COM-AddRef/Release read-only existence check.
    // Suitable for high-frequency epoch/cache validation without copying 232B
    // DescriptorProvenance or bouncing srvResource/lookupHits atomics.
    bool HasBytes(const void* descriptorBytesPtr, UINT byteCount,
                  DescriptorProvenanceKind expectedKind = DescriptorProvenanceKind::Unknown,
                  EvictionEpochKind* outEpochKind = nullptr) const noexcept
    {
        if (trackedBytes_ == 0u || !descriptorBytesPtr ||
            (byteCount != trackedBytes_ && byteCount != descriptorStrideBytes_)) {
            return false;
        }

        uint64_t keyHash = 0ull;
        if (!HashAndCheckNonZero(descriptorBytesPtr, trackedBytes_, keyHash)) {
            return false;
        }

        const Shard& shard = shards_[ShardIndexForHash(keyHash)];
        if (shard.entryCount.load(std::memory_order_acquire) != 0u) {
            SrwSharedLock lock(shard.mutex);
            if (shard.storage) {
                EntryList::iterator slot{};
                if (shard.storage->indexByKey.Find(
                        static_cast<const uint8_t*>(descriptorBytesPtr), trackedBytes_, keyHash, slot)) {
                    if (expectedKind != DescriptorProvenanceKind::Unknown &&
                        slot->hotKind != expectedKind) {
                        return false;
                    }
                    if (UsesSecondChance(slot->tier) &&
                        !slot->referenced.load(std::memory_order_relaxed)) {
                        slot->referenced.store(true, std::memory_order_relaxed);
                    }
                    if (outEpochKind) {
                        *outEpochKind = EpochKindForTier(slot->tier);
                    }
                    return true;
                }
            }
        }
        bool pendingIsUav = false;
        if (pendingResolveFn_.load(std::memory_order_acquire) != nullptr &&
            IsPendingRawMirrorTokenBytes(descriptorBytesPtr, trackedBytes_, pendingIsUav)) {
            const DescriptorProvenanceKind pKind =
                pendingIsUav ? DescriptorProvenanceKind::Uav : DescriptorProvenanceKind::Srv;
            if (expectedKind != DescriptorProvenanceKind::Unknown && expectedKind != pKind) {
                return false;
            }
            if (outEpochKind) {
                *outEpochKind = pendingIsUav ? EvictionEpochKind::Uav : EvictionEpochKind::Global;
            }
            return true;
        }
        return false;
    }

    // Single-probe zero-copy, zero-COM-AddRef/Release descriptor kind classification.
    // Replaces chained HasBytes(Uav/Cbv/Srv) calls with one hash and one shared lock.
    DescriptorProvenanceKind ClassifyBytes(const void* descriptorBytesPtr, UINT byteCount,
                                           EvictionEpochKind* outEpochKind = nullptr) const noexcept
    {
        if (trackedBytes_ == 0u || !descriptorBytesPtr ||
            (byteCount != trackedBytes_ && byteCount != descriptorStrideBytes_)) {
            return DescriptorProvenanceKind::Unknown;
        }

        uint64_t keyHash = 0ull;
        if (!HashAndCheckNonZero(descriptorBytesPtr, trackedBytes_, keyHash)) {
            return DescriptorProvenanceKind::Unknown;
        }

        const Shard& shard = shards_[ShardIndexForHash(keyHash)];
        if (shard.entryCount.load(std::memory_order_acquire) != 0u) {
            SrwSharedLock lock(shard.mutex);
            if (shard.storage) {
                EntryList::iterator slot{};
                if (shard.storage->indexByKey.Find(
                        static_cast<const uint8_t*>(descriptorBytesPtr), trackedBytes_, keyHash, slot)) {
                    if (UsesSecondChance(slot->tier) &&
                        !slot->referenced.load(std::memory_order_relaxed)) {
                        slot->referenced.store(true, std::memory_order_relaxed);
                    }
                    if (outEpochKind) {
                        *outEpochKind = EpochKindForTier(slot->tier);
                    }
                    return slot->hotKind;
                }
            }
        }
        bool pendingIsUav = false;
        if (pendingResolveFn_.load(std::memory_order_acquire) != nullptr &&
            IsPendingRawMirrorTokenBytes(descriptorBytesPtr, trackedBytes_, pendingIsUav)) {
            if (outEpochKind) {
                *outEpochKind = pendingIsUav ? EvictionEpochKind::Uav : EvictionEpochKind::Global;
            }
            return pendingIsUav ? DescriptorProvenanceKind::Uav : DescriptorProvenanceKind::Srv;
        }
        return DescriptorProvenanceKind::Unknown;
    }

    // Zero-copy, zero-COM-AddRef/Release lightweight metadata peek. Does not bounce
    // shared lookupHits/lookupMisses atomics or copy DescriptorProvenance.
    bool PeekBytes(const void* descriptorBytesPtr, UINT byteCount,
                   LightProvenanceView& out) const noexcept
    {
        out = {};
        if (trackedBytes_ == 0u || !descriptorBytesPtr ||
            (byteCount != trackedBytes_ && byteCount != descriptorStrideBytes_)) {
            return false;
        }

        uint64_t keyHash = 0ull;
        if (!HashAndCheckNonZero(descriptorBytesPtr, trackedBytes_, keyHash)) {
            return false;
        }

        const Shard& shard = shards_[ShardIndexForHash(keyHash)];
        if (shard.entryCount.load(std::memory_order_acquire) != 0u) {
            SrwSharedLock lock(shard.mutex);
            if (shard.storage) {
                EntryList::iterator slot{};
                if (shard.storage->indexByKey.Find(
                        static_cast<const uint8_t*>(descriptorBytesPtr), trackedBytes_, keyHash, slot)) {
                    if (UsesSecondChance(slot->tier) &&
                        !slot->referenced.load(std::memory_order_relaxed)) {
                        slot->referenced.store(true, std::memory_order_relaxed);
                    }
                    slot->provenance.ToLightView(EpochKindForTier(slot->tier), out);
                    return true;
                }
            }
        }
        DescriptorProvenance resolved{};
        if (TryResolvePendingRawToken(descriptorBytesPtr, trackedBytes_,
                                      DescriptorProvenanceKind::Unknown, resolved)) {
            out.srvResourceRaw = resolved.srvResource.Get();
            out.titleDestCpuHandle = resolved.titleDestCpuHandle;
            out.nativeStagingCpuHandle = resolved.nativeStagingCpuHandle;
            out.cbvTitleAddr = resolved.cbvTitleAddr;
            out.cbvDesktopGpuVa = resolved.cbvDesktopGpuVa;
            out.srvTitleAddr = resolved.srvTitleAddr;
            out.srvTitleByteSize = resolved.srvTitleByteSize;
            out.srvResolvedOffsetBytes = resolved.srvResolvedOffsetBytes;
            out.cbvTitleSize = resolved.cbvTitleSize;
            out.cbvDesktopSize = resolved.cbvDesktopSize;
            out.srvFormat = resolved.srvFormat;
            out.srvDimension = resolved.srvDimension;
            out.srvWidth = resolved.srvWidth;
            out.srvHeight = resolved.srvHeight;
            out.srvTitleNumElements = resolved.srvTitleNumElements;
            out.srvTitleStride = resolved.srvTitleStride;
            out.srvBufferFlags = resolved.srvBufferFlags;
            out.kind = resolved.kind;
            out.epochKind = EpochKindForTier(DetermineTier(resolved));
            out.hasLazyHandle = (resolved.srvLazyHandle != nullptr);
            out.srvIsTaggedFallback = resolved.srvIsTaggedFallback;
            out.srvIsDeferredUmaTexture = resolved.srvIsDeferredUmaTexture;
            return true;
        }
        return false;
    }

    bool ReadAndPeek(UINT64 titleTableAddr, UINT descriptorIndex,
                     LightProvenanceView& out) const noexcept
    {
        out = {};
        if (trackedBytes_ == 0u || descriptorStrideBytes_ == 0u || titleTableAddr == 0u) {
            return false;
        }
        const UINT64 byteOffset =
            static_cast<UINT64>(descriptorIndex) * static_cast<UINT64>(descriptorStrideBytes_);
        if (byteOffset > (std::numeric_limits<UINT64>::max)() - titleTableAddr) {
            return false;
        }
        alignas(8) uint8_t rawBytes[kMaxTrackedDescriptorBytes];
        SIZE_T bytesRead = 0;
        if (!SafeReadCurrentProcess(titleTableAddr + byteOffset, rawBytes, trackedBytes_, bytesRead) ||
            bytesRead != trackedBytes_) {
            return false;
        }
        return PeekBytes(rawBytes, trackedBytes_, out);
    }

    // Batch classifies a contiguous span of descriptor bytes spaced by descriptorStrideBytes_.
    // Skips all-zero slots without hashing or locking. Returns number of matched slots.
    UINT ClassifySpan(const void* baseDescriptorBytes, UINT slotCount,
                      DescriptorProvenanceKind* outKinds,
                      UINT* outNonZeroCount = nullptr,
                      UINT* outMatchedCount = nullptr) const noexcept
    {
        if (outNonZeroCount) {
            *outNonZeroCount = 0u;
        }
        if (outMatchedCount) {
            *outMatchedCount = 0u;
        }
        if (trackedBytes_ == 0u || descriptorStrideBytes_ == 0u ||
            !baseDescriptorBytes || slotCount == 0u) {
            if (outKinds && slotCount > 0u) {
                std::memset(outKinds, 0, sizeof(DescriptorProvenanceKind) * slotCount);
            }
            return 0u;
        }
        const auto* base = static_cast<const uint8_t*>(baseDescriptorBytes);
        UINT nonZero = 0u;
        UINT matched = 0u;
        for (UINT i = 0u; i < slotCount; ++i) {
            const uint8_t* ptr = base + static_cast<size_t>(i) * descriptorStrideBytes_;
            uint64_t keyHash = 0ull;
            if (!HashAndCheckNonZero(ptr, trackedBytes_, keyHash)) {
                if (outKinds) {
                    outKinds[i] = DescriptorProvenanceKind::Unknown;
                }
                continue;
            }
            ++nonZero;
            DescriptorProvenanceKind kind = DescriptorProvenanceKind::Unknown;
            const Shard& shard = shards_[ShardIndexForHash(keyHash)];
            if (shard.entryCount.load(std::memory_order_acquire) != 0u) {
                SrwSharedLock lock(shard.mutex);
                EntryList::iterator slot{};
                if (shard.storage &&
                    shard.storage->indexByKey.Find(ptr, trackedBytes_, keyHash, slot)) {
                    if (UsesSecondChance(slot->tier) &&
                        !slot->referenced.load(std::memory_order_relaxed)) {
                        slot->referenced.store(true, std::memory_order_relaxed);
                    }
                    kind = slot->hotKind;
                    ++matched;
                }
            }
            if (kind == DescriptorProvenanceKind::Unknown &&
                pendingResolveFn_.load(std::memory_order_acquire) != nullptr) {
                bool pendingIsUav = false;
                if (IsPendingRawMirrorTokenBytes(ptr, trackedBytes_, pendingIsUav)) {
                    kind = pendingIsUav ? DescriptorProvenanceKind::Uav : DescriptorProvenanceKind::Srv;
                    ++matched;
                }
            }
            if (outKinds) {
                outKinds[i] = kind;
            }
        }
        if (outNonZeroCount) {
            *outNonZeroCount = nonZero;
        }
        if (outMatchedCount) {
            *outMatchedCount = matched;
        }
        return matched;
    }

    // Combined kind check + full lookup under a single hash and shard shared lock.
    // Skips DescriptorProvenance copy and COM AddRef/Release on kind mismatch.
    bool LookupBytesIfKind(const void* descriptorBytesPtr, UINT byteCount,
                           DescriptorProvenanceKind expectedKind,
                           DescriptorProvenance& out) const noexcept
    {
        if (trackedBytes_ == 0u || !descriptorBytesPtr ||
            (byteCount != trackedBytes_ && byteCount != descriptorStrideBytes_)) {
            ResetProvenance(out);
            RecordEarlyLookupMiss();
            return false;
        }

        uint64_t keyHash = 0ull;
        if (!HashAndCheckNonZero(descriptorBytesPtr, trackedBytes_, keyHash)) {
            ResetProvenance(out);
            RecordEarlyLookupMiss();
            return false;
        }

        const Shard& shard = shards_[ShardIndexForHash(keyHash)];
        bool hit = false;
        Microsoft::WRL::ComPtr<ID3D12Resource> oldResource;
        std::shared_ptr<ScarlettResourceLazyHandle> oldLazy;
        if (shard.entryCount.load(std::memory_order_acquire) != 0u) {
            SrwSharedLock lock(shard.mutex);
            EntryList::iterator slot{};
            if (shard.storage &&
                shard.storage->indexByKey.Find(
                    static_cast<const uint8_t*>(descriptorBytesPtr), trackedBytes_, keyHash, slot) &&
                (expectedKind == DescriptorProvenanceKind::Unknown ||
                 slot->hotKind == expectedKind)) {
                if (UsesSecondChance(slot->tier) &&
                    !slot->referenced.load(std::memory_order_relaxed)) {
                    slot->referenced.store(true, std::memory_order_relaxed);
                }
                slot->provenance.ToPublicSwapOld(out, oldResource, oldLazy);
                hit = true;
            }
        }
        oldResource.Reset();
        oldLazy.reset();
        if (!hit) {
            if (TryResolvePendingRawToken(descriptorBytesPtr, trackedBytes_, expectedKind, out)) {
                shard.lookupHits.fetch_add(1u, std::memory_order_relaxed);
                return true;
            }
            ResetProvenance(out);
            shard.lookupMisses.fetch_add(1u, std::memory_order_relaxed);
            return false;
        }

        shard.lookupHits.fetch_add(1u, std::memory_order_relaxed);
        if (!out.srvResource && out.srvLazyHandle) {
            if (auto strong = out.srvLazyHandle->AcquireStrong()) {
                if (ID3D12Resource* nat = strong->NativeResourceIfMaterialized()) {
                    out.srvResource = nat;
                }
            }
        }
        return true;
    }

    bool LookupBytes(const void* descriptorBytesPtr, UINT byteCount,
                     DescriptorProvenance& out) const noexcept
    {
        if (trackedBytes_ == 0u || !descriptorBytesPtr ||
            (byteCount != trackedBytes_ && byteCount != descriptorStrideBytes_)) {
            ResetProvenance(out);
            RecordEarlyLookupMiss();
            return false;
        }

        uint64_t keyHash = 0ull;
        if (!HashAndCheckNonZero(descriptorBytesPtr, trackedBytes_, keyHash)) {
            ResetProvenance(out);
            RecordEarlyLookupMiss();
            return false;
        }

        const Shard& shard = shards_[ShardIndexForHash(keyHash)];
        bool hit = false;
        Microsoft::WRL::ComPtr<ID3D12Resource> oldResource;
        std::shared_ptr<ScarlettResourceLazyHandle> oldLazy;
        if (shard.entryCount.load(std::memory_order_acquire) != 0u) {
            SrwSharedLock lock(shard.mutex);
            EntryList::iterator slot{};
            if (shard.storage &&
                shard.storage->indexByKey.Find(
                    static_cast<const uint8_t*>(descriptorBytesPtr), trackedBytes_, keyHash, slot)) {
                if (UsesSecondChance(slot->tier) &&
                    !slot->referenced.load(std::memory_order_relaxed)) {
                    slot->referenced.store(true, std::memory_order_relaxed);
                }
                slot->provenance.ToPublicSwapOld(out, oldResource, oldLazy);
                hit = true;
            }
        }
        oldResource.Reset();
        oldLazy.reset();
        if (!hit) {
            if (TryResolvePendingRawToken(descriptorBytesPtr, trackedBytes_,
                                          DescriptorProvenanceKind::Unknown, out)) {
                shard.lookupHits.fetch_add(1u, std::memory_order_relaxed);
                return true;
            }
            ResetProvenance(out);
            shard.lookupMisses.fetch_add(1u, std::memory_order_relaxed);
            return false;
        }

        shard.lookupHits.fetch_add(1u, std::memory_order_relaxed);
        if (!out.srvResource && out.srvLazyHandle) {
            if (auto strong = out.srvLazyHandle->AcquireStrong()) {
                if (ID3D12Resource* nat = strong->NativeResourceIfMaterialized()) {
                    out.srvResource = nat;
                }
            }
        }
        return true;
    }

    // Attaches a newly materialized native ID3D12Resource* onto an existing lazy-handle
    // entry in-place so subsequent LookupBytes/ReadAndResolve calls hit srvResource directly
    // without acquiring the weak lazy handle on every lookup. Caller must hold a strong
    // reference to the owning ScarlettResource across this call so PurgeResource cannot race.
    bool TryAttachMaterializedResource(UINT64 nativeCpuHandlePtr,
                                       ID3D12Resource* nativeResource) noexcept
    {
        if (trackedBytes_ == 0u || nativeCpuHandlePtr == 0u || !nativeResource) {
            return false;
        }

        alignas(8) uint8_t rawBytes[kMaxTrackedDescriptorBytes];
        SIZE_T bytesRead = 0;
        uint64_t keyHash = 0ull;
        if (!SafeReadCurrentProcess(nativeCpuHandlePtr, rawBytes, trackedBytes_, bytesRead) ||
            bytesRead != trackedBytes_ ||
            !HashAndCheckNonZero(rawBytes, trackedBytes_, keyHash)) {
            return false;
        }

        Shard& shard = shards_[ShardIndexForHash(keyHash)];
        if (shard.entryCount.load(std::memory_order_acquire) == 0u) {
            return false;
        }
        SrwExclusiveLock lock(shard.mutex);
        if (!shard.storage) {
            return false;
        }
        Storage& storage = *shard.storage;
        EntryList::iterator slot{};
        if (!storage.indexByKey.Find(rawBytes, trackedBytes_, keyHash, slot)) {
            return false;
        }
        if ((slot->provenance.kind != DescriptorProvenanceKind::Srv &&
             slot->provenance.kind != DescriptorProvenanceKind::Uav) ||
            slot->provenance.srvIsDeferredUmaTexture ||
            slot->provenance.srvIsTaggedFallback ||
            slot->provenance.srvResource ||
            !slot->provenance.srvLazyHandle) {
            return false;
        }
        try {
            if (slot->tier == Tier::TransientFrameBufSrv) {
                TrackTransientResourceAddLocked(storage, nativeResource);
            } else {
                UpdateResourceIndexLocked(storage, slot, nativeResource);
            }
            slot->provenance.srvResource = nativeResource;
            srvRecordEpoch_.fetch_add(1ull, std::memory_order_release);
            SyncShardAtomicCountsLocked(shard);
        } catch (...) {
            return false;
        }
        return true;
    }

    bool ReadAndResolve(UINT64 titleTableAddr, UINT descriptorIndex,
                        DescriptorProvenance& out) const noexcept
    {
        if (trackedBytes_ == 0u || descriptorStrideBytes_ == 0u || titleTableAddr == 0u) {
            ResetProvenance(out);
            RecordEarlyLookupMiss();
            return false;
        }

        const UINT64 byteOffset =
            static_cast<UINT64>(descriptorIndex) * static_cast<UINT64>(descriptorStrideBytes_);
        if (byteOffset > (std::numeric_limits<UINT64>::max)() - titleTableAddr) {
            ResetProvenance(out);
            RecordEarlyLookupMiss();
            return false;
        }

        const UINT64 readAddr = titleTableAddr + byteOffset;
        alignas(8) uint8_t rawBytes[kMaxTrackedDescriptorBytes];
        SIZE_T bytesRead = 0;
        if (!SafeReadCurrentProcess(readAddr, rawBytes, trackedBytes_, bytesRead) ||
            bytesRead != trackedBytes_) {
            ResetProvenance(out);
            RecordEarlyLookupMiss();
            return false;
        }

        return LookupBytes(rawBytes, trackedBytes_, out);
    }

    void Clear() noexcept
    {
        SetPendingRawResolveCallback(nullptr, nullptr);
        bool bumpedGlobal = false;
        bool bumpedTexture = false;
        bool bumpedBuffer = false;
        bool bumpedTransient = false;
        bool bumpedUav = false;
        for (size_t s = 0u; s < activeShardCount_; ++s) {
            std::unique_ptr<Storage> toRelease;
            {
                SrwExclusiveLock lock(shards_[s].mutex);
                if (shards_[s].storage && !shards_[s].storage->indexByKey.Empty()) {
                    const Storage& st = *shards_[s].storage;
                    if (!st.textureSrvEntries.empty() || !st.rtTextureSrvEntries.empty() ||
                        (!st.entries.empty() && textureSrvCapacity_ == 0u)) {
                        textureEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
                        bumpedTexture = true;
                    }
                    if (!st.bufferSrvEntries.empty() ||
                        (!st.entries.empty() && bufferSrvCapacity_ == 0u)) {
                        bufferEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
                        bumpedBuffer = true;
                    }
                    if (!st.transientFrameBufSrvEntries.empty()) {
                        transientEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
                        bumpedTransient = true;
                    }
                    if (!st.uavEntries.empty() ||
                        (!st.entries.empty() && uavCapacity_ == 0u)) {
                        uavEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
                        bumpedUav = true;
                    }
                    evictionEpoch_.fetch_add(1ull, std::memory_order_release);
                    bumpedGlobal = true;
                }
                toRelease = std::move(shards_[s].storage);
                SyncShardAtomicCountsLocked(shards_[s]);
            }
        }
        if (!bumpedTexture) {
            textureEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
        }
        if (!bumpedBuffer) {
            bufferEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
        }
        if (!bumpedTransient) {
            transientEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
        }
        if (!bumpedUav) {
            uavEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
        }
        if (!bumpedGlobal) {
            evictionEpoch_.fetch_add(1ull, std::memory_order_release);
        }
        srvRecordEpoch_.fetch_add(1ull, std::memory_order_release);
    }

    size_t PurgeResourceBatch(const ID3D12Resource* const* resources, size_t count) noexcept
    {
        if (!resources || count == 0u) {
            return 0u;
        }
        bool hasNonNull = false;
        for (size_t i = 0u; i < count; ++i) {
            if (resources[i] != nullptr) {
                hasNonNull = true;
                break;
            }
        }
        if (!hasNonNull) {
            return 0u;
        }

        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> toRelease;
        size_t totalRemoved = 0u;
        bool purgedTexture = false;
        bool purgedBuffer = false;
        bool purgedTransient = false;
        bool purgedUav = false;
        bool purgedGeneral = false;
        for (size_t s = 0u; s < activeShardCount_; ++s) {
            Shard& shard = shards_[s];
            if (shard.purgeableCount.load(std::memory_order_acquire) == 0u) {
                continue;
            }
            SrwExclusiveLock lock(shard.mutex);
            if (!shard.storage) {
                continue;
            }
            Storage& storage = *shard.storage;
            auto& indexByRes = storage.indexByResource;
            const bool hasResourceIndex = !indexByRes.empty();
            const bool hasAnyTransientRes =
                !storage.transientFrameBufSrvEntries.empty() &&
                (storage.transientResInlineCount > 0u || storage.transientResOverflowCount > 0u);
            if (!hasResourceIndex && !hasAnyTransientRes) {
                continue;
            }
            size_t removedInShard = 0u;
            if (hasResourceIndex) {
                for (size_t i = 0u; i < count; ++i) {
                    const ID3D12Resource* const resource = resources[i];
                    if (!resource) {
                        continue;
                    }
                    const auto range = indexByRes.equal_range(resource);
                    for (auto it = range.first; it != range.second;) {
                        const EntryList::iterator slot = it->second;
                        const Tier slotTier = slot->tier;
                        switch (slotTier) {
                        case Tier::TextureSrv:
                        case Tier::RtTextureSrv:
                            purgedTexture = true;
                            break;
                        case Tier::BufferSrv:
                            purgedBuffer = true;
                            break;
                        case Tier::TransientFrameBufSrv:
                            purgedTransient = true;
                            break;
                        case Tier::Uav:
                            purgedUav = true;
                            break;
                        case Tier::General:
                        default:
                            purgedGeneral = true;
                            break;
                        }
                        it = indexByRes.erase(it);
                        slot->hasResourceIndex = false;
                        storage.indexByKey.Erase(slot->keyHash, slot);
                        if (slot->provenance.srvResource) {
                            try {
                                toRelease.push_back(std::move(slot->provenance.srvResource));
                            } catch (...) {
                                // Fallback: remaining ComPtr drops on list erase if vector OOMs.
                            }
                        }
                        FifoForTier(storage, slotTier).erase(slot);
                        ++removedInShard;
                    }
                }
            }
            if (hasAnyTransientRes) {
                bool shouldScanTransient = false;
                for (size_t i = 0u; i < count; ++i) {
                    if (MayContainTransientResourceLocked(storage, resources[i])) {
                        shouldScanTransient = true;
                        break;
                    }
                }
                if (shouldScanTransient) {
                    auto& tfifo = storage.transientFrameBufSrvEntries;
                    for (auto slot = tfifo.begin(); slot != tfifo.end();) {
                        const EntryList::iterator cur = slot++;
                        if (cur->provenance.srvIsTaggedFallback ||
                            cur->provenance.srvIsDeferredUmaTexture) {
                            continue;
                        }
                        const ID3D12Resource* const entryRes = cur->provenance.srvResource.Get();
                        if (!entryRes) {
                            continue;
                        }
                        bool match = false;
                        for (size_t i = 0u; i < count; ++i) {
                            if (resources[i] == entryRes) {
                                match = true;
                                break;
                            }
                        }
                        if (!match) {
                            continue;
                        }
                        TrackTransientResourceRemoveLocked(storage, entryRes);
                        storage.indexByKey.Erase(cur->keyHash, cur);
                        try {
                            toRelease.push_back(std::move(cur->provenance.srvResource));
                        } catch (...) {
                        }
                        tfifo.erase(cur);
                        purgedTransient = true;
                        ++removedInShard;
                    }
                }
            }
            if (removedInShard > 0u) {
                shard.purged += static_cast<uint64_t>(removedInShard);
                totalRemoved += removedInShard;
                SyncShardAtomicCountsLocked(shard);
            }
        }
        if (totalRemoved > 0u) {
            evictionEpoch_.fetch_add(1ull, std::memory_order_release);
            if (purgedTexture || (purgedGeneral && textureSrvCapacity_ == 0u)) {
                textureEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
            }
            if (purgedBuffer || (purgedGeneral && bufferSrvCapacity_ == 0u)) {
                bufferEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
            }
            if (purgedTransient) {
                transientEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
            }
            if (purgedUav || (purgedGeneral && uavCapacity_ == 0u)) {
                uavEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
            }
        }
        return totalRemoved;
    }

    size_t PurgeResource(const ID3D12Resource* resource) noexcept
    {
        if (!resource) {
            return 0u;
        }
        return PurgeResourceBatch(&resource, 1u);
    }

    Stats GetStats() const noexcept
    {
        Stats stats{};
        for (const auto& stripe : earlyLookupMissStripes_) {
            stats.lookupMisses += stripe.value.load(std::memory_order_relaxed);
        }
        for (size_t s = 0u; s < activeShardCount_; ++s) {
            const Shard& shard = shards_[s];
            SrwSharedLock lock(shard.mutex);
            stats.recordedCbv += shard.recordedCbv.load(std::memory_order_relaxed);
            stats.recordedSrv += shard.recordedSrv.load(std::memory_order_relaxed);
            stats.recordedUav += shard.recordedUav.load(std::memory_order_relaxed);
            stats.evictions += shard.evictions;
            stats.activeEntries += shard.storage ? shard.storage->indexByKey.Size() : 0u;
            stats.purged += shard.purged;
            stats.activeBufferSrvEntries += shard.storage ? shard.storage->bufferSrvEntries.size() : 0u;
            stats.bufferSrvEvictions += shard.bufferSrvEvictions;
            stats.activeTransientBufferSrvEntries +=
                shard.storage ? shard.storage->transientFrameBufSrvEntries.size() : 0u;
            stats.transientBufferSrvEvictions += shard.transientBufferSrvEvictions;
            stats.activeUavEntries += shard.storage ? shard.storage->uavEntries.size() : 0u;
            stats.uavEvictions += shard.uavEvictions;
            stats.lookupHits += shard.lookupHits.load(std::memory_order_relaxed);
            stats.lookupMisses += shard.lookupMisses.load(std::memory_order_relaxed);
        }
        return stats;
    }

private:
    enum class Tier : uint8_t {
        General = 0,
        TextureSrv = 1,
        RtTextureSrv = 2,
        BufferSrv = 3,
        TransientFrameBufSrv = 4,
        Uav = 5,
    };

    class SrwSharedLock {
    public:
        explicit SrwSharedLock(SRWLOCK& lock) noexcept : lock_(lock) { ::AcquireSRWLockShared(&lock_); }
        ~SrwSharedLock() noexcept { ::ReleaseSRWLockShared(&lock_); }
        SrwSharedLock(const SrwSharedLock&) = delete;
        SrwSharedLock& operator=(const SrwSharedLock&) = delete;
    private:
        SRWLOCK& lock_;
    };

    class SrwExclusiveLock {
    public:
        explicit SrwExclusiveLock(SRWLOCK& lock) noexcept : lock_(lock) { ::AcquireSRWLockExclusive(&lock_); }
        ~SrwExclusiveLock() noexcept { ::ReleaseSRWLockExclusive(&lock_); }
        SrwExclusiveLock(const SrwExclusiveLock&) = delete;
        SrwExclusiveLock& operator=(const SrwExclusiveLock&) = delete;
    private:
        SRWLOCK& lock_;
    };

    struct Entry;
    using EntryList = std::list<Entry>;
    using ResourceIndexMap = std::unordered_multimap<const ID3D12Resource*, EntryList::iterator>;

    // Out-of-line cold payload allocated ONLY for deferred UMA textures (~84B saved on every
    // CBV, Buffer SRV, RT/DS texture, and materialized texture entry in the reverse map).
    struct DeferredUmaExtra {
        D3D12_RESOURCE_DESC scarlettDesc{};
        UINT64 titleAddr = 0u;
        UINT64 backingBytes = 0u;
        DXGI_FORMAT createFmt = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT viewFmt = DXGI_FORMAT_UNKNOWN;
        D3D12_RESOURCE_DIMENSION expectedDim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
    };

    struct StoredProvenance {
        Microsoft::WRL::ComPtr<ID3D12Resource> srvResource;
        std::shared_ptr<ScarlettResourceLazyHandle> srvLazyHandle;
        std::unique_ptr<DeferredUmaExtra> deferredExtra;
        UINT64 titleDestCpuHandle = 0;
        UINT64 nativeStagingCpuHandle = 0;
        UINT64 cbvTitleAddr = 0;
        UINT64 cbvDesktopGpuVa = 0;
        UINT64 srvTitleAddr = 0;
        UINT64 srvTitleByteSize = 0u;
        UINT64 srvTitleFirstElement = 0u;
        UINT64 srvResolvedOffsetBytes = 0u;
        UINT cbvTitleSize = 0;
        UINT cbvDesktopSize = 0;
        DXGI_FORMAT srvFormat = DXGI_FORMAT_UNKNOWN;
        UINT srvWidth = 0;
        UINT srvHeight = 0;
        UINT srvMostDetailedMip = 0u;
        UINT srvMipLevels = 0u;
        float srvMinLodClamp = 0.0f;
        UINT srvTitleNumElements = 0u;
        UINT srvTitleStride = 0u;
        UINT uavFirstWSlice = 0u;
        UINT uavWSize = 0u;
        UINT srvComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        uint16_t srvBufferFlags = 0u;
        uint16_t uavDepth = 0u;
        uint8_t descriptorBytes = 0u;
        uint8_t srvDimension = 0u;
        DescriptorProvenanceKind kind = DescriptorProvenanceKind::Unknown;
        bool srvIsTaggedFallback = false;
        bool srvIsDeferredUmaTexture = false;

        static inline bool ResourceDescEqual(const D3D12_RESOURCE_DESC& a,
                                             const D3D12_RESOURCE_DESC& b) noexcept
        {
            static_assert(sizeof(D3D12_RESOURCE_DESC) == 56u, "Unexpected D3D12_RESOURCE_DESC size");
            uint64_t aw[7], bw[7];
            std::memcpy(aw, &a, sizeof(aw));
            std::memcpy(bw, &b, sizeof(bw));
            return ((aw[0] ^ bw[0]) | (aw[1] ^ bw[1]) | (aw[2] ^ bw[2]) |
                    (aw[3] ^ bw[3]) | (aw[4] ^ bw[4]) | (aw[5] ^ bw[5]) |
                    (aw[6] ^ bw[6])) == 0ull;
        }

        static inline bool ResourceDescNonZero(const D3D12_RESOURCE_DESC& d) noexcept
        {
            static_assert(sizeof(D3D12_RESOURCE_DESC) == 56u, "Unexpected D3D12_RESOURCE_DESC size");
            uint64_t w[7];
            std::memcpy(w, &d, sizeof(w));
            return (w[0] | w[1] | w[2] | w[3] | w[4] | w[5] | w[6]) != 0ull;
        }

        static bool HasDeferredUmaData(const DescriptorProvenance& p) noexcept
        {
            if (p.srvIsDeferredUmaTexture ||
                p.srvDeferredTitleAddr != 0u ||
                p.srvDeferredBackingBytes != 0u ||
                p.srvDeferredCreateFmt != DXGI_FORMAT_UNKNOWN ||
                p.srvDeferredViewFmt != DXGI_FORMAT_UNKNOWN ||
                p.srvDeferredExpectedDim != D3D12_RESOURCE_DIMENSION_UNKNOWN) {
                return true;
            }
            return ResourceDescNonZero(p.srvDeferredScarlettDesc);
        }

        bool SemanticMatches(const DescriptorProvenance& p, UINT trackedBytes,
                             UINT64 fallbackNativeHandle) const noexcept
        {
            if (kind != p.kind ||
                srvResource.Get() != p.srvResource.Get() ||
                srvLazyHandle.get() != p.srvLazyHandle.get() ||
                srvIsDeferredUmaTexture != p.srvIsDeferredUmaTexture ||
                srvIsTaggedFallback != p.srvIsTaggedFallback) {
                return false;
            }
            // Preserve nativeStagingCpuHandle fidelity for unmaterialized lazy handles
            // (consumed by TryAttachMaterializedResource).
            if (srvLazyHandle && !srvResource) {
                const UINT64 effectiveNative =
                    p.nativeStagingCpuHandle ? p.nativeStagingCpuHandle : fallbackNativeHandle;
                if (nativeStagingCpuHandle != effectiveNative) {
                    return false;
                }
            }
            const UINT effectiveDescBytes = p.descriptorBytes ? p.descriptorBytes : trackedBytes;
            if (descriptorBytes != static_cast<uint8_t>((std::min)(effectiveDescBytes, UINT{255u})) ||
                cbvTitleAddr != p.cbvTitleAddr ||
                cbvDesktopGpuVa != p.cbvDesktopGpuVa ||
                cbvTitleSize != p.cbvTitleSize ||
                cbvDesktopSize != p.cbvDesktopSize ||
                srvTitleAddr != p.srvTitleAddr ||
                srvTitleByteSize != p.srvTitleByteSize ||
                srvTitleFirstElement != p.srvTitleFirstElement ||
                srvResolvedOffsetBytes != p.srvResolvedOffsetBytes ||
                srvFormat != p.srvFormat ||
                srvDimension != static_cast<uint8_t>(p.srvDimension) ||
                srvWidth != p.srvWidth ||
                srvHeight != p.srvHeight ||
                srvMostDetailedMip != p.srvMostDetailedMip ||
                srvMipLevels != p.srvMipLevels ||
                [&]() noexcept {
                    uint32_t aBits = 0u;
                    uint32_t bBits = 0u;
                    std::memcpy(&aBits, &srvMinLodClamp, sizeof(aBits));
                    std::memcpy(&bBits, &p.srvMinLodClamp, sizeof(bBits));
                    return aBits != bBits;
                }() ||
                srvTitleNumElements != p.srvTitleNumElements ||
                srvTitleStride != p.srvTitleStride ||
                srvBufferFlags != static_cast<uint16_t>(p.srvBufferFlags) ||
                uavDepth != static_cast<uint16_t>((std::min)(p.uavDepth, UINT{0xFFFFu})) ||
                uavFirstWSlice != p.uavFirstWSlice ||
                uavWSize != p.uavWSize ||
                srvComponentMapping != p.srvComponentMapping) {
                return false;
            }
            const bool hasDeferred = HasDeferredUmaData(p);
            if (hasDeferred != (deferredExtra != nullptr)) {
                return false;
            }
            if (hasDeferred) {
                if (deferredExtra->titleAddr != p.srvDeferredTitleAddr ||
                    deferredExtra->backingBytes != p.srvDeferredBackingBytes ||
                    deferredExtra->createFmt != p.srvDeferredCreateFmt ||
                    deferredExtra->viewFmt != p.srvDeferredViewFmt ||
                    deferredExtra->expectedDim != p.srvDeferredExpectedDim ||
                    !ResourceDescEqual(deferredExtra->scarlettDesc, p.srvDeferredScarlettDesc)) {
                    return false;
                }
            }
            return true;
        }

        void AssignFromPublic(
            const DescriptorProvenance& p,
            UINT trackedBytes,
            UINT64 fallbackNativeHandle,
            Microsoft::WRL::ComPtr<ID3D12Resource>& outOldResource,
            std::shared_ptr<ScarlettResourceLazyHandle>& outOldLazy,
            std::unique_ptr<DeferredUmaExtra>& outOldDeferred)
        {
            const bool needsDeferred = HasDeferredUmaData(p);
            if (needsDeferred) {
                if (!deferredExtra) {
                    deferredExtra = std::make_unique<DeferredUmaExtra>();
                }
                deferredExtra->scarlettDesc = p.srvDeferredScarlettDesc;
                deferredExtra->titleAddr = p.srvDeferredTitleAddr;
                deferredExtra->backingBytes = p.srvDeferredBackingBytes;
                deferredExtra->createFmt = p.srvDeferredCreateFmt;
                deferredExtra->viewFmt = p.srvDeferredViewFmt;
                deferredExtra->expectedDim = p.srvDeferredExpectedDim;
            } else if (deferredExtra) {
                outOldDeferred = std::move(deferredExtra);
            }

            if (srvResource.Get() != p.srvResource.Get()) {
                outOldResource = std::move(srvResource);
                srvResource = p.srvResource;
            }
            if (srvLazyHandle.get() != p.srvLazyHandle.get()) {
                outOldLazy = std::move(srvLazyHandle);
                srvLazyHandle = p.srvLazyHandle;
            }

            titleDestCpuHandle = p.titleDestCpuHandle;
            nativeStagingCpuHandle = p.nativeStagingCpuHandle ? p.nativeStagingCpuHandle : fallbackNativeHandle;
            cbvTitleAddr = p.cbvTitleAddr;
            cbvDesktopGpuVa = p.cbvDesktopGpuVa;
            srvTitleAddr = p.srvTitleAddr;
            srvTitleByteSize = p.srvTitleByteSize;
            srvTitleFirstElement = p.srvTitleFirstElement;
            srvResolvedOffsetBytes = p.srvResolvedOffsetBytes;
            const UINT effectiveDescBytes = p.descriptorBytes ? p.descriptorBytes : trackedBytes;
            descriptorBytes = static_cast<uint8_t>((std::min)(effectiveDescBytes, UINT{255u}));
            cbvTitleSize = p.cbvTitleSize;
            cbvDesktopSize = p.cbvDesktopSize;
            srvFormat = p.srvFormat;
            srvDimension = static_cast<uint8_t>(p.srvDimension);
            srvWidth = p.srvWidth;
            srvHeight = p.srvHeight;
            srvMostDetailedMip = p.srvMostDetailedMip;
            srvMipLevels = p.srvMipLevels;
            srvMinLodClamp = p.srvMinLodClamp;
            srvTitleNumElements = p.srvTitleNumElements;
            srvTitleStride = p.srvTitleStride;
            srvBufferFlags = static_cast<uint16_t>(p.srvBufferFlags);
            uavDepth = static_cast<uint16_t>((std::min)(p.uavDepth, UINT{0xFFFFu}));
            uavFirstWSlice = p.uavFirstWSlice;
            uavWSize = p.uavWSize;
            srvComponentMapping = p.srvComponentMapping;
            kind = p.kind;
            srvIsTaggedFallback = p.srvIsTaggedFallback;
            srvIsDeferredUmaTexture = p.srvIsDeferredUmaTexture;
        }

        void ToPublicSwapOld(
            DescriptorProvenance& out,
            Microsoft::WRL::ComPtr<ID3D12Resource>& outOldResource,
            std::shared_ptr<ScarlettResourceLazyHandle>& outOldLazy) const noexcept
        {
            // Assigns every field of DescriptorProvenance so callers do not need to pre-zero out.
            // Swaps displaced smart pointers out so COM Release / shared_ptr destruction
            // runs outside the shard lock, and skips refcount traffic when pointers match.
            if (out.srvResource.Get() != srvResource.Get()) {
                outOldResource = std::move(out.srvResource);
                out.srvResource = srvResource;
            }
            if (out.srvLazyHandle.get() != srvLazyHandle.get()) {
                outOldLazy = std::move(out.srvLazyHandle);
                out.srvLazyHandle = srvLazyHandle;
            }
            out.titleDestCpuHandle = titleDestCpuHandle;
            out.nativeStagingCpuHandle = nativeStagingCpuHandle;
            out.cbvTitleAddr = cbvTitleAddr;
            out.cbvDesktopGpuVa = cbvDesktopGpuVa;
            out.srvTitleAddr = srvTitleAddr;
            out.srvTitleByteSize = srvTitleByteSize;
            out.srvTitleFirstElement = srvTitleFirstElement;
            out.srvResolvedOffsetBytes = srvResolvedOffsetBytes;
            out.descriptorBytes = static_cast<UINT>(descriptorBytes);
            out.cbvTitleSize = cbvTitleSize;
            out.cbvDesktopSize = cbvDesktopSize;
            out.srvFormat = srvFormat;
            out.srvDimension = static_cast<D3D12_SRV_DIMENSION>(srvDimension);
            out.srvWidth = srvWidth;
            out.srvHeight = srvHeight;
            out.srvMostDetailedMip = srvMostDetailedMip;
            out.srvMipLevels = srvMipLevels;
            out.srvMinLodClamp = srvMinLodClamp;
            out.srvTitleNumElements = srvTitleNumElements;
            out.srvTitleStride = srvTitleStride;
            out.srvBufferFlags = static_cast<UINT>(srvBufferFlags);
            out.uavDepth = static_cast<UINT>(uavDepth);
            out.uavFirstWSlice = uavFirstWSlice;
            out.uavWSize = uavWSize;
            out.srvComponentMapping = srvComponentMapping;
            out.kind = kind;
            out.srvIsTaggedFallback = srvIsTaggedFallback;
            out.srvIsDeferredUmaTexture = srvIsDeferredUmaTexture;
            if (deferredExtra) {
                out.srvDeferredScarlettDesc = deferredExtra->scarlettDesc;
                out.srvDeferredTitleAddr = deferredExtra->titleAddr;
                out.srvDeferredBackingBytes = deferredExtra->backingBytes;
                out.srvDeferredCreateFmt = deferredExtra->createFmt;
                out.srvDeferredViewFmt = deferredExtra->viewFmt;
                out.srvDeferredExpectedDim = deferredExtra->expectedDim;
            } else {
                out.srvDeferredScarlettDesc = D3D12_RESOURCE_DESC{};
                out.srvDeferredTitleAddr = 0u;
                out.srvDeferredBackingBytes = 0u;
                out.srvDeferredCreateFmt = DXGI_FORMAT_UNKNOWN;
                out.srvDeferredViewFmt = DXGI_FORMAT_UNKNOWN;
                out.srvDeferredExpectedDim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
            }
        }

        void ToLightView(EvictionEpochKind epochKind, LightProvenanceView& out) const noexcept
        {
            out.srvResourceRaw = srvResource.Get();
            out.titleDestCpuHandle = titleDestCpuHandle;
            out.nativeStagingCpuHandle = nativeStagingCpuHandle;
            out.cbvTitleAddr = cbvTitleAddr;
            out.cbvDesktopGpuVa = cbvDesktopGpuVa;
            out.srvTitleAddr = srvTitleAddr;
            out.srvTitleByteSize = srvTitleByteSize;
            out.srvResolvedOffsetBytes = srvResolvedOffsetBytes;
            out.cbvTitleSize = cbvTitleSize;
            out.cbvDesktopSize = cbvDesktopSize;
            out.srvFormat = srvFormat;
            out.srvDimension = static_cast<D3D12_SRV_DIMENSION>(srvDimension);
            out.srvWidth = srvWidth;
            out.srvHeight = srvHeight;
            out.srvTitleNumElements = srvTitleNumElements;
            out.srvTitleStride = srvTitleStride;
            out.srvBufferFlags = static_cast<UINT>(srvBufferFlags);
            out.kind = kind;
            out.epochKind = epochKind;
            out.hasLazyHandle = (srvLazyHandle != nullptr);
            out.srvIsTaggedFallback = srvIsTaggedFallback;
            out.srvIsDeferredUmaTexture = srvIsDeferredUmaTexture;
        }
    };
    static_assert(sizeof(StoredProvenance) <= 160u,
                  "StoredProvenance must remain compact for non-deferred entries");

    struct Entry {
        // Hot HasBytes/Find fields packed into the first 64 bytes (for 32B descriptors)
        // so existence checks touch only one cache line of Entry.
        uint64_t keyHash = 0ull;
        uint8_t keyLen = 0u;
        Tier tier = Tier::General;
        DescriptorProvenanceKind hotKind = DescriptorProvenanceKind::Unknown;
        bool hasResourceIndex = false;
        mutable std::atomic<bool> referenced{false};
        alignas(8) std::array<uint8_t, kMaxTrackedDescriptorBytes> keyBytes{};
        StoredProvenance provenance{};
        ResourceIndexMap::iterator resourceIndexIt{};

        Entry() = default;
        Entry(const uint8_t* rawBytes, UINT len, uint64_t h, Tier t,
              DescriptorProvenanceKind k) noexcept
            : keyHash(h),
              keyLen(static_cast<uint8_t>(len)),
              tier(t),
              hotKind(k)
        {
            std::memcpy(keyBytes.data(), rawBytes, len);
        }
    };

    // Compact open-addressed flat hash table with 1-byte fingerprint tags and
    // tombstone-free backward-shift deletion. Eliminates std::unordered_map node
    // heap allocations and double hashing on hot LookupBytes/HasBytes/RecordFromBytes.
    class FlatKeyIndex {
    public:
        size_t Size() const noexcept { return count_; }
        bool Empty() const noexcept { return count_ == 0u; }

        __forceinline bool Find(const uint8_t* rawBytes, UINT len, uint64_t h,
                                EntryList::iterator& outIt) const noexcept
        {
            if (cap_ == 0u) {
                return false;
            }
            const uint8_t tag = TagForHash(h);
            size_t idx = static_cast<size_t>(h) & mask_;
            for (;;) {
                const uint8_t c = ctrl_[idx];
                if (c == 0u) {
                    return false;
                }
                if (c == tag && slots_[idx].hash == h) {
                    const Entry& e = *slots_[idx].it;
                    if (e.keyLen == len && BytesEqual(e.keyBytes.data(), rawBytes, len)) {
                        outIt = slots_[idx].it;
                        return true;
                    }
                }
                idx = (idx + 1u) & mask_;
            }
        }

        void InsertNew(uint64_t h, EntryList::iterator it)
        {
            if (cap_ == 0u) {
                Rehash(32u);
            } else if ((count_ + 1u) * 10u > cap_ * 6u) {
                Rehash(cap_ * 2u);
            }
            InsertIntoExisting(h, it);
        }

        void ReserveInitial(size_t initialCap)
        {
            if (cap_ == 0u && initialCap >= 32u) {
                Rehash(initialCap);
            }
        }

        void Erase(uint64_t h, EntryList::iterator targetIt) noexcept
        {
            if (cap_ == 0u || count_ == 0u) {
                return;
            }
            const uint8_t tag = TagForHash(h);
            size_t idx = static_cast<size_t>(h) & mask_;
            for (;;) {
                const uint8_t c = ctrl_[idx];
                if (c == 0u) {
                    return;
                }
                if (c == tag && slots_[idx].hash == h && slots_[idx].it == targetIt) {
                    break;
                }
                idx = (idx + 1u) & mask_;
            }
            size_t hole = idx;
            size_t cur = (hole + 1u) & mask_;
            while (ctrl_[cur] != 0u) {
                const size_t home = static_cast<size_t>(slots_[cur].hash) & mask_;
                if (((hole - home) & mask_) < ((cur - home) & mask_)) {
                    ctrl_[hole] = ctrl_[cur];
                    slots_[hole] = slots_[cur];
                    hole = cur;
                }
                cur = (cur + 1u) & mask_;
            }
            ctrl_[hole] = 0u;
            slots_[hole] = Slot{};
            --count_;
        }

        void ReplaceKey(uint64_t oldHash, EntryList::iterator targetIt, uint64_t newHash) noexcept
        {
            Erase(oldHash, targetIt);
            InsertIntoExisting(newHash, targetIt);
        }

    private:
        struct Slot {
            uint64_t hash = 0ull;
            EntryList::iterator it{};
        };

        static constexpr uint8_t TagForHash(uint64_t h) noexcept
        {
            return static_cast<uint8_t>((h >> 57) | 0x80u);
        }

        static __forceinline bool BytesEqual(const uint8_t* a, const uint8_t* b, UINT len) noexcept
        {
            if (len == 32u) {
                uint64_t a0, a1, a2, a3, b0, b1, b2, b3;
                std::memcpy(&a0, a + 0u, 8u);
                std::memcpy(&b0, b + 0u, 8u);
                std::memcpy(&a1, a + 8u, 8u);
                std::memcpy(&b1, b + 8u, 8u);
                std::memcpy(&a2, a + 16u, 8u);
                std::memcpy(&b2, b + 16u, 8u);
                std::memcpy(&a3, a + 24u, 8u);
                std::memcpy(&b3, b + 24u, 8u);
                return ((a0 ^ b0) | (a1 ^ b1) | (a2 ^ b2) | (a3 ^ b3)) == 0ull;
            }
            if (len == 64u) {
                uint64_t a0, a1, a2, a3, a4, a5, a6, a7;
                uint64_t b0, b1, b2, b3, b4, b5, b6, b7;
                std::memcpy(&a0, a + 0u, 8u);  std::memcpy(&b0, b + 0u, 8u);
                std::memcpy(&a1, a + 8u, 8u);  std::memcpy(&b1, b + 8u, 8u);
                std::memcpy(&a2, a + 16u, 8u); std::memcpy(&b2, b + 16u, 8u);
                std::memcpy(&a3, a + 24u, 8u); std::memcpy(&b3, b + 24u, 8u);
                if (((a0 ^ b0) | (a1 ^ b1) | (a2 ^ b2) | (a3 ^ b3)) != 0ull) {
                    return false;
                }
                std::memcpy(&a4, a + 32u, 8u); std::memcpy(&b4, b + 32u, 8u);
                std::memcpy(&a5, a + 40u, 8u); std::memcpy(&b5, b + 40u, 8u);
                std::memcpy(&a6, a + 48u, 8u); std::memcpy(&b6, b + 48u, 8u);
                std::memcpy(&a7, a + 56u, 8u); std::memcpy(&b7, b + 56u, 8u);
                return ((a4 ^ b4) | (a5 ^ b5) | (a6 ^ b6) | (a7 ^ b7)) == 0ull;
            }
            UINT off = 0u;
            uint64_t diff = 0ull;
            while (off + 8u <= len) {
                uint64_t va = 0ull, vb = 0ull;
                std::memcpy(&va, a + off, 8u);
                std::memcpy(&vb, b + off, 8u);
                diff |= (va ^ vb);
                off += 8u;
            }
            if (off < len) {
                uint64_t va = 0ull, vb = 0ull;
                std::memcpy(&va, a + off, len - off);
                std::memcpy(&vb, b + off, len - off);
                diff |= (va ^ vb);
            }
            return diff == 0ull;
        }

        void InsertIntoExisting(uint64_t h, EntryList::iterator it) noexcept
        {
            const uint8_t tag = TagForHash(h);
            size_t idx = static_cast<size_t>(h) & mask_;
            while (ctrl_[idx] != 0u) {
                idx = (idx + 1u) & mask_;
            }
            ctrl_[idx] = tag;
            slots_[idx] = Slot{h, it};
            ++count_;
        }

        void Rehash(size_t newCap)
        {
            std::vector<uint8_t> newCtrl(newCap, 0u);
            std::vector<Slot> newSlots(newCap);
            const size_t newMask = newCap - 1u;
            for (size_t i = 0u; i < cap_; ++i) {
                if (ctrl_[i] == 0u) {
                    continue;
                }
                size_t idx = static_cast<size_t>(slots_[i].hash) & newMask;
                while (newCtrl[idx] != 0u) {
                    idx = (idx + 1u) & newMask;
                }
                newCtrl[idx] = ctrl_[i];
                newSlots[idx] = slots_[i];
            }
            ctrl_.swap(newCtrl);
            slots_.swap(newSlots);
            cap_ = newCap;
            mask_ = newMask;
        }

        std::vector<uint8_t> ctrl_;
        std::vector<Slot> slots_;
        size_t cap_ = 0u;
        size_t mask_ = 0u;
        size_t count_ = 0u;
    };

    struct Storage {
        static constexpr size_t kMaxInlineTransientResources = 8u;
        struct TransientResCount {
            const ID3D12Resource* resource = nullptr;
            size_t count = 0u;
        };

        EntryList entries;
        EntryList textureSrvEntries;
        EntryList rtTextureSrvEntries;
        EntryList bufferSrvEntries;
        EntryList transientFrameBufSrvEntries;
        EntryList uavEntries;
        FlatKeyIndex indexByKey;
        ResourceIndexMap indexByResource;
        std::array<TransientResCount, kMaxInlineTransientResources> transientResInline{};
        size_t transientResInlineCount = 0u;
        size_t transientResOverflowCount = 0u;
    };

    struct alignas(64) Shard {
        mutable SRWLOCK mutex = SRWLOCK_INIT;
        std::unique_ptr<Storage> storage;
        std::atomic<uint32_t> entryCount{0u};
        std::atomic<uint32_t> purgeableCount{0u};
        uint64_t evictions = 0;
        uint64_t bufferSrvEvictions = 0;
        uint64_t transientBufferSrvEvictions = 0;
        uint64_t uavEvictions = 0;
        uint64_t purged = 0;
        alignas(64) mutable std::atomic<uint64_t> lookupHits{0};
        mutable std::atomic<uint64_t> lookupMisses{0};
        alignas(64) mutable std::atomic<uint64_t> recordedCbv{0};
        mutable std::atomic<uint64_t> recordedSrv{0};
        mutable std::atomic<uint64_t> recordedUav{0};
    };

    struct alignas(64) AlignedAtomicU64 {
        mutable std::atomic<uint64_t> value{0ull};
    };

    static constexpr size_t kEarlyMissStripeCount = 16u;

    void RecordEarlyLookupMiss() const noexcept
    {
        static thread_local const size_t s_stripe =
            (static_cast<size_t>(::GetCurrentThreadId()) * 0x9E3779B9u >> 28u) &
            (kEarlyMissStripeCount - 1u);
        earlyLookupMissStripes_[s_stripe].value.fetch_add(1u, std::memory_order_relaxed);
    }

    static inline void SyncShardAtomicCountsLocked(Shard& shard) noexcept
    {
        if (!shard.storage) {
            shard.entryCount.store(0u, std::memory_order_release);
            shard.purgeableCount.store(0u, std::memory_order_release);
            return;
        }
        const Storage& st = *shard.storage;
        shard.entryCount.store(static_cast<uint32_t>(st.indexByKey.Size()), std::memory_order_release);
        const size_t purgeable =
            st.indexByResource.size() +
            (st.transientFrameBufSrvEntries.empty()
                ? 0u
                : (st.transientResInlineCount + st.transientResOverflowCount));
        shard.purgeableCount.store(static_cast<uint32_t>(purgeable), std::memory_order_release);
    }

    size_t InitialIndexCapacityForShard(size_t shardIndex) const noexcept
    {
        const size_t perShardTotal =
            ShardCapacityForTier(Tier::General, shardIndex) +
            ShardCapacityForTier(Tier::TextureSrv, shardIndex) +
            ShardCapacityForTier(Tier::RtTextureSrv, shardIndex) +
            ShardCapacityForTier(Tier::BufferSrv, shardIndex) +
            ShardCapacityForTier(Tier::TransientFrameBufSrv, shardIndex) +
            ShardCapacityForTier(Tier::Uav, shardIndex);
        if (perShardTotal <= 32u) {
            return 32u;
        }
        if (perShardTotal <= 128u) {
            return 64u;
        }
        return 256u;
    }

    static inline void ResetProvenance(DescriptorProvenance& out) noexcept
    {
        if (out.srvResource) {
            out.srvResource.Reset();
        }
        if (out.srvLazyHandle) {
            out.srvLazyHandle.reset();
        }
        constexpr size_t kPodOffset = offsetof(DescriptorProvenance, srvDeferredScarlettDesc);
        std::memset(reinterpret_cast<uint8_t*>(&out) + kPodOffset, 0,
                    sizeof(DescriptorProvenance) - kPodOffset);
        out.srvComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    }

    static void IncrementRecordedCounter(Shard& shard, DescriptorProvenanceKind kind) noexcept
    {
        switch (kind) {
        case DescriptorProvenanceKind::Cbv:
            shard.recordedCbv.fetch_add(1u, std::memory_order_relaxed);
            break;
        case DescriptorProvenanceKind::Srv:
            shard.recordedSrv.fetch_add(1u, std::memory_order_relaxed);
            break;
        case DescriptorProvenanceKind::Uav:
            shard.recordedUav.fetch_add(1u, std::memory_order_relaxed);
            break;
        case DescriptorProvenanceKind::Unknown:
        default:
            break;
        }
    }

    static __forceinline uint64_t Wymix64(uint64_t a, uint64_t b) noexcept
    {
#if defined(_MSC_VER) && defined(_M_X64)
        uint64_t hi = 0ull;
        const uint64_t lo = _umul128(a, b, &hi);
        return lo ^ hi;
#else
        uint64_t h = (a ^ b) * 0xbf58476d1ce4e5b9ull;
        h ^= h >> 30;
        h *= 0x94d049bb133111ebull;
        return h ^ (h >> 31);
#endif
    }

    static __forceinline bool HashAndCheckNonZero(const void* data, UINT byteCount, uint64_t& outHash) noexcept
    {
        const auto* p = static_cast<const uint8_t*>(data);
        if (byteCount == 32u) {
            uint64_t w0, w1, w2, w3;
            std::memcpy(&w0, p + 0u, 8u);
            std::memcpy(&w1, p + 8u, 8u);
            std::memcpy(&w2, p + 16u, 8u);
            std::memcpy(&w3, p + 24u, 8u);
            if ((w0 | w1 | w2 | w3) == 0ull) {
                return false;
            }
            const uint64_t h0 = Wymix64(w0 ^ 0xa0761d6478bd642full, 0xe7037ed1a0b428dbull);
            const uint64_t h1 = Wymix64(w1 ^ 0x8ebc6af09c88c6e3ull, 0x589965cc75374cc3ull);
            const uint64_t h2 = Wymix64(w2 ^ 0x1d8e4e27c47d124full, 0xbf58476d1ce4e5b9ull);
            const uint64_t h3 = Wymix64(w3 ^ 0x9e3779b97f4a7c15ull, 0x94d049bb133111ebull);
            outHash = Wymix64((h0 + h1) ^ 0x517cc1b727220a95ull,
                              (h2 + h3) ^ 0x9e3779b97f4a7c15ull);
            return true;
        }
        if (byteCount == 64u) {
            uint64_t w0, w1, w2, w3, w4, w5, w6, w7;
            std::memcpy(&w0, p + 0u, 8u);
            std::memcpy(&w1, p + 8u, 8u);
            std::memcpy(&w2, p + 16u, 8u);
            std::memcpy(&w3, p + 24u, 8u);
            std::memcpy(&w4, p + 32u, 8u);
            std::memcpy(&w5, p + 40u, 8u);
            std::memcpy(&w6, p + 48u, 8u);
            std::memcpy(&w7, p + 56u, 8u);
            if ((w0 | w1 | w2 | w3 | w4 | w5 | w6 | w7) == 0ull) {
                return false;
            }
            const uint64_t h0 = Wymix64(w0 ^ 0xa0761d6478bd642full, 0xe7037ed1a0b428dbull);
            const uint64_t h1 = Wymix64(w1 ^ 0x8ebc6af09c88c6e3ull, 0x589965cc75374cc3ull);
            const uint64_t h2 = Wymix64(w2 ^ 0x1d8e4e27c47d124full, 0xbf58476d1ce4e5b9ull);
            const uint64_t h3 = Wymix64(w3 ^ 0x9e3779b97f4a7c15ull, 0x94d049bb133111ebull);
            const uint64_t h4 = Wymix64(w4 ^ 0x2d358dccaa6c78a5ull, 0xff51afd7ed558ccdull);
            const uint64_t h5 = Wymix64(w5 ^ 0x517cc1b727220a95ull, 0xc4ceb9fe1a85ec53ull);
            const uint64_t h6 = Wymix64(w6 ^ 0x94d049bb133111ebull, 0xa0761d6478bd642full);
            const uint64_t h7 = Wymix64(w7 ^ 0xbf58476d1ce4e5b9ull, 0x8ebc6af09c88c6e3ull);
            outHash = Wymix64((h0 + h1 + h4 + h5) ^ 0x517cc1b727220a95ull,
                              (h2 + h3 + h6 + h7) ^ 0x9e3779b97f4a7c15ull);
            return true;
        }
        uint64_t nonZero = 0ull;
        uint64_t h = 0x9e3779b97f4a7c15ull ^ static_cast<uint64_t>(byteCount);
        UINT off = 0u;
        while (off + 8u <= byteCount) {
            uint64_t w = 0ull;
            std::memcpy(&w, p + off, 8u);
            nonZero |= w;
            h = Wymix64(h ^ w, 0xe7037ed1a0b428dbull);
            off += 8u;
        }
        if (off < byteCount) {
            uint64_t tail = 0ull;
            std::memcpy(&tail, p + off, byteCount - off);
            nonZero |= tail;
            h = Wymix64(h ^ tail, 0x94d049bb133111ebull);
        }
        if (nonZero == 0ull) {
            return false;
        }
        outHash = Wymix64(h ^ 0xa0761d6478bd642full, 0x589965cc75374cc3ull);
        return true;
    }

    size_t ShardIndexForHash(uint64_t h) const noexcept
    {
        return static_cast<size_t>((h >> 48) & shardMask_);
    }

    size_t ShardCapacityForTier(Tier tier, size_t shardIndex) const noexcept
    {
        const size_t total = CapacityForTier(tier);
        if (total == 0u) {
            return 0u;
        }
        if (activeShardCount_ <= 1u) {
            return total;
        }
        const size_t base = total / activeShardCount_;
        const size_t rem = total % activeShardCount_;
        return (std::max)(size_t{1u}, base + (shardIndex < rem ? 1u : 0u));
    }

    static constexpr bool IsTextureResourceDimension(D3D12_RESOURCE_DIMENSION dim) noexcept
    {
        switch (dim) {
        case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
            return true;
        default:
            return false;
        }
    }

    static constexpr bool IsTextureSrvDimension(D3D12_SRV_DIMENSION dim) noexcept
    {
        switch (dim) {
        case D3D12_SRV_DIMENSION_TEXTURE1D:
        case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
        case D3D12_SRV_DIMENSION_TEXTURE2D:
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
        case D3D12_SRV_DIMENSION_TEXTURE2DMS:
        case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
        case D3D12_SRV_DIMENSION_TEXTURE3D:
        case D3D12_SRV_DIMENSION_TEXTURECUBE:
        case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
            return true;
        default:
            return false;
        }
    }

    bool TryResolvePendingRawToken(const void* descriptorBytesPtr, UINT byteCount,
                                   DescriptorProvenanceKind expectedKind,
                                   DescriptorProvenance& out) const noexcept
    {
        if (pendingResolveFn_.load(std::memory_order_acquire) == nullptr) {
            return false;
        }
        bool pendingIsUav = false;
        if (!IsPendingRawMirrorTokenBytes(descriptorBytesPtr, byteCount, pendingIsUav)) {
            return false;
        }
        const DescriptorProvenanceKind pKind =
            pendingIsUav ? DescriptorProvenanceKind::Uav : DescriptorProvenanceKind::Srv;
        if (expectedKind != DescriptorProvenanceKind::Unknown && expectedKind != pKind) {
            return false;
        }
        PendingRawResolveFn fn = nullptr;
        void* ctx = nullptr;
        {
            SrwSharedLock lock(pendingResolveLock_);
            fn = pendingResolveFn_.load(std::memory_order_relaxed);
            ctx = pendingResolveCtx_;
        }
        if (!fn) {
            return false;
        }
        return fn(ctx, descriptorBytesPtr, byteCount, out);
    }

    static constexpr bool IsRtDsUavDesc(const D3D12_RESOURCE_DESC& desc, DXGI_FORMAT viewFormat) noexcept
    {
        constexpr D3D12_RESOURCE_FLAGS kRtDsUavFlags =
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
            D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if ((desc.Flags & kRtDsUavFlags) != 0) {
            return true;
        }
        // Protect Scaleform A8_UNORM glyph atlases from world texture streaming eviction.
        return desc.Format == DXGI_FORMAT_A8_UNORM ||
               viewFormat == DXGI_FORMAT_A8_UNORM;
    }

    static bool IsTransientFrameBufferSrv(const DescriptorProvenance& prov) noexcept
    {
        if (prov.srvTitleStride == 48u) {
            return false;
        }
        if (prov.srvTitleByteSize >= kTransientFrameBufMinBytes) {
            return true;
        }
        if (!prov.srvIsTaggedFallback && prov.srvResource) {
            if (prov.srvWidth != 0u) {
                return static_cast<UINT64>(prov.srvWidth) >= kTransientFrameBufMinBytes;
            }
            if (prov.srvResource->GetDesc().Width >= kTransientFrameBufMinBytes) {
                return true;
            }
        }
        return false;
    }

    Tier DetermineTier(const DescriptorProvenance& prov) const noexcept
    {
        if (prov.kind == DescriptorProvenanceKind::Uav) {
            return (uavCapacity_ != 0u) ? Tier::Uav : Tier::General;
        }
        if (prov.kind != DescriptorProvenanceKind::Srv) {
            return Tier::General;
        }
        if (prov.srvIsDeferredUmaTexture) {
            if (rtTextureSrvCapacity_ != 0u &&
                prov.srvFormat == DXGI_FORMAT_A8_UNORM &&
                (prov.srvResource || prov.srvLazyHandle)) {
                return Tier::RtTextureSrv;
            }
            return (textureSrvCapacity_ != 0u) ? Tier::TextureSrv : Tier::General;
        }
        if (prov.srvDimension == D3D12_SRV_DIMENSION_BUFFER) {
            if (bufferSrvCapacity_ > 0u) {
                if (transientBufferSrvCapacity_ > 0u && IsTransientFrameBufferSrv(prov)) {
                    return Tier::TransientFrameBufSrv;
                }
                return Tier::BufferSrv;
            }
            return Tier::General;
        }
        if (textureSrvCapacity_ == 0u && rtTextureSrvCapacity_ == 0u) {
            return Tier::General;
        }
        if (!prov.srvResource && !prov.srvLazyHandle) {
            return Tier::General;
        }
        if (prov.srvCachedRtDsUavFlags == 2u) {
            if (rtTextureSrvCapacity_ != 0u) {
                return Tier::RtTextureSrv;
            }
            return (textureSrvCapacity_ != 0u) ? Tier::TextureSrv : Tier::General;
        }
        if (prov.srvCachedRtDsUavFlags == 1u) {
            if (rtTextureSrvCapacity_ != 0u && prov.srvFormat == DXGI_FORMAT_A8_UNORM) {
                return Tier::RtTextureSrv;
            }
            return (textureSrvCapacity_ != 0u) ? Tier::TextureSrv : Tier::General;
        }
        if (IsTextureSrvDimension(prov.srvDimension)) {
            if (rtTextureSrvCapacity_ == 0u) {
                return (textureSrvCapacity_ != 0u) ? Tier::TextureSrv : Tier::General;
            }
            if (prov.srvFormat == DXGI_FORMAT_A8_UNORM) {
                return Tier::RtTextureSrv;
            }
        }
        D3D12_RESOURCE_DESC desc{};
        if (prov.srvResource) {
            desc = prov.srvResource->GetDesc();
        } else if (prov.srvLazyHandle) {
            if (auto strong = prov.srvLazyHandle->AcquireStrong()) {
                desc = strong->PlannedNativeDesc();
            } else {
                return Tier::General;
            }
        } else {
            return Tier::General;
        }
        if (!IsTextureResourceDimension(desc.Dimension)) {
            return Tier::General;
        }
        if (rtTextureSrvCapacity_ != 0u && IsRtDsUavDesc(desc, prov.srvFormat)) {
            return Tier::RtTextureSrv;
        }
        return (textureSrvCapacity_ != 0u) ? Tier::TextureSrv : Tier::General;
    }

    size_t CapacityForTier(Tier tier) const noexcept
    {
        switch (tier) {
        case Tier::Uav:
            return uavCapacity_;
        case Tier::TransientFrameBufSrv:
            return transientBufferSrvCapacity_;
        case Tier::BufferSrv:
            return bufferSrvCapacity_;
        case Tier::RtTextureSrv:
            return rtTextureSrvCapacity_;
        case Tier::TextureSrv:
            return textureSrvCapacity_;
        case Tier::General:
        default:
            return maxEntries_;
        }
    }

    static constexpr bool UsesSecondChance(Tier tier) noexcept
    {
        return tier == Tier::TextureSrv || tier == Tier::RtTextureSrv || tier == Tier::Uav;
    }

    static EntryList::iterator SelectEvictionVictimLocked(
        EntryList& fifo, Tier tier, EntryList::iterator stopIt) noexcept
    {
        EntryList::iterator victim = fifo.begin();
        if (!UsesSecondChance(tier) || victim == stopIt) {
            return victim;
        }
        while (victim != stopIt) {
            if (!victim->referenced.load(std::memory_order_relaxed)) {
                break;
            }
            victim->referenced.store(false, std::memory_order_relaxed);
            ++victim;
        }
        if (victim == stopIt) {
            victim = fifo.begin();
        } else if (victim != fifo.begin()) {
            fifo.splice(stopIt, fifo, fifo.begin(), victim);
        }
        return victim;
    }

    static constexpr EvictionEpochKind EpochKindForTier(Tier tier) noexcept
    {
        switch (tier) {
        case Tier::TextureSrv:
        case Tier::RtTextureSrv:
            return EvictionEpochKind::Texture;
        case Tier::BufferSrv:
            return EvictionEpochKind::Buffer;
        case Tier::TransientFrameBufSrv:
            return EvictionEpochKind::Transient;
        case Tier::Uav:
            return EvictionEpochKind::Uav;
        case Tier::General:
        default:
            return EvictionEpochKind::Global;
        }
    }

    void BumpEvictionEpochForTier(Tier tier) noexcept
    {
        evictionEpoch_.fetch_add(1ull, std::memory_order_release);
        switch (tier) {
        case Tier::TextureSrv:
        case Tier::RtTextureSrv:
            textureEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
            break;
        case Tier::BufferSrv:
            bufferEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
            break;
        case Tier::TransientFrameBufSrv:
            transientEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
            break;
        case Tier::Uav:
            uavEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
            break;
        case Tier::General:
        default:
            if (textureSrvCapacity_ == 0u) {
                textureEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
            }
            if (bufferSrvCapacity_ == 0u) {
                bufferEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
            }
            if (uavCapacity_ == 0u) {
                uavEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
            }
            break;
        }
    }

    static EntryList& FifoForTier(Storage& storage, Tier tier) noexcept
    {
        switch (tier) {
        case Tier::Uav:
            return storage.uavEntries;
        case Tier::TransientFrameBufSrv:
            return storage.transientFrameBufSrvEntries;
        case Tier::BufferSrv:
            return storage.bufferSrvEntries;
        case Tier::RtTextureSrv:
            return storage.rtTextureSrvEntries;
        case Tier::TextureSrv:
            return storage.textureSrvEntries;
        case Tier::General:
        default:
            return storage.entries;
        }
    }

    static void UpdateResourceIndexLocked(Storage& storage, EntryList::iterator slot, const ID3D12Resource* newRes)
    {
        auto& indexByRes = storage.indexByResource;
        if (slot->hasResourceIndex) {
            if (newRes == nullptr) {
                indexByRes.erase(slot->resourceIndexIt);
                slot->hasResourceIndex = false;
            } else if (slot->resourceIndexIt->first != newRes) {
                auto node = indexByRes.extract(slot->resourceIndexIt);
                node.key() = newRes;
                slot->resourceIndexIt = indexByRes.insert(std::move(node));
            }
        } else if (newRes != nullptr) {
            slot->resourceIndexIt = indexByRes.emplace(newRes, slot);
            slot->hasResourceIndex = true;
        }
    }

    static void TrackTransientResourceAddLocked(Storage& storage, const ID3D12Resource* res) noexcept
    {
        if (!res) {
            return;
        }
        for (size_t i = 0u; i < storage.transientResInlineCount; ++i) {
            if (storage.transientResInline[i].resource == res) {
                ++storage.transientResInline[i].count;
                return;
            }
        }
        if (storage.transientResInlineCount < Storage::kMaxInlineTransientResources) {
            storage.transientResInline[storage.transientResInlineCount++] = {res, 1u};
            return;
        }
        ++storage.transientResOverflowCount;
    }

    static void TrackTransientResourceRemoveLocked(Storage& storage, const ID3D12Resource* res) noexcept
    {
        if (!res) {
            return;
        }
        for (size_t i = 0u; i < storage.transientResInlineCount; ++i) {
            if (storage.transientResInline[i].resource == res) {
                if (--storage.transientResInline[i].count == 0u) {
                    storage.transientResInline[i] =
                        storage.transientResInline[--storage.transientResInlineCount];
                }
                return;
            }
        }
        if (storage.transientResOverflowCount > 0u) {
            --storage.transientResOverflowCount;
        }
    }

    static bool MayContainTransientResourceLocked(const Storage& storage, const ID3D12Resource* res) noexcept
    {
        if (!res || storage.transientFrameBufSrvEntries.empty()) {
            return false;
        }
        if (storage.transientResOverflowCount > 0u) {
            return true;
        }
        for (size_t i = 0u; i < storage.transientResInlineCount; ++i) {
            if (storage.transientResInline[i].resource == res) {
                return true;
            }
        }
        return false;
    }

    static bool SafeReadCurrentProcess(UINT64 address, void* dest, SIZE_T byteCount,
                                       SIZE_T& bytesRead) noexcept
    {
        bytesRead = 0;
        if (address == 0u || !dest || byteCount == 0u) {
            return false;
        }
        const UINT64 maxAddress = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
        if constexpr (sizeof(uintptr_t) < sizeof(UINT64)) {
            if (address > maxAddress) {
                return false;
            }
        }
        if (static_cast<UINT64>(byteCount - 1u) > maxAddress - address) {
            return false;
        }
        if (!detail::SehCopyCurrentProcessMemory(
                dest,
                reinterpret_cast<const void*>(static_cast<uintptr_t>(address)),
                byteCount)) {
            return false;
        }
        bytesRead = byteCount;
        return true;
    }

    UINT descriptorStrideBytes_ = 0;
    UINT trackedBytes_ = 0;
    size_t maxEntries_ = 0;
    size_t textureSrvCapacity_ = 0;
    size_t rtTextureSrvCapacity_ = 0;
    size_t bufferSrvCapacity_ = 0;
    size_t transientBufferSrvCapacity_ = 0;
    size_t uavCapacity_ = 0;
    size_t activeShardCount_ = 1u;
    size_t shardMask_ = 0u;
    std::array<Shard, kShardCount> shards_{};
    std::array<AlignedAtomicU64, kEarlyMissStripeCount> earlyLookupMissStripes_{};
    alignas(64) std::atomic<UINT64> srvRecordEpoch_{1ull};
    alignas(64) std::atomic<UINT64> textureEvictionEpoch_{1ull};
    alignas(64) std::atomic<UINT64> bufferEvictionEpoch_{1ull};
    alignas(64) std::atomic<UINT64> uavEvictionEpoch_{1ull};
    alignas(64) std::atomic<UINT64> transientEvictionEpoch_{1ull};
    alignas(64) std::atomic<UINT64> evictionEpoch_{1ull};
    mutable SRWLOCK pendingResolveLock_ = SRWLOCK_INIT;
    std::atomic<PendingRawResolveFn> pendingResolveFn_{nullptr};
    void* pendingResolveCtx_ = nullptr;
};
#pragma warning(pop)

inline std::string FormatCbvPayloadSummary(UINT64 titleAddr, UINT titleSizeBytes,
                                           UINT maxDwords = 32u)
{
    char header[96]{};
    if (titleAddr == 0u || titleSizeBytes == 0u || maxDwords == 0u) {
        std::snprintf(
            header,
            sizeof(header),
            "cbv@0x%llX(%uB): <empty>",
            static_cast<unsigned long long>(titleAddr),
            static_cast<unsigned>(titleSizeBytes));
        return std::string(header);
    }

    const UINT totalDwords = titleSizeBytes / 4u;
    if (totalDwords == 0u) {
        std::snprintf(
            header,
            sizeof(header),
            "cbv@0x%llX(%uB): <too-small>",
            static_cast<unsigned long long>(titleAddr),
            static_cast<unsigned>(titleSizeBytes));
        return std::string(header);
    }

    const UINT dwordsToRead = (std::min)(totalDwords, maxDwords);
    const SIZE_T bytesToRead = static_cast<SIZE_T>(dwordsToRead) * sizeof(uint32_t);
    std::vector<uint32_t> dwords(dwordsToRead, 0u);
    SIZE_T bytesRead = 0;

    bool readOk = false;
    const UINT64 maxAddress = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    bool addressValid = true;
    if constexpr (sizeof(uintptr_t) < sizeof(UINT64)) {
        if (titleAddr > maxAddress) {
            addressValid = false;
        }
    }
    if (addressValid && static_cast<UINT64>(bytesToRead - 1u) <= maxAddress - titleAddr) {
        if (detail::SehCopyCurrentProcessMemory(
                dwords.data(),
                reinterpret_cast<const void*>(static_cast<uintptr_t>(titleAddr)),
                bytesToRead)) {
            readOk = true;
            bytesRead = bytesToRead;
        } else {
            readOk = ::ReadProcessMemory(
                ::GetCurrentProcess(),
                reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(titleAddr)),
                dwords.data(),
                bytesToRead,
                &bytesRead) != FALSE;
        }
    }

    const UINT readDwords = static_cast<UINT>(bytesRead / sizeof(uint32_t));
    if (!readOk && readDwords == 0u) {
        std::snprintf(
            header,
            sizeof(header),
            "cbv@0x%llX(%uB): <unreadable>",
            static_cast<unsigned long long>(titleAddr),
            static_cast<unsigned>(titleSizeBytes));
        return std::string(header);
    }

    std::snprintf(
        header,
        sizeof(header),
        "cbv@0x%llX(%uB,%u/%udw):",
        static_cast<unsigned long long>(titleAddr),
        static_cast<unsigned>(titleSizeBytes),
        static_cast<unsigned>(readDwords),
        static_cast<unsigned>(totalDwords));

    std::string out(header);
    out.reserve(out.size() + static_cast<size_t>(readDwords) * 28u + 16u);

    char item[64]{};
    for (UINT i = 0u; i < readDwords; ++i) {
        const uint32_t bits = dwords[i];
        float f = 0.0f;
        std::memcpy(&f, &bits, sizeof(f));
        if (std::isfinite(f)) {
            std::snprintf(
                item,
                sizeof(item),
                " [%u]=0x%08X(%.4g)",
                static_cast<unsigned>(i),
                static_cast<unsigned>(bits),
                static_cast<double>(f));
        } else {
            std::snprintf(
                item,
                sizeof(item),
                " [%u]=0x%08X",
                static_cast<unsigned>(i),
                static_cast<unsigned>(bits));
        }
        out.append(item);
    }

    if (!readOk) {
        out.append(" <partial>");
    } else if (totalDwords > readDwords) {
        out.append(" ...");
    }

    return out;
}

} // namespace pc_compat
