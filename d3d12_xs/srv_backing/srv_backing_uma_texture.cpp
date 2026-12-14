#include "../scarlett_srv_backing.h"
#include "../scarlett_gpu_written_tracker.h"
#include "../memory/scarlett_backing_budget.h"
#include "../core/queue_state/queue_state_internal.h"
#include "../core/uma/uma_budget_trim.h"

#include <memory>
#include <new>
#include <unordered_set>

namespace pc_compat {

namespace {

constexpr std::array<UINT64, 5u> kPostUploadRecheckDelays = {4ull, 12ull, 40ull, 120ull, 400ull};

// Title-agnostic streaming texture classifier: any tiled multi-mip texture large enough
// for mip-on-demand streaming participates in partial-mip upload and post-upload rechecks.
inline bool IsStreamingCandidateTexture(const ScarlettTextureLayout& layout, UINT64 totalBytes) noexcept
{
    return layout.mipLevels > 1u && (layout.pattern2d != nullptr || layout.pattern3d != nullptr) &&
        totalBytes >= srv_backing::kMipOnDemandMinTotalBytes;
}

inline DXGI_FORMAT ResolveNeutralGraySemanticHint(DXGI_FORMAT viewFmt, DXGI_FORMAT scarlettResFmt) noexcept
{
    if (viewFmt != DXGI_FORMAT_UNKNOWN && !srv_backing::IsTypelessFormat(viewFmt)) {
        return viewFmt;
    }
    return srv_backing::TranslateScarlettSrvFormat(scarlettResFmt);
}

// One-shot test seam state for ArmNextClampedUpgradeOverlapCopyFalseForTest.
// Default disarmed; consumed only inside TryUpgradeClampedTexture when the
// overlap copy is otherwise eligible, so production behavior is unchanged
// unless a test explicitly arms it.
inline std::atomic<bool> g_forcedClampedUpgradeOverlapCopyFalse{false};

inline bool ConsumeForcedClampedUpgradeOverlapCopyFalse() noexcept
{
    return g_forcedClampedUpgradeOverlapCopyFalse.exchange(false, std::memory_order_acq_rel);
}

struct ForeignTextureProbeCtx {
    const ScarlettResourceAddressRegistry* registry = nullptr;
    UINT64 ownerBaseVa = 0ull;
    UINT64 ownerAliasVa = 0ull;
};

inline ForeignTextureProbeCtx MakeForeignTextureProbeCtx(
    const ScarlettResourceAddressRegistry* registry, UINT64 titleAddr) noexcept
{
    const UINT64 aliasVa = (titleAddr != 0ull) ? srv_backing::TranslateScarlettUmaAliasCached(titleAddr) : 0ull;
    return {registry, titleAddr, (aliasVa != 0ull && aliasVa != titleAddr) ? aliasVa : 0ull};
}

inline bool IsRangeForeignTextureCallback(const void* rawCtx, UINT64 rangeStart, UINT64 rangeEnd) noexcept
{
    const auto* ctx = static_cast<const ForeignTextureProbeCtx*>(rawCtx);
    return ctx && ctx->registry && rangeStart != 0ull && rangeEnd > rangeStart &&
        ctx->registry->HasForeignTextureInRange(ctx->ownerBaseVa, ctx->ownerAliasVa, rangeStart, rangeEnd);
}

// For mip-clamped resources (allocatedBaseMip > 0), clamp backingBytes to heldBytes and clear Width
// so SyncTranslatedTableUmaTextures tracks recency without hashing unowned top mip pages.
inline ScarlettSrvBackingResolver::UmaTextureMeta MakeUmaTextureMeta(
    UINT64 titleAddr, UINT64 fullTotalBytes, UINT64 heldBytes, UINT allocatedBaseMip,
    const D3D12_RESOURCE_DESC& resolvedScarlettDesc) noexcept
{
    ScarlettSrvBackingResolver::UmaTextureMeta meta{};
    meta.titleAddress = titleAddr;
    meta.backingBytes = (allocatedBaseMip > 0u && heldBytes > 0ull) ? heldBytes : fullTotalBytes;
    meta.scarlettDesc = resolvedScarlettDesc;
    if (allocatedBaseMip > 0u) meta.scarlettDesc.Width = 0ull;
    return meta;
}

inline D3D12_RESOURCE_DESC MakeUmaNativeTextureDesc(
    D3D12_RESOURCE_DIMENSION dim, UINT64 width, UINT height,
    UINT16 depthOrArray, UINT16 mipLevels, DXGI_FORMAT fmt) noexcept
{
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = dim;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = depthOrArray;
    desc.MipLevels = mipLevels;
    desc.Format = fmt;
    desc.SampleDesc = {1u, 0u};
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    return desc;
}

struct InFlightScopeGuard {
    std::shared_ptr<srv_backing::UmaTextureInFlightTable::Entry> entry;
    HRESULT& hrRef;
    Microsoft::WRL::ComPtr<ID3D12Resource>& resRef;
    ~InFlightScopeGuard() noexcept
    {
        srv_backing::UmaTextureInFlightTable::Instance().Complete(entry, hrRef, resRef);
    }
};

template <typename Fn>
inline void VisitSrvDescMinLodClamp(D3D12_SHADER_RESOURCE_VIEW_DESC& srvDesc, Fn&& fn) noexcept
{
    switch (srvDesc.ViewDimension) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:        fn(srvDesc.Texture1D.ResourceMinLODClamp); break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:   fn(srvDesc.Texture1DArray.ResourceMinLODClamp); break;
    case D3D12_SRV_DIMENSION_TEXTURE2D:        fn(srvDesc.Texture2D.ResourceMinLODClamp); break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:   fn(srvDesc.Texture2DArray.ResourceMinLODClamp); break;
    case D3D12_SRV_DIMENSION_TEXTURE3D:        fn(srvDesc.Texture3D.ResourceMinLODClamp); break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:      fn(srvDesc.TextureCube.ResourceMinLODClamp); break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: fn(srvDesc.TextureCubeArray.ResourceMinLODClamp); break;
    default: break;
    }
}

inline void ShiftSrvDescMinLodClamp(D3D12_SHADER_RESOURCE_VIEW_DESC& srvDesc, UINT baseMipOffset) noexcept
{
    if (baseMipOffset == 0u) return;
    const float shift = static_cast<float>(baseMipOffset);
    VisitSrvDescMinLodClamp(srvDesc, [shift](float& v) noexcept { v = (v > shift) ? (v - shift) : 0.0f; });
}

inline bool IsUmaRangeXcrdapiDirty(
    srv_backing::XcrdapiDirtyRangeTracker& tracker, UINT64 titleAddr, UINT64 bytes,
    uint64_t sinceEpoch, UINT64 knownAlias = 0ull) noexcept
{
    if (tracker.WasRangeWrittenSince(titleAddr, bytes, sinceEpoch)) return true;
    const UINT64 aliasVa = (knownAlias != 0ull) ? knownAlias : srv_backing::TranslateScarlettUmaAliasCached(titleAddr);
    return aliasVa != 0ull && aliasVa != titleAddr && tracker.WasRangeWrittenSince(aliasVa, bytes, sinceEpoch);
}

inline bool IsMip0ReadableAcrossSlices(const ScarlettTextureLayout& fullLayout, UINT64 titleAddr) noexcept
{
    if (fullLayout.mipLevels == 0u || fullLayout.Mip0Bytes() == 0u) return false;
    for (UINT slice = 0u; slice < fullLayout.slices; ++slice) {
        const size_t m0Off = static_cast<size_t>(slice) * fullLayout.arrayStrideBytes + fullLayout.mips[0].offsetBytes;
        if (m0Off >= fullLayout.totalSizeBytes || static_cast<UINT64>(m0Off) > UINT64_MAX - titleAddr) return false;
        const size_t m0Len = (std::min)(fullLayout.Mip0Bytes(), fullLayout.totalSizeBytes - m0Off);
        UINT64 m0ProbeVa = 0ull;
        bool m0SliceReadable = false;
        srv_backing::ResolveUmaProbeAddressWithAlias(titleAddr + static_cast<UINT64>(m0Off), m0Len, m0ProbeVa, m0SliceReadable);
        if (!m0SliceReadable) return false;
    }
    return true;
}

inline srv_backing::StreamingRecheckEntry MakeStreamingRecheckEntry(
    ScarlettSrvBackingResolver* owner, ID3D12Resource* resource, UINT64 titleAddr, UINT64 totalBytes,
    const srv_backing::UmaTextureLookupKey& lookupKey, UINT minResidentMip, UINT allocatedBaseMip,
    uint64_t xcrdapiEpoch, UINT64 xmemGen, UINT64 tickMs, bool isBcCreateFmt, UINT64 heldBytes,
    bool postUploadWatch, UINT64 curFrame, UINT64 knownAlias = UINT64_MAX) noexcept
{
    UINT64 aliasVa = knownAlias;
    if (aliasVa == UINT64_MAX) {
        const UINT64 resolvedAlias = srv_backing::TranslateScarlettUmaAliasCached(titleAddr);
        aliasVa = (resolvedAlias != 0ull && resolvedAlias != titleAddr) ? resolvedAlias : 0ull;
    }
    const UINT64 nextRecheckFrame = (postUploadWatch && curFrame != 0ull) ? (curFrame + kPostUploadRecheckDelays[0]) : 0ull;
    return {owner, resource, titleAddr, aliasVa, totalBytes, lookupKey,
            minResidentMip, allocatedBaseMip, xcrdapiEpoch, xmemGen,
            tickMs, isBcCreateFmt, heldBytes, 0u, nextRecheckFrame, postUploadWatch};
}

inline bool AttachUmaSidecarHook(
    ID3D12Resource* res, const srv_backing::UmaTextureLookupKey& lookupKey, UINT64 resolverEpoch) noexcept
{
    if (!res) return false;
    Microsoft::WRL::ComPtr<srv_backing::UmaTextureSidecarHook> hook;
    hook.Attach(new (std::nothrow) srv_backing::UmaTextureSidecarHook(lookupKey, resolverEpoch, res));
    return hook && SUCCEEDED(res->SetPrivateDataInterface(srv_backing::kUmaTextureSidecarGuid, hook.Get()));
}

inline srv_backing::TextureContentKey MakeTextureContentKey(
    const void* owner,
    D3D12_RESOURCE_DIMENSION dim,
    UINT64 width,
    UINT height,
    UINT16 depthOrArray,
    UINT16 fullMips,
    DXGI_FORMAT createFmt,
    DXGI_FORMAT scarlettFmt,
    D3D12_TEXTURE_LAYOUT layout,
    UINT allocatedBaseMip,
    UINT64 titleAddr,
    uint64_t digestLo,
    uint64_t digestHi) noexcept
{
    return srv_backing::TextureContentKey{
        owner,
        static_cast<UINT>(dim),
        static_cast<UINT>(width),
        height,
        depthOrArray,
        fullMips,
        static_cast<UINT>(createFmt),
        static_cast<UINT>(scarlettFmt),
        static_cast<UINT>(layout),
        allocatedBaseMip,
        digestLo,
        digestHi,
        allocatedBaseMip > 0u ? titleAddr : 0ull};
}

inline void SyncBudgetKeptCacheBytes(
    const void* owner, const std::shared_ptr<PhysicalMemoryAccount>& budget) noexcept
{
    if (budget && owner) {
        budget->SetKeptCacheBytes(srv_backing::TextureContentStore::Instance().KeptBytesForOwner(owner));
    }
}

inline HRESULT UploadUmaTextureAtBaseMip(
    ID3D12Device& device, ScarlettSrvBackingResolver::UploadTextureFn upFn, void* upCtx,
    const D3D12_RESOURCE_DESC& fullDesc, const ScarlettTextureLayout& fullLayout,
    ID3D12Resource& dstTex, UINT allocBaseMip, UINT64 srcBaseVa, bool skipZero) noexcept
{
    const void* srcPtr = reinterpret_cast<const void*>(static_cast<UINT_PTR>(srcBaseVa));
    if (allocBaseMip == 0u) {
        if (upFn == &ScarlettUmaUploader::UploadTextureCallback && upCtx != nullptr) {
            return static_cast<ScarlettUmaUploader*>(upCtx)->UploadTextureNow(
                dstTex, fullDesc, srcPtr, D3D12_RESOURCE_STATE_COMMON, skipZero, &fullLayout);
        }
        return upFn ? upFn(upCtx, device, dstTex, fullDesc, srcPtr) : E_NOTIMPL;
    }
    ScarlettTextureLayout clampedUploadLayout{};
    if (!MakeMipClampedScarlettLayout(fullLayout, allocBaseMip, clampedUploadLayout)) return E_FAIL;
    if (upFn == &ScarlettUmaUploader::UploadTextureCallback && upCtx != nullptr) {
        const D3D12_RESOURCE_DESC clampedDesc = MakeMipClampedScarlettDesc(fullDesc, allocBaseMip);
        return static_cast<ScarlettUmaUploader*>(upCtx)->UploadTextureNow(
            dstTex, clampedDesc, srcPtr, D3D12_RESOURCE_STATE_COMMON, skipZero, &clampedUploadLayout);
    }
    return E_NOTIMPL;
}

} // namespace

namespace srv_backing {

void ArmNextClampedUpgradeOverlapCopyFalseForTest() noexcept
{
    g_forcedClampedUpgradeOverlapCopyFalse.store(true, std::memory_order_release);
}

void DisarmClampedUpgradeOverlapCopyFalseForTest() noexcept
{
    g_forcedClampedUpgradeOverlapCopyFalse.store(false, std::memory_order_release);
}

struct UmaTextureLifecycleHelper {
    static UmaTextureLookupKey MakeLookupKey(
        const void* owner, const ScarlettSrvBackingResolver::UmaTextureKey& k) noexcept
    {
        return {owner, k.address, k.dimension, k.width, k.height,
                k.depthOrArray, k.mipLevels, k.createFormat, k.scarlettFormat, k.layout};
    }

    static bool TryTouchCachedLocked(
        ScarlettSrvBackingResolver& self, const ScarlettSrvBackingResolver::UmaTextureKey& key,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outTex) noexcept
    {
        const auto it = self.umaTextures_.find(key);
        if (it == self.umaTextures_.end()) return false;
        if (it->second.lruIt != self.umaTextureLru_.begin()) {
            self.AdvanceDeadVaCursorPastLocked(it->second.lruIt);
            self.umaTextureLru_.splice(self.umaTextureLru_.begin(), self.umaTextureLru_, it->second.lruIt);
        }
        UmaTextureRecencyTracker::Instance().NoteTouched(it->second.resource.Get());
        outTex = it->second.resource;
        return true;
    }

    static void UnlinkBindingCachesLocked(
        ScarlettSrvBackingResolver& self, const ScarlettSrvBackingResolver::UmaTextureKey& victimKey,
        ID3D12Resource* victimRes, bool hasSharedBindings) noexcept
    {
        const auto lookupKey = MakeLookupKey(&self, victimKey);
        UmaTextureShardedReadCache::Instance().EraseIfMatch(lookupKey, victimRes);
        UmaStreamingRecheckRegistry::Instance().EraseByResource(victimRes, &lookupKey);
        if (!hasSharedBindings) return;
        if (const auto mit = self.umaTexturesByNative_.find(victimRes);
            mit != self.umaTexturesByNative_.end() && mit->second.titleAddress == victimKey.address) {
            // Publish the surviving source before ReleaseBinding makes it
            // eligible for an in-place refresh as the sole owner.
            for (const auto& kv : self.umaTextures_) {
                if (kv.second.resource.Get() == victimRes && kv.first.address != victimKey.address) {
                    mit->second.titleAddress = kv.first.address;
                    UmaTextureCoherencyCache::Instance().MoveSource(victimRes, victimKey.address, kv.first.address);
                    UmaTextureMetaByNativeCache::Instance().Insert(
                        self.umaTextureResolverEpoch_.load(std::memory_order_relaxed), victimRes, mit->second);
                    self.umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
                    break;
                }
            }
        }
    }

    static void EraseUnreferencedTextureCachesLocked(ScarlettSrvBackingResolver& self,
                                                     ID3D12Resource* resource) noexcept
    {
        UmaTextureMetaByNativeCache::Instance().EraseIfMatch(
            self.umaTextureResolverEpoch_.load(std::memory_order_relaxed), resource);
        UmaTextureCoherencyCache::Instance().Erase(resource);
        uma_upload::NotifySubresourceDedupInvalidated(resource);
        self.umaTexturesByNative_.erase(resource);
        self.umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
    }

    static void CompleteFreedResourcesAccounting(
        ID3D12Device* device, const std::shared_ptr<PhysicalMemoryAccount>& budget,
        UINT64 freedTexBytes, UINT64 freedBufBytes, bool clearCooldowns) noexcept
    {
        if (freedTexBytes > 0ull || clearCooldowns) {
            auto& pool = PlacedUmaTextureHeapPool::Instance();
            pool.PruneExpired(device);
            pool.ClearOomCooldownsOnFreedBytes(device, freedTexBytes);
        }
        if (budget) {
            if (freedTexBytes > 0ull) budget->RecordSrvTextureFree(freedTexBytes);
            if (freedBufBytes > 0ull) budget->RecordStagingFree(freedBufBytes);
        }
    }

    static ScarlettSrvBackingResolver::UmaTextureKey ToUmaTextureKey(const UmaTextureLookupKey& lk) noexcept
    {
        return {lk.address, lk.dimension, lk.width, lk.height,
                lk.depthOrArray, lk.mipLevels, lk.createFormat, lk.scarlettFormat, lk.layout};
    }

    static bool IsUnsharedSourceCurrent(ID3D12Resource* resource, UINT64 titleAddr) noexcept
    {
        if (TextureContentStore::Instance().IsResourceShared(resource)) return false;
        // A batch may have collected the source before a shared binding was
        // detached. Check the source after observing the current share count.
        UmaTextureCoherencyEntry current{};
        return UmaTextureCoherencyCache::Instance().Lookup(resource, current) && current.titleAddr == titleAddr;
    }

    // Ownership is pointer-keyed. Install retirement before publishing
    // the proof, including when registration later fails or loses a race.
    static void RecordUploadedContent(ID3D12Resource* resource) noexcept
    {
        if (SUCCEEDED(ScarlettBackingBudgetTag::AttachGpuWriteTracking(resource))) {
            GpuWrittenResourceTracker::Instance().MarkCpuOwned(resource);
        }
    }

    // Cross-VA content sharing is only sound when every later independent
    // write is observable: the XCRDAPI write-notification channel must be
    // connected, and the candidate must have explicit proven CPU ownership
    // (tracked, not GPU-written, not under an unproven migration ownership).
    // An untracked or forgotten candidate reports Unknown in the strict
    // view and is rejected; the legacy QueryOwnership CpuOwned default
    // must not admit it. Same-VA reloads and kept-only hits are exempt at
    // the call sites because their refresh paths already observe writes
    // directly.
    static bool CrossVaContentSharingProven(ID3D12Resource* candidate) noexcept
    {
        if (!candidate) return false;
        auto& xcrdapiTracker = XcrdapiDirtyRangeTracker::Instance();
        xcrdapiTracker.DrainThrottled();
        if (!xcrdapiTracker.IsConnected()) return false;
        // The strict snapshot includes the migration check under the
        // same tracker lock as the written ranges and upload proof.
        const auto ownership = GpuWrittenResourceTracker::Instance().QueryOwnershipStrict(candidate);
        return ownership.tracked && ownership.cpuOwnershipProven &&
            ownership.ownership ==
                pc_compat::GpuWrittenResourceTracker::ResourceOwnership::CpuOwned;
    }

    // Releases a content binding acquired moments earlier when the sharing
    // gate rejects the actually-acquired candidate after a raced replacement.
    static void ReleaseAcquiredContentBinding(ScarlettSrvBackingResolver& self,
        const std::shared_ptr<HostedUmaTexture>& hosted, UINT64 curFrame) noexcept
    {
        if (!hosted) return;
        // ReleaseBinding may detach the resource from hosted into the
        // dropped list; hold the pointer and a reference for erasure/eviction.
        Microsoft::WRL::ComPtr<ID3D12Resource> resourceKeepAlive = hosted->resource;
        ID3D12Resource* const resourcePtr = resourceKeepAlive.Get();
        bool becameUnreferenced = false, enteredKept = false;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> dropped;
        UINT64 droppedBytes = 0ull;
        TextureContentStore::Instance().ReleaseBinding(
            hosted, curFrame, (std::numeric_limits<UINT64>::max)(), /*allowKeep=*/true,
            dropped, droppedBytes, becameUnreferenced, enteredKept);
        if (!becameUnreferenced || enteredKept) return;
        ScarlettSrvBackingResolver::TextureEvictionFn evictFn = nullptr;
        void* evictCtx = nullptr;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedRetired;
        UINT64 droppedTexBytes = 0ull, droppedBufBytes = 0ull;
        std::shared_ptr<PhysicalMemoryAccount> budget;
        {
            std::lock_guard<std::mutex> lock(self.mutex_);
            evictFn = self.textureEvictionFn_;
            evictCtx = self.textureEvictionCtx_;
            if (resourcePtr) EraseUnreferencedTextureCachesLocked(self, resourcePtr);
            if (!dropped.empty()) {
                const UINT64 perB = droppedBytes / dropped.size();
                UINT64 rem = droppedBytes;
                for (auto& r : dropped) {
                    const UINT64 b = (&r == &dropped.back()) ? rem : perB;
                    rem = (rem >= b) ? (rem - b) : 0ull;
                    self.RetireResourceLocked(std::move(r), b, true,
                        &droppedRetired, &droppedTexBytes, &droppedBufBytes);
                }
                if (droppedTexBytes || droppedBufBytes) budget = self.vramBudget_;
            }
            self.umaTextureBytes_ = TextureContentStore::Instance().SnapshotLiveBytes(&self);
            self.liveUmaTextureBytes_.store(self.umaTextureBytes_, std::memory_order_release);
        }
        droppedRetired.clear();
        if (evictFn && resourcePtr) {
            ScarlettDescriptorBridge::ScopedEvictionEpochBatch epochBatch;
            evictFn(evictCtx, resourcePtr);
        }
        if (budget) {
            if (droppedTexBytes) budget->RecordSrvTextureFree(droppedTexBytes);
            if (droppedBufBytes) budget->RecordStagingFree(droppedBufBytes);
        }
    }

    static std::shared_ptr<PhysicalMemoryAccount> SnapshotAccount(ScarlettSrvBackingResolver& self) noexcept
    {
        std::lock_guard<std::mutex> lock(self.mutex_);
        return self.vramBudget_;
    }

    static void SnapshotUploader(
        ScarlettSrvBackingResolver& self,
        ScarlettSrvBackingResolver::UploadTextureFn& outFn, void*& outCtx) noexcept
    {
        std::lock_guard<std::mutex> lock(self.mutex_);
        outFn = self.uploadTextureFn_;
        outCtx = self.uploadTextureCtx_;
    }

    struct ClampedUpgradeRequest {
        ID3D12Resource* oldResource = nullptr;
        const UmaTextureLookupKey& lookupKey;
        const UmaTextureCoherencyEntry& cohEntry;
        const ScarlettTextureLayout& fullLayout;
        D3D12_RESOURCE_DIMENSION expectedDim = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        UINT64 resWidth = 0ull;
        UINT resHeight = 0u;
        UINT16 resDepthOrArray = 1u;
        UINT16 effectiveMips = 1u;
        DXGI_FORMAT createFmt = DXGI_FORMAT_UNKNOWN;
        bool isBcCreateFmt = false;
        UINT targetBaseMip = 0u;
        UINT newBaseMip = 0u;
        UINT64 newResolvedVa = 0ull;
        UINT64 newHeldBytes = 0ull;
        UINT64 curFrame = 0ull;
        uint64_t curXcrdapiEpoch = 0ull;
        UINT64 curXmemGen = 0ull;
        UINT64 nowMs = 0ull;
        bool checkMaxTotalBudget = false;
        ScarlettSrvBackingResolver::UploadTextureFn upFn = nullptr;
        void* upCtx = nullptr;
    };

    struct ClampedUpgradeOutcome {
        bool swapped = false;
        bool uploadedOk = false;
        bool skippedZeroFineMips = false;
        UINT64 distinctAliasVa = 0ull;
        Microsoft::WRL::ComPtr<ID3D12Resource> upgradedTex;
    };

    static ClampedUpgradeOutcome TryUpgradeClampedTexture(
        ScarlettSrvBackingResolver& self, const ClampedUpgradeRequest& req) noexcept
    {
        ClampedUpgradeOutcome out{};
        if (!self.device_ || !req.oldResource || req.lookupKey.address != req.cohEntry.titleAddr ||
            req.newBaseMip == req.cohEntry.allocatedBaseMip ||
            req.newBaseMip >= req.effectiveMips) {
            return out;
        }
        const bool isGrowth = (req.newBaseMip < req.cohEntry.allocatedBaseMip);
        if (isGrowth &&
            !HasNonZeroBytesInMipRange(req.fullLayout, req.newResolvedVa, req.newBaseMip, req.cohEntry.allocatedBaseMip)) {
            out.skippedZeroFineMips = true;
            return out;
        }
        // Bracket the digest/upload below with the same stable direct sample
        // used at creation. Only a full-range result can certify the source
        // PFNs a later cross-VA binding will be rechecked against; a clamped
        // result holds only a mip subset, and an aliased resolved VA does not
        // describe the title VA mapping.
        const auto sampledSourceMapping = (req.newBaseMip == 0u && req.newResolvedVa == req.cohEntry.titleAddr)
            ? QueryDirectPhysicalSpanCached(req.cohEntry.titleAddr, static_cast<SIZE_T>(req.fullLayout.totalSizeBytes))
            : mapped_identity::DirectPhysicalSpan{};
        mapped_identity::DirectPhysicalSpan provenSourceMapping{};
        const auto validateSampledSourceMapping = [&]() noexcept {
            UINT64 generation = 0ull;
            return sampledSourceMapping.Valid() && mapped_identity::TryGetStableMappingGeneration(generation) &&
                generation == sampledSourceMapping.mappingGeneration ? sampledSourceMapping : mapped_identity::DirectPhysicalSpan{};
        };
        auto makeUpgradedCoh = [&](bool uploaded, bool hasDigest, uint64_t dLo, uint64_t dHi) noexcept {
            UmaTextureCoherencyEntry c = req.cohEntry;
            c.allocatedBaseMip = req.newBaseMip;
            c.minUploadedMip = req.newBaseMip;
            c.uploaded = uploaded;
            c.hasDigest = hasDigest;
            c.digestLo = dLo;
            c.digestHi = dHi;
            c.lastCheckedFrame = req.curFrame;
            c.xcrdapiWriteEpoch = req.curXcrdapiEpoch;
            c.lastCheckedXmemGen = provenSourceMapping.Valid() ? provenSourceMapping.mappingGeneration : req.curXmemGen;
            c.wantedBaseMip = req.targetBaseMip;
            c.heldBytes = req.newHeldBytes;
            return c;
        };

        // Unlike initial insertion, this swap cannot install two per-VA watches.
        // Reuse a VA-keyed clamped range or a kept texture, never another live
        // full-range binding. Recheck at acquire: a kept entry can go live after peek.
        uint64_t newDigestLo = 0ull, newDigestHi = 0ull;
        const bool hasContentDigest = HashResidentMipRange128(
            req.fullLayout, req.newResolvedVa, req.newBaseMip, req.effectiveMips, newDigestLo, newDigestHi);
        const TextureContentKey newContentKey = MakeTextureContentKey(
            &self, req.expectedDim, req.resWidth, req.resHeight, req.resDepthOrArray,
            req.effectiveMips, req.createFmt, req.cohEntry.resolvedScarlettDesc.Format,
            req.cohEntry.resolvedScarlettDesc.Layout, req.newBaseMip, req.cohEntry.titleAddr,
            newDigestLo, newDigestHi);

        std::shared_ptr<HostedUmaTexture> newHosted;
        bool reusedFromStore = false;
        bool reusedWasKept = false;
        if (hasContentDigest) {
            auto& store = TextureContentStore::Instance();
            const bool vaKeyed = newContentKey.clampedTitleAddr != 0ull;
            Microsoft::WRL::ComPtr<ID3D12Resource> candidate;
            bool kept = false;
            if ((vaKeyed || (store.PeekByContentKey(newContentKey, candidate, kept) && kept)) &&
                store.AcquireByContentKey(newContentKey, req.curFrame, newHosted, reusedWasKept)) {
                reusedFromStore = vaKeyed || reusedWasKept;
                if (!reusedFromStore) {
                    ReleaseAcquiredContentBinding(self, newHosted, req.curFrame);
                    newHosted.reset();
                }
            }
        }

        Microsoft::WRL::ComPtr<ID3D12Resource> upgradedTex;
        UINT64 upVramBytes = 0ull;
        bool upUploadedOk = false;
        bool upHasZeroSubres = false;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedSuperseded;
        UINT64 droppedSupersededBytes = 0ull;

        if (reusedFromStore) {
            provenSourceMapping = validateSampledSourceMapping();
            upgradedTex = newHosted->resource;
            upVramBytes = newHosted->vramBytes;
            upUploadedOk = true;
        } else {
            const D3D12_RESOURCE_DESC fullNativeDesc = MakeUmaNativeTextureDesc(
                req.expectedDim, req.resWidth, req.resHeight, req.resDepthOrArray, req.effectiveMips, req.createFmt);
            const D3D12_RESOURCE_DESC upgradedDesc = MakeMipClampedScarlettDesc(fullNativeDesc, req.newBaseMip);
            const D3D12_RESOURCE_ALLOCATION_INFO upAllocInfo = self.device_->GetResourceAllocationInfo(0u, 1u, &upgradedDesc);
            if (upAllocInfo.SizeInBytes == UINT64_MAX || upAllocInfo.SizeInBytes == 0ull) return out;
            upVramBytes = upAllocInfo.SizeInBytes;
            if (req.checkMaxTotalBudget &&
                upVramBytes > ScarlettSrvBackingResolver::kMaxSingleUmaTextureBytes) {
                return out;
            }

            bool upNeedsZeroClear = false;
            UINT64 placedBytes = 0ull;
            (void)self.CreateUmaTextureWithOomRetry(
                upgradedDesc, upgradedTex, &upAllocInfo, &upNeedsZeroClear, &placedBytes);
            if (placedBytes > 0ull) upVramBytes = placedBytes;
            if (!upgradedTex) return out;

            auto upFn = req.upFn;
            void* upCtx = req.upCtx;
            if (!upFn) SnapshotUploader(self, upFn, upCtx);
            const bool isProdUp =
                (upFn == &ScarlettUmaUploader::UploadTextureCallback && upCtx != nullptr);
            // The previous upload flag only records coverage. Prove that the old native
            // payload matches the current packed bytes before copying any overlapping mips.
            // A shrink whose superseded finer pages are unreadable uses the CPU tail upload.
            const UINT oldBaseMip = req.cohEntry.allocatedBaseMip;
            uint64_t oldDigestLo = 0ull, oldDigestHi = 0ull;
            const bool canGpuCopyOverlap =
                req.cohEntry.uploaded && (!isGrowth || isProdUp) && hasContentDigest &&
                // A matching CPU digest cannot vouch for an overlap that
                // the GPU has modified since the original upload.
                GpuWrittenResourceTracker::Instance().QueryOwnershipStrict(req.oldResource).cpuOwnershipProven &&
                HashResidentMipRange128(req.fullLayout, req.newResolvedVa, oldBaseMip,
                                        req.effectiveMips, oldDigestLo, oldDigestHi) &&
                TextureContentStore::Instance().HasIndexedContent(
                    req.oldResource, MakeTextureContentKey(
                        &self, req.expectedDim, req.resWidth, req.resHeight, req.resDepthOrArray,
                        req.effectiveMips, req.createFmt, req.cohEntry.resolvedScarlettDesc.Format,
                        req.cohEntry.resolvedScarlettDesc.Layout, oldBaseMip, req.cohEntry.titleAddr,
                        oldDigestLo, oldDigestHi));

            HRESULT upHr = E_FAIL;
            if (canGpuCopyOverlap) {
                bool overlapQueued = false;
                // The one-shot test seam reports the same S_FALSE as a no-queue
                // guard, so the full-upload fallback below runs unchanged.
                const HRESULT copyHr = ConsumeForcedClampedUpgradeOverlapCopyFalse()
                    ? S_FALSE
                    : CopyOverlappingTextureMips(
                          self, self.device_.Get(), req.oldResource, req.cohEntry.allocatedBaseMip,
                          upgradedTex.Get(), req.newBaseMip, req.effectiveMips,
                          req.fullLayout.slices, req.fullLayout.volume, &overlapQueued);
                if (FAILED(copyHr) && overlapQueued) {
                    // The new texture already has a write in flight. Keep the current
                    // backing until this queue can publish completion of that write.
                    return out;
                }
                // S_FALSE means no copy was queued. The full CPU upload below
                // must initialize the overlap as well as any newly resident mips.
                if (copyHr == S_OK) {
                    TextureContentStore::Instance().RecordMipCopyTransition(&self);
                    if (!isGrowth) {
                        // Mip shrink: 100% of [newBaseMip .. effectiveMips) was copied on-card.
                        upHr = S_OK;
                    } else {
                        // Mip growth: upload ONLY newly-resident fine mips [newBaseMip .. oldBaseMip).
                        // The overlap gate above already requires (!isGrowth || isProdUp).
                        const UINT newFineCount = req.cohEntry.allocatedBaseMip - req.newBaseMip;
                        const DXGI_FORMAT upNeutralSemFmt = ResolveNeutralGraySemanticHint(
                            req.cohEntry.neutralHintFmt, req.cohEntry.resolvedScarlettDesc.Format);
                        const bool canSeedUpNeutral =
                            (ResolveNeutralGrayCopyFormat(upgradedDesc.Format, upNeutralSemFmt) != DXGI_FORMAT_UNKNOWN);
                        upHasZeroSubres = canSeedUpNeutral &&
                            (req.fullLayout.slices > 1u || newFineCount > 1u) &&
                            HasAnyZeroOrUnreadableMipOrSlice(
                                req.fullLayout, req.newResolvedVa, req.newBaseMip, req.cohEntry.allocatedBaseMip);
                        if (upHasZeroSubres) {
                            // GPU-ordered via UmaAuxiliaryQueueWaitRegistry (kDomainTexture) on the
                            // subsequent UploadNonZeroSubresourcesOnly queue wait -- zero CPU stall.
                            const HRESULT seedHr = UploadNeutralGrayTextureMips(
                                &self, self.device_.Get(), upgradedTex.Get(), upgradedDesc,
                                0u, newFineCount, upNeutralSemFmt);
                            if (seedHr != S_OK) return out;
                            UINT sparseMinMip = UINT_MAX;
                            bool sparseUploadedAny = false;
                            if (req.newBaseMip == 0u) {
                                upHr = UploadNonZeroSubresourcesOnly(
                                    *static_cast<ScarlettUmaUploader*>(upCtx), *upgradedTex.Get(),
                                    req.cohEntry.resolvedScarlettDesc, req.fullLayout, req.newResolvedVa,
                                    0u, newFineCount, sparseMinMip, sparseUploadedAny);
                            } else {
                                ScarlettTextureLayout clampedUploadLayout{};
                                if (MakeMipClampedScarlettLayout(req.fullLayout, req.newBaseMip, clampedUploadLayout)) {
                                    const D3D12_RESOURCE_DESC clampedDesc = MakeMipClampedScarlettDesc(
                                        req.cohEntry.resolvedScarlettDesc, req.newBaseMip);
                                    upHr = UploadNonZeroSubresourcesOnly(
                                        *static_cast<ScarlettUmaUploader*>(upCtx), *upgradedTex.Get(),
                                        clampedDesc, clampedUploadLayout, req.newResolvedVa,
                                        0u, newFineCount, sparseMinMip, sparseUploadedAny);
                                }
                            }
                            if (SUCCEEDED(upHr)) upHr = sparseUploadedAny ? S_OK : S_FALSE;
                        } else if (req.newBaseMip == 0u) {
                            upHr = UploadPlacedTextureMipRangeNow(
                                *static_cast<ScarlettUmaUploader*>(upCtx), *upgradedTex.Get(),
                                req.cohEntry.resolvedScarlettDesc, req.fullLayout, req.newResolvedVa,
                                0u, newFineCount, !upNeedsZeroClear);
                        } else {
                            ScarlettTextureLayout clampedUploadLayout{};
                            if (MakeMipClampedScarlettLayout(req.fullLayout, req.newBaseMip, clampedUploadLayout)) {
                                const D3D12_RESOURCE_DESC clampedDesc = MakeMipClampedScarlettDesc(
                                    req.cohEntry.resolvedScarlettDesc, req.newBaseMip);
                                upHr = UploadPlacedTextureMipRangeNow(
                                    *static_cast<ScarlettUmaUploader*>(upCtx), *upgradedTex.Get(),
                                    clampedDesc, clampedUploadLayout, req.newResolvedVa,
                                    0u, newFineCount, !upNeedsZeroClear);
                            }
                        }
                    }
                }
            }

            if (FAILED(upHr)) {
                const DXGI_FORMAT upNeutralSemFmt = ResolveNeutralGraySemanticHint(
                    req.cohEntry.neutralHintFmt, req.cohEntry.resolvedScarlettDesc.Format);
                const bool canSeedUpNeutral =
                    (ResolveNeutralGrayCopyFormat(upgradedDesc.Format, upNeutralSemFmt) != DXGI_FORMAT_UNKNOWN);
                upHasZeroSubres =
                    isProdUp && canSeedUpNeutral &&
                    (req.fullLayout.slices > 1u || req.fullLayout.mipLevels > req.newBaseMip + 1u) &&
                    HasAnyZeroOrUnreadableMipOrSlice(
                        req.fullLayout, req.newResolvedVa, req.newBaseMip, req.fullLayout.mipLevels);
                if (upHasZeroSubres) {
                    const HRESULT seedHr = UploadNeutralGrayTextureMips(
                        &self, self.device_.Get(), upgradedTex.Get(), upgradedDesc,
                        0u, upgradedDesc.MipLevels, upNeutralSemFmt);
                    if (seedHr != S_OK) return out;
                    UINT sparseMinMip = UINT_MAX;
                    bool sparseUploadedAny = false;
                    if (req.newBaseMip == 0u) {
                        upHr = UploadNonZeroSubresourcesOnly(
                            *static_cast<ScarlettUmaUploader*>(upCtx), *upgradedTex.Get(),
                            req.cohEntry.resolvedScarlettDesc, req.fullLayout, req.newResolvedVa,
                            0u, req.fullLayout.mipLevels, sparseMinMip, sparseUploadedAny);
                    } else {
                        ScarlettTextureLayout clampedUploadLayout{};
                        if (MakeMipClampedScarlettLayout(req.fullLayout, req.newBaseMip, clampedUploadLayout)) {
                            const D3D12_RESOURCE_DESC clampedDesc = MakeMipClampedScarlettDesc(
                                req.cohEntry.resolvedScarlettDesc, req.newBaseMip);
                            upHr = UploadNonZeroSubresourcesOnly(
                                *static_cast<ScarlettUmaUploader*>(upCtx), *upgradedTex.Get(),
                                clampedDesc, clampedUploadLayout, req.newResolvedVa,
                                0u, clampedUploadLayout.mipLevels, sparseMinMip, sparseUploadedAny);
                        }
                    }
                    if (SUCCEEDED(upHr)) upHr = sparseUploadedAny ? S_OK : S_FALSE;
                } else {
                    upHr = UploadUmaTextureAtBaseMip(
                        *self.device_.Get(), upFn, upCtx, req.cohEntry.resolvedScarlettDesc, req.fullLayout,
                        *upgradedTex.Get(), req.newBaseMip, req.newResolvedVa, !upNeedsZeroClear);
                    if (upNeedsZeroClear && upHr == S_FALSE) {
                        upHr = UploadUmaTextureAtBaseMip(
                            *self.device_.Get(), upFn, upCtx, req.cohEntry.resolvedScarlettDesc, req.fullLayout,
                            *upgradedTex.Get(), req.newBaseMip, req.newResolvedVa, false);
                    }
                }
            }
            if (upHr != S_OK) {
                return out;
            }
            upUploadedOk = true;
            provenSourceMapping = validateSampledSourceMapping();
            // Same provenance rule as initial creation: only a texture
            // about to be content-indexed for other VAs is marked CPU-owned.
            if (hasContentDigest && !upHasZeroSubres &&
                (req.newBaseMip != 0u || provenSourceMapping.Valid())) {
                RecordUploadedContent(upgradedTex.Get());
            }
            // Registration stays unconditional so kept parking works without
            // write-notification proof; cross-VA admission is gated on acquire.
            // A full-range key admits other VAs, so it requires the proven
            // snapshot above; without it the upgraded texture stays a
            // sole-binding upload instead of sharing under an empty snapshot.
            // A clamped key is VA-keyed and keeps the existing admission.
            newHosted = TextureContentStore::Instance().RegisterNewHosted(
                &self, self.device_.Get(), upgradedTex, upVramBytes, req.newBaseMip, req.effectiveMips,
                (hasContentDigest && !upHasZeroSubres &&
                 (req.newBaseMip != 0u || provenSourceMapping.Valid())) ? &newContentKey : nullptr,
                req.curFrame, droppedSuperseded, droppedSupersededBytes);
            if (!newHosted) return out;
        }

        if (reusedFromStore && req.newBaseMip == 0u && !provenSourceMapping.Valid()) {
            // Same gate as a newly registered full texture: the acquired kept
            // copy must not admit another VA while this binding's snapshot is
            // empty. The sole binding below still publishes its upload.
            TextureContentStore::Instance().UnindexHosted(newHosted);
        }
        const UINT64 resolverEpoch = self.umaTextureResolverEpoch_.load(std::memory_order_acquire);
        const bool sidecarOk = reusedFromStore || AttachUmaSidecarHook(upgradedTex.Get(), req.lookupKey, resolverEpoch);
        std::shared_ptr<HostedUmaTexture> displacedHosted;
        Microsoft::WRL::ComPtr<ID3D12Resource> displacedOld;
        UINT64 oldVramBytes = 0ull;
        ScarlettSrvBackingResolver::TextureEvictionFn evictFn = nullptr;
        void* evictCtx = nullptr;
        std::shared_ptr<PhysicalMemoryAccount> upBudget;
        UINT64 upgradedBindingToken = 0ull;
        const bool publishTracking = !reusedFromStore || reusedWasKept;
        const auto key = ToUmaTextureKey(req.lookupKey);
        {
            std::lock_guard<std::mutex> lock(self.mutex_);
            evictFn = self.textureEvictionFn_;
            evictCtx = self.textureEvictionCtx_;
            upBudget = self.vramBudget_;
            if (const auto it = self.umaTextures_.find(key);
                it != self.umaTextures_.end() && it->second.resource.Get() == req.oldResource) {
                oldVramBytes = it->second.bytes;
                displacedHosted = std::move(it->second.hosted);
                displacedOld = std::move(it->second.resource);
                it->second.resource = upgradedTex;
                it->second.hosted = newHosted;
                it->second.bytes = upVramBytes;
                it->second.bindingToken = ++self.nextTextureBindingToken_;
                upgradedBindingToken = it->second.bindingToken;
                // Publish the snapshot in the same critical section as the
                // resource and token it describes. A clamped result clears
                // any wider-range snapshot from the displaced binding.
                it->second.sampledSourceMapping = (req.newBaseMip == 0u)
                    ? provenSourceMapping : mapped_identity::DirectPhysicalSpan{};
                UnlinkBindingCachesLocked(self, key, req.oldResource, displacedHosted && displacedHosted->IsShared());
                if (sidecarOk) {
                    UmaTextureShardedReadCache::Instance().Insert(req.lookupKey, upgradedTex);
                }
                if (publishTracking) {
                    // A live content hit keeps the existing native record and its source VA.
                    const auto upMeta = MakeUmaTextureMeta(
                        req.cohEntry.titleAddr, static_cast<UINT64>(req.fullLayout.totalSizeBytes),
                        req.newHeldBytes, req.newBaseMip, req.cohEntry.resolvedScarlettDesc);
                    try { self.umaTexturesByNative_[upgradedTex.Get()] = upMeta; } catch (...) {}
                    if (sidecarOk) {
                        UmaTextureMetaByNativeCache::Instance().Insert(resolverEpoch, upgradedTex.Get(), upMeta);
                    }
                }
                self.umaTextureBytes_ = TextureContentStore::Instance().SnapshotLiveBytes(&self);
                self.liveUmaTextureBytes_.store(self.umaTextureBytes_, std::memory_order_release);
                self.umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
                out.swapped = true;
            }
        }

        if (out.swapped) {
            bool oldUnreferenced = false, oldEnteredKept = false;
            std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedDead;
            UINT64 droppedDeadBytes = 0ull;
            if (displacedHosted) {
                TextureContentStore::Instance().ReleaseBinding(
                    displacedHosted, req.curFrame, UINT64_MAX, /*allowKeep=*/true,
                    droppedDead, droppedDeadBytes, oldUnreferenced, oldEnteredKept);
            } else if (displacedOld) {
                oldUnreferenced = true;
                droppedDeadBytes = oldVramBytes;
                try { droppedDead.push_back(displacedOld); } catch (...) {}
            }
            if (oldUnreferenced && displacedOld) {
                {
                    std::lock_guard<std::mutex> lock(self.mutex_);
                    EraseUnreferencedTextureCachesLocked(self, req.oldResource);
                    self.umaTextureBytes_ = TextureContentStore::Instance().SnapshotLiveBytes(&self);
                    self.liveUmaTextureBytes_.store(self.umaTextureBytes_, std::memory_order_release);
                }
                if (evictFn) evictFn(evictCtx, displacedOld.Get());
            } else {
                std::lock_guard<std::mutex> lock(self.mutex_);
                self.umaTextureBytes_ = TextureContentStore::Instance().SnapshotLiveBytes(&self);
                self.liveUmaTextureBytes_.store(self.umaTextureBytes_, std::memory_order_release);
            }

            if (publishTracking) {
                UmaTextureCoherencyCache::Instance().Upsert(
                    upgradedTex.Get(),
                    makeUpgradedCoh(!upHasZeroSubres && upUploadedOk, hasContentDigest, newDigestLo, newDigestHi));
            }
            UmaTextureRecencyTracker::Instance().NoteTouched(upgradedTex.Get());
            const UINT64 aliasVa = TranslateScarlettUmaAliasCached(req.cohEntry.titleAddr);
            out.distinctAliasVa = (aliasVa != 0ull && aliasVa != req.cohEntry.titleAddr) ? aliasVa : 0ull;
            const bool stillNeedsUpgrade =
                (req.newBaseMip > req.targetBaseMip) || !upUploadedOk || upHasZeroSubres;
            const bool alreadyShared = TextureContentStore::Instance().IsResourceShared(upgradedTex.Get());
            if (publishTracking &&
                (stillNeedsUpgrade || alreadyShared || IsStreamingCandidateTexture(req.fullLayout, req.cohEntry.totalBytes))) {
                auto recheckEntry = MakeStreamingRecheckEntry(&self, upgradedTex.Get(), req.cohEntry.titleAddr,
                    req.cohEntry.totalBytes, req.lookupKey, req.targetBaseMip, req.newBaseMip,
                    req.curXcrdapiEpoch, provenSourceMapping.Valid() ? provenSourceMapping.mappingGeneration : req.curXmemGen,
                    req.nowMs, req.isBcCreateFmt, req.newHeldBytes, !stillNeedsUpgrade,
                    req.curFrame, out.distinctAliasVa);
                if (alreadyShared) {
                    // Another VA acquired the indexed texture before the swap
                    // above, so no later insertion will register this binding
                    // as the primary source.
                    recheckEntry.bindingToken = upgradedBindingToken;
                    recheckEntry.sharedWriteWatch = true;
                }
                UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(recheckEntry);
            }

            // Retire immediately-dropped resources safely through retiredResources_ so in-flight GPU lists finish.
            std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> overflowRetired;
            UINT64 overflowTexBytes = 0ull, overflowBufBytes = 0ull;
            std::shared_ptr<PhysicalMemoryAccount> overflowBufBudget;
            {
                std::lock_guard<std::mutex> lock(self.mutex_);
                if (!droppedDead.empty()) {
                    const UINT64 perBytes = droppedDeadBytes / droppedDead.size();
                    UINT64 rem = droppedDeadBytes;
                    for (auto& r : droppedDead) {
                        const UINT64 b = (&r == &droppedDead.back()) ? rem : perBytes;
                        rem = (rem >= b) ? (rem - b) : 0ull;
                        self.RetireResourceLocked(std::move(r), b, true, &overflowRetired, &overflowTexBytes, &overflowBufBytes);
                    }
                }
                if (!droppedSuperseded.empty()) {
                    const UINT64 perBytes = droppedSupersededBytes / droppedSuperseded.size();
                    UINT64 rem = droppedSupersededBytes;
                    for (auto& r : droppedSuperseded) {
                        const UINT64 b = (&r == &droppedSuperseded.back()) ? rem : perBytes;
                        rem = (rem >= b) ? (rem - b) : 0ull;
                        self.RetireResourceLocked(std::move(r), b, true, &overflowRetired, &overflowTexBytes, &overflowBufBytes);
                    }
                }
                if (overflowBufBytes) overflowBufBudget = self.vramBudget_;
            }
            overflowRetired.clear();
            if (overflowBufBudget) overflowBufBudget->RecordStagingFree(overflowBufBytes);
            if (upBudget) {
                if (!reusedFromStore && upVramBytes > 0ull) upBudget->RecordSrvTextureAlloc(upVramBytes);
                if (overflowTexBytes > 0ull) upBudget->RecordSrvTextureFree(overflowTexBytes);
                SyncBudgetKeptCacheBytes(&self, upBudget);
            }
            out.uploadedOk = upUploadedOk;
            out.upgradedTex = std::move(upgradedTex);
            return out;
        }

        // Lost race to another thread: cleanly release our temporary binding.
        bool tmpUnref = false, tmpKept = false;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> tmpDrop;
        UINT64 tmpDropBytes = 0ull;
        if (newHosted) {
            TextureContentStore::Instance().ReleaseBinding(
                newHosted, req.curFrame, 0ull, /*allowKeep=*/false,
                tmpDrop, tmpDropBytes, tmpUnref, tmpKept);
        }
        tmpDrop.clear();
        droppedSuperseded.clear();
        if (upBudget && droppedSupersededBytes > 0ull) {
            upBudget->RecordSrvTextureFree(droppedSupersededBytes);
        }
        SyncBudgetKeptCacheBytes(&self, upBudget);
        return out;
    }

    struct CoherencyRefreshContext {
        const UmaTextureLookupKey& lookupKey;
        D3D12_RESOURCE_DIMENSION expectedDim = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        UINT64 resWidth = 0ull;
        UINT resHeight = 0u;
        UINT16 resDepthOrArray = 1u;
        UINT16 effectiveMips = 1u;
        DXGI_FORMAT createFmt = DXGI_FORMAT_UNKNOWN;
        bool isBcCreateFmt = false;
        UINT minResidentMip = 0u;
        uint64_t curXcrdapiEpoch = 0ull;
        bool allowInlineMipUpgrade = false;
        bool isEagerPath = false;
    };

    // COW-detaches the single VA binding identified by key from a shared
    // content-store texture, mirroring NotifyUmaTextureCpuWrite. Returns true
    // when the binding was detached and the caller must re-resolve the VA.
    static bool DetachSharedBindingForWrite(
        ScarlettSrvBackingResolver& self, const ScarlettSrvBackingResolver::UmaTextureKey& key,
        ID3D12Resource* cachedTex, UINT64 bindingToken = 0ull,
        std::vector<UINT64>* outRebindTitleVas = nullptr, bool allowLastBinding = false) noexcept
    {
        std::shared_ptr<HostedUmaTexture> detached;
        {
            std::lock_guard<std::mutex> lock(self.mutex_);
            const auto it = self.umaTextures_.find(key);
            if (it == self.umaTextures_.end() || it->second.resource.Get() != cachedTex ||
                (bindingToken != 0ull && it->second.bindingToken != bindingToken) ||
                !it->second.hosted) {
                return false;
            }
            const bool hasSharedBindings = it->second.hosted->IsShared();
            if (!hasSharedBindings && !allowLastBinding) return false;
            if (outRebindTitleVas) {
                // Do not detach a live descriptor source unless this pass can
                // deliver the exact VA to the descriptor bridge for rebinding.
                try { outRebindTitleVas->push_back(key.address); } catch (...) { return false; }
            }
            detached = std::move(it->second.hosted);
            self.EraseUmaTextureNodeLocked(it);
            UnlinkBindingCachesLocked(self, key, cachedTex, hasSharedBindings);
        }
        const UINT64 curFrame = UmaTextureRecencyTracker::Instance().CurrentFrame();
        const auto budget = SnapshotAccount(self);
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> dropped;
        UINT64 droppedBytes = 0ull;
        bool unref = false, kept = false;
        TextureContentStore::Instance().ReleaseBinding(
            detached, curFrame, UINT64_MAX, /*allowKeep=*/true, dropped, droppedBytes, unref, kept);
        dropped.clear();
        if (budget) {
            if (droppedBytes > 0ull) budget->RecordSrvTextureFree(droppedBytes);
            SyncBudgetKeptCacheBytes(&self, budget);
        }
        if (!outRebindTitleVas) {
            UmaStreamingRecheckRegistry::Instance().EnqueuePendingRebindVa(
                &self, key.address, TranslateScarlettUmaAliasCached(key.address));
        }
        std::lock_guard<std::mutex> lock(self.mutex_);
        self.umaTextureBytes_ = TextureContentStore::Instance().SnapshotLiveBytes(&self);
        self.liveUmaTextureBytes_.store(self.umaTextureBytes_, std::memory_order_release);
        return true;
    }

    static void RefreshCachedCoherency(
        ScarlettSrvBackingResolver& self, Microsoft::WRL::ComPtr<ID3D12Resource>& cachedTexRef,
        const CoherencyRefreshContext& ctx) noexcept
    {
        ID3D12Resource* cachedTex = cachedTexRef.Get();
        if (!cachedTex || !self.device_) return;
        UmaTextureCoherencyEntry cohEntry{};
        if (!UmaTextureCoherencyCache::Instance().Lookup(cachedTex, cohEntry) ||
            cohEntry.totalBytes == 0ull || cohEntry.titleAddr == 0ull) return;
        const UINT effectiveWantedBaseMip = (std::min)(cohEntry.wantedBaseMip, ctx.minResidentMip);
        if (ctx.minResidentMip < cohEntry.wantedBaseMip) {
            UmaTextureCoherencyCache::Instance().LowerWantedBaseMip(cachedTex, ctx.minResidentMip);
        }
        if (cohEntry.allocatedBaseMip > 0u) {
            if (!ctx.allowInlineMipUpgrade) {
                if (ctx.minResidentMip < cohEntry.allocatedBaseMip || !cohEntry.uploaded) {
                    UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                        MakeStreamingRecheckEntry(&self, cachedTex, cohEntry.titleAddr, cohEntry.totalBytes,
                            ctx.lookupKey, ctx.minResidentMip, cohEntry.allocatedBaseMip,
                            cohEntry.xcrdapiWriteEpoch, cohEntry.lastCheckedXmemGen,
                            ::GetTickCount64(), ctx.isBcCreateFmt, cohEntry.heldBytes, false, 0ull));
                }
                return;
            }
            auto& xcrdapiTracker = XcrdapiDirtyRangeTracker::Instance();
            const UINT64 curCohFrame = UmaTextureRecencyTracker::Instance().CurrentFrame();
            const UINT64 curXmemGen = QueryXMemMappingGenerationSrv();
            const UINT64 ownedSpanBytes = (cohEntry.heldBytes > 0ull) ? cohEntry.heldBytes : cohEntry.totalBytes;
            const UINT64 xcrdapiProbeBytes = (cohEntry.allocatedBaseMip > effectiveWantedBaseMip)
                ? cohEntry.totalBytes : ownedSpanBytes;
            bool xcrdapiDirty = IsUmaRangeXcrdapiDirty(
                xcrdapiTracker, cohEntry.titleAddr, xcrdapiProbeBytes, cohEntry.xcrdapiWriteEpoch);
            if (!xcrdapiDirty && ctx.lookupKey.address != 0ull &&
                ctx.lookupKey.address != cohEntry.titleAddr) {
                xcrdapiDirty = IsUmaRangeXcrdapiDirty(
                    xcrdapiTracker, ctx.lookupKey.address, xcrdapiProbeBytes, cohEntry.xcrdapiWriteEpoch);
            }
            const bool xmemChanged = (curXmemGen != 0ull && curXmemGen != cohEntry.lastCheckedXmemGen);
            const bool wantFinerThanAllocated = (effectiveWantedBaseMip < cohEntry.allocatedBaseMip);
            if (!wantFinerThanAllocated && !xcrdapiDirty && !xmemChanged && cohEntry.uploaded) return;
            // Same-frame fast skip for Reserved/clamped streaming textures: once we have
            // already probed this texture on the current frame and xcrdapi has not dirtied
            // its VA range, avoid repeating ComputeScarlettTextureLayout +
            // ProbeMipOnDemandActiveBase inline during descriptor resolution even if
            // unrelated XMem commits bumped the global mapping generation mid-frame.
            // Any new streaming residency will be picked up by the background recheck
            // queue or on the next frame.
            if (cohEntry.uploaded && !xcrdapiDirty &&
                curCohFrame != 0ull && cohEntry.lastCheckedFrame == curCohFrame) {
                if (wantFinerThanAllocated && (xmemChanged || ctx.minResidentMip < cohEntry.wantedBaseMip)) {
                    UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                        MakeStreamingRecheckEntry(&self, cachedTex, cohEntry.titleAddr, cohEntry.totalBytes,
                            ctx.lookupKey, effectiveWantedBaseMip, cohEntry.allocatedBaseMip,
                            ctx.curXcrdapiEpoch, curXmemGen, ::GetTickCount64(),
                            ctx.isBcCreateFmt, ownedSpanBytes, false, curCohFrame));
                }
                return;
            }
            ScarlettTextureLayout fullLayout{};
            if (pc_compat::ComputeScarlettTextureLayout(cohEntry.resolvedScarlettDesc, fullLayout) != S_OK) return;
            UINT newBaseMip = cohEntry.allocatedBaseMip;
            UINT64 newResolvedVa = cohEntry.titleAddr, newHeldBytes = ownedSpanBytes;
            bool newAnyMapped = false;
            const auto foreignCtx = MakeForeignTextureProbeCtx(self.registry_.get(), cohEntry.titleAddr);
            ProbeMipOnDemandActiveBase(fullLayout, ctx.expectedDim, ctx.resWidth, ctx.resHeight, ctx.isBcCreateFmt,
                cohEntry.titleAddr, effectiveWantedBaseMip, newBaseMip, newResolvedVa, newAnyMapped, &newHeldBytes,
                &IsRangeForeignTextureCallback, &foreignCtx);
            const bool isSharedTex = TextureContentStore::Instance().IsResourceShared(cachedTex);
            bool allCommittedZero = false;
            if (newAnyMapped && newBaseMip < cohEntry.allocatedBaseMip) {
                UINT nonZeroBase = newBaseMip;
                UINT64 nonZeroHeldBytes = newHeldBytes;
                if (FindFirstNonZeroCommittedBaseMip(
                        fullLayout, ctx.expectedDim, ctx.resWidth, ctx.resHeight, ctx.isBcCreateFmt,
                        newResolvedVa, newBaseMip, nonZeroBase, &nonZeroHeldBytes,
                        /*alignBaseMipForClamp=*/true)) {
                    if (nonZeroBase > newBaseMip) {
                        newBaseMip = nonZeroBase;
                        newHeldBytes = nonZeroHeldBytes;
                    }
                } else {
                    newBaseMip = cohEntry.allocatedBaseMip;
                    newHeldBytes = ownedSpanBytes;
                    allCommittedZero = true;
                }
            }
            const auto registerRecheck = [&]() noexcept {
                UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                    MakeStreamingRecheckEntry(&self, cachedTex, cohEntry.titleAddr, cohEntry.totalBytes,
                        ctx.lookupKey, effectiveWantedBaseMip, cohEntry.allocatedBaseMip,
                        ctx.curXcrdapiEpoch, curXmemGen, ::GetTickCount64(),
                        ctx.isBcCreateFmt, ownedSpanBytes, false, curCohFrame));
            };
            if (newAnyMapped && newBaseMip != cohEntry.allocatedBaseMip &&
                (newBaseMip < cohEntry.allocatedBaseMip || (cohEntry.uploaded && newBaseMip > cohEntry.allocatedBaseMip))) {
                const ClampedUpgradeRequest upReq{
                    cachedTex, ctx.lookupKey, cohEntry, fullLayout, ctx.expectedDim, ctx.resWidth, ctx.resHeight,
                    ctx.resDepthOrArray, ctx.effectiveMips, ctx.createFmt, ctx.isBcCreateFmt, effectiveWantedBaseMip,
                    newBaseMip, newResolvedVa, newHeldBytes, curCohFrame, ctx.curXcrdapiEpoch, curXmemGen,
                    ::GetTickCount64(), false, nullptr, nullptr};
                ClampedUpgradeOutcome upOut = TryUpgradeClampedTexture(self, upReq);
                if (upOut.skippedZeroFineMips) {
                    registerRecheck();
                    UmaTextureCoherencyCache::Instance().NoteCheckedFrame(
                        cachedTex, curCohFrame, ctx.curXcrdapiEpoch, curXmemGen);
                    return;
                }
                if (upOut.swapped) {
                    UmaStreamingRecheckRegistry::Instance().EnqueuePendingRebindVa(&self, cohEntry.titleAddr, upOut.distinctAliasVa);
                    if (upOut.uploadedOk) g_umaInlineMipUpgradesOk.fetch_add(1ull, std::memory_order_relaxed);
                    cachedTexRef = std::move(upOut.upgradedTex);
                }
                return;
            }
            if (newAnyMapped && !allCommittedZero && !isSharedTex && (xcrdapiDirty || !cohEntry.uploaded)) {
                ScarlettSrvBackingResolver::UploadTextureFn upFn = nullptr;
                void* upCtx = nullptr;
                SnapshotUploader(self, upFn, upCtx);
                const bool isProdUp = (upFn == &ScarlettUmaUploader::UploadTextureCallback && upCtx != nullptr);
                const bool stillHasZeroSubres =
                    !cohEntry.uploaded && isProdUp &&
                    (fullLayout.slices > 1u || fullLayout.mipLevels > cohEntry.allocatedBaseMip + 1u) &&
                    HasAnyZeroOrUnreadableMipOrSlice(fullLayout, newResolvedVa, cohEntry.allocatedBaseMip, fullLayout.mipLevels);
                if (stillHasZeroSubres) {
                    if (xcrdapiDirty || cohEntry.minUploadedMip > cohEntry.allocatedBaseMip) {
                        UINT sparseMinMip = cohEntry.minUploadedMip;
                        bool sparseUploadedAny = false;
                        HRESULT reupHr = S_FALSE;
                        if (cohEntry.allocatedBaseMip == 0u) {
                            reupHr = UploadNonZeroSubresourcesOnly(
                                *static_cast<ScarlettUmaUploader*>(upCtx), *cachedTex, cohEntry.resolvedScarlettDesc,
                                fullLayout, newResolvedVa, 0u, fullLayout.mipLevels,
                                sparseMinMip, sparseUploadedAny);
                        } else {
                            ScarlettTextureLayout clampedUploadLayout{};
                            if (MakeMipClampedScarlettLayout(fullLayout, cohEntry.allocatedBaseMip, clampedUploadLayout)) {
                                const D3D12_RESOURCE_DESC clampedDesc = MakeMipClampedScarlettDesc(
                                    cohEntry.resolvedScarlettDesc, cohEntry.allocatedBaseMip);
                                UINT clampedMin = UINT_MAX;
                                reupHr = UploadNonZeroSubresourcesOnly(
                                    *static_cast<ScarlettUmaUploader*>(upCtx), *cachedTex, clampedDesc,
                                    clampedUploadLayout, newResolvedVa, 0u, clampedUploadLayout.mipLevels,
                                    clampedMin, sparseUploadedAny);
                                if (sparseUploadedAny && clampedMin != UINT_MAX) {
                                    sparseMinMip = (std::min)(sparseMinMip, cohEntry.allocatedBaseMip + clampedMin);
                                }
                            }
                        }
                        if (SUCCEEDED(reupHr)) {
                            UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                                cachedTex, false, 0ull, 0ull, sparseMinMip,
                                /*uploaded=*/false, curCohFrame, ctx.curXcrdapiEpoch);
                        }
                    }
                    UmaTextureCoherencyCache::Instance().NoteCheckedFrame(
                        cachedTex, curCohFrame, ctx.curXcrdapiEpoch, curXmemGen);
                } else {
                    const HRESULT reupHr = UploadUmaTextureAtBaseMip(
                        *self.device_.Get(), upFn, upCtx, cohEntry.resolvedScarlettDesc, fullLayout,
                        *cachedTex, cohEntry.allocatedBaseMip, newResolvedVa, !cohEntry.uploaded);
                    if (SUCCEEDED(reupHr)) {
                        UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                            cachedTex, false, 0ull, 0ull, cohEntry.allocatedBaseMip,
                            (reupHr == S_OK || cohEntry.uploaded), curCohFrame, ctx.curXcrdapiEpoch);
                        UmaTextureCoherencyCache::Instance().NoteCheckedFrame(
                            cachedTex, curCohFrame, ctx.curXcrdapiEpoch, curXmemGen);
                        if (reupHr == S_OK && !cohEntry.uploaded) g_umaInlineMipUpgradesOk.fetch_add(1ull, std::memory_order_relaxed);
                    }
                }
                if (wantFinerThanAllocated || stillHasZeroSubres) registerRecheck();
            } else {
                if (wantFinerThanAllocated) registerRecheck();
                UmaTextureCoherencyCache::Instance().NoteCheckedFrame(
                    cachedTex, curCohFrame, ctx.curXcrdapiEpoch, curXmemGen);
            }
            return;
        }
        // Each live shared binding owns its own dirty-range watch. Inline
        // demand only detaches the requested binding when it was written.
        if (TextureContentStore::Instance().IsResourceShared(cachedTex)) {
            auto& sharedTracker = XcrdapiDirtyRangeTracker::Instance();
            const UINT64 reqVa = ctx.lookupKey.address;
            const bool reqDirty = sharedTracker.WasRangeWrittenSince(reqVa, cohEntry.totalBytes, cohEntry.xcrdapiWriteEpoch);
            if (reqDirty && DetachSharedBindingForWrite(self, ToUmaTextureKey(ctx.lookupKey), cachedTex)) {
                cachedTexRef.Reset();
                return;
            }
            if (!reqDirty) {
                const UINT64 curCohFrame = UmaTextureRecencyTracker::Instance().CurrentFrame();
                if (curCohFrame != 0ull && curCohFrame != cohEntry.lastCheckedFrame) {
                    UmaTextureCoherencyCache::Instance().NoteCheckedFrame(cachedTex, curCohFrame);
                }
            }
            return;
        }
        // A binding may have become the sole owner after the coherency lookup.
        // Reload the migrated source before sampling bytes from that binding.
        if (ctx.lookupKey.address != cohEntry.titleAddr &&
            (!UmaTextureCoherencyCache::Instance().Lookup(cachedTex, cohEntry) ||
             ctx.lookupKey.address != cohEntry.titleAddr)) return;
        if (ctx.isEagerPath && ctx.minResidentMip != 0u && cohEntry.minUploadedMip <= ctx.minResidentMip) return;
        auto& xcrdapiTracker = XcrdapiDirtyRangeTracker::Instance();
        if (ctx.isEagerPath) xcrdapiTracker.DrainThrottled();
        bool xcrdapiDirty = IsUmaRangeXcrdapiDirty(
            xcrdapiTracker, cohEntry.titleAddr, cohEntry.totalBytes, cohEntry.xcrdapiWriteEpoch);
        if (!xcrdapiDirty && ctx.lookupKey.address != 0ull &&
            ctx.lookupKey.address != cohEntry.titleAddr) {
            xcrdapiDirty = IsUmaRangeXcrdapiDirty(
                xcrdapiTracker, ctx.lookupKey.address, cohEntry.totalBytes, cohEntry.xcrdapiWriteEpoch);
        }
        const UINT64 curCohFrame = UmaTextureRecencyTracker::Instance().CurrentFrame();
        if (ctx.isEagerPath) {
            if (!xcrdapiDirty && curCohFrame != 0ull && cohEntry.lastCheckedFrame == curCohFrame &&
                cohEntry.uploaded && cohEntry.hasDigest && cohEntry.minUploadedMip == 0u &&
                cohEntry.totalBytes > 256ull * 1024ull &&
                IsBlockCompressedFormat(cohEntry.resolvedScarlettDesc.Format)) return;
        } else {
            const bool isDynamicFmt = !IsBlockCompressedFormat(cohEntry.resolvedScarlettDesc.Format);
            const bool needUpgrade = !cohEntry.uploaded || (cohEntry.minUploadedMip > ctx.minResidentMip);
            const bool needDynamicRefresh = isDynamicFmt && (curCohFrame == 0ull || cohEntry.lastCheckedFrame != curCohFrame);
            if (!needUpgrade && !needDynamicRefresh && !xcrdapiDirty) return;
        }
        if (!IsUnsharedSourceCurrent(cachedTex, cohEntry.titleAddr)) return;
        UINT64 probeVa = 0ull;
        bool readable = false;
        ResolveUmaProbeAddressWithAlias(cohEntry.titleAddr, static_cast<size_t>(cohEntry.totalBytes), probeVa, readable);
        const bool fullDigest = ShouldUseFullUmaTextureDigest(
            cohEntry.totalBytes, cohEntry.resolvedScarlettDesc.Format, cohEntry.isPinned);
        const uint64_t epochUpdate = ctx.isEagerPath ? UINT64_MAX : ctx.curXcrdapiEpoch;
        ScarlettSrvBackingResolver::UploadTextureFn reuploadFn = nullptr;
        void* reuploadCtx = nullptr;
        SnapshotUploader(self, reuploadFn, reuploadCtx);
        if (readable) {
            RefreshFullRangeUmaTextureCoherency(
                *self.device_.Get(), *cachedTex, cohEntry, probeVa, ctx.minResidentMip,
                fullDigest, ctx.isEagerPath ? false : xcrdapiDirty,
                curCohFrame, epochUpdate, reuploadFn, reuploadCtx);
            return;
        }
        if (!ctx.isEagerPath && cohEntry.uploaded && cohEntry.minUploadedMip <= ctx.minResidentMip && !xcrdapiDirty) return;
        ScarlettTextureLayout cohLayout{};
        if (pc_compat::ComputeScarlettTextureLayout(cohEntry.resolvedScarlettDesc, cohLayout) != S_OK ||
            cohLayout.MinResidentBytes() == 0u) return;
        UINT64 minProbeVa = 0ull;
        bool minReadable = false;
        ResolveUmaProbeAddressWithAlias(cohEntry.titleAddr, static_cast<size_t>(cohLayout.MinResidentBytes()), minProbeVa, minReadable);
        if (ctx.isEagerPath) {
            if (!IsStreamingCandidateTexture(cohLayout, cohEntry.totalBytes) && ctx.minResidentMip == 0u && minReadable) {
                uint64_t curLo = 0ull, curHi = 0ull;
                if (SafeHashUmaBytes128(minProbeVa, static_cast<UINT64>(cohLayout.MinResidentBytes()), fullDigest, curLo, curHi)) {
                    if (cohEntry.minUploadedMip > 0u || !cohEntry.hasDigest ||
                        curLo != cohEntry.digestLo || curHi != cohEntry.digestHi) {
                        std::vector<std::byte> safeCopy;
                        if (ReadUmaMemorySafe(minProbeVa, cohLayout.totalSizeBytes, safeCopy)) {
                            HRESULT reuploadHr = E_FAIL;
                            if (reuploadFn) {
                                reuploadHr = reuploadFn(reuploadCtx, *self.device_.Get(), *cachedTex,
                                                        cohEntry.resolvedScarlettDesc, safeCopy.data());
                                if (cohEntry.uploaded && reuploadHr == S_FALSE &&
                                    reuploadFn == &ScarlettUmaUploader::UploadTextureCallback && reuploadCtx) {
                                    reuploadHr = static_cast<ScarlettUmaUploader*>(reuploadCtx)->UploadTextureNow(
                                        *cachedTex, cohEntry.resolvedScarlettDesc, safeCopy.data(),
                                        D3D12_RESOURCE_STATE_COMMON, false);
                                }
                            }
                            if (SUCCEEDED(reuploadHr)) {
                                UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                                    cachedTex, true, curLo, curHi, 0u, (reuploadHr == S_OK || cohEntry.uploaded), curCohFrame);
                            }
                        }
                    } else if (curCohFrame != 0ull && curCohFrame != cohEntry.lastCheckedFrame) {
                        UmaTextureCoherencyCache::Instance().NoteCheckedFrame(cachedTex, curCohFrame);
                    }
                }
            } else if (cohEntry.minUploadedMip > ctx.minResidentMip || !cohEntry.hasDigest) {
                const UINT newMinMip = minReadable ? 0u : ((ctx.minResidentMip > 0u) ? ctx.minResidentMip : 1u);
                UploadPartialResidentUmaMipsCoherency(
                    *cachedTex, cohEntry, cohLayout, minProbeVa, ctx.minResidentMip, newMinMip,
                    fullDigest, true, true, curCohFrame, UINT64_MAX, reuploadFn, reuploadCtx);
            }
            return;
        }
        const UINT newMinMip = (ctx.minResidentMip > 0u) ? ctx.minResidentMip : 1u;
        const UINT effectiveNewMinMip =
            (ctx.minResidentMip == 0u && IsMip0ReadableAcrossSlices(cohLayout, cohEntry.titleAddr)) ? 0u : newMinMip;
        UploadPartialResidentUmaMipsCoherency(
            *cachedTex, cohEntry, cohLayout, minProbeVa, ctx.minResidentMip, effectiveNewMinMip,
            fullDigest, false, false, curCohFrame, ctx.curXcrdapiEpoch, reuploadFn, reuploadCtx);
    }

    struct NewTextureRequest {
        const ScarlettSrvBackingResolver::UmaTextureKey& key;
        const UmaTextureLookupKey& lookupKey;
        const D3D12_RESOURCE_DESC& resolvedScarlettDesc;
        const ScarlettTextureLayout& layout;
        D3D12_RESOURCE_DIMENSION expectedDim = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        UINT64 resWidth = 0ull;
        UINT resHeight = 0u;
        UINT16 resDepthOrArray = 1u;
        UINT16 effectiveMips = 1u;
        DXGI_FORMAT createFmt = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT viewFmt = DXGI_FORMAT_UNKNOWN;
        UINT64 titleAddr = 0ull;
        UINT64 initialReadableAddr = 0ull;
        bool initialReservedStreaming = false;
        bool isPinned = false;
        UINT minResidentMip = 0u;
        uint64_t curXcrdapiEpoch = 0ull;
        bool clampOnlyForProductionUploader = false;
        ScarlettSrvBackingResolver::UploadTextureFn customUploader = nullptr;
        void* customCtx = nullptr;
        const char** outFailureStage = nullptr;
        UINT64* outFailureVramBytes = nullptr;
    };

    static void PublishUploadedTextureTracking(
        ScarlettSrvBackingResolver& self, const NewTextureRequest& req, ID3D12Resource* tex,
        bool isBcCreateFmt, bool isStreamingCandidate, UINT allocBaseMip, UINT64 heldBytes,
        UINT uploadedMinMip, bool uploadedAny, bool hasInitDigest,
        uint64_t initDigestLo, uint64_t initDigestHi) noexcept
    {
        const UINT64 initFrame = UmaTextureRecencyTracker::Instance().CurrentFrame();
        auto& xcrdapiTracker = XcrdapiDirtyRangeTracker::Instance();
        xcrdapiTracker.DrainThrottled();
        const uint64_t initXcrdapiEpoch = (req.curXcrdapiEpoch != 0ull)
            ? req.curXcrdapiEpoch : xcrdapiTracker.CurrentEpoch();
        const UINT64 initXmemGen = QueryXMemMappingGenerationSrv();
        const DXGI_FORMAT initNeutralHintFmt =
            ResolveNeutralGraySemanticHint(req.viewFmt, req.resolvedScarlettDesc.Format);
        UmaTextureCoherencyCache::Instance().Upsert(
            tex, UmaTextureCoherencyEntry{
                req.titleAddr, static_cast<UINT64>(req.layout.totalSizeBytes),
                initDigestLo, initDigestHi, uploadedMinMip, uploadedAny, hasInitDigest,
                req.isPinned, req.resolvedScarlettDesc, initFrame, allocBaseMip,
                initXcrdapiEpoch, initXmemGen, req.minResidentMip, heldBytes, 0ull, false,
                initNeutralHintFmt});
        const bool needsActiveRecheck =
            (allocBaseMip > req.minResidentMip) || !uploadedAny || (uploadedMinMip > req.minResidentMip);
        if (needsActiveRecheck || isStreamingCandidate) {
            UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                MakeStreamingRecheckEntry(&self, tex, req.titleAddr,
                    static_cast<UINT64>(req.layout.totalSizeBytes), req.lookupKey,
                    req.minResidentMip, allocBaseMip, initXcrdapiEpoch, initXmemGen,
                    ::GetTickCount64(), isBcCreateFmt, heldBytes, !needsActiveRecheck, initFrame));
        }
    }

    static HRESULT CreateAndUploadNewTexture(
        ScarlettSrvBackingResolver& self, const NewTextureRequest& req,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outTex) noexcept
    {
        outTex.Reset();
        const bool isBcCreateFmt = IsBlockCompressedFormat(req.createFmt);
        const bool isStreamingCandidate =
            IsStreamingCandidateTexture(req.layout, static_cast<UINT64>(req.layout.totalSizeBytes));
        UINT64 readableAddr = req.initialReadableAddr;
        bool isReservedStreaming = req.initialReservedStreaming;
        UINT allocatedBaseMip = 0u;
        UINT64 probedBaseVa = readableAddr;
        bool anyMipMapped = !isReservedStreaming;
        UINT64 heldBytes = static_cast<UINT64>(req.layout.totalSizeBytes);
        const auto foreignCtx = MakeForeignTextureProbeCtx(self.registry_.get(), req.titleAddr);
        ProbeMipOnDemandActiveBase(req.layout, req.expectedDim, req.resWidth, req.resHeight, isBcCreateFmt,
            req.titleAddr, req.minResidentMip, allocatedBaseMip, probedBaseVa, anyMipMapped, &heldBytes,
            &IsRangeForeignTextureCallback, &foreignCtx);
        if (anyMipMapped && probedBaseVa != 0ull) { readableAddr = probedBaseVa; isReservedStreaming = false; }
        else if (!anyMipMapped) { isReservedStreaming = true; }
        const bool hasAliasedMip = !isReservedStreaming && readableAddr != req.titleAddr;
        // A mip or slice can read through a logical peer while another uses
        // a direct mapping. The remaining probes must use the title VA so
        // each read can resolve its own mapping.
        readableAddr = req.titleAddr;
        if (req.clampOnlyForProductionUploader && allocatedBaseMip > 0u &&
            !(req.customUploader == &ScarlettUmaUploader::UploadTextureCallback && req.customCtx != nullptr)) {
            allocatedBaseMip = 0u;
            heldBytes = static_cast<UINT64>(req.layout.totalSizeBytes);
        }
        const bool isProdUploader =
            (req.customUploader == &ScarlettUmaUploader::UploadTextureCallback && req.customCtx != nullptr);
        const bool isYCbCrChromaFmt =
            req.createFmt == DXGI_FORMAT_R8G8_TYPELESS ||
            req.createFmt == DXGI_FORMAT_R8G8_UNORM ||
            req.createFmt == DXGI_FORMAT_R16G16_TYPELESS ||
            req.createFmt == DXGI_FORMAT_R16G16_UNORM;
        const bool canClampByContent =
            IsMipOnDemandEnabled() && isStreamingCandidate &&
            (!req.clampOnlyForProductionUploader || isProdUploader);
        const bool shouldProbeZeroHeadMips =
            anyMipMapped && req.layout.mipLevels > 1u &&
            (canClampByContent || (isProdUploader && (isBcCreateFmt || isYCbCrChromaFmt)));
        UINT exactNonZeroMip = allocatedBaseMip;
        bool allCommittedMipsZero = false;
        if (shouldProbeZeroHeadMips) {
            UINT nonZeroBase = allocatedBaseMip;
            if (FindFirstNonZeroCommittedBaseMip(
                    req.layout, req.expectedDim, req.resWidth, req.resHeight, isBcCreateFmt,
                    readableAddr, allocatedBaseMip, nonZeroBase, nullptr, /*alignBaseMipForClamp=*/false)) {
                exactNonZeroMip = nonZeroBase;
                if (canClampByContent) {
                    const UINT clampedBase = ClampContentBaseMipForAllocation(
                        req.layout, req.expectedDim, req.resWidth, req.resHeight, isBcCreateFmt,
                        exactNonZeroMip, allocatedBaseMip);
                    if (clampedBase > allocatedBaseMip) {
                        allocatedBaseMip = clampedBase;
                        heldBytes = ComputeHeldBytesForBaseMip(req.layout, clampedBase);
                    }
                }
            } else {
                allCommittedMipsZero = true;
            }
        }

        // 1. Reuse a live native texture only when the full backing resolved
        //    to its logical peer in the current XMem generation.
        const UINT64 curFrame = UmaTextureRecencyTracker::Instance().CurrentFrame();
        UINT64 aliasVa = req.titleAddr;
        UINT64 before = 0ull;
        if (hasAliasedMip && allocatedBaseMip == 0u &&
            mapped_identity::TryGetStableMappingGeneration(before) &&
            mapped_identity::QueryUmaRange(req.titleAddr, req.layout.totalSizeBytes, &aliasVa) == MEM_COMMIT &&
            aliasVa != 0ull && aliasVa != req.titleAddr) {
            ScarlettSrvBackingResolver::UmaTextureKey aliasKey = req.key;
            aliasKey.address = aliasVa;
            std::shared_ptr<HostedUmaTexture> aliasHosted;
            {
                std::lock_guard<std::mutex> lock(self.mutex_);
                UINT64 after = 0ull;
                if (const auto ait = self.umaTextures_.find(aliasKey);
                    ait != self.umaTextures_.end() && ait->second.hosted && ait->second.hosted->resource &&
                    ait->second.hosted->allocatedBaseMip == allocatedBaseMip &&
                    mapped_identity::TryGetStableMappingGeneration(after) && before == after) {
                    aliasHosted = ait->second.hosted;
                }
            }
            if (aliasHosted && TextureContentStore::Instance().BindExistingHosted(aliasHosted, curFrame)) {
                const UINT64 aliasHeld = ComputeHeldBytesForBaseMip(req.layout, aliasHosted->allocatedBaseMip);
                self.InsertOrReuseUmaTexture(req.key, aliasHosted, /*isNewlyAllocated=*/false, req.isPinned,
                    MakeUmaTextureMeta(req.titleAddr, static_cast<UINT64>(req.layout.totalSizeBytes),
                                       aliasHeld, aliasHosted->allocatedBaseMip, req.resolvedScarlettDesc), {}, outTex);
                if (outTex) return S_OK;
            }
        }

        // 2. Content-identity sharing (TextureContentStore):
        //    compute full 128-bit digest of resident [allocatedBaseMip .. effectiveMips) BEFORE
        //    allocating any GPU texture. Live OR kept hits reuse the existing GPU resource directly.
        uint64_t contentDigestLo = 0ull, contentDigestHi = 0ull;
        bool hasContentDigest = false;
        TextureContentKey contentKey{};
        // Bracket content sampling. A mapping first observed after the hash
        // or upload does not certify the bytes used by either operation.
        const auto sourceMapping = allocatedBaseMip == 0u && !isReservedStreaming &&
            !hasAliasedMip && !allCommittedMipsZero
            ? QueryDirectPhysicalSpanCached(req.titleAddr, req.layout.totalSizeBytes)
            : mapped_identity::DirectPhysicalSpan{};
        const auto validatedSourceMapping = [&]() noexcept {
            UINT64 generation = 0ull;
            return sourceMapping.Valid() && mapped_identity::TryGetStableMappingGeneration(generation) &&
                generation == sourceMapping.mappingGeneration ? sourceMapping : mapped_identity::DirectPhysicalSpan{};
        };
        if (!isReservedStreaming && !allCommittedMipsZero) {
            hasContentDigest = HashResidentMipRange128(
                req.layout, readableAddr, allocatedBaseMip, req.effectiveMips,
                contentDigestLo, contentDigestHi);
            if (hasContentDigest) {
                contentKey = MakeTextureContentKey(
                    &self, req.expectedDim, req.resWidth, req.resHeight, req.resDepthOrArray,
                    req.effectiveMips, req.createFmt, req.resolvedScarlettDesc.Format,
                    req.resolvedScarlettDesc.Layout, allocatedBaseMip, req.titleAddr,
                    contentDigestLo, contentDigestHi);
                std::shared_ptr<HostedUmaTexture> reusedHosted;
                bool wasKept = false;
                bool acquiredContent = false;
                for (int attempt = 0; attempt < 3 && !acquiredContent; ++attempt) {
                    Microsoft::WRL::ComPtr<ID3D12Resource> candidate;
                    bool candidateWasKept = false;
                    if (!TextureContentStore::Instance().PeekByContentKey(contentKey, candidate, candidateWasKept)) {
                        break;
                    }
                    if (!candidateWasKept && contentKey.clampedTitleAddr == 0ull &&
                        !CrossVaContentSharingProven(candidate.Get())) {
                        break;
                    }
                    if (!TextureContentStore::Instance().AcquireByContentKey(contentKey, curFrame, reusedHosted, wasKept) ||
                        !reusedHosted || !reusedHosted->resource) {
                        break;
                    }
                    // Even the same resource can go from kept to live
                    // or lose its CPU proof between Peek and Acquire.
                    if (wasKept || contentKey.clampedTitleAddr != 0ull ||
                        CrossVaContentSharingProven(reusedHosted->resource.Get())) {
                        acquiredContent = true;
                    } else {
                        ReleaseAcquiredContentBinding(self, reusedHosted, curFrame);
                        reusedHosted.reset();
                    }
                }
                if (acquiredContent) {
                    const UINT64 reusedHeld = ComputeHeldBytesForBaseMip(req.layout, reusedHosted->allocatedBaseMip);
                    self.InsertOrReuseUmaTexture(req.key, reusedHosted, /*isNewlyAllocated=*/false, req.isPinned,
                        MakeUmaTextureMeta(req.titleAddr, static_cast<UINT64>(req.layout.totalSizeBytes),
                                           reusedHeld, reusedHosted->allocatedBaseMip, req.resolvedScarlettDesc),
                        validatedSourceMapping(), outTex);
                    if (outTex) {
                        if (wasKept && outTex.Get() == reusedHosted->resource.Get()) {
                            PublishUploadedTextureTracking(
                                self, req, outTex.Get(), isBcCreateFmt, isStreamingCandidate,
                                reusedHosted->allocatedBaseMip, reusedHeld, reusedHosted->allocatedBaseMip,
                                true, true, contentDigestLo, contentDigestHi);
                            SyncBudgetKeptCacheBytes(&self, SnapshotAccount(self));
                        }
                        return S_OK;
                    }
                }
            }
        }

        // 3. Single unified placed-heap allocation path (Small4K 16 MiB + Std64K 64 MiB;
        //    exact-size [allocatedBaseMip .. effectiveMips), ZERO D3D12 Reserved Resources).
        const D3D12_RESOURCE_DESC nativeDesc = MakeUmaNativeTextureDesc(
            req.expectedDim, req.resWidth, req.resHeight, req.resDepthOrArray, req.effectiveMips, req.createFmt);
        const bool shouldSeedNeutralGrayIfEmpty =
            isReservedStreaming ||
            isStreamingCandidate ||
            isBcCreateFmt ||
            isYCbCrChromaFmt;
        const DXGI_FORMAT neutralGraySemFmt =
            ResolveNeutralGraySemanticHint(req.viewFmt, req.resolvedScarlettDesc.Format);

        const D3D12_RESOURCE_DESC allocNativeDesc = (allocatedBaseMip > 0u)
            ? MakeMipClampedScarlettDesc(nativeDesc, allocatedBaseMip) : nativeDesc;
        const D3D12_RESOURCE_ALLOCATION_INFO allocInfo = self.device_->GetResourceAllocationInfo(0u, 1u, &allocNativeDesc);
        if (allocInfo.SizeInBytes == UINT64_MAX || allocInfo.SizeInBytes == 0ull) {
            if (req.outFailureStage) *req.outFailureStage = "invalid_alloc_info";
            return E_INVALIDARG;
        }
        UINT64 vramBytes = allocInfo.SizeInBytes;
        if (req.outFailureVramBytes) *req.outFailureVramBytes = vramBytes;
        if (vramBytes == 0ull || vramBytes > ScarlettSrvBackingResolver::kMaxSingleUmaTextureBytes) {
            if (req.outFailureStage) *req.outFailureStage = "oversized_vram";
            return E_OUTOFMEMORY;
        }

        const bool needFullRangeCheck = !isReservedStreaming && allocatedBaseMip == 0u &&
            req.minResidentMip == 0u && (isStreamingCandidate || req.customUploader != nullptr);
        const auto fullProbe = needFullRangeCheck
            ? QueryUmaRangeStateFastCached(readableAddr, static_cast<size_t>(req.layout.totalSizeBytes))
            : pc_compat::uma_upload::UmaRangeProbeResult{};
        const bool fullRangeCommitted = needFullRangeCheck && fullProbe.readable;
        if (fullRangeCommitted && fullProbe.cpuVa != 0ull) readableAddr = fullProbe.cpuVa;
        const bool deferMipClampedUpload = !isReservedStreaming &&
            (allocatedBaseMip > 0u || req.minResidentMip > 0u || (isStreamingCandidate && !fullRangeCommitted));
        bool needsZeroClear = false;
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        UINT64 placedBytes = 0ull;
        const HRESULT createHr = self.CreateUmaTextureWithOomRetry(
            allocNativeDesc, created, &allocInfo, &needsZeroClear, &placedBytes);
        if (FAILED(createHr) || !created) {
            if (req.outFailureStage) *req.outFailureStage = "create_resource";
            return FAILED(createHr) ? createHr : E_FAIL;
        }
        if (placedBytes > 0ull) vramBytes = placedBytes;

        const bool canSeedNeutralGray =
            shouldSeedNeutralGrayIfEmpty &&
            ResolveNeutralGrayCopyFormat(allocNativeDesc.Format, neutralGraySemFmt) != DXGI_FORMAT_UNKNOWN;
        const bool needZeroClearIfEmpty = needsZeroClear && !canSeedNeutralGray;

        const bool partialZeroHeadSplit =
            canSeedNeutralGray && isProdUploader && !isReservedStreaming && !allCommittedMipsZero &&
            exactNonZeroMip > allocatedBaseMip &&
            (exactNonZeroMip - allocatedBaseMip) < static_cast<UINT>(allocNativeDesc.MipLevels) &&
            (allocatedBaseMip > 0u || !deferMipClampedUpload);
        const UINT headZeroMips = partialZeroHeadSplit ? (exactNonZeroMip - allocatedBaseMip) : 0u;
        const UINT checkStartMip = partialZeroHeadSplit ? exactNonZeroMip : allocatedBaseMip;
        const bool nonReservedHasZeroSubres =
            canSeedNeutralGray && isProdUploader && !isReservedStreaming && !allCommittedMipsZero &&
            (allocatedBaseMip > 0u || !deferMipClampedUpload) &&
            (req.layout.slices > 1u || req.layout.mipLevels > checkStartMip + 1u) &&
            HasAnyZeroOrUnreadableMipOrSlice(req.layout, readableAddr, checkStartMip, req.layout.mipLevels);
        UINT preSeededHeadMips = 0u;
        if (partialZeroHeadSplit || nonReservedHasZeroSubres) {
            // Seed zero top mips (and all allocated mips/slices whenever any array slice or
            // coarser mip/tail is zero/unreadable) with neutral mid-gray BEFORE UploadTextureNow
            // (skipZero=true) so skipped zero slices/tails stay neutral gray instead of (0,0,0).
            preSeededHeadMips = nonReservedHasZeroSubres
                ? static_cast<UINT>(allocNativeDesc.MipLevels)
                : headZeroMips;
            (void)UploadNeutralGrayTextureMips(
                &self, self.device_.Get(), created.Get(), allocNativeDesc,
                0u, preSeededHeadMips, neutralGraySemFmt);
        }

        HRESULT uploadHr = (isReservedStreaming || deferMipClampedUpload || (allCommittedMipsZero && canSeedNeutralGray))
            ? S_OK : E_FAIL;
        UINT uploadedMinMip = UINT_MAX;
        bool uploadedAny = false, hasInitDigest = false, deferredHasZeroSubres = false;
        uint64_t initDigestLo = 0ull, initDigestHi = 0ull;
        const bool fullDigest = ShouldUseFullUmaTextureDigest(
            static_cast<UINT64>(req.layout.totalSizeBytes), req.resolvedScarlettDesc.Format, req.isPinned);
        if (allCommittedMipsZero && canSeedNeutralGray) {
            // Committed streaming mips are all-zero awaiting async I/O; seed neutral
            // mid-gray below and keep uploadedAny=false so StreamingRecheck upgrades once populated.
        } else if (nonReservedHasZeroSubres) {
            auto* prodUploader = static_cast<ScarlettUmaUploader*>(req.customCtx);
            if (fullRangeCommitted) {
                hasInitDigest = SafeHashUmaBytes128(
                    readableAddr, static_cast<UINT64>(req.layout.totalSizeBytes),
                    fullDigest, initDigestLo, initDigestHi);
            }
            if (allocatedBaseMip == 0u) {
                uploadHr = UploadNonZeroSubresourcesOnly(
                    *prodUploader, *created.Get(), req.resolvedScarlettDesc, req.layout,
                    readableAddr, checkStartMip, req.layout.mipLevels, uploadedMinMip, uploadedAny);
            } else {
                ScarlettTextureLayout clampedUploadLayout{};
                if (MakeMipClampedScarlettLayout(req.layout, allocatedBaseMip, clampedUploadLayout)) {
                    const D3D12_RESOURCE_DESC clampedDesc = MakeMipClampedScarlettDesc(
                        req.resolvedScarlettDesc, allocatedBaseMip);
                    UINT clampedMinMip = UINT_MAX;
                    uploadHr = UploadNonZeroSubresourcesOnly(
                        *prodUploader, *created.Get(), clampedDesc, clampedUploadLayout,
                        readableAddr, headZeroMips, clampedUploadLayout.mipLevels, clampedMinMip, uploadedAny);
                    if (uploadedAny && clampedMinMip != UINT_MAX) {
                        uploadedMinMip = allocatedBaseMip + clampedMinMip;
                    }
                } else {
                    uploadHr = E_FAIL;
                }
            }
        } else if (partialZeroHeadSplit) {
            auto* prodUploader = static_cast<ScarlettUmaUploader*>(req.customCtx);
            if (allocatedBaseMip == 0u) {
                uploadHr = UploadPlacedTextureMipRangeNow(
                    *prodUploader, *created.Get(), req.resolvedScarlettDesc, req.layout,
                    readableAddr, exactNonZeroMip, req.layout.mipLevels, !needZeroClearIfEmpty);
            } else {
                ScarlettTextureLayout clampedUploadLayout{};
                if (MakeMipClampedScarlettLayout(req.layout, allocatedBaseMip, clampedUploadLayout)) {
                    const D3D12_RESOURCE_DESC clampedDesc = MakeMipClampedScarlettDesc(
                        req.resolvedScarlettDesc, allocatedBaseMip);
                    uploadHr = UploadPlacedTextureMipRangeNow(
                        *prodUploader, *created.Get(), clampedDesc, clampedUploadLayout,
                        readableAddr, headZeroMips, clampedUploadLayout.mipLevels, !needZeroClearIfEmpty);
                } else {
                    uploadHr = E_FAIL;
                }
            }
            if (SUCCEEDED(uploadHr)) {
                uploadedMinMip = exactNonZeroMip;
                uploadedAny = (uploadHr == S_OK);
            }
        } else if (!isReservedStreaming && allocatedBaseMip > 0u) {
            uploadHr = UploadUmaTextureAtBaseMip(
                *self.device_.Get(), req.customUploader, req.customCtx, req.resolvedScarlettDesc, req.layout,
                *created.Get(), allocatedBaseMip, readableAddr, !needZeroClearIfEmpty);
            if (needZeroClearIfEmpty && uploadHr == S_FALSE) {
                uploadHr = UploadUmaTextureAtBaseMip(
                    *self.device_.Get(), req.customUploader, req.customCtx, req.resolvedScarlettDesc, req.layout,
                    *created.Get(), allocatedBaseMip, readableAddr, false);
            }
            if (SUCCEEDED(uploadHr)) { uploadedMinMip = allocatedBaseMip; uploadedAny = (uploadHr == S_OK); }
        } else if (!isReservedStreaming && !deferMipClampedUpload && req.customUploader) {
            uploadHr = self.UploadInitialUmaTexture(
                req.customUploader, req.customCtx, *created.Get(), req.resolvedScarlettDesc, req.layout,
                readableAddr, fullRangeCommitted, fullDigest, needZeroClearIfEmpty,
                hasInitDigest, initDigestLo, initDigestHi, uploadedAny);
            if (SUCCEEDED(uploadHr)) uploadedMinMip = 0u;
        } else if (!isReservedStreaming && deferMipClampedUpload && isProdUploader) {
            std::vector<std::byte> residentBuf;
            bool anyNonZero = false;
            UINT firstNonZeroMip = UINT_MAX;
            if (ReadResidentMipsIntoBuffer(
                    req.layout, readableAddr, req.minResidentMip, residentBuf, anyNonZero, &firstNonZeroMip) &&
                anyNonZero && req.layout.mipLevels > 0u) {
                const UINT partialStartMip = (firstNonZeroMip < req.layout.mipLevels)
                    ? (std::max)(req.minResidentMip, firstNonZeroMip)
                    : (std::min)(req.minResidentMip, static_cast<UINT>(req.layout.mipLevels - 1u));
                const UINT64 residentVa = reinterpret_cast<UINT64>(residentBuf.data());
                deferredHasZeroSubres =
                    canSeedNeutralGray &&
                    (req.layout.slices > 1u || req.layout.mipLevels > partialStartMip + 1u) &&
                    HasAnyZeroOrUnreadableMipOrSlice(req.layout, residentVa, partialStartMip, req.layout.mipLevels);
                auto* prodUploader = static_cast<ScarlettUmaUploader*>(req.customCtx);
                if (deferredHasZeroSubres) {
                    // Seed ALL mips/slices with neutral mid-gray before uploading ONLY non-zero
                    // subresources from residentBuf so zero array slices and zero coarser mips
                    // stay neutral gray instead of (0,0,0) (neon green after YCbCr decode).
                    preSeededHeadMips = static_cast<UINT>(allocNativeDesc.MipLevels);
                    (void)UploadNeutralGrayTextureMips(
                        &self, self.device_.Get(), created.Get(), allocNativeDesc,
                        0u, preSeededHeadMips, neutralGraySemFmt);
                    const HRESULT partHr = UploadNonZeroSubresourcesOnly(
                        *prodUploader, *created.Get(), req.resolvedScarlettDesc, req.layout,
                        residentVa, partialStartMip, req.layout.mipLevels, uploadedMinMip, uploadedAny);
                    if (FAILED(partHr)) {
                        uploadedAny = false;
                    } else if (uploadedAny && uploadedMinMip == UINT_MAX) {
                        uploadedMinMip = (partialStartMip > 0u)
                            ? partialStartMip : ((req.minResidentMip > 0u) ? req.minResidentMip : 1u);
                    }
                } else {
                    if (partialStartMip > 0u && canSeedNeutralGray &&
                        partialStartMip <= static_cast<UINT>(allocNativeDesc.MipLevels)) {
                        // Seed uncommitted/zero top mips [0 .. partialStartMip) with neutral mid-gray
                        // before uploading ONLY resident non-zero mips [partialStartMip .. mipLevels)
                        // so zero-padded bytes in residentBuf never overwrite top mips with (0,0,0).
                        preSeededHeadMips = partialStartMip;
                        (void)UploadNeutralGrayTextureMips(
                            &self, self.device_.Get(), created.Get(), allocNativeDesc,
                            0u, preSeededHeadMips, neutralGraySemFmt);
                    }
                    const HRESULT partHr = UploadPlacedTextureMipRangeNow(
                        *prodUploader, *created.Get(), req.resolvedScarlettDesc, req.layout,
                        residentVa, partialStartMip, req.layout.mipLevels,
                        !needZeroClearIfEmpty);
                    if (SUCCEEDED(partHr)) {
                        uploadedMinMip = (partialStartMip > 0u)
                            ? partialStartMip : ((req.minResidentMip > 0u) ? req.minResidentMip : 1u);
                        uploadedAny = (partHr == S_OK);
                    }
                }
            }
        }
        if (FAILED(uploadHr)) {
            if (req.outFailureStage) *req.outFailureStage = "upload_failed";
            return uploadHr;
        }
        if (!uploadedAny && canSeedNeutralGray && preSeededHeadMips < static_cast<UINT>(allocNativeDesc.MipLevels)) {
            (void)UploadNeutralGrayTextureMips(
                &self, self.device_.Get(), created.Get(), allocNativeDesc,
                preSeededHeadMips, static_cast<UINT>(allocNativeDesc.MipLevels) - preSeededHeadMips,
                neutralGraySemFmt);
        }

        const bool fullyUploadedClean = uploadedAny && !nonReservedHasZeroSubres && !deferredHasZeroSubres;
        const bool exactContentUploaded =
            hasContentDigest && fullyUploadedClean && uploadedMinMip == allocatedBaseMip;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedSuperseded;
        UINT64 droppedSupersededBytes = 0ull;
        // An exactly uploaded texture is content-addressable by other VAs,
        // so record its verified CPU-upload provenance before indexing it.
        // Untouched candidates stay untracked and fail cross-VA admission.
        if (exactContentUploaded) {
            RecordUploadedContent(created.Get());
        }
        // Registration stays unconditional so kept parking works without
        // write-notification proof; cross-VA admission is gated on acquire.
        auto newHosted = TextureContentStore::Instance().RegisterNewHosted(
            &self, self.device_.Get(), std::move(created), vramBytes, allocatedBaseMip, req.effectiveMips,
            exactContentUploaded ? &contentKey : nullptr,
            curFrame, droppedSuperseded, droppedSupersededBytes);
        if (!newHosted) return E_OUTOFMEMORY;
        if (!droppedSuperseded.empty()) {
            std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> overflowRetired;
            UINT64 overflowTexBytes = 0ull, overflowBufBytes = 0ull;
            std::shared_ptr<PhysicalMemoryAccount> supBudget;
            {
                std::lock_guard<std::mutex> lock(self.mutex_);
                const UINT64 perBytes = droppedSupersededBytes / droppedSuperseded.size();
                UINT64 rem = droppedSupersededBytes;
                for (auto& r : droppedSuperseded) {
                    const UINT64 b = (&r == &droppedSuperseded.back()) ? rem : perBytes;
                    rem = (rem >= b) ? (rem - b) : 0ull;
                    self.RetireResourceLocked(std::move(r), b, true, &overflowRetired, &overflowTexBytes, &overflowBufBytes);
                }
                supBudget = self.vramBudget_;
            }
            overflowRetired.clear();
            if (supBudget) {
                if (overflowTexBytes > 0ull) supBudget->RecordSrvTextureFree(overflowTexBytes);
                if (overflowBufBytes > 0ull) supBudget->RecordStagingFree(overflowBufBytes);
                SyncBudgetKeptCacheBytes(&self, supBudget);
            }
        }
        ID3D12Resource* uploadedResource = newHosted->resource.Get();
        self.InsertOrReuseUmaTexture(req.key, std::move(newHosted), /*isNewlyAllocated=*/true, req.isPinned,
            MakeUmaTextureMeta(req.titleAddr, static_cast<UINT64>(req.layout.totalSizeBytes),
                               heldBytes, allocatedBaseMip, req.resolvedScarlettDesc),
            exactContentUploaded ? validatedSourceMapping() : mapped_identity::DirectPhysicalSpan{}, outTex);
        if (!outTex) return E_FAIL;
        // A concurrent insertion won this VA. Its upload owns the native coherency record.
        if (outTex.Get() != uploadedResource) return S_OK;
        PublishUploadedTextureTracking(self, req, outTex.Get(), isBcCreateFmt, isStreamingCandidate,
                                       allocatedBaseMip, heldBytes, uploadedMinMip,
                                       fullyUploadedClean,
                                       hasInitDigest || hasContentDigest,
                                       hasInitDigest ? initDigestLo : contentDigestLo,
                                       hasInitDigest ? initDigestHi : contentDigestHi);
        return S_OK;
    }
};

} // namespace srv_backing

UINT64 ScarlettSrvBackingResolver::KeptTextureBytes() const noexcept
{
    return srv_backing::TextureContentStore::Instance().KeptBytesForOwner(this);
}

UINT64 ScarlettSrvBackingResolver::TrimKeptTexturesToBudget(
    UINT64 keptCapBytes,
    UINT64 curFrame) noexcept
{
    return TrimKeptTexturesForMode(
        keptCapBytes, curFrame, srv_backing::KeptTrimMode::BudgetMaintenance);
}

UINT64 ScarlettSrvBackingResolver::PurgeKeptTextures(UINT64 curFrame) noexcept
{
    return TrimKeptTexturesForMode(0ull, curFrame, srv_backing::KeptTrimMode::ForcedPurge);
}

UINT64 ScarlettSrvBackingResolver::TrimKeptTexturesForMode(
    UINT64 keptCapBytes, UINT64 curFrame, srv_backing::KeptTrimMode mode) noexcept
{
    const auto policy = srv_backing::GetKeptTrimPolicy(mode);
    TextureEvictionFn evictionFn = nullptr;
    void* evictionCtx = nullptr;
    std::shared_ptr<PhysicalMemoryAccount> budget = srv_backing::UmaTextureLifecycleHelper::SnapshotAccount(*this);
    const UINT64 effectiveFrame = (curFrame != 0ull)
        ? curFrame : srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame();

    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> evictedKeepAlive;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> immediateDrops;
    std::vector<std::pair<Microsoft::WRL::ComPtr<ID3D12Resource>, UINT64>> retireDrops;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedRetired;
    UINT64 immediateDropBytes = 0ull, droppedTexBytes = 0ull, droppedBufBytes = 0ull;
    UINT64 reclaimedTotalBytes = 0ull;

    // Step 1: Detach VA bindings whose backing pages were completely unmapped/decommitted
    // (MEM_FREE or unloaded MEM_RESERVE with zero committed bytes across the full span).
    // Live textures (including 1D/cube/3D/HDR/BC7) are NEVER evicted or mip-downgraded;
    // dead unmapped bindings of ALL types retire cleanly into kept/free (N06/N07/N08).
    const UINT64 deadVaStartTicks =
        pc_compat::d3d12_internal::cmdlist3d::uma_internal::UmaMaintQpcNow();
    {
        struct UnmappedCand {
            UmaTextureKey key;
            UINT64 bindingToken = 0ull;
            Microsoft::WRL::ComPtr<ID3D12Resource> res;
            std::shared_ptr<srv_backing::HostedUmaTexture> hosted;
            UINT64 titleAddr = 0ull;
            UINT64 bytes = 0ull;
        };
        std::vector<UnmappedCand> cands;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            evictionFn = textureEvictionFn_;
            evictionCtx = textureEvictionCtx_;
            budget = vramBudget_;
            const auto& recency = srv_backing::UmaTextureRecencyTracker::Instance();
            std::unordered_set<UINT64> seenTokens;
            const auto tryPushCand = [&](const std::map<UmaTextureKey, UmaTextureCacheNode>::iterator& vit,
                                         bool ignoreRecency) noexcept -> bool {
                if (vit == umaTextures_.end() || !vit->second.resource || vit->first.address == 0ull) {
                    return false;
                }
                if (!ignoreRecency && effectiveFrame != 0ull &&
                    recency.IsRecentlyTouched(vit->second.resource.Get(), effectiveFrame, 2ull)) {
                    return false;
                }
                try {
                    if (!seenTokens.insert(vit->second.bindingToken).second) return false;
                    cands.push_back({
                        vit->first, vit->second.bindingToken, vit->second.resource,
                        vit->second.hosted, vit->first.address, vit->second.bytes});
                    return true;
                } catch (...) {
                    return false;
                }
            };

            // A normal budget target of zero still uses bounded, recent-aware
            // maintenance. Only an explicit purge examines recently touched bindings.
            deadVaSweepCursor_.Scan(umaTextureLru_, policy.maxScan, [&](const UmaTextureKey& key) noexcept {
                (void)tryPushCand(umaTextures_.find(key), /*ignoreRecency=*/policy.forced);
                return cands.size() < policy.maxCandidates;
            });
        }
        struct ConfirmedDeadCand {
            UmaTextureKey key;
            UINT64 bindingToken = 0ull;
            ID3D12Resource* resPtr = nullptr;
            const srv_backing::HostedUmaTexture* hostedPtr = nullptr;
            UINT64 observedMapGen = 0ull;
        };
        struct DetachedBinding {
            UmaTextureKey key;
            Microsoft::WRL::ComPtr<ID3D12Resource> res;
            std::shared_ptr<srv_backing::HostedUmaTexture> hosted;
            UINT64 bytes = 0ull;
        };
        std::vector<ConfirmedDeadCand> deadCands;
        const auto mappedApi = mapped_identity::Resolve();
        const auto queryMapGen = [&]() noexcept -> UINT64 {
            return mappedApi.mappingGen ? static_cast<UINT64>(mappedApi.mappingGen()) : 0ull;
        };
        UINT64 probePrevTick = 0ull;
        for (const auto& cand : cands) {
            const UINT64 probeTickNow =
                pc_compat::d3d12_internal::cmdlist3d::uma_internal::UmaMaintQpcNow();
            if (probePrevTick) {
                pc_compat::d3d12_internal::cmdlist3d::uma_internal::UmaMaintNoteProbeTicks(
                    probeTickNow - probePrevTick);
            }
            probePrevTick = probeTickNow;
            const UINT64 mapGenBefore = queryMapGen();
            srv_backing::UmaTextureCoherencyEntry coh{};
            const bool hasCoh = srv_backing::UmaTextureCoherencyCache::Instance().Lookup(cand.res.Get(), coh);
            const UINT64 spanBytes = (hasCoh && coh.totalBytes > 0ull) ? coh.totalBytes : cand.bytes;
            bool primaryAllFree = false, primaryAllReserveOrFree = false;
            if (srv_backing::ProbeFullSpanHasCommittedBytes(
                    cand.titleAddr, spanBytes, mappedApi, primaryAllFree, primaryAllReserveOrFree)) {
                continue;
            }
            const UINT64 aliasVa = srv_backing::TranslateScarlettUmaAliasCached(cand.titleAddr);
            const bool hasAlias = (aliasVa != 0ull && aliasVa != cand.titleAddr);
            if (hasAlias) {
                bool aliasAllFree = false, aliasAllReserveOrFree = false;
                if (srv_backing::ProbeFullSpanHasCommittedBytes(
                        aliasVa, spanBytes, mappedApi, aliasAllFree, aliasAllReserveOrFree)) {
                    continue;
                }
            }
            const bool trulyFree = primaryAllFree;
            const bool unloadedSector = (hasCoh && coh.uploaded && primaryAllReserveOrFree);
            if (!trulyFree && !unloadedSector) continue;
            const UINT64 mapGenAfter = queryMapGen();
            if (mapGenAfter != mapGenBefore) continue;
            try {
                deadCands.push_back({
                    cand.key, cand.bindingToken, cand.res.Get(), cand.hosted.get(), mapGenAfter});
            } catch (...) { break; }
        }
        if (!deadCands.empty()) {
            std::vector<DetachedBinding> detached;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                evictionFn = textureEvictionFn_;
                evictionCtx = textureEvictionCtx_;
                budget = vramBudget_;
                const UINT64 curMapGen = queryMapGen();
                for (const auto& dc : deadCands) {
                    const auto vit = umaTextures_.find(dc.key);
                    if (vit == umaTextures_.end() ||
                        !srv_backing::MatchesDeadVaDetachIdentity(
                            dc.bindingToken, vit->second.bindingToken,
                            dc.resPtr, vit->second.resource.Get(),
                            dc.hostedPtr, vit->second.hosted.get(),
                            dc.observedMapGen, curMapGen)) {
                        continue;
                    }
                    DetachedBinding db{
                        dc.key, std::move(vit->second.resource),
                        std::move(vit->second.hosted), vit->second.bytes};
                    EraseUmaTextureNodeLocked(vit);
                    srv_backing::UmaTextureLifecycleHelper::UnlinkBindingCachesLocked(
                        *this, db.key, db.res.Get(), db.hosted && db.hosted->IsShared());
                    try { detached.push_back(std::move(db)); } catch (...) { break; }
                }
            }
            UINT64 detachedCount = 0ull;
            for (auto& db : detached) {
                bool becameUnref = false, enteredKept = false;
                std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> storeEvicted;
                UINT64 storeEvictedBytes = 0ull;
                if (db.hosted) {
                    srv_backing::TextureContentStore::Instance().ReleaseBinding(
                        db.hosted, effectiveFrame, keptCapBytes, /*allowKeep=*/(keptCapBytes > 0ull),
                        storeEvicted, storeEvictedBytes, becameUnref, enteredKept);
                } else {
                    becameUnref = true;
                    storeEvictedBytes = db.bytes;
                    try { storeEvicted.push_back(db.res); } catch (...) {}
                }
                ++detachedCount;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (becameUnref) srv_backing::UmaTextureLifecycleHelper::EraseUnreferencedTextureCachesLocked(*this, db.res.Get());
                    if (becameUnref && evictionFn && db.res) {
                        try { evictedKeepAlive.push_back(db.res); } catch (...) {}
                    }
                    if (!storeEvicted.empty()) {
                        const UINT64 perB = storeEvictedBytes / storeEvicted.size();
                        UINT64 rem = storeEvictedBytes;
                        for (auto& r : storeEvicted) {
                            const UINT64 b = (&r == &storeEvicted.back()) ? rem : perB;
                            rem = (rem >= b) ? (rem - b) : 0ull;
                            reclaimedTotalBytes += b;
                            RetireResourceLocked(std::move(r), b, true, &droppedRetired, &droppedTexBytes, &droppedBufBytes);
                        }
                    }
                }
            }
            if (detachedCount > 0ull) {
                srv_backing::TextureContentStore::Instance().RecordDeadVaDetach(this, detachedCount);
                std::lock_guard<std::mutex> lock(mutex_);
                umaTextureBytes_ = srv_backing::TextureContentStore::Instance().SnapshotLiveBytes(this);
                liveUmaTextureBytes_.store(umaTextureBytes_, std::memory_order_release);
            }
        }
    }

    pc_compat::d3d12_internal::cmdlist3d::uma_internal::UmaMaintStepDeadVa(deadVaStartTicks);

    // Step 2: Trim ONLY unreferenced kept textures (activeBindings == 0) down to
    // keptCapBytes (never touching any live texture). No kept cap exists, so the
    // size trim below only runs for the explicit purge/test caps passed in
    // keptCapBytes.
    UINT64 targetKeptBytes = keptCapBytes;
    bool shouldReleaseEmptySpares = policy.forced;
    const size_t droppedBefore = immediateDrops.size() + retireDrops.size();
    if (targetKeptBytes != (std::numeric_limits<UINT64>::max)()) {
        srv_backing::TextureContentStore::Instance().TrimKeptForOwner(
            this, targetKeptBytes, effectiveFrame, policy.minSafeDropAgeFrames,
            immediateDrops, immediateDropBytes, retireDrops);
    }
    const size_t keptDroppedCount = (immediateDrops.size() + retireDrops.size()) - droppedBefore;
    UINT64 keptDroppedTotalBytes = immediateDropBytes;
    if (!retireDrops.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& pair : retireDrops) {
            keptDroppedTotalBytes += pair.second;
            RetireResourceLocked(std::move(pair.first), pair.second, true,
                                 &droppedRetired, &droppedTexBytes, &droppedBufBytes);
        }
    }
    reclaimedTotalBytes += keptDroppedTotalBytes;

    if (evictionFn && !evictedKeepAlive.empty()) {
        ScarlettDescriptorBridge::ScopedEvictionEpochBatch epochBatch;
        for (const auto& r : evictedKeepAlive) if (r) evictionFn(evictionCtx, r.Get());
    }
    evictedKeepAlive.clear();
    immediateDrops.clear();
    droppedRetired.clear();
    const UINT64 totalFreedTexNow = immediateDropBytes + droppedTexBytes;
    if (shouldReleaseEmptySpares) {
        srv_backing::PlacedUmaTextureHeapPool::Instance().TrimEmptySpares(device_.Get());
    }
    srv_backing::UmaTextureLifecycleHelper::CompleteFreedResourcesAccounting(
        device_.Get(), budget, totalFreedTexNow, droppedBufBytes, policy.forced);
    if (budget) {
        if (keptDroppedCount > 0u) {
            budget->RecordKeptCacheDropped(static_cast<UINT64>(keptDroppedCount), keptDroppedTotalBytes);
        }
        SyncBudgetKeptCacheBytes(this, budget);
    }
    (void)uma_upload::TrimIdleImmediateUploaders(policy.minUploaderIdleMs);
    return reclaimedTotalBytes;
}

UINT64 ScarlettSrvBackingResolver::DrainRetiredResources() noexcept
{
    std::deque<RetiredResource> toRelease;
    std::shared_ptr<PhysicalMemoryAccount> budget;
    UINT64 drainedBytes = 0ull, drainedTexBytes = 0ull, drainedBufBytes = 0ull;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        budget = vramBudget_;
        drainedBytes = retiredBytes_;
        drainedTexBytes = retiredTextureBytes_;
        drainedBufBytes = retiredBufferBytes_;
        toRelease.swap(retiredResources_);
        retiredBytes_ = retiredTextureBytes_ = retiredBufferBytes_ = 0ull;
    }
    toRelease.clear();
    srv_backing::UmaUploadRecyclePool::Instance().TrimTo(this, 0ull);
    // Idle immediate uploaders are trimmed by TrimKept in the same
    // maintenance pass; repeating it here only rescanned the registry.
    srv_backing::UmaTextureLifecycleHelper::CompleteFreedResourcesAccounting(
        device_.Get(), budget, drainedTexBytes, drainedBufBytes, true);
    SyncBudgetKeptCacheBytes(this, budget);
    return drainedBytes;
}

void ScarlettSrvBackingResolver::NotifyUmaTextureCpuWrite(UINT64 titleAddr, UINT64 spanBytes) noexcept
{
    if (titleAddr == 0ull) return;
    const UINT64 effectiveSpan = (spanBytes > 0ull) ? spanBytes : 1ull;
    const UINT64 aliasAddr = srv_backing::TranslateScarlettUmaAliasCached(titleAddr);
    const bool hasAlias = (aliasAddr != 0ull && aliasAddr != titleAddr);

    struct MatchedTex {
        UmaTextureKey key;
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        UINT64 aliasVa = 0ull;
    };
    std::vector<MatchedTex> matched;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (umaTextures_.empty()) return;
        const auto collectRange = [&](UINT64 baseVa) noexcept {
            const UINT64 endVa = (baseVa <= UINT64_MAX - effectiveSpan) ? (baseVa + effectiveSpan) : UINT64_MAX;
            // Scan from the map head so bindings whose base precedes the write
            // but whose span overlaps it are collected too; the 64-entry cap
            // applies after the overlap filter.
            for (auto it = umaTextures_.begin();
                 it != umaTextures_.end() && it->first.address < endVa && matched.size() < 64u;
                 ++it) {
                if (!it->second.resource) continue;
                const UINT64 span = it->second.bytes;
                const UINT64 candEnd = (span > 0ull && it->first.address <= UINT64_MAX - span)
                    ? (it->first.address + span) : UINT64_MAX;
                if (span > 0ull && candEnd <= baseVa) continue;
                if (span == 0ull && it->first.address < baseVa) continue;
                try { matched.push_back({it->first, it->second.resource, 0ull}); } catch (...) { break; }
            }
        };
        collectRange(titleAddr);
        if (hasAlias) collectRange(aliasAddr);
    }

    // Resolve per-entry alias VAs outside mutex_ so we never nest XMem queries inside mutex_.
    for (auto& m : matched) {
        if (m.key.address == titleAddr) {
            m.aliasVa = hasAlias ? aliasAddr : 0ull;
        } else if (hasAlias && m.key.address == aliasAddr) {
            m.aliasVa = titleAddr;
        } else {
            const UINT64 resolved = srv_backing::TranslateScarlettUmaAliasCached(m.key.address);
            m.aliasVa = (resolved != 0ull && resolved != m.key.address) ? resolved : 0ull;
        }
    }

    // Re-validate live membership under mutex_ before mutating leaf aux caches so a
    // concurrent Trim/Clear/Purge can never have an evicted resource resurrected.
    // For shared HostedUmaTexture (activeBindings > 1), perform COW detach on ONLY this VA
    // binding so peer VAs continue sampling their clean immutable texture undisturbed.
    std::vector<std::shared_ptr<srv_backing::HostedUmaTexture>> cowDetachedHosted;
    std::vector<std::pair<UINT64, UINT64>> cowRebindVas;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& m : matched) {
            const auto it = umaTextures_.find(m.key);
            if (it == umaTextures_.end() || it->second.resource.Get() != m.res.Get()) continue;
            if (it->second.hosted && it->second.hosted->IsShared()) {
                auto sharedHosted = std::move(it->second.hosted);
                EraseUmaTextureNodeLocked(it);
                srv_backing::UmaTextureLifecycleHelper::UnlinkBindingCachesLocked(*this, m.key, m.res.Get(), true);
                try {
                    cowDetachedHosted.push_back(std::move(sharedHosted));
                    cowRebindVas.emplace_back(m.key.address, m.aliasVa);
                } catch (...) {}
                continue;
            }
            if (it->second.hosted) {
                srv_backing::TextureContentStore::Instance().UnindexHosted(it->second.hosted);
            }
            uma_upload::NotifySubresourceDedupInvalidated(m.res.Get());
            srv_backing::UmaTextureCoherencyEntry coh{};
            if (!srv_backing::UmaTextureCoherencyCache::Instance().Lookup(m.res.Get(), coh)) continue;
            coh.hasDigest = false;
            coh.xcrdapiWriteEpoch = 0ull;
            coh.lastCheckedFrame = 0ull;
            srv_backing::UmaTextureCoherencyCache::Instance().Upsert(m.res.Get(), coh);
            const auto lookupKey = srv_backing::UmaTextureLifecycleHelper::MakeLookupKey(this, m.key);
            const bool isBc = srv_backing::IsBlockCompressedFormat(static_cast<DXGI_FORMAT>(m.key.createFormat));
            srv_backing::UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                MakeStreamingRecheckEntry(
                    this, m.res.Get(),
                    coh.titleAddr ? coh.titleAddr : m.key.address,
                    coh.totalBytes ? coh.totalBytes : effectiveSpan,
                    lookupKey,
                    coh.wantedBaseMip,
                    coh.allocatedBaseMip,
                    /*xcrdapiEpoch=*/0ull,
                    /*xmemGen=*/0ull,
                    /*tickMs=*/0ull,
                    isBc,
                    coh.heldBytes,
                    /*postUploadWatch=*/true,
                    /*curFrame=*/0ull,
                    m.aliasVa));
        }
    }
    if (!cowDetachedHosted.empty()) {
        const UINT64 curFrame = srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame();
        const auto cowBudget = srv_backing::UmaTextureLifecycleHelper::SnapshotAccount(*this);
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedCow;
        UINT64 droppedCowBytes = 0ull;
        for (auto& h : cowDetachedHosted) {
            bool unref = false, kept = false;
            srv_backing::TextureContentStore::Instance().ReleaseBinding(
                h, curFrame, UINT64_MAX, /*allowKeep=*/true, droppedCow, droppedCowBytes, unref, kept);
        }
        droppedCow.clear();
        if (cowBudget) {
            if (droppedCowBytes > 0ull) cowBudget->RecordSrvTextureFree(droppedCowBytes);
            SyncBudgetKeptCacheBytes(this, cowBudget);
        }
        for (const auto& rv : cowRebindVas) {
            srv_backing::UmaStreamingRecheckRegistry::Instance().EnqueuePendingRebindVa(this, rv.first, rv.second);
        }
        std::lock_guard<std::mutex> lock(mutex_);
        umaTextureBytes_ = srv_backing::TextureContentStore::Instance().SnapshotLiveBytes(this);
        liveUmaTextureBytes_.store(umaTextureBytes_, std::memory_order_release);
    }
}

ScarlettSrvBackingResolver::~ScarlettSrvBackingResolver() noexcept
{
    srv_backing::CpuUmaPurgeRegistry::Instance().Unregister(this);
    srv_backing::StreamingRecheckResolverRegistry::Instance().Unregister(this);
    srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByOwner(this);
    srv_backing::PlacedUmaTextureRecheckRegistry::Instance().EraseByOwner(this);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        textureEvictionFn_ = nullptr;
        textureEvictionCtx_ = nullptr;
    }
    Clear();
    srv_backing::TextureContentStore::Instance().RemoveOwner(this);
}

void ScarlettSrvBackingResolver::Clear() noexcept
{
    srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByOwner(this);
    srv_backing::PlacedUmaTextureRecheckRegistry::Instance().EraseByOwner(this);
    std::shared_ptr<PhysicalMemoryAccount> budget;
    UINT64 releaseTexBytes = 0ull, releaseBufBytes = 0ull, releaseKeptTexBytes = 0ull;
    std::unique_ptr<srv_backing::CbvUploadState> oldCbvState;
    std::map<UmaBufferKey, UmaBufferCacheNode> oldUmaBuffers;
    std::map<UmaTextureKey, UmaTextureCacheNode> oldUmaTextures;
    std::deque<RetiredResource> oldRetired;
    Microsoft::WRL::ComPtr<ID3D12Resource> oldTagBuf;
    std::map<PlaceholderKey, Microsoft::WRL::ComPtr<ID3D12Resource>> oldPlaceholders;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> oldKeptTextures;
    {
        std::lock_guard cbvLock(cbvStagingMutex_);
        oldCbvState = std::move(cbvState_);
    }
    for (auto& shard : placeholderShards_) AcquireSRWLockExclusive(&shard.lock);
    for (auto& shard : placeholderShards_) {
        for (auto& kv : shard.entries) { try { oldPlaceholders.emplace(kv.first, std::move(kv.second)); } catch (...) {} }
        shard.entries.clear();
    }
    for (size_t i = srv_backing::kPlaceholderShardCount; i > 0u; --i) ReleaseSRWLockExclusive(&placeholderShards_[i - 1u].lock);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        budget = vramBudget_;
        releaseTexBytes = umaTextureBytes_ + retiredTextureBytes_;
        releaseBufBytes = umaUploadBytes_ + retiredBufferBytes_;
        oldUmaBuffers.swap(umaBuffers_);
        umaBufferLru_.clear();
        umaUploadBytes_ = 0ull;
        liveUmaBufferBytes_.store(0ull, std::memory_order_relaxed);
        oldUmaTextures.swap(umaTextures_);
        umaTextureLru_.clear();
        deadVaSweepCursor_.Reset();
        umaTexturesByNative_.clear();
        srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByOwner(this);
        srv_backing::PlacedUmaTextureRecheckRegistry::Instance().EraseByOwner(this);
        umaTextureResolverEpoch_.store(
            srv_backing::g_srvBackingResolverEpoch.fetch_add(1ull, std::memory_order_relaxed),
            std::memory_order_release);
        umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
        umaTextureBytes_ = 0ull;
        liveUmaTextureBytes_.store(0ull, std::memory_order_relaxed);
        oldRetired.swap(retiredResources_);
        retiredBytes_ = retiredTextureBytes_ = retiredBufferBytes_ = 0ull;
        oldTagBuf = std::move(tagBuffer_);
        tagBufIds_.clear();
        tagBufOrder_.clear();
        nextTagBufId_ = nextTagBufIdRaw_ = nextTagBufIdStride48_ = nextTagBufIdStride64_ = 1u;
        tagBufWraparounds_.store(0ull, std::memory_order_relaxed);
        tagBufWrapLogged_.store(false, std::memory_order_relaxed);
    }
    oldCbvState.reset();
    oldUmaBuffers.clear();
    for (const auto& kv : oldUmaTextures) {
        if (kv.second.resource) {
            // The sharded read cache holds strong references; erase its
            // entries before releasing ours so no stale mirror entry (and no
            // shard-lock release of the last reference) survives Clear.
            srv_backing::UmaTextureShardedReadCache::Instance().EraseIfMatch(
                srv_backing::UmaTextureLifecycleHelper::MakeLookupKey(this, kv.first),
                kv.second.resource.Get());
            srv_backing::UmaTextureCoherencyCache::Instance().Erase(kv.second.resource.Get());
        }
    }
    srv_backing::TextureContentStore::Instance().ClearForOwner(this, oldKeptTextures, releaseKeptTexBytes);
    oldUmaTextures.clear();
    oldRetired.clear();
    oldKeptTextures.clear();
    srv_backing::UmaUploadRecyclePool::Instance().TrimTo(this, 0ull);
    srv_backing::TrimUmaBufferSlabPoolForOwner(this, true);
    srv_backing::ReleaseTagBufferCacheForOwner(this);
    srv_backing::FlushPendDecXrayFileIfDue(/*force=*/true);
    oldTagBuf.Reset();
    oldPlaceholders.clear();
    srv_backing::ReleaseNeutralGrayUploaderForOwner(this);
    srv_backing::PlacedUmaTextureHeapPool::Instance().TrimEmptySpares(device_.Get());
    srv_backing::UmaTextureLifecycleHelper::CompleteFreedResourcesAccounting(
        device_.Get(), budget, releaseTexBytes + releaseKeptTexBytes, releaseBufBytes, true);
    SyncBudgetKeptCacheBytes(this, budget);
}

HRESULT ScarlettSrvBackingResolver::CreateUmaTextureWithOomRetry(
    const D3D12_RESOURCE_DESC& nativeDesc, Microsoft::WRL::ComPtr<ID3D12Resource>& outCreated,
    const D3D12_RESOURCE_ALLOCATION_INFO* precomputedAllocInfo,
    bool* outNeedsZeroClear, UINT64* outPlacedBytes) noexcept
{
    outCreated.Reset();
    if (outNeedsZeroClear) *outNeedsZeroClear = false;
    if (outPlacedBytes) *outPlacedBytes = 0ull;
    if (!device_) return E_NOTIMPL;
    auto& pool = srv_backing::PlacedUmaTextureHeapPool::Instance();
    if (pool.IsDeviceRemoved(device_.Get())) return DXGI_ERROR_DEVICE_REMOVED;
    if (!srv_backing::IsValidUmaTextureNativeDesc(nativeDesc)) return E_INVALIDARG;
    if (precomputedAllocInfo && (precomputedAllocInfo->SizeInBytes == 0ull || precomputedAllocInfo->SizeInBytes == UINT64_MAX)) {
        return E_INVALIDARG;
    }
    // Reclaim ONLY unreferenced kept caches, retired resources, and empty spare heaps on OOM.
    // NEVER evict live referenced textures!
    const auto reclaimKeptForOom = [&]() noexcept -> bool {
        const UINT64 drained = DrainRetiredResources();
        const UINT64 trimmedKept = PurgeKeptTextures();
        if (trimmedKept > 0ull) (void)DrainRetiredResources();
        pool.TrimEmptySpares(device_.Get());
        return drained > 0ull || trimmedKept > 0ull;
    };
    const auto tryCommitted = [&](const D3D12_HEAP_PROPERTIES& heap) noexcept -> HRESULT {
        const auto budget = srv_backing::UmaTextureLifecycleHelper::SnapshotAccount(*this);
        outCreated.Reset();
        const HRESULT hr = device_->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &nativeDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(outCreated.GetAddressOf()));
        if (SUCCEEDED(hr) && outCreated) {
            if (budget) {
                // Keep the allocation on its creation account through final native Release,
                // independent of resolver bindings and WDDM residency priority.
                const UINT64 knownBytes = precomputedAllocInfo ? precomputedAllocInfo->SizeInBytes : 0ull;
                (void)PhysicalAllocationLeaseTag::TagCommittedResource(
                    budget, device_.Get(), outCreated.Get(), heap,
                    PhysicalMemoryPool::Streamed, knownBytes, PhysicalBackingConsumer::StreamedTexture);
            }
            return S_OK;
        }
        if (d3d12_internal::queue_state_detail::IsDeviceRemovedHResult(hr)) pool.MarkDeviceRemoved(device_.Get());
        outCreated.Reset();
        return FAILED(hr) ? hr : E_FAIL;
    };
    bool didOomTrim = false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        const HRESULT placedHr = pool.TryCreatePlacedTexture(
            device_.Get(), nativeDesc, outCreated, precomputedAllocInfo, outNeedsZeroClear,
            outPlacedBytes);
        if (placedHr == S_OK && outCreated) return S_OK;
        if (d3d12_internal::queue_state_detail::IsDeviceRemovedHResult(placedHr)) {
            outCreated.Reset();
            if (outNeedsZeroClear) *outNeedsZeroClear = false;
            if (outPlacedBytes) *outPlacedBytes = 0ull;
            return placedHr;
        }
        if (attempt == 0 && placedHr == E_OUTOFMEMORY && pool.TryAcquirePanicTrimSlot(device_.Get())) {
            didOomTrim = true;
            if (reclaimKeptForOom()) continue;
        }
        outCreated.Reset();
        break;
    }
    if (outNeedsZeroClear) *outNeedsZeroClear = false;
    if (outPlacedBytes) *outPlacedBytes = 0ull;

    // Standalone committed path ONLY for textures > 64 MiB or non-placed-eligible formats.
    const D3D12_HEAP_PROPERTIES defaultHeap{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    if (!pool.IsL1CommittedOomCooldownActive(device_.Get())) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            const HRESULT hr = tryCommitted(defaultHeap);
            if (hr == S_OK || hr != E_OUTOFMEMORY) return hr;
            if (attempt == 0 && !didOomTrim && pool.TryAcquirePanicTrimSlot(device_.Get())) {
                if (reclaimKeptForOom()) continue;
            }
            break;
        }
        pool.NoteL1CommittedOom(device_.Get());
    }
    const D3D12_HEAP_PROPERTIES l0Heap{
        D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE, D3D12_MEMORY_POOL_L0, 1u, 1u};
    return tryCommitted(l0Heap);
}

void ScarlettSrvBackingResolver::InsertOrReuseUmaTexture(
    const UmaTextureKey& key, std::shared_ptr<srv_backing::HostedUmaTexture> hosted,
    bool isNewlyAllocated, bool isPinned, const UmaTextureMeta& meta,
    const mapped_identity::DirectPhysicalSpan& sampledSourceMapping,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outTex) noexcept
{
    srv_backing::CpuUmaPurgeRegistry::Instance().Register(
        this,
        [](void* owner, UINT64 addr, UINT64 secondaryAddr,
           srv_backing::CpuUmaPurgePostWork& outWork) noexcept -> size_t {
            auto* self = static_cast<ScarlettSrvBackingResolver*>(owner);
            struct PurgedItem {
                UmaTextureKey key;
                Microsoft::WRL::ComPtr<ID3D12Resource> res;
                std::shared_ptr<srv_backing::HostedUmaTexture> hosted;
                UINT64 bytes = 0ull;
            };
            std::vector<PurgedItem> removed;
            {
                std::lock_guard<std::mutex> lock(self->mutex_);
                const auto purgeOneAddr = [&](UINT64 targetAddr) noexcept {
                    if (targetAddr == 0ull || self->umaTextures_.empty()) return;
                    UmaTextureKey low{};
                    low.address = targetAddr;
                    for (auto it = self->umaTextures_.lower_bound(low);
                         it != self->umaTextures_.end() && it->first.address == targetAddr;) {
                        auto eraseIt = it++;
                        PurgedItem item{eraseIt->first, std::move(eraseIt->second.resource),
                            std::move(eraseIt->second.hosted), eraseIt->second.bytes};
                        self->EraseUmaTextureNodeLocked(eraseIt);
                        srv_backing::UmaTextureLifecycleHelper::UnlinkBindingCachesLocked(
                            *self, item.key, item.res.Get(), item.hosted && item.hosted->IsShared());
                        try { removed.push_back(std::move(item)); } catch (...) {}
                    }
                };
                purgeOneAddr(addr);
                purgeOneAddr(secondaryAddr);
            }
            if (removed.empty()) return 0u;
            const UINT64 curFrame = srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame();
            for (auto& item : removed) {
                bool unref = false, kept = false;
                std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> drops;
                UINT64 dropBytes = 0ull;
                if (item.hosted) {
                    srv_backing::TextureContentStore::Instance().ReleaseBinding(
                        item.hosted, curFrame, 0ull, /*allowKeep=*/false, drops, dropBytes, unref, kept);
                } else {
                    unref = true;
                    dropBytes = item.bytes;
                    try { drops.push_back(item.res); } catch (...) {}
                }
                std::lock_guard<std::mutex> lock(self->mutex_);
                if (unref) srv_backing::UmaTextureLifecycleHelper::EraseUnreferencedTextureCachesLocked(*self, item.res.Get());
                if (unref && self->textureEvictionFn_ && item.res) {
                    try { outWork.evictedKeepAlive.push_back(item.res); } catch (...) {}
                }
                if (!drops.empty()) {
                    const UINT64 perB = dropBytes / drops.size();
                    UINT64 rem = dropBytes;
                    for (auto& r : drops) {
                        const UINT64 b = (&r == &drops.back()) ? rem : perB;
                        rem = (rem >= b) ? (rem - b) : 0ull;
                        self->RetireResourceLocked(std::move(r), b, true,
                            &outWork.droppedRetired, &outWork.droppedTexBytes, &outWork.droppedBufBytes);
                    }
                }
            }
            {
                std::lock_guard<std::mutex> lock(self->mutex_);
                outWork.evictionFn = self->textureEvictionFn_;
                outWork.evictionCtx = self->textureEvictionCtx_;
                outWork.budget = self->vramBudget_;
                outWork.pruneDevice = self->device_.Get();
                self->umaTextureBytes_ = srv_backing::TextureContentStore::Instance().SnapshotLiveBytes(self);
                self->liveUmaTextureBytes_.store(self->umaTextureBytes_, std::memory_order_release);
            }
            srv_backing::UmaTextureShardedReadCache::Instance().EraseByAddress(self, addr);
            if (secondaryAddr != 0ull) srv_backing::UmaTextureShardedReadCache::Instance().EraseByAddress(self, secondaryAddr);
            return removed.size();
        });
    srv_backing::StreamingRecheckResolverRegistry::Instance().Register(
        this,
        [](void* owner, UINT64 curFrameIndex, UINT64 curXmemGen, UINT64 nowMs,
           std::vector<UINT64>& outRebindTitleVas,
           srv_backing::StreamingRecheckTelemetry& outTelemetry) noexcept {
            auto* self = static_cast<ScarlettSrvBackingResolver*>(owner);
            if (!self || !self->device_ ||
                srv_backing::PlacedUmaTextureHeapPool::Instance().IsDeviceRemoved(self->device_.Get())) return;
            auto& xcrdapiTracker = srv_backing::XcrdapiDirtyRangeTracker::Instance();
            xcrdapiTracker.DrainThrottled();
            const uint64_t curXcrdapiEpoch = xcrdapiTracker.CurrentEpoch();
            const UINT64 effectiveFrame = (curFrameIndex != 0ull)
                ? curFrameIndex : srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame();
            const size_t batchLimit = 512u;
            const size_t maxUpgradesPerRun = 64u;
            const UINT64 budgetMsPerRun = 12ull;

            auto& recheckRegistry = srv_backing::UmaStreamingRecheckRegistry::Instance();
            std::vector<srv_backing::StreamingRecheckEntry> batch;
            const UINT64 batchTicket = recheckRegistry.CollectBatch(self, batchLimit, batch);
            if (batch.empty()) return;
            const UINT64 startMs = (nowMs != 0ull) ? nowMs : ::GetTickCount64();
            size_t upgradesDone = 0u;
            const std::span<const srv_backing::StreamingRecheckEntry> candidates(batch);
            UINT64 candPrevTick = 0ull;
            for (size_t i = 0u; i < candidates.size(); ++i) {
                const UINT64 tickNow =
                    pc_compat::d3d12_internal::cmdlist3d::uma_internal::UmaMaintQpcNow();
                if (candPrevTick) {
                    pc_compat::d3d12_internal::cmdlist3d::uma_internal::UmaMaintNoteCandidateTicks(
                        tickNow - candPrevTick);
                }
                candPrevTick = tickNow;
                const UINT64 curMs = ::GetTickCount64();
                if (upgradesDone >= maxUpgradesPerRun ||
                    (curMs >= startMs && (curMs - startMs) >= budgetMsPerRun)) {
                    recheckRegistry.ResumeBatch(self, batchTicket, candidates.subspan(i));
                    break;
                }
                const auto& entry = candidates[i];
                const auto eraseRecheck = [&]() noexcept {
                    recheckRegistry.EraseByResource(entry.resource, &entry.lookupKey, entry.bindingToken);
                };
                srv_backing::UmaTextureCoherencyEntry cohEntry{};
                if (!srv_backing::UmaTextureCoherencyCache::Instance().Lookup(entry.resource, cohEntry) ||
                    cohEntry.totalBytes == 0ull || cohEntry.titleAddr == 0ull) {
                    if (!entry.sharedWriteWatch) eraseRecheck();
                    continue;
                }
                Microsoft::WRL::ComPtr<ID3D12Resource> cachedTexRef;
                if (!srv_backing::UmaTextureShardedReadCache::Instance().Lookup(entry.lookupKey, cachedTexRef) ||
                    cachedTexRef.Get() != entry.resource) {
                    cachedTexRef.Reset();
                    const UmaTextureKey key = srv_backing::UmaTextureLifecycleHelper::ToUmaTextureKey(entry.lookupKey);
                    std::lock_guard<std::mutex> lock(self->mutex_);
                    if (const auto it = self->umaTextures_.find(key);
                        it != self->umaTextures_.end() && it->second.resource.Get() == entry.resource) {
                        cachedTexRef = it->second.resource;
                    }
                }
                if (!cachedTexRef || cachedTexRef.Get() != entry.resource) {
                    eraseRecheck();
                    continue;
                }
                UINT64 verifiedXmemGen = entry.lastProbedXmemGen;
                if (entry.sharedWriteWatch && verifiedXmemGen != 0ull && curXmemGen > verifiedXmemGen) {
                    const auto key = srv_backing::UmaTextureLifecycleHelper::ToUmaTextureKey(entry.lookupKey);
                    mapped_identity::DirectPhysicalSpan sampled;
                    {
                        std::lock_guard<std::mutex> lock(self->mutex_);
                        const auto it = self->umaTextures_.find(key);
                        if (it == self->umaTextures_.end() || it->second.resource.Get() != entry.resource ||
                            it->second.bindingToken != entry.bindingToken) continue;
                        sampled = it->second.sampledSourceMapping;
                    }
                    if (sampled.Valid()) {
                        UINT64 stableGeneration = 0ull;
                        if (!mapped_identity::TryGetStableMappingGeneration(stableGeneration) ||
                            stableGeneration != curXmemGen) continue;
                        const auto current = srv_backing::QueryDirectPhysicalSpanCached(
                            entry.titleAddr, static_cast<SIZE_T>(sampled.bytes));
                        if (!mapped_identity::TryGetStableMappingGeneration(stableGeneration) ||
                            stableGeneration != curXmemGen) continue;
                        if (!sampled.SamePhysicalBytes(current)) {
                            ++outTelemetry.checks;
                            // Rebind just this VA. Even a sole remaining binding can
                            // have descriptor leases retained from when it was shared.
                            if (srv_backing::UmaTextureLifecycleHelper::DetachSharedBindingForWrite(*self, key,
                                    cachedTexRef.Get(), entry.bindingToken, &outRebindTitleVas,
                                    /*allowLastBinding=*/true)) ++upgradesDone;
                            continue;
                        }
                        verifiedXmemGen = curXmemGen;
                    }
                }
                if (entry.sharedWriteWatch &&
                    srv_backing::TextureContentStore::Instance().IsResourceShared(cachedTexRef.Get())) {
                    if (curXcrdapiEpoch <= entry.lastProbedXcrdapiEpoch) {
                        if (verifiedXmemGen != entry.lastProbedXmemGen) {
                            recheckRegistry.UpdateProbedState(entry, entry.lastProbedXcrdapiEpoch,
                                verifiedXmemGen, curMs, 0u);
                        }
                        continue;
                    }
                    if (xcrdapiTracker.WasRangeWrittenSince(entry.titleAddr, entry.totalBytes, entry.lastProbedXcrdapiEpoch)) {
                        ++outTelemetry.checks;
                        // The page epoch table can report a collision. Check
                        // only dirty candidates against the resident digest
                        // already stored for indexed, immutable content.
                        srv_backing::TextureContentKey content{};
                        if (srv_backing::TextureContentStore::Instance().TryGetIndexedContentKey(cachedTexRef.Get(), content)) {
                            ScarlettTextureLayout layout{};
                            uint64_t lo = 0ull, hi = 0ull;
                            if (pc_compat::ComputeScarlettTextureLayout(cohEntry.resolvedScarlettDesc, layout) == S_OK &&
                                srv_backing::HashResidentMipRange128(layout, entry.titleAddr, 0u, layout.mipLevels, lo, hi) &&
                                lo == content.digestLo && hi == content.digestHi) {
                                recheckRegistry.UpdateProbedState(entry, curXcrdapiEpoch, verifiedXmemGen, curMs, 0u);
                                continue;
                            }
                        }
                        const auto key = srv_backing::UmaTextureLifecycleHelper::ToUmaTextureKey(entry.lookupKey);
                        if (srv_backing::UmaTextureLifecycleHelper::DetachSharedBindingForWrite(*self, key,
                                cachedTexRef.Get(), entry.bindingToken, &outRebindTitleVas)) ++upgradesDone;
                    } else {
                        recheckRegistry.UpdateProbedState(entry, curXcrdapiEpoch, verifiedXmemGen, curMs, 0u);
                    }
                    continue;
                }
                if (verifiedXmemGen != entry.lastProbedXmemGen) {
                    recheckRegistry.UpdateProbedState(entry, entry.lastProbedXcrdapiEpoch, verifiedXmemGen, curMs, 0u);
                }
                if (cohEntry.titleAddr != entry.titleAddr) {
                    // The native tracker belongs to the primary source. A
                    // surviving binding will take it on primary retirement.
                    continue;
                }
                const UINT targetBaseMip = (std::min)(entry.minResidentMip, cohEntry.wantedBaseMip);
                const bool targetSatisfied = cohEntry.uploaded &&
                    cohEntry.allocatedBaseMip <= targetBaseMip && cohEntry.minUploadedMip <= targetBaseMip;
                if (targetSatisfied && !entry.postUploadWatch) {
                    eraseRecheck();
                    continue;
                }
                const UINT64 heldSpanBytes = (cohEntry.heldBytes > 0ull) ? cohEntry.heldBytes
                    : ((entry.heldBytes > 0ull) ? entry.heldBytes : entry.totalBytes);
                const UINT64 dirtyProbeBytes = (cohEntry.allocatedBaseMip > targetBaseMip) ? entry.totalBytes : heldSpanBytes;
                const auto advancePostUploadWatch = [&](bool armInitial) noexcept {
                    const UINT8 nextLooks = armInitial ? 0u : static_cast<UINT8>(entry.recheckLooks + 1u);
                    if (!armInitial && nextLooks >= kPostUploadRecheckDelays.size()) {
                        eraseRecheck();
                        return;
                    }
                    const UINT64 nextFrame = (effectiveFrame != 0ull) ? (effectiveFrame + kPostUploadRecheckDelays[nextLooks]) : 0ull;
                    recheckRegistry.AdvancePostUploadWatch(entry, nextLooks, nextFrame, curXcrdapiEpoch, curXmemGen, curMs);
                };
                const bool xcrdapiDirty = IsUmaRangeXcrdapiDirty(
                    xcrdapiTracker, entry.titleAddr, dirtyProbeBytes, entry.lastProbedXcrdapiEpoch, entry.aliasAddr);
                const bool xmemChanged = (curXmemGen != 0ull && curXmemGen != verifiedXmemGen);
                const bool watchMappingChange = targetSatisfied && entry.postUploadWatch && xmemChanged;
                if (targetSatisfied && entry.postUploadWatch && !xcrdapiDirty) {
                    if (effectiveFrame != 0ull && effectiveFrame < entry.nextRecheckFrame) continue;
                    if (!watchMappingChange) {
                        advancePostUploadWatch(false);
                        continue;
                    }
                }
                const bool sourceChanged = xcrdapiDirty || xmemChanged;
                const bool fallbackElapsed = entry.lastProbedTickMs == 0ull ||
                    curMs >= entry.lastProbedTickMs + srv_backing::StreamingRecheckDelayMs(entry.noProgressProbes);
                if (!targetSatisfied && !sourceChanged && !fallbackElapsed) continue;
                if (watchMappingChange) {
                    if (!xcrdapiDirty && entry.noProgressProbes != 0u && !fallbackElapsed) continue;
                    // The public generation can stay unchanged during a batch.
                    // Keep its observation pending until a stable upload samples it.
                    UINT64 stableGeneration = 0ull;
                    if (!mapped_identity::TryGetStableMappingGeneration(stableGeneration) ||
                        stableGeneration != curXmemGen) continue;
                }

                ++outTelemetry.checks;
                const size_t upgradesBefore = upgradesDone;
                bool mappingUploadComplete = false;
                const auto finishProbe = [&] {
                    if (watchMappingChange) {
                        UINT64 stableGeneration = 0ull;
                        if (mappingUploadComplete && mapped_identity::TryGetStableMappingGeneration(stableGeneration) &&
                            stableGeneration == curXmemGen) {
                            advancePostUploadWatch(false);
                        } else {
                            // Back off on an unreadable source or failed upload without
                            // consuming either of the observations still needing work.
                            recheckRegistry.UpdateProbedState(entry, entry.lastProbedXcrdapiEpoch,
                                entry.lastProbedXmemGen, curMs,
                                srv_backing::NextStreamingRecheckBackoff(entry.noProgressProbes, false, false));
                        }
                        return;
                    }
                    recheckRegistry.UpdateProbedState(entry, curXcrdapiEpoch, curXmemGen, curMs,
                        srv_backing::NextStreamingRecheckBackoff(entry.noProgressProbes, sourceChanged,
                            targetSatisfied || upgradesDone > upgradesBefore));
                };
                ScarlettTextureLayout fullLayout{};
                if (pc_compat::ComputeScarlettTextureLayout(cohEntry.resolvedScarlettDesc, fullLayout) != S_OK) {
                    finishProbe();
                    continue;
                }
                const auto expectedDim = static_cast<D3D12_RESOURCE_DIMENSION>(entry.lookupKey.dimension);
                const UINT64 resWidth = static_cast<UINT64>(entry.lookupKey.width);
                const UINT resHeight = entry.lookupKey.height;
                const UINT16 resDepthOrArray = entry.lookupKey.depthOrArray;
                const UINT16 effectiveMips = entry.lookupKey.mipLevels;
                const auto createFmt = static_cast<DXGI_FORMAT>(entry.lookupKey.createFormat);
                UINT newBaseMip = cohEntry.allocatedBaseMip;
                UINT64 newResolvedVa = cohEntry.titleAddr, newHeldBytes = heldSpanBytes;
                bool newAnyMapped = false;
                const auto foreignCtx = MakeForeignTextureProbeCtx(self->registry_.get(), cohEntry.titleAddr);
                srv_backing::ProbeMipOnDemandActiveBase(fullLayout, expectedDim, resWidth, resHeight, entry.isBcCreateFmt,
                    cohEntry.titleAddr, targetBaseMip, newBaseMip, newResolvedVa, newAnyMapped, &newHeldBytes,
                    &IsRangeForeignTextureCallback, &foreignCtx);
                if (!newAnyMapped) {
                    finishProbe();
                    continue;
                }

                bool allCommittedZero = false;
                if (cohEntry.allocatedBaseMip > 0u && newBaseMip < cohEntry.allocatedBaseMip) {
                    UINT nonZeroBase = newBaseMip;
                    UINT64 nonZeroHeldBytes = newHeldBytes;
                    if (srv_backing::FindFirstNonZeroCommittedBaseMip(
                            fullLayout, expectedDim, resWidth, resHeight, entry.isBcCreateFmt,
                            newResolvedVa, newBaseMip, nonZeroBase, &nonZeroHeldBytes,
                            /*alignBaseMipForClamp=*/true)) {
                        if (nonZeroBase > newBaseMip) {
                            newBaseMip = nonZeroBase;
                            newHeldBytes = nonZeroHeldBytes;
                        }
                    } else {
                        newBaseMip = cohEntry.allocatedBaseMip;
                        newHeldBytes = heldSpanBytes;
                        allCommittedZero = true;
                    }
                }

                UploadTextureFn upFn = nullptr;
                void* upCtx = nullptr;
                srv_backing::UmaTextureLifecycleHelper::SnapshotUploader(*self, upFn, upCtx);
                if (!upFn) {
                    finishProbe();
                    continue;
                }

                if (newBaseMip != cohEntry.allocatedBaseMip &&
                    (newBaseMip < cohEntry.allocatedBaseMip || (cohEntry.uploaded && newBaseMip > cohEntry.allocatedBaseMip))) {
                    const srv_backing::UmaTextureLifecycleHelper::ClampedUpgradeRequest upReq{
                        entry.resource, entry.lookupKey, cohEntry, fullLayout, expectedDim, resWidth, resHeight,
                        resDepthOrArray, effectiveMips, createFmt, entry.isBcCreateFmt, targetBaseMip, newBaseMip,
                        newResolvedVa, newHeldBytes, effectiveFrame, curXcrdapiEpoch, curXmemGen, curMs, true, upFn, upCtx};
                    const auto upOut = srv_backing::UmaTextureLifecycleHelper::TryUpgradeClampedTexture(*self, upReq);
                    if (upOut.swapped) {
                        try {
                            outRebindTitleVas.push_back(cohEntry.titleAddr);
                            const UINT64 rebindAlias = (entry.aliasAddr != 0ull) ? entry.aliasAddr : upOut.distinctAliasVa;
                            if (rebindAlias != 0ull && rebindAlias != cohEntry.titleAddr) outRebindTitleVas.push_back(rebindAlias);
                        } catch (...) {}
                        if (upOut.uploadedOk) { ++outTelemetry.upgrades; ++upgradesDone; }
                    }
                } else if (cohEntry.allocatedBaseMip > 0u) {
                    if (!allCommittedZero && (!cohEntry.uploaded || xcrdapiDirty || watchMappingChange) &&
                        srv_backing::UmaTextureLifecycleHelper::IsUnsharedSourceCurrent(cachedTexRef.Get(), entry.titleAddr)) {
                        const bool isProdUp =
                            (upFn == &ScarlettUmaUploader::UploadTextureCallback && upCtx != nullptr);
                        const bool stillHasZeroSubres =
                            !cohEntry.uploaded && isProdUp &&
                            (fullLayout.slices > 1u || fullLayout.mipLevels > cohEntry.allocatedBaseMip + 1u) &&
                            srv_backing::HasAnyZeroOrUnreadableMipOrSlice(
                                fullLayout, newResolvedVa, cohEntry.allocatedBaseMip, fullLayout.mipLevels);
                        if (stillHasZeroSubres) {
                            UINT sparseMinMip = cohEntry.minUploadedMip;
                            bool sparseUploadedAny = false;
                            HRESULT reupHr = S_FALSE;
                            ScarlettTextureLayout clampedUploadLayout{};
                            if (MakeMipClampedScarlettLayout(
                                    fullLayout, cohEntry.allocatedBaseMip, clampedUploadLayout)) {
                                const D3D12_RESOURCE_DESC clampedDesc = MakeMipClampedScarlettDesc(
                                    cohEntry.resolvedScarlettDesc, cohEntry.allocatedBaseMip);
                                UINT clampedMin = UINT_MAX;
                                reupHr = srv_backing::UploadNonZeroSubresourcesOnly(
                                    *static_cast<ScarlettUmaUploader*>(upCtx), *cachedTexRef.Get(),
                                    clampedDesc, clampedUploadLayout, newResolvedVa,
                                    0u, clampedUploadLayout.mipLevels, clampedMin, sparseUploadedAny);
                                if (sparseUploadedAny && clampedMin != UINT_MAX) {
                                    sparseMinMip = (std::min)(sparseMinMip, cohEntry.allocatedBaseMip + clampedMin);
                                }
                            }
                            if (SUCCEEDED(reupHr)) {
                                srv_backing::UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                                    cachedTexRef.Get(), false, 0ull, 0ull, sparseMinMip,
                                    /*uploaded=*/false, effectiveFrame, curXcrdapiEpoch);
                                if (sparseUploadedAny) {
                                    ++outTelemetry.upgrades;
                                    ++upgradesDone;
                                }
                            }
                        } else {
                            const HRESULT reupHr = UploadUmaTextureAtBaseMip(
                                *self->device_.Get(), upFn, upCtx, cohEntry.resolvedScarlettDesc, fullLayout,
                                *cachedTexRef.Get(), cohEntry.allocatedBaseMip, newResolvedVa, !cohEntry.uploaded);
                            if (SUCCEEDED(reupHr)) {
                                srv_backing::UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                                    cachedTexRef.Get(), false, 0ull, 0ull, cohEntry.allocatedBaseMip,
                                    (reupHr == S_OK || cohEntry.uploaded), effectiveFrame, curXcrdapiEpoch);
                                if (reupHr == S_OK) {
                                    if (!cohEntry.uploaded) ++outTelemetry.upgrades;
                                    ++upgradesDone;
                                    mappingUploadComplete = true;
                                    if (cohEntry.allocatedBaseMip <= targetBaseMip && !watchMappingChange) {
                                        if (!entry.postUploadWatch) {
                                            if (IsStreamingCandidateTexture(fullLayout, cohEntry.totalBytes)) advancePostUploadWatch(true);
                                            else eraseRecheck();
                                        } else {
                                            advancePostUploadWatch(false);
                                        }
                                    }
                                }
                            }
                        }
                    }
                } else {
                    if (!srv_backing::UmaTextureLifecycleHelper::IsUnsharedSourceCurrent(cachedTexRef.Get(), entry.titleAddr)) {
                        eraseRecheck();
                        continue;
                    }
                    UINT64 probeVa = 0ull;
                    bool readable = false;
                    srv_backing::ResolveUmaProbeAddressWithAlias(cohEntry.titleAddr, static_cast<size_t>(cohEntry.totalBytes), probeVa, readable);
                    const bool fullDigest = srv_backing::ShouldUseFullUmaTextureDigest(
                        cohEntry.totalBytes, cohEntry.resolvedScarlettDesc.Format, cohEntry.isPinned);
                    bool didReupload = false;
                    if (readable) {
                        srv_backing::RefreshFullRangeUmaTextureCoherency(
                            *self->device_.Get(), *cachedTexRef.Get(), cohEntry, probeVa, targetBaseMip,
                            fullDigest, !cohEntry.uploaded || xcrdapiDirty || watchMappingChange,
                            effectiveFrame, curXcrdapiEpoch,
                            upFn, upCtx, &didReupload);
                        mappingUploadComplete = didReupload;
                        if (didReupload) {
                            srv_backing::UmaTextureCoherencyEntry postCoh{};
                            const bool fullyPopulated =
                                !srv_backing::UmaTextureCoherencyCache::Instance().Lookup(cachedTexRef.Get(), postCoh) ||
                                (postCoh.uploaded && postCoh.minUploadedMip <= targetBaseMip);
                            if (fullyPopulated && !watchMappingChange) {
                                if (IsStreamingCandidateTexture(fullLayout, cohEntry.totalBytes) && !entry.postUploadWatch) {
                                    advancePostUploadWatch(true);
                                } else {
                                    eraseRecheck();
                                }
                            }
                            ++outTelemetry.upgrades;
                            ++upgradesDone;
                        }
                    } else if (fullLayout.MinResidentBytes() > 0u) {
                        UINT64 minProbeVa = 0ull;
                        bool minUnused = false;
                        srv_backing::ResolveUmaProbeAddressWithAlias(
                            cohEntry.titleAddr, static_cast<size_t>(fullLayout.MinResidentBytes()), minProbeVa, minUnused);
                        const UINT newMinMip = (targetBaseMip == 0u && IsMip0ReadableAcrossSlices(fullLayout, cohEntry.titleAddr))
                            ? 0u : ((targetBaseMip > 0u) ? targetBaseMip : 1u);
                        srv_backing::UploadPartialResidentUmaMipsCoherency(
                            *cachedTexRef.Get(), cohEntry, fullLayout, minProbeVa, targetBaseMip, newMinMip,
                            fullDigest, false, false, effectiveFrame, curXcrdapiEpoch, upFn, upCtx, &didReupload);
                        if (didReupload) {
                            // Refreshing some resident mips does not settle a
                            // watch for the rest of an already-uploaded texture.
                            if (!cohEntry.uploaded && newMinMip <= targetBaseMip && !watchMappingChange) eraseRecheck();
                            ++outTelemetry.upgrades;
                            ++upgradesDone;
                        }
                    }
                }
                finishProbe();
            }
        });
    if (!hosted || !hosted->resource) return;
    Microsoft::WRL::ComPtr<ID3D12Resource> created = hosted->resource;
    const UINT64 vramBytes = hosted->vramBytes;
    const srv_backing::UmaTextureLookupKey lookupKey = srv_backing::UmaTextureLifecycleHelper::MakeLookupKey(this, key);
    const bool sidecarAttached = !isNewlyAllocated ||
        AttachUmaSidecarHook(created.Get(), lookupKey, umaTextureResolverEpoch_.load(std::memory_order_acquire));
    if (isNewlyAllocated && !sidecarAttached) srv_backing::g_umaSidecarAttachFailures.fetch_add(1u, std::memory_order_relaxed);
    std::shared_ptr<PhysicalMemoryAccount> budget;
    bool insertedNewBinding = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        budget = vramBudget_;
        if (!srv_backing::UmaTextureLifecycleHelper::TryTouchCachedLocked(*this, key, outTex)) {
            // Every live binding (including non-downgradable 1D/cube/3D/HDR/glyph textures)
            // enters umaTextureLru_ so dead/unmapped VAs always retire cleanly (N06/N08).
            bool pushedLru = false;
            try {
                umaTextureLru_.push_front(key);
                pushedLru = true;
                const auto inserted = umaTextures_.emplace(key, UmaTextureCacheNode{
                    created, hosted, vramBytes, ++nextTextureBindingToken_,
                    umaTextureLru_.begin(), isPinned, sampledSourceMapping});
                if (umaTexturesByNative_.find(created.Get()) == umaTexturesByNative_.end()) {
                    try { umaTexturesByNative_[created.Get()] = meta; } catch (...) {}
                }
                if (sidecarAttached) {
                    srv_backing::UmaTextureShardedReadCache::Instance().Insert(lookupKey, created);
                    srv_backing::UmaTextureMetaByNativeCache::Instance().Insert(
                        umaTextureResolverEpoch_.load(std::memory_order_relaxed), created.Get(), meta);
                }
                if (hosted->allocatedBaseMip == 0u && hosted->IsShared()) {
                    srv_backing::UmaTextureCoherencyEntry coherence{};
                    auto& rechecks = srv_backing::UmaStreamingRecheckRegistry::Instance();
                    (void)srv_backing::UmaTextureCoherencyCache::Instance().Lookup(created.Get(), coherence);
                    const auto registerBinding = [&](const UmaTextureKey& bindingKey, const UmaTextureCacheNode& node) noexcept {
                        auto entry = MakeStreamingRecheckEntry(this, created.Get(), bindingKey.address, meta.backingBytes,
                            srv_backing::UmaTextureLifecycleHelper::MakeLookupKey(this, bindingKey), 0u, 0u,
                            coherence.xcrdapiWriteEpoch, node.sampledSourceMapping.mappingGeneration, 0ull,
                            srv_backing::IsBlockCompressedFormat(static_cast<DXGI_FORMAT>(bindingKey.createFormat)),
                            meta.backingBytes, true, 0ull, 0ull);
                        entry.bindingToken = node.bindingToken;
                        entry.sharedWriteWatch = true;
                        rechecks.RegisterOrUpdate(entry);
                    };
                    registerBinding(key, inserted.first->second);
                    if (const auto primary = umaTexturesByNative_.find(created.Get());
                        primary != umaTexturesByNative_.end() && primary->second.titleAddress != key.address) {
                        UmaTextureKey sourceKey = key;
                        sourceKey.address = primary->second.titleAddress;
                        if (const auto source = umaTextures_.find(sourceKey);
                            source != umaTextures_.end() && source->second.resource.Get() == created.Get()) {
                            registerBinding(sourceKey, source->second);
                        }
                    }
                }
                umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
                srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(created.Get());
                insertedNewBinding = true;
            } catch (...) {
                if (pushedLru && !umaTextureLru_.empty() &&
                    !(umaTextureLru_.front() < key) && !(key < umaTextureLru_.front())) {
                    AdvanceDeadVaCursorPastLocked(umaTextureLru_.begin());
                    umaTextureLru_.pop_front();
                }
            }
            umaTextureBytes_ = srv_backing::TextureContentStore::Instance().SnapshotLiveBytes(this);
            liveUmaTextureBytes_.store(umaTextureBytes_, std::memory_order_release);
            outTex = std::move(created);
        }
    }
    if (!insertedNewBinding) {
        // Lost race: release our temporary HostedUmaTexture binding so refcounts stay exact.
        bool tmpUnref = false, tmpKept = false;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> tmpDrops;
        UINT64 tmpDropBytes = 0ull;
        srv_backing::TextureContentStore::Instance().ReleaseBinding(
            hosted, srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame(),
            0ull, /*allowKeep=*/false, tmpDrops, tmpDropBytes, tmpUnref, tmpKept);
        tmpDrops.clear();
        return;
    }
    // Track unique hosted texture bytes across live, kept, and retired bindings.
    // Dedup hits skip this charge. Native heap and committed leases have their own lifetime.
    if (budget && isNewlyAllocated && vramBytes > 0ull) budget->RecordSrvTextureAlloc(vramBytes);
}

HRESULT ScarlettSrvBackingResolver::UploadInitialUmaTexture(
    UploadTextureFn uploader, void* context, ID3D12Resource& dest,
    const D3D12_RESOURCE_DESC& desc, const ScarlettTextureLayout& layout,
    UINT64 cpuVa, bool fullRangeCommitted, bool fullDigest, bool needsZeroClear,
    bool& hasDigest, uint64_t& digestLo, uint64_t& digestHi, bool& uploadedAny) noexcept
{
    std::vector<std::byte> snapshot;
    const void* source = reinterpret_cast<const void*>(static_cast<UINT_PTR>(cpuVa));
    UINT64 digestBytes = static_cast<UINT64>(layout.totalSizeBytes);
    if (!fullRangeCommitted) {
        if (!srv_backing::ReadUmaMemorySafe(cpuVa, layout.totalSizeBytes, snapshot)) return E_FAIL;
        source = snapshot.data();
        digestBytes = (std::min)(static_cast<UINT64>(snapshot.size()), static_cast<UINT64>(layout.MinResidentBytes()));
    }
    hasDigest = srv_backing::SafeHashUmaBytes128(reinterpret_cast<UINT64>(source), digestBytes, fullDigest, digestLo, digestHi);
    const bool isProd = (uploader == &ScarlettUmaUploader::UploadTextureCallback && context != nullptr);
    HRESULT hr = isProd
        ? static_cast<ScarlettUmaUploader*>(context)->UploadTextureNow(dest, desc, source, D3D12_RESOURCE_STATE_COMMON, true, &layout)
        : uploader(context, *device_.Get(), dest, desc, source);
    uploadedAny = (hr == S_OK);
    if (needsZeroClear && hr == S_FALSE) {
        if (!isProd) return E_NOTIMPL;
        hr = static_cast<ScarlettUmaUploader*>(context)->UploadTextureNow(dest, desc, source, D3D12_RESOURCE_STATE_COMMON, false, &layout);
    }
    return hr;
}

bool ScarlettSrvBackingResolver::TryMaterializeUmaTexture(
    const std::byte* resBuf, SIZE_T resRead, const std::byte* viewBuf,
    DXGI_FORMAT rawViewFmt, DXGI_FORMAT desiredFmt, D3D12_SRV_DIMENSION reqViewDim,
    D3D12_RESOURCE_DIMENSION expectedDim, UINT mapping, UINT64 titleAddr,
    UINT reqMostDetailedMip, UINT reqMipLevels, UINT reqField18, UINT reqField1C,
    ScarlettDescriptorBridge::NativeSrv& out, float reqMinLodClamp,
    DeferredUmaTextureDesc* outDeferredTex) noexcept
try
{
    const bool is1dView =
        (reqViewDim == D3D12_SRV_DIMENSION_TEXTURE1D || reqViewDim == D3D12_SRV_DIMENSION_TEXTURE1DARRAY);
    UINT resolvedLayoutForTrace = 0u;
    auto traceReject = [&](const char* stage, UINT resDimV, UINT64 resWV, UINT resHV, UINT16 resDV,
                           UINT16 resMipsV, UINT resFmtV, UINT sampV, UINT qualV, UINT layoutV,
                           size_t mip0B, size_t totB, HRESULT hrV) noexcept {
        if (is1dView) {
            srv_backing::RecordTex1dTraceSample(
                false, false, stage, resDimV, resWV, resHV, resDV, resMipsV,
                resFmtV, static_cast<UINT>(rawViewFmt), layoutV, resolvedLayoutForTrace, hrV);
        }
        static std::atomic<UINT64> rejectCount{0};
        const UINT64 idx = rejectCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (idx > 32u && (idx & (idx - 1u)) != 0u) return;
        DWORD mbiState = 0u, mbiProt = 0u;
        UINT64 mbiSize = 0ull;
        if (titleAddr) {
            const auto probe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(titleAddr, 1u);
            mbiState = probe.state;
            if (probe.state == MEM_COMMIT || probe.state == MEM_RESERVE) {
                mbiProt = probe.readable ? PAGE_READWRITE : PAGE_NOACCESS;
            } else if (MEMORY_BASIC_INFORMATION mbi{};
                       ::VirtualQuery(reinterpret_cast<const void*>(static_cast<UINT_PTR>(titleAddr)), &mbi, sizeof(mbi))) {
                mbiState = mbi.State;
                mbiProt = mbi.Protect;
                mbiSize = static_cast<UINT64>(mbi.RegionSize);
            }
        }
        char buf[512]{};
        std::snprintf(buf, sizeof(buf),
            "[pc_compat][srv_uma_reject] #%llu stage=%s resRead=%zu resDim=%u expDim=%u "
            "size=%llux%ux%u mips=%u resFmt=%u viewFmt=%u samp=%u,%u layout=0x%X "
            "addr=0x%llX mip0B=%zu totB=%zu hr=0x%08lX mbiState=0x%lX mbiProt=0x%lX mbiSize=0x%llX\n",
            static_cast<unsigned long long>(idx), stage, static_cast<size_t>(resRead),
            resDimV, static_cast<UINT>(expectedDim), static_cast<unsigned long long>(resWV),
            resHV, static_cast<UINT>(resDV), static_cast<UINT>(resMipsV), resFmtV,
            static_cast<UINT>(rawViewFmt), sampV, qualV, layoutV,
            static_cast<unsigned long long>(titleAddr), mip0B, totB, static_cast<DWORD>(hrV),
            mbiState, mbiProt, static_cast<unsigned long long>(mbiSize));
        ::OutputDebugStringA(buf);
    };
    if (resRead < 56u || !titleAddr) {
        traceReject("resRead_or_null", 0u, 0ull, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, E_INVALIDARG);
        return false;
    }
    if (reqViewDim == D3D12_SRV_DIMENSION_TEXTURE2DMS || reqViewDim == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) {
        traceReject("msaa_view", 0u, 0ull, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, E_NOTIMPL);
        return false;
    }

    const auto resDim = static_cast<D3D12_RESOURCE_DIMENSION>(srv_backing::ReadU32(resBuf, 0x00));
    const UINT64 resAlignment = srv_backing::ReadU64(resBuf, 0x08);
    UINT64 resWidth = srv_backing::ReadU64(resBuf, 0x10);
    UINT resHeight = srv_backing::ReadU32(resBuf, 0x18);
    const UINT16 resDepthOrArray = srv_backing::ReadU16(resBuf, 0x1C);
    const UINT16 resMipLevelsRaw = srv_backing::ReadU16(resBuf, 0x1E);
    const auto resRawFmt = static_cast<DXGI_FORMAT>(srv_backing::ReadU32(resBuf, 0x20));
    const UINT resSampleCount = srv_backing::ReadU32(resBuf, 0x24);
    const UINT resSampleQuality = srv_backing::ReadU32(resBuf, 0x28);
    const auto resLayout = static_cast<D3D12_TEXTURE_LAYOUT>(srv_backing::ReadU32(resBuf, 0x2C));
    const auto resFlags = static_cast<D3D12_RESOURCE_FLAGS>(srv_backing::ReadU32(resBuf, 0x30));
    const auto traceRejectDesc = [&](const char* stage, DXGI_FORMAT fmtV, size_t mip0B, size_t totB, HRESULT hrV) noexcept {
        traceReject(stage, static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                    resMipLevelsRaw, static_cast<UINT>(fmtV), resSampleCount, resSampleQuality,
                    static_cast<UINT>(resLayout), mip0B, totB, hrV);
    };

    const bool is1dTexture = (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE1D);
    const bool dimMatches = (resDim == expectedDim) ||
        (is1dTexture && resDim == D3D12_RESOURCE_DIMENSION_TEXTURE2D && resHeight == 1u);
    if (is1dTexture && resDim == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        // Match the UAV decode path (d3d12_xs_device_resources.cpp:2419): normalize
        // 1D height to 1 so unused Xbox Height padding never rejects valid Texture1Ds.
        resHeight = 1u;
    }
    const UINT maxDimExtent = (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? kMaxUmaTexture3DDimension : kMaxUmaTextureDimension;
    if (!dimMatches || resSampleCount != 1u || resSampleQuality != 0u ||
        resWidth == 0ull || resWidth > maxDimExtent || resHeight == 0u || resHeight > maxDimExtent ||
        resDepthOrArray == 0u || resDepthOrArray > kMaxUmaTextureDepthOrArray) {
        traceRejectDesc("desc_bounds", resRawFmt, 0u, 0u, E_INVALIDARG);
        return false;
    }

    const UINT maxExtent = (std::max)({static_cast<UINT>(resWidth), resHeight,
        (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? static_cast<UINT>(resDepthOrArray) : 1u});
    const UINT maxMips = static_cast<UINT>(std::bit_width(maxExtent));
    const UINT effectiveMips = (std::min)(
        resMipLevelsRaw ? static_cast<UINT>(resMipLevelsRaw) : maxMips, (std::min)(maxMips, XG_MAX_MIPS));
    if (effectiveMips == 0u) { traceRejectDesc("effective_mips", resRawFmt, 0u, 0u, E_INVALIDARG); return false; }

    const DXGI_FORMAT scarlettResFmt = (resRawFmt != DXGI_FORMAT_UNKNOWN) ? resRawFmt : rawViewFmt;
    const rdna2::Format srcFmtInfo = rdna2::describe(scarlettResFmt);
    if (!srcFmtInfo.bytes || !srcFmtInfo.texels) {
        traceRejectDesc("src_fmt_info", scarlettResFmt, 0u, 0u, E_NOTIMPL);
        return false;
    }

    const DXGI_FORMAT translatedResFmt = srv_backing::TranslateScarlettSrvFormat(scarlettResFmt);
    DXGI_FORMAT createFmt = DXGI_FORMAT_UNKNOWN, viewFmt = desiredFmt;
    if (srv_backing::IsTypelessFormat(translatedResFmt)) {
        if (!srv_backing::IsCompatibleWithTypeless(translatedResFmt, viewFmt)) {
            viewFmt = srv_backing::DefaultTypedSrvForTypeless(translatedResFmt);
        }
        if (srv_backing::IsPlanarDepthStencilSrvFormat(viewFmt) || !SupportsTextureSrv(expectedDim, viewFmt)) {
            traceRejectDesc("typeless_fmt", scarlettResFmt, 0u, 0u, E_NOTIMPL);
            return false;
        }
        createFmt = translatedResFmt;
    } else {
        if (srv_backing::IsPlanarDepthStencilSrvFormat(translatedResFmt) ||
            srv_backing::IsPlanarDepthStencilSrvFormat(viewFmt)) {
            traceRejectDesc("depth_fmt", scarlettResFmt, 0u, 0u, E_NOTIMPL);
            return false;
        }
        const rdna2::Format viewFmtInfo = rdna2::describe(viewFmt);
        const DXGI_FORMAT resFamily = srv_backing::TypelessFamilyForFormat(translatedResFmt);
        const DXGI_FORMAT viewFamily = srv_backing::TypelessFamilyForFormat(viewFmt);
        const bool resIsBc = srv_backing::IsBlockCompressedFormat(translatedResFmt);
        const bool viewIsBc = srv_backing::IsBlockCompressedFormat(viewFmt);
        const bool bcCodecCompatible = (!resIsBc && !viewIsBc) ||
            (resIsBc && viewIsBc && resFamily != DXGI_FORMAT_UNKNOWN && resFamily == viewFamily);
        if (bcCodecCompatible && viewFmtInfo.bytes == srcFmtInfo.bytes &&
            viewFmtInfo.texels == srcFmtInfo.texels && SupportsTextureSrv(expectedDim, viewFmt)) {
            const bool promoteSrgbFamilyToTypeless =
                resFamily == DXGI_FORMAT_BC1_TYPELESS || resFamily == DXGI_FORMAT_BC2_TYPELESS ||
                resFamily == DXGI_FORMAT_BC3_TYPELESS || resFamily == DXGI_FORMAT_BC7_TYPELESS ||
                resFamily == DXGI_FORMAT_R8G8B8A8_TYPELESS || resFamily == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
                resFamily == DXGI_FORMAT_B8G8R8X8_TYPELESS;
            createFmt = ((viewFmt != translatedResFmt || promoteSrgbFamilyToTypeless) &&
                         resFamily != DXGI_FORMAT_UNKNOWN && resFamily == viewFamily)
                ? resFamily : viewFmt;
        } else if (SupportsTextureSrv(expectedDim, translatedResFmt)) {
            const rdna2::Format resFmtInfo = rdna2::describe(translatedResFmt);
            if (resFmtInfo.bytes != srcFmtInfo.bytes || resFmtInfo.texels != srcFmtInfo.texels) {
                traceRejectDesc("fmt_bpe_mismatch", scarlettResFmt, 0u, 0u, E_NOTIMPL);
                return false;
            }
            createFmt = viewFmt = translatedResFmt;
        } else if (translatedResFmt == DXGI_FORMAT_B4G4R4A4_UNORM &&
                   SupportsTextureSrv(expectedDim, DXGI_FORMAT_R8G8B8A8_UNORM)) {
            createFmt = viewFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        } else {
            traceRejectDesc("unsupported_srv_fmt", scarlettResFmt, 0u, 0u, E_NOTIMPL);
            return false;
        }
    }

    if (srv_backing::IsBlockCompressedFormat(createFmt) &&
        !srv_backing::TryNormalizeSmallBcDimensions(expectedDim, createFmt, resWidth, resHeight, effectiveMips, maxDimExtent)) {
        traceRejectDesc("bc_alignment", scarlettResFmt, 0u, 0u, E_INVALIDARG);
        return false;
    }

    D3D12_RESOURCE_DESC scarlettDesc{};
    scarlettDesc.Dimension = expectedDim;
    scarlettDesc.Alignment = resAlignment;
    scarlettDesc.Width = resWidth;
    scarlettDesc.Height = resHeight;
    scarlettDesc.DepthOrArraySize = resDepthOrArray;
    scarlettDesc.MipLevels = static_cast<UINT16>(effectiveMips);
    scarlettDesc.Format = scarlettResFmt;
    scarlettDesc.SampleDesc = {1u, 0u};
    scarlettDesc.Layout = resLayout;
    scarlettDesc.Flags = resFlags;

    D3D12_RESOURCE_DESC resolvedScarlettDesc = scarlettDesc;
    if (resolvedScarlettDesc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN ||
        (is1dTexture && resolvedScarlettDesc.Layout == D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE)) {
        const XG_SWIZZLE_MODE resolvedMode = ResolveScarlettSwizzleMode(scarlettDesc);
        resolvedScarlettDesc.Layout = (resolvedMode == XG_SWIZZLE_MODE_LINEAR)
            ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR
            : static_cast<D3D12_TEXTURE_LAYOUT>(srv_backing::kExplicitSwizzleFlag + static_cast<UINT>(resolvedMode));
    }
    resolvedLayoutForTrace = static_cast<UINT>(resolvedScarlettDesc.Layout);
    const UINT sanitizedMapping = srv_backing::SanitizeComponentMapping(mapping);
    const UmaTextureKey key{
        titleAddr, static_cast<UINT>(expectedDim), static_cast<UINT>(resWidth), resHeight,
        resDepthOrArray, static_cast<UINT16>(effectiveMips), static_cast<UINT>(createFmt),
        static_cast<UINT>(scarlettResFmt), static_cast<UINT>(resolvedScarlettDesc.Layout)};

    Microsoft::WRL::ComPtr<ID3D12Resource> tex;
    UploadTextureFn customUploader = nullptr;
    void* customCtx = nullptr;
    const bool bypassDeferral = srv_backing::IsImmediateUmaDeferralBypassTexture(expectedDim, createFmt, scarlettResFmt);
    const bool canDeferFast = lazyWorldTextures_.load(std::memory_order_relaxed) && outDeferredTex != nullptr && !bypassDeferral;
    const srv_backing::UmaTextureLookupKey lookupKey = srv_backing::UmaTextureLifecycleHelper::MakeLookupKey(this, key);
    if (!canDeferFast && liveUmaTextureBytes_.load(std::memory_order_acquire) > 0ull &&
        srv_backing::UmaTextureShardedReadCache::Instance().Lookup(lookupKey, tex)) {
        srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(tex.Get());
    }

    struct DeferredLayoutSummary {
        size_t totalSizeBytes = 0u;
        size_t minResidentBytes = 0u;
        size_t mip0Bytes = 0u;
    };
    ScarlettTextureLayout layout{};
    DeferredLayoutSummary deferSummary{};
    const UINT minLodMipEarly = static_cast<UINT>(std::floor((std::max)(0.0f, srv_backing::SanitizeMinLod(reqMinLodClamp))));
    const UINT minResidentMip = (std::min)(effectiveMips - 1u,
        (std::max)((reqMostDetailedMip < effectiveMips) ? reqMostDetailedMip : 0u, minLodMipEarly));
    bool hitExistingTexture = (tex != nullptr);
    if (!tex) {
        if (canDeferFast) {
            struct DeferredLayoutKey {
                UINT dim = 0u;
                UINT width = 0u;
                UINT height = 0u;
                UINT16 depthOrArray = 0u;
                UINT16 mipLevels = 0u;
                UINT fmt = 0u;
                UINT layoutVal = 0u;
                UINT depthFlag = 0u;
                bool operator==(const DeferredLayoutKey&) const noexcept = default;
            };
            struct DeferredLayoutCacheEntry {
                DeferredLayoutKey key{};
                DeferredLayoutSummary summary{};
                bool valid = false;
                bool occupied = false;
            };
            static constexpr size_t kLayoutCacheSlots = 128u;
            static thread_local std::array<DeferredLayoutCacheEntry, kLayoutCacheSlots> s_deferLayoutCache{};
            const DeferredLayoutKey lk{
                static_cast<UINT>(expectedDim), static_cast<UINT>(resWidth), resHeight,
                resDepthOrArray, static_cast<UINT16>(effectiveMips),
                static_cast<UINT>(scarlettResFmt), static_cast<UINT>(resolvedScarlettDesc.Layout),
                ((resFlags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u) ? 1u : 0u};
            UINT64 kh = static_cast<UINT64>(lk.width) * 0x9E3779B185EBCA87ull ^
                        (static_cast<UINT64>(lk.height) << 17u) ^
                        (static_cast<UINT64>(lk.fmt) << 33u) ^
                        (static_cast<UINT64>(lk.layoutVal) << 7u) ^
                        (static_cast<UINT64>(lk.mipLevels) << 45u) ^
                        (static_cast<UINT64>(lk.depthOrArray) << 23u) ^
                        static_cast<UINT64>(lk.dim) ^ (static_cast<UINT64>(lk.depthFlag) << 56u);
            kh ^= kh >> 33u;
            kh *= 0xFF51AFD7ED558CCDull;
            DeferredLayoutCacheEntry& ce = s_deferLayoutCache[static_cast<size_t>(kh >> 32u) & (kLayoutCacheSlots - 1u)];
            if (ce.occupied && ce.key == lk) {
                if (!ce.valid) {
                    traceRejectDesc("compute_layout", scarlettResFmt, 0u, 0u, E_FAIL);
                    return false;
                }
                deferSummary = ce.summary;
            } else {
                const bool ok = (pc_compat::ComputeScarlettTextureLayout(scarlettDesc, layout) == S_OK);
                ce.key = lk;
                ce.valid = ok;
                ce.occupied = true;
                if (!ok) {
                    traceRejectDesc("compute_layout", scarlettResFmt, 0u, 0u, E_FAIL);
                    return false;
                }
                deferSummary = {layout.totalSizeBytes, layout.MinResidentBytes(), layout.Mip0Bytes()};
                ce.summary = deferSummary;
            }
            if (deferSummary.totalSizeBytes > kMaxSingleUmaTextureBytes) {
                traceRejectDesc("oversized_layout", scarlettResFmt, deferSummary.mip0Bytes,
                                deferSummary.totalSizeBytes, E_OUTOFMEMORY);
                return false;
            }
        } else {
            if (pc_compat::ComputeScarlettTextureLayout(scarlettDesc, layout) != S_OK) {
                traceRejectDesc("compute_layout", scarlettResFmt, 0u, 0u, E_FAIL);
                return false;
            }
            deferSummary = {layout.totalSizeBytes, layout.MinResidentBytes(), layout.Mip0Bytes()};
            if (layout.totalSizeBytes > kMaxSingleUmaTextureBytes) {
                traceRejectDesc("oversized_layout", scarlettResFmt, layout.Mip0Bytes(), layout.totalSizeBytes, E_OUTOFMEMORY);
                return false;
            }
            std::lock_guard<std::mutex> lock(mutex_);
            if (srv_backing::UmaTextureLifecycleHelper::TryTouchCachedLocked(*this, key, tex)) hitExistingTexture = true;
            else { customUploader = uploadTextureFn_; customCtx = uploadTextureCtx_; }
        }
    }

    if (hitExistingTexture && tex && !canDeferFast) {
        const srv_backing::UmaTextureLifecycleHelper::CoherencyRefreshContext cohCtx{
            lookupKey, expectedDim, resWidth, resHeight, resDepthOrArray,
            static_cast<UINT16>(effectiveMips), createFmt,
            srv_backing::IsBlockCompressedFormat(createFmt), minResidentMip, 0ull, false, true};
        srv_backing::UmaTextureLifecycleHelper::RefreshCachedCoherency(*this, tex, cohCtx);
    }

    if (!tex) {
        UINT64 readableAddr = titleAddr;
        bool isReservedStreaming = false;
        if (!srv_backing::ProbeInitialUmaResidencyWithAlias(
                titleAddr, static_cast<size_t>(deferSummary.minResidentBytes), readableAddr, isReservedStreaming)) {
            traceRejectDesc("uncommitted_mip0", scarlettResFmt, deferSummary.minResidentBytes,
                            deferSummary.totalSizeBytes, HRESULT_FROM_WIN32(ERROR_NOACCESS));
            return false;
        }
        if (canDeferFast) {
            const DXGI_FORMAT reconciledFmt = srv_backing::ReconcileTextureSrvFormat(createFmt, viewFmt);
            if (!SupportsTextureSrv(expectedDim, reconciledFmt)) {
                traceRejectDesc("reconciled_fmt", reconciledFmt, deferSummary.mip0Bytes, deferSummary.totalSizeBytes, E_NOTIMPL);
                return false;
            }
            const D3D12_RESOURCE_DESC syntheticNativeDesc = MakeUmaNativeTextureDesc(
                expectedDim, resWidth, resHeight, resDepthOrArray, static_cast<UINT16>(effectiveMips), createFmt);
            D3D12_SHADER_RESOURCE_VIEW_DESC resolvedSrvDesc{};
            srv_backing::BuildTextureSrvDesc(syntheticNativeDesc, reconciledFmt, reqViewDim, sanitizedMapping,
                                             reqMostDetailedMip, reqMipLevels, reqField18, reqField1C, viewBuf, resolvedSrvDesc);
            bool hasSubsetView = false;
            UINT subsetFirstSlice = 0u, subsetSliceCount = 0u;
            if (resolvedSrvDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1DARRAY &&
                (resolvedSrvDesc.Texture1DArray.FirstArraySlice != 0u || resolvedSrvDesc.Texture1DArray.ArraySize != resDepthOrArray)) {
                hasSubsetView = true;
                subsetFirstSlice = resolvedSrvDesc.Texture1DArray.FirstArraySlice;
                subsetSliceCount = resolvedSrvDesc.Texture1DArray.ArraySize;
            } else if (resolvedSrvDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
                       (resolvedSrvDesc.Texture2DArray.FirstArraySlice != 0u || resolvedSrvDesc.Texture2DArray.ArraySize != resDepthOrArray)) {
                hasSubsetView = true;
                subsetFirstSlice = resolvedSrvDesc.Texture2DArray.FirstArraySlice;
                subsetSliceCount = resolvedSrvDesc.Texture2DArray.ArraySize;
            } else if (resolvedSrvDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY &&
                       (resolvedSrvDesc.TextureCubeArray.First2DArrayFace != 0u || resolvedSrvDesc.TextureCubeArray.NumCubes * 6u != resDepthOrArray)) {
                hasSubsetView = true;
                subsetFirstSlice = resolvedSrvDesc.TextureCubeArray.First2DArrayFace;
                subsetSliceCount = resolvedSrvDesc.TextureCubeArray.NumCubes;
            }
            UINT resolvedMostDetailedMip = 0u, resolvedSrvMipLevels = effectiveMips;
            float resolvedMinLodClamp = 0.0f;
            const auto extractMipLod = [&](const auto& v) noexcept {
                resolvedMostDetailedMip = v.MostDetailedMip;
                resolvedSrvMipLevels = v.MipLevels;
                resolvedMinLodClamp = v.ResourceMinLODClamp;
            };
            switch (resolvedSrvDesc.ViewDimension) {
            case D3D12_SRV_DIMENSION_TEXTURE1D:        extractMipLod(resolvedSrvDesc.Texture1D); break;
            case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:   extractMipLod(resolvedSrvDesc.Texture1DArray); break;
            case D3D12_SRV_DIMENSION_TEXTURE2D:        extractMipLod(resolvedSrvDesc.Texture2D); break;
            case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:   extractMipLod(resolvedSrvDesc.Texture2DArray); break;
            case D3D12_SRV_DIMENSION_TEXTURE3D:        extractMipLod(resolvedSrvDesc.Texture3D); break;
            case D3D12_SRV_DIMENSION_TEXTURECUBE:      extractMipLod(resolvedSrvDesc.TextureCube); break;
            case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: extractMipLod(resolvedSrvDesc.TextureCubeArray); break;
            default: break;
            }
            out.resource.Reset();
            out.useDefaultDesc = false;
            out.desc = resolvedSrvDesc;
            if (outDeferredTex) {
                outDeferredTex->isDeferred = true;
                outDeferredTex->titleAddr = titleAddr;
                outDeferredTex->backingBytes = static_cast<UINT64>(deferSummary.totalSizeBytes);
                outDeferredTex->scarlettDesc = resolvedScarlettDesc;
                if (hasSubsetView) {
                    outDeferredTex->scarlettDesc.Alignment = srv_backing::PackDeferredSubsetViewAlignment(
                        resolvedScarlettDesc.Alignment, subsetFirstSlice, subsetSliceCount);
                }
                outDeferredTex->createFmt = createFmt;
                outDeferredTex->viewFmt = reconciledFmt;
                outDeferredTex->expectedDim = expectedDim;
                outDeferredTex->viewDim = resolvedSrvDesc.ViewDimension;
                outDeferredTex->width = static_cast<UINT>(resWidth);
                outDeferredTex->height = resHeight;
                outDeferredTex->depthOrArray = resDepthOrArray;
                outDeferredTex->mipLevels = static_cast<UINT16>(effectiveMips);
                outDeferredTex->mostDetailedMip = resolvedMostDetailedMip;
                outDeferredTex->srvMipLevels = resolvedSrvMipLevels;
                outDeferredTex->minResidentMip = minResidentMip;
                outDeferredTex->minLodClamp = resolvedMinLodClamp;
                outDeferredTex->shader4ComponentMapping = sanitizedMapping;
            }
            return true;
        }
        HRESULT waitHr = E_FAIL;
        std::shared_ptr<srv_backing::UmaTextureInFlightTable::Entry> inFlightEntry;
        if (!srv_backing::UmaTextureInFlightTable::Instance().AcquireOrWait(lookupKey, waitHr, tex, inFlightEntry)) {
            if (!SUCCEEDED(waitHr) || !tex) return false;
            srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(tex.Get());
        }
        if (!tex) {
            HRESULT finalFlightHr = E_FAIL;
            InFlightScopeGuard inFlightGuard{std::move(inFlightEntry), finalFlightHr, tex};
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (srv_backing::UmaTextureLifecycleHelper::TryTouchCachedLocked(*this, key, tex)) finalFlightHr = S_OK;
            }
            if (!tex) {
                const bool isPinned = srv_backing::ShouldPinUmaTextureFromEviction(
                    createFmt, scarlettResFmt, static_cast<UINT64>(layout.totalSizeBytes),
                    resWidth, resHeight, resDepthOrArray,
                    srcFmtInfo.bytes, srcFmtInfo.texels, srv_backing::IsBlockCompressedFormat(createFmt),
                    expectedDim);
                const char* failStage = "create_resource";
                UINT64 failVramBytes = 0ull;
                const srv_backing::UmaTextureLifecycleHelper::NewTextureRequest newReq{
                    key, lookupKey, resolvedScarlettDesc, layout, expectedDim, resWidth, resHeight, resDepthOrArray,
                    static_cast<UINT16>(effectiveMips), createFmt, viewFmt, titleAddr, readableAddr, isReservedStreaming,
                    isPinned, minResidentMip, 0ull, true, customUploader, customCtx, &failStage, &failVramBytes};
                const HRESULT newHr = srv_backing::UmaTextureLifecycleHelper::CreateAndUploadNewTexture(*this, newReq, tex);
                if (FAILED(newHr) || !tex) {
                    const size_t reportTotal = (std::strcmp(failStage, "oversized_vram") == 0)
                        ? static_cast<size_t>(failVramBytes) : layout.totalSizeBytes;
                    traceRejectDesc(failStage, scarlettResFmt, layout.Mip0Bytes(), reportTotal, newHr);
                    return false;
                }
                finalFlightHr = S_OK;
            }
        }
    }

    if (!tex) return false;
    const D3D12_RESOURCE_DESC finalDesc = tex->GetDesc();
    const DXGI_FORMAT reconciledFmt = srv_backing::ReconcileTextureSrvFormat(finalDesc.Format, viewFmt);
    if (!SupportsTextureSrv(expectedDim, reconciledFmt)) {
        traceRejectDesc("reconciled_fmt", reconciledFmt, layout.Mip0Bytes(), layout.totalSizeBytes, E_NOTIMPL);
        return false;
    }
    const UINT finalNativeMips = finalDesc.MipLevels ? static_cast<UINT>(finalDesc.MipLevels) : 1u;
    const UINT eagerBaseMipOffset = (effectiveMips > finalNativeMips) ? (effectiveMips - finalNativeMips) : 0u;
    UINT adjMostDetailed = reqMostDetailedMip, adjReqMipLevels = reqMipLevels;
    if (eagerBaseMipOffset > 0u) {
        if (reqMostDetailedMip >= eagerBaseMipOffset) {
            adjMostDetailed = reqMostDetailedMip - eagerBaseMipOffset;
        } else {
            const UINT lostMips = eagerBaseMipOffset - reqMostDetailedMip;
            adjMostDetailed = 0u;
            if (reqMipLevels != UINT(-1) && reqMipLevels != 0u) {
                adjReqMipLevels = (reqMipLevels > lostMips) ? (reqMipLevels - lostMips) : 1u;
            }
        }
    }
    srv_backing::BuildTextureSrvDesc(finalDesc, reconciledFmt, reqViewDim, sanitizedMapping,
                                     adjMostDetailed, adjReqMipLevels, reqField18, reqField1C, viewBuf, out.desc);
    ShiftSrvDescMinLodClamp(out.desc, eagerBaseMipOffset);
    out.resource = std::move(tex);
    out.useDefaultDesc = false;
    if (is1dView) {
        srv_backing::RecordTex1dTraceSample(
            false, true, hitExistingTexture ? "hit" : "ok",
            static_cast<UINT>(resDim), finalDesc.Width, finalDesc.Height,
            finalDesc.DepthOrArraySize, finalDesc.MipLevels,
            static_cast<UINT>(scarlettResFmt), static_cast<UINT>(reconciledFmt),
            static_cast<UINT>(resLayout), resolvedLayoutForTrace, S_OK);
    }
    return true;
}
catch (...) {
    out = {};
    return false;
}

bool ScarlettSrvBackingResolver::BuildSrvDescForDeferredUmaTexture(
    const DeferredUmaTextureDesc& desc, ID3D12Resource* nativeResource,
    D3D12_SHADER_RESOURCE_VIEW_DESC& outSrvDesc) const noexcept
{
    outSrvDesc = {};
    if (!nativeResource) return false;
    const D3D12_RESOURCE_DESC nativeDesc = nativeResource->GetDesc();
    const DXGI_FORMAT viewFmt = (desc.viewFmt != DXGI_FORMAT_UNKNOWN) ? desc.viewFmt : desc.createFmt;
    const DXGI_FORMAT reconciledFmt = srv_backing::ReconcileTextureSrvFormat(nativeDesc.Format, viewFmt);
    const D3D12_RESOURCE_DIMENSION expectedDim =
        (desc.expectedDim != D3D12_RESOURCE_DIMENSION_UNKNOWN) ? desc.expectedDim : nativeDesc.Dimension;
    if (!SupportsTextureSrv(expectedDim, reconciledFmt)) return false;
    const UINT nativeMips = nativeDesc.MipLevels ? static_cast<UINT>(nativeDesc.MipLevels) : 1u;
    const UINT nativeArray = nativeDesc.DepthOrArraySize ? static_cast<UINT>(nativeDesc.DepthOrArraySize) : 1u;
    const UINT fullMips = desc.scarlettDesc.MipLevels ? static_cast<UINT>(desc.scarlettDesc.MipLevels)
        : (desc.mipLevels ? static_cast<UINT>(desc.mipLevels) : nativeMips);
    const UINT baseMipOffset = (fullMips > nativeMips) ? (fullMips - nativeMips) : 0u;
    const UINT adjMostDetailed = (desc.mostDetailedMip > baseMipOffset) ? (desc.mostDetailedMip - baseMipOffset) : 0u;
    const UINT mostDetailedMip = (adjMostDetailed < nativeMips) ? adjMostDetailed : 0u;
    const UINT remainingMips = nativeMips - mostDetailedMip;
    UINT adjReqMipLevels = desc.srvMipLevels;
    if (baseMipOffset > desc.mostDetailedMip && adjReqMipLevels != UINT(-1) && adjReqMipLevels != 0u) {
        const UINT lostMips = baseMipOffset - desc.mostDetailedMip;
        adjReqMipLevels = (adjReqMipLevels > lostMips) ? (adjReqMipLevels - lostMips) : 1u;
    }
    const UINT mipLevels = (adjReqMipLevels == UINT(-1) || adjReqMipLevels == 0u || adjReqMipLevels > remainingMips)
        ? remainingMips : adjReqMipLevels;
    const UINT planeSlice = srv_backing::StencilPlaneSlice(reconciledFmt);
    const float rawMinLod = srv_backing::SanitizeMinLod(desc.minLodClamp);
    const float minLod = (rawMinLod > static_cast<float>(baseMipOffset)) ? (rawMinLod - static_cast<float>(baseMipOffset)) : 0.0f;
    D3D12_SRV_DIMENSION dim = desc.viewDim;
    if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        dim = (dim == D3D12_SRV_DIMENSION_TEXTURE1DARRAY) ? dim : D3D12_SRV_DIMENSION_TEXTURE1D;
    } else if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        dim = D3D12_SRV_DIMENSION_TEXTURE3D;
    } else if (dim == D3D12_SRV_DIMENSION_UNKNOWN || dim == D3D12_SRV_DIMENSION_TEXTURE2DMS) {
        dim = D3D12_SRV_DIMENSION_TEXTURE2D;
    } else if (dim == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) {
        dim = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    } else if ((dim == D3D12_SRV_DIMENSION_TEXTURECUBE || dim == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) &&
               (nativeArray < 6u || nativeDesc.Width != nativeDesc.Height)) {
        dim = (nativeArray > 1u) ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
    }

    outSrvDesc.Format = reconciledFmt;
    outSrvDesc.ViewDimension = dim;
    outSrvDesc.Shader4ComponentMapping = srv_backing::SanitizeComponentMapping(desc.shader4ComponentMapping);
    UINT subsetFirst = 0u, subsetCount = 0u;
    const bool hasSubsetView = srv_backing::UnpackDeferredSubsetViewAlignment(
        desc.scarlettDesc.Alignment, subsetFirst, subsetCount);
    const auto resolveArraySliceRange = [&](UINT& outFirst, UINT& outSize) noexcept {
        outFirst = (hasSubsetView && subsetFirst < nativeArray) ? subsetFirst : 0u;
        const UINT maxSlices = nativeArray - outFirst;
        outSize = (hasSubsetView && subsetCount > 0u && subsetCount <= maxSlices) ? subsetCount : maxSlices;
    };
    switch (dim) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:   outSrvDesc.Texture1D = {mostDetailedMip, mipLevels, minLod}; break;
    case D3D12_SRV_DIMENSION_TEXTURE3D:   outSrvDesc.Texture3D = {mostDetailedMip, mipLevels, minLod}; break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE: outSrvDesc.TextureCube = {mostDetailedMip, mipLevels, minLod}; break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
        UINT firstSlice = 0u, arraySize = 0u;
        resolveArraySliceRange(firstSlice, arraySize);
        outSrvDesc.Texture1DArray = {mostDetailedMip, mipLevels, firstSlice, arraySize, minLod};
        break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
        UINT firstSlice = 0u, arraySize = 0u;
        resolveArraySliceRange(firstSlice, arraySize);
        outSrvDesc.Texture2DArray = {mostDetailedMip, mipLevels, firstSlice, arraySize, planeSlice, minLod};
        break;
    }
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
        const UINT firstFace = (hasSubsetView && subsetFirst + 6u <= nativeArray) ? subsetFirst : 0u;
        const UINT maxCubes = (nativeArray - firstFace) / 6u;
        const UINT numCubes = (hasSubsetView && subsetCount > 0u && subsetCount <= maxCubes)
            ? subsetCount : (std::max)(1u, maxCubes);
        outSrvDesc.TextureCubeArray = {mostDetailedMip, mipLevels, firstFace, numCubes, minLod};
        break;
    }
    default:
        outSrvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        outSrvDesc.Texture2D = {mostDetailedMip, mipLevels, planeSlice, minLod};
        break;
    }
    return true;
}

HRESULT ScarlettSrvBackingResolver::LookupDeferredUmaTexture(
    const DeferredUmaTextureDesc& desc, Microsoft::WRL::ComPtr<ID3D12Resource>& outResource) noexcept
{
    outResource.Reset();
    if (!device_ || liveUmaTextureBytes_.load(std::memory_order_acquire) == 0ull) return S_FALSE;
    srv_backing::PreparedDeferredUmaRequest req{};
    if (const HRESULT prepHr = srv_backing::PrepareDeferredUmaTextureRequest(
            this, desc, kMaxUmaTextureDimension, kMaxUmaTexture3DDimension,
            kMaxUmaTextureDepthOrArray, req); FAILED(prepHr)) return prepHr;
    if (srv_backing::UmaTextureShardedReadCache::Instance().Lookup(req.lookupKey, outResource) && outResource) {
        srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(outResource.Get());
        // A read-only probe must observe dirty writes the same way the
        // materialize path does; otherwise it short-circuits the caller's
        // allowCreate=false check with stale shared content. Detachment
        // reports via S_FALSE so the caller rebuilds with creation allowed.
        auto& xcrdapiTracker = srv_backing::XcrdapiDirtyRangeTracker::Instance();
        xcrdapiTracker.DrainThrottled();
        const UINT minLodMipReq = static_cast<UINT>(std::floor(
            (std::max)(0.0f, srv_backing::SanitizeMinLod(desc.minLodClamp))));
        const UINT clampedMostDetailedReq = (desc.mostDetailedMip < req.effectiveMips) ? desc.mostDetailedMip : 0u;
        const UINT minResidentMip = (std::min)(static_cast<UINT>(req.effectiveMips - 1u),
            (std::max)(desc.minResidentMip, (std::max)(clampedMostDetailedReq, minLodMipReq)));
        const srv_backing::UmaTextureLifecycleHelper::CoherencyRefreshContext refreshCtx{
            req.lookupKey, req.expectedDim, req.resWidth, req.resHeight, req.resDepthOrArray,
            req.effectiveMips, desc.createFmt, srv_backing::IsBlockCompressedFormat(desc.createFmt),
            minResidentMip, xcrdapiTracker.CurrentEpoch(), true, false};
        srv_backing::UmaTextureLifecycleHelper::RefreshCachedCoherency(*this, outResource, refreshCtx);
        if (outResource) return S_OK;
    }
    outResource.Reset();
    return S_FALSE;
}

HRESULT ScarlettSrvBackingResolver::MaterializeDeferredUmaTextureAndUpload(
    const DeferredUmaTextureDesc& desc, Microsoft::WRL::ComPtr<ID3D12Resource>& outResource) noexcept
try
{
    outResource.Reset();
    if (!device_) return E_NOTIMPL;
    if (srv_backing::PlacedUmaTextureHeapPool::Instance().IsDeviceRemoved(device_.Get())) return DXGI_ERROR_DEVICE_REMOVED;
    srv_backing::PreparedDeferredUmaRequest req{};
    if (const HRESULT prepHr = srv_backing::PrepareDeferredUmaTextureRequest(
            this, desc, kMaxUmaTextureDimension, kMaxUmaTexture3DDimension,
            kMaxUmaTextureDepthOrArray, req); FAILED(prepHr)) return prepHr;
    const auto key = srv_backing::UmaTextureLifecycleHelper::ToUmaTextureKey(req.lookupKey);
    if (desc.backingBytes > kMaxSingleUmaTextureBytes) return E_OUTOFMEMORY;
    const UINT minLodMipReq = static_cast<UINT>(std::floor((std::max)(0.0f, srv_backing::SanitizeMinLod(desc.minLodClamp))));
    const UINT clampedMostDetailedReq = (desc.mostDetailedMip < req.effectiveMips) ? desc.mostDetailedMip : 0u;
    const UINT minResidentMip = (std::min)(static_cast<UINT>(req.effectiveMips - 1u),
        (std::max)(desc.minResidentMip, (std::max)(clampedMostDetailedReq, minLodMipReq)));

    auto& xcrdapiTracker = srv_backing::XcrdapiDirtyRangeTracker::Instance();
    xcrdapiTracker.DrainThrottled();
    const uint64_t curXcrdapiEpoch = xcrdapiTracker.CurrentEpoch();
    const bool isBcCreateFmt = srv_backing::IsBlockCompressedFormat(desc.createFmt);
    const srv_backing::UmaTextureLifecycleHelper::CoherencyRefreshContext deferredCohCtx{
        req.lookupKey, req.expectedDim, req.resWidth, req.resHeight, req.resDepthOrArray,
        req.effectiveMips, desc.createFmt, isBcCreateFmt, minResidentMip, curXcrdapiEpoch, true, false};
    if (liveUmaTextureBytes_.load(std::memory_order_acquire) > 0ull &&
        srv_backing::UmaTextureShardedReadCache::Instance().Lookup(req.lookupKey, outResource) && outResource) {
        srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(outResource.Get());
        srv_backing::UmaTextureLifecycleHelper::RefreshCachedCoherency(*this, outResource, deferredCohCtx);
        if (outResource) return S_OK;
        // Shared binding was COW-detached for a dirty write; fall through to
        // creation so the requested VA resolves to freshly uploaded content.
    }

    HRESULT waitHr = E_FAIL;
    std::shared_ptr<srv_backing::UmaTextureInFlightTable::Entry> inFlightEntry;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (!srv_backing::UmaTextureInFlightTable::Instance().AcquireOrWait(req.lookupKey, waitHr, outResource, inFlightEntry)) {
            if (SUCCEEDED(waitHr) && outResource) {
                srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(outResource.Get());
                srv_backing::UmaTextureLifecycleHelper::RefreshCachedCoherency(*this, outResource, deferredCohCtx);
                if (outResource) return S_OK;
                // Detached by a dirty write: reacquire so creation below
                // resolves this VA to freshly uploaded content.
                continue;
            }
            outResource.Reset();
            return FAILED(waitHr) ? waitHr : E_FAIL;
        }
        break;
    }
    if (!inFlightEntry) {
        outResource.Reset();
        return HRESULT_FROM_WIN32(ERROR_RETRY);
    }

    HRESULT finalHr = E_FAIL;
    InFlightScopeGuard inFlightGuard{std::move(inFlightEntry), finalHr, outResource};
    UploadTextureFn customUploader = nullptr;
    void* customCtx = nullptr;
    bool touchedHit = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        touchedHit = srv_backing::UmaTextureLifecycleHelper::TryTouchCachedLocked(*this, key, outResource);
        customUploader = uploadTextureFn_;
        customCtx = uploadTextureCtx_;
    }
    if (touchedHit) {
        srv_backing::UmaTextureLifecycleHelper::RefreshCachedCoherency(*this, outResource, deferredCohCtx);
        if (outResource) {
            finalHr = S_OK;
            return finalHr;
        }
        // Detached after a dirty write; fall through to creation below.
    }

    ScarlettTextureLayout layout{};
    if (pc_compat::ComputeScarlettTextureLayout(req.resolvedScarlettDesc, layout) != S_OK) {
        finalHr = E_FAIL;
        return finalHr;
    }
    if (layout.totalSizeBytes > kMaxSingleUmaTextureBytes) {
        finalHr = E_OUTOFMEMORY;
        return finalHr;
    }
    UINT64 readableAddr = desc.titleAddr;
    bool isReservedStreaming = false;
    if (!srv_backing::ProbeInitialUmaResidencyWithAlias(
            desc.titleAddr, static_cast<size_t>(layout.MinResidentBytes()), readableAddr, isReservedStreaming)) {
        finalHr = HRESULT_FROM_WIN32(ERROR_NOACCESS);
        return finalHr;
    }
    const rdna2::Format defSrcFmtInfo = rdna2::describe(req.resolvedScarlettDesc.Format);
    const bool isPinned = srv_backing::ShouldPinUmaTextureFromEviction(
        desc.createFmt, req.resolvedScarlettDesc.Format, static_cast<UINT64>(layout.totalSizeBytes),
        req.resWidth, req.resHeight, req.resDepthOrArray,
        defSrcFmtInfo.bytes, defSrcFmtInfo.texels, isBcCreateFmt, req.expectedDim);
    const srv_backing::UmaTextureLifecycleHelper::NewTextureRequest newReq{
        key, req.lookupKey, req.resolvedScarlettDesc, layout, req.expectedDim, req.resWidth, req.resHeight,
        req.resDepthOrArray, req.effectiveMips, desc.createFmt, desc.viewFmt, desc.titleAddr, readableAddr, isReservedStreaming,
        isPinned, minResidentMip, curXcrdapiEpoch, false, customUploader, customCtx, nullptr, nullptr};
    finalHr = srv_backing::UmaTextureLifecycleHelper::CreateAndUploadNewTexture(*this, newReq, outResource);
    return finalHr;
}
catch (...) {
    outResource.Reset();
    return E_OUTOFMEMORY;
}

bool ScarlettSrvBackingResolver::ResolveUmaTextureByNative(
    ID3D12Resource* native, UmaTextureMeta& out) const noexcept
{
    out = {};
    if (!native || liveUmaTextureBytes_.load(std::memory_order_acquire) == 0ull) return false;
    constexpr size_t kTlMetaCacheSlots = 512u;
    struct TlMetaEntry { UINT64 ownerEpoch = 0ull, gen = 0ull; const ID3D12Resource* native = nullptr; UmaTextureMeta meta{}; };
    using TlMetaCacheArray = std::array<TlMetaEntry, kTlMetaCacheSlots>;
    static thread_local std::unique_ptr<TlMetaCacheArray> tlMetaCache;
    if (!tlMetaCache) [[unlikely]] tlMetaCache.reset(new (std::nothrow) TlMetaCacheArray{});
    const UINT64 curEpoch = umaTextureResolverEpoch_.load(std::memory_order_acquire);
    const UINT64 curGen = umaTextureMetaGeneration_.load(std::memory_order_acquire);
    UINT64 h = static_cast<UINT64>(reinterpret_cast<uintptr_t>(native));
    h = (h ^ (h >> 16u)) * 0x9E3779B185EBCA87ull;
    TlMetaEntry* const tlEntry = tlMetaCache ? &(*tlMetaCache)[static_cast<size_t>(h >> 32u) & (kTlMetaCacheSlots - 1u)] : nullptr;
    if (tlEntry && tlEntry->ownerEpoch == curEpoch && tlEntry->gen == curGen && tlEntry->native == native) {
        out = tlEntry->meta;
        return true;
    }
    if (srv_backing::UmaTextureMetaByNativeCache::Instance().Lookup(curEpoch, native, out)) {
        if (tlEntry) *tlEntry = {curEpoch, curGen, native, out};
        return true;
    }
    if (srv_backing::g_umaSidecarAttachFailures.load(std::memory_order_relaxed) == 0ull) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = umaTexturesByNative_.find(native);
    if (it == umaTexturesByNative_.end()) return false;
    out = it->second;
    if (tlEntry) {
        *tlEntry = {umaTextureResolverEpoch_.load(std::memory_order_acquire),
                    umaTextureMetaGeneration_.load(std::memory_order_acquire), native, out};
    }
    return true;
}

bool ScarlettSrvBackingResolver::ResolveUmaTextureByTitleVa(
    ID3D12Resource* native, UINT64 titleVa, UmaTextureMeta& out) const noexcept
{
    out = {};
    if (!native || titleVa == 0ull || liveUmaTextureBytes_.load(std::memory_order_acquire) == 0ull) return false;
    UmaTextureKey firstKey{};
    firstKey.address = titleVa;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto meta = umaTexturesByNative_.find(native);
    if (meta == umaTexturesByNative_.end()) return false;
    // Native metadata can name a different binding of shared content. Only
    // the resolver's live binding map proves the authored VA is still valid.
    for (auto it = umaTextures_.lower_bound(firstKey);
         it != umaTextures_.end() && it->first.address == titleVa; ++it) {
        if (it->second.resource.Get() == native) {
            out = meta->second;
            out.titleAddress = titleVa;
            return true;
        }
    }
    return false;
}

} // namespace pc_compat
