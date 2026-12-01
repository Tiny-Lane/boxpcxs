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
        plan, cpuSrc, skipRangeValidation, /*probeAffineLinearAlias=*/true);
    if (FAILED(srcHr)) {
        RecordUnreadable();
        return srcHr;
    }

    if (skipIfAllZero) {
        const HRESULT scanHr = uma_upload_detail::ScanUmaTransferPlanNonZero(
            plan, cpuSrc, skipRangeValidation);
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
    const bool ok = uma_upload_detail::StageUmaTextureTransferPlan(
        plan, cpuSrc, staging.data, plan.totalStagingBytes, skipRangeValidation,
        umaScratch, scratchCapacity, /*outDigests=*/nullptr, unreadable);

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
