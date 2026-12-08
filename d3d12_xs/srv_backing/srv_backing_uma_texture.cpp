#include "../scarlett_srv_backing.h"

#include <memory>
#include <new>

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

inline void ApplySrvDescMinLodFloor(D3D12_SHADER_RESOURCE_VIEW_DESC& srvDesc, float minLodFloor) noexcept
{
    if (minLodFloor > 0.0f) VisitSrvDescMinLodClamp(srvDesc, [minLodFloor](float& v) noexcept { if (v < minLodFloor) v = minLodFloor; });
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

inline UINT64 ComputeColdTrimStepLimit(
    const std::shared_ptr<ScarlettVramBudget>& budget, UINT64 liveBytes, UINT64 targetBytes) noexcept
{
    const auto stats = budget ? budget->SnapshotStats() : ScarlettVramBudget::Stats{};
    const UINT64 referenceBudget = stats.dxgiLocalBudgetBytes > 0ull ? stats.dxgiLocalBudgetBytes : stats.targetL1Bytes;
    const UINT64 baseFloor = budget ? budget->ComputeSrvWorkingSetFloorBytes()
        : (stats.isUma ? ScarlettVramBudget::kUmaSrvMinCapBytes : ScarlettVramBudget::kDiscreteSrvMinCapBytes);
    const UINT64 otherLocalBytes = stats.dxgiLocalUsageBytes > stats.liveSrvTexL1Bytes
        ? stats.dxgiLocalUsageBytes - stats.liveSrvTexL1Bytes : 0ull;
    const UINT64 textureRoom = referenceBudget > otherLocalBytes ? referenceBudget - otherLocalBytes : 0ull;
    const UINT64 floor = referenceBudget > 0ull
        ? (std::min)(referenceBudget / 8ull, (std::max)(baseFloor, textureRoom))
        : (budget ? baseFloor : 0ull);
    const UINT64 keepBytes = (std::max)(targetBytes, floor);
    const UINT64 eligibleBytes = liveBytes > keepBytes ? liveBytes - keepBytes : 0ull;
    return (std::min)(eligibleBytes, ScarlettVramBudget::kColdTrimHighPressureStepBytes);
}

// Uploads mips [startMip .. endMipExclusive) across all slices of an in-place Reserved Resource.
inline HRESULT UploadReservedTextureMipRange(
    ScarlettSrvBackingResolver::UploadTextureFn upFn, void* upCtx,
    const D3D12_RESOURCE_DESC& fullDesc, const ScarlettTextureLayout& fullLayout,
    ID3D12Resource& dstTex, UINT startMip, UINT endMipExclusive,
    UINT64 srcBaseVa, bool skipZero) noexcept
{
    if (upFn != &ScarlettUmaUploader::UploadTextureCallback || upCtx == nullptr) return E_NOTIMPL;
    auto* uploader = static_cast<ScarlettUmaUploader*>(upCtx);
    const UINT mipLevels = fullLayout.mipLevels;
    const UINT slices = fullLayout.volume ? 1u : fullLayout.slices;
    if (mipLevels == 0u || slices == 0u || startMip >= endMipExclusive || endMipExclusive > mipLevels) return E_INVALIDARG;
    const void* srcPtr = reinterpret_cast<const void*>(static_cast<UINT_PTR>(srcBaseVa));
    if (startMip == 0u && endMipExclusive == mipLevels) {
        return uploader->UploadTextureNow(dstTex, fullDesc, srcPtr, D3D12_RESOURCE_STATE_COMMON,
                                          skipZero, &fullLayout, 0u, UINT_MAX);
    }
    const UINT mipCount = endMipExclusive - startMip;
    bool anyUploaded = false;
    for (UINT s = 0u; s < slices; ++s) {
        const HRESULT hr = uploader->UploadTextureNow(dstTex, fullDesc, srcPtr, D3D12_RESOURCE_STATE_COMMON,
                                                      skipZero, &fullLayout, s * mipLevels + startMip, mipCount);
        if (FAILED(hr)) return hr;
        if (hr == S_OK) anyUploaded = true;
    }
    return anyUploaded ? S_OK : S_FALSE;
}

inline HRESULT UploadUmaTextureAtBaseMip(
    ID3D12Device& device, ScarlettSrvBackingResolver::UploadTextureFn upFn, void* upCtx,
    const D3D12_RESOURCE_DESC& fullDesc, const ScarlettTextureLayout& fullLayout,
    ID3D12Resource& dstTex, UINT allocBaseMip, UINT64 srcBaseVa, bool skipZero) noexcept
{
    if (srv_backing::UmaReservedTilePool::Instance().IsReservedTexture(&dstTex)) {
        return UploadReservedTextureMipRange(upFn, upCtx, fullDesc, fullLayout, dstTex,
                                             allocBaseMip, fullLayout.mipLevels, srcBaseVa, skipZero);
    }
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
        if (!it->second.pinned && it->second.lruIt != self.umaTextureLru_.begin()) {
            self.umaTextureLru_.splice(self.umaTextureLru_.begin(), self.umaTextureLru_, it->second.lruIt);
        }
        UmaTextureRecencyTracker::Instance().NoteTouched(it->second.resource.Get());
        outTex = it->second.resource;
        return true;
    }

    static void EraseAuxCachesOnEvictLocked(
        ScarlettSrvBackingResolver& self, const ScarlettSrvBackingResolver::UmaTextureKey& victimKey,
        ID3D12Resource* victimRes) noexcept
    {
        UmaTextureShardedReadCache::Instance().EraseIfMatch(MakeLookupKey(&self, victimKey), victimRes);
        UmaTextureMetaByNativeCache::Instance().EraseIfMatch(
            self.umaTextureResolverEpoch_.load(std::memory_order_relaxed), victimRes);
        UmaTextureCoherencyCache::Instance().Erase(victimRes);
        UmaStreamingRecheckRegistry::Instance().EraseByResource(victimRes);
        uma_upload::NotifySubresourceDedupInvalidated(victimRes);
        self.umaTexturesByNative_.erase(victimRes);
        self.umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
        self.umaTextureEvictions_.fetch_add(1u, std::memory_order_relaxed);
    }

    static void CompleteFreedResourcesAccounting(
        ID3D12Device* device, const std::shared_ptr<ScarlettVramBudget>& budget,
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

    static std::shared_ptr<ScarlettVramBudget> SnapshotBudget(ScarlettSrvBackingResolver& self) noexcept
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
        bool inPlaceUpgraded = false;
        bool uploadedOk = false;
        bool skippedZeroFineMips = false;
        UINT64 distinctAliasVa = 0ull;
        Microsoft::WRL::ComPtr<ID3D12Resource> upgradedTex;
    };

    static ClampedUpgradeOutcome TryUpgradeClampedTexture(
        ScarlettSrvBackingResolver& self, const ClampedUpgradeRequest& req) noexcept
    {
        ClampedUpgradeOutcome out{};
        if (!self.device_ || !req.oldResource || req.newBaseMip >= req.cohEntry.allocatedBaseMip) return out;
        // Never lower the base mip into newly-committed or pre-committed all-zero
        // fine mips [newBaseMip .. allocatedBaseMip) before async I/O populates them
        // (even when the coarse tail already has data while !cohEntry.uploaded).
        if (!HasNonZeroBytesInMipRange(req.fullLayout, req.newResolvedVa, req.newBaseMip, req.cohEntry.allocatedBaseMip)) {
            out.skippedZeroFineMips = true;
            return out;
        }
        auto makeUpgradedCoh = [&](bool uploaded) noexcept {
            UmaTextureCoherencyEntry c = req.cohEntry;
            c.allocatedBaseMip = req.newBaseMip;
            c.minUploadedMip = req.newBaseMip;
            c.uploaded = uploaded;
            c.hasDigest = false;
            c.lastCheckedFrame = req.curFrame;
            c.xcrdapiWriteEpoch = req.curXcrdapiEpoch;
            c.lastCheckedXmemGen = req.curXmemGen;
            c.wantedBaseMip = req.targetBaseMip;
            c.heldBytes = req.newHeldBytes;
            return c;
        };

        // Fast in-place D3D12 Reserved Resource upgrade: map newly streamed top mips,
        // upload only the new mips, and lower ResourceMinLODClamp in place.
        if (UmaReservedTilePool::Instance().IsReservedTexture(req.oldResource)) {
            UINT oldMappedBase = 0u;
            UINT64 addedVramBytes = 0ull;
            bool needsUpload = false;
            HRESULT mapHr = UmaReservedTilePool::Instance().MapMipsForUpgrade(
                req.oldResource, req.newBaseMip, oldMappedBase, addedVramBytes, needsUpload);
            if (mapHr == S_FALSE && req.newBaseMip < req.cohEntry.allocatedBaseMip) {
                oldMappedBase = req.cohEntry.allocatedBaseMip;
                addedVramBytes = 0ull;
                needsUpload = true;
                mapHr = S_OK;
            }
            if (mapHr == S_OK) {
                const UINT prevLodBase = (std::max)(oldMappedBase, req.cohEntry.allocatedBaseMip);
                HRESULT upHr = S_OK;
                bool upHasZeroSubres = false;
                if (needsUpload) {
                    auto upFn = req.upFn;
                    void* upCtx = req.upCtx;
                    if (!upFn) SnapshotUploader(self, upFn, upCtx);
                    const UINT uploadEndMip = req.cohEntry.uploaded ? prevLodBase : req.effectiveMips;
                    const bool isProdUp =
                        (upFn == &ScarlettUmaUploader::UploadTextureCallback && upCtx != nullptr);
                    const DXGI_FORMAT upNeutralSemFmt = ResolveNeutralGraySemanticHint(
                        req.cohEntry.neutralHintFmt, req.cohEntry.resolvedScarlettDesc.Format);
                    const bool canSeedUpNeutral =
                        (ResolveNeutralGrayCopyFormat(req.createFmt, upNeutralSemFmt) != DXGI_FORMAT_UNKNOWN);
                    upHasZeroSubres =
                        isProdUp && canSeedUpNeutral &&
                        (req.fullLayout.slices > 1u || uploadEndMip > req.newBaseMip + 1u) &&
                        HasAnyZeroOrUnreadableMipOrSlice(
                            req.fullLayout, req.newResolvedVa, req.newBaseMip, uploadEndMip);
                    if (upHasZeroSubres) {
                        const D3D12_RESOURCE_DESC resNativeDesc = req.oldResource->GetDesc();
                        (void)UploadNeutralGrayTextureMips(
                            &self, self.device_.Get(), req.oldResource, resNativeDesc,
                            req.newBaseMip, uploadEndMip - req.newBaseMip,
                            /*waitReservedTilePool=*/true, upNeutralSemFmt);
                        WaitForNeutralGrayIdle(self.device_.Get());
                        UINT sparseMinMip = UINT_MAX;
                        bool sparseUploadedAny = false;
                        upHr = UploadNonZeroSubresourcesOnly(
                            *static_cast<ScarlettUmaUploader*>(upCtx), *req.oldResource,
                            req.cohEntry.resolvedScarlettDesc, req.fullLayout, req.newResolvedVa,
                            req.newBaseMip, uploadEndMip, sparseMinMip, sparseUploadedAny);
                        if (SUCCEEDED(upHr)) {
                            upHr = sparseUploadedAny ? S_OK : S_FALSE;
                        }
                    } else {
                        upHr = UploadReservedTextureMipRange(
                            upFn, upCtx, req.cohEntry.resolvedScarlettDesc, req.fullLayout,
                            *req.oldResource, req.newBaseMip, uploadEndMip,
                            req.newResolvedVa, !req.cohEntry.uploaded);
                    }
                }
                const bool lodReadyToCommit = !needsUpload || (upHr == S_OK);
                if (SUCCEEDED(upHr) && lodReadyToCommit) {
                    UmaReservedTilePool::Instance().CommitUpgradedLod(req.oldResource, prevLodBase, req.newBaseMip);
                    std::shared_ptr<ScarlettVramBudget> upBudget;
                    const auto key = ToUmaTextureKey(req.lookupKey);
                    const UINT64 resolverEpoch = self.umaTextureResolverEpoch_.load(std::memory_order_acquire);
                    {
                        std::lock_guard<std::mutex> lock(self.mutex_);
                        upBudget = self.vramBudget_;
                        if (const auto it = self.umaTextures_.find(key);
                            it != self.umaTextures_.end() && it->second.resource.Get() == req.oldResource) {
                            it->second.bytes += addedVramBytes;
                            self.umaTextureBytes_ += addedVramBytes;
                            if (it->second.pinned) self.pinnedUmaTextureBytes_ += addedVramBytes;
                            const auto upMeta = MakeUmaTextureMeta(
                                req.cohEntry.titleAddr, static_cast<UINT64>(req.fullLayout.totalSizeBytes),
                                req.newHeldBytes, req.newBaseMip, req.cohEntry.resolvedScarlettDesc);
                            self.umaTexturesByNative_[req.oldResource] = upMeta;
                            UmaTextureMetaByNativeCache::Instance().Insert(resolverEpoch, req.oldResource, upMeta);
                            self.liveUmaTextureBytes_.store(self.umaTextureBytes_, std::memory_order_release);
                            self.umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
                        }
                    }
                    if (upBudget && needsUpload && addedVramBytes > 0ull) upBudget->RecordSrvTextureAlloc(addedVramBytes);
                    const UmaTextureCoherencyEntry newCoh =
                        makeUpgradedCoh(!upHasZeroSubres && (upHr == S_OK || req.cohEntry.uploaded));
                    UmaTextureCoherencyCache::Instance().Upsert(req.oldResource, newCoh);
                    UmaTextureRecencyTracker::Instance().NoteTouched(req.oldResource);
                    if ((req.newBaseMip > req.targetBaseMip) || !newCoh.uploaded) {
                        UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                            MakeStreamingRecheckEntry(&self, req.oldResource, req.cohEntry.titleAddr,
                                req.cohEntry.totalBytes, req.lookupKey, req.targetBaseMip, req.newBaseMip,
                                req.curXcrdapiEpoch, req.curXmemGen, req.nowMs,
                                req.isBcCreateFmt, req.newHeldBytes, false, req.curFrame));
                    } else {
                        UmaStreamingRecheckRegistry::Instance().EraseByResource(req.oldResource);
                    }
                    out.inPlaceUpgraded = true;
                    out.uploadedOk = (upHr == S_OK || !needsUpload);
                    out.upgradedTex = req.oldResource;
                } else if (SUCCEEDED(upHr)) {
                    // Upload returned S_FALSE (all-zero pages): preserve current ResourceMinLODClamp
                    // so GPU never samples unuploaded zero tiles, and seed the newly mapped heap
                    // tiles with neutral mid-gray so Load()/Gather() never read (0,0,0,0).
                    if (needsUpload && req.newBaseMip < prevLodBase) {
                        const DXGI_FORMAT seedSemFmt = ResolveNeutralGraySemanticHint(
                            req.cohEntry.neutralHintFmt, req.cohEntry.resolvedScarlettDesc.Format);
                        const D3D12_RESOURCE_DESC resNativeDesc = req.oldResource->GetDesc();
                        (void)UploadNeutralGrayTextureMips(
                            &self, self.device_.Get(), req.oldResource, resNativeDesc,
                            req.newBaseMip, prevLodBase - req.newBaseMip,
                            /*waitReservedTilePool=*/true, seedSemFmt);
                    }
                    if (addedVramBytes > 0ull) {
                        std::shared_ptr<ScarlettVramBudget> upBudget;
                        const auto key = ToUmaTextureKey(req.lookupKey);
                        {
                            std::lock_guard<std::mutex> lock(self.mutex_);
                            upBudget = self.vramBudget_;
                            if (const auto it = self.umaTextures_.find(key);
                                it != self.umaTextures_.end() && it->second.resource.Get() == req.oldResource) {
                                it->second.bytes += addedVramBytes;
                                self.umaTextureBytes_ += addedVramBytes;
                                if (it->second.pinned) self.pinnedUmaTextureBytes_ += addedVramBytes;
                                self.liveUmaTextureBytes_.store(self.umaTextureBytes_, std::memory_order_release);
                            }
                        }
                        if (upBudget) upBudget->RecordSrvTextureAlloc(addedVramBytes);
                        UmaTextureRecencyTracker::Instance().NoteTouched(req.oldResource);
                    }
                    out.skippedZeroFineMips = true;
                }
                if (addedVramBytes > 0ull) {
                    const auto upCapBudget = SnapshotBudget(self);
                    UINT64 upMaxTexBytes = self.maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
                    if (upCapBudget) {
                        const UINT64 dynamicCap = upCapBudget->ComputeDynamicSrvTextureCapBytes(false);
                        if (dynamicCap >= ScarlettSrvBackingResolver::kMaxSingleUmaTextureBytes &&
                            dynamicCap != upMaxTexBytes) {
                            self.SetMaxUmaTextureBytes(dynamicCap);
                            upMaxTexBytes = dynamicCap;
                        }
                    }
                    EnforceHardSrvTextureCeiling(self, upCapBudget, 1ull, upMaxTexBytes);
                }
            }
            return out;
        }

        const D3D12_RESOURCE_DESC fullNativeDesc = MakeUmaNativeTextureDesc(
            req.expectedDim, req.resWidth, req.resHeight, req.resDepthOrArray, req.effectiveMips, req.createFmt);
        const D3D12_RESOURCE_DESC upgradedDesc = MakeMipClampedScarlettDesc(fullNativeDesc, req.newBaseMip);
        const D3D12_RESOURCE_ALLOCATION_INFO upAllocInfo = self.device_->GetResourceAllocationInfo(0u, 1u, &upgradedDesc);
        if (upAllocInfo.SizeInBytes == UINT64_MAX || upAllocInfo.SizeInBytes == 0ull) return out;
        UINT64 upVramBytes = upAllocInfo.SizeInBytes;
        const auto upCapBudget = SnapshotBudget(self);
        UINT64 upMaxTexBytes = self.maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
        if (upCapBudget) {
            const UINT64 dynamicCap = upCapBudget->ComputeDynamicSrvTextureCapBytes(false);
            if (dynamicCap >= ScarlettSrvBackingResolver::kMaxSingleUmaTextureBytes && dynamicCap != upMaxTexBytes) {
                self.SetMaxUmaTextureBytes(dynamicCap);
                upMaxTexBytes = dynamicCap;
            }
        }
        if (req.checkMaxTotalBudget &&
            (upVramBytes > ScarlettSrvBackingResolver::kMaxSingleUmaTextureBytes ||
             upVramBytes > upMaxTexBytes)) {
            return out;
        }
        EnforceHardSrvTextureCeiling(self, upCapBudget, upVramBytes, upMaxTexBytes);

        Microsoft::WRL::ComPtr<ID3D12Resource> upgradedTex;
        bool upNeedsZeroClear = false, upFromDeadPool = false;
        UINT64 revivedDeadBytes = 0ull;
        if (DeferredTextureReclaimPool::Instance().TryReviveByNativeDesc(
                &self, self.device_.Get(), upgradedDesc, upgradedTex, revivedDeadBytes) && upgradedTex) {
            uma_upload::NotifySubresourceDedupInvalidated(upgradedTex.Get());
            upNeedsZeroClear = true;
            upFromDeadPool = true;
            if (revivedDeadBytes > 0ull) upVramBytes = revivedDeadBytes;
        } else {
            UINT64 placedBytes = 0ull;
            (void)self.CreateUmaTextureWithOomRetry(
                upgradedDesc, upgradedTex, &upAllocInfo, false, &upNeedsZeroClear,
                req.cohEntry.isPinned, &placedBytes);
            if (placedBytes > 0ull) upVramBytes = placedBytes;
        }
        if (!upgradedTex) return out;

        auto upFn = req.upFn;
        void* upCtx = req.upCtx;
        if (!upFn) SnapshotUploader(self, upFn, upCtx);
        const bool isProdUp =
            (upFn == &ScarlettUmaUploader::UploadTextureCallback && upCtx != nullptr);
        const DXGI_FORMAT upNeutralSemFmt = ResolveNeutralGraySemanticHint(
            req.cohEntry.neutralHintFmt, req.cohEntry.resolvedScarlettDesc.Format);
        const bool canSeedUpNeutral =
            (ResolveNeutralGrayCopyFormat(upgradedDesc.Format, upNeutralSemFmt) != DXGI_FORMAT_UNKNOWN);
        const bool upHasZeroSubres =
            isProdUp && canSeedUpNeutral &&
            (req.fullLayout.slices > 1u || req.fullLayout.mipLevels > req.newBaseMip + 1u) &&
            HasAnyZeroOrUnreadableMipOrSlice(
                req.fullLayout, req.newResolvedVa, req.newBaseMip, req.fullLayout.mipLevels);
        HRESULT upHr = E_FAIL;
        if (upHasZeroSubres) {
            (void)UploadNeutralGrayTextureMips(
                &self, self.device_.Get(), upgradedTex.Get(), upgradedDesc,
                0u, upgradedDesc.MipLevels, /*waitReservedTilePool=*/false, upNeutralSemFmt);
            WaitForNeutralGrayIdle(self.device_.Get());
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
            if (SUCCEEDED(upHr)) {
                upHr = sparseUploadedAny ? S_OK : S_FALSE;
            }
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

        if (upHr == S_OK) {
            const UINT64 resolverEpoch = self.umaTextureResolverEpoch_.load(std::memory_order_acquire);
            const bool sidecarOk = AttachUmaSidecarHook(upgradedTex.Get(), req.lookupKey, resolverEpoch);
            Microsoft::WRL::ComPtr<ID3D12Resource> displacedOld;
            UINT64 oldVramBytes = 0ull, deadCapBytes = 0ull;
            ScarlettSrvBackingResolver::TextureEvictionFn evictFn = nullptr;
            void* evictCtx = nullptr;
            std::shared_ptr<ScarlettVramBudget> upBudget;
            const auto key = ToUmaTextureKey(req.lookupKey);
            {
                std::lock_guard<std::mutex> lock(self.mutex_);
                evictFn = self.textureEvictionFn_;
                evictCtx = self.textureEvictionCtx_;
                upBudget = self.vramBudget_;
                deadCapBytes = DeferredTextureReclaimPool::ComputeCapBytesForSrvBudget(
                    self.maxTotalUmaTextureBytes_.load(std::memory_order_relaxed));
                if (const auto it = self.umaTextures_.find(key);
                    it != self.umaTextures_.end() && it->second.resource.Get() == req.oldResource) {
                    oldVramBytes = it->second.bytes;
                    displacedOld = std::move(it->second.resource);
                    it->second.resource = upgradedTex;
                    it->second.bytes = upVramBytes;
                    self.umaTextureBytes_ = (self.umaTextureBytes_ >= oldVramBytes)
                        ? (self.umaTextureBytes_ - oldVramBytes + upVramBytes) : upVramBytes;
                    if (it->second.pinned) {
                        self.pinnedUmaTextureBytes_ = (self.pinnedUmaTextureBytes_ >= oldVramBytes)
                            ? (self.pinnedUmaTextureBytes_ - oldVramBytes + upVramBytes) : upVramBytes;
                    }
                    const auto upMeta = MakeUmaTextureMeta(
                        req.cohEntry.titleAddr, static_cast<UINT64>(req.fullLayout.totalSizeBytes),
                        req.newHeldBytes, req.newBaseMip, req.cohEntry.resolvedScarlettDesc);
                    self.umaTexturesByNative_.erase(req.oldResource);
                    try { self.umaTexturesByNative_[upgradedTex.Get()] = upMeta; } catch (...) {}
                    if (sidecarOk) {
                        UmaTextureShardedReadCache::Instance().Insert(req.lookupKey, upgradedTex.Get());
                        UmaTextureMetaByNativeCache::Instance().EraseIfMatch(resolverEpoch, req.oldResource);
                        UmaTextureMetaByNativeCache::Instance().Insert(resolverEpoch, upgradedTex.Get(), upMeta);
                    }
                    UmaTextureCoherencyCache::Instance().Erase(req.oldResource);
                    self.liveUmaTextureBytes_.store(self.umaTextureBytes_, std::memory_order_release);
                    self.umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
                    out.swapped = true;
                }
            }
            if (out.swapped) {
                UmaStreamingRecheckRegistry::Instance().EraseByResource(req.oldResource);
                UmaTextureCoherencyCache::Instance().Upsert(
                    upgradedTex.Get(), makeUpgradedCoh(!upHasZeroSubres && (upHr == S_OK)));
                UmaTextureRecencyTracker::Instance().NoteTouched(upgradedTex.Get());
                const UINT64 aliasVa = TranslateScarlettUmaAliasCached(req.cohEntry.titleAddr);
                out.distinctAliasVa = (aliasVa != 0ull && aliasVa != req.cohEntry.titleAddr) ? aliasVa : 0ull;
                const bool stillNeedsUpgrade =
                    (req.newBaseMip > req.targetBaseMip) || (upHr != S_OK) || upHasZeroSubres;
                if (stillNeedsUpgrade || IsStreamingCandidateTexture(req.fullLayout, req.cohEntry.totalBytes)) {
                    UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                        MakeStreamingRecheckEntry(&self, upgradedTex.Get(), req.cohEntry.titleAddr,
                            req.cohEntry.totalBytes, req.lookupKey, req.targetBaseMip, req.newBaseMip,
                            req.curXcrdapiEpoch, req.curXmemGen, req.nowMs,
                            req.isBcCreateFmt, req.newHeldBytes, !stillNeedsUpgrade,
                            req.curFrame, out.distinctAliasVa));
                }
                if (evictFn && displacedOld) evictFn(evictCtx, displacedOld.Get());
                std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedDead;
                UINT64 droppedDeadBytes = 0ull;
                if (displacedOld) {
                    uma_upload::NotifySubresourceDedupInvalidated(displacedOld.Get());
                    DeferredTextureReclaimPool::DeadTextureEntry dead{};
                    dead.owner = &self;
                    dead.device = self.device_.Get();
                    dead.lookupKey = req.lookupKey;
                    dead.nativeDesc = displacedOld->GetDesc();
                    dead.allocatedBaseMip = req.cohEntry.allocatedBaseMip;
                    dead.vramBytes = oldVramBytes;
                    dead.resource = std::move(displacedOld);
                    dead.coherency = req.cohEntry;
                    DeferredTextureReclaimPool::Instance().PushDead(
                        std::move(dead), deadCapBytes, droppedDead, droppedDeadBytes);
                }
                droppedDead.clear();
                if (upBudget) {
                    if (!upFromDeadPool && upVramBytes > 0ull) upBudget->RecordSrvTextureAlloc(upVramBytes);
                    if (droppedDeadBytes > 0ull) upBudget->RecordSrvTextureFree(droppedDeadBytes);
                }
                out.uploadedOk = (upHr == S_OK);
                out.upgradedTex = std::move(upgradedTex);
                return out;
            }
        }
        if (upFromDeadPool && upVramBytes > 0ull) {
            auto relBudget = SnapshotBudget(self);
            upgradedTex.Reset();
            if (relBudget && revivedDeadBytes > 0ull) relBudget->RecordSrvTextureFree(revivedDeadBytes);
        }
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
            const bool xcrdapiDirty = IsUmaRangeXcrdapiDirty(
                xcrdapiTracker, cohEntry.titleAddr, xcrdapiProbeBytes, cohEntry.xcrdapiWriteEpoch);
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
            const bool isReservedTex = UmaReservedTilePool::Instance().IsReservedTexture(cachedTex);
            bool allCommittedZero = false;
            if (newAnyMapped && newBaseMip < cohEntry.allocatedBaseMip) {
                UINT nonZeroBase = newBaseMip;
                UINT64 nonZeroHeldBytes = newHeldBytes;
                if (FindFirstNonZeroCommittedBaseMip(
                        fullLayout, ctx.expectedDim, ctx.resWidth, ctx.resHeight, ctx.isBcCreateFmt,
                        newResolvedVa, newBaseMip, nonZeroBase, &nonZeroHeldBytes,
                        /*alignBaseMipForClamp=*/!isReservedTex)) {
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
            if (newAnyMapped && newBaseMip < cohEntry.allocatedBaseMip) {
                if (cohEntry.uploaded && isReservedTex) {
                    if (auto b = SnapshotBudget(self); b && b->IsSrvCacheUnderPressure()) {
                        UmaTextureCoherencyCache::Instance().NoteCheckedFrame(
                            cachedTex, curCohFrame, ctx.curXcrdapiEpoch, curXmemGen);
                        return;
                    }
                }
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
                if (upOut.inPlaceUpgraded) {
                    if (upOut.uploadedOk) g_umaInlineMipUpgradesOk.fetch_add(1ull, std::memory_order_relaxed);
                    return;
                }
                if (upOut.swapped) {
                    UmaStreamingRecheckRegistry::Instance().EnqueuePendingRebindVa(&self, cohEntry.titleAddr, upOut.distinctAliasVa);
                    if (upOut.uploadedOk) g_umaInlineMipUpgradesOk.fetch_add(1ull, std::memory_order_relaxed);
                    cachedTexRef = std::move(upOut.upgradedTex);
                }
                return;
            }
            if (newAnyMapped && !allCommittedZero && (xcrdapiDirty || !cohEntry.uploaded)) {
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
                        if (isReservedTex || cohEntry.allocatedBaseMip == 0u) {
                            reupHr = UploadNonZeroSubresourcesOnly(
                                *static_cast<ScarlettUmaUploader*>(upCtx), *cachedTex, cohEntry.resolvedScarlettDesc,
                                fullLayout, newResolvedVa, cohEntry.allocatedBaseMip, fullLayout.mipLevels,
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
        if (ctx.isEagerPath && ctx.minResidentMip != 0u && cohEntry.minUploadedMip <= ctx.minResidentMip) return;
        auto& xcrdapiTracker = XcrdapiDirtyRangeTracker::Instance();
        if (ctx.isEagerPath) xcrdapiTracker.DrainThrottled();
        const bool xcrdapiDirty = IsUmaRangeXcrdapiDirty(
            xcrdapiTracker, cohEntry.titleAddr, cohEntry.totalBytes, cohEntry.xcrdapiWriteEpoch);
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
        UINT64 probeVa = 0ull;
        bool readable = false;
        ResolveUmaProbeAddressWithAlias(cohEntry.titleAddr, static_cast<size_t>(cohEntry.totalBytes), probeVa, readable);
        const bool fullDigest = ShouldUseFullUmaTextureDigest(
            cohEntry.totalBytes, cohEntry.resolvedScarlettDesc.Format, cohEntry.isPinned, cohEntry.uploaded);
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

    static bool ShouldSkipZeroEvictHardCeilingSpin(
        const ScarlettSrvBackingResolver& self,
        const std::shared_ptr<ScarlettVramBudget>& capBudget) noexcept
    {
        if (!capBudget) {
            return false;
        }
        const UINT64 lastZeroFrame = self.lastZeroHardPhase01Frame_.load(std::memory_order_acquire);
        if (lastZeroFrame == UINT64_MAX) {
            return false;
        }
        const UINT64 curFrame = UmaTextureRecencyTracker::Instance().CurrentFrame();
        const ULONGLONG nowMs = ::GetTickCount64();
        const ULONGLONG lastZeroMs = self.lastZeroHardPhase01Ms_.load(std::memory_order_relaxed);
        const bool withinCooldown =
            (curFrame < lastZeroFrame + 4ull) &&
            (nowMs >= lastZeroMs && (nowMs - lastZeroMs) < 500ull);
        if (!withinCooldown) {
            return false;
        }
        const auto snap = capBudget->SnapshotStats();
        const UINT64 refBudget = (snap.dxgiLocalBudgetBytes > 0ull)
            ? snap.dxgiLocalBudgetBytes : snap.targetL1Bytes;
        const UINT64 refUsage = (snap.dxgiLocalBudgetBytes > 0ull)
            ? snap.dxgiLocalUsageBytes
            : (snap.liveUmaL1Bytes + snap.liveSrvTexL1Bytes + snap.liveInternalL1Bytes + snap.liveHwRtL1Bytes);
        return refBudget > 0ull &&
               refUsage * 100ull < refBudget * ScarlettVramBudget::kDxgiCriticalPressurePercent;
    }

    static void EnforceHardSrvTextureCeiling(
        ScarlettSrvBackingResolver& self,
        const std::shared_ptr<ScarlettVramBudget>& capBudget,
        UINT64 incomingBytes,
        UINT64 effectiveMaxTexBytes) noexcept
    {
        if (effectiveMaxTexBytes < ScarlettSrvBackingResolver::kMaxSingleUmaTextureBytes || incomingBytes == 0ull) {
            return;
        }
        const auto queryTotalSrv = [&]() noexcept -> UINT64 {
            const UINT64 liveMap = self.liveUmaTextureBytes_.load(std::memory_order_relaxed);
            const UINT64 budgetSrv = capBudget ? capBudget->LiveSrvTextureBytes() : 0ull;
            const UINT64 pendingDemote = UmaReservedTilePool::Instance().PendingDemoteBytes();
            const UINT64 effectiveBudgetSrv = (budgetSrv > pendingDemote) ? (budgetSrv - pendingDemote) : 0ull;
            return (std::max)(liveMap, effectiveBudgetSrv);
        };
        if (queryTotalSrv() + incomingBytes <= effectiveMaxTexBytes) {
            return;
        }
        if (ShouldSkipZeroEvictHardCeilingSpin(self, capBudget)) {
            return;
        }
        // Drain dead reclaim pool and retired resources before evicting any live texture.
        (void)self.DrainRetiredResources();
        const UINT64 liveAfterDrain = self.liveUmaTextureBytes_.load(std::memory_order_relaxed);
        const UINT64 totalAfterDrain = queryTotalSrv();
        if (totalAfterDrain + incomingBytes <= effectiveMaxTexBytes) {
            return;
        }
        const UINT64 hysteresisCap = ScarlettVramBudget::ComputeReclaimTrimTargetBytes(effectiveMaxTexBytes);
        const UINT64 targetTotal = (hysteresisCap > incomingBytes) ? (hysteresisCap - incomingBytes) : 1ull;
        const UINT64 excess = (totalAfterDrain > targetTotal) ? (totalAfterDrain - targetTotal) : incomingBytes;
        const UINT64 trimTarget = (liveAfterDrain > excess) ? (liveAfterDrain - excess) : 1ull;
        if (self.TrimUmaTexturesTo(trimTarget, /*hardCeiling=*/true) > 0ull) {
            (void)self.DrainRetiredResources();
        }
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
        bool allowDeadPoolRevive = false;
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
                    UINT clampedBase = nonZeroBase;
                    while (clampedBase > allocatedBaseMip &&
                           !IsValidBaseMipForFormat(req.expectedDim, req.resWidth, req.resHeight, clampedBase, isBcCreateFmt)) {
                        --clampedBase;
                    }
                    if (clampedBase > allocatedBaseMip) {
                        allocatedBaseMip = clampedBase;
                        heldBytes = ComputeHeldBytesForBaseMip(req.layout, clampedBase);
                    }
                }
            } else {
                allCommittedMipsZero = true;
            }
        }

        if (req.allowDeadPoolRevive) {
            Microsoft::WRL::ComPtr<ID3D12Resource> revivedTex;
            UINT64 revivedVramBytes = 0ull;
            UINT revivedBaseMip = 0u;
            UmaTextureCoherencyEntry revivedCoh{};
            if (DeferredTextureReclaimPool::Instance().TryReviveExact(
                    &self, req.lookupKey, allocatedBaseMip, revivedTex, revivedVramBytes,
                    revivedBaseMip, revivedCoh) && revivedTex) {
                const UINT64 revivedHeldBytes = ComputeHeldBytesForBaseMip(req.layout, revivedBaseMip);
                self.InsertOrReuseUmaTexture(req.key, std::move(revivedTex), revivedVramBytes, req.isPinned,
                    MakeUmaTextureMeta(req.titleAddr, static_cast<UINT64>(req.layout.totalSizeBytes),
                                       revivedHeldBytes, revivedBaseMip, req.resolvedScarlettDesc), outTex);
                if (outTex) {
                    if (auto revBudget = SnapshotBudget(self); revBudget && revivedVramBytes > 0ull) {
                        revBudget->RecordSrvTextureFree(revivedVramBytes);
                    }
                    revivedCoh.allocatedBaseMip = revivedBaseMip;
                    revivedCoh.wantedBaseMip = (std::min)(revivedCoh.wantedBaseMip, req.minResidentMip);
                    revivedCoh.heldBytes = revivedHeldBytes;
                    UmaTextureCoherencyCache::Instance().Upsert(outTex.Get(), revivedCoh);
                    const CoherencyRefreshContext cohCtx{
                        req.lookupKey, req.expectedDim, req.resWidth, req.resHeight, req.resDepthOrArray,
                        req.effectiveMips, req.createFmt, isBcCreateFmt, req.minResidentMip,
                        req.curXcrdapiEpoch, true, false};
                    RefreshCachedCoherency(self, outTex, cohCtx);
                    UmaTextureCoherencyEntry postReviveCoh{};
                    if (UmaTextureCoherencyCache::Instance().Lookup(outTex.Get(), postReviveCoh) &&
                        (postReviveCoh.allocatedBaseMip > req.minResidentMip || !postReviveCoh.uploaded ||
                         postReviveCoh.minUploadedMip > req.minResidentMip)) {
                        UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                            MakeStreamingRecheckEntry(&self, outTex.Get(), req.titleAddr,
                                static_cast<UINT64>(req.layout.totalSizeBytes), req.lookupKey, req.minResidentMip,
                                postReviveCoh.allocatedBaseMip, req.curXcrdapiEpoch, QueryXMemMappingGenerationSrv(),
                                ::GetTickCount64(), isBcCreateFmt, postReviveCoh.heldBytes, false, 0ull));
                    }
                    return S_OK;
                }
            }
        }

        const D3D12_RESOURCE_DESC nativeDesc = MakeUmaNativeTextureDesc(
            req.expectedDim, req.resWidth, req.resHeight, req.resDepthOrArray, req.effectiveMips, req.createFmt);

        const bool shouldSeedNeutralGrayIfEmpty =
            isReservedStreaming ||
            isStreamingCandidate ||
            isBcCreateFmt ||
            isYCbCrChromaFmt;

        // Primary Tier 2+ path: D3D12 Reserved Resource (64 KiB tiled streaming texture).
        // Eligible multi-mip >= 128 KiB 2D textures (including BC4/1-2ch/RGBA16F world maps)
        // stream via 64 KiB tiles with permanently resident mip-tails and zero gray fallback.
        const bool tryReservedPath =
            (req.customUploader == &ScarlettUmaUploader::UploadTextureCallback && req.customCtx != nullptr) &&
            UmaReservedTilePool::Instance().IsEligibleAndSupported(
                self.device_.Get(), nativeDesc, static_cast<UINT64>(req.layout.totalSizeBytes));
        const DXGI_FORMAT neutralGraySemFmt =
            ResolveNeutralGraySemanticHint(req.viewFmt, req.resolvedScarlettDesc.Format);
        if (tryReservedPath) {
            EnsureReservedTileAsyncSubmitHook();
            const UINT desiredInitBase = (isReservedStreaming || allCommittedMipsZero) ? UINT_MAX : exactNonZeroMip;
            Microsoft::WRL::ComPtr<ID3D12Resource> reservedTex;
            UINT mappedBaseMip = 0u, tailBaseMip = 0u;
            UINT64 reservedMappedBytes = 0ull;
            const DXGI_FORMAT reservedNeutralFmt = shouldSeedNeutralGrayIfEmpty
                ? ResolveNeutralGrayCopyFormat(nativeDesc.Format, neutralGraySemFmt)
                : DXGI_FORMAT_UNKNOWN;
            if (SUCCEEDED(UmaReservedTilePool::Instance().CreateReservedTexture(
                    self.device_.Get(), nativeDesc, desiredInitBase,
                    reservedTex, mappedBaseMip, tailBaseMip, reservedMappedBytes,
                    reservedNeutralFmt)) && reservedTex) {
                (void)tailBaseMip;
                UINT64 effectiveMaxTexBytes = self.maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
                auto capBudget = SnapshotBudget(self);
                if (capBudget) {
                    const UINT64 dynamicCap = capBudget->ComputeDynamicSrvTextureCapBytes(false);
                    if (dynamicCap >= ScarlettSrvBackingResolver::kMaxSingleUmaTextureBytes &&
                        dynamicCap != effectiveMaxTexBytes) {
                        self.SetMaxUmaTextureBytes(dynamicCap);
                        effectiveMaxTexBytes = dynamicCap;
                    }
                }
                EnforceHardSrvTextureCeiling(self, capBudget, reservedMappedBytes, effectiveMaxTexBytes);
                HRESULT uploadHr = S_OK;
                bool uploadedAny = false;
                UINT uploadedMinMip = UINT_MAX;
                const UINT uploadStartMip = (std::max)(mappedBaseMip, exactNonZeroMip);
                const bool willUploadReserved =
                    !isReservedStreaming && !allCommittedMipsZero && uploadStartMip < req.effectiveMips;
                const bool reservedHasZeroSubres =
                    willUploadReserved && shouldSeedNeutralGrayIfEmpty &&
                    (req.layout.slices > 1u || req.effectiveMips > uploadStartMip + 1u) &&
                    HasAnyZeroOrUnreadableMipOrSlice(req.layout, readableAddr, uploadStartMip, req.effectiveMips);
                UINT preSeededCount = 0u;
                if (willUploadReserved && shouldSeedNeutralGrayIfEmpty &&
                    (uploadStartMip > mappedBaseMip || reservedHasZeroSubres)) {
                    // Seed mapped zero top mips (and all mapped mips/slices when any slice or
                    // coarser mip/tail is zero/unreadable) BEFORE UploadTextureNow(..., skipZero=true)
                    // so skipped zero array slices and mip tails stay neutral mid-gray instead of (0,0,0).
                    preSeededCount = reservedHasZeroSubres
                        ? (req.effectiveMips - mappedBaseMip)
                        : (uploadStartMip - mappedBaseMip);
                    (void)UploadNeutralGrayTextureMips(
                        &self, self.device_.Get(), reservedTex.Get(), nativeDesc,
                        mappedBaseMip, preSeededCount,
                        /*waitReservedTilePool=*/true, neutralGraySemFmt);
                    if (reservedHasZeroSubres) {
                        WaitForNeutralGrayIdle(self.device_.Get());
                    }
                }
                if (willUploadReserved) {
                    if (reservedHasZeroSubres) {
                        uploadHr = UploadNonZeroSubresourcesOnly(
                            *static_cast<ScarlettUmaUploader*>(req.customCtx), *reservedTex.Get(),
                            req.resolvedScarlettDesc, req.layout, readableAddr,
                            uploadStartMip, req.effectiveMips, uploadedMinMip, uploadedAny);
                    } else {
                        uploadHr = UploadReservedTextureMipRange(
                            req.customUploader, req.customCtx, req.resolvedScarlettDesc, req.layout,
                            *reservedTex.Get(), uploadStartMip, req.effectiveMips, readableAddr, true);
                        if (SUCCEEDED(uploadHr)) { uploadedMinMip = uploadStartMip; uploadedAny = (uploadHr == S_OK); }
                    }
                }
                if (SUCCEEDED(uploadHr) && !uploadedAny && shouldSeedNeutralGrayIfEmpty &&
                    mappedBaseMip + preSeededCount < req.effectiveMips) {
                    // Seed uncommitted/unwritten streaming tail tiles with neutral mid-gray so
                    // YCbCr/albedo shaders never decode (0,0,0) as bright green before IO completes.
                    (void)UploadNeutralGrayTextureMips(
                        &self, self.device_.Get(), reservedTex.Get(), nativeDesc,
                        mappedBaseMip + preSeededCount, req.effectiveMips - (mappedBaseMip + preSeededCount),
                        /*waitReservedTilePool=*/true, neutralGraySemFmt);
                }
                if (FAILED(uploadHr)) {
                    UmaReservedTilePool::Instance().ReleaseTexture(reservedTex.Get());
                    if (req.outFailureStage) *req.outFailureStage = "upload_failed";
                    return uploadHr;
                }
                const UINT64 reservedHeldBytes = ComputeHeldBytesForBaseMip(req.layout, mappedBaseMip);
                self.InsertOrReuseUmaTexture(req.key, std::move(reservedTex), reservedMappedBytes, req.isPinned,
                    MakeUmaTextureMeta(req.titleAddr, static_cast<UINT64>(req.layout.totalSizeBytes),
                                       reservedHeldBytes, mappedBaseMip, req.resolvedScarlettDesc), outTex);
                if (!outTex) return E_FAIL;
                PublishUploadedTextureTracking(self, req, outTex.Get(), isBcCreateFmt, isStreamingCandidate,
                                               mappedBaseMip, reservedHeldBytes, uploadedMinMip,
                                               uploadedAny && !reservedHasZeroSubres,
                                               false, 0ull, 0ull);
                return S_OK;
            }
        }

        const D3D12_RESOURCE_DESC allocNativeDesc = (allocatedBaseMip > 0u)
            ? MakeMipClampedScarlettDesc(nativeDesc, allocatedBaseMip) : nativeDesc;
        const D3D12_RESOURCE_ALLOCATION_INFO allocInfo = self.device_->GetResourceAllocationInfo(0u, 1u, &allocNativeDesc);
        if (allocInfo.SizeInBytes == UINT64_MAX || allocInfo.SizeInBytes == 0ull) {
            if (req.outFailureStage) *req.outFailureStage = "invalid_alloc_info";
            return E_INVALIDARG;
        }
        UINT64 vramBytes = allocInfo.SizeInBytes;
        if (req.outFailureVramBytes) *req.outFailureVramBytes = vramBytes;
        UINT64 effectiveMaxTexBytes = self.maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
        auto capBudget = SnapshotBudget(self);
        if (capBudget) {
            const UINT64 dynamicCap = capBudget->ComputeDynamicSrvTextureCapBytes(false);
            if (dynamicCap >= ScarlettSrvBackingResolver::kMaxSingleUmaTextureBytes && dynamicCap != effectiveMaxTexBytes) {
                self.SetMaxUmaTextureBytes(dynamicCap);
                effectiveMaxTexBytes = dynamicCap;
            }
        }
        if (vramBytes == 0ull || vramBytes > ScarlettSrvBackingResolver::kMaxSingleUmaTextureBytes ||
            vramBytes > effectiveMaxTexBytes) {
            if (req.outFailureStage) *req.outFailureStage = "oversized_vram";
            return E_OUTOFMEMORY;
        }
        EnforceHardSrvTextureCeiling(self, capBudget, vramBytes, effectiveMaxTexBytes);

        const bool needFullRangeCheck = !isReservedStreaming && allocatedBaseMip == 0u &&
            req.minResidentMip == 0u && (isStreamingCandidate || req.customUploader != nullptr);
        const auto fullProbe = needFullRangeCheck
            ? QueryUmaRangeStateFastCached(readableAddr, static_cast<size_t>(req.layout.totalSizeBytes))
            : pc_compat::uma_upload::UmaRangeProbeResult{};
        const bool fullRangeCommitted = needFullRangeCheck && fullProbe.readable;
        if (fullRangeCommitted && fullProbe.cpuVa != 0ull) readableAddr = fullProbe.cpuVa;
        const bool deferMipClampedUpload = !isReservedStreaming &&
            (allocatedBaseMip > 0u || req.minResidentMip > 0u || (isStreamingCandidate && !fullRangeCommitted));
        const bool preferCommittedZeroInit = isReservedStreaming || (allocatedBaseMip == 0u && deferMipClampedUpload);
        bool needsZeroClear = false, revivedByDescFromDeadPool = false;
        UINT64 revivedByDescBytes = 0ull;
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        if (req.allowDeadPoolRevive && !preferCommittedZeroInit &&
            DeferredTextureReclaimPool::Instance().TryReviveByNativeDesc(
                &self, self.device_.Get(), allocNativeDesc, created, revivedByDescBytes) && created) {
            uma_upload::NotifySubresourceDedupInvalidated(created.Get());
            needsZeroClear = true;
            revivedByDescFromDeadPool = true;
            if (revivedByDescBytes > 0ull) vramBytes = revivedByDescBytes;
        } else {
            UINT64 placedBytes = 0ull;
            const HRESULT createHr = self.CreateUmaTextureWithOomRetry(
                allocNativeDesc, created, &allocInfo, preferCommittedZeroInit, &needsZeroClear,
                req.isPinned, &placedBytes);
            if (FAILED(createHr) || !created) {
                if (req.outFailureStage) *req.outFailureStage = "create_resource";
                return FAILED(createHr) ? createHr : E_FAIL;
            }
            if (placedBytes > 0ull) vramBytes = placedBytes;
        }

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
                0u, preSeededHeadMips, /*waitReservedTilePool=*/false, neutralGraySemFmt);
            if (nonReservedHasZeroSubres) {
                WaitForNeutralGrayIdle(self.device_.Get());
            }
        }

        HRESULT uploadHr = (isReservedStreaming || deferMipClampedUpload || (allCommittedMipsZero && canSeedNeutralGray))
            ? S_OK : E_FAIL;
        UINT uploadedMinMip = UINT_MAX;
        bool uploadedAny = false, hasInitDigest = false, deferredHasZeroSubres = false;
        uint64_t initDigestLo = 0ull, initDigestHi = 0ull;
        const bool fullDigest = ShouldUseFullUmaTextureDigest(
            static_cast<UINT64>(req.layout.totalSizeBytes), req.resolvedScarlettDesc.Format, req.isPinned, true);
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
                        0u, preSeededHeadMips, /*waitReservedTilePool=*/false, neutralGraySemFmt);
                    WaitForNeutralGrayIdle(self.device_.Get());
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
                            0u, preSeededHeadMips, /*waitReservedTilePool=*/false, neutralGraySemFmt);
                        WaitForNeutralGrayIdle(self.device_.Get());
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
            if (revivedByDescFromDeadPool && revivedByDescBytes > 0ull) {
                auto failBudget = SnapshotBudget(self);
                created.Reset();
                if (failBudget) failBudget->RecordSrvTextureFree(revivedByDescBytes);
            }
            if (req.outFailureStage) *req.outFailureStage = "upload_failed";
            return uploadHr;
        }
        if (!uploadedAny && canSeedNeutralGray && preSeededHeadMips < static_cast<UINT>(allocNativeDesc.MipLevels)) {
            (void)UploadNeutralGrayTextureMips(
                &self, self.device_.Get(), created.Get(), allocNativeDesc,
                preSeededHeadMips, static_cast<UINT>(allocNativeDesc.MipLevels) - preSeededHeadMips,
                /*waitReservedTilePool=*/false, neutralGraySemFmt);
        }

        self.InsertOrReuseUmaTexture(req.key, std::move(created), vramBytes, req.isPinned,
            MakeUmaTextureMeta(req.titleAddr, static_cast<UINT64>(req.layout.totalSizeBytes),
                               heldBytes, allocatedBaseMip, req.resolvedScarlettDesc), outTex);
        if (!outTex) return E_FAIL;
        if (revivedByDescFromDeadPool && revivedByDescBytes > 0ull) {
            if (auto revBudget = SnapshotBudget(self)) revBudget->RecordSrvTextureFree(revivedByDescBytes);
        }
        PublishUploadedTextureTracking(self, req, outTex.Get(), isBcCreateFmt, isStreamingCandidate,
                                       allocatedBaseMip, heldBytes, uploadedMinMip,
                                       uploadedAny && !nonReservedHasZeroSubres && !deferredHasZeroSubres,
                                       hasInitDigest, initDigestLo, initDigestHi);
        return S_OK;
    }
};

} // namespace srv_backing

UINT64 ScarlettSrvBackingResolver::TrimUmaTexturesTo(
    UINT64 targetBytes, bool hardCeiling, bool allowEmergencyPhase2) noexcept
{
    TextureEvictionFn evictionFn = nullptr;
    void* evictionCtx = nullptr;
    std::shared_ptr<ScarlettVramBudget> budget;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> evictedKeepAlive, droppedRetired;
    UINT64 evictedBytes = 0ull, droppedTexBytes = 0ull, droppedBufBytes = 0ull;
    const bool flush = (targetBytes == 0ull);
    const bool bypassLimits = flush || hardCeiling || allowEmergencyPhase2;
    budget = srv_backing::UmaTextureLifecycleHelper::SnapshotBudget(*this);
    const UINT64 drainCurFrame = srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame();
    srv_backing::UmaReservedTilePool::Instance().DrainPendingUnmaps(device_.Get(), drainCurFrame, flush, budget);
    if (!flush && LiveUmaTextureBytes() <= targetBytes) {
        return 0ull;
    }
    if (!bypassLimits &&
        !srv_backing::PlacedUmaTextureHeapPool::Instance().TryAcquireColdTrimSlot(device_.Get())) {
        return 0ull;
    }
    const UINT64 maxStepBytes = bypassLimits ? UINT64_MAX : ScarlettVramBudget::kColdTrimHighPressureStepBytes;

    // Phase 0 (!flush): reclaim textures whose backing XMem pages have been unmapped
    // (unloaded streaming sectors) before demoting or evicting any live mapped texture.
    if (!flush) {
        struct UnmappedCand {
            UmaTextureKey key;
            Microsoft::WRL::ComPtr<ID3D12Resource> res;
            UINT64 titleAddr = 0ull;
            UINT64 bytes = 0ull;
            bool isReserved = false;
            bool canDemoteReserved = false;
        };
        std::vector<UnmappedCand> cands;
        UINT64 phase0Limit = 0ull;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            evictionFn = textureEvictionFn_;
            evictionCtx = textureEvictionCtx_;
            budget = vramBudget_;
            const auto& recency = srv_backing::UmaTextureRecencyTracker::Instance();
            const UINT64 curFrame = recency.CurrentFrame();
            if (umaTextureBytes_ > targetBytes && !umaTextureLru_.empty()) {
                phase0Limit = (std::min)(umaTextureBytes_ - targetBytes, maxStepBytes);
                auto& resPool = srv_backing::UmaReservedTilePool::Instance();
                const bool deepPhase0 = hardCeiling || umaTextureBytes_ > (1700ull * 1024ull * 1024ull);
                const size_t maxPhase0Scan = deepPhase0 ? umaTextureLru_.size() : size_t{4096u};
                const size_t maxPhase0Cands = deepPhase0 ? size_t{2048u} : size_t{512u};
                size_t scanned = 0u;
                for (auto rIt = umaTextureLru_.rbegin();
                     rIt != umaTextureLru_.rend() && scanned < maxPhase0Scan && cands.size() < maxPhase0Cands;
                     ++rIt, ++scanned) {
                    const auto vit = umaTextures_.find(*rIt);
                    if (vit == umaTextures_.end() || !vit->second.resource || vit->second.pinned ||
                        vit->first.address == 0ull ||
                        srv_backing::IsPinnedUmaTextureDimension(
                            static_cast<D3D12_RESOURCE_DIMENSION>(vit->first.dimension)) ||
                        srv_backing::IsPinnedUmaTextureFormat(
                            static_cast<DXGI_FORMAT>(vit->first.createFormat),
                            static_cast<DXGI_FORMAT>(vit->first.scarlettFormat)) ||
                        srv_backing::IsPinnedIblOrVolumeUmaTexture(
                            static_cast<D3D12_RESOURCE_DIMENSION>(vit->first.dimension),
                            vit->first.depthOrArray,
                            static_cast<DXGI_FORMAT>(vit->first.createFormat),
                            static_cast<DXGI_FORMAT>(vit->first.scarlettFormat),
                            vit->second.bytes) ||
                        (curFrame != 0ull && recency.IsRecentlyTouched(
                            vit->second.resource.Get(), curFrame, 2ull))) continue;
                    const bool isReserved = resPool.IsReservedTexture(vit->second.resource.Get());
                    const bool canDemoteReserved = isReserved && resPool.CanDemoteTopMips(vit->second.resource.Get());
                    // Already-demoted Reserved tails are only eligible for MEM_FREE VirtualFree
                    // cleanup after 16 untouched frames so live MEM_RESERVE streaming tails stay untouched.
                    if (isReserved && !canDemoteReserved &&
                        curFrame != 0ull && recency.IsRecentlyTouched(vit->second.resource.Get(), curFrame, 16ull)) {
                        continue;
                    }
                    try {
                        cands.push_back({
                            *rIt,
                            vit->second.resource,
                            vit->first.address,
                            vit->second.bytes,
                            isReserved,
                            canDemoteReserved});
                    } catch (...) { break; }
                }
            }
        }
        struct EvictCand {
            UmaTextureKey key;
            Microsoft::WRL::ComPtr<ID3D12Resource> res;
        };
        std::vector<EvictCand> unmappedEvicts;
        UINT64 plannedPhase0Bytes = 0ull;
        for (const auto& cand : cands) {
            if (evictedBytes + plannedPhase0Bytes >= phase0Limit) break;
            srv_backing::UmaTextureCoherencyEntry coh{};
            const bool hasCoh = srv_backing::UmaTextureCoherencyCache::Instance().Lookup(cand.res.Get(), coh);
            const UINT64 spanBytes = (hasCoh && coh.totalBytes > 0ull) ? coh.totalBytes : cand.bytes;
            const auto headProbe = uma_upload::QueryUmaRangeStateZeroExcept(cand.titleAddr, 1u);
            if (headProbe.readable) continue;
            const UINT64 aliasVa = srv_backing::TranslateScarlettUmaAliasCached(cand.titleAddr);
            const bool hasAlias = (aliasVa != 0ull && aliasVa != cand.titleAddr);
            if (hasAlias && uma_upload::QueryUmaRangeStateZeroExcept(aliasVa, 1u).readable) continue;

            bool tailReadable = false;
            if (spanBytes > 1ull && cand.titleAddr <= UINT64_MAX - (spanBytes - 1ull)) {
                const UINT64 tailVa = cand.titleAddr + (spanBytes - 1ull);
                tailReadable = uma_upload::QueryUmaRangeStateZeroExcept(tailVa, 1u).readable;
                if (!tailReadable && hasAlias && aliasVa <= UINT64_MAX - (spanBytes - 1ull)) {
                    tailReadable = uma_upload::QueryUmaRangeStateZeroExcept(aliasVa + (spanBytes - 1ull), 1u).readable;
                }
            }

            if (cand.isReserved) {
                if (!tailReadable && (headProbe.state == MEM_FREE || headProbe.state == 0u)) {
                    // Backing Xbox VA range was completely VirtualFree'd (MEM_FREE, NOT MEM_RESERVE):
                    // safe to reclaim the orphaned Reserved mip-tail with zero visual regression.
                    try {
                        unmappedEvicts.push_back({cand.key, cand.res});
                        plannedPhase0Bytes += cand.bytes;
                    } catch (...) { break; }
                    continue;
                }
                if (!cand.canDemoteReserved || cand.bytes <= srv_backing::UmaReservedTilePool::kTileBytes) continue;
                const bool mip0Unmapped =
                    (headProbe.state == MEM_FREE || headProbe.state == 0u) ||
                    (hasCoh && coh.uploaded && headProbe.state == MEM_RESERVE &&
                     (!tailReadable || coh.allocatedBaseMip == 0u));
                if (!mip0Unmapped) continue;
                UINT newTailMip = 0u;
                UINT64 demotedBytes = 0ull;
                if (!srv_backing::UmaReservedTilePool::Instance().DemoteTopMipsToTail(
                        cand.res.Get(), drainCurFrame, newTailMip, demotedBytes) || demotedBytes == 0ull) continue;
                evictedBytes += demotedBytes;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (const auto it = umaTextures_.find(cand.key);
                        it != umaTextures_.end() && it->second.resource.Get() == cand.res.Get()) {
                        const UINT64 sub = (std::min)(it->second.bytes, demotedBytes);
                        it->second.bytes -= sub;
                        umaTextureBytes_ = (umaTextureBytes_ >= sub) ? (umaTextureBytes_ - sub) : 0ull;
                        liveUmaTextureBytes_.store(umaTextureBytes_, std::memory_order_release);
                        if (!it->second.pinned && it->second.lruIt != umaTextureLru_.begin()) {
                            umaTextureLru_.splice(umaTextureLru_.begin(), umaTextureLru_, it->second.lruIt);
                        }
                        srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(cand.res.Get());
                        srv_backing::UmaTextureCoherencyEntry freshCoh{};
                        if (srv_backing::UmaTextureCoherencyCache::Instance().Lookup(cand.res.Get(), freshCoh)) {
                            freshCoh.allocatedBaseMip = newTailMip;
                            freshCoh.minUploadedMip = (std::max)(freshCoh.minUploadedMip, newTailMip);
                            srv_backing::UmaTextureCoherencyCache::Instance().Upsert(cand.res.Get(), freshCoh);
                        }
                    }
                }
                continue;
            }

            if (tailReadable) continue;
            const bool trulyFree = (headProbe.state == MEM_FREE || headProbe.state == 0u);
            const bool unloadedSector = (hasCoh && coh.uploaded && headProbe.state == MEM_RESERVE);
            if (!trulyFree && !unloadedSector) continue;
            try {
                unmappedEvicts.push_back({cand.key, cand.res});
                plannedPhase0Bytes += cand.bytes;
            } catch (...) { break; }
        }
        if (!unmappedEvicts.empty()) {
            std::lock_guard<std::mutex> lock(mutex_);
            evictionFn = textureEvictionFn_;
            evictionCtx = textureEvictionCtx_;
            budget = vramBudget_;
            for (const auto& ev : unmappedEvicts) {
                if (evictedBytes >= phase0Limit) break;
                const auto vit = umaTextures_.find(ev.key);
                if (vit == umaTextures_.end() || vit->second.pinned ||
                    vit->second.resource.Get() != ev.res.Get()) continue;
                const UINT64 victimBytes = vit->second.bytes;
                umaTextureLru_.erase(vit->second.lruIt);
                umaTextureBytes_ = (umaTextureBytes_ >= victimBytes) ? (umaTextureBytes_ - victimBytes) : 0ull;
                evictedBytes += victimBytes;
                Microsoft::WRL::ComPtr<ID3D12Resource> victimRes = std::move(vit->second.resource);
                umaTextures_.erase(vit);
                if (!victimRes) continue;
                srv_backing::UmaTextureLifecycleHelper::EraseAuxCachesOnEvictLocked(*this, ev.key, victimRes.Get());
                if (evictionFn) { try { evictedKeepAlive.push_back(victimRes); } catch (...) {} }
                RetireResourceLocked(std::move(victimRes), victimBytes, true,
                                     &droppedRetired, &droppedTexBytes, &droppedBufBytes);
            }
            liveUmaTextureBytes_.store(umaTextureBytes_, std::memory_order_release);
        }
    }

    // Phase 1 (!flush): demote cold Reserved streaming textures back to their 64 KiB packed
    // mip-tail BEFORE evicting anything, reclaiming top mips with zero neutral-gray regression.
    // Under hardCeiling=true, exhaustively demote Reserved textures (relaxing recency 16 -> 1)
    // before Phase 2 ever touches a live non-Reserved bindless texture.
    if (!flush && evictedBytes < maxStepBytes) {
        const auto runPhase1Pass = [&](UINT64 recencyWindowFrames) noexcept {
            struct DemoteCand { UmaTextureKey key; Microsoft::WRL::ComPtr<ID3D12Resource> res; };
            std::vector<DemoteCand> demoteCands;
            UINT64 phase1Limit = 0ull;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto& recency = srv_backing::UmaTextureRecencyTracker::Instance();
                const UINT64 curFrame = recency.CurrentFrame();
                const UINT64 desiredExcess = (umaTextureBytes_ > targetBytes) ? (umaTextureBytes_ - targetBytes) : 0ull;
                const UINT64 stepBudget = hardCeiling
                    ? desiredExcess
                    : ComputeColdTrimStepLimit(budget, umaTextureBytes_, targetBytes);
                const UINT64 stepRem = (maxStepBytes > evictedBytes) ? (maxStepBytes - evictedBytes) : 0ull;
                phase1Limit = (std::min)(stepBudget, stepRem);
                if (phase1Limit > 0ull && !umaTextureLru_.empty()) {
                    auto& resPool = srv_backing::UmaReservedTilePool::Instance();
                    const UINT64 trackedSrvForScan = (std::max)(
                        umaTextureBytes_, budget ? budget->LiveSrvTextureBytes() : 0ull);
                    const size_t maxScan = (hardCeiling || trackedSrvForScan > (1700ull * 1024ull * 1024ull))
                        ? umaTextureLru_.size()
                        : size_t{4096u};
                    const size_t maxCands = hardCeiling ? size_t{1024u} : size_t{256u};
                    size_t scanned = 0u;
                    for (auto rIt = umaTextureLru_.rbegin();
                         rIt != umaTextureLru_.rend() && scanned < maxScan && demoteCands.size() < maxCands;
                         ++rIt, ++scanned) {
                        const auto vit = umaTextures_.find(*rIt);
                        if (vit == umaTextures_.end() || !vit->second.resource || vit->second.pinned ||
                            vit->second.bytes <= srv_backing::UmaReservedTilePool::kTileBytes ||
                            srv_backing::IsPinnedUmaTextureDimension(
                                static_cast<D3D12_RESOURCE_DIMENSION>(vit->first.dimension)) ||
                            srv_backing::IsPinnedUmaTextureFormat(
                                static_cast<DXGI_FORMAT>(vit->first.createFormat),
                                static_cast<DXGI_FORMAT>(vit->first.scarlettFormat)) ||
                            srv_backing::IsPinnedIblOrVolumeUmaTexture(
                                static_cast<D3D12_RESOURCE_DIMENSION>(vit->first.dimension),
                                vit->first.depthOrArray,
                                static_cast<DXGI_FORMAT>(vit->first.createFormat),
                                static_cast<DXGI_FORMAT>(vit->first.scarlettFormat),
                                vit->second.bytes) ||
                            (curFrame != 0ull && recency.IsRecentlyTouched(
                                vit->second.resource.Get(), curFrame, recencyWindowFrames))) continue;
                        if (resPool.CanDemoteTopMips(vit->second.resource.Get())) {
                            try { demoteCands.push_back({*rIt, vit->second.resource}); } catch (...) { break; }
                        }
                    }
                }
            }
            UINT64 demotedTotal = 0ull;
            for (const auto& cand : demoteCands) {
                if (demotedTotal >= phase1Limit) break;
                UINT newTailMip = 0u;
                UINT64 demotedBytes = 0ull;
                if (!srv_backing::UmaReservedTilePool::Instance().DemoteTopMipsToTail(
                        cand.res.Get(), drainCurFrame, newTailMip, demotedBytes) || demotedBytes == 0ull) continue;
                demotedTotal += demotedBytes;
                evictedBytes += demotedBytes;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (const auto it = umaTextures_.find(cand.key);
                        it != umaTextures_.end() && it->second.resource.Get() == cand.res.Get()) {
                        const UINT64 sub = (std::min)(it->second.bytes, demotedBytes);
                        it->second.bytes -= sub;
                        umaTextureBytes_ = (umaTextureBytes_ >= sub) ? (umaTextureBytes_ - sub) : 0ull;
                        liveUmaTextureBytes_.store(umaTextureBytes_, std::memory_order_release);
                        if (!it->second.pinned && it->second.lruIt != umaTextureLru_.begin()) {
                            umaTextureLru_.splice(umaTextureLru_.begin(), umaTextureLru_, it->second.lruIt);
                        }
                        const UINT64 recheckCurFrame = srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame();
                        srv_backing::UmaStreamingRecheckRegistry::Instance().UpdateAfterDemote(
                            cand.res.Get(), newTailMip, it->second.bytes,
                            (recheckCurFrame != 0ull) ? (recheckCurFrame + 120ull) : 0ull);
                        srv_backing::UmaTextureCoherencyEntry coh{};
                        if (srv_backing::UmaTextureCoherencyCache::Instance().Lookup(cand.res.Get(), coh)) {
                            coh.allocatedBaseMip = newTailMip;
                            coh.minUploadedMip = (std::max)(coh.minUploadedMip, newTailMip);
                            srv_backing::UmaTextureCoherencyCache::Instance().Upsert(cand.res.Get(), coh);
                        }
                    }
                }
            }
        };
        runPhase1Pass(srv_backing::UmaTextureRecencyTracker::kDefaultRecencyWindowFrames);
        if ((hardCeiling || allowEmergencyPhase2) &&
            LiveUmaTextureBytes() > targetBytes && evictedBytes < maxStepBytes) {
            runPhase1Pass(1ull);
        } else if (LiveUmaTextureBytes() > targetBytes && evictedBytes < maxStepBytes) {
            constexpr UINT64 kProactivePhase1RelaxSrvBytes = 1700ull * 1024ull * 1024ull;
            const UINT64 rawBudgetSrv = budget ? budget->LiveSrvTextureBytes() : 0ull;
            const UINT64 pendingDemote = srv_backing::UmaReservedTilePool::Instance().PendingDemoteBytes();
            const UINT64 effBudgetSrv = (rawBudgetSrv > pendingDemote) ? (rawBudgetSrv - pendingDemote) : 0ull;
            const UINT64 trackedSrv = (std::max)(LiveUmaTextureBytes(), effBudgetSrv);
            if (trackedSrv > kProactivePhase1RelaxSrvBytes) {
                runPhase1Pass(4ull);
            }
        }
    }

    bool allowPhase2LiveEvict = flush || allowEmergencyPhase2;
    if (!allowPhase2LiveEvict) {
        // Never turn still-mapped live bindless textures into permanent 0.5 neutral-gray
        // placeholders while DXGI Local VRAM is below the 95% critical pressure threshold.
        // Phase 0 (unmapped XMem sectors) + Phase 1 (Reserved 64 KiB mip-tail demotion)
        // reclaim safely with zero neutral-gray regression. Preserve Phase 2 only when no
        // VRAM budget is attached (unit tests), on explicit flush/OOM retry, or >= 95% Local.
        const auto snap = budget ? budget->SnapshotStats() : ScarlettVramBudget::Stats{};
        const UINT64 refBudget = (snap.dxgiLocalBudgetBytes > 0ull)
            ? snap.dxgiLocalBudgetBytes : snap.targetL1Bytes;
        const UINT64 refUsage = (snap.dxgiLocalBudgetBytes > 0ull)
            ? snap.dxgiLocalUsageBytes
            : (snap.liveUmaL1Bytes + snap.liveSrvTexL1Bytes + snap.liveInternalL1Bytes + snap.liveHwRtL1Bytes);
        if (!budget || refBudget == 0ull ||
            refUsage * 100ull >= refBudget * ScarlettVramBudget::kDxgiCriticalPressurePercent) {
            allowPhase2LiveEvict = true;
        }
    }
    if (!flush && hardCeiling && !allowEmergencyPhase2 && !allowPhase2LiveEvict) {
        if (evictedBytes == 0ull) {
            lastZeroHardPhase01Frame_.store(drainCurFrame, std::memory_order_release);
            lastZeroHardPhase01Ms_.store(::GetTickCount64(), std::memory_order_release);
        } else {
            lastZeroHardPhase01Frame_.store(UINT64_MAX, std::memory_order_release);
        }
    }
    if (allowPhase2LiveEvict && (flush || evictedBytes < maxStepBytes)) {
        std::lock_guard<std::mutex> lock(mutex_);
        evictionFn = textureEvictionFn_;
        evictionCtx = textureEvictionCtx_;
        budget = vramBudget_;
        const auto& recency = srv_backing::UmaTextureRecencyTracker::Instance();
        const UINT64 curFrame = recency.CurrentFrame();
        const bool useRecencyGuard = !flush && curFrame != 0ull;
        const UINT64 desiredExcess = (umaTextureBytes_ > targetBytes) ? (umaTextureBytes_ - targetBytes) : 0ull;
        const UINT64 stepRem = flush ? UINT64_MAX : ((maxStepBytes > evictedBytes) ? (maxStepBytes - evictedBytes) : 0ull);
        const UINT64 evictionLimit = flush
            ? UINT64_MAX
            : (hardCeiling
                   ? (std::min)(desiredExcess, stepRem)
                   : (std::min)(ComputeColdTrimStepLimit(budget, umaTextureBytes_, targetBytes), stepRem));
        UINT64 phase2Evicted = 0ull;
        auto evictTailOnce = [&](const auto& vit) noexcept {
            const UmaTextureKey victimKey = umaTextureLru_.back();
            umaTextureLru_.pop_back();
            if (vit == umaTextures_.end()) return;
            const UINT64 victimBytes = vit->second.bytes;
            umaTextureBytes_ = (umaTextureBytes_ >= victimBytes) ? (umaTextureBytes_ - victimBytes) : 0ull;
            evictedBytes += victimBytes;
            phase2Evicted += victimBytes;
            Microsoft::WRL::ComPtr<ID3D12Resource> victimRes = std::move(vit->second.resource);
            umaTextures_.erase(vit);
            if (!victimRes) return;
            srv_backing::UmaTextureLifecycleHelper::EraseAuxCachesOnEvictLocked(*this, victimKey, victimRes.Get());
            if (evictionFn) { try { evictedKeepAlive.push_back(victimRes); } catch (...) {} }
            RetireResourceLocked(std::move(victimRes), victimBytes, true,
                                 &droppedRetired, &droppedTexBytes, &droppedBufBytes);
        };
        const auto runPhase2Pass = [&](UINT64 recencyWindowFrames, bool allowOvershootSingle) noexcept {
            size_t passRemaining = (flush || hardCeiling)
                ? umaTextureLru_.size()
                : (std::min)(umaTextureLru_.size(), size_t{4096u});
            while (passRemaining-- > 0u && phase2Evicted < evictionLimit && !umaTextureLru_.empty()) {
                const auto vit = umaTextures_.find(umaTextureLru_.back());
                if (vit != umaTextures_.end() && !flush &&
                    (vit->second.pinned ||
                     srv_backing::IsPinnedUmaTextureDimension(
                         static_cast<D3D12_RESOURCE_DIMENSION>(vit->first.dimension)) ||
                     srv_backing::IsPinnedUmaTextureFormat(
                         static_cast<DXGI_FORMAT>(vit->first.createFormat),
                         static_cast<DXGI_FORMAT>(vit->first.scarlettFormat)) ||
                     srv_backing::IsPinnedIblOrVolumeUmaTexture(
                         static_cast<D3D12_RESOURCE_DIMENSION>(vit->first.dimension),
                         vit->first.depthOrArray,
                         static_cast<DXGI_FORMAT>(vit->first.createFormat),
                         static_cast<DXGI_FORMAT>(vit->first.scarlettFormat),
                         vit->second.bytes) ||
                     (!allowOvershootSingle && vit->second.bytes > evictionLimit - phase2Evicted) ||
                     srv_backing::UmaReservedTilePool::Instance().IsReservedTexture(vit->second.resource.Get()) ||
                     (useRecencyGuard && recency.IsRecentlyTouched(
                         vit->second.resource.Get(), curFrame, recencyWindowFrames)))) {
                    umaTextureLru_.splice(umaTextureLru_.begin(), umaTextureLru_, std::prev(umaTextureLru_.end()));
                    continue;
                }
                evictTailOnce(vit);
            }
        };
        runPhase2Pass(srv_backing::UmaTextureRecencyTracker::kDefaultRecencyWindowFrames, hardCeiling);
        // Hard-ceiling fallback: if still over target after normal 16-frame recency protection
        // (e.g. burst allocations in recent frames), relax recency to 1 frame, then 0 frames
        // (still protecting current-frame, pinned, and reserved textures).
        if (hardCeiling && umaTextureBytes_ > targetBytes && phase2Evicted < evictionLimit) {
            runPhase2Pass(1ull, true);
        }
        if (hardCeiling && umaTextureBytes_ > targetBytes && phase2Evicted < evictionLimit) {
            runPhase2Pass(0ull, true);
        }
        liveUmaTextureBytes_.store(umaTextureBytes_, std::memory_order_release);
    }
    if (evictionFn && !evictedKeepAlive.empty()) {
        ScarlettDescriptorBridge::ScopedEvictionEpochBatch epochBatch;
        for (const auto& r : evictedKeepAlive) if (r) evictionFn(evictionCtx, r.Get());
    }
    {
        auto& resPool = srv_backing::UmaReservedTilePool::Instance();
        if (flush) {
            for (const auto& r : evictedKeepAlive) {
                if (r && resPool.IsReservedTexture(r.Get())) resPool.ReleaseTexture(r.Get(), budget);
            }
        }
        for (const auto& r : droppedRetired) {
            if (r && resPool.IsReservedTexture(r.Get())) resPool.ReleaseTexture(r.Get(), budget);
        }
    }
    if (flush || hardCeiling) {
        srv_backing::DeferredTextureReclaimPool::Instance().DrainForOwner(this, droppedRetired, droppedTexBytes);
    }
    evictedKeepAlive.clear();
    droppedRetired.clear();
    srv_backing::UmaTextureLifecycleHelper::CompleteFreedResourcesAccounting(
        device_.Get(), budget, droppedTexBytes, droppedBufBytes, false);
    return evictedBytes;
}

UINT64 ScarlettSrvBackingResolver::DrainRetiredResources() noexcept
{
    std::deque<RetiredResource> toRelease;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> deadToRelease;
    std::shared_ptr<ScarlettVramBudget> budget;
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
    UINT64 drainedDeadTexBytes = 0ull;
    srv_backing::DeferredTextureReclaimPool::Instance().DrainForOwner(this, deadToRelease, drainedDeadTexBytes);
    drainedTexBytes += drainedDeadTexBytes;
    drainedBytes += drainedDeadTexBytes;
    {
        auto& resPool = srv_backing::UmaReservedTilePool::Instance();
        for (const auto& r : toRelease) {
            if (r.isTexture && r.resource && resPool.IsReservedTexture(r.resource.Get())) {
                resPool.ReleaseTexture(r.resource.Get(), budget);
            }
        }
    }
    toRelease.clear();
    deadToRelease.clear();
    const UINT64 unmappedTileBytes = srv_backing::UmaReservedTilePool::Instance().DrainPendingUnmaps(
        device_.Get(), srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame(), false, budget);
    drainedBytes += unmappedTileBytes;
    srv_backing::UmaUploadRecyclePool::Instance().TrimTo(this, 0ull);
    srv_backing::UmaTextureLifecycleHelper::CompleteFreedResourcesAccounting(
        device_.Get(), budget, drainedTexBytes, drainedBufBytes, true);
    return drainedBytes;
}

UINT64 ScarlettSrvBackingResolver::DrainPendingReservedUnmaps(UINT64 curFrame) noexcept
{
    auto budget = srv_backing::UmaTextureLifecycleHelper::SnapshotBudget(*this);
    return srv_backing::UmaReservedTilePool::Instance().DrainPendingUnmaps(
        device_.Get(), curFrame, false, budget);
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
            UmaTextureKey low{};
            low.address = baseVa;
            for (auto it = umaTextures_.lower_bound(low);
                 it != umaTextures_.end() && it->first.address < endVa && matched.size() < 64u;
                 ++it) {
                if (!it->second.resource) continue;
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
    // concurrent TrimUmaTexturesTo/Clear/Purge can never have an evicted resource resurrected.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& m : matched) {
            const auto it = umaTextures_.find(m.key);
            if (it == umaTextures_.end() || it->second.resource.Get() != m.res.Get()) continue;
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
}

void ScarlettSrvBackingResolver::Clear() noexcept
{
    srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByOwner(this);
    srv_backing::PlacedUmaTextureRecheckRegistry::Instance().EraseByOwner(this);
    std::shared_ptr<ScarlettVramBudget> budget;
    UINT64 releaseTexBytes = 0ull, releaseBufBytes = 0ull, releaseDeadTexBytes = 0ull;
    std::unique_ptr<srv_backing::CbvUploadState> oldCbvState;
    std::map<UmaBufferKey, UmaBufferCacheNode> oldUmaBuffers;
    std::map<UmaTextureKey, UmaTextureCacheNode> oldUmaTextures;
    std::deque<RetiredResource> oldRetired;
    Microsoft::WRL::ComPtr<ID3D12Resource> oldFallback, oldTagBuf;
    std::map<PlaceholderKey, Microsoft::WRL::ComPtr<ID3D12Resource>> oldPlaceholders;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> oldDeadTextures;
    srv_backing::DeferredTextureReclaimPool::Instance().DrainForOwner(this, oldDeadTextures, releaseDeadTexBytes);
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
        bytesMaterializedSinceCapRefresh_ = 0ull;
        oldUmaBuffers.swap(umaBuffers_);
        umaBufferLru_.clear();
        umaUploadBytes_ = 0ull;
        liveUmaBufferBytes_.store(0ull, std::memory_order_relaxed);
        oldUmaTextures.swap(umaTextures_);
        umaTextureLru_.clear();
        umaTexturesByNative_.clear();
        srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByOwner(this);
        srv_backing::PlacedUmaTextureRecheckRegistry::Instance().EraseByOwner(this);
        umaTextureResolverEpoch_.store(
            srv_backing::g_srvBackingResolverEpoch.fetch_add(1ull, std::memory_order_relaxed),
            std::memory_order_release);
        umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
        umaTextureBytes_ = pinnedUmaTextureBytes_ = 0ull;
        liveUmaTextureBytes_.store(0ull, std::memory_order_relaxed);
        lastZeroHardPhase01Frame_.store(UINT64_MAX, std::memory_order_relaxed);
        lastZeroHardPhase01Ms_.store(0ull, std::memory_order_relaxed);
        oldRetired.swap(retiredResources_);
        retiredBytes_ = retiredTextureBytes_ = retiredBufferBytes_ = 0ull;
        oldFallback = std::move(fallbackBuffer_);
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
            srv_backing::UmaTextureCoherencyCache::Instance().Erase(kv.second.resource.Get());
            srv_backing::UmaReservedTilePool::Instance().ReleaseTexture(kv.second.resource.Get(), budget);
        }
    }
    for (const auto& r : oldRetired) if (r.resource) srv_backing::UmaReservedTilePool::Instance().ReleaseTexture(r.resource.Get(), budget);
    srv_backing::UmaReservedTilePool::Instance().DrainPendingUnmaps(device_.Get(), UINT64_MAX, true, budget);
    oldUmaTextures.clear();
    oldRetired.clear();
    oldDeadTextures.clear();
    srv_backing::UmaUploadRecyclePool::Instance().TrimTo(this, 0ull);
    srv_backing::TrimUmaBufferSlabPoolForOwner(this, true);
    srv_backing::ReleaseTagBufferCacheForOwner(this);
    srv_backing::FlushPendDecXrayFileIfDue(/*force=*/true);
    oldFallback.Reset();
    oldTagBuf.Reset();
    oldPlaceholders.clear();
    srv_backing::ReleaseNeutralGrayUploaderForOwner(this);
    srv_backing::UmaTextureLifecycleHelper::CompleteFreedResourcesAccounting(
        device_.Get(), budget, releaseTexBytes + releaseDeadTexBytes, releaseBufBytes, true);
}

HRESULT ScarlettSrvBackingResolver::CreateUmaTextureWithOomRetry(
    const D3D12_RESOURCE_DESC& nativeDesc, Microsoft::WRL::ComPtr<ID3D12Resource>& outCreated,
    const D3D12_RESOURCE_ALLOCATION_INFO* precomputedAllocInfo, bool skipPlacedPool,
    bool* outNeedsZeroClear, bool isPinned, UINT64* outPlacedBytes) noexcept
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
    const auto reclaimForOom = [&](UINT64 requestedBytes) noexcept {
        const UINT64 drained = DrainRetiredResources();
        const UINT64 reclaimGoal = (std::min)(requestedBytes, ScarlettVramBudget::kColdTrimHighPressureStepBytes);
        if (drained >= reclaimGoal) return drained > 0ull;
        const UINT64 step = reclaimGoal - drained;
        const UINT64 liveBytes = LiveUmaTextureBytes();
        const UINT64 evicted = TrimUmaTexturesTo(
            liveBytes > step ? liveBytes - step : 1ull, /*hardCeiling=*/true, /*allowEmergencyPhase2=*/true);
        if (evicted > 0ull) DrainRetiredResources();
        return evicted > 0ull || drained > 0ull;
    };
    const auto tryCommitted = [&](const D3D12_HEAP_PROPERTIES& heap) noexcept -> HRESULT {
        outCreated.Reset();
        const HRESULT hr = device_->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &nativeDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(outCreated.GetAddressOf()));
        if (SUCCEEDED(hr) && outCreated) return S_OK;
        if (srv_backing::IsDeviceRemovedHr(hr)) pool.MarkDeviceRemoved(device_.Get());
        outCreated.Reset();
        return FAILED(hr) ? hr : E_FAIL;
    };
    bool didOomTrim = false;
    if (!skipPlacedPool) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            const HRESULT placedHr = pool.TryCreatePlacedTexture(
                device_.Get(), nativeDesc, outCreated, precomputedAllocInfo, outNeedsZeroClear,
                isPinned, outPlacedBytes);
            if (placedHr == S_OK && outCreated) return S_OK;
            if (srv_backing::IsDeviceRemovedHr(placedHr)) {
                outCreated.Reset();
                if (outNeedsZeroClear) *outNeedsZeroClear = false;
                if (outPlacedBytes) *outPlacedBytes = 0ull;
                return placedHr;
            }
            if (attempt == 0 && placedHr == E_OUTOFMEMORY && pool.TryAcquirePanicTrimSlot(device_.Get())) {
                didOomTrim = true;
                if (reclaimForOom(srv_backing::kPlacedUmaPoolHeapBytes)) continue;
            }
            outCreated.Reset();
            break;
        }
        if (outNeedsZeroClear) *outNeedsZeroClear = false;
        if (outPlacedBytes) *outPlacedBytes = 0ull;
    }
    const D3D12_HEAP_PROPERTIES defaultHeap{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    if (!pool.IsL1CommittedOomCooldownActive(device_.Get())) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            const HRESULT hr = tryCommitted(defaultHeap);
            if (hr == S_OK || hr != E_OUTOFMEMORY) return hr;
            if (attempt == 0 && !didOomTrim && pool.TryAcquirePanicTrimSlot(device_.Get())) {
                const UINT64 reqBytes = precomputedAllocInfo ? precomputedAllocInfo->SizeInBytes
                                                             : srv_backing::kPlacedUmaPoolHeapBytes;
                if (reclaimForOom(reqBytes)) continue;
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
    const UmaTextureKey& key, Microsoft::WRL::ComPtr<ID3D12Resource>&& created,
    UINT64 vramBytes, bool isPinned, const UmaTextureMeta& meta,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outTex) noexcept
{
    srv_backing::CpuUmaPurgeRegistry::Instance().Register(
        this,
        [](void* owner, UINT64 addr, UINT64 secondaryAddr,
           srv_backing::CpuUmaPurgePostWork& outWork) noexcept -> size_t {
            auto* self = static_cast<ScarlettSrvBackingResolver*>(owner);
            size_t purged = 0u;
            {
                std::lock_guard<std::mutex> lock(self->mutex_);
                const auto purgeOneAddr = [&](UINT64 targetAddr) noexcept {
                    if (targetAddr == 0ull || self->umaTextures_.empty()) return;
                    UmaTextureKey low{};
                    low.address = targetAddr;
                    for (auto it = self->umaTextures_.lower_bound(low);
                         it != self->umaTextures_.end() && it->first.address == targetAddr;) {
                        const UmaTextureKey victimKey = it->first;
                        const UINT64 victimBytes = it->second.bytes;
                        if (it->second.pinned) {
                            self->pinnedUmaTextureBytes_ = (self->pinnedUmaTextureBytes_ >= victimBytes)
                                ? (self->pinnedUmaTextureBytes_ - victimBytes) : 0ull;
                        } else {
                            self->umaTextureLru_.erase(it->second.lruIt);
                        }
                        self->umaTextureBytes_ = (self->umaTextureBytes_ >= victimBytes)
                            ? (self->umaTextureBytes_ - victimBytes) : 0ull;
                        Microsoft::WRL::ComPtr<ID3D12Resource> victimRes = std::move(it->second.resource);
                        it = self->umaTextures_.erase(it);
                        ++purged;
                        if (victimRes) {
                            srv_backing::UmaTextureLifecycleHelper::EraseAuxCachesOnEvictLocked(*self, victimKey, victimRes.Get());
                            if (self->textureEvictionFn_) { try { outWork.evictedKeepAlive.push_back(victimRes); } catch (...) {} }
                            self->RetireResourceLocked(std::move(victimRes), victimBytes, true,
                                &outWork.droppedRetired, &outWork.droppedTexBytes, &outWork.droppedBufBytes);
                        }
                    }
                };
                purgeOneAddr(addr);
                purgeOneAddr(secondaryAddr);
                if (purged > 0u) {
                    outWork.evictionFn = self->textureEvictionFn_;
                    outWork.evictionCtx = self->textureEvictionCtx_;
                    outWork.budget = self->vramBudget_;
                    outWork.pruneDevice = self->device_.Get();
                    self->liveUmaTextureBytes_.store(self->umaTextureBytes_, std::memory_order_release);
                }
            }
            if (purged > 0u) {
                srv_backing::UmaTextureShardedReadCache::Instance().EraseByAddress(self, addr);
                if (secondaryAddr != 0ull) srv_backing::UmaTextureShardedReadCache::Instance().EraseByAddress(self, secondaryAddr);
            }
            return purged;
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
            const auto recheckBudget = srv_backing::UmaTextureLifecycleHelper::SnapshotBudget(*self);
            srv_backing::UmaReservedTilePool::Instance().DrainPendingUnmaps(
                self->device_.Get(), effectiveFrame, false, recheckBudget);

            bool allowBurstDrain = true;
            bool pauseTopMipUpgrades = false;
            if (recheckBudget) {
                const auto bSnap = recheckBudget->SnapshotStats();
                UINT64 dynamicCap = self->maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
                const UINT64 dyn = recheckBudget->ComputeDynamicSrvTextureCapBytes(false);
                if (dyn >= ScarlettSrvBackingResolver::kMaxSingleUmaTextureBytes) {
                    dynamicCap = dyn;
                    self->SetMaxUmaTextureBytes(dynamicCap);
                }
                const UINT64 pendingDemote = srv_backing::UmaReservedTilePool::Instance().PendingDemoteBytes();
                const UINT64 effBudgetSrv =
                    (bSnap.liveSrvTexL1Bytes > pendingDemote) ? (bSnap.liveSrvTexL1Bytes - pendingDemote) : 0ull;
                const UINT64 trackedSrvNow = (std::max)(self->LiveUmaTextureBytes(), effBudgetSrv);
                const bool localLow = (bSnap.dxgiLocalBudgetBytes == 0ull) ||
                    (bSnap.dxgiLocalUsageBytes * 100ull < bSnap.dxgiLocalBudgetBytes * 75ull);
                const bool localHigh = (bSnap.dxgiLocalBudgetBytes > 0ull) &&
                    (bSnap.dxgiLocalUsageBytes * 100ull >= bSnap.dxgiLocalBudgetBytes * 86ull);
                if (trackedSrvNow > dynamicCap || localHigh) {
                    srv_backing::UmaTextureLifecycleHelper::EnforceHardSrvTextureCeiling(
                        *self, recheckBudget, 1ull, dynamicCap);
                }
                const auto bSnapAfter = recheckBudget->SnapshotStats();
                const bool localStillHigh = (bSnapAfter.dxgiLocalBudgetBytes > 0ull) &&
                    (bSnapAfter.dxgiLocalUsageBytes * 100ull >= bSnapAfter.dxgiLocalBudgetBytes * 88ull);
                // Gate top-mip upgrades strictly on >= 88% DXGI Local pressure (never freeze
                // upgrades solely because permanent 64 KiB mip-tails exceed dynamicCap, while
                // EnforceHardSrvTextureCeiling + paced maxUpgradesPerRun balance via Phase-1 demotion).
                pauseTopMipUpgrades = localStillHigh;
                allowBurstDrain = localLow && !recheckBudget->IsSrvCacheUnderPressure() && !pauseTopMipUpgrades;
            }
            const size_t batchLimit = allowBurstDrain ? 512u : 256u;
            const size_t maxUpgradesPerRun = allowBurstDrain ? 64u : (pauseTopMipUpgrades ? 16u : 24u);
            const UINT64 budgetMsPerRun = allowBurstDrain ? 12ull : 6ull;

            std::vector<srv_backing::StreamingRecheckEntry> batch;
            srv_backing::UmaStreamingRecheckRegistry::Instance().CollectBatch(self, batchLimit, batch);
            if (batch.empty()) return;
            const UINT64 startMs = (nowMs != 0ull) ? nowMs : ::GetTickCount64();
            size_t upgradesDone = 0u;
            for (const auto& entry : batch) {
                const UINT64 curMs = ::GetTickCount64();
                if (upgradesDone >= maxUpgradesPerRun ||
                    (curMs >= startMs && (curMs - startMs) >= budgetMsPerRun)) break;
                srv_backing::UmaTextureCoherencyEntry cohEntry{};
                if (!srv_backing::UmaTextureCoherencyCache::Instance().Lookup(entry.resource, cohEntry) ||
                    cohEntry.totalBytes == 0ull || cohEntry.titleAddr == 0ull) {
                    srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(entry.resource);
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
                    srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(entry.resource);
                    continue;
                }
                const UINT targetBaseMip = (std::min)(entry.minResidentMip, cohEntry.wantedBaseMip);
                const bool targetSatisfied = cohEntry.uploaded &&
                    cohEntry.allocatedBaseMip <= targetBaseMip && cohEntry.minUploadedMip <= targetBaseMip;
                if (targetSatisfied && !entry.postUploadWatch) {
                    srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(entry.resource);
                    continue;
                }
                const UINT64 heldSpanBytes = (cohEntry.heldBytes > 0ull) ? cohEntry.heldBytes
                    : ((entry.heldBytes > 0ull) ? entry.heldBytes : entry.totalBytes);
                const UINT64 dirtyProbeBytes = (cohEntry.allocatedBaseMip > targetBaseMip) ? entry.totalBytes : heldSpanBytes;
                const auto advancePostUploadWatch = [&](ID3D12Resource* res, bool armInitial) noexcept {
                    auto& recheckReg = srv_backing::UmaStreamingRecheckRegistry::Instance();
                    const UINT8 nextLooks = armInitial ? 0u : static_cast<UINT8>(entry.recheckLooks + 1u);
                    if (!armInitial && nextLooks >= kPostUploadRecheckDelays.size()) {
                        recheckReg.EraseByResource(res);
                        return;
                    }
                    const UINT64 nextFrame = (effectiveFrame != 0ull) ? (effectiveFrame + kPostUploadRecheckDelays[nextLooks]) : 0ull;
                    recheckReg.AdvancePostUploadWatch(res, nextLooks, nextFrame, curXcrdapiEpoch, curXmemGen, curMs);
                };
                if (targetSatisfied && entry.postUploadWatch) {
                    if (effectiveFrame != 0ull && entry.nextRecheckFrame != 0ull && effectiveFrame < entry.nextRecheckFrame) continue;
                    if (!IsUmaRangeXcrdapiDirty(xcrdapiTracker, entry.titleAddr, heldSpanBytes,
                                                 entry.lastProbedXcrdapiEpoch, entry.aliasAddr)) {
                        advancePostUploadWatch(entry.resource, false);
                        continue;
                    }
                }
                const bool xcrdapiDirty = IsUmaRangeXcrdapiDirty(
                    xcrdapiTracker, entry.titleAddr, dirtyProbeBytes, entry.lastProbedXcrdapiEpoch, entry.aliasAddr);
                const bool xmemChanged = (curXmemGen != 0ull && curXmemGen != entry.lastProbedXmemGen);
                const bool fallbackElapsed = (entry.lastProbedTickMs == 0ull || curMs >= entry.lastProbedTickMs + 50ull);
                if (!targetSatisfied && !xcrdapiDirty && !xmemChanged && !fallbackElapsed) continue;

                ++outTelemetry.checks;
                srv_backing::UmaStreamingRecheckRegistry::Instance().UpdateProbedState(
                    entry.resource, curXcrdapiEpoch, curXmemGen, curMs);
                ScarlettTextureLayout fullLayout{};
                if (pc_compat::ComputeScarlettTextureLayout(cohEntry.resolvedScarlettDesc, fullLayout) != S_OK) continue;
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
                if (!newAnyMapped) continue;

                const bool isReservedTex = srv_backing::UmaReservedTilePool::Instance().IsReservedTexture(entry.resource);
                bool allCommittedZero = false;
                if (cohEntry.allocatedBaseMip > 0u && newBaseMip < cohEntry.allocatedBaseMip) {
                    UINT nonZeroBase = newBaseMip;
                    UINT64 nonZeroHeldBytes = newHeldBytes;
                    if (srv_backing::FindFirstNonZeroCommittedBaseMip(
                            fullLayout, expectedDim, resWidth, resHeight, entry.isBcCreateFmt,
                            newResolvedVa, newBaseMip, nonZeroBase, &nonZeroHeldBytes,
                            /*alignBaseMipForClamp=*/!isReservedTex)) {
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
                if (!upFn) continue;

                if (cohEntry.allocatedBaseMip > 0u && newBaseMip < cohEntry.allocatedBaseMip) {
                    if (pauseTopMipUpgrades && cohEntry.uploaded) {
                        continue;
                    }
                    const srv_backing::UmaTextureLifecycleHelper::ClampedUpgradeRequest upReq{
                        entry.resource, entry.lookupKey, cohEntry, fullLayout, expectedDim, resWidth, resHeight,
                        resDepthOrArray, effectiveMips, createFmt, entry.isBcCreateFmt, targetBaseMip, newBaseMip,
                        newResolvedVa, newHeldBytes, effectiveFrame, curXcrdapiEpoch, curXmemGen, curMs, true, upFn, upCtx};
                    const auto upOut = srv_backing::UmaTextureLifecycleHelper::TryUpgradeClampedTexture(*self, upReq);
                    if (upOut.inPlaceUpgraded) {
                        if (upOut.uploadedOk) { ++outTelemetry.upgrades; ++upgradesDone; }
                        continue;
                    }
                    if (upOut.swapped) {
                        try {
                            outRebindTitleVas.push_back(cohEntry.titleAddr);
                            const UINT64 rebindAlias = (entry.aliasAddr != 0ull) ? entry.aliasAddr : upOut.distinctAliasVa;
                            if (rebindAlias != 0ull && rebindAlias != cohEntry.titleAddr) outRebindTitleVas.push_back(rebindAlias);
                        } catch (...) {}
                        if (upOut.uploadedOk) { ++outTelemetry.upgrades; ++upgradesDone; }
                    }
                } else if (cohEntry.allocatedBaseMip > 0u) {
                    if (!allCommittedZero && (!cohEntry.uploaded || xcrdapiDirty)) {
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
                            if (isReservedTex) {
                                reupHr = srv_backing::UploadNonZeroSubresourcesOnly(
                                    *static_cast<ScarlettUmaUploader*>(upCtx), *cachedTexRef.Get(),
                                    cohEntry.resolvedScarlettDesc, fullLayout, newResolvedVa,
                                    cohEntry.allocatedBaseMip, fullLayout.mipLevels,
                                    sparseMinMip, sparseUploadedAny);
                            } else {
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
                                    if (cohEntry.allocatedBaseMip <= targetBaseMip) {
                                        if (!entry.postUploadWatch) {
                                            if (IsStreamingCandidateTexture(fullLayout, cohEntry.totalBytes)) advancePostUploadWatch(entry.resource, true);
                                            else srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(entry.resource);
                                        } else {
                                            advancePostUploadWatch(entry.resource, false);
                                        }
                                    }
                                }
                            }
                        }
                    }
                } else {
                    UINT64 probeVa = 0ull;
                    bool readable = false;
                    srv_backing::ResolveUmaProbeAddressWithAlias(cohEntry.titleAddr, static_cast<size_t>(cohEntry.totalBytes), probeVa, readable);
                    const bool fullDigest = srv_backing::ShouldUseFullUmaTextureDigest(
                        cohEntry.totalBytes, cohEntry.resolvedScarlettDesc.Format, cohEntry.isPinned, cohEntry.uploaded);
                    bool didReupload = false;
                    if (readable) {
                        srv_backing::RefreshFullRangeUmaTextureCoherency(
                            *self->device_.Get(), *cachedTexRef.Get(), cohEntry, probeVa, targetBaseMip,
                            fullDigest, !cohEntry.uploaded || xcrdapiDirty, effectiveFrame, curXcrdapiEpoch,
                            upFn, upCtx, &didReupload);
                        if (didReupload) {
                            srv_backing::UmaTextureCoherencyEntry postCoh{};
                            const bool fullyPopulated =
                                !srv_backing::UmaTextureCoherencyCache::Instance().Lookup(cachedTexRef.Get(), postCoh) ||
                                (postCoh.uploaded && postCoh.minUploadedMip <= targetBaseMip);
                            if (fullyPopulated) {
                                if (IsStreamingCandidateTexture(fullLayout, cohEntry.totalBytes) && !entry.postUploadWatch) {
                                    advancePostUploadWatch(cachedTexRef.Get(), true);
                                } else {
                                    srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(cachedTexRef.Get());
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
                            if (newMinMip <= targetBaseMip) srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(cachedTexRef.Get());
                            ++outTelemetry.upgrades;
                            ++upgradesDone;
                        }
                    }
                }
            }
        });
    const srv_backing::UmaTextureLookupKey lookupKey = srv_backing::UmaTextureLifecycleHelper::MakeLookupKey(this, key);
    const bool sidecarAttached = created &&
        AttachUmaSidecarHook(created.Get(), lookupKey, umaTextureResolverEpoch_.load(std::memory_order_acquire));
    if (created && !sidecarAttached) srv_backing::g_umaSidecarAttachFailures.fetch_add(1u, std::memory_order_relaxed);
    std::shared_ptr<ScarlettVramBudget> budget;
    bool insertedNewTexture = false, needCapRefresh = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        budget = vramBudget_;
        if (!srv_backing::UmaTextureLifecycleHelper::TryTouchCachedLocked(*this, key, outTex)) {
            const UINT64 effectivePinnedCap = (maxTotalUmaTextureBytes_.load(std::memory_order_relaxed) >= (1024ull << 20u))
                ? (std::max)(maxPinnedUmaTextureBytes_, 256ull << 20u) : maxPinnedUmaTextureBytes_;
            const bool pinEntry = isPinned && pinnedUmaTextureBytes_ <= effectivePinnedCap &&
                vramBytes <= effectivePinnedCap - pinnedUmaTextureBytes_;
            try {
                if (pinEntry) {
                    umaTextures_.emplace(key, UmaTextureCacheNode{created, vramBytes, umaTextureLru_.end(), true});
                    pinnedUmaTextureBytes_ += vramBytes;
                } else {
                    umaTextureLru_.push_front(key);
                    umaTextures_.emplace(key, UmaTextureCacheNode{created, vramBytes, umaTextureLru_.begin(), false});
                }
                try { umaTexturesByNative_[created.Get()] = meta; } catch (...) {}
                umaTextureBytes_ += vramBytes;
                if (sidecarAttached) {
                    srv_backing::UmaTextureShardedReadCache::Instance().Insert(lookupKey, created.Get());
                    srv_backing::UmaTextureMetaByNativeCache::Instance().Insert(
                        umaTextureResolverEpoch_.load(std::memory_order_relaxed), created.Get(), meta);
                }
                srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(created.Get());
                insertedNewTexture = true;
                bytesMaterializedSinceCapRefresh_ += vramBytes;
                if (bytesMaterializedSinceCapRefresh_ >= kSrvCapRefreshThresholdBytes) {
                    bytesMaterializedSinceCapRefresh_ = 0ull;
                    needCapRefresh = (budget != nullptr);
                }
            } catch (...) {
                if (!pinEntry && !umaTextureLru_.empty() &&
                    !(umaTextureLru_.front() < key) && !(key < umaTextureLru_.front())) umaTextureLru_.pop_front();
            }
            liveUmaTextureBytes_.store(umaTextureBytes_, std::memory_order_release);
            outTex = std::move(created);
        }
    }
    if (budget && insertedNewTexture && vramBytes > 0ull) budget->RecordSrvTextureAlloc(vramBytes);
    if (needCapRefresh && budget) {
        const UINT64 dynamicCap = budget->ComputeDynamicSrvTextureCapBytes(true);
        if (dynamicCap >= kMaxSingleUmaTextureBytes) SetMaxUmaTextureBytes(dynamicCap);
        const auto plan = budget->ComputeSmoothColdTrimPlan();
        const auto snap = budget->SnapshotStats();
        const UINT64 liveBytes = LiveUmaTextureBytes();
        const UINT64 budgetSrvBytes = budget->LiveSrvTextureBytes();
        const bool overCap = dynamicCap >= kMaxSingleUmaTextureBytes &&
            (std::max)(liveBytes, budgetSrvBytes) > dynamicCap;
        constexpr UINT64 kNonLocalSpillTrigger = 768ull << 20u, kSoftTarget = 1024ull << 20u, kSpillStep = 64ull << 20u;
        const bool localVramNearBudget =
            snap.dxgiLocalBudgetBytes > 0ull &&
            snap.dxgiLocalUsageBytes >= (snap.dxgiLocalBudgetBytes - (snap.dxgiLocalBudgetBytes / 10ull));
        const UINT64 nonLocalSpillThreshold = snap.liveStagingL0Bytes + kNonLocalSpillTrigger;
        const bool nonLocalSpillTrim =
            !snap.isUma && localVramNearBudget &&
            snap.dxgiNonLocalUsageBytes >= nonLocalSpillThreshold && liveBytes > kSoftTarget;
        const bool skipOverCapSpin =
            overCap && !plan.shouldTrimColdSrv && !nonLocalSpillTrim &&
            srv_backing::UmaTextureLifecycleHelper::ShouldSkipZeroEvictHardCeilingSpin(*this, budget);
        if (!skipOverCapSpin && (plan.shouldTrimColdSrv || overCap || nonLocalSpillTrim)) {
            const UINT64 spillTarget = (std::max)(kSoftTarget, liveBytes > kSpillStep ? (liveBytes - kSpillStep) : 0ull);
            UINT64 target = plan.shouldTrimColdSrv ? plan.targetSrvTexBytes
                : (overCap ? ScarlettVramBudget::ComputeReclaimTrimTargetBytes(dynamicCap) : spillTarget);
            if (overCap && budgetSrvBytes > liveBytes) {
                const UINT64 deadDelta = budgetSrvBytes - liveBytes;
                target = (target > deadDelta) ? (target - deadDelta) : 1ull;
            }
            if (nonLocalSpillTrim) target = (std::min)(target, spillTarget);
            const UINT64 evicted = TrimUmaTexturesTo(target, /*hardCeiling=*/overCap);
            if (evicted > 0ull) {
                srv_backing::g_allocationSmoothTrimCount.fetch_add(1ull, std::memory_order_relaxed);
                srv_backing::g_allocationSmoothTrimBytes.fetch_add(evicted, std::memory_order_relaxed);
                DrainRetiredResources();
            } else if (nonLocalSpillTrim) {
                srv_backing::UmaUploadRecyclePool::Instance().TrimTo(this, 0ull);
                srv_backing::TrimUmaBufferSlabPoolForOwner(this);
            }
        }
    }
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
        const XG_SWIZZLE_MODE resolvedMode = ResolveScarlettSwizzleMode(scarlettDesc, srcFmtInfo);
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
    const UINT64 maxTotalTexBytes = maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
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
            if (deferSummary.totalSizeBytes > kMaxSingleUmaTextureBytes ||
                deferSummary.totalSizeBytes > maxTotalTexBytes) {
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
            if (layout.totalSizeBytes > kMaxSingleUmaTextureBytes || layout.totalSizeBytes > maxTotalTexBytes) {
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
            texUmaDeferred_.fetch_add(1u, std::memory_order_relaxed);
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
                    isPinned, minResidentMip, 0ull, false, true, customUploader, customCtx, &failStage, &failVramBytes};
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
    if (eagerBaseMipOffset == 0u) {
        UINT reservedMappedBaseMip = 0u;
        if (srv_backing::UmaReservedTilePool::Instance().TryGetMappedBaseMip(tex.Get(), reservedMappedBaseMip) &&
            reservedMappedBaseMip > 0u) {
            ApplySrvDescMinLodFloor(out.desc, static_cast<float>(reservedMappedBaseMip));
        }
    }
    out.resource = std::move(tex);
    out.useDefaultDesc = false;
    texUmaUploaded_.fetch_add(1u, std::memory_order_relaxed);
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
    float minLod = (rawMinLod > static_cast<float>(baseMipOffset)) ? (rawMinLod - static_cast<float>(baseMipOffset)) : 0.0f;
    if (baseMipOffset == 0u) {
        UINT reservedMappedBaseMip = 0u;
        if (srv_backing::UmaReservedTilePool::Instance().TryGetMappedBaseMip(nativeResource, reservedMappedBaseMip) &&
            reservedMappedBaseMip > 0u) {
            minLod = (std::max)(minLod, static_cast<float>(reservedMappedBaseMip));
        }
    }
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
            kMaxUmaTextureDepthOrArray, true, true, req); FAILED(prepHr)) return prepHr;
    if (srv_backing::UmaTextureShardedReadCache::Instance().Lookup(req.lookupKey, outResource) && outResource) {
        srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(outResource.Get());
        return S_OK;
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
            kMaxUmaTextureDepthOrArray, true, true, req); FAILED(prepHr)) return prepHr;
    const auto key = srv_backing::UmaTextureLifecycleHelper::ToUmaTextureKey(req.lookupKey);
    const UINT64 maxTotalTexBytes = maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
    if (desc.backingBytes > kMaxSingleUmaTextureBytes || desc.backingBytes > maxTotalTexBytes) return E_OUTOFMEMORY;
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
        return S_OK;
    }

    HRESULT waitHr = E_FAIL;
    std::shared_ptr<srv_backing::UmaTextureInFlightTable::Entry> inFlightEntry;
    if (!srv_backing::UmaTextureInFlightTable::Instance().AcquireOrWait(req.lookupKey, waitHr, outResource, inFlightEntry)) {
        if (SUCCEEDED(waitHr) && outResource) {
            srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(outResource.Get());
            return S_OK;
        }
        outResource.Reset();
        return FAILED(waitHr) ? waitHr : E_FAIL;
    }

    HRESULT finalHr = E_FAIL;
    InFlightScopeGuard inFlightGuard{std::move(inFlightEntry), finalHr, outResource};
    UploadTextureFn customUploader = nullptr;
    void* customCtx = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (srv_backing::UmaTextureLifecycleHelper::TryTouchCachedLocked(*this, key, outResource)) {
            finalHr = S_OK;
            return finalHr;
        }
        customUploader = uploadTextureFn_;
        customCtx = uploadTextureCtx_;
    }

    ScarlettTextureLayout layout{};
    if (pc_compat::ComputeScarlettTextureLayout(req.resolvedScarlettDesc, layout) != S_OK) {
        finalHr = E_FAIL;
        return finalHr;
    }
    if (layout.totalSizeBytes > kMaxSingleUmaTextureBytes || layout.totalSizeBytes > maxTotalTexBytes) {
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
        isPinned, minResidentMip, curXcrdapiEpoch, true, false, customUploader, customCtx, nullptr, nullptr};
    finalHr = srv_backing::UmaTextureLifecycleHelper::CreateAndUploadNewTexture(*this, newReq, outResource);
    if (SUCCEEDED(finalHr) && outResource) texUmaUploaded_.fetch_add(1u, std::memory_order_relaxed);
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

} // namespace pc_compat
