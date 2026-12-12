#pragma once

#include "scarlett_resource_proxy.h"

#include <array>
#include <limits>
#include <span>
#include <vector>

namespace pc_compat::native_transfer {

namespace detail {

struct CopyFormatInfo {
    uint8_t family = 0u;
    uint8_t elementBytes = 0u;
    uint8_t blockDim = 1u;
    bool isDepth = false;
};

inline constexpr CopyFormatInfo ClassifyCopyFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return {1u, 16u, 1u, false};
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
        return {2u, 12u, 1u, false};
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
        return {3u, 8u, 1u, false};
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
        return {4u, 8u, 1u, false};
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        return {5u, 8u, 1u, true};
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
        return {6u, 4u, 1u, false};
    case DXGI_FORMAT_R11G11B10_FLOAT:
        return {7u, 4u, 1u, false};
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
        return {8u, 4u, 1u, false};
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
        return {9u, 4u, 1u, false};
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
        return {10u, 4u, 1u, fmt == DXGI_FORMAT_D32_FLOAT};
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        return {11u, 4u, 1u, true};
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
        return {12u, 2u, 1u, false};
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
        return {13u, 2u, 1u, fmt == DXGI_FORMAT_D16_UNORM};
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
        return {14u, 1u, 1u, false};
    case DXGI_FORMAT_A8_UNORM:
        return {15u, 1u, 1u, false};
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        return {16u, 4u, 1u, false};
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
        return {17u, 8u, 4u, false};
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
        return {18u, 16u, 4u, false};
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
        return {19u, 16u, 4u, false};
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
        return {20u, 8u, 4u, false};
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
        return {21u, 16u, 4u, false};
    case DXGI_FORMAT_B5G6R5_UNORM:
        return {22u, 2u, 1u, false};
    case DXGI_FORMAT_B5G5R5A1_UNORM:
        return {23u, 2u, 1u, false};
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return {24u, 4u, 1u, false};
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return {25u, 4u, 1u, false};
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
        return {26u, 16u, 4u, false};
    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        return {27u, 16u, 4u, false};
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        return {28u, 2u, 1u, false};
    default:
        return {};
    }
}

inline constexpr bool AreTextureResourceCopyFormatsCompatible(
    DXGI_FORMAT dstFmt, DXGI_FORMAT srcFmt) noexcept
{
    if (dstFmt == srcFmt || dstFmt == DXGI_FORMAT_UNKNOWN || srcFmt == DXGI_FORMAT_UNKNOWN) {
        return true;
    }
    const CopyFormatInfo d = ClassifyCopyFormat(dstFmt);
    const CopyFormatInfo s = ClassifyCopyFormat(srcFmt);
    if (d.family == 0u || s.family == 0u) {
        return false;
    }
    return d.family == s.family;
}

inline constexpr bool AreTextureRegionCopyFormatsCompatible(
    DXGI_FORMAT dstFmt, DXGI_FORMAT srcFmt) noexcept
{
    if (AreTextureResourceCopyFormatsCompatible(dstFmt, srcFmt)) {
        return true;
    }
    const CopyFormatInfo d = ClassifyCopyFormat(dstFmt);
    const CopyFormatInfo s = ClassifyCopyFormat(srcFmt);
    if (d.family == 0u || s.family == 0u) {
        return false;
    }
    // D3D12 permits CopyTextureRegion between block-compressed and uncompressed
    // formats when their block/texel byte sizes match (8B: BC1/BC4, 16B: BC2/BC3/BC5/BC6H/BC7).
    if (!d.isDepth && !s.isDepth && d.blockDim != s.blockDim &&
        d.elementBytes != 0u && d.elementBytes == s.elementBytes) {
        return true;
    }
    return false;
}

inline constexpr bool UsesDepthStencilPlaneFootprint(
    D3D12_TEXTURE_COPY_TYPE dstType, DXGI_FORMAT dstFmt,
    D3D12_TEXTURE_COPY_TYPE srcType, DXGI_FORMAT srcFmt) noexcept
{
    DXGI_FORMAT textureFormat = DXGI_FORMAT_UNKNOWN;
    if (dstType == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT &&
        srcType == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
        textureFormat = srcFmt;
    } else if (srcType == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT &&
               dstType == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
        textureFormat = dstFmt;
    }
    return textureFormat == DXGI_FORMAT_D24_UNORM_S8_UINT ||
           textureFormat == DXGI_FORMAT_R24G8_TYPELESS ||
           textureFormat == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
           textureFormat == DXGI_FORMAT_R32G8X24_TYPELESS;
}

inline bool IsNv12WholePlaneReadback(
    const D3D12_TEXTURE_COPY_LOCATION& dest, const D3D12_RESOURCE_DESC& dstDesc,
    const D3D12_TEXTURE_COPY_LOCATION& source, const D3D12_RESOURCE_DESC& srcDesc,
    UINT x, UINT y, UINT z, const D3D12_BOX* sourceBox) noexcept
{
    return dest.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT &&
           dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
           source.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX &&
           srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
           srcDesc.Format == DXGI_FORMAT_NV12 && srcDesc.SampleDesc.Count == 1u &&
           (srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0 &&
           x == 0u && y == 0u && z == 0u && !sourceBox;
}

} // namespace detail

// Typed Desktop D3D12 commands. A caller must establish its own ABI before
// converting title arguments to these structures and supplying resource states.
class Recorder {
public:
    using PreSyncResourceFn = HRESULT(*)(ID3D12GraphicsCommandList* list,
                                         ID3D12Resource* rawTitleOrNativeResource,
                                         bool isSource,
                                         void* context);

    Recorder(ID3D12GraphicsCommandList& list,
             std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& retained,
             PreSyncResourceFn preSync = nullptr,
             void* preSyncContext = nullptr,
             ID3D12Device* knownDevice = nullptr) noexcept
        : list_(list),
          retained_(retained),
          preSync_(preSync),
          preSyncContext_(preSyncContext),
          knownDevice_(knownDevice)
    {
    }

    // Offsets must already refer to these exact desktop allocations.
    HRESULT CopyNativeBufferRegion(ID3D12Resource* dest, UINT64 destOffset, ID3D12Resource* source,
                                   UINT64 sourceOffset, UINT64 bytes)
    {
        if (!dest || !source || dest == source) {
            return E_INVALIDARG;
        }
        const auto d = dest->GetDesc();
        const auto s = source->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || s.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            destOffset > d.Width || sourceOffset > s.Width ||
            bytes > d.Width - destOffset || bytes > s.Width - sourceOffset) {
            return E_INVALIDARG;
        }
        if (bytes) {
            if (!SameDevicePair(dest, source)) return E_INVALIDARG;
            HRESULT hr = RetainPairUnchecked(dest, source);
            if (FAILED(hr)) return hr;
            hr = InvokePreSync(source, /*isSource=*/true);
            if (FAILED(hr)) return hr;
            list_.CopyBufferRegion(dest, destOffset, source, sourceOffset, bytes);
        }
        return S_OK;
    }

    // Only opt in after verifying the original endpoints are native and the destination heap is READBACK.
    HRESULT CopyTextureRegion(D3D12_TEXTURE_COPY_LOCATION dest, UINT x, UINT y, UINT z,
                              D3D12_TEXTURE_COPY_LOCATION source, const D3D12_BOX* sourceBox,
                              bool allowNativeNv12Readback = false)
    {
        ID3D12Resource* const rawSource = source.pResource;
        dest.pResource = ScarlettResource::Unwrap(dest.pResource);
        source.pResource = ScarlettResource::Unwrap(source.pResource);
        if (!dest.pResource || !source.pResource) {
            return E_INVALIDARG;
        }
        const auto dstDesc = dest.pResource->GetDesc();
        const auto srcDesc = source.pResource->GetDesc();
        if (!ValidCopyLocation(dest, dstDesc) || !ValidCopyLocation(source, srcDesc)) {
            return E_INVALIDARG;
        }
        if (dest.pResource == source.pResource &&
            (dest.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
             source.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX ||
             dest.SubresourceIndex == source.SubresourceIndex)) {
            return S_OK;
        }
        const bool dstPlaced = dest.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        const DXGI_FORMAT dstFmt = dstPlaced
            ? dest.PlacedFootprint.Footprint.Format
            : dstDesc.Format;
        const DXGI_FORMAT srcFmt = (source.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT)
            ? source.PlacedFootprint.Footprint.Format
            : srcDesc.Format;
        const bool nativeNv12Readback = allowNativeNv12Readback && knownDevice_ &&
            detail::IsNv12WholePlaneReadback(dest, dstDesc, source, srcDesc, x, y, z, sourceBox);
        const bool planeFootprint = nativeNv12Readback ||
            detail::UsesDepthStencilPlaneFootprint(dest.Type, dstFmt, source.Type, srcFmt);
        if (!planeFootprint && !detail::AreTextureRegionCopyFormatsCompatible(dstFmt, srcFmt)) {
            return E_INVALIDARG;
        }
        if (!SameDevicePair(dest.pResource, source.pResource)) return E_INVALIDARG;
        if (planeFootprint) {
            // Both selected-plane paths require a whole subresource.
            if (x || y || z || sourceBox) return E_INVALIDARG;
            const auto& texture = dstPlaced ? source : dest;
            const auto& textureDesc = dstPlaced ? srcDesc : dstDesc;
            const auto& buffer = dstPlaced ? dest : source;
            const auto& bufferDesc = dstPlaced ? dstDesc : srcDesc;
            if (!ValidSelectedPlaneFootprint(texture, textureDesc, buffer.PlacedFootprint, bufferDesc.Width)) {
                return E_INVALIDARG;
            }
        }
        HRESULT hr = InvokePreSync(rawSource, /*isSource=*/true);
        if (FAILED(hr)) return hr;
        hr = RetainPairUnchecked(dest.pResource, source.pResource);
        if (FAILED(hr)) return hr;
        list_.CopyTextureRegion(&dest, x, y, z, &source, sourceBox);
        return S_OK;
    }

    HRESULT CopyResource(ID3D12Resource* dest, ID3D12Resource* source)
    {
        ID3D12Resource* const rawSource = source;
        dest = ScarlettResource::Unwrap(dest);
        source = ScarlettResource::Unwrap(source);
        if (!dest || !source) {
            return E_INVALIDARG;
        }
        if (dest == source) {
            return S_OK;
        }
        const auto dDesc = dest->GetDesc();
        const auto sDesc = source->GetDesc();
        if (dDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
            sDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
            !detail::AreTextureResourceCopyFormatsCompatible(dDesc.Format, sDesc.Format)) {
            return E_INVALIDARG;
        }
        if (!SameDevicePair(dest, source)) return E_INVALIDARG;
        HRESULT hr = InvokePreSync(rawSource, /*isSource=*/true);
        if (FAILED(hr)) return hr;
        hr = RetainPairUnchecked(dest, source);
        if (FAILED(hr)) return hr;
        list_.CopyResource(dest, source);
        return S_OK;
    }

    HRESULT ResolveSubresource(ID3D12Resource* dest, UINT destSubresource, ID3D12Resource* source,
                               UINT sourceSubresource, DXGI_FORMAT format)
    {
        ID3D12Resource* const rawSource = source;
        dest = ScarlettResource::Unwrap(dest);
        source = ScarlettResource::Unwrap(source);
        if (!dest || !source || dest == source || format == DXGI_FORMAT_UNKNOWN ||
            list_.GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
            dest->GetDesc().SampleDesc.Count != 1u || source->GetDesc().SampleDesc.Count <= 1u) {
            return E_INVALIDARG;
        }
        if (!SameDevicePair(dest, source)) return E_INVALIDARG;
        HRESULT hr = InvokePreSync(rawSource, /*isSource=*/true);
        if (FAILED(hr)) return hr;
        hr = RetainPairUnchecked(dest, source);
        if (FAILED(hr)) return hr;
        list_.ResolveSubresource(dest, destSubresource, source, sourceSubresource, format);
        return S_OK;
    }

    HRESULT ResourceBarrier(std::span<const D3D12_RESOURCE_BARRIER> barriers,
                            ID3D12Device* knownDevice = nullptr)
    {
        if (barriers.empty()) return S_OK;
        if (barriers.size() > (std::numeric_limits<UINT>::max)()) return E_INVALIDARG;

        const size_t before = retained_.size();
        const auto rollback = [&](HRESULT hr) {
            retained_.resize(before);
            return hr;
        };

        constexpr size_t kStackBarrierCap = 16u;
        std::array<D3D12_RESOURCE_BARRIER, kStackBarrierCap> stackTranslated{};
        std::vector<D3D12_RESOURCE_BARRIER> heapTranslated;
        D3D12_RESOURCE_BARRIER* outBuf = stackTranslated.data();
        if (barriers.size() > kStackBarrierCap) {
            try {
                heapTranslated.resize(barriers.size());
            } catch (const std::bad_alloc&) {
                return E_OUTOFMEMORY;
            }
            outBuf = heapTranslated.data();
        }
        size_t outCount = 0u;

        ID3D12Device* expectedDevice = knownDevice ? knownDevice : knownDevice_;
        const bool trustRecentRetainedDevice = (expectedDevice != nullptr);
        Microsoft::WRL::ComPtr<ID3D12Device> fetchedListDevice;
        Microsoft::WRL::ComPtr<IUnknown> expectedDeviceIdentity;

        for (const auto& inputBarrier : barriers) {
            D3D12_RESOURCE_BARRIER barrier = inputBarrier;
            const size_t beforeItem = retained_.size();
            HRESULT hr = E_INVALIDARG;
            BarrierResourceStatus status = BarrierResourceStatus::Error;
            switch (barrier.Type) {
            case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
                status = TranslateBarrierResource(barrier.Transition.pResource, false,
                                                  expectedDevice, fetchedListDevice, expectedDeviceIdentity,
                                                  trustRecentRetainedDevice, hr);
                break;
            case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
                status = TranslateBarrierResource(barrier.Aliasing.pResourceBefore, true,
                                                  expectedDevice, fetchedListDevice, expectedDeviceIdentity,
                                                  trustRecentRetainedDevice, hr);
                if (status == BarrierResourceStatus::Keep) {
                    status = TranslateBarrierResource(barrier.Aliasing.pResourceAfter, true,
                                                      expectedDevice, fetchedListDevice, expectedDeviceIdentity,
                                                      trustRecentRetainedDevice, hr);
                }
                break;
            case D3D12_RESOURCE_BARRIER_TYPE_UAV:
                status = TranslateBarrierResource(barrier.UAV.pResource, true,
                                                  expectedDevice, fetchedListDevice, expectedDeviceIdentity,
                                                  trustRecentRetainedDevice, hr);
                break;
            default:
                break;
            }
            if (status == BarrierResourceStatus::Error) {
                return rollback(hr);
            }
            if (status == BarrierResourceStatus::SkipLazy) {
                retained_.resize(beforeItem);
                continue;
            }
            outBuf[outCount++] = barrier;
        }
        if (outCount == 0u) {
            return S_OK;
        }
        list_.ResourceBarrier(static_cast<UINT>(outCount), outBuf);
        return S_OK;
    }

private:
    static constexpr size_t kMruWindow = 8u;

    bool ValidSelectedPlaneFootprint(const D3D12_TEXTURE_COPY_LOCATION& texture,
                                     const D3D12_RESOURCE_DESC& textureDesc,
                                     const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& placed,
                                     UINT64 bufferBytes) const
    {
        if (textureDesc.SampleDesc.Count != 1u) return false;
        Microsoft::WRL::ComPtr<ID3D12Device> fetchedDevice;
        ID3D12Device* device = knownDevice_;
        if (!device) {
            if (FAILED(texture.pResource->GetDevice(IID_PPV_ARGS(fetchedDevice.GetAddressOf())))) return false;
            device = fetchedDevice.Get();
        }
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT sdk{};
        UINT rows = 0u;
        UINT64 rowBytes = 0u;
        UINT64 totalBytes = UINT64_MAX;
        // The resource's combined format and shader view formats do not describe
        // the native bytes of either plane. Query the selected plane, mip and slice.
        device->GetCopyableFootprints(&textureDesc, texture.SubresourceIndex, 1u, 0ull,
                                      &sdk, &rows, &rowBytes, &totalBytes);
        const auto& fp = placed.Footprint;
        if (totalBytes == UINT64_MAX || !rows || !rowBytes || fp.Format != sdk.Footprint.Format ||
            fp.Width != sdk.Footprint.Width || fp.Height != sdk.Footprint.Height ||
            fp.Depth != 1u || sdk.Footprint.Depth != 1u || rowBytes > fp.RowPitch) {
            return false;
        }
        const UINT64 span = UINT64{rows - 1u} * fp.RowPitch + rowBytes;
        return placed.Offset <= bufferBytes && span <= bufferBytes - placed.Offset;
    }

    static bool ValidCopyLocation(const D3D12_TEXTURE_COPY_LOCATION& loc,
                                  const D3D12_RESOURCE_DESC& desc)
    {
        switch (loc.Type) {
        case D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX:
            return desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER;
        case D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT: {
            const auto& placed = loc.PlacedFootprint;
            const auto& footprint = placed.Footprint;
            return desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                   placed.Offset < desc.Width &&
                   placed.Offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT == 0 &&
                   footprint.Format != DXGI_FORMAT_UNKNOWN && footprint.Width && footprint.Height &&
                   footprint.Depth && footprint.RowPitch &&
                   footprint.RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0;
        }
        default:
            return false;
        }
    }

    static bool SameDevicePtr(ID3D12Device* expectedDevice,
                              Microsoft::WRL::ComPtr<IUnknown>& expectedIdentity,
                              ID3D12Resource* native) noexcept
    {
        Microsoft::WRL::ComPtr<ID3D12Device> owner;
        if (FAILED(native->GetDevice(IID_PPV_ARGS(owner.GetAddressOf())))) {
            return false;
        }
        if (owner.Get() == expectedDevice) {
            return true;
        }
        if (!expectedIdentity &&
            FAILED(expectedDevice->QueryInterface(IID_PPV_ARGS(expectedIdentity.GetAddressOf())))) {
            return false;
        }
        Microsoft::WRL::ComPtr<IUnknown> ownerIdentity;
        return SUCCEEDED(owner.As(&ownerIdentity)) && ownerIdentity.Get() == expectedIdentity.Get();
    }

    bool IsRecentlyRetained(ID3D12Resource* native) const noexcept
    {
        const size_t n = retained_.size();
        const size_t start = n > kMruWindow ? (n - kMruWindow) : 0u;
        for (size_t i = n; i > start; --i) {
            if (retained_[i - 1u].Get() == native) {
                return true;
            }
        }
        return false;
    }

    bool IsVerifiedResource(ID3D12Resource* native, ID3D12Device* expectedDevice) const noexcept
    {
        if (!native || !expectedDevice || verifiedDevice_ != expectedDevice) {
            return false;
        }
        for (ID3D12Resource* cached : verifiedResources_) {
            if (cached == native) {
                return true;
            }
        }
        return false;
    }

    void RecordVerifiedResource(ID3D12Resource* native, ID3D12Device* expectedDevice) noexcept
    {
        if (!native || !expectedDevice) {
            return;
        }
        if (verifiedDevice_ != expectedDevice) {
            verifiedResources_.fill(nullptr);
            verifiedCursor_ = 0u;
            verifiedDevice_ = expectedDevice;
        }
        verifiedResources_[verifiedCursor_] = native;
        verifiedCursor_ = (verifiedCursor_ + 1u) % kMruWindow;
    }

    bool SameDevicePair(ID3D12Resource* dest, ID3D12Resource* source)
    {
        Microsoft::WRL::ComPtr<ID3D12Device> fetchedDevice;
        ID3D12Device* expectedDevice = knownDevice_;
        if (!expectedDevice) {
            if (FAILED(list_.GetDevice(IID_PPV_ARGS(fetchedDevice.GetAddressOf())))) {
                return false;
            }
            expectedDevice = fetchedDevice.Get();
        }
        Microsoft::WRL::ComPtr<IUnknown> expectedIdentity;
        const bool trustRecent = (knownDevice_ != nullptr);
        if (!(trustRecent && IsRecentlyRetained(dest)) && !IsVerifiedResource(dest, expectedDevice)) {
            if (!SameDevicePtr(expectedDevice, expectedIdentity, dest)) {
                return false;
            }
            RecordVerifiedResource(dest, expectedDevice);
        }
        if (!(trustRecent && IsRecentlyRetained(source)) && !IsVerifiedResource(source, expectedDevice)) {
            if (!SameDevicePtr(expectedDevice, expectedIdentity, source)) {
                return false;
            }
            RecordVerifiedResource(source, expectedDevice);
        }
        return true;
    }

    HRESULT InvokePreSync(ID3D12Resource* rawResource, bool isSource)
    {
        if (!preSync_ || !rawResource) {
            return S_OK;
        }
        return preSync_(&list_, rawResource, isSource, preSyncContext_);
    }

    HRESULT RetainUnchecked(ID3D12Resource* native)
    {
        try {
            retained_.emplace_back(native);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }

    HRESULT RetainPairUnchecked(ID3D12Resource* dest, ID3D12Resource* source)
    {
        const size_t before = retained_.size();
        if (!IsRecentlyRetained(dest)) {
            const HRESULT hr = RetainUnchecked(dest);
            if (FAILED(hr)) return hr;
        }
        if (!IsRecentlyRetained(source)) {
            const HRESULT srcHr = RetainUnchecked(source);
            if (FAILED(srcHr)) {
                retained_.resize(before);
                return srcHr;
            }
        }
        return S_OK;
    }

    enum class BarrierResourceStatus : uint8_t {
        Keep,
        SkipLazy,
        Error,
    };

    BarrierResourceStatus TranslateBarrierResource(
        ID3D12Resource*& resource,
        bool allowNull,
        ID3D12Device*& expectedDevice,
        Microsoft::WRL::ComPtr<ID3D12Device>& fetchedListDevice,
        Microsoft::WRL::ComPtr<IUnknown>& expectedDeviceIdentity,
        bool trustRecentRetainedDevice,
        HRESULT& outHr)
    {
        outHr = S_OK;
        if (!resource) {
            if (allowNull) {
                return BarrierResourceStatus::Keep;
            }
            outHr = E_INVALIDARG;
            return BarrierResourceStatus::Error;
        }
        ID3D12Resource* const unwrapped = ScarlettResource::UnwrapIfMaterialized(resource);
        if (!unwrapped) {
            // Non-null lazy ScarlettResource that has not been materialized yet:
            // drop this barrier without forcing Desktop VRAM allocation.
            return BarrierResourceStatus::SkipLazy;
        }
        const bool alreadyRetained = IsRecentlyRetained(unwrapped);
        if (alreadyRetained && trustRecentRetainedDevice) {
            resource = unwrapped;
            return BarrierResourceStatus::Keep;
        }
        if (!IsVerifiedResource(unwrapped, expectedDevice)) {
            if (!expectedDevice) {
                if (FAILED(list_.GetDevice(IID_PPV_ARGS(fetchedListDevice.GetAddressOf())))) {
                    outHr = E_INVALIDARG;
                    return BarrierResourceStatus::Error;
                }
                expectedDevice = fetchedListDevice.Get();
            }
            if (!SameDevicePtr(expectedDevice, expectedDeviceIdentity, unwrapped)) {
                outHr = E_INVALIDARG;
                return BarrierResourceStatus::Error;
            }
            RecordVerifiedResource(unwrapped, expectedDevice);
        }
        if (!alreadyRetained) {
            outHr = RetainUnchecked(unwrapped);
            if (FAILED(outHr)) {
                return BarrierResourceStatus::Error;
            }
        }
        resource = unwrapped;
        return BarrierResourceStatus::Keep;
    }

    ID3D12GraphicsCommandList& list_;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& retained_;
    PreSyncResourceFn preSync_ = nullptr;
    void* preSyncContext_ = nullptr;
    ID3D12Device* knownDevice_ = nullptr;
    ID3D12Device* verifiedDevice_ = nullptr;
    std::array<ID3D12Resource*, kMruWindow> verifiedResources_{};
    size_t verifiedCursor_ = 0u;
};

} // namespace pc_compat::native_transfer
