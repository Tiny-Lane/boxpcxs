#pragma once

#include "uma_upload_uploader.h"

#include <bit>

namespace pc_compat {

namespace uma_upload_detail {

inline constexpr GUID kRetiredStagingPoolGuid = {
    0x9b4d7c21u, 0x3e8au, 0x4f12u, {0xa6u, 0x51u, 0x82u, 0xc9u, 0x10u, 0x74u, 0x5bu, 0x3eu}};

struct RetiredStagingChunk {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    std::byte* data = nullptr;
};

// Lifetime-tied retired 4 MiB staging chunk pool attached via SetPrivateDataInterface
// to the active recordedStagingChunk_.resource (strict DAG: activeChunk -> pool -> retired[]).
// Automatically unmaps and frees all retired chunks when the uploader & last active copy retire.
class RetiredStagingPoolObject final : public IUnknown {
public:
    static constexpr size_t kMaxRetiredChunks = 8u;

    std::vector<RetiredStagingChunk> retired;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) noexcept override
    {
        if (!ppvObject) {
            return E_POINTER;
        }
        if (IsEqualIID(riid, IID_IUnknown)) {
            *ppvObject = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG remaining = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (remaining == 0u) {
            delete this;
        }
        return remaining;
    }

private:
    ~RetiredStagingPoolObject() noexcept
    {
        for (auto& entry : retired) {
            if (entry.resource && entry.data) {
                const ULONG refsAfterAdd = entry.resource->AddRef();
                entry.resource->Release();
                if (refsAfterAdd == 2u) {
                    entry.resource->Unmap(0u, nullptr);
                }
            }
            entry.resource.Reset();
            entry.data = nullptr;
        }
    }

    std::atomic<ULONG> refs_{1u};
};

inline bool IsSoleStagingOwner(ID3D12Resource* resource) noexcept
{
    if (!resource) {
        return false;
    }
    const ULONG refsAfterAdd = resource->AddRef();
    resource->Release();
    return refsAfterAdd == 2u;
}

inline Microsoft::WRL::ComPtr<RetiredStagingPoolObject> DetachRetiredStagingPool(
    ID3D12Resource* resource) noexcept
{
    Microsoft::WRL::ComPtr<RetiredStagingPoolObject> pool;
    if (!resource) {
        return pool;
    }
    IUnknown* rawUnk = nullptr;
    UINT dataSize = sizeof(rawUnk);
    if (SUCCEEDED(resource->GetPrivateData(kRetiredStagingPoolGuid, &dataSize, &rawUnk)) &&
        dataSize == sizeof(rawUnk) && rawUnk != nullptr) {
        pool.Attach(static_cast<RetiredStagingPoolObject*>(rawUnk));
        resource->SetPrivateDataInterface(kRetiredStagingPoolGuid, nullptr);
    }
    return pool;
}

} // namespace uma_upload_detail

inline HRESULT ScarlettUmaUploader::CreateUploadStagingBuffer(
    UINT64 bytes,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outStaging) noexcept
{
    outStaging.Reset();
    if (bytes == 0ull || bytes > kMaxSingleUploadBytes) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    const D3D12_HEAP_PROPERTIES heap = uma_upload_detail::UploadHeapProperties();
    const D3D12_RESOURCE_DESC desc{
        D3D12_RESOURCE_DIMENSION_BUFFER,
        0ull,
        bytes,
        1u,
        1u,
        1u,
        DXGI_FORMAT_UNKNOWN,
        {1u, 0u},
        D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE,
    };
    return device_->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
        IID_PPV_ARGS(outStaging.GetAddressOf()));
}

inline HRESULT ScarlettUmaUploader::CreateMappedStaging(UINT64 bytes, StagingAllocation& allocation) noexcept
{
    StagingAllocation mapped;
    const HRESULT createHr = CreateUploadStagingBuffer(bytes, mapped.resource);
    if (FAILED(createHr) || !mapped.resource) {
        return FAILED(createHr) ? createHr : E_FAIL;
    }
    void* data = nullptr;
    constexpr D3D12_RANGE noRead{0u, 0u};
    const HRESULT mapHr = mapped.resource->Map(0u, &noRead, &data);
    if (FAILED(mapHr) || !data) {
        return FAILED(mapHr) ? mapHr : E_FAIL;
    }
    mapped.data = static_cast<std::byte*>(data);
    allocation = std::move(mapped);
    return S_OK;
}

inline HRESULT ScarlettUmaUploader::AcquireStaging(
    UINT64 bytes, StagingUsage usage, StagingAllocation& allocation) noexcept
{
    if (bytes <= kMaxPooledStagingBytes && usage == StagingUsage::RecordedTexture) {
        Microsoft::WRL::ComPtr<ID3D12Resource> droppedChunk;
        Microsoft::WRL::ComPtr<ID3D12Resource> extraFreshChunk;
        std::byte* extraFreshData = nullptr;
        constexpr UINT64 alignment = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
        bool needCreateFresh = false;
        {
            std::lock_guard<std::mutex> lock(recordedStagingMutex_);
            UINT64 offset = (recordedStagingUsed_ + alignment - 1u) & ~(alignment - 1u);
            if (!recordedStagingChunk_.resource || bytes > kTextureStagingChunkBytes - offset) {
                if (recordedStagingChunk_.resource && recordedStagingChunk_.data &&
                    uma_upload_detail::IsSoleStagingOwner(recordedStagingChunk_.resource.Get())) {
                    // Current chunk has no in-flight GPU keepAlive or concurrent CPU writers; rewind in place.
                    recordedStagingUsed_ = 0ull;
                    offset = 0ull;
                } else {
                    auto pool = uma_upload_detail::DetachRetiredStagingPool(recordedStagingChunk_.resource.Get());
                    uma_upload_detail::RetiredStagingChunk recycled{};
                    if (pool) {
                        for (size_t i = 0u; i < pool->retired.size(); ++i) {
                            auto& cand = pool->retired[i];
                            if (!cand.resource || !cand.data ||
                                !uma_upload_detail::IsSoleStagingOwner(cand.resource.Get())) {
                                continue;
                            }
                            recycled = std::move(cand);
                            if (recordedStagingChunk_.resource && recordedStagingChunk_.data) {
                                cand = {std::move(recordedStagingChunk_.resource), recordedStagingChunk_.data};
                            } else {
                                pool->retired.erase(pool->retired.begin() + static_cast<std::ptrdiff_t>(i));
                            }
                            break;
                        }
                    }
                    if (recycled.resource) {
                        recordedStagingChunk_ = {std::move(recycled.resource), recycled.data, 0ull, false};
                        recordedStagingUsed_ = 0ull;
                        offset = 0ull;
                        if (pool) {
                            recordedStagingChunk_.resource->SetPrivateDataInterface(
                                uma_upload_detail::kRetiredStagingPoolGuid, pool.Get());
                        }
                    } else {
                        if (pool && recordedStagingChunk_.resource) {
                            recordedStagingChunk_.resource->SetPrivateDataInterface(
                                uma_upload_detail::kRetiredStagingPoolGuid, pool.Get());
                        }
                        needCreateFresh = true;
                    }
                }
            }
            if (!needCreateFresh && recordedStagingChunk_.resource &&
                bytes <= kTextureStagingChunkBytes - offset) {
                allocation = {recordedStagingChunk_.resource, recordedStagingChunk_.data + offset, offset, false};
                recordedStagingUsed_ = offset + bytes;
                return S_OK;
            }
        }
        if (needCreateFresh) {
            // Allocate and map the new 4 MiB upload chunk OUTSIDE recordedStagingMutex_ so
            // concurrent recording threads never stall on CreateCommittedResource.
            StagingAllocation fresh;
            const bool freshOk =
                SUCCEEDED(CreateMappedStaging(kTextureStagingChunkBytes, fresh)) && fresh.resource;
            {
                std::lock_guard<std::mutex> lock(recordedStagingMutex_);
                UINT64 offset = (recordedStagingUsed_ + alignment - 1u) & ~(alignment - 1u);
                if (recordedStagingChunk_.resource && bytes <= kTextureStagingChunkBytes - offset) {
                    if (freshOk) {
                        auto pool = uma_upload_detail::DetachRetiredStagingPool(
                            recordedStagingChunk_.resource.Get());
                        if (!pool) {
                            pool.Attach(new (std::nothrow) uma_upload_detail::RetiredStagingPoolObject());
                        }
                        if (pool &&
                            pool->retired.size() < uma_upload_detail::RetiredStagingPoolObject::kMaxRetiredChunks) {
                            try {
                                pool->retired.push_back({std::move(fresh.resource), fresh.data});
                            } catch (...) {
                                extraFreshChunk = std::move(fresh.resource);
                                extraFreshData = fresh.data;
                            }
                        } else {
                            extraFreshChunk = std::move(fresh.resource);
                            extraFreshData = fresh.data;
                        }
                        if (pool) {
                            recordedStagingChunk_.resource->SetPrivateDataInterface(
                                uma_upload_detail::kRetiredStagingPoolGuid, pool.Get());
                        }
                    }
                    allocation = {recordedStagingChunk_.resource, recordedStagingChunk_.data + offset, offset, false};
                    recordedStagingUsed_ = offset + bytes;
                    return S_OK;
                }
                if (freshOk) {
                    auto pool = uma_upload_detail::DetachRetiredStagingPool(recordedStagingChunk_.resource.Get());
                    if (!pool) {
                        pool.Attach(new (std::nothrow) uma_upload_detail::RetiredStagingPoolObject());
                    }
                    if (recordedStagingChunk_.resource && recordedStagingChunk_.data) {
                        if (pool) {
                            try {
                                if (pool->retired.size() >= uma_upload_detail::RetiredStagingPoolObject::kMaxRetiredChunks) {
                                    droppedChunk = std::move(pool->retired.front().resource);
                                    if (droppedChunk && pool->retired.front().data &&
                                        uma_upload_detail::IsSoleStagingOwner(droppedChunk.Get())) {
                                        droppedChunk->Unmap(0u, nullptr);
                                    }
                                    pool->retired.erase(pool->retired.begin());
                                }
                                pool->retired.push_back(
                                    {std::move(recordedStagingChunk_.resource), recordedStagingChunk_.data});
                            } catch (...) {
                                droppedChunk = std::move(recordedStagingChunk_.resource);
                            }
                        } else {
                            droppedChunk = std::move(recordedStagingChunk_.resource);
                        }
                    }
                    recordedStagingChunk_ = std::move(fresh);
                    recordedStagingUsed_ = 0ull;
                    offset = 0ull;
                    if (pool) {
                        recordedStagingChunk_.resource->SetPrivateDataInterface(
                            uma_upload_detail::kRetiredStagingPoolGuid, pool.Get());
                    }
                    if (bytes <= kTextureStagingChunkBytes) {
                        allocation = {recordedStagingChunk_.resource, recordedStagingChunk_.data, 0ull, false};
                        recordedStagingUsed_ = bytes;
                        return S_OK;
                    }
                }
            }
            if (extraFreshChunk && extraFreshData &&
                uma_upload_detail::IsSoleStagingOwner(extraFreshChunk.Get())) {
                extraFreshChunk->Unmap(0u, nullptr);
            }
        }
    }

    if (bytes <= kMaxPooledStagingBytes && usage == StagingUsage::Immediate) {
        // The immediate mutex covers both filling the scratch and waiting for its copy.
        if (bytes > immediateStagingCapacity_) {
            constexpr UINT64 minCapacity = 64ull * 1024ull;
            const UINT64 capacity = std::bit_ceil((std::max)(bytes, minCapacity));
            if (SUCCEEDED(CreateMappedStaging(capacity, immediateStaging_))) {
                immediateStagingCapacity_ = capacity;
            }
        }
        if (bytes <= immediateStagingCapacity_) {
            allocation = immediateStaging_;
            return S_OK;
        }
    }

    const HRESULT hr = CreateMappedStaging(bytes, allocation);
    if (SUCCEEDED(hr)) {
        allocation.dedicated = true;
    }
    return hr;
}

inline HRESULT ScarlettUmaUploader::PrepareBufferStaging(
    ID3D12Resource& destBuffer,
    const void* cpuSrc,
    UINT64 byteCount,
    UINT64 destOffset,
    bool skipIfAllZero,
    StagingUsage usage,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outStaging) noexcept
{
    outStaging.Reset();
    if (byteCount == 0ull) {
        return S_FALSE;
    }
    if (byteCount > kMaxSingleUploadBytes || byteCount > SIZE_MAX) {
        RecordFailure();
        return DXGI_ERROR_UNSUPPORTED;
    }

    const D3D12_RESOURCE_DESC destDesc = destBuffer.GetDesc();
    if (destDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        !IsUploadableDestinationHeap(destBuffer)) {
        RecordFailure();
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (destOffset > destDesc.Width || byteCount > destDesc.Width - destOffset) {
        RecordFailure();
        return E_INVALIDARG;
    }
    if (!cpuSrc) {
        RecordUnreadable();
        return E_POINTER;
    }

    const SIZE_T copySize = static_cast<SIZE_T>(byteCount);
    if (!IsUmaRangeReadable(cpuSrc, copySize)) {
        RecordUnreadable();
        return HRESULT_FROM_WIN32(ERROR_NOACCESS);
    }

    if (skipIfAllZero) {
        bool hasNonZero = false;
        if (!HasNonZeroUmaBytes(cpuSrc, copySize, hasNonZero)) {
            RecordUnreadable();
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }
        if (!hasNonZero) {
            RecordAllZero();
            return S_FALSE;
        }
    }

    StagingAllocation staging;
    const HRESULT stagingHr = AcquireStaging(byteCount, usage, staging);
    if (FAILED(stagingHr)) {
        RecordFailure();
        return stagingHr;
    }

    const bool copied = SafeReadUmaBytes(cpuSrc, staging.data, copySize);
    staging.FinishWrite(copied ? copySize : 0u);
    if (!copied) {
        RecordUnreadable();
        return HRESULT_FROM_WIN32(ERROR_NOACCESS);
    }

    outStaging = std::move(staging.resource);
    return S_OK;
}

inline HRESULT ScarlettUmaUploader::PrepareTextureStaging(
    ID3D12Resource& destTexture,
    const D3D12_RESOURCE_DESC& scarlettDesc,
    const void* cpuSrc,
    UINT firstSubresource,
    UINT subresourceCount,
    bool skipIfAllZero,
    StagingUsage usage,
    PreparedTextureUpload& outPrepared,
    bool skipRangeValidation,
    const ScarlettTextureLayout* precomputedLayout) noexcept
{
    outPrepared = {};

    const D3D12_RESOURCE_DESC nativeDesc = destTexture.GetDesc();
    if (nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
        nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        RecordFailure();
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (nativeDesc.Dimension != scarlettDesc.Dimension ||
        nativeDesc.SampleDesc.Count > 1u ||
        scarlettDesc.SampleDesc.Count > 1u ||
        (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u ||
        (scarlettDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0u ||
        uma_upload_detail::IsDepthOrMultiPlaneFormat(nativeDesc.Format) ||
        uma_upload_detail::IsDepthOrMultiPlaneFormat(scarlettDesc.Format) ||
        !IsUploadableDestinationHeap(destTexture)) {
        RecordFailure();
        return DXGI_ERROR_UNSUPPORTED;
    }

    if (nativeDesc.Width != scarlettDesc.Width ||
        nativeDesc.Height != scarlettDesc.Height ||
        nativeDesc.DepthOrArraySize != scarlettDesc.DepthOrArraySize) {
        RecordFailure();
        return E_INVALIDARG;
    }

    const bool expandB4G4R4A4 = uma_upload_detail::IsB4G4R4A4Expansion(scarlettDesc.Format, nativeDesc.Format);
    const rdna2::Format srcFmt = rdna2::describe(scarlettDesc.Format);
    const rdna2::Format dstFmt = rdna2::describe(nativeDesc.Format);
    if (srcFmt.bytes == 0u || dstFmt.bytes == 0u) {
        RecordFailure();
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (!expandB4G4R4A4 && (srcFmt.bytes != dstFmt.bytes || srcFmt.texels != dstFmt.texels)) {
        RecordFailure();
        return DXGI_ERROR_UNSUPPORTED;
    }

    ScarlettTextureLayout computedLayout;
    const ScarlettTextureLayout* layoutPtr = precomputedLayout;
    if (!layoutPtr) {
        const HRESULT layoutHr = ComputeScarlettTextureLayout(scarlettDesc, computedLayout);
        if (FAILED(layoutHr)) {
            RecordFailure();
            return layoutHr;
        }
        layoutPtr = &computedLayout;
    }
    const ScarlettTextureLayout& layout = *layoutPtr;
    const bool linear = !layout.pattern2d && !layout.pattern3d;

    const UINT nativeMips = nativeDesc.MipLevels;
    const UINT nativeSlices = layout.volume ? 1u : static_cast<UINT>(nativeDesc.DepthOrArraySize);
    if (nativeMips == 0u || nativeSlices == 0u) {
        RecordFailure();
        return E_INVALIDARG;
    }
    const UINT totalNativeSubresources = nativeMips * nativeSlices;
    if (firstSubresource >= totalNativeSubresources) {
        RecordFailure();
        return E_INVALIDARG;
    }
    const UINT count = (subresourceCount == UINT_MAX)
        ? (totalNativeSubresources - firstSubresource)
        : subresourceCount;
    if (count == 0u || count > totalNativeSubresources - firstSubresource) {
        RecordFailure();
        return E_INVALIDARG;
    }

    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
    std::vector<UINT> numRows;
    std::vector<UINT64> rowSizesInBytes;
    std::vector<SubresourceSpan> spans;
    try {
        footprints.resize(count);
        numRows.resize(count);
        rowSizesInBytes.resize(count);
        spans.resize(count);
    } catch (...) {
        RecordFailure();
        return E_OUTOFMEMORY;
    }

    UINT64 totalStagingBytes = 0ull;
    device_->GetCopyableFootprints(&nativeDesc, firstSubresource, count, 0ull,
                                   footprints.data(), numRows.data(), rowSizesInBytes.data(),
                                   &totalStagingBytes);
    if (totalStagingBytes == 0ull || totalStagingBytes == UINT64_MAX ||
        totalStagingBytes > kMaxSingleUploadBytes || totalStagingBytes > SIZE_MAX) {
        RecordFailure();
        return DXGI_ERROR_UNSUPPORTED;
    }

    UINT64 totalUmaReadBytes = 0ull;
    for (UINT i = 0u; i < count; ++i) {
        const UINT sub = firstSubresource + i;
        const UINT level = sub % nativeMips;
        const UINT slice = layout.volume ? 0u : (sub / nativeMips);
        if (level >= layout.mipLevels || slice >= layout.slices) {
            RecordFailure();
            return E_INVALIDARG;
        }
        const auto& mip = layout.mips[level];
        const UINT expectedDepth = layout.volume ? mip.realDepth : 1u;
        if (mip.widthElements == 0u || mip.heightElements == 0u || expectedDepth == 0u) {
            RecordFailure();
            return E_INVALIDARG;
        }
        const UINT64 expectedRowBytes = static_cast<UINT64>(mip.widthElements) * static_cast<UINT64>(dstFmt.bytes);
        if (numRows[i] != mip.heightElements ||
            rowSizesInBytes[i] != expectedRowBytes ||
            footprints[i].Footprint.Depth != expectedDepth ||
            footprints[i].Footprint.RowPitch < expectedRowBytes) {
            RecordFailure();
            return DXGI_ERROR_UNSUPPORTED;
        }

        if (slice != 0u && layout.arrayStrideBytes > (SIZE_MAX - mip.offsetBytes) / slice) {
            RecordFailure();
            return DXGI_ERROR_UNSUPPORTED;
        }
        const size_t umaOffset = mip.offsetBytes + size_t(slice) * layout.arrayStrideBytes;
        size_t umaBytes = 0u;
        if (linear) {
            const size_t srcRowBytes = size_t(mip.widthElements) * size_t(srcFmt.bytes);
            const size_t rowSpan = size_t(mip.heightElements - 1u) * mip.rowPitchBytes;
            if (srcRowBytes > SIZE_MAX - rowSpan ||
                (expectedDepth > 1u &&
                 mip.slice2DSizeBytes > (SIZE_MAX - rowSpan - srcRowBytes) / (expectedDepth - 1u))) {
                RecordFailure();
                return DXGI_ERROR_UNSUPPORTED;
            }
            umaBytes = size_t(expectedDepth - 1u) * mip.slice2DSizeBytes + rowSpan + srcRowBytes;
        } else {
            umaBytes = layout.volume ? (mip.slice2DSizeBytes * size_t(mip.paddedDepth)) : mip.slice2DSizeBytes;
        }

        if (umaBytes == 0u || umaBytes > kMaxSingleUploadBytes ||
            totalUmaReadBytes > kMaxSingleUploadBytes - umaBytes) {
            RecordFailure();
            return DXGI_ERROR_UNSUPPORTED;
        }
        totalUmaReadBytes += umaBytes;
        spans[i] = SubresourceSpan{level, umaOffset, umaBytes};
    }

    if (!cpuSrc) {
        RecordUnreadable();
        return E_POINTER;
    }
    const UINT_PTR srcBaseAddr = reinterpret_cast<UINT_PTR>(cpuSrc);
    for (auto& span : spans) {
        if (span.umaOffsetBytes > UINTPTR_MAX - srcBaseAddr ||
            span.umaReadBytes > UINTPTR_MAX - (srcBaseAddr + span.umaOffsetBytes)) {
            RecordUnreadable();
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }
        const auto spanVa = srcBaseAddr + span.umaOffsetBytes;
        span.cpuData = reinterpret_cast<const std::byte*>(spanVa);
        if (!skipRangeValidation) {
            if (linear) {
                const auto probe = uma_upload::QueryUmaRangeStateZeroExcept(spanVa, span.umaReadBytes);
                if (!probe.readable || probe.cpuVa == 0ull) {
                    RecordUnreadable();
                    return HRESULT_FROM_WIN32(ERROR_NOACCESS);
                }
                span.cpuData = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(probe.cpuVa));
            } else if (!IsUmaRangeReadable(span.cpuData, span.umaReadBytes)) {
                RecordUnreadable();
                return HRESULT_FROM_WIN32(ERROR_NOACCESS);
            }
        }
    }

    const auto invalidateLinearSpan = [srcBaseAddr](const SubresourceSpan& span) noexcept {
        const auto spanVa = srcBaseAddr + span.umaOffsetBytes;
        const auto cpuVa = reinterpret_cast<uintptr_t>(span.cpuData);
        uma_upload_detail::InvalidateUmaIntervalCacheSlot(spanVa);
        if (cpuVa != spanVa) {
            uma_upload_detail::InvalidateUmaIntervalCacheSlot(cpuVa);
        }
    };

    if (skipIfAllZero) {
        bool anyNonZero = false;
        for (const auto& span : spans) {
            bool spanNonZero = false;
            const bool scanned = (linear || skipRangeValidation)
                ? uma_upload_detail::ScanUmaBytesGuarded(span.cpuData, span.umaReadBytes, spanNonZero)
                : HasNonZeroUmaBytes(span.cpuData, span.umaReadBytes, spanNonZero);
            if (!scanned) {
                if (linear) {
                    invalidateLinearSpan(span);
                }
                RecordUnreadable();
                return HRESULT_FROM_WIN32(ERROR_NOACCESS);
            }
            if (spanNonZero) {
                anyNonZero = true;
                break;
            }
        }
        if (!anyNonZero) {
            RecordAllZero();
            return S_FALSE;
        }
    }

    StagingAllocation staging;
    const HRESULT stagingHr = AcquireStaging(totalStagingBytes, usage, staging);
    if (FAILED(stagingHr) || !staging.resource || !staging.data) {
        RecordFailure();
        return FAILED(stagingHr) ? stagingHr : E_OUTOFMEMORY;
    }

    std::vector<std::byte> umaScratch;
    bool ok = true;
    bool unreadable = false;

    for (UINT i = 0u; i < count; ++i) {
        const auto& span = spans[i];

        const UINT64 subDstOff = footprints[i].Offset;
        if (subDstOff > totalStagingBytes) {
            ok = false;
            break;
        }
        const size_t subDstCap = static_cast<size_t>(totalStagingBytes - subDstOff);
        const auto& footprint = footprints[i].Footprint;
        std::byte* const subDst = staging.data + subDstOff;
        if (linear) {
            ok = uma_upload_detail::CopyLinearSubresourceFromUmaGuarded(
                layout, span.level, span.cpuData, span.umaReadBytes, subDst, subDstCap,
                footprint.RowPitch, numRows[i], footprint.Depth, dstFmt.bytes,
                expandB4G4R4A4, unreadable);
            if (!ok) {
                if (unreadable) {
                    invalidateLinearSpan(span);
                }
                break;
            }
            continue;
        }

        try {
            if (umaScratch.size() < span.umaReadBytes) {
                umaScratch.resize(span.umaReadBytes);
            }
        } catch (...) {
            ok = false;
            break;
        }
        const bool readOk = skipRangeValidation
            ? uma_upload_detail::CopyUmaBytesGuarded(span.cpuData, umaScratch.data(), span.umaReadBytes)
            : SafeReadUmaBytes(span.cpuData, umaScratch.data(), span.umaReadBytes);
        if (!readOk) {
            ok = false;
            unreadable = true;
            break;
        }
        if (!uma_upload_detail::DetileSubresourceToStaging(
                layout, span.level, umaScratch.data(), span.umaReadBytes, subDst, subDstCap,
                footprint.RowPitch, numRows[i], footprint.Depth, dstFmt.bytes, expandB4G4R4A4)) {
            ok = false;
            break;
        }
    }

    staging.FinishWrite(ok ? static_cast<SIZE_T>(totalStagingBytes) : 0u);
    if (!ok) {
        if (unreadable) {
            RecordUnreadable();
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }
        RecordFailure();
        return E_FAIL;
    }

    for (auto& footprint : footprints) {
        footprint.Offset += staging.offset;
    }
    outPrepared.staging = std::move(staging.resource);
    outPrepared.footprints = std::move(footprints);
    outPrepared.firstSubresource = firstSubresource;
    outPrepared.subresourceCount = count;
    outPrepared.totalNativeSubresources = totalNativeSubresources;
    outPrepared.stagingBytes = totalStagingBytes;
    return S_OK;
}

} // namespace pc_compat
