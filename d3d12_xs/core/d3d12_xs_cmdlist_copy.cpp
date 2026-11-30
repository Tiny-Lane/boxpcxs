#include "d3d12_xs_internal.h"
#include "../scarlett_native_transfers.h"
#include "../scarlett_gpu_written_tracker.h"

#include <atomic>
#include <cstdint>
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

struct CommonCopyBarrierContext {
    D3D12_RESOURCE_BARRIER pre[2]{};
    D3D12_RESOURCE_BARRIER post[2]{};
    UINT count = 0u;
    bool emitted = false;

    void AddTransition(
        ID3D12Resource* res, UINT subresource, D3D12_RESOURCE_STATES copyState,
        void* side = nullptr,
        D3D12_RESOURCE_STATES previous = D3D12_RESOURCE_STATE_COMMON) noexcept
    {
        if (!res || previous == copyState || count >= 2u ||
            !copy_detail::CanTransitionCopyResource(res, side)) {
            return;
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        b.Transition.pResource = res;
        b.Transition.Subresource = subresource;
        b.Transition.StateBefore = previous;
        b.Transition.StateAfter = copyState;
        pre[count] = b;
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        post[count] = b;
        ++count;
    }

    static HRESULT PreSync(
        ID3D12GraphicsCommandList* list, ID3D12Resource*, bool, void* ctx) noexcept
    {
        auto* self = static_cast<CommonCopyBarrierContext*>(ctx);
        if (self && list && self->count > 0u && !self->emitted) {
            list->ResourceBarrier(self->count, self->pre);
            self->emitted = true;
        }
        return S_OK;
    }

    void Restore(ID3D12GraphicsCommandList* list) noexcept
    {
        if (list && emitted && count > 0u) {
            list->ResourceBarrier(count, post);
            emitted = false;
        }
    }
};

} // namespace

void STDMETHODCALLTYPE ScarlettCommandList::CopyBufferRegionX(
    ScarlettCommandList* self, ID3D12Resource* dest, UINT64 destOffset,
    ID3D12Resource* source, UINT64 sourceOffset, UINT64 bytes)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->desktop && !self->closed) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    copy_detail::PrepareTransfers(self);
    void* const side = copy_detail::SideStateFor(self);
    if (!self->closed && dest && source) {
        ID3D12Resource* const dstNatSame = pc_compat::ScarlettResource::Unwrap(dest);
        ID3D12Resource* const srcNatSame = pc_compat::ScarlettResource::Unwrap(source);
        if (dstNatSame && dstNatSame == srcNatSame && destOffset == sourceOffset) {
            if (bytes > 0ull) {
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
                        const bool doCommonTransitions = true;
                        const auto previous = self->computeRecording.UmaPoolStateBeforeCopy(dstNat);
                        if (doCommonTransitions && previous != D3D12_RESOURCE_STATE_COPY_SOURCE) {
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
                        if (doCommonTransitions) {
                            midBarriers[midCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            midBarriers[midCount].Transition = {
                                dstNat, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
                            ++midCount;
                        }
                        self->desktop->ResourceBarrier(midCount, midBarriers);
                        self->desktop->CopyBufferRegion(dstNat, destOffset, tmpBuf.Get(), 0ull, bytes);
                        if (doCommonTransitions && previous != D3D12_RESOURCE_STATE_COPY_DEST) {
                            D3D12_RESOURCE_BARRIER toCommon{};
                            toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            toCommon.Transition = {
                                dstNat, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_COPY_DEST, previous};
                            self->desktop->ResourceBarrier(1u, &toCommon);
                        }
                        copy_detail::RetainTransferResource(self->transferResources, dstNat);
                        copy_detail::RetainTransferResource(self->transferResources, tmpBuf.Get());
                        if (doCommonTransitions) {
                            const UINT64 markEnd = (bytes > UINT64_MAX - destOffset) ? UINT64_MAX : (destOffset + bytes);
                            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNat, destOffset, markEnd);
                            copy_detail::TryQueueBufferReadback(self, side, dest, dstNat, destOffset, bytes);
                            copy_detail::NoteBufGpuSrc();
                        }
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
    CommonCopyBarrierContext barrierCtx{};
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
                                               barrierCtx.count > 0u ? &CommonCopyBarrierContext::PreSync : nullptr,
                                               barrierCtx.count > 0u ? &barrierCtx : nullptr, self->cachedDesktopDevice.Get())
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
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->desktop && !self->closed) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    copy_detail::PrepareTransfers(self);
    void* const side = copy_detail::SideStateFor(self);
    if (!self->closed && dest && source) {
        ID3D12Resource* const dstNatCheck = pc_compat::ScarlettResource::Unwrap(dest->pResource);
        ID3D12Resource* const srcNatCheck = pc_compat::ScarlettResource::Unwrap(source->pResource);
        if (dstNatCheck && srcNatCheck && dstNatCheck == srcNatCheck &&
            (dest->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
             source->Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
             dest->SubresourceIndex == source->SubresourceIndex)) {
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNatCheck, 0ull, UINT64_MAX);
            return;
        }
        if (dstNatCheck && srcNatCheck) {
            const DXGI_FORMAT dstFmt = (dest->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
                ? dest->PlacedFootprint.Footprint.Format
                : dstNatCheck->GetDesc().Format;
            const DXGI_FORMAT srcFmt = (source->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
                ? source->PlacedFootprint.Footprint.Format
                : srcNatCheck->GetDesc().Format;
            if (!pc_compat::native_transfer::detail::AreTextureRegionCopyFormatsCompatible(dstFmt, srcFmt)) {
                static std::atomic<UINT64> s_fmtMismatch80{0};
                UINT64 sample = 0;
                if (ShouldSampleTrace(s_fmtMismatch80, sample)) {
                    pc_compat::Trace("[pc_compat] CopyTextureRegionX format guard skipped dstFmt=%u srcFmt=%u (sample=%llu)",
                                     static_cast<UINT>(dstFmt), static_cast<UINT>(srcFmt),
                                     static_cast<unsigned long long>(sample));
                }
                return;
            }
        }
    }
    if (!self->closed && dest && source &&
        dest->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT &&
        source->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
        HRESULT readbackHr = S_OK;
        if (copy_detail::TryRecordPlacedReadback(self, side, *dest, dstX, dstY, dstZ, *source, sourceBox, readbackHr)) {
            if (FAILED(readbackHr)) {
                self->RecordFailure("CopyTextureRegionX readback", 0x80, _ReturnAddress(),
                                    readbackHr, dstX, dstY, dstZ);
            }
            return;
        }
    }
    CommonCopyBarrierContext barrierCtx{};
    D3D12_TEXTURE_COPY_LOCATION effectiveSrc{};
    ComPtr<ID3D12Resource> stagedSrcKeepAlive;
    bool usedCpuStagedSrc = false;
    ID3D12Resource* dstNativeForMark = nullptr;
    if (!self->closed && dest && source) {
        ID3D12Resource* const dstNative = pc_compat::ScarlettResource::Unwrap(dest->pResource);
        dstNativeForMark = dstNative;
        if (dstNative && (copy_detail::IsBufferCached(dstNative, side) || copy_detail::HasClearRestoreTag(dstNative, side))) {
            const UINT dstSub = (dest->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
                ? dest->SubresourceIndex : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrierCtx.AddTransition(dstNative, dstSub, D3D12_RESOURCE_STATE_COPY_DEST, side,
                                     self->computeRecording.UmaPoolStateBeforeCopy(dstNative));
        }
        usedCpuStagedSrc = copy_detail::TryStageUmaPlacedTexture(self, *source, effectiveSrc, stagedSrcKeepAlive);
        if (!usedCpuStagedSrc) {
            ID3D12Resource* const srcNative = pc_compat::ScarlettResource::Unwrap(source->pResource);
            if (srcNative && (copy_detail::IsBufferCached(srcNative, side) || copy_detail::HasClearRestoreTag(srcNative, side))) {
                const UINT srcSub = (source->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
                    ? source->SubresourceIndex : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                barrierCtx.AddTransition(srcNative, srcSub, D3D12_RESOURCE_STATE_COPY_SOURCE, side,
                                         self->computeRecording.UmaPoolStateBeforeCopy(srcNative));
            }
        }
    }
    const D3D12_TEXTURE_COPY_LOCATION* const srcArg = usedCpuStagedSrc ? &effectiveSrc : source;
    const HRESULT hr = !self->closed && dest && source
        ? pc_compat::native_transfer::Recorder(*self->desktop.Get(), self->transferResources,
                                               barrierCtx.count > 0u ? &CommonCopyBarrierContext::PreSync : nullptr,
                                               barrierCtx.count > 0u ? &barrierCtx : nullptr, self->cachedDesktopDevice.Get())
              .CopyTextureRegion(*dest, dstX, dstY, dstZ, *srcArg, sourceBox)
        : (self->closed ? DXGI_ERROR_INVALID_CALL : E_INVALIDARG);
    barrierCtx.Restore(self->desktop.Get());
    if (SUCCEEDED(hr)) {
        if (dstNativeForMark) {
            pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(dstNativeForMark);
        }
        if (!usedCpuStagedSrc && dstNativeForMark) {
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNativeForMark, 0ull, UINT64_MAX);
            if (source && source->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
                copy_detail::NoteTexSubSrc();
            } else {
                copy_detail::NoteTexGpuSrc();
            }
        }
    } else {
        self->RecordFailure("CopyTextureRegionX", 0x80, _ReturnAddress(), hr, dstX, dstY, dstZ);
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::CopyResourceX(
    ScarlettCommandList* self, ID3D12Resource* dest, ID3D12Resource* source)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->desktop && !self->closed) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    copy_detail::PrepareTransfers(self);
    void* const side = copy_detail::SideStateFor(self);
    UINT64 dstBufferReadbackBytes = 0ull;
    if (!self->closed && dest && source) {
        ID3D12Resource* const srcNatSame = pc_compat::ScarlettResource::Unwrap(source);
        ID3D12Resource* const dstNatSame = pc_compat::ScarlettResource::Unwrap(dest);
        if (dstNatSame && dstNatSame == srcNatSame) {
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNatSame, 0ull, UINT64_MAX);
            return;
        }
        if (srcNatSame && dstNatSame) {
            const D3D12_RESOURCE_DESC srcD = srcNatSame->GetDesc();
            const D3D12_RESOURCE_DESC dstD = dstNatSame->GetDesc();
            if (dstD.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
                srcD.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
                !pc_compat::native_transfer::detail::AreTextureResourceCopyFormatsCompatible(dstD.Format, srcD.Format)) {
                static std::atomic<UINT64> s_fmtMismatch88{0};
                UINT64 sample = 0;
                if (ShouldSampleTrace(s_fmtMismatch88, sample)) {
                    pc_compat::Trace("[pc_compat] CopyResourceX format guard skipped dstFmt=%u srcFmt=%u (sample=%llu)",
                                     static_cast<UINT>(dstD.Format), static_cast<UINT>(srcD.Format),
                                     static_cast<unsigned long long>(sample));
                }
                return;
            }
            if (dstD.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                srcD.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                srcD.Width == dstD.Width && srcD.Width > 0ull) {
                dstBufferReadbackBytes = dstD.Width;
            }
        }
    }
    if (!self->closed && dest && source && dest != source) {
        ID3D12Resource* const srcNatCheck = pc_compat::ScarlettResource::Unwrap(source);
        ID3D12Resource* const dstNatCheck = pc_compat::ScarlettResource::Unwrap(dest);
        if (srcNatCheck && dstNatCheck && srcNatCheck != dstNatCheck) {
            const D3D12_RESOURCE_DESC srcD = srcNatCheck->GetDesc();
            const D3D12_RESOURCE_DESC dstD = dstNatCheck->GetDesc();
            if (srcD.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                dstD.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                srcD.Width == dstD.Width && srcD.Width > 0ull) {
                HRESULT cpuCopyHr = S_OK;
                if (copy_detail::TryCopyUmaBufferFromCpu(self, side, dest, 0ull, source, 0ull, srcD.Width, cpuCopyHr)) {
                    if (FAILED(cpuCopyHr)) {
                        self->RecordFailure("CopyResourceX", 0x88, _ReturnAddress(), cpuCopyHr,
                                            reinterpret_cast<UINT_PTR>(dest), reinterpret_cast<UINT_PTR>(source));
                    }
                    return;
                }
            }
        }
    }
    CommonCopyBarrierContext barrierCtx{};
    ID3D12Resource* dstNativeForMark = nullptr;
    if (!self->closed && dest && source && dest != source) {
        ID3D12Resource* const dstNative = pc_compat::ScarlettResource::Unwrap(dest);
        ID3D12Resource* const srcNative = pc_compat::ScarlettResource::Unwrap(source);
        dstNativeForMark = dstNative;
        if (dstNative && (copy_detail::IsBufferCached(dstNative, side) || copy_detail::HasClearRestoreTag(dstNative, side))) {
            barrierCtx.AddTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                     D3D12_RESOURCE_STATE_COPY_DEST, side,
                                     self->computeRecording.UmaPoolStateBeforeCopy(dstNative));
        }
        if (srcNative && (copy_detail::IsBufferCached(srcNative, side) || copy_detail::HasClearRestoreTag(srcNative, side))) {
            barrierCtx.AddTransition(srcNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                     D3D12_RESOURCE_STATE_COPY_SOURCE, side,
                                     self->computeRecording.UmaPoolStateBeforeCopy(srcNative));
        }
    }
    const HRESULT hr = !self->closed
        ? pc_compat::native_transfer::Recorder(*self->desktop.Get(), self->transferResources,
                                               barrierCtx.count > 0u ? &CommonCopyBarrierContext::PreSync : nullptr,
                                               barrierCtx.count > 0u ? &barrierCtx : nullptr, self->cachedDesktopDevice.Get())
              .CopyResource(dest, source)
        : DXGI_ERROR_INVALID_CALL;
    barrierCtx.Restore(self->desktop.Get());
    if (SUCCEEDED(hr)) {
        if (dstNativeForMark) {
            self->NotifyIndirectClampBarrierOrWrite(dstNativeForMark);
        } else if (dest) {
            self->NotifyIndirectClampBarrierOrWrite(pc_compat::ScarlettResource::Unwrap(dest));
        }
        if (dstNativeForMark) {
            pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(dstNativeForMark);
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNativeForMark, 0ull, UINT64_MAX);
            if (dstBufferReadbackBytes > 0ull) {
                copy_detail::TryQueueBufferReadback(self, side, dest, dstNativeForMark, 0ull, dstBufferReadbackBytes);
            }
        }
    } else {
        self->RecordFailure("CopyResourceX", 0x88, _ReturnAddress(), hr,
                            reinterpret_cast<UINT_PTR>(dest), reinterpret_cast<UINT_PTR>(source));
    }
}

// Xbox Scarlett ID3D12GraphicsCommandListX::CopyTextureRegionX lives at vtable +0x2A8.
void STDMETHODCALLTYPE ScarlettCommandList::CopyTextureRegionFlagsX(
    ScarlettCommandList* self, const D3D12_TEXTURE_COPY_LOCATION* dest, UINT dstX, UINT dstY, UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION* source, const D3D12_BOX* sourceBox, UINT flags)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("CopyTextureRegionFlagsX", 0x2A8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            dstX, dstY, dstZ);
        return;
    }
    if (self->desktop) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    copy_detail::PrepareTransfers(self);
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
            srcSnap.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
            copy_detail::TryRecordPlacedReadback(self, copy_detail::SideStateFor(self), dstSnap, dstX, dstY, dstZ,
                                                 srcSnap, hasBox ? &boxSnap : nullptr, hr)) {
            if (FAILED(hr)) {
                self->RecordFailure("CopyTextureRegionFlagsX readback", 0x2A8, _ReturnAddress(), hr,
                                    dstX, dstY, dstZ);
            }
            return;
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
                    if (dstNative == srcNative &&
                        (dstNativeLoc.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
                         srcNativeLoc.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
                         dstNativeLoc.SubresourceIndex == srcNativeLoc.SubresourceIndex)) {
                        hr = S_OK;
                        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                    } else {
                        const DXGI_FORMAT dstFmt = (dstNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
                            ? dstNativeLoc.PlacedFootprint.Footprint.Format
                            : dstDesc.Format;
                        const DXGI_FORMAT srcFmt = (srcNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
                            ? srcNativeLoc.PlacedFootprint.Footprint.Format
                            : srcNative->GetDesc().Format;
                        if (!pc_compat::native_transfer::detail::AreTextureRegionCopyFormatsCompatible(dstFmt, srcFmt)) {
                            hr = E_INVALIDARG;
                        } else {
                            const UINT dstSub = (dstNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
                                ? dstNativeLoc.SubresourceIndex : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                            const UINT srcSub = (srcNativeLoc.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
                                ? srcNativeLoc.SubresourceIndex : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                            void* const side = copy_detail::SideStateFor(self);
                            CommonCopyBarrierContext barrierCtx{};
                            {
                                if (copy_detail::IsBufferCached(dstNative, side) ||
                                    copy_detail::HasClearRestoreTag(dstNative, side)) {
                                    barrierCtx.AddTransition(dstNative, dstSub, D3D12_RESOURCE_STATE_COPY_DEST, side,
                                                             self->computeRecording.UmaPoolStateBeforeCopy(dstNative));
                                }
                                if (!usedCpuStagedSrc &&
                                    (copy_detail::IsBufferCached(srcNative, side) ||
                                     copy_detail::HasClearRestoreTag(srcNative, side))) {
                                    barrierCtx.AddTransition(srcNative, srcSub, D3D12_RESOURCE_STATE_COPY_SOURCE, side,
                                                             self->computeRecording.UmaPoolStateBeforeCopy(srcNative));
                                }
                            }
                            hr = pc_compat::native_transfer::Recorder(
                                     *self->desktop.Get(), self->transferResources,
                                     &CommonCopyBarrierContext::PreSync, &barrierCtx,
                                     self->cachedDesktopDevice.Get())
                                     .CopyTextureRegion(dstNativeLoc, dstX, dstY, dstZ,
                                                        srcNativeLoc, hasBox ? &boxSnap : nullptr);
                            barrierCtx.Restore(self->desktop.Get());
                            if (SUCCEEDED(hr)) {
                                pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(dstNative);
                            }
                            if (SUCCEEDED(hr) && !usedCpuStagedSrc) {
                                pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                                if (srcSnap.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
                                    copy_detail::NoteTexSubSrc();
                                } else {
                                    copy_detail::NoteTexGpuSrc();
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    if (FAILED(hr)) {
        static std::atomic<UINT64> s_copyTex2a8Skip{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(s_copyTex2a8Skip, sample)) {
            const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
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

// Xbox Scarlett ID3D12GraphicsCommandListX::CopyResourceX lives at vtable +0x2B0.
void STDMETHODCALLTYPE ScarlettCommandList::CopyResourceFlagsX(
    ScarlettCommandList* self, ID3D12Resource* dest, ID3D12Resource* source, UINT flags)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("CopyResourceFlagsX", 0x2B0, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            TraceArgValue(dest), TraceArgValue(source), flags);
        return;
    }
    if (self->desktop) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    copy_detail::PrepareTransfers(self);
    HRESULT hr = E_INVALIDARG;
    ID3D12Resource* const dstNative = pc_compat::ScarlettResource::Unwrap(dest);
    ID3D12Resource* const srcNative = pc_compat::ScarlettResource::Unwrap(source);
    if (dstNative && srcNative && dstNative == srcNative) {
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
        return;
    }
    if (dstNative && srcNative && dstNative != srcNative) {
        const D3D12_RESOURCE_DESC dstDesc = dstNative->GetDesc();
        const D3D12_RESOURCE_DESC srcDesc = srcNative->GetDesc();
        D3D12_HEAP_PROPERTIES dstHeap{};
        D3D12_HEAP_PROPERTIES srcHeap{};
        const bool heapsOk =
            SUCCEEDED(dstNative->GetHeapProperties(&dstHeap, nullptr)) &&
            SUCCEEDED(srcNative->GetHeapProperties(&srcHeap, nullptr)) &&
            dstHeap.Type != D3D12_HEAP_TYPE_UPLOAD &&
            srcHeap.Type != D3D12_HEAP_TYPE_READBACK;
        const bool dimsMatch =
            dstDesc.Dimension == srcDesc.Dimension &&
            dstDesc.Width == srcDesc.Width &&
            dstDesc.Height == srcDesc.Height &&
            dstDesc.DepthOrArraySize == srcDesc.DepthOrArraySize &&
            dstDesc.MipLevels == srcDesc.MipLevels &&
            dstDesc.SampleDesc.Count == srcDesc.SampleDesc.Count;
        const bool formatsOk =
            (dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
             srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) ||
            pc_compat::native_transfer::detail::AreTextureResourceCopyFormatsCompatible(
                dstDesc.Format, srcDesc.Format);
        if (heapsOk && dimsMatch && formatsOk) {
            void* const side = copy_detail::SideStateFor(self);
            HRESULT cpuCopyHr = S_OK;
            if (dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                srcDesc.Width > 0ull &&
                copy_detail::TryCopyUmaBufferFromCpu(self, side, dest, 0ull, source, 0ull, srcDesc.Width, cpuCopyHr)) {
                hr = cpuCopyHr;
            } else {
                CommonCopyBarrierContext barrierCtx{};
                {
                    if (copy_detail::IsBufferCached(dstNative, side) ||
                        copy_detail::HasClearRestoreTag(dstNative, side)) {
                        barrierCtx.AddTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, side,
                                                 self->computeRecording.UmaPoolStateBeforeCopy(dstNative));
                    }
                    if (copy_detail::IsBufferCached(srcNative, side) ||
                        copy_detail::HasClearRestoreTag(srcNative, side)) {
                        barrierCtx.AddTransition(srcNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                 D3D12_RESOURCE_STATE_COPY_SOURCE, side,
                                                 self->computeRecording.UmaPoolStateBeforeCopy(srcNative));
                    }
                }
                hr = pc_compat::native_transfer::Recorder(
                         *self->desktop.Get(), self->transferResources,
                         &CommonCopyBarrierContext::PreSync, &barrierCtx,
                         self->cachedDesktopDevice.Get())
                         .CopyResource(dstNative, srcNative);
                barrierCtx.Restore(self->desktop.Get());
                if (SUCCEEDED(hr)) {
                    pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(dstNative, 0ull, UINT64_MAX);
                    if (dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && dstDesc.Width > 0ull) {
                        copy_detail::TryQueueBufferReadback(self, side, dest, dstNative, 0ull, dstDesc.Width);
                    }
                }
            }
        }
    }
    if (FAILED(hr)) {
        static std::atomic<UINT64> s_copyRes2b0Skip{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(s_copyRes2b0Skip, sample)) {
            const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
            pc_compat::Trace("[pc_compat] Scarlett CopyResourceFlagsX 0x2B0 skipped list=%p "
                             "rva=0x%llX dst=%p(nat=%p) src=%p(nat=%p) flags=0x%X hr=0x%08lX (sample=%llu)",
                             self, static_cast<unsigned long long>(rva),
                             dest, dstNative, source, srcNative, flags,
                             static_cast<DWORD>(hr), static_cast<unsigned long long>(sample));
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::ResolveSubresourceX(
    ScarlettCommandList* self, ID3D12Resource* dest, UINT destSubresource,
    ID3D12Resource* source, UINT sourceSubresource, DXGI_FORMAT format)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->desktop && !self->closed) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
    }
    copy_detail::PrepareTransfers(self);
    void* const side = copy_detail::SideStateFor(self);
    CommonCopyBarrierContext barrierCtx{};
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
        if (dstNative && copy_detail::HasClearRestoreTag(dstNative, side)) {
            barrierCtx.AddTransition(dstNative, destSubresource, D3D12_RESOURCE_STATE_RESOLVE_DEST, side);
        }
        if (srcNative && copy_detail::HasClearRestoreTag(srcNative, side)) {
            barrierCtx.AddTransition(srcNative, sourceSubresource, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, side);
        }
    }
    HRESULT hr = DXGI_ERROR_INVALID_CALL;
    if (!self->closed) {
        if (useResolveRegion && self->desktop) {
            ComPtr<ID3D12GraphicsCommandList1> list1;
            if (SUCCEEDED(self->desktop.As(&list1)) && list1) {
                if (barrierCtx.count > 0u) {
                    CommonCopyBarrierContext::PreSync(self->desktop.Get(), srcNative, true, &barrierCtx);
                }
                list1->ResolveSubresourceRegion(
                    dstNative, destSubresource, 0u, 0u,
                    srcNative, sourceSubresource, &resolveSrcRect,
                    resolvedFormat, D3D12_RESOLVE_MODE_AVERAGE);
                copy_detail::RetainTransferResource(self->transferResources, dstNative);
                copy_detail::RetainTransferResource(self->transferResources, srcNative);
                hr = S_OK;
            } else {
                hr = pc_compat::native_transfer::Recorder(
                         *self->desktop.Get(), self->transferResources,
                         barrierCtx.count > 0u ? &CommonCopyBarrierContext::PreSync : nullptr,
                         barrierCtx.count > 0u ? &barrierCtx : nullptr, self->cachedDesktopDevice.Get())
                         .ResolveSubresource(dest, destSubresource, source, sourceSubresource, resolvedFormat);
            }
        } else {
            hr = pc_compat::native_transfer::Recorder(
                     *self->desktop.Get(), self->transferResources,
                     barrierCtx.count > 0u ? &CommonCopyBarrierContext::PreSync : nullptr,
                     barrierCtx.count > 0u ? &barrierCtx : nullptr, self->cachedDesktopDevice.Get())
                     .ResolveSubresource(dest, destSubresource, source, sourceSubresource, resolvedFormat);
        }
    }
    barrierCtx.Restore(self->desktop.Get());
    if (SUCCEEDED(hr)) {
        if (dest) {
            if (ID3D12Resource* const dstNat = pc_compat::ScarlettResource::UnwrapIfMaterialized(dest)) {
                pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(dstNat);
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
