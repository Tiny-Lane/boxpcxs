#include "srv_backing_formats.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace pc_compat::srv_backing {
namespace {

struct SrwExclusiveGuard {
    SRWLOCK& lock;
    explicit SrwExclusiveGuard(SRWLOCK& l) noexcept : lock(l) { AcquireSRWLockExclusive(&lock); }
    ~SrwExclusiveGuard() noexcept { ReleaseSRWLockExclusive(&lock); }
    SrwExclusiveGuard(const SrwExclusiveGuard&) = delete;
    SrwExclusiveGuard& operator=(const SrwExclusiveGuard&) = delete;
};

struct SrwSharedGuard {
    SRWLOCK& lock;
    explicit SrwSharedGuard(SRWLOCK& l) noexcept : lock(l) { AcquireSRWLockShared(&lock); }
    ~SrwSharedGuard() noexcept { ReleaseSRWLockShared(&lock); }
    SrwSharedGuard(const SrwSharedGuard&) = delete;
    SrwSharedGuard& operator=(const SrwSharedGuard&) = delete;
};

size_t ListShardIndex(const ID3D12GraphicsCommandList* ptr) noexcept
{
    uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr)) >> 4u;
    x ^= x >> 33u;
    x *= 0xFF51AFD7ED558CCDull;
    x ^= x >> 33u;
    return static_cast<size_t>(x & (CrossFormatAliasTwinRegistry::kListShardCount - 1u));
}

bool RetainTransferResourceUnique(
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& vec,
    const Microsoft::WRL::ComPtr<ID3D12Resource>& res) noexcept
{
    ID3D12Resource* const raw = res.Get();
    if (!raw) {
        return true;
    }
    const size_t n = vec.size();
    constexpr size_t kTailScanLimit = 128u;
    const size_t start = (n > kTailScanLimit) ? (n - kTailScanLimit) : 0u;
    for (size_t i = n; i > start; --i) {
        if (vec[i - 1u].Get() == raw) {
            return true;
        }
    }
    try {
        vec.push_back(res);
        return true;
    } catch (...) {
        return false;
    }
}

bool DescMatchesGeometry(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) noexcept
{
    return a.Dimension == b.Dimension &&
           a.Width == b.Width &&
           a.Height == b.Height &&
           a.DepthOrArraySize == b.DepthOrArraySize &&
           a.MipLevels == b.MipLevels &&
           a.Format == b.Format;
}

} // namespace

void BuildTextureSrvDesc(const D3D12_RESOURCE_DESC& nativeDesc, DXGI_FORMAT fmt,
                         D3D12_SRV_DIMENSION reqDim, UINT mapping,
                         UINT reqMostDetailedMip, UINT reqMipLevels,
                         UINT reqField18, UINT reqField1C,
                         const std::byte* rawViewBuf,
                         D3D12_SHADER_RESOURCE_VIEW_DESC& outDesc,
                         DXGI_FORMAT originalDesiredFmt) noexcept
{
    outDesc = {};
    outDesc.Format = fmt;
    // R9G9B9E5 has no alpha channel on console (reads 1.0); force W=1 when backed by RGBA16F.
    if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT &&
        originalDesiredFmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
        ((mapping >> 9u) & 0x7u) == D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3) {
        mapping = (mapping & ~(0x7u << 9u)) |
            (static_cast<UINT>(D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1) << 9u);
    }
    outDesc.Shader4ComponentMapping = mapping;

    const UINT nativeMips = nativeDesc.MipLevels ? static_cast<UINT>(nativeDesc.MipLevels) : 1u;
    const UINT nativeArray = nativeDesc.DepthOrArraySize ? static_cast<UINT>(nativeDesc.DepthOrArraySize) : 1u;
    const UINT mostDetailedMip = reqMostDetailedMip < nativeMips ? reqMostDetailedMip : 0u;
    const UINT remainingMips = nativeMips - mostDetailedMip;
    const UINT mipLevels = (reqMipLevels == UINT(-1) || reqMipLevels == 0u || reqMipLevels > remainingMips)
        ? remainingMips
        : reqMipLevels;
    const UINT planeSlice = StencilPlaneSlice(fmt);

    // Normalize view dimension against native sample count & array capacity.
    D3D12_SRV_DIMENSION dim = reqDim;
    const bool isMsaa = nativeDesc.SampleDesc.Count > 1u;
    if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        dim = (reqDim == D3D12_SRV_DIMENSION_TEXTURE1DARRAY)
            ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY
            : D3D12_SRV_DIMENSION_TEXTURE1D;
    } else if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        dim = D3D12_SRV_DIMENSION_TEXTURE3D;
    } else {
        if (isMsaa) {
            dim = (reqDim == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY || reqDim == D3D12_SRV_DIMENSION_TEXTURE2DARRAY)
                ? D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY
                : D3D12_SRV_DIMENSION_TEXTURE2DMS;
        } else {
            if (reqDim == D3D12_SRV_DIMENSION_TEXTURE2DMS) {
                dim = D3D12_SRV_DIMENSION_TEXTURE2D;
            } else if (reqDim == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) {
                dim = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            } else if ((reqDim == D3D12_SRV_DIMENSION_TEXTURECUBE ||
                        reqDim == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) &&
                       (nativeArray < 6u || nativeDesc.Width != nativeDesc.Height)) {
                dim = (nativeArray > 1u) ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
            }
        }
    }

    outDesc.ViewDimension = dim;
    switch (dim) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
        outDesc.Texture1D.MostDetailedMip = mostDetailedMip;
        outDesc.Texture1D.MipLevels = mipLevels;
        outDesc.Texture1D.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x18)) : 0.0f;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
        const UINT firstSlice = reqField18 < nativeArray ? reqField18 : 0u;
        const UINT maxSlices = nativeArray - firstSlice;
        const UINT arraySize = (reqField1C == 0u || reqField1C > maxSlices) ? maxSlices : reqField1C;
        outDesc.Texture1DArray.MostDetailedMip = mostDetailedMip;
        outDesc.Texture1DArray.MipLevels = mipLevels;
        outDesc.Texture1DArray.FirstArraySlice = firstSlice;
        outDesc.Texture1DArray.ArraySize = arraySize;
        outDesc.Texture1DArray.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x20)) : 0.0f;
        break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2D:
        outDesc.Texture2D.MostDetailedMip = mostDetailedMip;
        outDesc.Texture2D.MipLevels = mipLevels;
        outDesc.Texture2D.PlaneSlice = planeSlice;
        outDesc.Texture2D.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x1C)) : 0.0f;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
        const UINT firstSlice = reqField18 < nativeArray ? reqField18 : 0u;
        const UINT maxSlices = nativeArray - firstSlice;
        const UINT arraySize = (reqField1C == 0u || reqField1C > maxSlices) ? maxSlices : reqField1C;
        outDesc.Texture2DArray.MostDetailedMip = mostDetailedMip;
        outDesc.Texture2DArray.MipLevels = mipLevels;
        outDesc.Texture2DArray.FirstArraySlice = firstSlice;
        outDesc.Texture2DArray.ArraySize = arraySize;
        outDesc.Texture2DArray.PlaneSlice = planeSlice;
        outDesc.Texture2DArray.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x24)) : 0.0f;
        break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DMS:
        outDesc.Texture2DMS.UnusedField_NothingToDefine = 0u;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: {
        const UINT firstSlice = reqMostDetailedMip < nativeArray ? reqMostDetailedMip : 0u;
        const UINT maxSlices = nativeArray - firstSlice;
        const UINT arraySize = (reqMipLevels == 0u || reqMipLevels > maxSlices) ? maxSlices : reqMipLevels;
        outDesc.Texture2DMSArray.FirstArraySlice = firstSlice;
        outDesc.Texture2DMSArray.ArraySize = arraySize;
        break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE3D:
        outDesc.Texture3D.MostDetailedMip = mostDetailedMip;
        outDesc.Texture3D.MipLevels = mipLevels;
        outDesc.Texture3D.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x18)) : 0.0f;
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
        outDesc.TextureCube.MostDetailedMip = mostDetailedMip;
        outDesc.TextureCube.MipLevels = mipLevels;
        outDesc.TextureCube.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x18)) : 0.0f;
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
        const UINT firstFace = (reqField18 + 6u <= nativeArray) ? reqField18 : 0u;
        const UINT maxCubes = (nativeArray - firstFace) / 6u;
        const UINT numCubes = (reqField1C == 0u || reqField1C > maxCubes) ? (std::max)(1u, maxCubes) : reqField1C;
        outDesc.TextureCubeArray.MostDetailedMip = mostDetailedMip;
        outDesc.TextureCubeArray.MipLevels = mipLevels;
        outDesc.TextureCubeArray.First2DArrayFace = firstFace;
        outDesc.TextureCubeArray.NumCubes = numCubes;
        outDesc.TextureCubeArray.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x20)) : 0.0f;
        break;
    }
    default:
        break;
    }
}

CrossFormatAliasTwinRegistry& CrossFormatAliasTwinRegistry::Instance() noexcept
{
    static auto* s_inst = new CrossFormatAliasTwinRegistry();
    return *s_inst;
}

bool CrossFormatAliasTwinRegistry::IsTrackedTwin(const ID3D12Resource* res) const noexcept
{
    if (!MayBeTrackedTwin(res)) {
        return false;
    }
    AcquireSRWLockShared(&lock_);
    const bool found = (twinToEntry_.find(res) != twinToEntry_.end());
    ReleaseSRWLockShared(&lock_);
    return found;
}

bool CrossFormatAliasTwinRegistry::IsTrackedSource(const ID3D12Resource* res) const noexcept
{
    if (!MayBeTrackedSource(res)) {
        return false;
    }
    AcquireSRWLockShared(&lock_);
    const auto it = sourceToTwins_.find(res);
    const bool found = (it != sourceToTwins_.end() && !it->second.empty());
    ReleaseSRWLockShared(&lock_);
    return found;
}

CrossFormatAliasTwinStats CrossFormatAliasTwinRegistry::GetStats() const noexcept
{
    CrossFormatAliasTwinStats s{};
    s.created = aliasTwinCreated_.load(std::memory_order_relaxed);
    s.copied = aliasTwinCopied_.load(std::memory_order_relaxed);
    s.skippedClean = aliasTwinSkippedClean_.load(std::memory_order_relaxed);
    AcquireSRWLockShared(&lock_);
    s.pairSampleCount = pairSampleCount_;
    for (UINT32 i = 0u; i < pairSampleCount_ && i < s.pairSamples.size(); ++i) {
        s.pairSamples[i] = pairSamples_[i];
    }
    ReleaseSRWLockShared(&lock_);
    return s;
}

bool CrossFormatAliasTwinRegistry::GetOrCreateTwin(
    ID3D12Device* device,
    ID3D12Resource* srcNative,
    const D3D12_RESOURCE_DESC& srcDesc,
    DXGI_FORMAT desiredFmt,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outTwin,
    D3D12_RESOURCE_DESC& outTwinDesc) noexcept
{
    outTwin.Reset();
    outTwinDesc = {};
    if (!device || !srcNative || desiredFmt == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
        srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        return false;
    }
    if (srcDesc.SampleDesc.Count > 1u || srcDesc.Width == 0ull || srcDesc.Height == 0u) {
        return false;
    }
    const TwinKey key{device, srcNative, desiredFmt};
    {
        AcquireSRWLockShared(&lock_);
        const auto it = twins_.find(key);
        if (it != twins_.end() && it->second &&
            DescMatchesGeometry(it->second->srcDesc, srcDesc)) {
            it->second->lastUsedSeq.store(
                useSeq_.fetch_add(1ull, std::memory_order_relaxed) + 1ull,
                std::memory_order_relaxed);
            outTwin = it->second->twinResource;
            outTwinDesc = it->second->twinDesc;
            ReleaseSRWLockShared(&lock_);
            return outTwin != nullptr;
        }
        ReleaseSRWLockShared(&lock_);
    }

    D3D12_HEAP_PROPERTIES srcHeap{};
    if (SUCCEEDED(srcNative->GetHeapProperties(&srcHeap, nullptr)) &&
        (srcHeap.Type == D3D12_HEAP_TYPE_UPLOAD || srcHeap.Type == D3D12_HEAP_TYPE_READBACK)) {
        return false;
    }

    // Prefer bit-exact unsigned integer footprint formats for typeless sources
    // (e.g. R32_TYPELESS -> R32_UINT instead of R32_FLOAT) so packed R9G9B9E5
    // bit patterns whose upper bits resemble float sNaNs are copied verbatim.
    auto selectBitExactTypelessCopyFmt = [](DXGI_FORMAT fmt) noexcept -> DXGI_FORMAT {
        switch (fmt) {
        case DXGI_FORMAT_R32_TYPELESS:            return DXGI_FORMAT_R32_UINT;
        case DXGI_FORMAT_R32G32_TYPELESS:         return DXGI_FORMAT_R32G32_UINT;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:   return DXGI_FORMAT_R32G32B32A32_UINT;
        case DXGI_FORMAT_R16_TYPELESS:            return DXGI_FORMAT_R16_UINT;
        case DXGI_FORMAT_R16G16_TYPELESS:         return DXGI_FORMAT_R16G16_UINT;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:   return DXGI_FORMAT_R16G16B16A16_UINT;
        case DXGI_FORMAT_R8_TYPELESS:             return DXGI_FORMAT_R8_UINT;
        case DXGI_FORMAT_R8G8_TYPELESS:           return DXGI_FORMAT_R8G8_UINT;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:       return DXGI_FORMAT_R8G8B8A8_UINT;
        default:                                  return DefaultTypedSrvForTypeless(fmt);
        }
    };
    const DXGI_FORMAT srcCopyFmt = IsTypelessFormat(srcDesc.Format)
        ? selectBitExactTypelessCopyFmt(srcDesc.Format)
        : srcDesc.Format;
    if (srcCopyFmt == DXGI_FORMAT_UNKNOWN || IsTypelessFormat(srcCopyFmt) ||
        IsTypelessFormat(desiredFmt)) {
        return false;
    }
    const UINT mipLevels = srcDesc.MipLevels ? static_cast<UINT>(srcDesc.MipLevels) : 1u;
    const UINT depthOrArray = srcDesc.DepthOrArraySize ? static_cast<UINT>(srcDesc.DepthOrArraySize) : 1u;
    const UINT totalSubresources = (srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? mipLevels
        : (mipLevels * depthOrArray);
    if (totalSubresources == 0u || totalSubresources > kMaxSubresources) {
        return false;
    }

    D3D12_RESOURCE_DESC twinDesc = srcDesc;
    twinDesc.Alignment = 0ull;
    twinDesc.Format = desiredFmt;
    twinDesc.SampleDesc = {1u, 0u};
    twinDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    twinDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

    D3D12_RESOURCE_DESC srcCopyDesc = srcDesc;
    srcCopyDesc.Alignment = 0ull;
    srcCopyDesc.Format = srcCopyFmt;
    srcCopyDesc.SampleDesc = {1u, 0u};
    srcCopyDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    srcCopyDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> srcFootprints;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
    try {
        srcFootprints.resize(totalSubresources);
        footprints.resize(totalSubresources);
    } catch (...) {
        return false;
    }
    UINT64 srcTotalBytes = 0ull;
    UINT64 totalBytes = 0ull;
    device->GetCopyableFootprints(
        &srcCopyDesc, 0u, totalSubresources, 0ull, srcFootprints.data(), nullptr, nullptr, &srcTotalBytes);
    device->GetCopyableFootprints(
        &twinDesc, 0u, totalSubresources, 0ull, footprints.data(), nullptr, nullptr, &totalBytes);
    if (totalBytes == 0ull || totalBytes == UINT64_MAX || totalBytes > kMaxStagingBytes ||
        srcTotalBytes != totalBytes) {
        return false;
    }
    for (UINT sub = 0u; sub < totalSubresources; ++sub) {
        const auto& a = srcFootprints[sub];
        const auto& b = footprints[sub];
        if (a.Offset != b.Offset ||
            a.Footprint.Width != b.Footprint.Width ||
            a.Footprint.Height != b.Footprint.Height ||
            a.Footprint.Depth != b.Footprint.Depth ||
            a.Footprint.RowPitch != b.Footprint.RowPitch) {
            return false;
        }
    }
    const D3D12_HEAP_PROPERTIES defaultHeap{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    Microsoft::WRL::ComPtr<ID3D12Resource> createdTwin;
    if (FAILED(device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &twinDesc,
            D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(createdTwin.GetAddressOf()))) ||
        !createdTwin) {
        return false;
    }

    std::shared_ptr<TwinEntry> entry;
    try {
        entry = std::make_shared<TwinEntry>();
        entry->device = device;
        entry->sourceNative = srcNative;
        entry->twinResource = createdTwin;
        entry->srcDesc = srcDesc;
        entry->twinDesc = createdTwin->GetDesc();
        entry->srcCopyFmt = srcCopyFmt;
        entry->dstCopyFmt = desiredFmt;
        entry->totalSubresources = totalSubresources;
        entry->totalStagingBytes = totalBytes;
        entry->footprints = std::move(footprints);
        entry->lastUsedSeq.store(
            useSeq_.fetch_add(1ull, std::memory_order_relaxed) + 1ull,
            std::memory_order_relaxed);
    } catch (...) {
        return false;
    }

    std::shared_ptr<TwinEntry> evicted;
    AcquireSRWLockExclusive(&lock_);
    const auto it = twins_.find(key);
    if (it != twins_.end() && it->second &&
        DescMatchesGeometry(it->second->srcDesc, srcDesc)) {
        outTwin = it->second->twinResource;
        outTwinDesc = it->second->twinDesc;
        ReleaseSRWLockExclusive(&lock_);
        return outTwin != nullptr;
    }
    bool insertedTwin = false;
    bool insertedList = false;
    bool insertedSource = false;
    bool insertedTwinMap = false;
    try {
        if (it != twins_.end()) {
            evicted = std::move(it->second);
            RemoveEntryFromIndicesLocked(evicted.get());
            twins_.erase(it);
        } else if (twins_.size() >= kMaxTwins) {
            evicted = EvictOldestLocked();
        }
        twins_.emplace(key, entry);
        insertedTwin = true;
        twinList_.push_back(entry);
        insertedList = true;
        sourceToTwins_[srcNative].push_back(entry.get());
        insertedSource = true;
        twinToEntry_.emplace(entry->twinResource.Get(), entry);
        insertedTwinMap = true;
        RebuildBloomMasksLocked();
        activeTwinCount_.store(static_cast<UINT32>(twinList_.size()), std::memory_order_release);
        creationEpoch_.fetch_add(1ull, std::memory_order_release);
        aliasTwinCreated_.fetch_add(1ull, std::memory_order_relaxed);
        const UINT32 sf = static_cast<UINT32>(srcCopyFmt);
        const UINT32 df = static_cast<UINT32>(desiredFmt);
        const UINT32 sw = static_cast<UINT32>((std::min)(srcDesc.Width, UINT64{UINT32_MAX}));
        const UINT32 sh = srcDesc.Height;
        bool recordedPair = false;
        for (UINT32 pi = 0u; pi < pairSampleCount_; ++pi) {
            if (pairSamples_[pi].srcFmt == sf && pairSamples_[pi].dstFmt == df &&
                pairSamples_[pi].width == sw && pairSamples_[pi].height == sh) {
                ++pairSamples_[pi].count;
                recordedPair = true;
                break;
            }
        }
        if (!recordedPair && pairSampleCount_ < pairSamples_.size()) {
            pairSamples_[pairSampleCount_++] =
                CrossFormatAliasTwinPairSample{sf, df, sw, sh, 1u};
        }
        outTwin = entry->twinResource;
        outTwinDesc = entry->twinDesc;
    } catch (...) {
        if (insertedTwinMap) {
            twinToEntry_.erase(entry->twinResource.Get());
        }
        if (insertedSource) {
            auto sIt = sourceToTwins_.find(srcNative);
            if (sIt != sourceToTwins_.end()) {
                auto& vec = sIt->second;
                vec.erase(std::remove(vec.begin(), vec.end(), entry.get()), vec.end());
                if (vec.empty()) {
                    sourceToTwins_.erase(sIt);
                }
            }
        }
        if (insertedList && !twinList_.empty() && twinList_.back().get() == entry.get()) {
            twinList_.pop_back();
        }
        if (insertedTwin) {
            twins_.erase(key);
        }
        RebuildBloomMasksLocked();
        activeTwinCount_.store(static_cast<UINT32>(twinList_.size()), std::memory_order_release);
        creationEpoch_.fetch_add(1ull, std::memory_order_release);
        ReleaseSRWLockExclusive(&lock_);
        return false;
    }
    ReleaseSRWLockExclusive(&lock_);
    return outTwin != nullptr;
}

void CrossFormatAliasTwinRegistry::MarkSourceWritten(ID3D12Resource* srcNative) noexcept
{
    if (!MayBeTrackedSource(srcNative)) {
        return;
    }
    AcquireSRWLockShared(&lock_);
    const auto it = sourceToTwins_.find(srcNative);
    if (it != sourceToTwins_.end() && !it->second.empty()) {
        for (TwinEntry* e : it->second) {
            if (e) {
                e->writeEpoch.fetch_add(1ull, std::memory_order_release);
            }
        }
        writeEpoch_.fetch_add(1ull, std::memory_order_release);
    }
    ReleaseSRWLockShared(&lock_);
}

void CrossFormatAliasTwinRegistry::MarkAllActiveSourcesWritten() noexcept
{
    if (activeTwinCount_.load(std::memory_order_relaxed) == 0u) {
        return;
    }
    AcquireSRWLockShared(&lock_);
    if (!twinList_.empty()) {
        for (const auto& entry : twinList_) {
            if (entry) {
                entry->writeEpoch.fetch_add(1ull, std::memory_order_release);
            }
        }
        writeEpoch_.fetch_add(1ull, std::memory_order_release);
    }
    ReleaseSRWLockShared(&lock_);
}

void CrossFormatAliasTwinRegistry::OnCommandListClosing(
    ID3D12GraphicsCommandList* desktopList, UINT64 recGen) noexcept
{
    if (!desktopList || openListCount_.load(std::memory_order_acquire) == 0u) {
        return;
    }
    auto& shard = listShards_[ListShardIndex(desktopList)];
    if (shard.count.load(std::memory_order_acquire) == 0u) {
        return;
    }
    std::vector<SyncedTwinRecord> releasedSynced;
    {
        SrwExclusiveGuard shardGuard(shard.lock);
        for (size_t i = 0u; i < shard.lists.size(); ++i) {
            if (shard.lists[i].list == desktopList && shard.lists[i].recGen == recGen) {
                releasedSynced = std::move(shard.lists[i].synced);
                if (i + 1u < shard.lists.size()) {
                    shard.lists[i] = std::move(shard.lists.back());
                }
                shard.lists.pop_back();
                shard.count.store(static_cast<UINT32>(shard.lists.size()), std::memory_order_release);
                openListCount_.fetch_sub(1u, std::memory_order_relaxed);
                break;
            }
        }
    }
}

UINT CrossFormatAliasTwinRegistry::SyncBoundTwins(
    ID3D12Device* expectedDevice,
    ID3D12GraphicsCommandList* desktopList,
    UINT64 recGen,
    ID3D12Resource* const* boundTwinResources,
    UINT boundTwinCount,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* outTransferResources,
    ID3D12Resource* const* excludedResources,
    UINT excludedCount,
    StateLookupFn stateLookupFn,
    void* stateLookupCtx,
    RetainExtraFn retainExtraFn,
    void* retainExtraCtx) noexcept
{
    if (!desktopList || !boundTwinResources || boundTwinCount == 0u ||
        activeTwinCount_.load(std::memory_order_relaxed) == 0u) {
        return 0u;
    }
    const D3D12_COMMAND_LIST_TYPE listType = desktopList->GetType();
    if (listType == D3D12_COMMAND_LIST_TYPE_COPY) {
        return 0u;
    }
    const bool isComputeQueue = (listType == D3D12_COMMAND_LIST_TYPE_COMPUTE);
    constexpr size_t kMaxSyncBatch = 64u;
    std::array<ID3D12Resource*, kMaxSyncBatch> uniqueTwins{};
    UINT uniqueCount = 0u;
    for (UINT i = 0u; i < boundTwinCount; ++i) {
        ID3D12Resource* const cand = boundTwinResources[i];
        if (!MayBeTrackedTwin(cand)) {
            continue;
        }
        bool dup = false;
        for (UINT u = 0u; u < uniqueCount; ++u) {
            if (uniqueTwins[u] == cand) {
                dup = true;
                break;
            }
        }
        if (!dup && uniqueCount < uniqueTwins.size()) {
            uniqueTwins[uniqueCount++] = cand;
        }
    }
    if (uniqueCount == 0u) {
        return 0u;
    }

    // For Compute dispatches (stateLookupFn == nullptr), excludedResources lists
    // UAVs bound to the upcoming dispatch. Self-aliased compute passes (e.g.
    // reading mip k via R9G9B9E5 SRV while writing mip k+1 via R32_UINT UAV)
    // MUST still copy srcRes -> twinRes BEFORE Dispatch() and restore srcRes to
    // COMMON; srcRes and twinRes are distinct D3D12 resources. Only exclude
    // active Graphics RTV/DSV targets (stateLookupFn != nullptr).
    const bool applySourceExclusion =
        (stateLookupFn != nullptr && excludedResources != nullptr && excludedCount > 0u);
    const auto isExcludedSource = [&](ID3D12Resource* srcPtr) noexcept -> bool {
        if (!applySourceExclusion) {
            return false;
        }
        for (UINT xi = 0u; xi < excludedCount; ++xi) {
            if (excludedResources[xi] == srcPtr) {
                return true;
            }
        }
        return false;
    };

    const size_t shardIdx = ListShardIndex(desktopList);
    auto& shard = listShards_[shardIdx];
    uint64_t resolvedMask = 0ull;
    UINT64 skippedCleanLocal = 0ull;

    // Fast path: check this open command list's synced twins under only its
    // 1-of-64 shard shared lock (no global lock_, no hash maps, no shared_ptr
    // refcount churn, and no COM calls on clean-skip hits).
    if (shard.count.load(std::memory_order_acquire) != 0u) {
        SrwSharedGuard shardGuard(shard.lock);
        for (const auto& openList : shard.lists) {
            if (openList.list != desktopList || openList.recGen != recGen) {
                continue;
            }
            for (UINT ui = 0u; ui < uniqueCount; ++ui) {
                ID3D12Resource* const cand = uniqueTwins[ui];
                for (const auto& rec : openList.synced) {
                    if (rec.twinKey != cand || !rec.entry ||
                        rec.entry->evicted.load(std::memory_order_acquire)) {
                        continue;
                    }
                    if (isExcludedSource(rec.entry->sourceNative.Get())) {
                        resolvedMask |= (1ull << ui);
                    } else if ((!expectedDevice || rec.entry->device == expectedDevice) &&
                               rec.entry->writeEpoch.load(std::memory_order_acquire) <= rec.syncedEpoch) {
                        resolvedMask |= (1ull << ui);
                        ++skippedCleanLocal;
                    }
                    break;
                }
            }
            break;
        }
    }
    const uint64_t allMask = (uniqueCount == kMaxSyncBatch) ? UINT64_MAX : ((1ull << uniqueCount) - 1ull);
    if (resolvedMask == allMask) {
        if (skippedCleanLocal > 0ull) {
            aliasTwinSkippedClean_.fetch_add(skippedCleanLocal, std::memory_order_relaxed);
        }
        return 0u;
    }

    Microsoft::WRL::ComPtr<ID3D12Device> devHold;
    ID3D12Device* dev = expectedDevice;
    if (!dev && SUCCEEDED(desktopList->GetDevice(IID_PPV_ARGS(devHold.GetAddressOf())))) {
        dev = devHold.Get();
    }
    if (!dev) {
        if (skippedCleanLocal > 0ull) {
            aliasTwinSkippedClean_.fetch_add(skippedCleanLocal, std::memory_order_relaxed);
        }
        return 0u;
    }

    struct PendingCopy {
        std::shared_ptr<TwinEntry> entry;
        UINT64 targetWriteEpoch = 0ull;
    };
    std::array<PendingCopy, kMaxSyncBatch> pending{};
    UINT pendingCount = 0u;

    AcquireSRWLockShared(&lock_);
    for (UINT ui = 0u; ui < uniqueCount; ++ui) {
        if ((resolvedMask & (1ull << ui)) != 0ull) {
            continue;
        }
        const auto mapIt = twinToEntry_.find(uniqueTwins[ui]);
        if (mapIt == twinToEntry_.end() || !mapIt->second) {
            continue;
        }
        const std::shared_ptr<TwinEntry>& ownedEntry = mapIt->second;
        TwinEntry* const rawEntry = ownedEntry.get();
        if (rawEntry->device != dev || !rawEntry->sourceNative || !rawEntry->twinResource) {
            continue;
        }
        if (isComputeQueue &&
            ((rawEntry->srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
             rawEntry->srcDesc.SampleDesc.Count > 1u)) {
            continue;
        }
        if (isExcludedSource(rawEntry->sourceNative.Get())) {
            continue;
        }
        const UINT64 neededEpoch = rawEntry->writeEpoch.load(std::memory_order_acquire);
        if (pendingCount < pending.size()) {
            pending[pendingCount++] = PendingCopy{ownedEntry, neededEpoch};
        }
    }
    ReleaseSRWLockShared(&lock_);

    struct CommittedSync {
        ID3D12Resource* twinKey = nullptr;
        std::shared_ptr<TwinEntry> entry;
        UINT64 epoch = 0ull;
    };
    std::array<CommittedSync, kMaxSyncBatch> committed{};
    UINT copiedCount = 0u;
    for (UINT pi = 0u; pi < pendingCount; ++pi) {
        auto& item = pending[pi];
        TwinEntry* const e = item.entry.get();
        if (!e) {
            continue;
        }
        const UINT64 latestNeeded = e->writeEpoch.load(std::memory_order_acquire);
        const UINT64 targetEpoch = (latestNeeded > item.targetWriteEpoch)
            ? latestNeeded
            : item.targetWriteEpoch;

        // Use dedicated per-queue-type staging buffers so concurrent Direct and
        // Async Compute reads of the same alias twin never corrupt each other.
        auto& stagingReadyFlag = isComputeQueue ? e->stagingReadyCompute : e->stagingReadyDirect;
        auto& stagingBufRef = isComputeQueue ? e->stagingBufferCompute : e->stagingBufferDirect;
        if (!stagingReadyFlag.load(std::memory_order_acquire)) {
            SrwExclusiveGuard initGuard(e->stagingInitLock);
            if (!stagingBufRef) {
                const D3D12_HEAP_PROPERTIES defaultHeap{
                    D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                    D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                D3D12_RESOURCE_DESC bufDesc{};
                bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bufDesc.Alignment = 0ull;
                bufDesc.Width = e->totalStagingBytes;
                bufDesc.Height = 1u;
                bufDesc.DepthOrArraySize = 1u;
                bufDesc.MipLevels = 1u;
                bufDesc.Format = DXGI_FORMAT_UNKNOWN;
                bufDesc.SampleDesc = {1u, 0u};
                bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                bufDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
                Microsoft::WRL::ComPtr<ID3D12Resource> createdStaging;
                if (SUCCEEDED(dev->CreateCommittedResource(
                        &defaultHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                        D3D12_RESOURCE_STATE_COMMON, nullptr,
                        IID_PPV_ARGS(createdStaging.GetAddressOf()))) &&
                    createdStaging) {
                    stagingBufRef = std::move(createdStaging);
                    stagingReadyFlag.store(true, std::memory_order_release);
                }
            }
        }
        if (!stagingReadyFlag.load(std::memory_order_acquire)) {
            continue;
        }
        ID3D12Resource* const srcRes = e->sourceNative.Get();
        ID3D12Resource* const twinRes = e->twinResource.Get();
        ID3D12Resource* const stagingRes = stagingBufRef.Get();
        const D3D12_RESOURCE_STATES srcState = stateLookupFn
            ? stateLookupFn(stateLookupCtx, srcRes)
            : D3D12_RESOURCE_STATE_COMMON;
        if (outTransferResources) {
            if (!RetainTransferResourceUnique(*outTransferResources, e->sourceNative) ||
                !RetainTransferResourceUnique(*outTransferResources, e->twinResource) ||
                !RetainTransferResourceUnique(*outTransferResources, stagingBufRef)) {
                continue;
            }
        }
        if (retainExtraFn) {
            retainExtraFn(retainExtraCtx, srcRes);
            retainExtraFn(retainExtraCtx, twinRes);
            retainExtraFn(retainExtraCtx, stagingRes);
        }

        // Flush any prior in-flight compute/pixel UAV writes to srcRes before copying
        // when srcState is COMMON (implicit decay/promotion). When srcState is
        // UNORDERED_ACCESS, the transition to COPY_SOURCE below flushes UAV writes.
        if ((e->srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 &&
            srcState == D3D12_RESOURCE_STATE_COMMON) {
            D3D12_RESOURCE_BARRIER uavFlush{};
            uavFlush.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavFlush.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            uavFlush.UAV.pResource = srcRes;
            desktopList->ResourceBarrier(1u, &uavFlush);
        }
        D3D12_RESOURCE_BARRIER b1[2]{};
        UINT b1Count = 0u;
        if (srcState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
            b1[b1Count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b1[b1Count].Transition = {
                srcRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                srcState, D3D12_RESOURCE_STATE_COPY_SOURCE};
            ++b1Count;
        }
        b1[b1Count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b1[b1Count].Transition = {
            stagingRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        ++b1Count;
        desktopList->ResourceBarrier(b1Count, b1);

        const UINT safeSubs = static_cast<UINT>((std::min)(
            static_cast<size_t>(e->totalSubresources), e->footprints.size()));
        for (UINT sub = 0u; sub < safeSubs; ++sub) {
            D3D12_TEXTURE_COPY_LOCATION srcLoc{};
            srcLoc.pResource = srcRes;
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            srcLoc.SubresourceIndex = sub;

            D3D12_TEXTURE_COPY_LOCATION dstLoc{};
            dstLoc.pResource = stagingRes;
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dstLoc.PlacedFootprint = e->footprints[sub];
            dstLoc.PlacedFootprint.Footprint.Format = e->srcCopyFmt;

            desktopList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
        }

        D3D12_RESOURCE_BARRIER b2[3]{};
        UINT b2Count = 0u;
        b2[b2Count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b2[b2Count].Transition = {
            stagingRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
        ++b2Count;
        if (srcState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
            b2[b2Count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b2[b2Count].Transition = {
                srcRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COPY_SOURCE, srcState};
            ++b2Count;
        }
        b2[b2Count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b2[b2Count].Transition = {
            twinRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        ++b2Count;
        desktopList->ResourceBarrier(b2Count, b2);

        for (UINT sub = 0u; sub < safeSubs; ++sub) {
            D3D12_TEXTURE_COPY_LOCATION srcLoc{};
            srcLoc.pResource = stagingRes;
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcLoc.PlacedFootprint = e->footprints[sub];

            D3D12_TEXTURE_COPY_LOCATION dstLoc{};
            dstLoc.pResource = twinRes;
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dstLoc.SubresourceIndex = sub;

            desktopList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
        }

        D3D12_RESOURCE_BARRIER b3[2]{};
        b3[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        // Restore a common state across independently recorded lists. SRV reads
        // implicitly promote from COMMON and can use COMMON as their next StateBefore.
        b3[0].Transition = {
            twinRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
        b3[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b3[1].Transition = {
            stagingRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON};
        desktopList->ResourceBarrier(2u, b3);

        e->lastUsedSeq.store(
            useSeq_.fetch_add(1ull, std::memory_order_relaxed) + 1ull,
            std::memory_order_relaxed);
        committed[copiedCount] = CommittedSync{twinRes, std::move(item.entry), targetEpoch};
        ++copiedCount;
    }

    if (copiedCount > 0u) {
        std::vector<SyncedTwinRecord> releasedListSynced;
        std::array<std::shared_ptr<TwinEntry>, kMaxSyncBatch> releasedEntries{};
        UINT releasedEntryCount = 0u;
        const UINT64 touchSeq = listTouchSeq_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
        {
            SrwExclusiveGuard shardGuard(shard.lock);
            OpenListSyncState* targetState = nullptr;
            for (auto& openList : shard.lists) {
                if (openList.list == desktopList) {
                    targetState = &openList;
                    if (openList.recGen != recGen) {
                        releasedListSynced = std::move(openList.synced);
                        openList.synced.clear();
                        openList.recGen = recGen;
                    }
                    openList.lastTouchSeq = touchSeq;
                    break;
                }
            }
            if (!targetState) {
                if (shard.lists.size() >= kMaxListsPerShard) {
                    size_t victimIdx = 0u;
                    UINT64 oldestTouch = shard.lists[0].lastTouchSeq;
                    for (size_t i = 1u; i < shard.lists.size(); ++i) {
                        if (shard.lists[i].lastTouchSeq < oldestTouch) {
                            oldestTouch = shard.lists[i].lastTouchSeq;
                            victimIdx = i;
                        }
                    }
                    releasedListSynced = std::move(shard.lists[victimIdx].synced);
                    shard.lists[victimIdx] = OpenListSyncState{desktopList, recGen, touchSeq, {}};
                    targetState = &shard.lists[victimIdx];
                } else {
                    try {
                        shard.lists.push_back(OpenListSyncState{desktopList, recGen, touchSeq, {}});
                        targetState = &shard.lists.back();
                        shard.count.store(static_cast<UINT32>(shard.lists.size()), std::memory_order_release);
                        openListCount_.fetch_add(1u, std::memory_order_release);
                    } catch (...) {
                        targetState = nullptr;
                    }
                }
            }
            if (targetState) {
                for (UINT ci = 0u; ci < copiedCount; ++ci) {
                    bool updated = false;
                    for (auto& rec : targetState->synced) {
                        if (rec.twinKey == committed[ci].twinKey) {
                            if (rec.entry.get() != committed[ci].entry.get()) {
                                if (releasedEntryCount < releasedEntries.size()) {
                                    releasedEntries[releasedEntryCount++] = std::move(rec.entry);
                                }
                                rec.entry = std::move(committed[ci].entry);
                                rec.syncedEpoch = committed[ci].epoch;
                            } else if (committed[ci].epoch > rec.syncedEpoch) {
                                rec.syncedEpoch = committed[ci].epoch;
                            }
                            updated = true;
                            break;
                        }
                    }
                    if (!updated) {
                        try {
                            targetState->synced.push_back(SyncedTwinRecord{
                                committed[ci].twinKey, std::move(committed[ci].entry),
                                committed[ci].epoch});
                        } catch (...) {
                        }
                    }
                }
            }
        }
    }

    if (skippedCleanLocal > 0ull) {
        aliasTwinSkippedClean_.fetch_add(skippedCleanLocal, std::memory_order_relaxed);
    }
    if (copiedCount > 0u) {
        aliasTwinCopied_.fetch_add(copiedCount, std::memory_order_relaxed);
    }
    return copiedCount;
}

void CrossFormatAliasTwinRegistry::RemoveEntryFromIndicesLocked(TwinEntry* target) noexcept
{
    if (!target) {
        return;
    }
    target->evicted.store(true, std::memory_order_release);
    if (target->twinResource) {
        twinToEntry_.erase(target->twinResource.Get());
    }
    auto sIt = sourceToTwins_.find(target->sourceNative.Get());
    if (sIt != sourceToTwins_.end()) {
        auto& vec = sIt->second;
        vec.erase(std::remove(vec.begin(), vec.end(), target), vec.end());
        if (vec.empty()) {
            sourceToTwins_.erase(sIt);
        }
    }
    for (size_t i = 0u; i < twinList_.size(); ++i) {
        if (twinList_[i].get() == target) {
            twinList_[i] = std::move(twinList_.back());
            twinList_.pop_back();
            break;
        }
    }
}

void CrossFormatAliasTwinRegistry::RebuildBloomMasksLocked() noexcept
{
    uint64_t twinMask = 0ull;
    uint64_t srcMask = 0ull;
    for (const auto& e : twinList_) {
        if (!e) {
            continue;
        }
        if (e->twinResource) {
            twinMask |= PointerBloomBits(e->twinResource.Get());
        }
        if (e->sourceNative) {
            srcMask |= PointerBloomBits(e->sourceNative.Get());
        }
    }
    twinBloomMask_.store(twinMask, std::memory_order_release);
    sourceBloomMask_.store(srcMask, std::memory_order_release);
}

std::shared_ptr<CrossFormatAliasTwinRegistry::TwinEntry>
CrossFormatAliasTwinRegistry::EvictOldestLocked() noexcept
{
    if (twinList_.empty()) {
        return nullptr;
    }
    size_t oldestIdx = 0u;
    UINT64 oldestSeq = twinList_[0]->lastUsedSeq.load(std::memory_order_relaxed);
    for (size_t i = 1u; i < twinList_.size(); ++i) {
        const UINT64 s = twinList_[i]->lastUsedSeq.load(std::memory_order_relaxed);
        if (s < oldestSeq) {
            oldestSeq = s;
            oldestIdx = i;
        }
    }
    std::shared_ptr<TwinEntry> victim = twinList_[oldestIdx];
    if (victim) {
        const TwinKey k{victim->device, victim->sourceNative.Get(), victim->dstCopyFmt};
        RemoveEntryFromIndicesLocked(victim.get());
        twins_.erase(k);
    }
    return victim;
}

} // namespace pc_compat::srv_backing
