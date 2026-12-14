#pragma once

#include "uma_payload_digest.h"
#include "uma_subresource_transfer.h"
#include "uma_upload_detile.h"
#include "uma_upload_layout.h"
#include "uma_upload_memory.h"

#include <d3d12.h>

#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace pc_compat::uma_upload_detail {

// Checks whether a destination texture heap can accept UMA CPU/GPU uploads.
// Async Copy / Compute detile queues require an explicit DEFAULT or non-CPU-accessible
// CUSTOM L0/L1 heap; synchronous recorded uploads only exclude UPLOAD/READBACK heaps.
[[nodiscard]] inline bool IsUploadableTextureDestinationHeap(
    ID3D12Resource& destTexture,
    bool requireStrictDeviceHeap) noexcept
{
    D3D12_HEAP_PROPERTIES heap{};
    if (FAILED(destTexture.GetHeapProperties(&heap, nullptr))) {
        // Reserved (tiled) resources have no single backing heap and always accept
        // GPU copy/detile uploads into their mapped 64 KiB tiles.
        if (destTexture.GetDesc().Layout == D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE) {
            return true;
        }
        return !requireStrictDeviceHeap;
    }
    if (heap.Type == D3D12_HEAP_TYPE_UPLOAD ||
        heap.Type == D3D12_HEAP_TYPE_READBACK) {
        return false;
    }
    if (!requireStrictDeviceHeap) {
        return true;
    }
    if (heap.Type == D3D12_HEAP_TYPE_DEFAULT) {
        return true;
    }
    return heap.Type == D3D12_HEAP_TYPE_CUSTOM &&
           heap.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE &&
           (heap.MemoryPoolPreference == D3D12_MEMORY_POOL_L0 ||
            heap.MemoryPoolPreference == D3D12_MEMORY_POOL_L1);
}

using StreamingPoolPeerPagesFn = bool (*)(uint64_t, uint64_t&, uint64_t&) noexcept;

// Resolves a readable CPU virtual address for a subresource storage span across:
//   1. optional active synthetic base (same alias / pool as prior subresource),
//   2. original title VA,
//   3. Scarlett UMA alias VA,
//   4. Streaming Pool B / Pool A peer pages.
// Returns true and writes outResolvedVa when every segment of storage is readable.
[[nodiscard]] inline bool ResolveUmaStorageAddressWithPeers(
    const ScarlettSubresourceStorage& storage,
    UINT64 origSpanVa,
    UINT64 activeCandidateVa,
    UINT64& outResolvedVa,
    StreamingPoolPeerPagesFn resolvePeerPages = nullptr) noexcept
{
    outResolvedVa = 0ull;
    if (origSpanVa == 0ull) {
        return false;
    }
    const auto tryProbe = [&](UINT64 candidateVa) noexcept -> bool {
        return ProbeStorageAlias(storage, candidateVa, outResolvedVa);
    };
    if (activeCandidateVa != 0ull && activeCandidateVa != origSpanVa && tryProbe(activeCandidateVa)) {
        return true;
    }
    if (tryProbe(origSpanVa)) {
        return true;
    }
    const UINT64 aliasSpanVa = pc_compat::TranslateScarlettUmaAlias(origSpanVa);
    if (aliasSpanVa != 0ull && aliasSpanVa != origSpanVa && tryProbe(aliasSpanVa)) {
        return true;
    }
    uint64_t poolAPage = 0ull;
    uint64_t poolBPage = 0ull;
    if (resolvePeerPages && resolvePeerPages(origSpanVa, poolAPage, poolBPage)) {
        const UINT64 inPageOff = origSpanVa & 0xFFFFull;
        if (poolBPage != 0ull && (poolBPage + inPageOff) != origSpanVa &&
            tryProbe(poolBPage + inPageOff)) {
            return true;
        }
        if (poolAPage != 0ull && (poolAPage + inPageOff) != origSpanVa &&
            tryProbe(poolAPage + inPageOff)) {
            return true;
        }
    }
    return false;
}

// Verifies whether any candidate mapping for origSpanVa still resolves to expectedResolvedVa.
[[nodiscard]] inline bool VerifyUmaStorageResolvedAddressUnchanged(
    const ScarlettSubresourceStorage& storage,
    UINT64 origSpanVa,
    UINT64 expectedResolvedVa,
    StreamingPoolPeerPagesFn resolvePeerPages = nullptr) noexcept
{
    if (origSpanVa == 0ull || expectedResolvedVa < 0x10000ull) {
        return false;
    }
    const auto matches = [&](UINT64 candidateVa) noexcept -> bool {
        UINT64 resolved = 0ull;
        return ProbeStorageAlias(storage, candidateVa, resolved) && resolved == expectedResolvedVa;
    };
    if (matches(origSpanVa)) {
        return true;
    }
    const UINT64 aliasSpanVa = pc_compat::TranslateScarlettUmaAlias(origSpanVa);
    if (aliasSpanVa != 0ull && aliasSpanVa != origSpanVa && matches(aliasSpanVa)) {
        return true;
    }
    uint64_t poolAPage = 0ull;
    uint64_t poolBPage = 0ull;
    if (resolvePeerPages && resolvePeerPages(origSpanVa, poolAPage, poolBPage)) {
        const UINT64 inPageOff = origSpanVa & 0xFFFFull;
        if (poolBPage != 0ull && (poolBPage + inPageOff) != origSpanVa &&
            matches(poolBPage + inPageOff)) {
            return true;
        }
        if (poolAPage != 0ull && (poolAPage + inPageOff) != origSpanVa &&
            matches(poolAPage + inPageOff)) {
            return true;
        }
    }
    return false;
}

struct TextureTransferValidation {
    bool expandB4G4R4A4 = false;
    rdna2::Format srcFmt{};
    rdna2::Format dstFmt{};
};

// Single authoritative descriptor compatibility check shared by synchronous upload,
// async DMA copy, and GPU compute detile preparation.
[[nodiscard]] inline HRESULT ValidateTextureTransferDescs(
    ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& nativeDesc,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    bool allowRenderTargetOrUav,
    bool requireStrictDeviceHeap,
    TextureTransferValidation& outValidation) noexcept
{
    outValidation = {};
    if (nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
        nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (nativeDesc.Dimension != scarlettDesc.Dimension ||
        nativeDesc.SampleDesc.Count > 1u ||
        scarlettDesc.SampleDesc.Count > 1u ||
        (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u ||
        (scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u ||
        rdna2::isDepthOrMultiPlaneFormat(nativeDesc.Format) ||
        rdna2::isDepthOrMultiPlaneFormat(scarlettDesc.Format) ||
        !IsUploadableTextureDestinationHeap(destTexture, requireStrictDeviceHeap)) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (!allowRenderTargetOrUav) {
        if ((nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0u ||
            (scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0u ||
            (scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0u) {
            return DXGI_ERROR_UNSUPPORTED;
        }
    }
    if (nativeDesc.Width != scarlettDesc.Width ||
        nativeDesc.Height != scarlettDesc.Height ||
        nativeDesc.DepthOrArraySize != scarlettDesc.DepthOrArraySize) {
        return E_INVALIDARG;
    }

    const bool expandB4G4R4A4 = IsB4G4R4A4Expansion(scarlettDesc.Format, nativeDesc.Format);
    const rdna2::Format srcFmt = rdna2::describe(scarlettDesc.Format);
    const rdna2::Format dstFmt = rdna2::describe(nativeDesc.Format);
    if (srcFmt.bytes == 0u || dstFmt.bytes == 0u) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (!expandB4G4R4A4 && (srcFmt.bytes != dstFmt.bytes || srcFmt.texels != dstFmt.texels)) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    outValidation.expandB4G4R4A4 = expandB4G4R4A4;
    outValidation.srcFmt = srcFmt;
    outValidation.dstFmt = dstFmt;
    return S_OK;
}

// Single authoritative subresource range normalization for native texture descriptors.
[[nodiscard]] inline HRESULT NormalizeTextureSubresourceRange(
    const ScarlettTextureLayout& layout,
    const D3D12_RESOURCE_DESC& nativeDesc,
    UINT firstSubresource,
    UINT subresourceCount,
    UINT& outNativeMips,
    UINT& outNativeSlices,
    UINT& outTotalNativeSubresources,
    UINT& outCount) noexcept
{
    outNativeMips = static_cast<UINT>(nativeDesc.MipLevels);
    outNativeSlices = layout.volume ? 1u : static_cast<UINT>(nativeDesc.DepthOrArraySize);
    outTotalNativeSubresources = 0u;
    outCount = 0u;
    if (outNativeMips == 0u || outNativeSlices == 0u ||
        outNativeMips > layout.mipLevels || outNativeSlices > layout.slices ||
        outNativeSlices > UINT_MAX / outNativeMips) {
        return E_INVALIDARG;
    }
    outTotalNativeSubresources = outNativeMips * outNativeSlices;
    if (firstSubresource >= outTotalNativeSubresources) {
        return E_INVALIDARG;
    }
    outCount = (subresourceCount == UINT_MAX)
        ? (outTotalNativeSubresources - firstSubresource)
        : subresourceCount;
    if (outCount == 0u || outCount > outTotalNativeSubresources - firstSubresource) {
        return E_INVALIDARG;
    }
    return S_OK;
}

struct PlannedSubresourceTransfer {
    UINT subresource = 0u;
    UINT level = 0u;
    UINT slice = 0u;
    size_t umaOffsetBytes = 0u;
    size_t umaReadBytes = 0u;
    ScarlettSubresourceStorage storage{};
    const std::byte* cpuData = nullptr;
    bool directLinear = false;
};

struct SubresourceDigestOutput {
    UINT subresource = 0u;
    UINT64 spanBytes = 0ull;
    uint64_t digestLo = 0ull;
    uint64_t digestHi = 0ull;
};

// Shared Texture Transfer Plan unifying descriptor validation, RDNA2 layout resolution,
// D3D12 copyable footprint calculation, and per-subresource UMA span computation across
// synchronous CPU upload and async Copy-Queue upload backends.
struct UmaTextureTransferPlan {
    D3D12_RESOURCE_DESC nativeDesc{};
    ScarlettTextureLayout ownedLayout{};
    const ScarlettTextureLayout* layout = nullptr;
    TextureTransferValidation validation{};
    bool linear = false;
    UINT nativeMips = 0u;
    UINT nativeSlices = 0u;
    UINT firstSubresource = 0u;
    UINT subresourceCount = 0u;
    UINT totalNativeSubresources = 0u;
    UINT64 totalStagingBytes = 0ull;
    UINT64 totalUmaReadBytes = 0ull;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
    std::vector<UINT> numRows;
    std::vector<UINT64> rowSizesInBytes;
    std::vector<PlannedSubresourceTransfer> spans;
};

[[nodiscard]] inline HRESULT BuildUmaTextureTransferPlan(
    ID3D12Device& device,
    ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const D3D12_RESOURCE_DESC* precomputedNativeDesc,
    const ScarlettTextureLayout* precomputedLayout,
    UINT firstSubresource,
    UINT subresourceCount,
    UINT64 maxTransferBytes,
    bool allowRenderTargetOrUav,
    bool requireStrictDeviceHeap,
    UmaTextureTransferPlan& outPlan) noexcept
{
    outPlan = {};
    outPlan.nativeDesc = precomputedNativeDesc ? *precomputedNativeDesc : destTexture.GetDesc();

    const HRESULT descHr = ValidateTextureTransferDescs(
        destTexture, outPlan.nativeDesc, scarlettDesc,
        allowRenderTargetOrUav, requireStrictDeviceHeap, outPlan.validation);
    if (FAILED(descHr)) {
        return descHr;
    }

    if (precomputedLayout) {
        outPlan.layout = precomputedLayout;
    } else {
        const HRESULT layoutHr = ComputeScarlettTextureLayout(scarlettDesc, outPlan.ownedLayout);
        if (FAILED(layoutHr)) {
            return layoutHr;
        }
        outPlan.layout = &outPlan.ownedLayout;
    }
    const ScarlettTextureLayout& layout = *outPlan.layout;
    outPlan.linear = (!layout.pattern2d && !layout.pattern3d);

    const HRESULT rangeHr = NormalizeTextureSubresourceRange(
        layout, outPlan.nativeDesc, firstSubresource, subresourceCount,
        outPlan.nativeMips, outPlan.nativeSlices,
        outPlan.totalNativeSubresources, outPlan.subresourceCount);
    if (FAILED(rangeHr)) {
        return rangeHr;
    }
    outPlan.firstSubresource = firstSubresource;

    try {
        outPlan.footprints.resize(outPlan.subresourceCount);
        outPlan.numRows.resize(outPlan.subresourceCount);
        outPlan.rowSizesInBytes.resize(outPlan.subresourceCount);
        outPlan.spans.resize(outPlan.subresourceCount);
    } catch (...) {
        return E_OUTOFMEMORY;
    }

    UINT64 totalStagingBytes = 0ull;
    device.GetCopyableFootprints(
        &outPlan.nativeDesc, firstSubresource, outPlan.subresourceCount, 0ull,
        outPlan.footprints.data(), outPlan.numRows.data(), outPlan.rowSizesInBytes.data(),
        &totalStagingBytes);
    if (totalStagingBytes == 0ull || totalStagingBytes == UINT64_MAX ||
        totalStagingBytes > maxTransferBytes || totalStagingBytes > SIZE_MAX) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    outPlan.totalStagingBytes = totalStagingBytes;

    UINT64 totalUmaReadBytes = 0ull;
    for (UINT i = 0u; i < outPlan.subresourceCount; ++i) {
        const UINT sub = firstSubresource + i;
        const UINT level = sub % outPlan.nativeMips;
        const UINT slice = layout.volume ? 0u : (sub / outPlan.nativeMips);
        if (level >= layout.mipLevels || level >= std::size(layout.mips) || slice >= layout.slices) {
            return E_INVALIDARG;
        }
        const auto& mip = layout.mips[level];
        const UINT expectedDepth = layout.volume ? mip.realDepth : 1u;
        if (mip.widthElements == 0u || mip.heightElements == 0u || expectedDepth == 0u) {
            return E_INVALIDARG;
        }
        const UINT64 expectedRowBytes =
            static_cast<UINT64>(mip.widthElements) * static_cast<UINT64>(outPlan.validation.dstFmt.bytes);
        if (outPlan.numRows[i] != mip.heightElements ||
            outPlan.rowSizesInBytes[i] != expectedRowBytes ||
            outPlan.footprints[i].Footprint.Depth != expectedDepth ||
            outPlan.footprints[i].Footprint.RowPitch < expectedRowBytes) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        if (slice != 0u && layout.arrayStrideBytes > (SIZE_MAX - mip.offsetBytes) / static_cast<size_t>(slice)) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        const size_t umaOffset = mip.offsetBytes + static_cast<size_t>(slice) * layout.arrayStrideBytes;
        const auto storage = layout.TransferStorage(mip);
        const size_t umaBytes = storage.SpanBytes();
        const size_t readBudget = storage.PackedBytes();
        if (umaBytes == 0u || readBudget == 0u || readBudget > maxTransferBytes ||
            totalUmaReadBytes > maxTransferBytes - readBudget) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        totalUmaReadBytes += readBudget;
        outPlan.spans[i] = PlannedSubresourceTransfer{
            sub, level, slice, umaOffset, umaBytes, storage, nullptr, false};
    }
    outPlan.totalUmaReadBytes = totalUmaReadBytes;
    return S_OK;
}

// Binds cpuSrc to each planned span, validates pointer arithmetic against overflow,
// and optionally resolves affine linear aliases for zero-scratch direct row copy.
[[nodiscard]] inline HRESULT BindUmaTransferPlanSource(
    UmaTextureTransferPlan& plan,
    const void* cpuSrc,
    bool skipRangeValidation,
    bool probeAffineLinearAlias) noexcept
{
    if (!cpuSrc) {
        return E_POINTER;
    }
    const UINT_PTR srcBaseAddr = reinterpret_cast<UINT_PTR>(cpuSrc);
    for (auto& span : plan.spans) {
        if (span.umaOffsetBytes > UINTPTR_MAX - srcBaseAddr ||
            span.umaReadBytes > UINTPTR_MAX - (srcBaseAddr + span.umaOffsetBytes)) {
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }
        const UINT_PTR spanVa = srcBaseAddr + span.umaOffsetBytes;
        span.cpuData = reinterpret_cast<const std::byte*>(spanVa);
        span.directLinear = false;
        if (plan.linear) {
            if (skipRangeValidation) {
                span.directLinear = true;
            } else if (probeAffineLinearAlias) {
                UINT64 resolved = 0ull;
                if (ProbeStorageAlias(span.storage, spanVa, resolved)) {
                    span.cpuData = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(resolved));
                    span.directLinear = true;
                }
            }
        }
    }
    return S_OK;
}

// Scans all planned spans for any non-zero byte (returns S_FALSE if all zero,
// ERROR_NOACCESS if any segment is unreadable, S_OK if non-zero data is present).
[[nodiscard]] inline HRESULT ScanUmaTransferPlanNonZero(
    const UmaTextureTransferPlan& plan,
    const void* cpuSrc,
    bool skipRangeValidation) noexcept
{
    const UINT_PTR srcBaseAddr = reinterpret_cast<UINT_PTR>(cpuSrc);
    for (const auto& span : plan.spans) {
        bool spanNonZero = false;
        const bool scanned = ScanStorageNonZero(
            span.storage, span.cpuData, span.directLinear || skipRangeValidation, spanNonZero);
        if (!scanned) {
            if (span.directLinear) {
                InvalidateStorageAliases(
                    span.storage, srcBaseAddr + span.umaOffsetBytes,
                    reinterpret_cast<uintptr_t>(span.cpuData));
            }
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }
        if (spanNonZero) {
            return S_OK;
        }
    }
    return S_FALSE;
}

// Single authoritative CPU staging executor: transfers every planned subresource
// from UMA memory into mapped linear upload staging (direct linear fast path or
// packed scratch + optional zero-TOCTOU 128-bit digest + RDNA2 detile).
[[nodiscard]] inline bool StageUmaTextureTransferPlan(
    const UmaTextureTransferPlan& plan,
    const void* cpuSrc,
    std::byte* stagingData,
    UINT64 totalStagingBytes,
    bool skipRangeValidation,
    std::unique_ptr<std::byte[]>& scratch,
    size_t& scratchCapacity,
    std::vector<SubresourceDigestOutput>* outDigests,
    bool& outUnreadable) noexcept
{
    outUnreadable = false;
    if (!plan.layout || !cpuSrc || !stagingData) {
        return false;
    }
    const ScarlettTextureLayout& layout = *plan.layout;
    const UINT_PTR srcBaseAddr = reinterpret_cast<UINT_PTR>(cpuSrc);
    const bool emitDigests = (outDigests != nullptr);

    std::vector<SubresourceDigestOutput> localDigests;
    if (emitDigests) {
        try {
            localDigests.reserve(plan.subresourceCount);
        } catch (...) {
            return false;
        }
    }

    for (UINT i = 0u; i < plan.subresourceCount; ++i) {
        const auto& span = plan.spans[i];
        const UINT64 subDstOff = plan.footprints[i].Offset;
        if (subDstOff > totalStagingBytes) {
            return false;
        }
        const size_t subDstCap = static_cast<size_t>(totalStagingBytes - subDstOff);
        const auto& footprint = plan.footprints[i].Footprint;
        std::byte* const subDst = stagingData + subDstOff;

        if (span.directLinear && !emitDigests) {
            if (!CopyLinearSubresourceFromUmaGuarded(
                    layout, span.level, span.cpuData, span.umaReadBytes, subDst, subDstCap,
                    footprint.RowPitch, plan.numRows[i], footprint.Depth,
                    plan.validation.dstFmt.bytes, plan.validation.expandB4G4R4A4, outUnreadable)) {
                if (outUnreadable) {
                    InvalidateStorageAliases(
                        span.storage, srcBaseAddr + span.umaOffsetBytes,
                        reinterpret_cast<uintptr_t>(span.cpuData));
                }
                return false;
            }
            continue;
        }

        const size_t packedBytes = span.storage.PackedBytes();
        if (!EnsurePackedScratch(scratch, scratchCapacity, packedBytes)) {
            return false;
        }
        const bool readOk = CopyPackedSubresource(
            span.storage, span.cpuData, scratch.get(), skipRangeValidation);
        if (!readOk) {
            if (skipRangeValidation) {
                const uintptr_t va = static_cast<uintptr_t>(srcBaseAddr + span.umaOffsetBytes);
                InvalidateStorageAliases(span.storage, va, va);
            }
            outUnreadable = true;
            return false;
        }
        if (emitDigests) {
            FullDigest128State subHash{};
            subHash.Init(packedBytes);
            subHash.UpdateUnchecked(scratch.get(), packedBytes);
            uint64_t dLo = 0ull;
            uint64_t dHi = 0ull;
            subHash.Finalize(dLo, dHi);
            try {
                localDigests.push_back(SubresourceDigestOutput{
                    span.subresource, static_cast<UINT64>(packedBytes), dLo, dHi});
            } catch (...) {
                return false;
            }
        }
        if (!DetileSubresourceToStaging(
                layout, span.level, scratch.get(), packedBytes, subDst, subDstCap,
                footprint.RowPitch, plan.numRows[i], footprint.Depth,
                plan.validation.dstFmt.bytes, plan.validation.expandB4G4R4A4,
                span.slice, SubresourceSource::Packed)) {
            return false;
        }
    }

    if (emitDigests) {
        try {
            outDigests->insert(outDigests->end(), localDigests.begin(), localDigests.end());
        } catch (...) {
            return false;
        }
    }
    return true;
}

} // namespace pc_compat::uma_upload_detail
