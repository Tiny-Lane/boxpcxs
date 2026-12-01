#include "../scarlett_srv_backing.h"

namespace pc_compat {

namespace {

constexpr std::array<UINT64, 5u> kPostUploadRecheckDelays = {4ull, 12ull, 40ull, 120ull, 400ull};

inline bool IsPoolBStreamingAddress(UINT64 titleAddr) noexcept
{
    return titleAddr >= 0x067FFF0000ull && titleAddr < 0x0C7FFF0000ull;
}

// Builds UmaTextureMeta aligned to the allocated mip range. For mip-clamped resources
// (allocatedBaseMip > 0), backingBytes is clamped to heldBytes and scarlettDesc.Width is
// cleared (preserving Flags) so SyncTranslatedTableUmaTextures still updates recency/LRU
// without hashing or uploading unowned top mip pages that may alias neighboring textures.
inline ScarlettSrvBackingResolver::UmaTextureMeta MakeUmaTextureMeta(
    UINT64 titleAddr,
    UINT64 fullTotalBytes,
    UINT64 heldBytes,
    UINT allocatedBaseMip,
    const D3D12_RESOURCE_DESC& resolvedScarlettDesc) noexcept
{
    ScarlettSrvBackingResolver::UmaTextureMeta meta{};
    meta.titleAddress = titleAddr;
    meta.backingBytes = (allocatedBaseMip > 0u && heldBytes > 0ull) ? heldBytes : fullTotalBytes;
    meta.scarlettDesc = resolvedScarlettDesc;
    if (allocatedBaseMip > 0u) {
        meta.scarlettDesc.Width = 0ull;
    }
    return meta;
}

inline void ShiftSrvDescMinLodClamp(
    D3D12_SHADER_RESOURCE_VIEW_DESC& srvDesc,
    UINT baseMipOffset) noexcept
{
    if (baseMipOffset == 0u) {
        return;
    }
    const float shift = static_cast<float>(baseMipOffset);
    auto clampLod = [shift](float& v) noexcept {
        v = (v > shift) ? (v - shift) : 0.0f;
    };
    switch (srvDesc.ViewDimension) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
        clampLod(srvDesc.Texture1D.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
        clampLod(srvDesc.Texture1DArray.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2D:
        clampLod(srvDesc.Texture2D.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
        clampLod(srvDesc.Texture2DArray.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE3D:
        clampLod(srvDesc.Texture3D.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
        clampLod(srvDesc.TextureCube.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
        clampLod(srvDesc.TextureCubeArray.ResourceMinLODClamp);
        break;
    default:
        break;
    }
}

// Checks whether either titleAddr or its Scarlett UMA alias (or explicit knownAlias)
// received DirectStorage writes after sinceEpoch.
inline bool IsUmaRangeXcrdapiDirty(
    srv_backing::XcrdapiDirtyRangeTracker& tracker,
    UINT64 titleAddr,
    UINT64 bytes,
    uint64_t sinceEpoch,
    UINT64 knownAlias = 0ull) noexcept
{
    if (tracker.WasRangeWrittenSince(titleAddr, bytes, sinceEpoch)) {
        return true;
    }
    const UINT64 aliasVa = (knownAlias != 0ull) ? knownAlias : TranslateScarlettUmaAlias(titleAddr);
    if (aliasVa != 0ull && aliasVa != titleAddr) {
        return tracker.WasRangeWrittenSince(aliasVa, bytes, sinceEpoch);
    }
    return false;
}

// Probes whether mip 0 of every slice in fullLayout is committed/readable.
inline bool IsMip0ReadableAcrossSlices(
    const ScarlettTextureLayout& fullLayout,
    UINT64 titleAddr) noexcept
{
    if (fullLayout.mipLevels == 0u || fullLayout.Mip0Bytes() == 0u) {
        return false;
    }
    for (UINT slice = 0u; slice < fullLayout.slices; ++slice) {
        const size_t sliceOff = static_cast<size_t>(slice) * fullLayout.arrayStrideBytes;
        const size_t m0Off = sliceOff + fullLayout.mips[0].offsetBytes;
        if (m0Off >= fullLayout.totalSizeBytes ||
            static_cast<UINT64>(m0Off) > UINT64_MAX - titleAddr) {
            return false;
        }
        const size_t m0Len = (std::min)(
            fullLayout.Mip0Bytes(), fullLayout.totalSizeBytes - m0Off);
        UINT64 m0ProbeVa = 0ull;
        bool m0SliceReadable = false;
        srv_backing::ResolveUmaProbeAddressWithAlias(
            titleAddr + static_cast<UINT64>(m0Off),
            m0Len, m0ProbeVa, m0SliceReadable);
        if (!m0SliceReadable) {
            return false;
        }
    }
    return true;
}

inline srv_backing::StreamingRecheckEntry MakeStreamingRecheckEntry(
    ScarlettSrvBackingResolver* owner,
    ID3D12Resource* resource,
    UINT64 titleAddr,
    UINT64 totalBytes,
    const srv_backing::UmaTextureLookupKey& lookupKey,
    UINT minResidentMip,
    UINT allocatedBaseMip,
    uint64_t xcrdapiEpoch,
    UINT64 xmemGen,
    UINT64 tickMs,
    bool isBcCreateFmt,
    UINT64 heldBytes,
    bool postUploadWatch,
    UINT64 curFrame,
    UINT64 knownAlias = UINT64_MAX) noexcept
{
    UINT64 aliasVa = knownAlias;
    if (aliasVa == UINT64_MAX) {
        const UINT64 resolvedAlias = TranslateScarlettUmaAlias(titleAddr);
        aliasVa = (resolvedAlias != 0ull && resolvedAlias != titleAddr) ? resolvedAlias : 0ull;
    }
    const UINT64 nextRecheckFrame =
        (postUploadWatch && curFrame != 0ull) ? (curFrame + kPostUploadRecheckDelays[0]) : 0ull;
    return srv_backing::StreamingRecheckEntry{
        owner, resource, titleAddr, aliasVa, totalBytes, lookupKey,
        minResidentMip, allocatedBaseMip, xcrdapiEpoch, xmemGen,
        tickMs, isBcCreateFmt, heldBytes, 0u, nextRecheckFrame, postUploadWatch};
}

// Single authoritative full-or-clamped texture upload helper used across initial
// materialization, deferred materialization, coherency refresh, and mip upgrades.
inline HRESULT UploadUmaTextureAtBaseMip(
    ID3D12Device& device,
    ScarlettSrvBackingResolver::UploadTextureFn upFn,
    void* upCtx,
    const D3D12_RESOURCE_DESC& fullDesc,
    const ScarlettTextureLayout& fullLayout,
    ID3D12Resource& dstTex,
    UINT allocBaseMip,
    UINT64 srcBaseVa,
    bool skipZero) noexcept
{
    if (allocBaseMip == 0u) {
        if (upFn == &ScarlettUmaUploader::UploadTextureCallback && upCtx != nullptr) {
            return static_cast<ScarlettUmaUploader*>(upCtx)->UploadTextureNow(
                dstTex,
                fullDesc,
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(srcBaseVa)),
                D3D12_RESOURCE_STATE_COMMON,
                skipZero,
                &fullLayout);
        }
        if (upFn) {
            return upFn(
                upCtx, device, dstTex, fullDesc,
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(srcBaseVa)));
        }
        return E_NOTIMPL;
    }
    ScarlettTextureLayout clampedUploadLayout{};
    if (!MakeMipClampedScarlettLayout(fullLayout, allocBaseMip, clampedUploadLayout)) {
        return E_FAIL;
    }
    const D3D12_RESOURCE_DESC clampedScarlettDesc =
        MakeMipClampedScarlettDesc(fullDesc, allocBaseMip);
    if (upFn == &ScarlettUmaUploader::UploadTextureCallback && upCtx != nullptr) {
        return static_cast<ScarlettUmaUploader*>(upCtx)->UploadTextureNow(
            dstTex,
            clampedScarlettDesc,
            reinterpret_cast<const void*>(static_cast<UINT_PTR>(srcBaseVa)),
            D3D12_RESOURCE_STATE_COMMON,
            skipZero,
            &clampedUploadLayout);
    }
    return E_NOTIMPL;
}

} // namespace

namespace srv_backing {

// Unified UMA texture lifecycle operations shared across initial materialization,
// deferred materialization, inline coherency refresh, and background mip upgrades.
struct UmaTextureLifecycleHelper {
    static ScarlettSrvBackingResolver::UmaTextureKey ToUmaTextureKey(
        const UmaTextureLookupKey& lk) noexcept
    {
        return ScarlettSrvBackingResolver::UmaTextureKey{
            lk.address, lk.dimension, lk.width, lk.height,
            lk.depthOrArray, lk.mipLevels, lk.createFormat,
            lk.scarlettFormat, lk.layout};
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

    // Allocates/revives a higher-detail clamped texture, uploads its resident mips,
    // atomically swaps it into all caches, retires the old resource to the reclaim pool,
    // and updates coherency + streaming recheck tracking.
    static ClampedUpgradeOutcome TryUpgradeClampedTexture(
        ScarlettSrvBackingResolver& self,
        const ClampedUpgradeRequest& req) noexcept
    {
        ClampedUpgradeOutcome out{};
        if (!self.device_ || !req.oldResource || req.newBaseMip >= req.cohEntry.allocatedBaseMip) {
            return out;
        }
        // Never replace visible coarse mips with newly-mapped all-zero fine pages.
        if (req.cohEntry.uploaded &&
            !HasNonZeroBytesInMipRange(
                req.fullLayout, req.newResolvedVa, req.newBaseMip, req.cohEntry.allocatedBaseMip)) {
            out.skippedZeroFineMips = true;
            return out;
        }

        D3D12_RESOURCE_DESC fullNativeDesc{};
        fullNativeDesc.Dimension = req.expectedDim;
        fullNativeDesc.Alignment = 0ull;
        fullNativeDesc.Width = req.resWidth;
        fullNativeDesc.Height = req.resHeight;
        fullNativeDesc.DepthOrArraySize = req.resDepthOrArray;
        fullNativeDesc.MipLevels = req.effectiveMips;
        fullNativeDesc.Format = req.createFmt;
        fullNativeDesc.SampleDesc = {1u, 0u};
        fullNativeDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        fullNativeDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
        const D3D12_RESOURCE_DESC upgradedDesc =
            MakeMipClampedScarlettDesc(fullNativeDesc, req.newBaseMip);
        const D3D12_RESOURCE_ALLOCATION_INFO upAllocInfo =
            self.device_->GetResourceAllocationInfo(0u, 1u, &upgradedDesc);
        if (upAllocInfo.SizeInBytes == UINT64_MAX || upAllocInfo.SizeInBytes == 0ull) {
            return out;
        }
        const UINT64 upVramBytes = upAllocInfo.SizeInBytes;
        if (req.checkMaxTotalBudget) {
            const UINT64 maxTotalTexBytes =
                self.maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
            if (upVramBytes > ScarlettSrvBackingResolver::kMaxSingleUmaTextureBytes ||
                upVramBytes > maxTotalTexBytes) {
                return out;
            }
        }

        Microsoft::WRL::ComPtr<ID3D12Resource> upgradedTex;
        bool upNeedsZeroClear = false;
        bool upFromDeadPool = false;
        UINT64 revivedDeadBytes = 0ull;
        if (DeferredTextureReclaimPool::Instance().TryReviveByNativeDesc(
                &self, self.device_.Get(), upgradedDesc, upgradedTex, revivedDeadBytes) &&
            upgradedTex) {
            uma_upload::NotifySubresourceDedupInvalidated(upgradedTex.Get());
            upNeedsZeroClear = true;
            upFromDeadPool = true;
        } else {
            static_cast<void>(self.CreateUmaTextureWithOomRetry(
                upgradedDesc, upgradedTex, &upAllocInfo, false, &upNeedsZeroClear));
        }
        if (!upgradedTex) {
            return out;
        }

        ScarlettSrvBackingResolver::UploadTextureFn upFn = req.upFn;
        void* upCtx = req.upCtx;
        if (!upFn) {
            std::lock_guard<std::mutex> lock(self.mutex_);
            upFn = self.uploadTextureFn_;
            upCtx = self.uploadTextureCtx_;
        }
        HRESULT upHr = UploadUmaTextureAtBaseMip(
            *self.device_.Get(), upFn, upCtx,
            req.cohEntry.resolvedScarlettDesc, req.fullLayout,
            *upgradedTex.Get(), req.newBaseMip, req.newResolvedVa, !upNeedsZeroClear);
        if (upNeedsZeroClear && upHr == S_FALSE) {
            upHr = UploadUmaTextureAtBaseMip(
                *self.device_.Get(), upFn, upCtx,
                req.cohEntry.resolvedScarlettDesc, req.fullLayout,
                *upgradedTex.Get(), req.newBaseMip, req.newResolvedVa, false);
        }

        if (SUCCEEDED(upHr) && (!req.cohEntry.uploaded || upHr == S_OK)) {
            const UINT64 resolverEpoch =
                self.umaTextureResolverEpoch_.load(std::memory_order_acquire);
            Microsoft::WRL::ComPtr<UmaTextureSidecarHook> sidecar;
            sidecar.Attach(new (std::nothrow) UmaTextureSidecarHook(
                req.lookupKey, resolverEpoch, upgradedTex.Get()));
            const bool sidecarOk = sidecar &&
                SUCCEEDED(upgradedTex->SetPrivateDataInterface(
                    kUmaTextureSidecarGuid, sidecar.Get()));

            Microsoft::WRL::ComPtr<ID3D12Resource> displacedOld;
            UINT64 oldVramBytes = 0ull;
            ScarlettSrvBackingResolver::TextureEvictionFn evictFn = nullptr;
            void* evictCtx = nullptr;
            std::shared_ptr<ScarlettVramBudget> upBudget;
            UINT64 deadCapBytes = 0ull;
            const auto key = ToUmaTextureKey(req.lookupKey);
            {
                std::lock_guard<std::mutex> lock(self.mutex_);
                evictFn = self.textureEvictionFn_;
                evictCtx = self.textureEvictionCtx_;
                upBudget = self.vramBudget_;
                deadCapBytes = DeferredTextureReclaimPool::ComputeCapBytesForSrvBudget(
                    self.maxTotalUmaTextureBytes_.load(std::memory_order_relaxed));
                const auto it = self.umaTextures_.find(key);
                if (it != self.umaTextures_.end() && it->second.resource.Get() == req.oldResource) {
                    oldVramBytes = it->second.bytes;
                    displacedOld = std::move(it->second.resource);
                    it->second.resource = upgradedTex;
                    it->second.bytes = upVramBytes;
                    self.umaTextureBytes_ = (self.umaTextureBytes_ >= oldVramBytes)
                        ? (self.umaTextureBytes_ - oldVramBytes + upVramBytes)
                        : upVramBytes;
                    if (it->second.pinned) {
                        self.pinnedUmaTextureBytes_ = (self.pinnedUmaTextureBytes_ >= oldVramBytes)
                            ? (self.pinnedUmaTextureBytes_ - oldVramBytes + upVramBytes)
                            : upVramBytes;
                    }
                    const auto upMeta = MakeUmaTextureMeta(
                        req.cohEntry.titleAddr,
                        static_cast<UINT64>(req.fullLayout.totalSizeBytes),
                        req.newHeldBytes,
                        req.newBaseMip,
                        req.cohEntry.resolvedScarlettDesc);
                    self.umaTexturesByNative_.erase(req.oldResource);
                    try {
                        self.umaTexturesByNative_[upgradedTex.Get()] = upMeta;
                    } catch (...) {
                    }
                    if (sidecarOk) {
                        UmaTextureShardedReadCache::Instance().Insert(
                            req.lookupKey, upgradedTex.Get());
                        UmaTextureMetaByNativeCache::Instance().EraseIfMatch(
                            resolverEpoch, req.oldResource);
                        UmaTextureMetaByNativeCache::Instance().Insert(
                            resolverEpoch, upgradedTex.Get(), upMeta);
                    }
                    UmaTextureCoherencyCache::Instance().Erase(req.oldResource);
                    self.liveUmaTextureBytes_.store(self.umaTextureBytes_, std::memory_order_release);
                    self.liveCommittedUmaTextureBytes_.store(
                        self.umaTextureBytes_ + self.retiredTextureBytes_,
                        std::memory_order_relaxed);
                    self.umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
                    out.swapped = true;
                }
            }

            if (out.swapped) {
                UmaStreamingRecheckRegistry::Instance().EraseByResource(req.oldResource);
                UmaTextureCoherencyEntry newCoh = req.cohEntry;
                newCoh.allocatedBaseMip = req.newBaseMip;
                newCoh.minUploadedMip = req.newBaseMip;
                newCoh.uploaded = (upHr == S_OK);
                newCoh.hasDigest = false;
                newCoh.lastCheckedFrame = req.curFrame;
                newCoh.xcrdapiWriteEpoch = req.curXcrdapiEpoch;
                newCoh.lastCheckedXmemGen = req.curXmemGen;
                newCoh.wantedBaseMip = req.targetBaseMip;
                newCoh.heldBytes = req.newHeldBytes;
                UmaTextureCoherencyCache::Instance().Upsert(upgradedTex.Get(), newCoh);
                UmaTextureRecencyTracker::Instance().NoteTouched(upgradedTex.Get());

                const UINT64 aliasVa = TranslateScarlettUmaAlias(req.cohEntry.titleAddr);
                out.distinctAliasVa =
                    (aliasVa != 0ull && aliasVa != req.cohEntry.titleAddr) ? aliasVa : 0ull;
                const bool stillNeedsUpgrade =
                    (req.newBaseMip > req.targetBaseMip) || (upHr != S_OK);
                if (stillNeedsUpgrade || IsPoolBStreamingAddress(req.cohEntry.titleAddr)) {
                    UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                        MakeStreamingRecheckEntry(
                            &self, upgradedTex.Get(), req.cohEntry.titleAddr,
                            req.cohEntry.totalBytes, req.lookupKey, req.targetBaseMip,
                            req.newBaseMip, req.curXcrdapiEpoch, req.curXmemGen, req.nowMs,
                            req.isBcCreateFmt, req.newHeldBytes, !stillNeedsUpgrade,
                            req.curFrame, out.distinctAliasVa));
                }
                if (evictFn && displacedOld) {
                    evictFn(evictCtx, displacedOld.Get());
                }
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
                    if (!upFromDeadPool && upVramBytes > 0ull) {
                        upBudget->RecordSrvTextureAlloc(upVramBytes);
                    }
                    if (droppedDeadBytes > 0ull) {
                        upBudget->RecordSrvTextureFree(droppedDeadBytes);
                    }
                }
                out.uploadedOk = (upHr == S_OK);
                out.upgradedTex = std::move(upgradedTex);
                return out;
            }
        }

        if (upFromDeadPool && upVramBytes > 0ull) {
            std::shared_ptr<ScarlettVramBudget> relBudget;
            {
                std::lock_guard<std::mutex> lock(self.mutex_);
                relBudget = self.vramBudget_;
            }
            upgradedTex.Reset();
            if (relBudget && revivedDeadBytes > 0ull) {
                relBudget->RecordSrvTextureFree(revivedDeadBytes);
            }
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

    // Unified cached-texture coherency refresh shared by TryMaterializeUmaTexture
    // (eager path) and MaterializeDeferredUmaTextureAndUpload (deferred path).
    static void RefreshCachedCoherency(
        ScarlettSrvBackingResolver& self,
        Microsoft::WRL::ComPtr<ID3D12Resource>& cachedTexRef,
        const CoherencyRefreshContext& ctx) noexcept
    {
        ID3D12Resource* cachedTex = cachedTexRef.Get();
        if (!cachedTex || !self.device_) {
            return;
        }
        UmaTextureCoherencyEntry cohEntry{};
        if (!UmaTextureCoherencyCache::Instance().Lookup(cachedTex, cohEntry) ||
            cohEntry.totalBytes == 0ull || cohEntry.titleAddr == 0ull) {
            return;
        }
        const UINT effectiveWantedBaseMip = (std::min)(cohEntry.wantedBaseMip, ctx.minResidentMip);
        if (ctx.minResidentMip < cohEntry.wantedBaseMip) {
            UmaTextureCoherencyCache::Instance().LowerWantedBaseMip(cachedTex, ctx.minResidentMip);
        }

        if (cohEntry.allocatedBaseMip > 0u) {
            if (!ctx.allowInlineMipUpgrade) {
                if (ctx.minResidentMip < cohEntry.allocatedBaseMip || !cohEntry.uploaded) {
                    UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                        MakeStreamingRecheckEntry(
                            &self, cachedTex, cohEntry.titleAddr, cohEntry.totalBytes,
                            ctx.lookupKey, ctx.minResidentMip, cohEntry.allocatedBaseMip,
                            cohEntry.xcrdapiWriteEpoch, cohEntry.lastCheckedXmemGen,
                            ::GetTickCount64(), ctx.isBcCreateFmt, cohEntry.heldBytes,
                            /*postUploadWatch=*/false, 0ull));
                }
                return;
            }

            auto& xcrdapiTracker = XcrdapiDirtyRangeTracker::Instance();
            const UINT64 curCohFrame = UmaTextureRecencyTracker::Instance().CurrentFrame();
            const UINT64 curXmemGen = QueryXMemMappingGenerationSrv();
            const UINT64 ownedSpanBytes =
                (cohEntry.heldBytes > 0ull) ? cohEntry.heldBytes : cohEntry.totalBytes;
            const UINT64 xcrdapiProbeBytes =
                (cohEntry.allocatedBaseMip > effectiveWantedBaseMip)
                    ? cohEntry.totalBytes
                    : ownedSpanBytes;
            const bool xcrdapiDirty = IsUmaRangeXcrdapiDirty(
                xcrdapiTracker, cohEntry.titleAddr, xcrdapiProbeBytes, cohEntry.xcrdapiWriteEpoch);
            const bool xmemChanged =
                (curXmemGen != 0ull && curXmemGen != cohEntry.lastCheckedXmemGen);
            const bool wantFinerThanAllocated =
                (effectiveWantedBaseMip < cohEntry.allocatedBaseMip);
            if (!wantFinerThanAllocated && !xcrdapiDirty && !xmemChanged && cohEntry.uploaded) {
                return;
            }

            ScarlettTextureLayout fullLayout{};
            if (pc_compat::ComputeScarlettTextureLayout(cohEntry.resolvedScarlettDesc, fullLayout) != S_OK) {
                return;
            }
            UINT newBaseMip = cohEntry.allocatedBaseMip;
            UINT64 newResolvedVa = cohEntry.titleAddr;
            bool newAnyMapped = false;
            UINT64 newHeldBytes = ownedSpanBytes;
            ProbeMipOnDemandActiveBase(
                fullLayout, ctx.expectedDim, ctx.resWidth, ctx.resHeight, ctx.isBcCreateFmt,
                cohEntry.titleAddr, effectiveWantedBaseMip,
                newBaseMip, newResolvedVa, newAnyMapped, &newHeldBytes);

            const auto registerRecheck = [&]() noexcept {
                UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                    MakeStreamingRecheckEntry(
                        &self, cachedTex, cohEntry.titleAddr, cohEntry.totalBytes,
                        ctx.lookupKey, effectiveWantedBaseMip, cohEntry.allocatedBaseMip,
                        ctx.curXcrdapiEpoch, curXmemGen, ::GetTickCount64(),
                        ctx.isBcCreateFmt, ownedSpanBytes, /*postUploadWatch=*/false, curCohFrame));
            };

            if (newAnyMapped && newBaseMip < cohEntry.allocatedBaseMip) {
                const ClampedUpgradeRequest upReq{
                    cachedTex, ctx.lookupKey, cohEntry, fullLayout,
                    ctx.expectedDim, ctx.resWidth, ctx.resHeight, ctx.resDepthOrArray,
                    ctx.effectiveMips, ctx.createFmt, ctx.isBcCreateFmt,
                    effectiveWantedBaseMip, newBaseMip, newResolvedVa, newHeldBytes,
                    curCohFrame, ctx.curXcrdapiEpoch, curXmemGen, ::GetTickCount64(),
                    /*checkMaxTotalBudget=*/false, nullptr, nullptr};
                ClampedUpgradeOutcome upOut = TryUpgradeClampedTexture(self, upReq);
                if (upOut.skippedZeroFineMips) {
                    registerRecheck();
                    return;
                }
                if (upOut.swapped) {
                    UmaStreamingRecheckRegistry::Instance().EnqueuePendingRebindVa(
                        &self, cohEntry.titleAddr, upOut.distinctAliasVa);
                    if (upOut.uploadedOk) {
                        g_umaInlineMipUpgradesOk.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    cachedTexRef = std::move(upOut.upgradedTex);
                }
                return;
            }

            if (newAnyMapped && (xcrdapiDirty || !cohEntry.uploaded)) {
                ScarlettSrvBackingResolver::UploadTextureFn upFn = nullptr;
                void* upCtx = nullptr;
                {
                    std::lock_guard<std::mutex> lock(self.mutex_);
                    upFn = self.uploadTextureFn_;
                    upCtx = self.uploadTextureCtx_;
                }
                const HRESULT reupHr = UploadUmaTextureAtBaseMip(
                    *self.device_.Get(), upFn, upCtx,
                    cohEntry.resolvedScarlettDesc, fullLayout, *cachedTex,
                    cohEntry.allocatedBaseMip, newResolvedVa, !cohEntry.uploaded);
                if (SUCCEEDED(reupHr)) {
                    UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                        cachedTex, false, 0ull, 0ull, cohEntry.allocatedBaseMip,
                        (reupHr == S_OK || cohEntry.uploaded), curCohFrame, ctx.curXcrdapiEpoch);
                    if (reupHr == S_OK && !cohEntry.uploaded) {
                        g_umaInlineMipUpgradesOk.fetch_add(1ull, std::memory_order_relaxed);
                    }
                }
                if (wantFinerThanAllocated) {
                    registerRecheck();
                }
            } else {
                if (wantFinerThanAllocated) {
                    registerRecheck();
                }
                UmaTextureCoherencyCache::Instance().NoteCheckedFrame(
                    cachedTex, curCohFrame, ctx.curXcrdapiEpoch);
            }
            return;
        }

        if (ctx.isEagerPath && ctx.minResidentMip != 0u && cohEntry.minUploadedMip <= ctx.minResidentMip) {
            return;
        }

        auto& xcrdapiTracker = XcrdapiDirtyRangeTracker::Instance();
        if (ctx.isEagerPath) {
            xcrdapiTracker.DrainThrottled();
        }
        const bool xcrdapiDirty = IsUmaRangeXcrdapiDirty(
            xcrdapiTracker, cohEntry.titleAddr, cohEntry.totalBytes, cohEntry.xcrdapiWriteEpoch);
        const UINT64 curCohFrame = UmaTextureRecencyTracker::Instance().CurrentFrame();

        if (ctx.isEagerPath) {
            const bool skipSameFrameStaticBcCheck =
                !xcrdapiDirty &&
                curCohFrame != 0ull &&
                cohEntry.lastCheckedFrame == curCohFrame &&
                cohEntry.uploaded &&
                cohEntry.hasDigest &&
                cohEntry.minUploadedMip == 0u &&
                cohEntry.totalBytes > 256ull * 1024ull &&
                IsBlockCompressedFormat(cohEntry.resolvedScarlettDesc.Format);
            if (skipSameFrameStaticBcCheck) {
                return;
            }
        } else {
            const bool isDynamicFmt = !IsBlockCompressedFormat(cohEntry.resolvedScarlettDesc.Format);
            const bool needUpgrade = !cohEntry.uploaded || (cohEntry.minUploadedMip > ctx.minResidentMip);
            const bool needDynamicRefresh =
                isDynamicFmt && (curCohFrame == 0ull || cohEntry.lastCheckedFrame != curCohFrame);
            if (!needUpgrade && !needDynamicRefresh && !xcrdapiDirty) {
                return;
            }
        }

        UINT64 probeVa = 0ull;
        bool readable = false;
        ResolveUmaProbeAddressWithAlias(
            cohEntry.titleAddr, static_cast<size_t>(cohEntry.totalBytes), probeVa, readable);
        const bool fullDigest = ShouldUseFullUmaTextureDigest(
            cohEntry.totalBytes, cohEntry.resolvedScarlettDesc.Format,
            cohEntry.isPinned, cohEntry.uploaded);
        const uint64_t epochUpdate = ctx.isEagerPath ? UINT64_MAX : ctx.curXcrdapiEpoch;

        ScarlettSrvBackingResolver::UploadTextureFn reuploadFn = nullptr;
        void* reuploadCtx = nullptr;
        {
            std::lock_guard<std::mutex> lock(self.mutex_);
            reuploadFn = self.uploadTextureFn_;
            reuploadCtx = self.uploadTextureCtx_;
        }

        if (readable) {
            RefreshFullRangeUmaTextureCoherency(
                *self.device_.Get(), *cachedTex, cohEntry, probeVa, ctx.minResidentMip,
                fullDigest, ctx.isEagerPath ? false : xcrdapiDirty,
                curCohFrame, epochUpdate, reuploadFn, reuploadCtx);
            return;
        }

        const bool needPartialUpgrade =
            ctx.isEagerPath || !cohEntry.uploaded ||
            (cohEntry.minUploadedMip > ctx.minResidentMip) || xcrdapiDirty;
        if (!needPartialUpgrade) {
            return;
        }
        ScarlettTextureLayout cohLayout{};
        if (pc_compat::ComputeScarlettTextureLayout(cohEntry.resolvedScarlettDesc, cohLayout) != S_OK ||
            cohLayout.MinResidentBytes() == 0u) {
            return;
        }
        UINT64 minProbeVa = 0ull;
        bool minReadable = false;
        ResolveUmaProbeAddressWithAlias(
            cohEntry.titleAddr, static_cast<size_t>(cohLayout.MinResidentBytes()),
            minProbeVa, minReadable);

        if (ctx.isEagerPath) {
            const bool isPoolBHit = IsPoolBStreamingAddress(cohEntry.titleAddr);
            if (!isPoolBHit && ctx.minResidentMip == 0u && minReadable) {
                uint64_t curLo = 0ull;
                uint64_t curHi = 0ull;
                if (SafeHashUmaBytes128(
                        minProbeVa, static_cast<UINT64>(cohLayout.MinResidentBytes()),
                        fullDigest, curLo, curHi)) {
                    const bool needsReupload =
                        (cohEntry.minUploadedMip > 0u) ||
                        !cohEntry.hasDigest ||
                        (curLo != cohEntry.digestLo) ||
                        (curHi != cohEntry.digestHi);
                    if (needsReupload) {
                        std::vector<std::byte> safeCopy;
                        if (ReadUmaMemorySafe(minProbeVa, cohLayout.totalSizeBytes, safeCopy)) {
                            HRESULT reuploadHr = E_FAIL;
                            if (reuploadFn) {
                                reuploadHr = reuploadFn(
                                    reuploadCtx, *self.device_.Get(), *cachedTex,
                                    cohEntry.resolvedScarlettDesc, safeCopy.data());
                                if (cohEntry.uploaded && reuploadHr == S_FALSE &&
                                    reuploadFn == &ScarlettUmaUploader::UploadTextureCallback &&
                                    reuploadCtx != nullptr) {
                                    reuploadHr = static_cast<ScarlettUmaUploader*>(reuploadCtx)->UploadTextureNow(
                                        *cachedTex, cohEntry.resolvedScarlettDesc, safeCopy.data(),
                                        D3D12_RESOURCE_STATE_COMMON, false);
                                }
                            }
                            if (SUCCEEDED(reuploadHr)) {
                                UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                                    cachedTex, true, curLo, curHi, 0u,
                                    (reuploadHr == S_OK || cohEntry.uploaded), curCohFrame);
                            }
                        }
                    } else if (curCohFrame != 0ull && curCohFrame != cohEntry.lastCheckedFrame) {
                        UmaTextureCoherencyCache::Instance().NoteCheckedFrame(cachedTex, curCohFrame);
                    }
                }
            } else if (cohEntry.minUploadedMip > ctx.minResidentMip || !cohEntry.hasDigest) {
                const UINT newMinMip = minReadable
                    ? 0u
                    : ((ctx.minResidentMip > 0u) ? ctx.minResidentMip : 1u);
                UploadPartialResidentUmaMipsCoherency(
                    *cachedTex, cohEntry, cohLayout, minProbeVa, ctx.minResidentMip, newMinMip,
                    fullDigest, /*allowZeroWhenPreviouslyUploaded=*/true,
                    /*requireDigestChangeCheck=*/true, curCohFrame, UINT64_MAX,
                    reuploadFn, reuploadCtx);
            }
            return;
        }

        const UINT newMinMip = (ctx.minResidentMip > 0u) ? ctx.minResidentMip : 1u;
        const bool mip0Readable =
            (ctx.minResidentMip == 0u) && IsMip0ReadableAcrossSlices(cohLayout, cohEntry.titleAddr);
        const UINT effectiveNewMinMip = mip0Readable ? 0u : newMinMip;
        UploadPartialResidentUmaMipsCoherency(
            *cachedTex, cohEntry, cohLayout, minProbeVa, ctx.minResidentMip, effectiveNewMinMip,
            fullDigest, /*allowZeroWhenPreviouslyUploaded=*/false,
            /*requireDigestChangeCheck=*/false, curCohFrame, ctx.curXcrdapiEpoch,
            reuploadFn, reuploadCtx);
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

    // Unified first-materialization + initial upload engine shared by eager
    // TryMaterializeUmaTexture and lazy MaterializeDeferredUmaTextureAndUpload.
    static HRESULT CreateAndUploadNewTexture(
        ScarlettSrvBackingResolver& self,
        const NewTextureRequest& req,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outTex) noexcept
    {
        outTex.Reset();
        const bool isBcCreateFmt = IsBlockCompressedFormat(req.createFmt);
        UINT64 readableAddr = req.initialReadableAddr;
        bool isReservedStreaming = req.initialReservedStreaming;
        UINT allocatedBaseMip = 0u;
        UINT64 probedBaseVa = readableAddr;
        bool anyMipMapped = !isReservedStreaming;
        UINT64 heldBytes = static_cast<UINT64>(req.layout.totalSizeBytes);
        ProbeMipOnDemandActiveBase(
            req.layout, req.expectedDim, req.resWidth, req.resHeight, isBcCreateFmt,
            req.titleAddr, req.minResidentMip,
            allocatedBaseMip, probedBaseVa, anyMipMapped, &heldBytes);
        if (anyMipMapped && probedBaseVa != 0ull) {
            readableAddr = probedBaseVa;
            isReservedStreaming = false;
        } else if (!anyMipMapped) {
            isReservedStreaming = true;
        }
        if (req.clampOnlyForProductionUploader && allocatedBaseMip > 0u &&
            !(req.customUploader == &ScarlettUmaUploader::UploadTextureCallback && req.customCtx != nullptr)) {
            allocatedBaseMip = 0u;
            heldBytes = static_cast<UINT64>(req.layout.totalSizeBytes);
        }

        if (req.allowDeadPoolRevive) {
            Microsoft::WRL::ComPtr<ID3D12Resource> revivedTex;
            UINT64 revivedVramBytes = 0ull;
            UINT revivedBaseMip = 0u;
            UmaTextureCoherencyEntry revivedCoh{};
            if (DeferredTextureReclaimPool::Instance().TryReviveExact(
                    &self, req.lookupKey, allocatedBaseMip, revivedTex, revivedVramBytes,
                    revivedBaseMip, revivedCoh) &&
                revivedTex) {
                const UINT64 revivedHeldBytes = ComputeHeldBytesForBaseMip(req.layout, revivedBaseMip);
                self.InsertOrReuseUmaTexture(
                    req.key, std::move(revivedTex), revivedVramBytes, req.isPinned,
                    MakeUmaTextureMeta(
                        req.titleAddr, static_cast<UINT64>(req.layout.totalSizeBytes),
                        revivedHeldBytes, revivedBaseMip, req.resolvedScarlettDesc),
                    outTex);
                if (outTex) {
                    std::shared_ptr<ScarlettVramBudget> revBudget;
                    {
                        std::lock_guard<std::mutex> lock(self.mutex_);
                        revBudget = self.vramBudget_;
                    }
                    if (revBudget && revivedVramBytes > 0ull) {
                        revBudget->RecordSrvTextureFree(revivedVramBytes);
                    }
                    revivedCoh.allocatedBaseMip = revivedBaseMip;
                    revivedCoh.wantedBaseMip = (std::min)(revivedCoh.wantedBaseMip, req.minResidentMip);
                    revivedCoh.heldBytes = revivedHeldBytes;
                    UmaTextureCoherencyCache::Instance().Upsert(outTex.Get(), revivedCoh);
                    const CoherencyRefreshContext cohCtx{
                        req.lookupKey, req.expectedDim, req.resWidth, req.resHeight,
                        req.resDepthOrArray, req.effectiveMips, req.createFmt, isBcCreateFmt,
                        req.minResidentMip, req.curXcrdapiEpoch,
                        /*allowInlineMipUpgrade=*/true, /*isEagerPath=*/false};
                    RefreshCachedCoherency(self, outTex, cohCtx);
                    UmaTextureCoherencyEntry postReviveCoh{};
                    if (UmaTextureCoherencyCache::Instance().Lookup(outTex.Get(), postReviveCoh) &&
                        (postReviveCoh.allocatedBaseMip > req.minResidentMip || !postReviveCoh.uploaded ||
                         postReviveCoh.minUploadedMip > req.minResidentMip)) {
                        UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                            MakeStreamingRecheckEntry(
                                &self, outTex.Get(), req.titleAddr,
                                static_cast<UINT64>(req.layout.totalSizeBytes), req.lookupKey,
                                req.minResidentMip, postReviveCoh.allocatedBaseMip,
                                req.curXcrdapiEpoch, QueryXMemMappingGenerationSrv(),
                                ::GetTickCount64(), isBcCreateFmt, postReviveCoh.heldBytes,
                                /*postUploadWatch=*/false, 0ull));
                    }
                    return S_OK;
                }
            }
        }

        D3D12_RESOURCE_DESC nativeDesc{};
        nativeDesc.Dimension = req.expectedDim;
        nativeDesc.Alignment = 0ull;
        nativeDesc.Width = req.resWidth;
        nativeDesc.Height = req.resHeight;
        nativeDesc.DepthOrArraySize = req.resDepthOrArray;
        nativeDesc.MipLevels = req.effectiveMips;
        nativeDesc.Format = req.createFmt;
        nativeDesc.SampleDesc = {1u, 0u};
        nativeDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        nativeDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
        const D3D12_RESOURCE_DESC allocNativeDesc = (allocatedBaseMip > 0u)
            ? MakeMipClampedScarlettDesc(nativeDesc, allocatedBaseMip)
            : nativeDesc;

        const D3D12_RESOURCE_ALLOCATION_INFO allocInfo =
            self.device_->GetResourceAllocationInfo(0u, 1u, &allocNativeDesc);
        if (allocInfo.SizeInBytes == UINT64_MAX || allocInfo.SizeInBytes == 0ull) {
            if (req.outFailureStage) *req.outFailureStage = "invalid_alloc_info";
            return E_INVALIDARG;
        }
        const UINT64 vramBytes = allocInfo.SizeInBytes;
        if (req.outFailureVramBytes) *req.outFailureVramBytes = vramBytes;
        UINT64 effectiveMaxTexBytes = self.maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
        {
            std::shared_ptr<ScarlettVramBudget> capBudget;
            {
                std::lock_guard<std::mutex> lock(self.mutex_);
                capBudget = self.vramBudget_;
            }
            if (capBudget) {
                const UINT64 dynamicCap = capBudget->ComputeDynamicSrvTextureCapBytes(/*forceDxgiRefresh=*/false);
                if (dynamicCap >= ScarlettSrvBackingResolver::kMaxSingleUmaTextureBytes &&
                    dynamicCap != effectiveMaxTexBytes) {
                    self.SetMaxUmaTextureBytes(dynamicCap);
                    effectiveMaxTexBytes = dynamicCap;
                }
            }
        }
        if (vramBytes == 0ull ||
            vramBytes > ScarlettSrvBackingResolver::kMaxSingleUmaTextureBytes ||
            vramBytes > effectiveMaxTexBytes) {
            if (req.outFailureStage) *req.outFailureStage = "oversized_vram";
            return E_OUTOFMEMORY;
        }

        if (self.liveUmaTextureBytes_.load(std::memory_order_relaxed) + vramBytes > effectiveMaxTexBytes) {
            const UINT64 hysteresisCap = ScarlettVramBudget::ComputeReclaimTrimTargetBytes(effectiveMaxTexBytes);
            const UINT64 trimTarget = hysteresisCap > vramBytes ? hysteresisCap - vramBytes : 1ull;
            if (self.TrimUmaTexturesTo(trimTarget) > 0ull) {
                self.DrainRetiredResources();
            }
        }

        const bool isPoolBStreaming = IsPoolBStreamingAddress(req.titleAddr);
        const bool needFullRangeCheck =
            !isReservedStreaming && allocatedBaseMip == 0u && req.minResidentMip == 0u &&
            (isPoolBStreaming || req.customUploader != nullptr);
        const auto fullProbe = needFullRangeCheck
            ? pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(
                  readableAddr, static_cast<size_t>(req.layout.totalSizeBytes))
            : pc_compat::uma_upload::UmaRangeProbeResult{};
        const bool fullRangeCommitted = needFullRangeCheck && fullProbe.readable;
        if (fullRangeCommitted && fullProbe.cpuVa != 0ull) {
            readableAddr = fullProbe.cpuVa;
        }
        const bool deferMipClampedUpload = !isReservedStreaming &&
            (allocatedBaseMip > 0u || req.minResidentMip > 0u || (isPoolBStreaming && !fullRangeCommitted));
        const bool preferCommittedZeroInit =
            isReservedStreaming || (allocatedBaseMip == 0u && deferMipClampedUpload);
        bool needsZeroClear = false;
        bool revivedByDescFromDeadPool = false;
        UINT64 revivedByDescBytes = 0ull;
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        if (req.allowDeadPoolRevive && !preferCommittedZeroInit &&
            DeferredTextureReclaimPool::Instance().TryReviveByNativeDesc(
                &self, self.device_.Get(), allocNativeDesc, created, revivedByDescBytes) &&
            created) {
            uma_upload::NotifySubresourceDedupInvalidated(created.Get());
            needsZeroClear = true;
            revivedByDescFromDeadPool = true;
        } else {
            const HRESULT createHr = self.CreateUmaTextureWithOomRetry(
                allocNativeDesc, created, &allocInfo, preferCommittedZeroInit, &needsZeroClear);
            if (FAILED(createHr) || !created) {
                if (req.outFailureStage) *req.outFailureStage = "create_resource";
                return FAILED(createHr) ? createHr : E_FAIL;
            }
        }

        HRESULT uploadHr = (isReservedStreaming || deferMipClampedUpload) ? S_OK : E_FAIL;
        UINT uploadedMinMip = UINT_MAX;
        bool uploadedAny = false;
        bool hasInitDigest = false;
        uint64_t initDigestLo = 0ull;
        uint64_t initDigestHi = 0ull;
        const bool fullDigest = ShouldUseFullUmaTextureDigest(
            static_cast<UINT64>(req.layout.totalSizeBytes), req.resolvedScarlettDesc.Format,
            req.isPinned, true);
        if (!isReservedStreaming && allocatedBaseMip > 0u) {
            uploadHr = UploadUmaTextureAtBaseMip(
                *self.device_.Get(), req.customUploader, req.customCtx,
                req.resolvedScarlettDesc, req.layout, *created.Get(),
                allocatedBaseMip, readableAddr, !needsZeroClear);
            if (needsZeroClear && uploadHr == S_FALSE) {
                uploadHr = UploadUmaTextureAtBaseMip(
                    *self.device_.Get(), req.customUploader, req.customCtx,
                    req.resolvedScarlettDesc, req.layout, *created.Get(),
                    allocatedBaseMip, readableAddr, false);
            }
            if (SUCCEEDED(uploadHr)) {
                uploadedMinMip = allocatedBaseMip;
                uploadedAny = (uploadHr == S_OK);
            }
        } else if (!isReservedStreaming && !deferMipClampedUpload && req.customUploader) {
            uploadHr = self.UploadInitialUmaTexture(
                req.customUploader, req.customCtx, *created.Get(), req.resolvedScarlettDesc,
                req.layout, readableAddr, fullRangeCommitted, fullDigest, needsZeroClear,
                hasInitDigest, initDigestLo, initDigestHi, uploadedAny);
            if (SUCCEEDED(uploadHr)) {
                uploadedMinMip = 0u;
            }
        } else if (!isReservedStreaming && deferMipClampedUpload &&
                   req.customUploader == &ScarlettUmaUploader::UploadTextureCallback &&
                   req.customCtx != nullptr) {
            std::vector<std::byte> residentBuf;
            bool anyNonZero = false;
            if (ReadResidentMipsIntoBuffer(
                    req.layout, readableAddr, req.minResidentMip, residentBuf, anyNonZero) &&
                anyNonZero) {
                const HRESULT partHr = req.customUploader(
                    req.customCtx, *self.device_.Get(), *created.Get(),
                    req.resolvedScarlettDesc, residentBuf.data());
                if (SUCCEEDED(partHr)) {
                    uploadedMinMip = (req.minResidentMip > 0u) ? req.minResidentMip : 1u;
                    uploadedAny = (partHr == S_OK);
                }
            }
        }
        if (FAILED(uploadHr)) {
            if (revivedByDescFromDeadPool && revivedByDescBytes > 0ull) {
                std::shared_ptr<ScarlettVramBudget> failBudget;
                {
                    std::lock_guard<std::mutex> lock(self.mutex_);
                    failBudget = self.vramBudget_;
                }
                created.Reset();
                if (failBudget) {
                    failBudget->RecordSrvTextureFree(revivedByDescBytes);
                }
            }
            if (req.outFailureStage) *req.outFailureStage = "upload_failed";
            return uploadHr;
        }

        self.InsertOrReuseUmaTexture(
            req.key, std::move(created), vramBytes, req.isPinned,
            MakeUmaTextureMeta(
                req.titleAddr, static_cast<UINT64>(req.layout.totalSizeBytes),
                heldBytes, allocatedBaseMip, req.resolvedScarlettDesc),
            outTex);
        if (!outTex) {
            return E_FAIL;
        }
        if (revivedByDescFromDeadPool && revivedByDescBytes > 0ull) {
            std::shared_ptr<ScarlettVramBudget> revBudget;
            {
                std::lock_guard<std::mutex> lock(self.mutex_);
                revBudget = self.vramBudget_;
            }
            if (revBudget) {
                revBudget->RecordSrvTextureFree(revivedByDescBytes);
            }
        }

        const UINT64 initFrame = UmaTextureRecencyTracker::Instance().CurrentFrame();
        const uint64_t initXcrdapiEpoch = (req.curXcrdapiEpoch != 0ull)
            ? req.curXcrdapiEpoch
            : XcrdapiDirtyRangeTracker::Instance().CurrentEpoch();
        const UINT64 initXmemGen = QueryXMemMappingGenerationSrv();
        UmaTextureCoherencyCache::Instance().Upsert(
            outTex.Get(),
            UmaTextureCoherencyEntry{
                req.titleAddr,
                static_cast<UINT64>(req.layout.totalSizeBytes),
                initDigestLo,
                initDigestHi,
                uploadedMinMip,
                uploadedAny,
                hasInitDigest,
                req.isPinned,
                req.resolvedScarlettDesc,
                initFrame,
                allocatedBaseMip,
                initXcrdapiEpoch,
                initXmemGen,
                req.minResidentMip,
                heldBytes});
        const bool needsActiveRecheck =
            (allocatedBaseMip > req.minResidentMip) || !uploadedAny || (uploadedMinMip > req.minResidentMip);
        if (needsActiveRecheck || isPoolBStreaming) {
            UmaStreamingRecheckRegistry::Instance().RegisterOrUpdate(
                MakeStreamingRecheckEntry(
                    &self, outTex.Get(), req.titleAddr,
                    static_cast<UINT64>(req.layout.totalSizeBytes), req.lookupKey,
                    req.minResidentMip, allocatedBaseMip, initXcrdapiEpoch, initXmemGen,
                    ::GetTickCount64(), isBcCreateFmt, heldBytes, !needsActiveRecheck, initFrame));
        }
        return S_OK;
    }
};

} // namespace srv_backing

UINT64 ScarlettSrvBackingResolver::TrimUmaTexturesTo(UINT64 targetBytes) noexcept
{
    TextureEvictionFn evictionFn = nullptr;
    void* evictionCtx = nullptr;
    std::shared_ptr<ScarlettVramBudget> budget;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> evictedKeepAlive;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedRetired;
    UINT64 evictedBytes = 0ull;
    UINT64 droppedTexBytes = 0ull;
    UINT64 droppedBufBytes = 0ull;
    const bool flush = targetBytes == 0ull;
    if (!flush && (LiveUmaTextureBytes() <= targetBytes ||
        !srv_backing::PlacedUmaTextureHeapPool::Instance().TryAcquireColdTrimSlot(device_.Get()))) {
        return 0ull;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        evictionFn = textureEvictionFn_;
        evictionCtx = textureEvictionCtx_;
        budget = vramBudget_;

        const auto& recency = srv_backing::UmaTextureRecencyTracker::Instance();
        const UINT64 curFrame = recency.CurrentFrame();
        const bool useRecencyGuard = !flush && curFrame != 0ull;
        UINT64 evictionLimit = UINT64_MAX;
        if (!flush) {
            const auto stats = budget ? budget->SnapshotStats() : ScarlettVramBudget::Stats{};
            const UINT64 referenceBudget = stats.dxgiLocalBudgetBytes > 0ull
                ? stats.dxgiLocalBudgetBytes : stats.targetL1Bytes;
            const UINT64 baseFloor = budget
                ? budget->ComputeSrvWorkingSetFloorBytes()
                : (stats.isUma ? ScarlettVramBudget::kUmaSrvMinCapBytes
                               : ScarlettVramBudget::kDiscreteSrvMinCapBytes);
            // Use the live budget's existing minimum under severe pressure and
            // retain up to one eighth of the local budget when headroom permits.
            const UINT64 otherLocalBytes = stats.dxgiLocalUsageBytes > stats.liveSrvTexL1Bytes
                ? stats.dxgiLocalUsageBytes - stats.liveSrvTexL1Bytes : 0ull;
            const UINT64 textureRoom = referenceBudget > otherLocalBytes
                ? referenceBudget - otherLocalBytes : 0ull;
            const UINT64 floor = referenceBudget > 0ull
                ? (std::min)(referenceBudget / 8ull, (std::max)(baseFloor, textureRoom))
                : (budget ? baseFloor : 0ull);
            const UINT64 keepBytes = (std::max)(targetBytes, floor);
            const UINT64 eligibleBytes = umaTextureBytes_ > keepBytes ? umaTextureBytes_ - keepBytes : 0ull;
            evictionLimit = (std::min)(eligibleBytes, ScarlettVramBudget::kColdTrimHighPressureStepBytes);
        }

        auto evictTailOnce = [&](const auto& vit) noexcept {
            const UmaTextureKey victimKey = umaTextureLru_.back();
            umaTextureLru_.pop_back();
            if (vit != umaTextures_.end()) {
                const UINT64 victimBytes = vit->second.bytes;
                umaTextureBytes_ = (umaTextureBytes_ >= victimBytes)
                    ? (umaTextureBytes_ - victimBytes)
                    : 0ull;
                evictedBytes += victimBytes;
                Microsoft::WRL::ComPtr<ID3D12Resource> victimRes = std::move(vit->second.resource);
                umaTextures_.erase(vit);
                if (victimRes) {
                    const srv_backing::UmaTextureLookupKey victimLk{
                        this, victimKey.address, victimKey.dimension, victimKey.width,
                        victimKey.height, victimKey.depthOrArray, victimKey.mipLevels,
                        victimKey.createFormat, victimKey.scarlettFormat, victimKey.layout};
                    srv_backing::UmaTextureShardedReadCache::Instance().EraseIfMatch(victimLk, victimRes.Get());
                    srv_backing::UmaTextureMetaByNativeCache::Instance().EraseIfMatch(
                        umaTextureResolverEpoch_.load(std::memory_order_relaxed), victimRes.Get());
                    srv_backing::UmaTextureCoherencyCache::Instance().Erase(victimRes.Get());
                    srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(victimRes.Get());
                    uma_upload::NotifySubresourceDedupInvalidated(victimRes.Get());
                    umaTexturesByNative_.erase(victimRes.Get());
                    umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
                    umaTextureEvictions_.fetch_add(1u, std::memory_order_relaxed);
                    if (evictionFn) {
                        try {
                            evictedKeepAlive.push_back(victimRes);
                        } catch (...) {
                        }
                    }
                    // Pressure trims bypass the resurrection cache. Existing command-list
                    // and fence references still own resources needed by queued GPU work.
                    RetireResourceLocked(std::move(victimRes), victimBytes, /*isTexture=*/true,
                                         &droppedRetired, &droppedTexBytes, &droppedBufBytes);
                }
            }
        };

        constexpr size_t kMaxPressureCandidates = 4096u;
        size_t passRemaining = flush ? umaTextureLru_.size()
            : (std::min)(umaTextureLru_.size(), kMaxPressureCandidates);
        while (passRemaining > 0u && evictedBytes < evictionLimit) {
            --passRemaining;
            const auto vit = umaTextures_.find(umaTextureLru_.back());
            if (vit != umaTextures_.end() && !flush &&
                (vit->second.bytes > evictionLimit - evictedBytes ||
                 (useRecencyGuard && recency.IsRecentlyTouched(
                     vit->second.resource.Get(), curFrame,
                     srv_backing::UmaTextureRecencyTracker::kDefaultRecencyWindowFrames)))) {
                umaTextureLru_.splice(
                    umaTextureLru_.begin(), umaTextureLru_, std::prev(umaTextureLru_.end()));
                continue;
            }
            evictTailOnce(vit);
        }
        liveUmaTextureBytes_.store(umaTextureBytes_, std::memory_order_release);
        liveCommittedUmaTextureBytes_.store(umaTextureBytes_ + retiredTextureBytes_, std::memory_order_relaxed);
    }
    if (evictionFn) {
        for (const auto& evictedRes : evictedKeepAlive) {
            if (evictedRes) {
                evictionFn(evictionCtx, evictedRes.Get());
            }
        }
    }
    if (flush) {
        srv_backing::DeferredTextureReclaimPool::Instance().DrainForOwner(
            this, droppedRetired, droppedTexBytes);
    }
    // Physically release any retired ring overflow BEFORE subtracting from ScarlettVramBudget.
    evictedKeepAlive.clear();
    droppedRetired.clear();
    if (droppedTexBytes > 0ull) {
        auto& pool = srv_backing::PlacedUmaTextureHeapPool::Instance();
        pool.PruneExpired(device_.Get());
        pool.ClearOomCooldownsOnFreedBytes(device_.Get(), droppedTexBytes);
    }
    if (budget) {
        if (droppedTexBytes > 0ull) {
            budget->RecordSrvTextureFree(droppedTexBytes);
        }
        if (droppedBufBytes > 0ull) {
            budget->RecordStagingFree(droppedBufBytes);
        }
    }
    return evictedBytes;
}

UINT64 ScarlettSrvBackingResolver::DrainRetiredResources() noexcept
{
    std::deque<RetiredResource> toRelease;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> deadToRelease;
    std::shared_ptr<ScarlettVramBudget> budget;
    UINT64 drainedBytes = 0ull;
    UINT64 drainedTexBytes = 0ull;
    UINT64 drainedBufBytes = 0ull;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        budget = vramBudget_;
        drainedBytes = retiredBytes_;
        drainedTexBytes = retiredTextureBytes_;
        drainedBufBytes = retiredBufferBytes_;
        toRelease.swap(retiredResources_);
        retiredBytes_ = 0ull;
        retiredTextureBytes_ = 0ull;
        retiredBufferBytes_ = 0ull;
        liveCommittedUmaTextureBytes_.store(umaTextureBytes_, std::memory_order_relaxed);
    }
    UINT64 drainedDeadTexBytes = 0ull;
    srv_backing::DeferredTextureReclaimPool::Instance().DrainForOwner(
        this, deadToRelease, drainedDeadTexBytes);
    drainedTexBytes += drainedDeadTexBytes;
    drainedBytes += drainedDeadTexBytes;
    toRelease.clear();
    deadToRelease.clear();
    {
        auto& pool = srv_backing::PlacedUmaTextureHeapPool::Instance();
        pool.PruneExpired(device_.Get());
        pool.ClearOomCooldownsOnFreedBytes(device_.Get(), drainedTexBytes);
    }
    if (budget) {
        if (drainedTexBytes > 0ull) {
            budget->RecordSrvTextureFree(drainedTexBytes);
        }
        if (drainedBufBytes > 0ull) {
            budget->RecordStagingFree(drainedBufBytes);
        }
    }
    return drainedBytes;
}

ScarlettSrvBackingResolver::~ScarlettSrvBackingResolver() noexcept
{
    srv_backing::CpuUmaPurgeRegistry::Instance().Unregister(this);
    srv_backing::StreamingRecheckResolverRegistry::Instance().Unregister(this);
    srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByOwner(this);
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
    std::shared_ptr<ScarlettVramBudget> budget;
    UINT64 releaseTexBytes = 0ull;
    UINT64 releaseInternalL1Bytes = 0ull;
    UINT64 releaseBufBytes = 0ull;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, srv_backing::kCbvRingMaxSlabs> oldCbvSlabs{};
    std::map<UmaBufferKey, UmaBufferCacheNode> oldUmaBuffers;
    std::map<UmaTextureKey, UmaTextureCacheNode> oldUmaTextures;
    std::deque<RetiredResource> oldRetired;
    Microsoft::WRL::ComPtr<ID3D12Resource> oldFallback;
    Microsoft::WRL::ComPtr<ID3D12Resource> oldTagBuf;
    std::map<PlaceholderKey, Microsoft::WRL::ComPtr<ID3D12Resource>> oldPlaceholders;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> oldDeadTextures;
    UINT64 releaseDeadTexBytes = 0ull;
    srv_backing::DeferredTextureReclaimPool::Instance().DrainForOwner(
        this, oldDeadTextures, releaseDeadTexBytes);
    {
        std::unique_lock<std::shared_mutex> cbvLock(cbvStagingMutex_);
        srv_backing::CbvRingState* state = cbvState_.get();
        for (size_t i = 0u; i < srv_backing::kCbvRingMaxSlabs; ++i) {
            std::byte* mapped = state ? state->slabMapped[i].exchange(nullptr, std::memory_order_acq_rel) : nullptr;
            if (state) {
                state->slabGpuBase[i].store(0ull, std::memory_order_relaxed);
            }
            if (cbvSlabs_[i] && mapped) {
                cbvSlabs_[i]->Unmap(0, nullptr);
            }
            oldCbvSlabs[i] = std::move(cbvSlabs_[i]);
        }
        if (state) {
            state->cursor.store(0ull, std::memory_order_relaxed);
        }
        std::atomic_ref<std::byte*>(cbvRingMapped_).store(nullptr, std::memory_order_release);
    }
    {
        for (auto& shard : placeholderShards_) {
            AcquireSRWLockExclusive(&shard.lock);
        }
        for (auto& shard : placeholderShards_) {
            for (auto& kv : shard.entries) {
                try {
                    oldPlaceholders.emplace(kv.first, std::move(kv.second));
                } catch (...) {
                }
            }
            shard.entries.clear();
        }
        for (size_t i = srv_backing::kPlaceholderShardCount; i > 0u; --i) {
            ReleaseSRWLockExclusive(&placeholderShards_[i - 1u].lock);
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        budget = vramBudget_;
        releaseTexBytes = umaTextureBytes_ + retiredTextureBytes_;
        releaseInternalL1Bytes = cbvRingAccountedL1Bytes_;
        releaseBufBytes = umaUploadBytes_ + retiredBufferBytes_ + cbvRingAccountedL0Bytes_;
        cbvRingAccountedL1Bytes_ = 0ull;
        cbvRingAccountedL0Bytes_ = 0ull;
        bytesMaterializedSinceCapRefresh_ = 0ull;
        lastAllRecentTrimFrame_ = 0ull;
        oldUmaBuffers.swap(umaBuffers_);
        umaBufferLru_.clear();
        umaUploadBytes_ = 0ull;
        liveUmaBufferBytes_.store(0ull, std::memory_order_relaxed);
        oldUmaTextures.swap(umaTextures_);
        umaTextureLru_.clear();
        umaTexturesByNative_.clear();
        umaTextureResolverEpoch_.store(
            srv_backing::g_srvBackingResolverEpoch.fetch_add(1ull, std::memory_order_relaxed),
            std::memory_order_release);
        umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
        umaTextureBytes_ = 0ull;
        pinnedUmaTextureBytes_ = 0ull;
        liveUmaTextureBytes_.store(0ull, std::memory_order_relaxed);
        liveCommittedUmaTextureBytes_.store(0ull, std::memory_order_relaxed);
        oldRetired.swap(retiredResources_);
        retiredBytes_ = 0ull;
        retiredTextureBytes_ = 0ull;
        retiredBufferBytes_ = 0ull;
        oldFallback = std::move(fallbackBuffer_);
        oldTagBuf = std::move(tagBuffer_);
        tagBufferReserved_ = false;
        tagBufIds_.clear();
        tagBufOrder_.clear();
        nextTagBufId_ = 1u;
        nextTagBufIdRaw_ = 1u;
        nextTagBufIdStride48_ = 1u;
        nextTagBufIdStride64_ = 1u;
        tagBufWraparounds_.store(0ull, std::memory_order_relaxed);
        tagBufWrapLogged_.store(false, std::memory_order_relaxed);
    }
    // Purge upload buffer digest entries before dropping COM resources so recycled
    // pointer addresses cannot produce false ABA cache hits.
    auto& bufDigestCache = srv_backing::UmaUploadBufferDigestCache::Instance();
    for (const auto& kv : oldUmaBuffers) {
        if (kv.second.resource) {
            bufDigestCache.Erase(kv.second.resource.Get());
        }
    }
    for (const auto& retired : oldRetired) {
        if (!retired.isTexture && retired.resource) {
            bufDigestCache.Erase(retired.resource.Get());
        }
    }
    // Physically release all COM resources BEFORE subtracting from ScarlettVramBudget.
    for (auto& slab : oldCbvSlabs) {
        slab.Reset();
    }
    oldUmaBuffers.clear();
    oldUmaTextures.clear();
    oldRetired.clear();
    oldDeadTextures.clear();
    oldFallback.Reset();
    oldTagBuf.Reset();
    oldPlaceholders.clear();
    releaseTexBytes += releaseDeadTexBytes;
    {
        auto& pool = srv_backing::PlacedUmaTextureHeapPool::Instance();
        pool.PruneExpired(device_.Get());
        pool.ClearOomCooldownsOnFreedBytes(device_.Get(), releaseTexBytes);
    }
    if (budget) {
        if (releaseTexBytes > 0ull) {
            budget->RecordSrvTextureFree(releaseTexBytes);
        }
        if (releaseInternalL1Bytes > 0ull) {
            budget->RecordPooledGpuUploadFree(releaseInternalL1Bytes);
        }
        if (releaseBufBytes > 0ull) {
            budget->RecordStagingFree(releaseBufBytes);
        }
    }
}

HRESULT ScarlettSrvBackingResolver::CreateUmaTextureWithOomRetry(
    const D3D12_RESOURCE_DESC& nativeDesc,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outCreated,
    const D3D12_RESOURCE_ALLOCATION_INFO* precomputedAllocInfo,
    bool skipPlacedPool,
    bool* outNeedsZeroClear) noexcept
{
    outCreated.Reset();
    if (outNeedsZeroClear) {
        *outNeedsZeroClear = false;
    }
    if (!device_) {
        return E_NOTIMPL;
    }
    auto& pool = srv_backing::PlacedUmaTextureHeapPool::Instance();
    if (pool.IsDeviceRemoved(device_.Get())) {
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    if (!srv_backing::IsValidUmaTextureNativeDesc(nativeDesc)) {
        return E_INVALIDARG;
    }
    if (precomputedAllocInfo != nullptr &&
        (precomputedAllocInfo->SizeInBytes == 0ull ||
         precomputedAllocInfo->SizeInBytes == UINT64_MAX)) {
        return E_INVALIDARG;
    }
    const auto reclaimForOom = [&](UINT64 requestedBytes) noexcept {
        // Release already-retired allocations before choosing any live victims.
        const UINT64 drained = DrainRetiredResources();
        constexpr UINT64 kMaxStep = ScarlettVramBudget::kColdTrimHighPressureStepBytes;
        const UINT64 reclaimGoal = (std::min)(requestedBytes, kMaxStep);
        if (drained >= reclaimGoal) {
            return drained > 0ull;
        }
        const UINT64 step = reclaimGoal - drained;
        const UINT64 liveBytes = LiveUmaTextureBytes();
        const UINT64 target = liveBytes > step ? liveBytes - step : 1ull;
        const UINT64 evicted = TrimUmaTexturesTo(target);
        if (evicted > 0ull) {
            DrainRetiredResources();
        }
        return evicted > 0ull || drained > 0ull;
    };
    bool didOomTrim = false;
    if (!skipPlacedPool) {
        HRESULT placedHr = pool.TryCreatePlacedTexture(
            device_.Get(), nativeDesc, outCreated, precomputedAllocInfo, outNeedsZeroClear);
        if (placedHr == S_OK && outCreated) {
            return S_OK;
        }
        if (srv_backing::IsDeviceRemovedHr(placedHr)) {
            outCreated.Reset();
            if (outNeedsZeroClear) {
                *outNeedsZeroClear = false;
            }
            return placedHr;
        }
        if (placedHr == E_OUTOFMEMORY) {
            if (pool.TryAcquirePanicTrimSlot(device_.Get())) {
                didOomTrim = true;
                if (reclaimForOom(srv_backing::kPlacedUmaPoolHeapBytes)) {
                    placedHr = pool.TryCreatePlacedTexture(
                        device_.Get(), nativeDesc, outCreated, precomputedAllocInfo, outNeedsZeroClear);
                    if (placedHr == S_OK && outCreated) {
                        return S_OK;
                    }
                    if (srv_backing::IsDeviceRemovedHr(placedHr)) {
                        outCreated.Reset();
                        if (outNeedsZeroClear) {
                            *outNeedsZeroClear = false;
                        }
                        return placedHr;
                    }
                }
            }
            outCreated.Reset();
        }
        if (outNeedsZeroClear) {
            *outNeedsZeroClear = false;
        }
    }

    const D3D12_HEAP_PROPERTIES defaultHeap{
        D3D12_HEAP_TYPE_DEFAULT,
        D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN,
        1u,
        1u};
    if (!pool.IsL1CommittedOomCooldownActive(device_.Get())) {
        HRESULT hr = device_->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &nativeDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(outCreated.GetAddressOf()));
        if (SUCCEEDED(hr) && outCreated) {
            return S_OK;
        }
        if (srv_backing::IsDeviceRemovedHr(hr)) {
            pool.MarkDeviceRemoved(device_.Get());
            outCreated.Reset();
            return hr;
        }
        if (hr != E_OUTOFMEMORY) {
            outCreated.Reset();
            return FAILED(hr) ? hr : E_FAIL;
        }

        if (!didOomTrim && pool.TryAcquirePanicTrimSlot(device_.Get())) {
            const UINT64 requestedBytes = precomputedAllocInfo
                ? precomputedAllocInfo->SizeInBytes : srv_backing::kPlacedUmaPoolHeapBytes;
            if (reclaimForOom(requestedBytes)) {
                outCreated.Reset();
                hr = device_->CreateCommittedResource(
                    &defaultHeap, D3D12_HEAP_FLAG_NONE, &nativeDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                    IID_PPV_ARGS(outCreated.GetAddressOf()));
                if (SUCCEEDED(hr) && outCreated) {
                    return S_OK;
                }
                if (srv_backing::IsDeviceRemovedHr(hr)) {
                    pool.MarkDeviceRemoved(device_.Get());
                    outCreated.Reset();
                    return hr;
                }
                if (hr != E_OUTOFMEMORY) {
                    outCreated.Reset();
                    return FAILED(hr) ? hr : E_FAIL;
                }
            }
        }
        pool.NoteL1CommittedOom(device_.Get());
    }

    // Still E_OUTOFMEMORY on L1 DEFAULT: fall back to L0 system-memory CUSTOM heap.
    const D3D12_HEAP_PROPERTIES l0Heap{
        D3D12_HEAP_TYPE_CUSTOM,
        D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE,
        D3D12_MEMORY_POOL_L0,
        1u,
        1u};
    outCreated.Reset();
    const HRESULT l0Hr = device_->CreateCommittedResource(
        &l0Heap, D3D12_HEAP_FLAG_NONE, &nativeDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(outCreated.GetAddressOf()));
    if (SUCCEEDED(l0Hr) && outCreated) {
        return S_OK;
    }
    if (srv_backing::IsDeviceRemovedHr(l0Hr)) {
        pool.MarkDeviceRemoved(device_.Get());
    }
    outCreated.Reset();
    return FAILED(l0Hr) ? l0Hr : E_FAIL;
}

void ScarlettSrvBackingResolver::InsertOrReuseUmaTexture(
    const UmaTextureKey& key,
    Microsoft::WRL::ComPtr<ID3D12Resource>&& created,
    UINT64 vramBytes,
    bool isPinned,
    const UmaTextureMeta& meta,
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
                    if (targetAddr == 0ull || self->umaTextures_.empty()) {
                        return;
                    }
                    UmaTextureKey low{};
                    low.address = targetAddr;
                    auto it = self->umaTextures_.lower_bound(low);
                    while (it != self->umaTextures_.end() && it->first.address == targetAddr) {
                        const UmaTextureKey victimKey = it->first;
                        const UINT64 victimBytes = it->second.bytes;
                        const bool wasPinned = it->second.pinned;
                        if (wasPinned) {
                            self->pinnedUmaTextureBytes_ = (self->pinnedUmaTextureBytes_ >= victimBytes)
                                ? (self->pinnedUmaTextureBytes_ - victimBytes)
                                : 0ull;
                        } else {
                            self->umaTextureLru_.erase(it->second.lruIt);
                        }
                        self->umaTextureBytes_ = (self->umaTextureBytes_ >= victimBytes)
                            ? (self->umaTextureBytes_ - victimBytes)
                            : 0ull;
                        Microsoft::WRL::ComPtr<ID3D12Resource> victimRes = std::move(it->second.resource);
                        it = self->umaTextures_.erase(it);
                        ++purged;
                        if (victimRes) {
                            const srv_backing::UmaTextureLookupKey victimLk{
                                self, victimKey.address, victimKey.dimension, victimKey.width,
                                victimKey.height, victimKey.depthOrArray, victimKey.mipLevels,
                                victimKey.createFormat, victimKey.scarlettFormat, victimKey.layout};
                            srv_backing::UmaTextureShardedReadCache::Instance().EraseIfMatch(
                                victimLk, victimRes.Get());
                            srv_backing::UmaTextureMetaByNativeCache::Instance().EraseIfMatch(
                                self->umaTextureResolverEpoch_.load(std::memory_order_relaxed), victimRes.Get());
                            srv_backing::UmaTextureCoherencyCache::Instance().Erase(victimRes.Get());
                            srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(victimRes.Get());
                            self->umaTexturesByNative_.erase(victimRes.Get());
                            self->umaTextureMetaGeneration_.fetch_add(1ull, std::memory_order_release);
                            self->umaTextureEvictions_.fetch_add(1u, std::memory_order_relaxed);
                            if (self->textureEvictionFn_) {
                                try {
                                    outWork.evictedKeepAlive.push_back(victimRes);
                                } catch (...) {
                                }
                            }
                            self->RetireResourceLocked(
                                std::move(victimRes), victimBytes, /*isTexture=*/true,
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
                    self->liveCommittedUmaTextureBytes_.store(
                        self->umaTextureBytes_ + self->retiredTextureBytes_, std::memory_order_relaxed);
                }
            }
            if (purged > 0u) {
                srv_backing::UmaTextureShardedReadCache::Instance().EraseByAddress(self, addr);
                if (secondaryAddr != 0ull) {
                    srv_backing::UmaTextureShardedReadCache::Instance().EraseByAddress(self, secondaryAddr);
                }
            }
            return purged;
        });
    srv_backing::StreamingRecheckResolverRegistry::Instance().Register(
        this,
        [](void* owner,
           UINT64 curFrameIndex,
           UINT64 curXmemGen,
           UINT64 nowMs,
           std::vector<UINT64>& outRebindTitleVas,
           srv_backing::StreamingRecheckTelemetry& outTelemetry) noexcept {
            auto* self = static_cast<ScarlettSrvBackingResolver*>(owner);
            if (!self || !self->device_ ||
                srv_backing::PlacedUmaTextureHeapPool::Instance().IsDeviceRemoved(self->device_.Get())) {
                return;
            }
            auto& xcrdapiTracker = srv_backing::XcrdapiDirtyRangeTracker::Instance();
            xcrdapiTracker.DrainThrottled();
            const uint64_t curXcrdapiEpoch = xcrdapiTracker.CurrentEpoch();

            constexpr size_t kMaxProbesPerPresent = 256u;
            constexpr size_t kMaxUpgradesPerPresent = 32u;
            constexpr UINT64 kMaxRecheckBudgetMs = 6ull;
            constexpr UINT64 kFallbackReprobeIntervalMs = 100ull;

            std::vector<srv_backing::StreamingRecheckEntry> batch;
            srv_backing::UmaStreamingRecheckRegistry::Instance().CollectBatch(
                self, kMaxProbesPerPresent, batch);
            if (batch.empty()) {
                return;
            }

            const UINT64 effectiveFrame = (curFrameIndex != 0ull)
                ? curFrameIndex
                : srv_backing::UmaTextureRecencyTracker::Instance().CurrentFrame();
            const UINT64 startMs = (nowMs != 0ull) ? nowMs : ::GetTickCount64();
            size_t upgradesDone = 0u;

            for (const auto& entry : batch) {
                const UINT64 curMs = ::GetTickCount64();
                if (upgradesDone >= kMaxUpgradesPerPresent ||
                    (curMs >= startMs && (curMs - startMs) >= kMaxRecheckBudgetMs)) {
                    break;
                }
                srv_backing::UmaTextureCoherencyEntry cohEntry{};
                if (!srv_backing::UmaTextureCoherencyCache::Instance().Lookup(
                        entry.resource, cohEntry) ||
                    cohEntry.totalBytes == 0ull || cohEntry.titleAddr == 0ull) {
                    srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(entry.resource);
                    continue;
                }
                Microsoft::WRL::ComPtr<ID3D12Resource> cachedTexRef;
                if (!srv_backing::UmaTextureShardedReadCache::Instance().Lookup(
                        entry.lookupKey, cachedTexRef) ||
                    cachedTexRef.Get() != entry.resource) {
                    cachedTexRef.Reset();
                    const UmaTextureKey key{
                        entry.lookupKey.address, entry.lookupKey.dimension,
                        entry.lookupKey.width, entry.lookupKey.height,
                        entry.lookupKey.depthOrArray, entry.lookupKey.mipLevels,
                        entry.lookupKey.createFormat, entry.lookupKey.scarlettFormat,
                        entry.lookupKey.layout};
                    std::lock_guard<std::mutex> lock(self->mutex_);
                    const auto it = self->umaTextures_.find(key);
                    if (it != self->umaTextures_.end() && it->second.resource.Get() == entry.resource) {
                        cachedTexRef = it->second.resource;
                    }
                }
                if (!cachedTexRef || cachedTexRef.Get() != entry.resource) {
                    srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(entry.resource);
                    continue;
                }
                const UINT targetBaseMip = (std::min)(entry.minResidentMip, cohEntry.wantedBaseMip);
                const bool targetSatisfied =
                    cohEntry.uploaded &&
                    cohEntry.allocatedBaseMip <= targetBaseMip &&
                    cohEntry.minUploadedMip <= targetBaseMip;
                if (targetSatisfied && !entry.postUploadWatch) {
                    srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(entry.resource);
                    continue;
                }
                const UINT64 heldSpanBytes =
                    (cohEntry.heldBytes > 0ull)
                        ? cohEntry.heldBytes
                        : ((entry.heldBytes > 0ull) ? entry.heldBytes : entry.totalBytes);
                const UINT64 dirtyProbeBytes =
                    (cohEntry.allocatedBaseMip > targetBaseMip) ? entry.totalBytes : heldSpanBytes;
                if (targetSatisfied && entry.postUploadWatch) {
                    if (effectiveFrame != 0ull && entry.nextRecheckFrame != 0ull &&
                        effectiveFrame < entry.nextRecheckFrame) {
                        continue;
                    }
                    const bool watchDirty = IsUmaRangeXcrdapiDirty(
                        xcrdapiTracker, entry.titleAddr, heldSpanBytes,
                        entry.lastProbedXcrdapiEpoch, entry.aliasAddr);
                    if (!watchDirty) {
                        const UINT8 nextLooks = static_cast<UINT8>(entry.recheckLooks + 1u);
                        if (nextLooks >= kPostUploadRecheckDelays.size()) {
                            srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(entry.resource);
                        } else {
                            const UINT64 nextFrame = (effectiveFrame != 0ull)
                                ? (effectiveFrame + kPostUploadRecheckDelays[nextLooks])
                                : 0ull;
                            srv_backing::UmaStreamingRecheckRegistry::Instance().AdvancePostUploadWatch(
                                entry.resource, nextLooks, nextFrame, curXcrdapiEpoch, curXmemGen, curMs);
                        }
                        continue;
                    }
                }
                const bool xcrdapiDirty = IsUmaRangeXcrdapiDirty(
                    xcrdapiTracker, entry.titleAddr, dirtyProbeBytes,
                    entry.lastProbedXcrdapiEpoch, entry.aliasAddr);
                const bool xmemChanged =
                    (curXmemGen != 0ull && curXmemGen != entry.lastProbedXmemGen);
                const bool fallbackElapsed =
                    (entry.lastProbedTickMs == 0ull ||
                     curMs >= entry.lastProbedTickMs + kFallbackReprobeIntervalMs);
                if (!targetSatisfied && !xcrdapiDirty && !xmemChanged && !fallbackElapsed) {
                    continue;
                }

                ++outTelemetry.checks;
                srv_backing::UmaStreamingRecheckRegistry::Instance().UpdateProbedState(
                    entry.resource, curXcrdapiEpoch, curXmemGen, curMs);

                ScarlettTextureLayout fullLayout{};
                if (pc_compat::ComputeScarlettTextureLayout(cohEntry.resolvedScarlettDesc, fullLayout) != S_OK) {
                    continue;
                }
                const D3D12_RESOURCE_DIMENSION expectedDim =
                    static_cast<D3D12_RESOURCE_DIMENSION>(entry.lookupKey.dimension);
                const UINT64 resWidth = static_cast<UINT64>(entry.lookupKey.width);
                const UINT resHeight = entry.lookupKey.height;
                const UINT16 resDepthOrArray = entry.lookupKey.depthOrArray;
                const UINT16 effectiveMips = entry.lookupKey.mipLevels;
                const DXGI_FORMAT createFmt = static_cast<DXGI_FORMAT>(entry.lookupKey.createFormat);

                UINT newBaseMip = cohEntry.allocatedBaseMip;
                UINT64 newResolvedVa = cohEntry.titleAddr;
                bool newAnyMapped = false;
                UINT64 newHeldBytes = heldSpanBytes;
                srv_backing::ProbeMipOnDemandActiveBase(
                    fullLayout, expectedDim, resWidth, resHeight, entry.isBcCreateFmt,
                    cohEntry.titleAddr, targetBaseMip,
                    newBaseMip, newResolvedVa, newAnyMapped, &newHeldBytes);
                if (!newAnyMapped) {
                    continue;
                }

                UploadTextureFn upFn = nullptr;
                void* upCtx = nullptr;
                {
                    std::lock_guard<std::mutex> lock(self->mutex_);
                    upFn = self->uploadTextureFn_;
                    upCtx = self->uploadTextureCtx_;
                }
                if (!upFn) {
                    continue;
                }

                if (cohEntry.allocatedBaseMip > 0u && newBaseMip < cohEntry.allocatedBaseMip) {
                    const srv_backing::UmaTextureLifecycleHelper::ClampedUpgradeRequest upReq{
                        entry.resource, entry.lookupKey, cohEntry, fullLayout,
                        expectedDim, resWidth, resHeight, resDepthOrArray,
                        effectiveMips, createFmt, entry.isBcCreateFmt,
                        targetBaseMip, newBaseMip, newResolvedVa, newHeldBytes,
                        effectiveFrame, curXcrdapiEpoch, curXmemGen, curMs,
                        /*checkMaxTotalBudget=*/true, upFn, upCtx};
                    const auto upOut =
                        srv_backing::UmaTextureLifecycleHelper::TryUpgradeClampedTexture(*self, upReq);
                    if (upOut.swapped) {
                        try {
                            outRebindTitleVas.push_back(cohEntry.titleAddr);
                            const UINT64 rebindAlias =
                                (entry.aliasAddr != 0ull) ? entry.aliasAddr : upOut.distinctAliasVa;
                            if (rebindAlias != 0ull && rebindAlias != cohEntry.titleAddr) {
                                outRebindTitleVas.push_back(rebindAlias);
                            }
                        } catch (...) {
                        }
                        if (upOut.uploadedOk) {
                            ++outTelemetry.upgrades;
                            ++upgradesDone;
                        }
                    }
                    continue;
                } else if (cohEntry.allocatedBaseMip > 0u) {
                    if (!cohEntry.uploaded || xcrdapiDirty) {
                        const HRESULT reupHr = UploadUmaTextureAtBaseMip(
                            *self->device_.Get(), upFn, upCtx,
                            cohEntry.resolvedScarlettDesc, fullLayout,
                            *cachedTexRef.Get(), cohEntry.allocatedBaseMip,
                            newResolvedVa, !cohEntry.uploaded);
                        if (SUCCEEDED(reupHr)) {
                            srv_backing::UmaTextureCoherencyCache::Instance().UpdateIfPresent(
                                cachedTexRef.Get(), false, 0ull, 0ull, cohEntry.allocatedBaseMip,
                                (reupHr == S_OK || cohEntry.uploaded),
                                effectiveFrame, curXcrdapiEpoch);
                            if (reupHr == S_OK) {
                                if (!cohEntry.uploaded) {
                                    ++outTelemetry.upgrades;
                                }
                                ++upgradesDone;
                                if (cohEntry.allocatedBaseMip <= targetBaseMip) {
                                    if (IsPoolBStreamingAddress(cohEntry.titleAddr) && !entry.postUploadWatch) {
                                        const UINT64 nextFrame = (effectiveFrame != 0ull)
                                            ? (effectiveFrame + kPostUploadRecheckDelays[0])
                                            : 0ull;
                                        srv_backing::UmaStreamingRecheckRegistry::Instance().AdvancePostUploadWatch(
                                            entry.resource, 0u, nextFrame, curXcrdapiEpoch, curXmemGen, curMs);
                                    } else if (!entry.postUploadWatch) {
                                        srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(
                                            entry.resource);
                                    } else {
                                        const UINT8 nextLooks = static_cast<UINT8>(entry.recheckLooks + 1u);
                                        if (nextLooks >= kPostUploadRecheckDelays.size()) {
                                            srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(
                                                entry.resource);
                                        } else {
                                            const UINT64 nextFrame = (effectiveFrame != 0ull)
                                                ? (effectiveFrame + kPostUploadRecheckDelays[nextLooks])
                                                : 0ull;
                                            srv_backing::UmaStreamingRecheckRegistry::Instance().AdvancePostUploadWatch(
                                                entry.resource, nextLooks, nextFrame, curXcrdapiEpoch, curXmemGen, curMs);
                                        }
                                    }
                                }
                            }
                        }
                    }
                } else {
                    UINT64 probeVa = 0ull;
                    bool readable = false;
                    srv_backing::ResolveUmaProbeAddressWithAlias(
                        cohEntry.titleAddr, static_cast<size_t>(cohEntry.totalBytes),
                        probeVa, readable);
                    const bool fullDigest = srv_backing::ShouldUseFullUmaTextureDigest(
                        cohEntry.totalBytes, cohEntry.resolvedScarlettDesc.Format,
                        cohEntry.isPinned, cohEntry.uploaded);
                    bool didReupload = false;
                    if (readable) {
                        srv_backing::RefreshFullRangeUmaTextureCoherency(
                            *self->device_.Get(), *cachedTexRef.Get(), cohEntry, probeVa,
                            targetBaseMip, fullDigest, !cohEntry.uploaded || xcrdapiDirty,
                            effectiveFrame, curXcrdapiEpoch, upFn, upCtx, &didReupload);
                        if (didReupload) {
                            if (IsPoolBStreamingAddress(cohEntry.titleAddr) && !entry.postUploadWatch) {
                                const UINT64 nextFrame = (effectiveFrame != 0ull)
                                    ? (effectiveFrame + kPostUploadRecheckDelays[0])
                                    : 0ull;
                                srv_backing::UmaStreamingRecheckRegistry::Instance().AdvancePostUploadWatch(
                                    cachedTexRef.Get(), 0u, nextFrame, curXcrdapiEpoch, curXmemGen, curMs);
                            } else {
                                srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(
                                    cachedTexRef.Get());
                            }
                            ++outTelemetry.upgrades;
                            ++upgradesDone;
                        }
                    } else if (fullLayout.MinResidentBytes() > 0u) {
                        UINT64 minProbeVa = 0ull;
                        bool minUnusedReadable = false;
                        srv_backing::ResolveUmaProbeAddressWithAlias(
                            cohEntry.titleAddr, static_cast<size_t>(fullLayout.MinResidentBytes()),
                            minProbeVa, minUnusedReadable);
                        const bool mip0Readable =
                            (targetBaseMip == 0u) &&
                            IsMip0ReadableAcrossSlices(fullLayout, cohEntry.titleAddr);
                        const UINT newMinMip = mip0Readable
                            ? 0u
                            : ((targetBaseMip > 0u) ? targetBaseMip : 1u);
                        srv_backing::UploadPartialResidentUmaMipsCoherency(
                            *cachedTexRef.Get(), cohEntry, fullLayout, minProbeVa,
                            targetBaseMip, newMinMip, fullDigest,
                            /*allowZeroWhenPreviouslyUploaded=*/false,
                            /*requireDigestChangeCheck=*/false,
                            effectiveFrame, curXcrdapiEpoch, upFn, upCtx, &didReupload);
                        if (didReupload) {
                            if (newMinMip <= targetBaseMip) {
                                srv_backing::UmaStreamingRecheckRegistry::Instance().EraseByResource(
                                    cachedTexRef.Get());
                            }
                            ++outTelemetry.upgrades;
                            ++upgradesDone;
                        }
                    }
                }
            }
        });
    const srv_backing::UmaTextureLookupKey lookupKey{
        this, key.address, key.dimension, key.width, key.height,
        key.depthOrArray, key.mipLevels, key.createFormat, key.scarlettFormat, key.layout};
    bool sidecarAttached = false;
    const UINT64 ownerEpochForHook = umaTextureResolverEpoch_.load(std::memory_order_acquire);
    if (created) {
        Microsoft::WRL::ComPtr<srv_backing::UmaTextureSidecarHook> hook;
        hook.Attach(new (std::nothrow) srv_backing::UmaTextureSidecarHook(
            lookupKey, ownerEpochForHook, created.Get()));
        if (hook && SUCCEEDED(created->SetPrivateDataInterface(
                        srv_backing::kUmaTextureSidecarGuid, hook.Get()))) {
            sidecarAttached = true;
        } else {
            srv_backing::g_umaSidecarAttachFailures.fetch_add(1u, std::memory_order_relaxed);
        }
    }
    std::shared_ptr<ScarlettVramBudget> budget;
    bool insertedNewTexture = false;
    bool needCapRefresh = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        budget = vramBudget_;
        const auto it = umaTextures_.find(key);
        if (it != umaTextures_.end()) {
            if (!it->second.pinned && it->second.lruIt != umaTextureLru_.begin()) {
                umaTextureLru_.splice(umaTextureLru_.begin(), umaTextureLru_, it->second.lruIt);
            }
            srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(it->second.resource.Get());
            outTex = it->second.resource;
        } else {
            const bool pinEntry = isPinned &&
                (pinnedUmaTextureBytes_ <= maxPinnedUmaTextureBytes_) &&
                (vramBytes <= maxPinnedUmaTextureBytes_ - pinnedUmaTextureBytes_);
            try {
                if (pinEntry) {
                    umaTextures_.emplace(key, UmaTextureCacheNode{created, vramBytes, umaTextureLru_.end(), true});
                } else {
                    umaTextureLru_.push_front(key);
                    umaTextures_.emplace(key, UmaTextureCacheNode{created, vramBytes, umaTextureLru_.begin(), false});
                }
                try {
                    umaTexturesByNative_[created.Get()] = meta;
                } catch (...) {
                }
                if (pinEntry) {
                    pinnedUmaTextureBytes_ += vramBytes;
                }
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
                    !(umaTextureLru_.front() < key) && !(key < umaTextureLru_.front())) {
                    umaTextureLru_.pop_front();
                }
            }
            liveUmaTextureBytes_.store(umaTextureBytes_, std::memory_order_release);
            liveCommittedUmaTextureBytes_.store(umaTextureBytes_ + retiredTextureBytes_, std::memory_order_relaxed);
            outTex = std::move(created);
        }
    }
    if (budget && insertedNewTexture && vramBytes > 0ull) {
        budget->RecordSrvTextureAlloc(vramBytes);
    }
    if (needCapRefresh && budget) {
        const UINT64 dynamicCap = budget->ComputeDynamicSrvTextureCapBytes(/*forceDxgiRefresh=*/true);
        if (dynamicCap >= kMaxSingleUmaTextureBytes) {
            SetMaxUmaTextureBytes(dynamicCap);
        }
        const auto plan = budget->ComputeSmoothColdTrimPlan();
        const UINT64 liveBytes = LiveUmaTextureBytes();
        const bool overCap = dynamicCap >= kMaxSingleUmaTextureBytes && liveBytes > dynamicCap;
        if (plan.shouldTrimColdSrv || overCap) {
            const UINT64 target = plan.shouldTrimColdSrv ? plan.targetSrvTexBytes
                : ScarlettVramBudget::ComputeReclaimTrimTargetBytes(dynamicCap);
            const UINT64 evicted = TrimUmaTexturesTo(target);
            if (evicted > 0ull) {
                srv_backing::g_allocationSmoothTrimCount.fetch_add(1ull, std::memory_order_relaxed);
                srv_backing::g_allocationSmoothTrimBytes.fetch_add(evicted, std::memory_order_relaxed);
                DrainRetiredResources();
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
        if (!srv_backing::ReadUmaMemorySafe(cpuVa, layout.totalSizeBytes, snapshot)) {
            return E_FAIL;
        }
        source = snapshot.data();
        digestBytes = (std::min)(static_cast<UINT64>(snapshot.size()),
                                 static_cast<UINT64>(layout.MinResidentBytes()));
    }
    hasDigest = srv_backing::SafeHashUmaBytes128(
        reinterpret_cast<UINT64>(source), digestBytes, fullDigest, digestLo, digestHi);
    HRESULT hr = (uploader == &ScarlettUmaUploader::UploadTextureCallback && context != nullptr)
        ? static_cast<ScarlettUmaUploader*>(context)->UploadTextureNow(
            dest, desc, source, D3D12_RESOURCE_STATE_COMMON, true, &layout)
        : uploader(context, *device_.Get(), dest, desc, source);
    uploadedAny = (hr == S_OK);
    if (needsZeroClear && hr == S_FALSE) {
        // Reused placed allocations may contain pixels from the previous texture.
        if (uploader != &ScarlettUmaUploader::UploadTextureCallback || context == nullptr) {
            return E_NOTIMPL;
        }
        hr = static_cast<ScarlettUmaUploader*>(context)->UploadTextureNow(
            dest, desc, source, D3D12_RESOURCE_STATE_COMMON, false, &layout);
    }
    return hr;
}

bool ScarlettSrvBackingResolver::TryMaterializeUmaTexture(
    const std::byte* resBuf, SIZE_T resRead, const std::byte* viewBuf,
    DXGI_FORMAT rawViewFmt, DXGI_FORMAT desiredFmt,
    D3D12_SRV_DIMENSION reqViewDim, D3D12_RESOURCE_DIMENSION expectedDim,
    UINT mapping, UINT64 titleAddr,
    UINT reqMostDetailedMip, UINT reqMipLevels,
    UINT reqField18, UINT reqField1C,
    ScarlettDescriptorBridge::NativeSrv& out,
    float reqMinLodClamp,
    DeferredUmaTextureDesc* outDeferredTex) noexcept
try
{
    auto traceReject = [&](const char* stage, UINT resDimV, UINT64 resWV, UINT resHV, UINT16 resDV,
                           UINT16 resMipsV, UINT resFmtV, UINT sampV, UINT qualV, UINT layoutV,
                           size_t mip0B, size_t totB, HRESULT hrV) noexcept {
        static std::atomic<UINT64> rejectCount{0};
        const UINT64 idx = rejectCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (idx <= 32u || (idx & (idx - 1u)) == 0u) {
            DWORD mbiState = 0u;
            DWORD mbiProt = 0u;
            UINT64 mbiSize = 0ull;
            if (titleAddr) {
                const auto probe = pc_compat::uma_upload::QueryUmaRangeStateZeroExcept(titleAddr, 1u);
                mbiState = probe.state;
                if (probe.state == MEM_COMMIT || probe.state == MEM_RESERVE) {
                    mbiProt = probe.readable ? PAGE_READWRITE : PAGE_NOACCESS;
                } else {
                    MEMORY_BASIC_INFORMATION mbi{};
                    if (VirtualQuery(reinterpret_cast<const void*>(static_cast<UINT_PTR>(titleAddr)), &mbi, sizeof(mbi))) {
                        mbiState = mbi.State;
                        mbiProt = mbi.Protect;
                        mbiSize = static_cast<UINT64>(mbi.RegionSize);
                    }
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
            OutputDebugStringA(buf);
        }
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

    const UINT maxDimExtent = (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? kMaxUmaTexture3DDimension
        : kMaxUmaTextureDimension;
    if (resDim != expectedDim ||
        resSampleCount != 1u || resSampleQuality != 0u ||
        resWidth == 0ull || resWidth > maxDimExtent ||
        resHeight == 0u || resHeight > maxDimExtent ||
        resDepthOrArray == 0u || resDepthOrArray > kMaxUmaTextureDepthOrArray) {
        traceReject("desc_bounds", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                    resMipLevelsRaw, static_cast<UINT>(resRawFmt), resSampleCount, resSampleQuality,
                    static_cast<UINT>(resLayout), 0u, 0u, E_INVALIDARG);
        return false;
    }
    if (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE1D && resHeight != 1u) {
        traceReject("tex1d_height", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                    resMipLevelsRaw, static_cast<UINT>(resRawFmt), resSampleCount, resSampleQuality,
                    static_cast<UINT>(resLayout), 0u, 0u, E_INVALIDARG);
        return false;
    }

    const UINT maxExtent = (std::max)({
        static_cast<UINT>(resWidth),
        resHeight,
        (expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? static_cast<UINT>(resDepthOrArray) : 1u});
    const UINT maxMips = static_cast<UINT>(std::bit_width(maxExtent));
    const UINT effectiveMips = (std::min)(
        resMipLevelsRaw ? static_cast<UINT>(resMipLevelsRaw) : maxMips,
        (std::min)(maxMips, XG_MAX_MIPS));
    if (effectiveMips == 0u) {
        traceReject("effective_mips", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                    resMipLevelsRaw, static_cast<UINT>(resRawFmt), resSampleCount, resSampleQuality,
                    static_cast<UINT>(resLayout), 0u, 0u, E_INVALIDARG);
        return false;
    }

    const DXGI_FORMAT scarlettResFmt = (resRawFmt != DXGI_FORMAT_UNKNOWN) ? resRawFmt : rawViewFmt;
    const rdna2::Format srcFmtInfo = rdna2::describe(scarlettResFmt);
    if (!srcFmtInfo.bytes || !srcFmtInfo.texels) {
        traceReject("src_fmt_info", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                    resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                    static_cast<UINT>(resLayout), 0u, 0u, E_NOTIMPL);
        return false;
    }

    const DXGI_FORMAT translatedResFmt = srv_backing::TranslateScarlettSrvFormat(scarlettResFmt);
    DXGI_FORMAT createFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT viewFmt = desiredFmt;

    if (srv_backing::IsTypelessFormat(translatedResFmt)) {
        if (!srv_backing::IsCompatibleWithTypeless(translatedResFmt, viewFmt)) {
            viewFmt = srv_backing::DefaultTypedSrvForTypeless(translatedResFmt);
        }
        if (srv_backing::IsPlanarDepthStencilSrvFormat(viewFmt) || !SupportsTextureSrv(expectedDim, viewFmt)) {
            traceReject("typeless_fmt", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), 0u, 0u, E_NOTIMPL);
            return false;
        }
        createFmt = translatedResFmt;
    } else {
        if (srv_backing::IsPlanarDepthStencilSrvFormat(translatedResFmt) ||
            srv_backing::IsPlanarDepthStencilSrvFormat(viewFmt)) {
            traceReject("depth_fmt", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), 0u, 0u, E_NOTIMPL);
            return false;
        }
        const rdna2::Format viewFmtInfo = rdna2::describe(viewFmt);
        const DXGI_FORMAT resFamily = srv_backing::TypelessFamilyForFormat(translatedResFmt);
        const DXGI_FORMAT viewFamily = srv_backing::TypelessFamilyForFormat(viewFmt);
        const bool resIsBc = srv_backing::IsBlockCompressedFormat(translatedResFmt);
        const bool viewIsBc = srv_backing::IsBlockCompressedFormat(viewFmt);
        // Block-compressed codecs have incompatible bit encodings even when block size matches
        // (e.g. BC1 vs BC4, BC3 vs BC5 vs BC7); only cast within the same BC typeless family.
        const bool bcCodecCompatible = (!resIsBc && !viewIsBc) ||
                                       (resIsBc && viewIsBc && resFamily != DXGI_FORMAT_UNKNOWN && resFamily == viewFamily);
        if (bcCodecCompatible &&
            viewFmtInfo.bytes == srcFmtInfo.bytes && viewFmtInfo.texels == srcFmtInfo.texels &&
            SupportsTextureSrv(expectedDim, viewFmt)) {
            if (viewFmt != translatedResFmt &&
                resFamily != DXGI_FORMAT_UNKNOWN &&
                resFamily == viewFamily) {
                // Share one typeless backing resource when the title views a typed texture as
                // sRGB/linear or UNORM/SNORM within the same format family.
                createFmt = resFamily;
            } else {
                createFmt = viewFmt;
            }
        } else if (SupportsTextureSrv(expectedDim, translatedResFmt)) {
            const rdna2::Format resFmtInfo = rdna2::describe(translatedResFmt);
            if (resFmtInfo.bytes != srcFmtInfo.bytes || resFmtInfo.texels != srcFmtInfo.texels) {
                traceReject("fmt_bpe_mismatch", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                            resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                            static_cast<UINT>(resLayout), 0u, 0u, E_NOTIMPL);
                return false;
            }
            createFmt = translatedResFmt;
            viewFmt = translatedResFmt;
        } else if (translatedResFmt == DXGI_FORMAT_B4G4R4A4_UNORM &&
                   SupportsTextureSrv(expectedDim, DXGI_FORMAT_R8G8B8A8_UNORM)) {
            // Desktop adapters without B4G4R4A4 Texture SRV support expand 16-bit B4G4R4A4
            // to 32-bit R8G8B8A8 during UMA upload.
            createFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
            viewFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        } else {
            traceReject("unsupported_srv_fmt", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), 0u, 0u, E_NOTIMPL);
            return false;
        }
    }

    if (srv_backing::IsBlockCompressedFormat(createFmt)) {
        if (!srv_backing::TryNormalizeSmallBcDimensions(
                expectedDim, createFmt, resWidth, resHeight, effectiveMips, maxDimExtent)) {
            traceReject("bc_alignment", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), 0u, 0u, E_INVALIDARG);
            return false;
        }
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
    if (resolvedScarlettDesc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN) {
        const XG_SWIZZLE_MODE resolvedMode = ResolveScarlettSwizzleMode(scarlettDesc, srcFmtInfo);
        resolvedScarlettDesc.Layout = (resolvedMode == XG_SWIZZLE_MODE_LINEAR)
            ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR
            : static_cast<D3D12_TEXTURE_LAYOUT>(
                  srv_backing::kExplicitSwizzleFlag + static_cast<UINT>(resolvedMode));
    }
    const UINT sanitizedMapping = srv_backing::SanitizeComponentMapping(mapping);

    // Fast path: check sharded read cache BEFORE computing 14-mip RDNA2 layout or probing residency.
    const UmaTextureKey key{
        titleAddr,
        static_cast<UINT>(expectedDim),
        static_cast<UINT>(resWidth),
        resHeight,
        resDepthOrArray,
        static_cast<UINT16>(effectiveMips),
        static_cast<UINT>(createFmt),
        static_cast<UINT>(scarlettResFmt),
        static_cast<UINT>(resolvedScarlettDesc.Layout),
    };

    Microsoft::WRL::ComPtr<ID3D12Resource> tex;
    UploadTextureFn customUploader = nullptr;
    void* customCtx = nullptr;
    const bool isPinned = srv_backing::IsPinnedUmaTextureFormat(createFmt, scarlettResFmt);
    const bool canDeferFast =
        lazyWorldTextures_.load(std::memory_order_relaxed) &&
        outDeferredTex != nullptr &&
        !isPinned;
    const srv_backing::UmaTextureLookupKey lookupKey{
        this, key.address, key.dimension, key.width, key.height,
        key.depthOrArray, key.mipLevels, key.createFormat, key.scarlettFormat, key.layout};
    const bool hasLiveTextures = liveUmaTextureBytes_.load(std::memory_order_acquire) > 0ull;
    if (!canDeferFast && hasLiveTextures &&
        srv_backing::UmaTextureShardedReadCache::Instance().Lookup(lookupKey, tex)) {
        srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(tex.Get());
    }

    ScarlettTextureLayout layout{};
    UINT minResidentMip = 0u;
    bool isPoolBStreaming = false;
    const float clampedMinLodEarly = srv_backing::SanitizeMinLod(reqMinLodClamp);
    const UINT minLodMipEarly = static_cast<UINT>(std::floor((std::max)(0.0f, clampedMinLodEarly)));
    const UINT clampedMostDetailedMipEarly = (reqMostDetailedMip < effectiveMips) ? reqMostDetailedMip : 0u;
    minResidentMip = (std::min)(
        effectiveMips - 1u,
        (std::max)(clampedMostDetailedMipEarly, minLodMipEarly));
    const UINT64 maxTotalTexBytes = maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
    bool hitExistingTexture = (tex != nullptr);
    if (!tex) {
        if (pc_compat::ComputeScarlettTextureLayout(scarlettDesc, layout) != S_OK) {
            traceReject("compute_layout", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), 0u, 0u, E_FAIL);
            return false;
        }
        isPoolBStreaming = IsPoolBStreamingAddress(titleAddr);

        if (layout.totalSizeBytes > kMaxSingleUmaTextureBytes || layout.totalSizeBytes > maxTotalTexBytes) {
            traceReject("oversized_layout", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), layout.Mip0Bytes(), layout.totalSizeBytes, E_OUTOFMEMORY);
            return false;
        }
        if (!canDeferFast) {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = umaTextures_.find(key);
            if (it != umaTextures_.end()) {
                if (!it->second.pinned && it->second.lruIt != umaTextureLru_.begin()) {
                    umaTextureLru_.splice(umaTextureLru_.begin(), umaTextureLru_, it->second.lruIt);
                }
                srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(it->second.resource.Get());
                tex = it->second.resource;
                hitExistingTexture = true;
            } else if (!canDeferFast) {
                customUploader = uploadTextureFn_;
                customCtx = uploadTextureCtx_;
            }
        }
    }

    // Coherency refresh on cached UMA texture HIT (when !canDeferFast):
    // Detects dynamic CPU pixel overwrites (Bink2 YUV frames, UI glyph atlases, HUD)
    // and upgrades MEM_RESERVE / mip-clamped streaming textures once mip 0 is resident.
    if (hitExistingTexture && tex && !canDeferFast) {
        const srv_backing::UmaTextureLifecycleHelper::CoherencyRefreshContext cohCtx{
            lookupKey, expectedDim, resWidth, resHeight, resDepthOrArray,
            static_cast<UINT16>(effectiveMips), createFmt,
            srv_backing::IsBlockCompressedFormat(createFmt), minResidentMip,
            /*curXcrdapiEpoch=*/0ull, /*allowInlineMipUpgrade=*/false, /*isEagerPath=*/true};
        srv_backing::UmaTextureLifecycleHelper::RefreshCachedCoherency(*this, tex, cohCtx);
    }

    if (!tex) {
        // Zero-exception residency probe: Tier-1 xmem bitmap resolves Pool A/B aliases and
        // detects MEM_RESERVE streaming textures in O(1) without SEH faults or VirtualQuery.
        UINT64 readableAddr = titleAddr;
        bool isReservedStreaming = false;
        if (!srv_backing::ProbeInitialUmaResidencyWithAlias(
                titleAddr, static_cast<size_t>(layout.MinResidentBytes()),
                readableAddr, isReservedStreaming)) {
            traceReject("uncommitted_mip0", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                        resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                        static_cast<UINT>(resLayout), layout.MinResidentBytes(), layout.totalSizeBytes, HRESULT_FROM_WIN32(ERROR_NOACCESS));
            return false;
        }

        const bool shouldDefer =
            canDeferFast;
        if (shouldDefer) {
            const DXGI_FORMAT reconciledFmt = srv_backing::ReconcileTextureSrvFormat(createFmt, viewFmt);
            if (!SupportsTextureSrv(expectedDim, reconciledFmt)) {
                traceReject("reconciled_fmt", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                            resMipLevelsRaw, static_cast<UINT>(reconciledFmt), resSampleCount, resSampleQuality,
                            static_cast<UINT>(resLayout), layout.Mip0Bytes(), layout.totalSizeBytes, E_NOTIMPL);
                return false;
            }
            D3D12_RESOURCE_DESC syntheticNativeDesc{};
            syntheticNativeDesc.Dimension = expectedDim;
            syntheticNativeDesc.Alignment = 0ull;
            syntheticNativeDesc.Width = resWidth;
            syntheticNativeDesc.Height = resHeight;
            syntheticNativeDesc.DepthOrArraySize = resDepthOrArray;
            syntheticNativeDesc.MipLevels = static_cast<UINT16>(effectiveMips);
            syntheticNativeDesc.Format = createFmt;
            syntheticNativeDesc.SampleDesc = {1u, 0u};
            syntheticNativeDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            syntheticNativeDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

            D3D12_SHADER_RESOURCE_VIEW_DESC resolvedSrvDesc{};
            srv_backing::BuildTextureSrvDesc(syntheticNativeDesc, reconciledFmt, reqViewDim, sanitizedMapping,
                                             reqMostDetailedMip, reqMipLevels, reqField18, reqField1C,
                                             viewBuf, resolvedSrvDesc);
            bool hasSubsetView = false;
            UINT subsetFirstSlice = 0u;
            UINT subsetSliceCount = 0u;
            if (resolvedSrvDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1DARRAY &&
                (resolvedSrvDesc.Texture1DArray.FirstArraySlice != 0u ||
                 resolvedSrvDesc.Texture1DArray.ArraySize != resDepthOrArray)) {
                hasSubsetView = true;
                subsetFirstSlice = resolvedSrvDesc.Texture1DArray.FirstArraySlice;
                subsetSliceCount = resolvedSrvDesc.Texture1DArray.ArraySize;
            } else if (resolvedSrvDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
                       (resolvedSrvDesc.Texture2DArray.FirstArraySlice != 0u ||
                        resolvedSrvDesc.Texture2DArray.ArraySize != resDepthOrArray)) {
                hasSubsetView = true;
                subsetFirstSlice = resolvedSrvDesc.Texture2DArray.FirstArraySlice;
                subsetSliceCount = resolvedSrvDesc.Texture2DArray.ArraySize;
            } else if (resolvedSrvDesc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY &&
                       (resolvedSrvDesc.TextureCubeArray.First2DArrayFace != 0u ||
                        resolvedSrvDesc.TextureCubeArray.NumCubes * 6u != resDepthOrArray)) {
                hasSubsetView = true;
                subsetFirstSlice = resolvedSrvDesc.TextureCubeArray.First2DArrayFace;
                subsetSliceCount = resolvedSrvDesc.TextureCubeArray.NumCubes;
            }
            {
            UINT resolvedMostDetailedMip = 0u;
            UINT resolvedSrvMipLevels = effectiveMips;
            float resolvedMinLodClamp = 0.0f;
            switch (resolvedSrvDesc.ViewDimension) {
            case D3D12_SRV_DIMENSION_TEXTURE1D:
                resolvedMostDetailedMip = resolvedSrvDesc.Texture1D.MostDetailedMip;
                resolvedSrvMipLevels = resolvedSrvDesc.Texture1D.MipLevels;
                resolvedMinLodClamp = resolvedSrvDesc.Texture1D.ResourceMinLODClamp;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
                resolvedMostDetailedMip = resolvedSrvDesc.Texture1DArray.MostDetailedMip;
                resolvedSrvMipLevels = resolvedSrvDesc.Texture1DArray.MipLevels;
                resolvedMinLodClamp = resolvedSrvDesc.Texture1DArray.ResourceMinLODClamp;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2D:
                resolvedMostDetailedMip = resolvedSrvDesc.Texture2D.MostDetailedMip;
                resolvedSrvMipLevels = resolvedSrvDesc.Texture2D.MipLevels;
                resolvedMinLodClamp = resolvedSrvDesc.Texture2D.ResourceMinLODClamp;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
                resolvedMostDetailedMip = resolvedSrvDesc.Texture2DArray.MostDetailedMip;
                resolvedSrvMipLevels = resolvedSrvDesc.Texture2DArray.MipLevels;
                resolvedMinLodClamp = resolvedSrvDesc.Texture2DArray.ResourceMinLODClamp;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE3D:
                resolvedMostDetailedMip = resolvedSrvDesc.Texture3D.MostDetailedMip;
                resolvedSrvMipLevels = resolvedSrvDesc.Texture3D.MipLevels;
                resolvedMinLodClamp = resolvedSrvDesc.Texture3D.ResourceMinLODClamp;
                break;
            case D3D12_SRV_DIMENSION_TEXTURECUBE:
                resolvedMostDetailedMip = resolvedSrvDesc.TextureCube.MostDetailedMip;
                resolvedSrvMipLevels = resolvedSrvDesc.TextureCube.MipLevels;
                resolvedMinLodClamp = resolvedSrvDesc.TextureCube.ResourceMinLODClamp;
                break;
            case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
                resolvedMostDetailedMip = resolvedSrvDesc.TextureCubeArray.MostDetailedMip;
                resolvedSrvMipLevels = resolvedSrvDesc.TextureCubeArray.MipLevels;
                resolvedMinLodClamp = resolvedSrvDesc.TextureCubeArray.ResourceMinLODClamp;
                break;
            default:
                break;
            }
            out.resource.Reset();
            out.useDefaultDesc = false;
            out.desc = resolvedSrvDesc;
            if (outDeferredTex) {
                outDeferredTex->isDeferred = true;
                outDeferredTex->titleAddr = titleAddr;
                outDeferredTex->backingBytes = static_cast<UINT64>(layout.totalSizeBytes);
                outDeferredTex->scarlettDesc = resolvedScarlettDesc;
                if (hasSubsetView) {
                    outDeferredTex->scarlettDesc.Alignment =
                        srv_backing::PackDeferredSubsetViewAlignment(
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
        }

        // Single-flight per-key coordinator when materializing eagerly so concurrent worker
        // threads never create and detile duplicate Desktop textures for the same key.
        HRESULT waitHr = E_FAIL;
        std::shared_ptr<srv_backing::UmaTextureInFlightTable::Entry> inFlightEntry;
        if (!srv_backing::UmaTextureInFlightTable::Instance().AcquireOrWait(
                lookupKey, waitHr, tex, inFlightEntry)) {
            if (!SUCCEEDED(waitHr) || !tex) {
                return false;
            }
            srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(tex.Get());
        }

        if (!tex) {
            HRESULT finalFlightHr = E_FAIL;
            struct InFlightScopeGuard {
                std::shared_ptr<srv_backing::UmaTextureInFlightTable::Entry> entry;
                HRESULT& hrRef;
                Microsoft::WRL::ComPtr<ID3D12Resource>& resRef;
                ~InFlightScopeGuard() noexcept
                {
                    srv_backing::UmaTextureInFlightTable::Instance().Complete(entry, hrRef, resRef);
                }
            } inFlightGuard{std::move(inFlightEntry), finalFlightHr, tex};

            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto it = umaTextures_.find(key);
                if (it != umaTextures_.end()) {
                    if (!it->second.pinned && it->second.lruIt != umaTextureLru_.begin()) {
                        umaTextureLru_.splice(umaTextureLru_.begin(), umaTextureLru_, it->second.lruIt);
                    }
                    srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(it->second.resource.Get());
                    tex = it->second.resource;
                    finalFlightHr = S_OK;
                }
            }

            if (!tex) {
                const char* failStage = "create_resource";
                UINT64 failVramBytes = 0ull;
                const srv_backing::UmaTextureLifecycleHelper::NewTextureRequest newReq{
                    key, lookupKey, resolvedScarlettDesc, layout,
                    expectedDim, resWidth, resHeight, resDepthOrArray,
                    static_cast<UINT16>(effectiveMips), createFmt, titleAddr,
                    readableAddr, isReservedStreaming, isPinned, minResidentMip,
                    /*curXcrdapiEpoch=*/0ull, /*allowDeadPoolRevive=*/false,
                    /*clampOnlyForProductionUploader=*/true,
                    customUploader, customCtx, &failStage, &failVramBytes};
                const HRESULT newHr =
                    srv_backing::UmaTextureLifecycleHelper::CreateAndUploadNewTexture(*this, newReq, tex);
                if (FAILED(newHr) || !tex) {
                    const size_t reportTotal =
                        (std::strcmp(failStage, "oversized_vram") == 0)
                            ? static_cast<size_t>(failVramBytes)
                            : layout.totalSizeBytes;
                    traceReject(failStage, static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                                resMipLevelsRaw, static_cast<UINT>(scarlettResFmt), resSampleCount, resSampleQuality,
                                static_cast<UINT>(resLayout), layout.Mip0Bytes(), reportTotal, newHr);
                    return false;
                }
                finalFlightHr = S_OK;
            }
        }
    }

    if (!tex) {
        return false;
    }
    const D3D12_RESOURCE_DESC finalDesc = tex->GetDesc();
    const DXGI_FORMAT reconciledFmt = srv_backing::ReconcileTextureSrvFormat(finalDesc.Format, viewFmt);
    if (!SupportsTextureSrv(expectedDim, reconciledFmt)) {
        traceReject("reconciled_fmt", static_cast<UINT>(resDim), resWidth, resHeight, resDepthOrArray,
                    resMipLevelsRaw, static_cast<UINT>(reconciledFmt), resSampleCount, resSampleQuality,
                    static_cast<UINT>(resLayout), layout.Mip0Bytes(), layout.totalSizeBytes, E_NOTIMPL);
        return false;
    }
    const UINT finalNativeMips = finalDesc.MipLevels ? static_cast<UINT>(finalDesc.MipLevels) : 1u;
    const UINT eagerBaseMipOffset = (effectiveMips > finalNativeMips) ? (effectiveMips - finalNativeMips) : 0u;
    UINT adjMostDetailed = reqMostDetailedMip;
    UINT adjReqMipLevels = reqMipLevels;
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
                                     adjMostDetailed, adjReqMipLevels, reqField18, reqField1C,
                                     viewBuf, out.desc);
    ShiftSrvDescMinLodClamp(out.desc, eagerBaseMipOffset);
    out.resource = std::move(tex);
    out.useDefaultDesc = false;
    texUmaUploaded_.fetch_add(1u, std::memory_order_relaxed);
    return true;
}
catch (...) {
    out = {};
    return false;
}

bool ScarlettSrvBackingResolver::BuildSrvDescForDeferredUmaTexture(
    const DeferredUmaTextureDesc& desc,
    ID3D12Resource* nativeResource,
    D3D12_SHADER_RESOURCE_VIEW_DESC& outSrvDesc) const noexcept
{
    outSrvDesc = {};
    if (!nativeResource) {
        return false;
    }
    const D3D12_RESOURCE_DESC nativeDesc = nativeResource->GetDesc();
    const DXGI_FORMAT viewFmt =
        (desc.viewFmt != DXGI_FORMAT_UNKNOWN) ? desc.viewFmt : desc.createFmt;
    const DXGI_FORMAT reconciledFmt = srv_backing::ReconcileTextureSrvFormat(nativeDesc.Format, viewFmt);
    const D3D12_RESOURCE_DIMENSION expectedDim =
        (desc.expectedDim != D3D12_RESOURCE_DIMENSION_UNKNOWN)
            ? desc.expectedDim
            : nativeDesc.Dimension;
    if (!SupportsTextureSrv(expectedDim, reconciledFmt)) {
        return false;
    }
    const UINT nativeMips = nativeDesc.MipLevels ? static_cast<UINT>(nativeDesc.MipLevels) : 1u;
    const UINT nativeArray = nativeDesc.DepthOrArraySize ? static_cast<UINT>(nativeDesc.DepthOrArraySize) : 1u;
    const UINT fullMips = desc.scarlettDesc.MipLevels
        ? static_cast<UINT>(desc.scarlettDesc.MipLevels)
        : (desc.mipLevels ? static_cast<UINT>(desc.mipLevels) : nativeMips);
    const UINT baseMipOffset = (fullMips > nativeMips) ? (fullMips - nativeMips) : 0u;
    const UINT adjMostDetailed = (desc.mostDetailedMip > baseMipOffset)
        ? (desc.mostDetailedMip - baseMipOffset)
        : 0u;
    const UINT mostDetailedMip = (adjMostDetailed < nativeMips) ? adjMostDetailed : 0u;
    const UINT remainingMips = nativeMips - mostDetailedMip;
    UINT adjReqMipLevels = desc.srvMipLevels;
    if (baseMipOffset > desc.mostDetailedMip &&
        adjReqMipLevels != UINT(-1) && adjReqMipLevels != 0u) {
        const UINT lostMips = baseMipOffset - desc.mostDetailedMip;
        adjReqMipLevels = (adjReqMipLevels > lostMips) ? (adjReqMipLevels - lostMips) : 1u;
    }
    const UINT mipLevels =
        (adjReqMipLevels == UINT(-1) || adjReqMipLevels == 0u || adjReqMipLevels > remainingMips)
            ? remainingMips
            : adjReqMipLevels;
    const UINT planeSlice = srv_backing::StencilPlaneSlice(reconciledFmt);
    const float rawMinLod = srv_backing::SanitizeMinLod(desc.minLodClamp);
    const float minLod = (rawMinLod > static_cast<float>(baseMipOffset))
        ? (rawMinLod - static_cast<float>(baseMipOffset))
        : 0.0f;

    D3D12_SRV_DIMENSION dim = desc.viewDim;
    if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        dim = (dim == D3D12_SRV_DIMENSION_TEXTURE1DARRAY)
            ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY
            : D3D12_SRV_DIMENSION_TEXTURE1D;
    } else if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        dim = D3D12_SRV_DIMENSION_TEXTURE3D;
    } else {
        if (dim == D3D12_SRV_DIMENSION_UNKNOWN ||
            dim == D3D12_SRV_DIMENSION_TEXTURE2DMS) {
            dim = D3D12_SRV_DIMENSION_TEXTURE2D;
        } else if (dim == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) {
            dim = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        } else if ((dim == D3D12_SRV_DIMENSION_TEXTURECUBE ||
                    dim == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) &&
                   (nativeArray < 6u || nativeDesc.Width != nativeDesc.Height)) {
            dim = (nativeArray > 1u) ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
        }
    }

    outSrvDesc.Format = reconciledFmt;
    outSrvDesc.ViewDimension = dim;
    outSrvDesc.Shader4ComponentMapping = srv_backing::SanitizeComponentMapping(desc.shader4ComponentMapping);
    UINT subsetFirst = 0u;
    UINT subsetCount = 0u;
    const bool hasSubsetView = srv_backing::UnpackDeferredSubsetViewAlignment(
        desc.scarlettDesc.Alignment, subsetFirst, subsetCount);
    switch (dim) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
        outSrvDesc.Texture1D = {mostDetailedMip, mipLevels, minLod};
        break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
        const UINT firstSlice = (hasSubsetView && subsetFirst < nativeArray) ? subsetFirst : 0u;
        const UINT maxSlices = nativeArray - firstSlice;
        const UINT arraySize = (hasSubsetView && subsetCount > 0u && subsetCount <= maxSlices)
            ? subsetCount
            : maxSlices;
        outSrvDesc.Texture1DArray = {mostDetailedMip, mipLevels, firstSlice, arraySize, minLod};
        break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
        const UINT firstSlice = (hasSubsetView && subsetFirst < nativeArray) ? subsetFirst : 0u;
        const UINT maxSlices = nativeArray - firstSlice;
        const UINT arraySize = (hasSubsetView && subsetCount > 0u && subsetCount <= maxSlices)
            ? subsetCount
            : maxSlices;
        outSrvDesc.Texture2DArray = {mostDetailedMip, mipLevels, firstSlice, arraySize, planeSlice, minLod};
        break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE3D:
        outSrvDesc.Texture3D = {mostDetailedMip, mipLevels, minLod};
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
        outSrvDesc.TextureCube = {mostDetailedMip, mipLevels, minLod};
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
        const UINT firstFace = (hasSubsetView && subsetFirst + 6u <= nativeArray) ? subsetFirst : 0u;
        const UINT maxCubes = (nativeArray - firstFace) / 6u;
        const UINT numCubes = (hasSubsetView && subsetCount > 0u && subsetCount <= maxCubes)
            ? subsetCount
            : (std::max)(1u, maxCubes);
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
    const DeferredUmaTextureDesc& desc,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outResource) noexcept
{
    outResource.Reset();
    if (!device_ || liveUmaTextureBytes_.load(std::memory_order_acquire) == 0ull) {
        return S_FALSE;
    }
    srv_backing::PreparedDeferredUmaRequest req{};
    const HRESULT prepHr = srv_backing::PrepareDeferredUmaTextureRequest(
        this, desc, kMaxUmaTextureDimension, kMaxUmaTexture3DDimension,
        kMaxUmaTextureDepthOrArray, /*clampToMaxMips=*/true, /*normalizeSmallBc=*/true, req);
    if (FAILED(prepHr)) {
        return prepHr;
    }
    if (srv_backing::UmaTextureShardedReadCache::Instance().Lookup(req.lookupKey, outResource) && outResource) {
        srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(outResource.Get());
        return S_OK;
    }
    outResource.Reset();
    return S_FALSE;
}

HRESULT ScarlettSrvBackingResolver::MaterializeDeferredUmaTextureAndUpload(
    const DeferredUmaTextureDesc& desc,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outResource) noexcept
try
{
    outResource.Reset();
    if (!device_) {
        return E_NOTIMPL;
    }
    if (srv_backing::PlacedUmaTextureHeapPool::Instance().IsDeviceRemoved(device_.Get())) {
        return DXGI_ERROR_DEVICE_REMOVED;
    }
    srv_backing::PreparedDeferredUmaRequest req{};
    const HRESULT prepHr = srv_backing::PrepareDeferredUmaTextureRequest(
        this, desc, kMaxUmaTextureDimension, kMaxUmaTexture3DDimension,
        kMaxUmaTextureDepthOrArray, /*clampToMaxMips=*/true, /*normalizeSmallBc=*/true, req);
    if (FAILED(prepHr)) {
        return prepHr;
    }
    const D3D12_RESOURCE_DIMENSION expectedDim = req.expectedDim;
    const UINT64 resWidth = req.resWidth;
    const UINT resHeight = req.resHeight;
    const UINT16 resDepthOrArray = req.resDepthOrArray;
    const UINT16 effectiveMips = req.effectiveMips;
    const D3D12_RESOURCE_DESC& resolvedScarlettDesc = req.resolvedScarlettDesc;
    const srv_backing::UmaTextureLookupKey& lookupKey = req.lookupKey;
    const UmaTextureKey key{
        lookupKey.address, lookupKey.dimension, lookupKey.width, lookupKey.height,
        lookupKey.depthOrArray, lookupKey.mipLevels, lookupKey.createFormat,
        lookupKey.scarlettFormat, lookupKey.layout};
    const UINT64 maxTotalTexBytes = maxTotalUmaTextureBytes_.load(std::memory_order_relaxed);
    if (desc.backingBytes > kMaxSingleUmaTextureBytes || desc.backingBytes > maxTotalTexBytes) {
        return E_OUTOFMEMORY;
    }

    const float clampedMinLodReq = srv_backing::SanitizeMinLod(desc.minLodClamp);
    const UINT minLodMipReq = static_cast<UINT>(std::floor((std::max)(0.0f, clampedMinLodReq)));
    const UINT clampedMostDetailedReq = (desc.mostDetailedMip < effectiveMips) ? desc.mostDetailedMip : 0u;
    const UINT minResidentMip = (std::min)(
        static_cast<UINT>(effectiveMips - 1u),
        (std::max)(desc.minResidentMip, (std::max)(clampedMostDetailedReq, minLodMipReq)));

    auto& xcrdapiTracker = srv_backing::XcrdapiDirtyRangeTracker::Instance();
    xcrdapiTracker.DrainThrottled();
    const uint64_t curXcrdapiEpoch = xcrdapiTracker.CurrentEpoch();
    const bool isBcCreateFmt = srv_backing::IsBlockCompressedFormat(desc.createFmt);

    const srv_backing::UmaTextureLifecycleHelper::CoherencyRefreshContext deferredCohCtx{
        lookupKey, expectedDim, resWidth, resHeight, resDepthOrArray,
        effectiveMips, desc.createFmt, isBcCreateFmt, minResidentMip,
        curXcrdapiEpoch, /*allowInlineMipUpgrade=*/true, /*isEagerPath=*/false};
    auto maybeRefreshCachedCoherency = [&](Microsoft::WRL::ComPtr<ID3D12Resource>& cachedTexRef) noexcept {
        srv_backing::UmaTextureLifecycleHelper::RefreshCachedCoherency(*this, cachedTexRef, deferredCohCtx);
    };

    if (liveUmaTextureBytes_.load(std::memory_order_acquire) > 0ull &&
        srv_backing::UmaTextureShardedReadCache::Instance().Lookup(lookupKey, outResource) &&
        outResource) {
        srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(outResource.Get());
        maybeRefreshCachedCoherency(outResource);
        return S_OK;
    }

    HRESULT waitHr = E_FAIL;
    std::shared_ptr<srv_backing::UmaTextureInFlightTable::Entry> inFlightEntry;
    if (!srv_backing::UmaTextureInFlightTable::Instance().AcquireOrWait(
            lookupKey, waitHr, outResource, inFlightEntry)) {
        if (SUCCEEDED(waitHr) && outResource) {
            srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(outResource.Get());
            return S_OK;
        }
        outResource.Reset();
        return FAILED(waitHr) ? waitHr : E_FAIL;
    }

    HRESULT finalHr = E_FAIL;
    struct InFlightScopeGuard {
        std::shared_ptr<srv_backing::UmaTextureInFlightTable::Entry> entry;
        HRESULT& hrRef;
        Microsoft::WRL::ComPtr<ID3D12Resource>& resRef;
        ~InFlightScopeGuard() noexcept
        {
            srv_backing::UmaTextureInFlightTable::Instance().Complete(entry, hrRef, resRef);
        }
    } inFlightGuard{std::move(inFlightEntry), finalHr, outResource};

    UploadTextureFn customUploader = nullptr;
    void* customCtx = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = umaTextures_.find(key);
        if (it != umaTextures_.end()) {
            if (!it->second.pinned && it->second.lruIt != umaTextureLru_.begin()) {
                umaTextureLru_.splice(umaTextureLru_.begin(), umaTextureLru_, it->second.lruIt);
            }
            srv_backing::UmaTextureRecencyTracker::Instance().NoteTouched(it->second.resource.Get());
            outResource = it->second.resource;
            finalHr = S_OK;
            return finalHr;
        }
        customUploader = uploadTextureFn_;
        customCtx = uploadTextureCtx_;
    }

    ScarlettTextureLayout layout{};
    if (pc_compat::ComputeScarlettTextureLayout(resolvedScarlettDesc, layout) != S_OK) {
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
            desc.titleAddr, static_cast<size_t>(layout.MinResidentBytes()),
            readableAddr, isReservedStreaming)) {
        finalHr = HRESULT_FROM_WIN32(ERROR_NOACCESS);
        return finalHr;
    }

    const bool isPinned = srv_backing::IsPinnedUmaTextureFormat(desc.createFmt, resolvedScarlettDesc.Format);
    const srv_backing::UmaTextureLifecycleHelper::NewTextureRequest newReq{
        key, lookupKey, resolvedScarlettDesc, layout,
        expectedDim, resWidth, resHeight, resDepthOrArray,
        effectiveMips, desc.createFmt, desc.titleAddr,
        readableAddr, isReservedStreaming, isPinned, minResidentMip,
        curXcrdapiEpoch, /*allowDeadPoolRevive=*/true,
        /*clampOnlyForProductionUploader=*/false,
        customUploader, customCtx, nullptr, nullptr};
    finalHr = srv_backing::UmaTextureLifecycleHelper::CreateAndUploadNewTexture(
        *this, newReq, outResource);
    if (SUCCEEDED(finalHr) && outResource) {
        texUmaUploaded_.fetch_add(1u, std::memory_order_relaxed);
    }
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
    if (!native) {
        return false;
    }
    if (liveUmaTextureBytes_.load(std::memory_order_acquire) == 0ull) {
        return false;
    }
    // Zero-lock, zero-atomic-RMW thread-local cache for POD UmaTextureMeta,
    // keyed by globally unique umaTextureResolverEpoch_ + eviction generation (100% ABA-safe).
    constexpr size_t kTlMetaCacheSlots = 512u;
    struct TlMetaEntry {
        UINT64 ownerEpoch = 0ull;
        UINT64 gen = 0ull;
        const ID3D12Resource* native = nullptr;
        UmaTextureMeta meta{};
    };
    static thread_local std::array<TlMetaEntry, kTlMetaCacheSlots> tlMetaCache{};
    const UINT64 curEpoch = umaTextureResolverEpoch_.load(std::memory_order_acquire);
    const UINT64 curGen = umaTextureMetaGeneration_.load(std::memory_order_acquire);
    UINT64 h = static_cast<UINT64>(reinterpret_cast<uintptr_t>(native));
    h ^= h >> 16u;
    h *= 0x9E3779B185EBCA87ull;
    const size_t tlIdx = static_cast<size_t>(h >> 32u) & (kTlMetaCacheSlots - 1u);
    auto& tlEntry = tlMetaCache[tlIdx];
    if (tlEntry.ownerEpoch == curEpoch && tlEntry.gen == curGen && tlEntry.native == native) {
        out = tlEntry.meta;
        return true;
    }
    if (srv_backing::UmaTextureMetaByNativeCache::Instance().Lookup(curEpoch, native, out)) {
        tlEntry.ownerEpoch = curEpoch;
        tlEntry.gen = curGen;
        tlEntry.native = native;
        tlEntry.meta = out;
        return true;
    }
    if (srv_backing::g_umaSidecarAttachFailures.load(std::memory_order_relaxed) == 0ull) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = umaTexturesByNative_.find(native);
    if (it == umaTexturesByNative_.end()) {
        return false;
    }
    out = it->second;
    tlEntry.ownerEpoch = umaTextureResolverEpoch_.load(std::memory_order_acquire);
    tlEntry.gen = umaTextureMetaGeneration_.load(std::memory_order_acquire);
    tlEntry.native = native;
    tlEntry.meta = out;
    return true;
}

} // namespace pc_compat
