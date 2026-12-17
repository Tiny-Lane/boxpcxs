#pragma once

#include "uma_upload_uploader.h"

#include <bit>

namespace pc_compat {

namespace uma_upload_detail {

inline bool IsChunkUnusedExternally(ID3D12Resource* resource, bool pooled) noexcept
{
    if (!resource) {
        return false;
    }
    const ULONG refsAfterAdd = resource->AddRef();
    resource->Release();
    // Pooled chunk has 2 internal refs (recycler + active chunk); unpooled has 1.
    return refsAfterAdd == (pooled ? 3u : 2u);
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
    const HRESULT hr = device_->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
        IID_PPV_ARGS(outStaging.GetAddressOf()));
    if (SUCCEEDED(hr) && outStaging) {
        pool_core::AttachPhysicalAccountTag(
            outStaging.Get(),
            (std::max)(bytes, 64ull * 1024ull),
            pool_core::PoolBudgetKind::Staging);
    }
    return hr;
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
        lastRecordedStagingUseMs_.store(::GetTickCount64(), std::memory_order_relaxed);
        auto releaseChunk = [](StagingAllocation& chunk) noexcept {
            if (!chunk.pooled) {
                pool_core::SafeUnmapIfSoleOwner(chunk.resource.Get(), chunk.data);
            }
            pool_core::SafeReleaseComOnTeardown(chunk.resource);
            pool_core::SafeReleaseComOnTeardown(chunk.lease);
            chunk.data = nullptr;
            chunk.pooled = false;
        };
        constexpr UINT64 alignment = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
        StagingAllocation retiredActive;
        bool needAcquire = false;
        {
            std::lock_guard<std::mutex> lock(recordedStagingMutex_);
            UINT64 offset = (recordedStagingUsed_ + alignment - 1u) & ~(alignment - 1u);
            if (!recordedStagingChunk_.resource || bytes > kTextureStagingChunkBytes - offset) {
                if (recordedStagingChunk_.resource && recordedStagingChunk_.data &&
                    uma_upload_detail::IsChunkUnusedExternally(
                        recordedStagingChunk_.resource.Get(), recordedStagingChunk_.pooled)) {
                    recordedStagingUsed_ = 0ull;
                    offset = 0ull;
                } else {
                    retiredActive = std::move(recordedStagingChunk_);
                    recordedStagingChunk_ = {};
                    recordedStagingUsed_ = 0ull;
                    needAcquire = true;
                }
            }
            if (!needAcquire && recordedStagingChunk_.resource &&
                bytes <= kTextureStagingChunkBytes - offset) {
                allocation = {recordedStagingChunk_.resource, nullptr,
                              recordedStagingChunk_.data + offset, offset, false, false};
                recordedStagingUsed_ = offset + bytes;
                return S_OK;
            }
        }
        releaseChunk(retiredActive);
        if (needAcquire) {
            pool_core::PooledBufferRecycler::AcquiredBuffer acquired{};
            const HRESULT acqHr = recordedStagingPool_.Acquire(
                device_.Get(), kTextureStagingChunkBytes, acquired);
            if (SUCCEEDED(acqHr) && acquired.resource && acquired.mapped) {
                StagingAllocation fresh{
                    std::move(acquired.resource), std::move(acquired.lease),
                    acquired.mapped, 0ull, false, acquired.pooled};
                StagingAllocation unused;
                {
                    std::lock_guard<std::mutex> lock(recordedStagingMutex_);
                    const UINT64 offset = (recordedStagingUsed_ + alignment - 1u) & ~(alignment - 1u);
                    if (recordedStagingChunk_.resource && bytes <= kTextureStagingChunkBytes - offset) {
                        unused = std::move(fresh);
                        allocation = {recordedStagingChunk_.resource, nullptr,
                                      recordedStagingChunk_.data + offset, offset, false, false};
                        recordedStagingUsed_ = offset + bytes;
                    } else {
                        unused = std::move(recordedStagingChunk_);
                        recordedStagingChunk_ = std::move(fresh);
                        recordedStagingUsed_ = bytes;
                        allocation = {recordedStagingChunk_.resource, nullptr,
                                      recordedStagingChunk_.data, 0ull, false, false};
                    }
                }
                releaseChunk(unused);
                return S_OK;
            }
        }
    }

    if (bytes <= kMaxPooledStagingBytes && usage == StagingUsage::Immediate) {
        lastImmediateStagingUseMs_.store(::GetTickCount64(), std::memory_order_relaxed);
        // The immediate mutex covers both filling the scratch and waiting for its copy.
        if (bytes > immediateStagingCapacity_) {
            constexpr UINT64 minCapacity = 64ull * 1024ull;
            const UINT64 capacity = std::bit_ceil((std::max)(bytes, minCapacity));
            StagingAllocation grown;
            if (SUCCEEDED(CreateMappedStaging(capacity, grown))) {
                pool_core::SafeUnmapIfSoleOwner(immediateStaging_.resource.Get(), immediateStaging_.data);
                pool_core::SafeReleaseComOnTeardown(immediateStaging_.resource);
                immediateStaging_ = std::move(grown);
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

inline UINT64 ScarlettUmaUploader::TrimIdleStaging(UINT64 minIdleMs) noexcept
{
    UINT64 freedBytes = 0ull;
    const UINT64 nowMs = ::GetTickCount64();
    const UINT64 lastRecMs = lastRecordedStagingUseMs_.load(std::memory_order_relaxed);
    if (minIdleMs == 0ull || (lastRecMs != 0ull && nowMs >= lastRecMs && (nowMs - lastRecMs) >= minIdleMs)) {
        StagingAllocation droppedActive;
        {
            std::lock_guard<std::mutex> lock(recordedStagingMutex_);
            if (recordedStagingChunk_.resource &&
                uma_upload_detail::IsChunkUnusedExternally(
                    recordedStagingChunk_.resource.Get(), recordedStagingChunk_.pooled)) {
                droppedActive = std::move(recordedStagingChunk_);
                recordedStagingChunk_ = {};
                recordedStagingUsed_ = 0ull;
            }
        }
        if (droppedActive.resource) {
            if (!droppedActive.pooled) {
                pool_core::SafeUnmapIfSoleOwner(droppedActive.resource.Get(), droppedActive.data);
                freedBytes += kTextureStagingChunkBytes;
            }
            pool_core::SafeReleaseComOnTeardown(droppedActive.resource);
            pool_core::SafeReleaseComOnTeardown(droppedActive.lease);
        }
        freedBytes += recordedStagingPool_.TrimToBytes(0ull);
    }

    const UINT64 lastImmMs = lastImmediateStagingUseMs_.load(std::memory_order_relaxed);
    if (minIdleMs == 0ull || (lastImmMs != 0ull && nowMs >= lastImmMs && (nowMs - lastImmMs) >= minIdleMs)) {
        StagingAllocation droppedImm;
        UINT64 droppedCap = 0ull;
        {
            std::lock_guard<std::mutex> lock(immediateMutex_);
            const bool fenceIdle = !immediateFence_ || immediateFenceValue_ == 0ull ||
                immediateFence_->GetCompletedValue() >= immediateFenceValue_;
            if (fenceIdle && immediateStaging_.resource &&
                uma_upload_detail::IsChunkUnusedExternally(immediateStaging_.resource.Get(), false)) {
                droppedImm = std::move(immediateStaging_);
                immediateStaging_ = {};
                droppedCap = immediateStagingCapacity_;
                immediateStagingCapacity_ = 0ull;
            }
        }
        if (droppedImm.resource) {
            pool_core::SafeUnmapIfSoleOwner(droppedImm.resource.Get(), droppedImm.data);
            pool_core::SafeReleaseComOnTeardown(droppedImm.resource);
            freedBytes += droppedCap;
        }
    }
    return freedBytes;
}

inline HRESULT ScarlettUmaUploader::PrepareBufferStaging(
    ID3D12Resource& destBuffer,
    const void* cpuSrc,
    UINT64 byteCount,
    UINT64 destOffset,
    bool skipIfAllZero,
    StagingUsage usage,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outStaging,
    UINT64& outStagingOffset) noexcept
{
    outStaging.Reset();
    outStagingOffset = 0ull;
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
    const uint64_t srcVa = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cpuSrc));
    const uma_upload::UmaRangeProbeResult probe =
        uma_upload::QueryUmaRangeStateZeroExcept(srcVa, copySize);
    // The probe may resolve an alias to a different CPU address; copy from
    // the resolved address, as the texture path does.
    if (!probe.readable || probe.cpuVa == 0) {
        RecordUnreadable();
        return HRESULT_FROM_WIN32(ERROR_NOACCESS);
    }

    if (skipIfAllZero) {
        bool hasNonZero = false;
        if (!uma_upload_detail::ScanUmaBytesGuarded(
                reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(probe.cpuVa)), copySize, hasNonZero)) {
            uma_upload_detail::InvalidateUmaIntervalCacheSlot(srcVa);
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
    if (FAILED(stagingHr) || !staging.resource || !staging.data) {
        RecordFailure();
        return FAILED(stagingHr) ? stagingHr : E_OUTOFMEMORY;
    }

    const bool copied = uma_upload::CopyProbedUmaBytes(srcVa, probe, staging.data, copySize);
    staging.FinishWrite(copied ? copySize : 0u);
    if (!copied) {
        RecordUnreadable();
        return HRESULT_FROM_WIN32(ERROR_NOACCESS);
    }

    outStaging = std::move(staging.resource);
    outStagingOffset = staging.offset;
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
    const ScarlettTextureLayout* precomputedLayout, bool stageVerifiedZero) noexcept
{
    outPrepared = {};

    uma_upload_detail::UmaTextureTransferPlan plan{};
    const HRESULT planHr = uma_upload_detail::BuildUmaTextureTransferPlan(
        *device_.Get(), destTexture, scarlettDesc, nullptr, precomputedLayout,
        firstSubresource, subresourceCount, kMaxSingleUploadBytes,
        /*allowRenderTargetOrUav=*/true, /*requireStrictDeviceHeap=*/false, plan);
    if (FAILED(planHr)) {
        RecordFailure();
        return planHr;
    }

    const HRESULT srcHr = uma_upload_detail::BindUmaTransferPlanSource(
        plan, cpuSrc, false, /*probeAffineLinearAlias=*/true);
    if (FAILED(srcHr)) {
        RecordUnreadable();
        return srcHr;
    }

    if (skipIfAllZero) {
        const HRESULT scanHr = uma_upload_detail::ScanUmaTransferPlanNonZero(
            plan, cpuSrc, false);
        if (scanHr == S_FALSE) {
            RecordAllZero();
            return S_FALSE;
        }
        if (FAILED(scanHr)) {
            RecordUnreadable();
            return scanHr;
        }
    }

    StagingAllocation staging;
    const HRESULT stagingHr = AcquireStaging(plan.totalStagingBytes, usage, staging);
    if (FAILED(stagingHr) || !staging.resource || !staging.data) {
        RecordFailure();
        return FAILED(stagingHr) ? stagingHr : E_OUTOFMEMORY;
    }

    std::unique_ptr<std::byte[]> umaScratch;
    size_t scratchCapacity = 0u;
    bool unreadable = false;
    bool ok = true;
    if (stageVerifiedZero) {
        // The caller scanned this exact subresource. Do not copy live bytes a
        // second time and then publish them as zero if the CPU has since written.
        // Current transfer formats preserve an all-zero payload, including B4G4R4A4 expansion.
        std::memset(staging.data, 0, static_cast<size_t>(plan.totalStagingBytes));
    } else {
        ok = uma_upload_detail::StageUmaTextureTransferPlan(
            plan, cpuSrc, staging.data, plan.totalStagingBytes, false,
            umaScratch, scratchCapacity, /*outDigests=*/nullptr, unreadable);
    }

    staging.FinishWrite(ok ? static_cast<SIZE_T>(plan.totalStagingBytes) : 0u);
    if (!ok) {
        if (unreadable) {
            RecordUnreadable();
            return HRESULT_FROM_WIN32(ERROR_NOACCESS);
        }
        RecordFailure();
        return E_FAIL;
    }

    for (auto& footprint : plan.footprints) {
        footprint.Offset += staging.offset;
    }
    outPrepared.staging = std::move(staging.resource);
    outPrepared.footprints = std::move(plan.footprints);
    outPrepared.firstSubresource = plan.firstSubresource;
    outPrepared.subresourceCount = plan.subresourceCount;
    outPrepared.totalNativeSubresources = plan.totalNativeSubresources;
    outPrepared.stagingBytes = plan.totalStagingBytes;
    return S_OK;
}

} // namespace pc_compat
