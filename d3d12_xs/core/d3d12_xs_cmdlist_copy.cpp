#include "cmdlist/cmdlist_core_internal.h"
#include "../scarlett_native_transfers.h"
#include "../scarlett_gpu_written_tracker.h"

#include <atomic>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal {

namespace copy_detail {

void PrepareTransfers(ScarlettCommandList* self) noexcept;
void* SideStateFor(const ScarlettCommandList* list) noexcept;
void FlushPendingBarriers(ScarlettCommandList* self, void* side) noexcept;
D3D12_COMMAND_LIST_TYPE CachedListType(ScarlettCommandList* self) noexcept;
bool IsUploadOrReadbackHeap(ID3D12Resource* resource, void* side) noexcept;
bool IsBufferCached(ID3D12Resource* resource, void* side) noexcept;
bool HasClearRestoreTag(ID3D12Resource* resource, void* side) noexcept;
bool CanTransitionCopyResource(ID3D12Resource* resource, void* side) noexcept;
UINT MaxTextureSubresources(const D3D12_RESOURCE_DESC& desc) noexcept;
void RetainTransferResource(std::vector<ComPtr<ID3D12Resource>>& retained, ID3D12Resource* resource) noexcept;
bool TryCopyUmaBufferFromCpu(
    ScarlettCommandList* self,
    void* side,
    ID3D12Resource* dest,
    UINT64 destOffset,
    ID3D12Resource* source,
    UINT64 sourceOffset,
    UINT64 bytes,
    HRESULT& outHr) noexcept;
bool TryRecordPlacedReadback(
    ScarlettCommandList* list,
    void* side,
    const D3D12_TEXTURE_COPY_LOCATION& destination,
    UINT dstX,
    UINT dstY,
    UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION& source,
    const D3D12_BOX* sourceBox,
    HRESULT& hr) noexcept;
bool TryStageUmaPlacedTexture(
    ScarlettCommandList* self,
    const D3D12_TEXTURE_COPY_LOCATION& rawSrcLoc,
    D3D12_TEXTURE_COPY_LOCATION& outStagedLoc,
    ComPtr<ID3D12Resource>& outStagingKeepAlive) noexcept;
void TryQueueBufferReadback(
    ScarlettCommandList* self,
    void* side,
    ID3D12Resource* rawDest,
    ID3D12Resource* dstNative,
    UINT64 dstOffset,
    UINT64 copyBytes) noexcept;
bool MirrorUmaCpuToCpu(
    UINT64 rawDstBase, UINT64 dstOffset, UINT64 rawSrcBase, UINT64 srcOffset, UINT64 bytes) noexcept;
void NoteBufGpuSrc() noexcept;
void NoteTexSubSrc() noexcept;
void NoteTexGpuSrc() noexcept;
void NoteCopyMem() noexcept;
bool HotDebugTraceEnabled() noexcept;

} // namespace copy_detail

namespace {

HRESULT RetainCopyResources(std::vector<ComPtr<ID3D12Resource>>& retained,
                            std::span<ID3D12Resource* const> resources) noexcept
{
    const auto initialCount = retained.size();
    try {
        for (auto* resource : resources) {
            constexpr size_t kRecentLimit = 16u;
            const auto count = retained.size();
            const auto first = count > kRecentLimit ? count - kRecentLimit : 0u;
            auto index = count;
            while (index > first && retained[index - 1u].Get() != resource) {
                --index;
            }
            if (index == first) {
                retained.emplace_back(resource);
            }
        }
    } catch (...) {
        retained.resize(initialCount);
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

struct TrackedCopyBarrierContext : cmdlist_core_detail::CommonCopyBarrierContext {
    ScarlettCommandList& owner;
    CommandListTextureStates::StateRequest textures[2]{};
    UINT textureCount = 0u;

    explicit TrackedCopyBarrierContext(ScarlettCommandList& list) noexcept : owner(list) {}

    bool HasWork() const noexcept { return count != 0u || textureCount != 0u; }

    void AddTransition(
        ID3D12Resource* res, UINT subresource, D3D12_RESOURCE_STATES copyState,
        void* side = nullptr,
        D3D12_RESOURCE_STATES previous = D3D12_RESOURCE_STATE_COMMON) noexcept
    {
        if (!res) return;
        if (!copy_detail::IsBufferCached(res, side)) {
            if (textureCount < std::size(textures) && copy_detail::CanTransitionCopyResource(res, side)) {
                textures[textureCount++] = {res, subresource, copyState};
            }
            return;
        }
        CommonCopyBarrierContext::AddTransition(res, subresource, copyState,
            static_cast<cmdlist_core_detail::CommandListCoreSideState*>(side), previous);
    }

    static HRESULT PreSync(
        ID3D12GraphicsCommandList* list, ID3D12Resource* resource, bool readSource, void* ctx) noexcept
    {
        auto* self = static_cast<TrackedCopyBarrierContext*>(ctx);
        if (self && list && !self->emitted) {
            // PreSync runs before the recorder retains the copy operands.
            // Keep any resource named by barriers alive even if the copy fails.
            ID3D12Resource* barrierResources[4]{};
            for (UINT i = 0u; i < self->count; ++i) {
                barrierResources[i] = self->pre[i].Transition.pResource;
            }
            for (UINT i = 0u; i < self->textureCount; ++i) {
                barrierResources[self->count + i] = self->textures[i].resource;
            }
            const HRESULT retainHr = RetainCopyResources(self->owner.transferResources,
                std::span(barrierResources).first(self->count + self->textureCount));
            if (FAILED(retainHr)) return retainHr;

            if (self->textureCount) {
                auto* device = self->owner.cachedDesktopDevice.Get();
                ComPtr<ID3D12Device> deviceHold;
                if (!device) {
                    const HRESULT hr = list->GetDevice(IID_PPV_ARGS(deviceHold.GetAddressOf()));
                    if (FAILED(hr)) return hr;
                    device = deviceHold.Get();
                }
                if (!device) return E_POINTER;
                const HRESULT hr = self->owner.textureStates.EnsureBatch(
                    *list, *device, std::span(self->textures).first(self->textureCount));
                if (FAILED(hr)) return hr;
            }
            const HRESULT hr = CommonCopyBarrierContext::PreSync(list, resource, readSource,
                static_cast<CommonCopyBarrierContext*>(self));
            self->emitted = SUCCEEDED(hr);
            return hr;
        }
        return S_OK;
    }

    void Restore(ID3D12GraphicsCommandList* list) noexcept
    {
        if (!list || !emitted) return;
        CommonCopyBarrierContext::Restore(list);
        emitted = false;
        // Alias SRV consumers can discover a source lazily after this copy.
        // Their state lookup only accepts a uniform state across the texture.
        for (UINT i = 0u; i < textureCount; ++i) {
            auto* const resource = textures[i].resource;
            if (owner.textureStates.HasMixedState(resource)) {
                owner.textureStates.RestoreResource(*list, resource);
            }
        }
    }
};

bool StageIntraSubresourceTextureCopy(
    ScarlettCommandList* self,
    void* side,
    ID3D12Resource* resource,
    const D3D12_RESOURCE_DESC& desc,
    const D3D12_TEXTURE_COPY_LOCATION& dstLoc,
    UINT dstX,
    UINT dstY,
    UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION& srcLoc,
    const D3D12_BOX* sourceBox,
    HRESULT& outHr) noexcept
{
    outHr = DXGI_ERROR_UNSUPPORTED;
    if (!self || !self->desktop || !resource ||
        desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        !copy_detail::CanTransitionCopyResource(resource, side)) {
        return false;
    }
    D3D12_BOX srcBoxEff{};
    if (sourceBox) {
        srcBoxEff = *sourceBox;
    } else {
        const UINT mipLevels = desc.MipLevels > 0u ? static_cast<UINT>(desc.MipLevels) : 1u;
        const UINT mip = srcLoc.SubresourceIndex % mipLevels;
        const UINT mipW = static_cast<UINT>((std::max)(UINT64{1}, desc.Width >> mip));
        const UINT mipH = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D)
            ? 1u
            : (std::max)(1u, desc.Height >> mip);
        const UINT mipD = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
            ? (std::max)(1u, static_cast<UINT>(desc.DepthOrArraySize) >> mip)
            : 1u;
        srcBoxEff = D3D12_BOX{0u, 0u, 0u, mipW, mipH, mipD};
    }
    if (srcBoxEff.left >= srcBoxEff.right ||
        srcBoxEff.top >= srcBoxEff.bottom ||
        srcBoxEff.front >= srcBoxEff.back) {
        outHr = E_INVALIDARG;
        return false;
    }
    const UINT copyW = srcBoxEff.right - srcBoxEff.left;
    const UINT copyH = srcBoxEff.bottom - srcBoxEff.top;
    const UINT copyD = srcBoxEff.back - srcBoxEff.front;
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && copyD > UINT16_MAX) {
        outHr = E_INVALIDARG;
        return false;
    }

    ID3D12Device* dev = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> fetchedDev;
    if (!dev && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fetchedDev.GetAddressOf())))) {
        dev = fetchedDev.Get();
    }
    if (!dev) {
        return false;
    }

    D3D12_HEAP_PROPERTIES defHeap{};
    defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC tmpDesc{};
    tmpDesc.Dimension = desc.Dimension;
    tmpDesc.Width = copyW;
    tmpDesc.Height = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) ? 1u : copyH;
    tmpDesc.DepthOrArraySize = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? static_cast<UINT16>(copyD)
        : static_cast<UINT16>(1u);
    tmpDesc.MipLevels = 1u;
    tmpDesc.Format = desc.Format;
    tmpDesc.SampleDesc = desc.SampleDesc;
    tmpDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    tmpDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

    ComPtr<ID3D12Resource> tmpTex;
    outHr = dev->CreateCommittedResource(
        &defHeap, D3D12_HEAP_FLAG_NONE, &tmpDesc,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(tmpTex.GetAddressOf()));
    if (FAILED(outHr)) {
        return false;
    }
    if (!tmpTex) {
        outHr = E_FAIL;
        return false;
    }

    // Keep both resources alive even if recording stops after the first copy.
    ID3D12Resource* const copyResources[]{resource, tmpTex.Get()};
    outHr = RetainCopyResources(self->transferResources, copyResources);
    if (FAILED(outHr)) {
        return false;
    }

    auto& list = *self->desktop.Get();
    auto& textureStates = self->textureStates;
    const UINT subresource = srcLoc.SubresourceIndex;
    outHr = textureStates.Ensure(list, *dev, *resource, subresource, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (FAILED(outHr)) {
        return false;
    }

    D3D12_TEXTURE_COPY_LOCATION tmpLoc{};
    tmpLoc.pResource = tmpTex.Get();
    tmpLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    tmpLoc.SubresourceIndex = 0u;
    // The private scratch subresource promotes from COMMON to COPY_DEST.
    list.CopyTextureRegion(&tmpLoc, 0u, 0u, 0u, &srcLoc, &srcBoxEff);

    outHr = textureStates.Ensure(list, *dev, *resource, subresource, D3D12_RESOURCE_STATE_COPY_DEST);
    if (FAILED(outHr)) {
        textureStates.RestoreResource(list, resource);
        return false;
    }
    D3D12_RESOURCE_BARRIER scratchToSource{};
    scratchToSource.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    scratchToSource.Transition = {
        tmpTex.Get(), tmpLoc.SubresourceIndex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list.ResourceBarrier(1u, &scratchToSource);

    const D3D12_BOX tmpBox{0u, 0u, 0u, copyW, copyH, copyD};
    list.CopyTextureRegion(&dstLoc, dstX, dstY, dstZ, &tmpLoc, &tmpBox);
    if (textureStates.HasMixedState(resource) || !copy_detail::HasClearRestoreTag(resource, side)) {
        textureStates.RestoreResource(list, resource);
    }
    pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(resource, 0ull, UINT64_MAX);
    copy_detail::NoteTexSubSrc();
    outHr = S_OK;
    return true;
}

void CopyTextureRegionCommon(
    ScarlettCommandList* self,
    const D3D12_TEXTURE_COPY_LOCATION* dest,
    UINT dstX,
    UINT dstY,
    UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION* source,
    const D3D12_BOX* sourceBox,
    UINT flags,
    bool isFlagsVariant,
    void* caller)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    const char* const opName = isFlagsVariant ? "CopyTextureRegionFlagsX" : "CopyTextureRegionX";
    const UINT slot = isFlagsVariant ? 0x2A8u : 0x80u;
    if (self->closed) {
        self->RecordFailure(opName, slot, caller, DXGI_ERROR_INVALID_CALL, dstX, dstY, dstZ);
        return;
    }
    copy_detail::PrepareTransfers(self);
    void* const side = copy_detail::SideStateFor(self);

    D3D12_TEXTURE_COPY_LOCATION dstSnap{};
    D3D12_TEXTURE_COPY_LOCATION srcSnap{};
    D3D12_BOX boxSnap{};
    const bool dstOk = dest && FastSehCopyCurrentProcessMemory(&dstSnap, dest, sizeof(dstSnap));
    const bool srcOk = source && FastSehCopyCurrentProcessMemory(&srcSnap, source, sizeof(srcSnap));
    const bool hasBox = sourceBox != nullptr;
    const bool boxOk = !hasBox || FastSehCopyCurrentProcessMemory(&boxSnap, sourceBox, sizeof(boxSnap));

    HRESULT hr = E_INVALIDARG;
    ID3D12Resource* dstNative = nullptr;
    ID3D12Resource* srcNative = nullptr;
    if (dstOk && srcOk && boxOk &&
        (!hasBox || (boxSnap.left < boxSnap.right && boxSnap.top < boxSnap.bottom && boxSnap.front < boxSnap.back))) {
        if (dstSnap.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT &&
            srcSnap.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
            // The placed-readback helper uses its own temporary COMMON transitions.
            if (self->desktop && side && srcSnap.pResource &&
                dstSnap.PlacedFootprint.Footprint.Format != DXGI_FORMAT_UNKNOWN) {
                const auto* titleBuffer = pc_compat::ScarlettResource::TryFromResource(dstSnap.pResource);
                if (titleBuffer && titleBuffer->ActiveCpuAddress()) {
                    cmdlist_core_detail::RestoreTrackedTexture(*self,
                        pc_compat::ScarlettResource::UnwrapIfMaterialized(srcSnap.pResource));
                }
            }
            if (copy_detail::TryRecordPlacedReadback(self, side, dstSnap, dstX, dstY, dstZ,
                                                      srcSnap, hasBox ? &boxSnap : nullptr, hr)) {
                if (FAILED(hr)) {
                    self->RecordFailure(
                        isFlagsVariant ? "CopyTextureRegionFlagsX readback" : "CopyTextureRegionX readback",
                        slot, caller, hr, dstX, dstY, dstZ);
                }
                return;
            }
        }
        dstNative = pc_compat::ScarlettResource::Unwrap(dstSnap.pResource);
        if (dstNative && srcSnap.pResource) {
            const D3D12_RESOURCE_DESC dstDesc = dstNative->GetDesc();
            D3D12_HEAP_PROPERTIES dstHeap{};
            const bool dstReady =
                SUCCEEDED(dstNative->GetHeapProperties(&dstHeap, nullptr)) &&
                dstHeap.Type != D3D12_HEAP_TYPE_UPLOAD &&
                (dstSnap.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
                 dstSnap.SubresourceIndex < copy_detail::MaxTextureSubresources(dstDesc));
            if (dstReady) {
                D3D12_TEXTURE_COPY_LOCATION dstNativeLoc = dstSnap;
                D3D12_TEXTURE_COPY_LOCATION srcNativeLoc = srcSnap;
                dstNativeLoc.pResource = dstNative;
                ComPtr<ID3D12Resource> stagedSrcKeepAlive;
                const bool usedCpuStagedSrc = copy_detail::TryStageUmaPlacedTexture(
                    self, srcSnap, srcNativeLoc, stagedSrcKeepAlive);
                bool srcReady = usedCpuStagedSrc;
                if (usedCpuStagedSrc) {
                    srcNative = srcNativeLoc.pResource;
                } else {
                    srcNative = pc_compat::ScarlettResource::Unwrap(srcSnap.pResource);
                    if (srcNative) {
                        const D3D12_RESOURCE_DESC srcDesc = srcNative->GetDesc();
                        D3D12_HEAP_PROPERTIES srcHeap{};
                        srcReady =
                            SUCCEEDED(srcNative->GetHeapProperties(&srcHeap, nullptr)) &&
                            srcHeap.Type != D3D12_HEAP_TYPE_READBACK &&
                            (srcSnap.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
                             srcSnap.SubresourceIndex < copy_detail::MaxTextureSubresources(srcDesc));
                        srcNativeLoc.pResource = srcNative;
                    }
                }
                if (srcReady) {
                    const bool sameSubresource =
                        dstNative == srcNative &&
                        dstNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
                        srcNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
                        dstNativeLoc.SubresourceIndex == srcNativeLoc.SubresourceIndex;
                    if (sameSubresource) {
                        const bool identicalPosition =
                            (!hasBox && dstX == 0u && dstY == 0u && dstZ == 0u) ||
                            (hasBox && boxSnap.left == dstX && boxSnap.top == dstY && boxSnap.front == dstZ);
                        if (identicalPosition) {
                            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                            return;
                        }
                        // Non-identical intra-subresource region copies (e.g. atlas copies)
                        // are valid; stage through a temporary DEFAULT texture because D3D12
                        // forbids simultaneous COPY_SOURCE and COPY_DEST on one subresource.
                        if (StageIntraSubresourceTextureCopy(
                                self, side, dstNative, dstDesc, dstNativeLoc, dstX, dstY, dstZ,
                                srcNativeLoc, hasBox ? &boxSnap : nullptr, hr)) {
                            return;
                        }
                    } else if (dstNative == srcNative &&
                               (dstNativeLoc.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
                                srcNativeLoc.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)) {
                        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                        return;
                    } else {
                        const DXGI_FORMAT dstFmt = (dstNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
                            ? dstNativeLoc.PlacedFootprint.Footprint.Format
                            : dstDesc.Format;
                        const DXGI_FORMAT srcFmt = (srcNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
                            ? srcNativeLoc.PlacedFootprint.Footprint.Format
                            : srcNative->GetDesc().Format;
                        if (!pc_compat::native_transfer::detail::AreTextureRegionCopyFormatsCompatible(dstFmt, srcFmt)) {
                            static std::atomic<UINT64> s_fmtMismatch{0};
                            UINT64 sample = 0;
                            if (ShouldSampleTrace(s_fmtMismatch, sample)) {
                                pc_compat::Trace("[pc_compat] %s format guard skipped dstFmt=%u srcFmt=%u flags=0x%X (sample=%llu)",
                                                 opName, static_cast<UINT>(dstFmt), static_cast<UINT>(srcFmt),
                                                 flags, static_cast<unsigned long long>(sample));
                            }
                            return;
                        }
                        const UINT dstSub = (dstNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
                            ? dstNativeLoc.SubresourceIndex : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        const UINT srcSub = (srcNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
                            ? srcNativeLoc.SubresourceIndex : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        TrackedCopyBarrierContext barrierCtx{*self};
                        if (copy_detail::IsBufferCached(dstNative, side) ||
                            self->textureStates.IsTracked(dstNative) ||
                            copy_detail::HasClearRestoreTag(dstNative, side)) {
                            barrierCtx.AddTransition(dstNative, dstSub, D3D12_RESOURCE_STATE_COPY_DEST, side,
                                                     self->computeRecording.UmaPoolStateBeforeCopy(dstNative));
                        }
                        if (!usedCpuStagedSrc &&
                            (copy_detail::IsBufferCached(srcNative, side) ||
                             self->textureStates.IsTracked(srcNative) ||
                             copy_detail::HasClearRestoreTag(srcNative, side))) {
                            barrierCtx.AddTransition(srcNative, srcSub, D3D12_RESOURCE_STATE_COPY_SOURCE, side,
                                                     self->computeRecording.UmaPoolStateBeforeCopy(srcNative));
                        }
                        hr = pc_compat::native_transfer::Recorder(
                                 *self->desktop.Get(), self->transferResources,
                                  barrierCtx.HasWork() ? &TrackedCopyBarrierContext::PreSync : nullptr,
                                 barrierCtx.HasWork() ? &barrierCtx : nullptr,
                                 self->cachedDesktopDevice.Get())
                                 .CopyTextureRegion(dstNativeLoc, dstX, dstY, dstZ,
                                                    srcNativeLoc, hasBox ? &boxSnap : nullptr);
                        barrierCtx.Restore(self->desktop.Get());
                        if (SUCCEEDED(hr)) {
                            if (copy_detail::IsBufferCached(dstNative, side)) {
                                self->NotifyIndirectClampBarrierOrWrite(dstNative);
                            }
                            if (!usedCpuStagedSrc) {
                                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                                if (srcSnap.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
                                    copy_detail::NoteTexSubSrc();
                                } else {
                                    copy_detail::NoteTexGpuSrc();
                                }
                            } else {
                                pc_compat::GpuWrittenResourceTracker::Instance().AdvanceWriteEpoch(dstNative);
                            }
                        }
                    }
                }
            }
        }
    }
    if (FAILED(hr)) {
        if (!isFlagsVariant) {
            self->RecordFailure(opName, slot, caller, hr, dstX, dstY, dstZ);
        } else {
            static std::atomic<UINT64> s_copyTex2a8Skip{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(s_copyTex2a8Skip, sample)) {
                const UINT_PTR rva = ResolveCallerRva(caller);
                pc_compat::Trace("[pc_compat] Scarlett CopyTextureRegionFlagsX 0x2A8 skipped list=%p "
                                 "rva=0x%llX dst=%p(ok=%u nat=%p) xyz=%u,%u,%u src=%p(ok=%u nat=%p) "
                                 "box=%p flags=0x%X hr=0x%08lX (sample=%llu)",
                                 self, static_cast<unsigned long long>(rva),
                                 dest, dstOk ? 1u : 0u, dstNative,
                                 dstX, dstY, dstZ,
                                 source, srcOk ? 1u : 0u, srcNative,
                                 sourceBox, flags, static_cast<DWORD>(hr),
                                 static_cast<unsigned long long>(sample));
            }
        }
    }
}

void CopyResourceCommon(
    ScarlettCommandList* self,
    ID3D12Resource* dest,
    ID3D12Resource* source,
    UINT flags,
    bool isFlagsVariant,
    void* caller)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    const char* const opName = isFlagsVariant ? "CopyResourceFlagsX" : "CopyResourceX";
    const UINT slot = isFlagsVariant ? 0x2B0u : 0x88u;
    if (self->closed) {
        self->RecordFailure(opName, slot, caller, DXGI_ERROR_INVALID_CALL,
                            TraceArgValue(dest), TraceArgValue(source), flags);
        return;
    }
    copy_detail::PrepareTransfers(self);
    void* const side = copy_detail::SideStateFor(self);

    HRESULT hr = E_INVALIDARG;
    ID3D12Resource* dstNative = nullptr;
    ID3D12Resource* srcNative = nullptr;
    if (dest && source) {
        // Check self-copy without prematurely materializing lazy proxies.
        ID3D12Resource* const dstMat = pc_compat::ScarlettResource::UnwrapIfMaterialized(dest);
        ID3D12Resource* const srcMat = pc_compat::ScarlettResource::UnwrapIfMaterialized(source);
        if (dest == source || (dstMat && dstMat == srcMat)) {
            if (dstMat) {
                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstMat, 0ull, UINT64_MAX);
            }
            return;
        }
        dstNative = pc_compat::ScarlettResource::Unwrap(dest);
    }
    if (dstNative && source) {
        const D3D12_RESOURCE_DESC dstDesc = dstNative->GetDesc();
        D3D12_HEAP_PROPERTIES dstHeap{};
        const bool dstHeapOk =
            SUCCEEDED(dstNative->GetHeapProperties(&dstHeap, nullptr)) &&
            dstHeap.Type != D3D12_HEAP_TYPE_UPLOAD;
        // Attempt CPU-staged UMA buffer copy before Unwrap(source) so lazy
        // staging sources stay unmaterialized instead of bloating L1 VRAM.
        bool handledByCpuCopy = false;
        if (dstHeapOk &&
            dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            dstDesc.Width > 0ull) {
            if (auto* const srcProxy = pc_compat::ScarlettResource::TryFromResource(source)) {
                ID3D12Resource* const srcNativeMat = srcProxy->NativeResourceIfMaterialized();
                const D3D12_RESOURCE_DESC srcPreviewDesc =
                    srcNativeMat ? srcNativeMat->GetDesc() : srcProxy->ScarlettDesc();
                const bool previewDimsMatch =
                    srcPreviewDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                    srcPreviewDesc.Width == dstDesc.Width &&
                    srcPreviewDesc.Height == dstDesc.Height &&
                    srcPreviewDesc.DepthOrArraySize == dstDesc.DepthOrArraySize &&
                    srcPreviewDesc.MipLevels == dstDesc.MipLevels &&
                    srcPreviewDesc.SampleDesc.Count == dstDesc.SampleDesc.Count;
                if (previewDimsMatch) {
                    HRESULT cpuCopyHr = S_OK;
                    if (copy_detail::TryCopyUmaBufferFromCpu(
                            self, side, dest, 0ull, source, 0ull, dstDesc.Width, cpuCopyHr)) {
                        hr = cpuCopyHr;
                        if (SUCCEEDED(hr)) {
                            self->NotifyIndirectClampBarrierOrWrite(dstNative);
                            const auto* const dstProxy = pc_compat::ScarlettResource::TryFromResource(dest);
                            if (dstProxy && dstProxy->ActiveCpuAddress()) {
                                pc_compat::GpuWrittenResourceTracker::Instance().AdvanceWriteEpoch(dstNative);
                            } else {
                                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                            }
                        }
                        handledByCpuCopy = true;
                    }
                }
            }
        }
        if (!handledByCpuCopy) {
            srcNative = pc_compat::ScarlettResource::Unwrap(source);
            if (srcNative && dstNative == srcNative) {
                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                return;
            }
            if (srcNative) {
                const D3D12_RESOURCE_DESC srcDesc = srcNative->GetDesc();
                if (dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
                    srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
                    !pc_compat::native_transfer::detail::AreTextureResourceCopyFormatsCompatible(
                        dstDesc.Format, srcDesc.Format)) {
                    static std::atomic<UINT64> s_fmtMismatch{0};
                    UINT64 sample = 0;
                    if (ShouldSampleTrace(s_fmtMismatch, sample)) {
                        pc_compat::Trace("[pc_compat] %s format guard skipped dstFmt=%u srcFmt=%u flags=0x%X (sample=%llu)",
                                         opName, static_cast<UINT>(dstDesc.Format), static_cast<UINT>(srcDesc.Format),
                                         flags, static_cast<unsigned long long>(sample));
                    }
                    return;
                }
                D3D12_HEAP_PROPERTIES srcHeap{};
                const bool heapsOk =
                    dstHeapOk &&
                    SUCCEEDED(srcNative->GetHeapProperties(&srcHeap, nullptr)) &&
                    srcHeap.Type != D3D12_HEAP_TYPE_READBACK;
                const bool dimsMatch =
                    dstDesc.Dimension == srcDesc.Dimension &&
                    dstDesc.Width == srcDesc.Width &&
                    dstDesc.Height == srcDesc.Height &&
                    dstDesc.DepthOrArraySize == srcDesc.DepthOrArraySize &&
                    dstDesc.MipLevels == srcDesc.MipLevels &&
                    dstDesc.SampleDesc.Count == srcDesc.SampleDesc.Count;
                if (heapsOk && dimsMatch) {
                    const UINT64 dstBufferReadbackBytes =
                        (dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                         srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                         srcDesc.Width > 0ull)
                            ? dstDesc.Width
                            : 0ull;
                    TrackedCopyBarrierContext barrierCtx{*self};
                    if (copy_detail::IsBufferCached(dstNative, side) ||
                        self->textureStates.IsTracked(dstNative) ||
                        copy_detail::HasClearRestoreTag(dstNative, side)) {
                        barrierCtx.AddTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, side,
                                                 self->computeRecording.UmaPoolStateBeforeCopy(dstNative));
                    }
                    if (copy_detail::IsBufferCached(srcNative, side) ||
                        self->textureStates.IsTracked(srcNative) ||
                        copy_detail::HasClearRestoreTag(srcNative, side)) {
                        barrierCtx.AddTransition(srcNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                 D3D12_RESOURCE_STATE_COPY_SOURCE, side,
                                                 self->computeRecording.UmaPoolStateBeforeCopy(srcNative));
                    }
                    hr = pc_compat::native_transfer::Recorder(
                             *self->desktop.Get(), self->transferResources,
                              barrierCtx.HasWork() ? &TrackedCopyBarrierContext::PreSync : nullptr,
                             barrierCtx.HasWork() ? &barrierCtx : nullptr,
                             self->cachedDesktopDevice.Get())
                             .CopyResource(dest, source);
                    barrierCtx.Restore(self->desktop.Get());
                    if (SUCCEEDED(hr)) {
                        self->NotifyIndirectClampBarrierOrWrite(dstNative);
                        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                        if (dstBufferReadbackBytes > 0ull) {
                            copy_detail::TryQueueBufferReadback(self, side, dest, dstNative, 0ull, dstBufferReadbackBytes);
                        }
                    }
                }
            }
        }
    }
    if (FAILED(hr)) {
        if (!isFlagsVariant) {
            self->RecordFailure(opName, slot, caller, hr,
                                TraceArgValue(dest), TraceArgValue(source));
        } else {
            static std::atomic<UINT64> s_copyRes2b0Skip{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(s_copyRes2b0Skip, sample)) {
                const UINT_PTR rva = ResolveCallerRva(caller);
                pc_compat::Trace("[pc_compat] Scarlett CopyResourceFlagsX 0x2B0 skipped list=%p "
                                 "rva=0x%llX dst=%p(nat=%p) src=%p(nat=%p) flags=0x%X hr=0x%08lX (sample=%llu)",
                                 self, static_cast<unsigned long long>(rva),
                                 dest, dstNative, source, srcNative, flags,
                                 static_cast<DWORD>(hr), static_cast<unsigned long long>(sample));
            }
        }
    }
}

} // namespace

void STDMETHODCALLTYPE ScarlettCommandList::CopyBufferRegionX(
    ScarlettCommandList* self, ID3D12Resource* dest, UINT64 destOffset,
    ID3D12Resource* source, UINT64 sourceOffset, UINT64 bytes)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    copy_detail::PrepareTransfers(self);
    void* const side = copy_detail::SideStateFor(self);
    if (!self->closed && dest && source) {
        // Avoid Unwrap(source) before TryCopyUmaBufferFromCpu so lazy CPU-staging
        // sources do not materialize into L1 VRAM solely for a self-copy check.
        ID3D12Resource* const dstNatSame = pc_compat::ScarlettResource::UnwrapIfMaterialized(dest);
        ID3D12Resource* const srcNatSame = pc_compat::ScarlettResource::UnwrapIfMaterialized(source);
        if ((dest == source || (dstNatSame && dstNatSame == srcNatSame)) && destOffset == sourceOffset) {
            if (dstNatSame && bytes > 0ull) {
                const UINT64 markEnd = (bytes > UINT64_MAX - destOffset) ? UINT64_MAX : (destOffset + bytes);
                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNatSame, destOffset, markEnd);
            }
            return;
        }
    }
    HRESULT cpuCopyHr = S_OK;
    if (copy_detail::TryCopyUmaBufferFromCpu(self, side, dest, destOffset, source, sourceOffset, bytes, cpuCopyHr)) {
        if (FAILED(cpuCopyHr)) {
            self->RecordFailure("CopyBufferRegionX", 0x78, _ReturnAddress(), cpuCopyHr, destOffset, sourceOffset, bytes);
        } else if (ID3D12Resource* const dstNative = pc_compat::ScarlettResource::UnwrapIfMaterialized(dest)) {
            self->NotifyIndirectClampBarrierOrWrite(dstNative);
            const auto* const dstProxy = pc_compat::ScarlettResource::TryFromResource(dest);
            if (dstProxy && dstProxy->ActiveCpuAddress()) {
                // CPU-backed UMA destinations remain CPU-owned after CPU-staged upload;
                // advance writeEpoch without locking out future CPU UMA writes.
                pc_compat::GpuWrittenResourceTracker::Instance().AdvanceWriteEpoch(dstNative);
            } else if (bytes > 0ull) {
                const UINT64 markEnd = (bytes > UINT64_MAX - destOffset) ? UINT64_MAX : (destOffset + bytes);
                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, destOffset, markEnd);
            }
        }
        return;
    }
    if (!self->closed && dest && source && bytes > 0ull) {
        ID3D12Resource* const dstNat = pc_compat::ScarlettResource::Unwrap(dest);
        ID3D12Resource* const srcNat = pc_compat::ScarlettResource::Unwrap(source);
        if (dstNat && dstNat == srcNat && destOffset != sourceOffset) {
            // D3D12 forbids CopyBufferRegion with pDstBuffer == pSrcBuffer even for non-overlapping ranges.
            // Stage GPU-to-GPU self-copies through a temporary DEFAULT buffer.
            HRESULT selfHr = DXGI_ERROR_UNSUPPORTED;
            if (!copy_detail::IsUploadOrReadbackHeap(dstNat, side)) {
                ID3D12Device* dev = self->cachedDesktopDevice.Get();
                ComPtr<ID3D12Device> fetchedDev;
                if (!dev && self->desktop &&
                    SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fetchedDev.GetAddressOf())))) {
                    dev = fetchedDev.Get();
                }
                if (dev) {
                    D3D12_HEAP_PROPERTIES defHeap{};
                    defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
                    D3D12_RESOURCE_DESC tmpDesc{};
                    tmpDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    tmpDesc.Width = bytes;
                    tmpDesc.Height = 1u;
                    tmpDesc.DepthOrArraySize = 1u;
                    tmpDesc.MipLevels = 1u;
                    tmpDesc.Format = DXGI_FORMAT_UNKNOWN;
                    tmpDesc.SampleDesc.Count = 1u;
                    tmpDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    ComPtr<ID3D12Resource> tmpBuf;
                    selfHr = dev->CreateCommittedResource(
                        &defHeap, D3D12_HEAP_FLAG_NONE, &tmpDesc,
                        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(tmpBuf.GetAddressOf()));
                    if (SUCCEEDED(selfHr) && tmpBuf) {
                        if (side) {
                            copy_detail::FlushPendingBarriers(self, side);
                        }
                        const auto previous = self->computeRecording.UmaPoolStateBeforeCopy(dstNat);
                        if (previous != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                            D3D12_RESOURCE_BARRIER toSrc{};
                            toSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            toSrc.Transition = {
                                dstNat, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                previous, D3D12_RESOURCE_STATE_COPY_SOURCE};
                            self->desktop->ResourceBarrier(1u, &toSrc);
                        }
                        self->desktop->CopyBufferRegion(tmpBuf.Get(), 0ull, dstNat, sourceOffset, bytes);
                        D3D12_RESOURCE_BARRIER midBarriers[2]{};
                        UINT midCount = 0u;
                        midBarriers[midCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        midBarriers[midCount].Transition = {
                            tmpBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
                        ++midCount;
                        midBarriers[midCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        midBarriers[midCount].Transition = {
                            dstNat, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
                        ++midCount;
                        self->desktop->ResourceBarrier(midCount, midBarriers);
                        self->desktop->CopyBufferRegion(dstNat, destOffset, tmpBuf.Get(), 0ull, bytes);
                        if (previous != D3D12_RESOURCE_STATE_COPY_DEST) {
                            D3D12_RESOURCE_BARRIER toCommon{};
                            toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            toCommon.Transition = {
                                dstNat, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_COPY_DEST, previous};
                            self->desktop->ResourceBarrier(1u, &toCommon);
                        }
                        copy_detail::RetainTransferResource(self->transferResources, dstNat);
                        copy_detail::RetainTransferResource(self->transferResources, tmpBuf.Get());
                        const UINT64 markEnd = (bytes > UINT64_MAX - destOffset) ? UINT64_MAX : (destOffset + bytes);
                        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNat, destOffset, markEnd);
                        copy_detail::TryQueueBufferReadback(self, side, dest, dstNat, destOffset, bytes);
                        copy_detail::NoteBufGpuSrc();
                        self->NotifyIndirectClampBarrierOrWrite(dstNat);
                    }
                }
            }
            if (FAILED(selfHr)) {
                self->RecordFailure("CopyBufferRegionX", 0x78, _ReturnAddress(), selfHr, destOffset, sourceOffset, bytes);
            }
            return;
        }
    }
    TrackedCopyBarrierContext barrierCtx{*self};
    const bool useCommonCopyBarriers =
        !self->closed && dest && source && bytes > 0ull && dest != source;
    ID3D12Resource* dstNativeForMark = nullptr;
    if (useCommonCopyBarriers) {
        ID3D12Resource* const dstNative = pc_compat::ScarlettResource::Unwrap(dest);
        ID3D12Resource* const srcNative = pc_compat::ScarlettResource::Unwrap(source);
        dstNativeForMark = dstNative;
        if (dstNative && srcNative && dstNative != srcNative) {
            barrierCtx.AddTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                     D3D12_RESOURCE_STATE_COPY_DEST, side,
                                     self->computeRecording.UmaPoolStateBeforeCopy(dstNative));
            barrierCtx.AddTransition(srcNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                     D3D12_RESOURCE_STATE_COPY_SOURCE, side,
                                     self->computeRecording.UmaPoolStateBeforeCopy(srcNative));
        }
    }
    const HRESULT hr = !self->closed
        ? pc_compat::native_transfer::Recorder(*self->desktop.Get(), self->transferResources,
                                                barrierCtx.HasWork() ? &TrackedCopyBarrierContext::PreSync : nullptr,
                                               barrierCtx.HasWork() ? &barrierCtx : nullptr, self->cachedDesktopDevice.Get())
              .CopyBufferRegion(dest, destOffset, source, sourceOffset, bytes)
        : DXGI_ERROR_INVALID_CALL;
    barrierCtx.Restore(self->desktop.Get());
    if (SUCCEEDED(hr)) {
        if (dstNativeForMark) {
            self->NotifyIndirectClampBarrierOrWrite(dstNativeForMark);
        } else if (dest) {
            self->NotifyIndirectClampBarrierOrWrite(pc_compat::ScarlettResource::Unwrap(dest));
        }
        if (useCommonCopyBarriers && dstNativeForMark && bytes > 0ull) {
            const UINT64 markEnd = (bytes > UINT64_MAX - destOffset) ? UINT64_MAX : (destOffset + bytes);
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNativeForMark, destOffset, markEnd);
            copy_detail::TryQueueBufferReadback(self, side, dest, dstNativeForMark, destOffset, bytes);
            copy_detail::NoteBufGpuSrc();
        }
    } else {
        self->RecordFailure("CopyBufferRegionX", 0x78, _ReturnAddress(), hr, destOffset, sourceOffset, bytes);
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::CopyTextureRegionX(
    ScarlettCommandList* self, const D3D12_TEXTURE_COPY_LOCATION* dest, UINT dstX, UINT dstY, UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION* source, const D3D12_BOX* sourceBox)
{
    CopyTextureRegionCommon(self, dest, dstX, dstY, dstZ, source, sourceBox, 0u, false, _ReturnAddress());
}

void STDMETHODCALLTYPE ScarlettCommandList::CopyResourceX(
    ScarlettCommandList* self, ID3D12Resource* dest, ID3D12Resource* source)
{
    CopyResourceCommon(self, dest, source, 0u, false, _ReturnAddress());
}

// Xbox Scarlett ID3D12GraphicsCommandListX::CopyTextureRegionX lives at vtable +0x2A8.
void STDMETHODCALLTYPE ScarlettCommandList::CopyTextureRegionFlagsX(
    ScarlettCommandList* self, const D3D12_TEXTURE_COPY_LOCATION* dest, UINT dstX, UINT dstY, UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION* source, const D3D12_BOX* sourceBox, UINT flags)
{
    CopyTextureRegionCommon(self, dest, dstX, dstY, dstZ, source, sourceBox, flags, true, _ReturnAddress());
}

// Xbox Scarlett ID3D12GraphicsCommandListX::CopyResourceX lives at vtable +0x2B0.
void STDMETHODCALLTYPE ScarlettCommandList::CopyResourceFlagsX(
    ScarlettCommandList* self, ID3D12Resource* dest, ID3D12Resource* source, UINT flags)
{
    CopyResourceCommon(self, dest, source, flags, true, _ReturnAddress());
}

void STDMETHODCALLTYPE ScarlettCommandList::ResolveSubresourceX(
    ScarlettCommandList* self, ID3D12Resource* dest, UINT destSubresource,
    ID3D12Resource* source, UINT sourceSubresource, DXGI_FORMAT format)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    copy_detail::PrepareTransfers(self);
    void* const side = copy_detail::SideStateFor(self);
    TrackedCopyBarrierContext barrierCtx{*self};
    DXGI_FORMAT resolvedFormat =
        pc_compat::TranslateScarlettFormatToDesktop(format, pc_compat::ScarlettFormatUse::RenderTarget);
    ID3D12Resource* const dstNative = (!self->closed && dest) ? pc_compat::ScarlettResource::Unwrap(dest) : nullptr;
    ID3D12Resource* const srcNative = (!self->closed && source) ? pc_compat::ScarlettResource::Unwrap(source) : nullptr;
    if (!self->closed && dstNative && srcNative && dstNative == srcNative) {
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
        return;
    }
    bool useResolveRegion = false;
    D3D12_RECT resolveSrcRect{};
    if (!self->closed && dstNative && srcNative) {
        const D3D12_RESOURCE_DESC dstDesc = dstNative->GetDesc();
        const D3D12_RESOURCE_DESC srcDesc = srcNative->GetDesc();
        if (dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
            srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            if (!pc_compat::native_transfer::detail::AreTextureResourceCopyFormatsCompatible(
                    dstDesc.Format, srcDesc.Format)) {
                static std::atomic<UINT64> s_resFmtGuard{0};
                UINT64 sample = 0;
                if (ShouldSampleTrace(s_resFmtGuard, sample)) {
                    pc_compat::Trace("[pc_compat] ResolveSubresourceX format guard skipped dstFmt=%u srcFmt=%u req=%u (sample=%llu)",
                                     static_cast<UINT>(dstDesc.Format), static_cast<UINT>(srcDesc.Format),
                                     static_cast<UINT>(format), static_cast<unsigned long long>(sample));
                }
                return;
            }
            if (resolvedFormat == DXGI_FORMAT_UNKNOWN ||
                !pc_compat::native_transfer::detail::AreTextureResourceCopyFormatsCompatible(
                    dstDesc.Format, resolvedFormat)) {
                const DXGI_FORMAT standIn = pc_compat::IsTypelessDxgiFormat(dstDesc.Format)
                    ? pc_compat::ResolveScarlettQueryFormat(dstDesc.Format, false, false)
                    : dstDesc.Format;
                if (standIn != DXGI_FORMAT_UNKNOWN) {
                    resolvedFormat = standIn;
                }
            }
            const UINT dstMips = dstDesc.MipLevels > 0u ? static_cast<UINT>(dstDesc.MipLevels) : 1u;
            const UINT srcMips = srcDesc.MipLevels > 0u ? static_cast<UINT>(srcDesc.MipLevels) : 1u;
            const UINT dstMip = destSubresource % dstMips;
            const UINT srcMip = sourceSubresource % srcMips;
            const UINT64 dstW = (std::max)(1ull, dstDesc.Width >> dstMip);
            const UINT dstH = (std::max)(1u, dstDesc.Height >> dstMip);
            const UINT64 srcW = (std::max)(1ull, srcDesc.Width >> srcMip);
            const UINT srcH = (std::max)(1u, srcDesc.Height >> srcMip);
            if ((dstW != srcW || dstH != srcH) &&
                copy_detail::CachedListType(self) == D3D12_COMMAND_LIST_TYPE_DIRECT &&
                dstDesc.SampleDesc.Count == 1u && srcDesc.SampleDesc.Count > 1u &&
                resolvedFormat != DXGI_FORMAT_UNKNOWN) {
                const UINT copyW = static_cast<UINT>((std::min)(dstW, srcW));
                const UINT copyH = (std::min)(dstH, srcH);
                resolveSrcRect = D3D12_RECT{0, 0, static_cast<LONG>(copyW), static_cast<LONG>(copyH)};
                useResolveRegion = (copyW > 0u && copyH > 0u);
            }
        }
    }
    if (!self->closed && dest && source && dest != source &&
        copy_detail::CachedListType(self) == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        if (dstNative && (self->textureStates.IsTracked(dstNative) || copy_detail::HasClearRestoreTag(dstNative, side))) {
            barrierCtx.AddTransition(dstNative, destSubresource, D3D12_RESOURCE_STATE_RESOLVE_DEST, side);
        }
        if (srcNative && (self->textureStates.IsTracked(srcNative) || copy_detail::HasClearRestoreTag(srcNative, side))) {
            barrierCtx.AddTransition(srcNative, sourceSubresource, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, side);
        }
    }
    HRESULT hr = DXGI_ERROR_INVALID_CALL;
    if (!self->closed) {
        if (useResolveRegion && self->desktop) {
            ComPtr<ID3D12GraphicsCommandList1> list1;
            if (SUCCEEDED(self->desktop.As(&list1)) && list1) {
                ID3D12Resource* const resolveResources[]{dstNative, srcNative};
                hr = RetainCopyResources(self->transferResources, resolveResources);
                if (SUCCEEDED(hr)) {
                    hr = TrackedCopyBarrierContext::PreSync(self->desktop.Get(), srcNative, true, &barrierCtx);
                }
                if (SUCCEEDED(hr)) {
                    list1->ResolveSubresourceRegion(
                        dstNative, destSubresource, 0u, 0u,
                        srcNative, sourceSubresource, &resolveSrcRect,
                        resolvedFormat, D3D12_RESOLVE_MODE_AVERAGE);
                }
            } else {
                hr = pc_compat::native_transfer::Recorder(
                         *self->desktop.Get(), self->transferResources,
                          barrierCtx.HasWork() ? &TrackedCopyBarrierContext::PreSync : nullptr,
                         barrierCtx.HasWork() ? &barrierCtx : nullptr, self->cachedDesktopDevice.Get())
                         .ResolveSubresource(dest, destSubresource, source, sourceSubresource, resolvedFormat);
            }
        } else {
            hr = pc_compat::native_transfer::Recorder(
                     *self->desktop.Get(), self->transferResources,
                      barrierCtx.HasWork() ? &TrackedCopyBarrierContext::PreSync : nullptr,
                     barrierCtx.HasWork() ? &barrierCtx : nullptr, self->cachedDesktopDevice.Get())
                     .ResolveSubresource(dest, destSubresource, source, sourceSubresource, resolvedFormat);
        }
    }
    barrierCtx.Restore(self->desktop.Get());
    if (SUCCEEDED(hr)) {
        if (dest) {
            if (ID3D12Resource* const dstNat = pc_compat::ScarlettResource::UnwrapIfMaterialized(dest)) {
                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNat, 0ull, UINT64_MAX);
            }
        }
    } else {
        self->RecordFailure("ResolveSubresourceX", 0x98, _ReturnAddress(), hr,
                            destSubresource, sourceSubresource, static_cast<UINT>(format));
    }
}

// Scarlett ID3D12GraphicsCommandListX::CopyMemoryToMemory lives at vtable +0x1F0.
void STDMETHODCALLTYPE ScarlettCommandList::CopyMemoryToMemoryX(
    ScarlettCommandList* self, UINT64 dstAddress, UINT64 srcAddress, UINT64 sizeInBytes, UINT flags)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("CopyMemoryToMemoryX", 0x1F0, _ReturnAddress(), DXGI_ERROR_INVALID_CALL, sizeInBytes);
        return;
    }
    bool copied = false;
    if (dstAddress && srcAddress && sizeInBytes > 0ull && sizeInBytes <= (64ull * 1024ull * 1024ull)) {
        copied = copy_detail::MirrorUmaCpuToCpu(dstAddress, 0ull, srcAddress, 0ull, sizeInBytes);
        if (copied) {
            ++self->cpuCopyMutationEpoch;
            self->NotifyIndirectClampBarrierOrWrite(nullptr);
        }
    }
    copy_detail::NoteCopyMem();
    static std::atomic<UINT64> copyMemCount{0};
    UINT64 sample = 0;
    if (copy_detail::HotDebugTraceEnabled() && ShouldSampleTrace(copyMemCount, sample)) {
        pc_compat::Trace("[pc_compat] Scarlett CopyMemoryToMemoryX dst=0x%llX src=0x%llX bytes=0x%llX flags=0x%X copied=%u (sample=%llu)",
                         static_cast<unsigned long long>(dstAddress),
                         static_cast<unsigned long long>(srcAddress),
                         static_cast<unsigned long long>(sizeInBytes),
                         flags, copied ? 1u : 0u,
                         static_cast<unsigned long long>(sample));
    }
}

} // namespace pc_compat::d3d12_internal
