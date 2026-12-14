#include "../scarlett_descriptor_bridge.h"
#include "../hwrt/scarlett_hwrt.h"
#include "../srv_backing/srv_backing_layout.h"
#include "../../common/telemetry_file.h"

namespace pc_compat {

Microsoft::WRL::ComPtr<ScarlettDescriptorBridge::DynamicTableLease>
ScarlettDescriptorBridge::LeaseHwRtTlasViews(
    ID3D12DescriptorHeap* nativeVisibleHeap,
    std::span<const D3D12_GPU_VIRTUAL_ADDRESS> addresses) const noexcept
{
    if (!nativeVisibleHeap || addresses.empty() || addresses.size() > UINT_MAX) return {};
    std::shared_lock lock(mutex_);
    for (const auto* heap : heapsByType_[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV]) {
        if (heap->visible_.Get() != nativeVisibleHeap) continue;
        auto lease = LeaseDynamicViews(*heap, static_cast<UINT>(addresses.size()));
        if (!lease) return {};

        D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
        desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        desc.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
        UINT slot = lease->BaseIndex();
        for (const auto address : addresses) {
            // The binding snapshot already proved and retained this native AS.
            desc.RaytracingAccelerationStructure.Location = address;
            const D3D12_CPU_DESCRIPTOR_HANDLE target{static_cast<SIZE_T>(heap->cpuRanges_[2].At(slot++))};
            device_->CreateShaderResourceView(nullptr, &desc, target);
        }
        return lease;
    }
    return {};
}

Microsoft::WRL::ComPtr<ScarlettDescriptorBridge::DynamicTableLease>
ScarlettDescriptorBridge::LeaseHwRtGeometryViews(
    ID3D12DescriptorHeap* nativeVisibleHeap,
    std::span<const hwrt::NativeBlasGeometryView> views) const noexcept
{
    if (!nativeVisibleHeap || views.empty() || views.size() > UINT_MAX) return {};
    for (const auto& view : views) {
        // The producer supplies an exact, DWORD-addressed buffer view. Null
        // entries preserve ordinals for BLASes without triangle payloads.
        if (view.resource && (view.byteSize == 0u || view.byteSize / sizeof(UINT) > UINT_MAX ||
                (view.byteSize % sizeof(UINT)) != 0u ||
                (view.firstByte % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT) != 0u)) {
            return {};
        }
    }
    std::shared_lock lock(mutex_);
    for (const auto* heap : heapsByType_[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV]) {
        if (heap->visible_.Get() != nativeVisibleHeap) continue;
        auto lease = LeaseDynamicViews(*heap, static_cast<UINT>(views.size()));
        if (!lease) return {};

        D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
        desc.Format = DXGI_FORMAT_R32_TYPELESS;
        desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        UINT slot = lease->BaseIndex();
        for (const auto& view : views) {
            desc.Buffer.FirstElement = view.resource ? view.firstByte / sizeof(UINT) : 0u;
            desc.Buffer.NumElements = view.resource ? static_cast<UINT>(view.byteSize / sizeof(UINT)) : 1u;
            const D3D12_CPU_DESCRIPTOR_HANDLE target{static_cast<SIZE_T>(heap->cpuRanges_[2].At(slot++))};
            device_->CreateShaderResourceView(view.resource, &desc, target);
        }
        return lease;
    }
    return {};
}

HRESULT ScarlettDescriptorBridge::CreateTranslatedRawRootView(ID3D12DescriptorHeap* visibleHeap,
    ID3D12Resource* resource, UINT64 offset, UINT64 bytes, bool unordered,
    D3D12_GPU_DESCRIPTOR_HANDLE& outGpu, ComPtr<DynamicTableLease>& outLease,
    UINT* outByteBias, bool allowUnalignedBias) const noexcept
{
    static_assert(D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT == 16u);
    outGpu = {};
    outLease.Reset();
    if (outByteBias) {
        *outByteBias = 0u;
    }
    if (!visibleHeap) {
        return E_INVALIDARG;
    }
    const bool explicitNullRoot = (resource == nullptr);
    if (explicitNullRoot) {
        if (offset != 0ull || bytes != 0ull) {
            return E_INVALIDARG;
        }
    } else if (bytes == 0u) {
        return E_INVALIDARG;
    }
    const UINT64 alignBias = explicitNullRoot ? 0ull : (offset & 15ull);
    const bool needsUnalignedShadow = (!explicitNullRoot && alignBias != 0ull && !allowUnalignedBias);
    bool bindNullUnaligned = explicitNullRoot;
    const UINT64 alignedOffset = explicitNullRoot ? 0ull : (offset & ~15ull);
    if (!explicitNullRoot && bytes > (std::numeric_limits<UINT64>::max)() - alignBias - 3ull) {
        return E_INVALIDARG;
    }
    UINT64 alignedBytes = explicitNullRoot ? 0ull : ((bytes + alignBias + 3ull) & ~3ull);
    ComPtr<ID3D12Resource> shadowRes;
    UavShadowEntry unalignedShadowEntry{};
    UINT64 shadowSpanBytes = 0ull;
    if (!explicitNullRoot) {
        const auto resourceDesc = resource->GetDesc();
        if (resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            offset > resourceDesc.Width || bytes > resourceDesc.Width - offset ||
            (unordered ? !(resourceDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
                       : (resourceDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0)) {
            return E_INVALIDARG;
        }
        const UINT64 maxAvail = resourceDesc.Width - alignedOffset;
        if (alignedBytes > maxAvail) {
            alignedBytes = maxAvail & ~3ull;
        }
        if (needsUnalignedShadow) {
            const UINT64 unalignedMaxAvail = resourceDesc.Width - offset;
            shadowSpanBytes = (std::min)((bytes + 3ull) & ~3ull, unalignedMaxAvail & ~3ull);
            if (shadowSpanBytes > 0ull &&
                (shadowSpanBytes / sizeof(UINT)) <= UINT_MAX &&
                AcquireUnalignedRawBufferShadow(resource, offset, shadowSpanBytes, unordered, shadowRes) &&
                shadowRes) {
                unalignedShadowEntry = BuildBufferRangeShadowEntry(
                    shadowRes, resource, offset, shadowSpanBytes, /*readOnly=*/!unordered);
            } else {
                shadowRes.Reset();
                shadowSpanBytes = 0ull;
                bindNullUnaligned = true;
            }
        }
    }
    const bool useShadowRes = (shadowRes != nullptr);
    const UINT64 dwordCount = bindNullUnaligned
        ? 0ull
        : (useShadowRes ? (shadowSpanBytes / sizeof(UINT)) : (alignedBytes / sizeof(UINT)));
    if (!bindNullUnaligned && (dwordCount == 0u || dwordCount > UINT_MAX)) {
        return E_INVALIDARG;
    }
    const ID3D12Resource* const shareRes = bindNullUnaligned ? nullptr : resource;
    const UINT64 shareOff = bindNullUnaligned ? 0ull : alignedOffset;
    const UINT shareDwords = bindNullUnaligned ? 0u : static_cast<UINT>(dwordCount);
    const uint8_t shareFlags = static_cast<uint8_t>((unordered ? 1u : 0u) | (bindNullUnaligned ? 2u : 0u));
    uint64_t shareMix = reinterpret_cast<uintptr_t>(shareRes) ^
        (shareOff * 0x9E3779B97F4A7C15ull) ^
        (uint64_t{shareDwords} * 0xBF58476D1CE4E5B9ull) ^
        uint64_t{shareFlags};
    shareMix ^= shareMix >> 30u;
    shareMix *= 0xBF58476D1CE4E5B9ull;
    shareMix ^= shareMix >> 27u;
    const size_t shareSetIdx = static_cast<size_t>(shareMix) & (DynamicTablePool::kActiveRootViewSets - 1u);
    std::shared_ptr<DynamicTablePool> drainedPool;
    for (int attempt = 0; attempt < 2; ++attempt) {
        {
            std::shared_lock lock(mutex_);
            for (const auto* heap : heapsByType_[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV]) {
                if (heap->visible_.Get() != visibleHeap) {
                    continue;
                }
                if (!useShadowRes && heap->dynamicPool_) {
                    auto& pool = *heap->dynamicPool_;
                    ComPtr<DynamicTableLease> existing;
                    if (auto* const tables = pool.ActiveSharePtr()) {
                        std::shared_lock shareLock(
                            tables->rootLocks[shareSetIdx & (DynamicTablePool::kActiveShareLockShards - 1u)].lock);
                        for (const auto& way : tables->rootSets[shareSetIdx]) {
                            if (way.lease &&
                                way.resource == shareRes &&
                                way.alignedOffset == shareOff &&
                                way.dwordCount == shareDwords &&
                                way.flags == shareFlags &&
                                way.lease->TryAddRef()) {
                                existing.Attach(way.lease);
                                break;
                            }
                        }
                    }
                    if (existing) {
                        pool.activeShareHits.fetch_add(1ull, std::memory_order_relaxed);
                        if (drainedPool) drainedPool->RecordPressureDrainResult(true);
                        outGpu.ptr = heap->gpuRanges_[1].At(existing->BaseIndex());
                        outLease = std::move(existing);
                        if (outByteBias) {
                            *outByteBias = bindNullUnaligned ? 0u : static_cast<UINT>(alignBias);
                        }
                        return S_OK;
                    }
                }
                auto lease = LeaseDynamicViews(
                    *heap, 1u, /*fromHighEnd=*/true,
                    nullptr, /*allowWideZoneSpill=*/attempt != 0);
                if (!lease) {
                    if (attempt == 0 && heap->dynamicPool_ && heap->dynamicPool_->capacity >= 1u) {
                        drainedPool = heap->dynamicPool_;
                        break;
                    }
                    if (drainedPool) drainedPool->RecordPressureDrainResult(false);
                    return E_OUTOFMEMORY;
                }
        const UINT index = lease->BaseIndex();
        const D3D12_CPU_DESCRIPTOR_HANDLE dst{static_cast<SIZE_T>(heap->cpuRanges_[2].At(index))};
        const D3D12_CPU_DESCRIPTOR_HANDLE dstRaw = heap->RawTwinVisibleCpuAt(index);
        if (bindNullUnaligned) {
            if (unordered) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
                desc.Format = DXGI_FORMAT_R32_TYPELESS;
                desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                desc.Buffer.FirstElement = 0u;
                desc.Buffer.NumElements = 1u;
                desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                device_->CreateUnorderedAccessView(nullptr, nullptr, &desc, dst);
                if (dstRaw.ptr != 0u) {
                    device_->CreateUnorderedAccessView(nullptr, nullptr, &desc, dstRaw);
                }
            } else {
                D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
                desc.Format = DXGI_FORMAT_R32_TYPELESS;
                desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                desc.Buffer.FirstElement = 0u;
                desc.Buffer.NumElements = 1u;
                desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                device_->CreateShaderResourceView(nullptr, &desc, dst);
                if (dstRaw.ptr != 0u) {
                    device_->CreateShaderResourceView(nullptr, &desc, dstRaw);
                }
            }
        } else {
            ID3D12Resource* const viewRes = useShadowRes ? shadowRes.Get() : resource;
            const UINT64 viewFirstElem = useShadowRes ? 0ull : (alignedOffset / sizeof(UINT));
            const UINT count = static_cast<UINT>(dwordCount);
            if (unordered) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
                desc.Format = DXGI_FORMAT_R32_TYPELESS;
                desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                desc.Buffer.FirstElement = viewFirstElem;
                desc.Buffer.NumElements = count;
                desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                device_->CreateUnorderedAccessView(viewRes, nullptr, &desc, dst);
                if (dstRaw.ptr != 0u) {
                    device_->CreateUnorderedAccessView(viewRes, nullptr, &desc, dstRaw);
                }
            } else {
                D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
                desc.Format = DXGI_FORMAT_R32_TYPELESS;
                desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                desc.Buffer.FirstElement = viewFirstElem;
                desc.Buffer.NumElements = count;
                desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                device_->CreateShaderResourceView(viewRes, &desc, dst);
                if (dstRaw.ptr != 0u) {
                    device_->CreateShaderResourceView(viewRes, &desc, dstRaw);
                }
            }
        }
        const UINT rawStride = bindNullUnaligned
            ? 0u
            : EncodeBufferStride(DXGI_FORMAT_R32_TYPELESS, 0u, true);
        uint32_t* mapped = heap->liveStrideMapped_.load(std::memory_order_acquire);
        ID3D12Resource* strideRes = nullptr;
        if (!mapped && rawStride != 0u) {
            strideRes = heap->AcquireLiveStrideBuffer(device_.Get());
            mapped = heap->liveStrideMapped_.load(std::memory_order_acquire);
        }
        if (mapped && index < Heap::kLiveStrideTableDwords) {
            if (rawStride != 0u) {
                mapped[index] = rawStride;
                lease->hasNonZeroStride_ = true;
            }
            if (!strideRes) {
                strideRes = heap->liveStrideBuffer_.Get();
            }
            if (strideRes) {
                lease->strides_ = strideRes;
            }
        }
        if (!bindNullUnaligned) {
            try {
                lease->PushResource(resource);
                if (useShadowRes) {
                    lease->PushResource(shadowRes);
                    lease->uavShadows_.push_back(unalignedShadowEntry);
                }
            } catch (const std::bad_alloc&) {
                if (drainedPool) drainedPool->RecordPressureDrainResult(false);
                return E_OUTOFMEMORY;
            }
        }
        if (!useShadowRes && heap->dynamicPool_) {
            auto& pool = *heap->dynamicPool_;
            if (auto* const tables = pool.EnsureActiveShareTables()) {
                std::unique_lock shareLock(
                    tables->rootLocks[shareSetIdx & (DynamicTablePool::kActiveShareLockShards - 1u)].lock);
                auto& ways = tables->rootSets[shareSetIdx];
                size_t wayIdx = DynamicTablePool::kActiveWays;
                for (size_t w = 0u; w < DynamicTablePool::kActiveWays; ++w) {
                    if (!ways[w].lease) {
                        wayIdx = w;
                        break;
                    }
                }
                if (wayIdx == DynamicTablePool::kActiveWays) {
                    wayIdx = static_cast<size_t>(tables->rootNextWay[shareSetIdx]++ &
                                                 (DynamicTablePool::kActiveWays - 1u));
                }
                const int32_t rootSlotId = static_cast<int32_t>(
                    shareSetIdx * DynamicTablePool::kActiveWays + wayIdx);
                if (ways[wayIdx].lease &&
                    ways[wayIdx].lease->activeRootSlot_.load(std::memory_order_relaxed) == rootSlotId) {
                    ways[wayIdx].lease->activeRootSlot_.store(-1, std::memory_order_release);
                }
                ways[wayIdx] = DynamicTablePool::ActiveRootViewWay{
                    lease.Get(), shareRes, shareOff, shareDwords, shareFlags};
                lease->activeRootSlot_.store(rootSlotId, std::memory_order_release);
            }
        }
        if (drainedPool) drainedPool->RecordPressureDrainResult(true);
        outGpu.ptr = heap->gpuRanges_[1].At(index);
        outLease = std::move(lease);
        if (outByteBias) {
            *outByteBias = (bindNullUnaligned || useShadowRes) ? 0u : static_cast<UINT>(alignBias);
        }
        return S_OK;
            }
        }
        if (attempt != 0 || !drainedPool) break;
        // Never run queue pressure drains under Bridge::mutex_.
        if (!DynamicTablePool::TriggerPressureDrain(1u, drainedPool.get(), /*fromHighEnd=*/true)) {
            drainedPool.reset();
        }
    }
    return E_INVALIDARG;
}

template<class Desc>
void ScarlettDescriptorBridge::WriteRawTwinToHandles(const Heap& heap, ID3D12Resource* resource,
    const Desc* desc, D3D12_CPU_DESCRIPTOR_HANDLE staging, D3D12_CPU_DESCRIPTOR_HANDLE visible,
    ComPtr<ID3D12Resource>* outShadow, UavShadowEntry* outEntry) const noexcept
{
    if (!staging.ptr && !visible.ptr) {
        return;
    }
    constexpr bool uav = std::is_same_v<Desc, D3D12_UNORDERED_ACCESS_VIEW_DESC>;
    Desc raw{};
    UINT64 start = 0ull;
    UINT64 bytes = 0ull;
    bool needsShadow = false;
    const auto build = [&]() noexcept {
        if constexpr (uav) {
            // An explicitly null RAW UAV must stay a UAV in both mirrors; the generic seed is an SRV.
            if (!resource && desc && desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER &&
                desc->Buffer.Flags == D3D12_BUFFER_UAV_FLAG_RAW) {
                raw = MakeNullRawBufferUavDesc();
                return true;
            }
        }
        if (!resource || !desc) {
            return false;
        }
        if constexpr (uav) {
            return TryBuildRawTwinBufferUavDesc(*desc, raw, start, bytes, needsShadow);
        } else {
            return TryBuildRawTwinBufferSrvDesc(*desc, raw, start, bytes, needsShadow);
        }
    };
    ComPtr<ID3D12Resource> shadow;
    // Never allocate an unsynced poolOwned unaligned shadow without a UavShadowEntry
    // owner: without a pre-sync entry, RecordUavShadowPreSync never copies source bytes
    // into the DEFAULT-heap shadow and shaders read 100% zeros.
    const bool hasEntryOwner = (outEntry != nullptr && !outEntry->shadowResource);
    const bool builtOk = build();
    const bool shadowFailed = builtOk && needsShadow &&
        (!hasEntryOwner || !GetOrCreateUnalignedRawBufferShadow(
            resource, start, bytes, uav, shadow, /*poolOwned=*/false));
    if (!builtOk || shadowFailed) {
        if (shadowFailed) {
            static std::atomic<uint64_t> s_rawTwinShadowNullCount{0ull};
            const uint64_t n = s_rawTwinShadowNullCount.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            if (n <= 16ull || (n & (n - 1ull)) == 0ull) {
                char buf[256]{};
                std::snprintf(
                    buf, sizeof(buf),
                    "[pc_compat] raw_twin_unaligned_shadow_null count=%llu uav=%u hasOwner=%u start=%llu bytes=%llu\r\n",
                    static_cast<unsigned long long>(n),
                    uav ? 1u : 0u,
                    hasEntryOwner ? 1u : 0u,
                    static_cast<unsigned long long>(start),
                    static_cast<unsigned long long>(bytes));
                ::OutputDebugStringA(buf);
                (void)AppendTelemetryFile(L".descriptors.txt", buf);
            }
        }
        CopyNullRawTwinToHandle(heap, staging);
        CopyNullRawTwinToHandle(heap, visible);
        return;
    }
    ID3D12Resource* const target = shadow ? shadow.Get() : resource;
    const auto dest = staging.ptr ? staging : visible;
    if constexpr (uav) {
        device_->CreateUnorderedAccessView(target, nullptr, &raw, dest);
    } else {
        device_->CreateShaderResourceView(target, &raw, dest);
    }
    if (staging.ptr && visible.ptr) {
        device_->CopyDescriptorsSimple(1u, visible, staging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    if (shadow && hasEntryOwner) {
        *outEntry = BuildBufferRangeShadowEntry(shadow, resource, start, bytes, !uav);
        outEntry->rawTwin = true;
    }
    if (shadow && outShadow) {
        *outShadow = std::move(shadow);
    }
}

void ScarlettDescriptorBridge::WriteRawTwinSrvToHandles(const Heap& heap, ID3D12Resource* resource,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE staging,
    D3D12_CPU_DESCRIPTOR_HANDLE visible, ComPtr<ID3D12Resource>* outShadow,
    UavShadowEntry* outEntry) const noexcept
{
    WriteRawTwinToHandles(heap, resource, desc, staging, visible, outShadow, outEntry);
}

void ScarlettDescriptorBridge::WriteRawTwinUavToHandles(const Heap& heap, ID3D12Resource* resource,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE staging,
    D3D12_CPU_DESCRIPTOR_HANDLE visible, ComPtr<ID3D12Resource>* outShadow,
    UavShadowEntry* outEntry) const noexcept
{
    WriteRawTwinToHandles(heap, resource, desc, staging, visible, outShadow, outEntry);
}

bool ScarlettDescriptorBridge::GetOrCreateUnalignedRawBufferShadow(ID3D12Resource* srcRes,
    UINT64 startBytes,
    UINT64 spanBytes,
    bool allowUav,
    ComPtr<ID3D12Resource>& outShadow, bool poolOwned) const noexcept
{
    return unalignedRawShadows_.GetOrCreate(device_.Get(), srcRes, startBytes, spanBytes,
        allowUav, outShadow, poolOwned);
}

namespace {

// Implementation shared by the two PrepareRawBufferView overloads below. The
// only per-type differences are allowUav, the shadow readOnly flag, and SRV
// component-mapping preservation, all selected by the Desc template argument.
// Shadow allocation stays behind the getShadow callable because
// GetOrCreateUnalignedRawBufferShadow is a private member.
template <class Desc, class GetShadow>
bool PrepareRawBufferViewImpl(ID3D12Resource*& resource, const Desc*& desc,
                              Desc& storage, ScarlettDescriptorBridge::UavShadowEntry& shadow,
                              GetShadow&& getShadow) noexcept
{
    constexpr bool uav = std::is_same_v<Desc, D3D12_UNORDERED_ACCESS_VIEW_DESC>;
    if (!resource || !desc) {
        return true;
    }
    storage = *desc;
    if (view_reconcile_detail::TryConvertStructuredBufferDescToRaw(storage)) {
        desc = &storage;
        return true;
    }
    UINT64 start = 0ull;
    UINT64 bytes = 0ull;
    bool needsShadow = false;
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    if (!view_reconcile_detail::TryComputeRawBufferDescRange(
            storage, /*allowTypedAndUnalignedSpan=*/false, start, bytes, needsShadow) ||
        !needsShadow ||
        !getShadow(resource, start, bytes, uav, buffer)) {
        // Desktop can still use a structured view. An unaligned raw view needs
        // the shadow to preserve the title's exact byte range.
        return !view_reconcile_detail::RawBufferViewRequiresShadow(storage);
    }
    if constexpr (uav) {
        storage = view_reconcile_detail::MakeOffsetZeroRawBufferDesc<Desc>(bytes);
    } else {
        storage = view_reconcile_detail::MakeOffsetZeroRawBufferDesc<Desc>(
            bytes, storage.Shader4ComponentMapping);
    }
    shadow = ScarlettDescriptorBridge::BuildBufferRangeShadowEntry(
        std::move(buffer), resource, start, bytes, /*readOnly=*/!uav);
    resource = shadow.shadowResource.Get();
    desc = &storage;
    return true;
}

} // namespace

bool ScarlettDescriptorBridge::PrepareRawBufferView(ID3D12Resource*& resource,
    const D3D12_SHADER_RESOURCE_VIEW_DESC*& desc, D3D12_SHADER_RESOURCE_VIEW_DESC& storage,
    UavShadowEntry& shadow) const noexcept
{
    const auto getShadow = [this](ID3D12Resource* src, UINT64 startBytes, UINT64 spanBytes,
                                  bool allowUav,
                                  Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept {
        return GetOrCreateUnalignedRawBufferShadow(src, startBytes, spanBytes, allowUav, out);
    };
    return PrepareRawBufferViewImpl(resource, desc, storage, shadow, getShadow);
}

bool ScarlettDescriptorBridge::PrepareRawBufferView(ID3D12Resource*& resource,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC*& desc, D3D12_UNORDERED_ACCESS_VIEW_DESC& storage,
    UavShadowEntry& shadow) const noexcept
{
    const auto getShadow = [this](ID3D12Resource* src, UINT64 startBytes, UINT64 spanBytes,
                                  bool allowUav,
                                  Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept {
        return GetOrCreateUnalignedRawBufferShadow(src, startBytes, spanBytes, allowUav, out);
    };
    return PrepareRawBufferViewImpl(resource, desc, storage, shadow, getShadow);
}

namespace {

struct PointerBufferWindow {
    UINT64 titleBase = 0ull;
    UINT64 token = 0ull;
    UINT64 logicalBytes = 0ull;
    UINT64 nativeOrigin = 0ull;
    UINT64 nativeWidth = 0ull;
};

HRESULT ResolvePointerBufferWindow(const ScarlettResourceAddressRegistry* registry,
    const ScarlettResource::NativeBufferBinding& binding, const D3D12_RESOURCE_DESC& nativeDesc,
    PointerBufferWindow& out) noexcept
{
    if (nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return E_INVALIDARG;
    out.nativeWidth = nativeDesc.Width;
    if (!binding.origin) {
        out.logicalBytes = nativeDesc.Width;
        return S_OK;
    }

    if (!registry || registry->RegistryId() != binding.registryId || !binding.token || !binding.titleAddress) {
        return E_INVALIDARG;
    }
    ScarlettResourceAddressRegistry::SpanMetadata metadata{};
    if (!registry->TryPeekBufferMetadataAtAddress(binding.native.Get(), binding.titleAddress, metadata, binding.token) ||
        !metadata.isProjectedBuffer || !metadata.exactBase ||
        metadata.nativeBaseOffset != *binding.origin || metadata.backingBytes != binding.logicalBytes) {
        return HRESULT_FROM_WIN32(ERROR_RETRY);
    }
    out.titleBase = binding.titleAddress;
    out.token = binding.token;
    out.logicalBytes = binding.logicalBytes;
    out.nativeOrigin = *binding.origin;
    return S_OK;
}

struct PointerBufferViewRange {
    UINT64 titleOffset = 0ull;
    UINT64 nativeFirstElement = 0ull;
    UINT numElements = 0u;
    bool raw = false;
};

HRESULT ResolvePointerBufferViewRange(const PointerBufferWindow& window, DXGI_FORMAT format,
    UINT64 firstElement, UINT numElements, UINT stride, bool raw, bool stridedTyped,
    bool hasCounter, PointerBufferViewRange& out) noexcept
{
    if (!raw && !stridedTyped && stride && (stride % 4u || stride > D3D12_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES))
        return E_INVALIDARG;
    const UINT typedBytes = GetUncompressedDxgiFormatBytes(format);
    const UINT elementBytes = raw ? 4u : (stride ? stride : typedBytes);
    // For STRIDED_TYPED the GDKX defines NumElements as a byte offset, not a count.
    const UINT64 byteOffset = stridedTyped ? numElements : 0u;
    if (!elementBytes || (stridedTyped && !typedBytes) ||
        firstElement > (UINT64_MAX - byteOffset) / elementBytes) return E_INVALIDARG;
    out.titleOffset = firstElement * elementBytes + byteOffset;
    if (window.titleBase > UINT64_MAX - out.titleOffset) return E_INVALIDARG;
    srv_backing::BufferProjectionWindow native{};
    if (!srv_backing::ResolveBufferProjectionWindow(out.titleOffset, window.logicalBytes,
            window.nativeOrigin, window.nativeWidth, native)) return E_INVALIDARG;

    const bool structured = !raw && !stridedTyped && stride != 0u;
    const UINT countUnit = stridedTyped ? typedBytes : elementBytes;
    const bool requiresRaw = stridedTyped
        ? (elementBytes != typedBytes || native.nativeOffset % typedBytes != 0ull)
        : (structured && native.nativeOffset % elementBytes != 0ull);
    UINT64 span = UINT64{numElements} * countUnit;
    if (stridedTyped) {
        span = requiresRaw ? native.remainingBytes : (native.remainingBytes / countUnit) * countUnit;
    }
    if (!span || span > native.remainingBytes) return E_INVALIDARG;

    out.raw = raw || requiresRaw;
    const UINT nativeUnit = out.raw ? 4u : countUnit;
    if ((out.raw && hasCounter) || native.nativeOffset % nativeUnit != 0ull ||
        span % nativeUnit != 0ull || span / nativeUnit > UINT_MAX) return DXGI_ERROR_UNSUPPORTED;
    out.nativeFirstElement = native.nativeOffset / nativeUnit;
    out.numElements = static_cast<UINT>(span / nativeUnit);
    return S_OK;
}

} // namespace

HRESULT ScarlettDescriptorBridge::PrepareProjectedSrv(const ScarlettResource::NativeBufferBinding& binding,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* rawDesc, PendingRawMaterializeResult& result) const noexcept
{
    if (!binding.origin) return S_FALSE;
    auto* native = binding.native.Get();
    D3D12_SHADER_RESOURCE_VIEW_DESC input{};
    if (!native || !rawDesc || !view_reconcile_detail::ReadDescSafe(rawDesc, input) ||
        input.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) return E_INVALIDARG;
    const auto nativeDesc = native->GetDesc();
    PointerBufferWindow window{};
    if ((nativeDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0) return E_INVALIDARG;
    const HRESULT resolved = ResolvePointerBufferWindow(resourceRegistry_.get(), binding, nativeDesc, window);
    if (FAILED(resolved)) return resolved;

    const bool raw = (input.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0;
    const bool strided = !raw && (input.Buffer.Flags & view_reconcile_detail::kScarlettBufferFlagStridedTyped) != 0u;
    const auto titleBuffer = input.Buffer;
    input.Buffer.Flags = raw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
    if (strided) input.Buffer.StructureByteStride = 0u;
    ScarlettViewReconcileResult diagnostic{};
    auto& desc = result.srvDesc;
    // Normalize the format without letting the desktop parent clamp title coordinates.
    if (!ReconcileDesktopSrvDesc(*device_.Get(), nullptr, &input, desc, DXGI_FORMAT_UNKNOWN, &diagnostic) ||
        diagnostic.descReadFailed) return E_INVALIDARG;
    PointerBufferViewRange range{};
    const UINT stride = raw ? 0u : titleBuffer.StructureByteStride;
    const HRESULT hr = ResolvePointerBufferViewRange(window, desc.Format, titleBuffer.FirstElement,
        titleBuffer.NumElements, stride, raw, strided, false, range);
    if (FAILED(hr)) return hr;
    if (diagnostic.unsupportedOnDevice && !range.raw) return DXGI_ERROR_UNSUPPORTED;
    result.encodedStride = range.raw ? EncodeBufferStride(desc.Format, stride, raw)
                                     : EncodeBufferSrvStride(desc.Format, desc.Buffer.StructureByteStride, raw);
    desc.Buffer.FirstElement = range.nativeFirstElement;
    desc.Buffer.NumElements = range.numElements;
    if (range.raw) {
        desc.Format = DXGI_FORMAT_R32_TYPELESS;
        desc.Buffer.StructureByteStride = 0u;
        desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    }
    const D3D12_SHADER_RESOURCE_VIEW_DESC* effective = &desc;
    if (!PrepareRawBufferView(native, effective, desc, result.uavShadow)) return E_OUTOFMEMORY;
    result.knownTitleVa = window.titleBase + range.titleOffset;
    result.projectionToken = window.token;
    if (result.uavShadow.shadowResource) result.uavShadow.projection = {result.knownTitleVa, window.token};
    result.resource = native;
    result.resourceIsNativeUnwrapped = true;
    result.ok = true;
    return S_OK;
}

HRESULT ScarlettDescriptorBridge::PrepareProjectedUav(const ScarlettResource::NativeBufferBinding& binding,
    const ScarlettResource::NativeBufferBinding& counterBinding,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* rawDesc, PendingRawMaterializeResult& result) const noexcept
{
    if (!binding.origin && !counterBinding.origin) return S_FALSE;
    auto* native = binding.native.Get();
    auto* const nativeCounter = counterBinding.native.Get();
    D3D12_UNORDERED_ACCESS_VIEW_DESC input{};
    if (!native || !rawDesc || !view_reconcile_detail::ReadDescSafe(rawDesc, input) ||
        input.ViewDimension != D3D12_UAV_DIMENSION_BUFFER) return E_INVALIDARG;
    const auto nativeDesc = native->GetDesc();
    PointerBufferWindow window{};
    if ((nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0) return E_INVALIDARG;
    const auto* const registry = resourceRegistry_.get();
    const HRESULT resolved = ResolvePointerBufferWindow(registry, binding, nativeDesc, window);
    if (FAILED(resolved)) return resolved;

    const bool raw = (input.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
    const bool strided = !raw && (input.Buffer.Flags & view_reconcile_detail::kScarlettBufferFlagStridedTyped) != 0u;
    const auto titleBuffer = input.Buffer;
    input.Buffer.Flags = raw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
    if (strided) input.Buffer.StructureByteStride = 0u;
    ScarlettViewReconcileResult diagnostic{};
    auto& desc = result.uavDesc;
    if (!ReconcileDesktopUavDesc(*device_.Get(), nullptr, &input, desc, DXGI_FORMAT_UNKNOWN, &diagnostic, true) ||
        diagnostic.descReadFailed) return E_INVALIDARG;
    const UINT stride = raw ? 0u : titleBuffer.StructureByteStride;
    PointerBufferViewRange range{};
    const HRESULT hr = ResolvePointerBufferViewRange(window, desc.Format, titleBuffer.FirstElement,
        titleBuffer.NumElements, stride, raw, strided, nativeCounter != nullptr, range);
    if (FAILED(hr)) return hr;
    if (diagnostic.unsupportedOnDevice && !range.raw) return DXGI_ERROR_UNSUPPORTED;
    result.encodedStride = range.raw ? EncodeBufferStride(desc.Format, stride, raw)
                                     : EncodeBufferUavStride(desc);
    desc.Buffer.FirstElement = range.nativeFirstElement;
    desc.Buffer.NumElements = range.numElements;
    desc.Buffer.CounterOffsetInBytes = 0ull;
    if (range.raw) {
        desc.Format = DXGI_FORMAT_R32_TYPELESS;
        desc.Buffer.StructureByteStride = 0u;
        desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    }
    if (nativeCounter) {
        PointerBufferWindow counterWindow{};
        srv_backing::BufferProjectionWindow counter{};
        const D3D12_RESOURCE_DESC counterDesc = nativeCounter->GetDesc();
        // The counter has its own registration and title origin, even for a zero title offset.
        const HRESULT counterResolved = ResolvePointerBufferWindow(registry, counterBinding, counterDesc, counterWindow);
        if (FAILED(counterResolved)) return counterResolved;
        if (registry && binding.token && counterBinding.token && binding.registryId == registry->RegistryId() &&
            counterBinding.registryId == binding.registryId &&
            !registry->IsNativeBindingPairCurrent(native, binding.token, nativeCounter, counterBinding.token)) {
            return HRESULT_FROM_WIN32(ERROR_RETRY);
        }
        if (!desc.Buffer.StructureByteStride || desc.Format != DXGI_FORMAT_UNKNOWN ||
            (counterDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0 ||
            !srv_backing::ResolveBufferProjectionWindow(titleBuffer.CounterOffsetInBytes, counterWindow.logicalBytes,
                counterWindow.nativeOrigin, counterWindow.nativeWidth, counter) ||
            counter.remainingBytes < sizeof(UINT) ||
            counter.nativeOffset % D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT != 0ull) return E_INVALIDARG;
        desc.Buffer.CounterOffsetInBytes = counter.nativeOffset;
        result.counterProjectionToken = counterWindow.token;
    } else {
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* effective = &desc;
        if (!PrepareRawBufferView(native, effective, desc, result.uavShadow)) return E_OUTOFMEMORY;
    }
    result.knownTitleVa = window.token ? window.titleBase + range.titleOffset : 0ull;
    result.projectionToken = window.token;
    if (result.uavShadow.shadowResource) result.uavShadow.projection = {result.knownTitleVa, window.token};
    result.resource = native;
    result.counter = nativeCounter;
    result.isUav = true;
    result.resourceIsNativeUnwrapped = true;
    result.ok = true;
    return S_OK;
}

} // namespace pc_compat
