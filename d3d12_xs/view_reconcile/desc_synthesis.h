#pragma once

#include "format_tables.h"

#include <type_traits>

namespace pc_compat {

namespace view_reconcile_detail {

inline UINT EffectiveResourceMipLevels(const D3D12_RESOURCE_DESC& resDesc) noexcept
{
    const UINT mips = scarlett_format_policy_detail::ComputeEffectiveMipLevels(resDesc);
    return mips ? mips : 1u;
}

// Zero means keep the authored descriptor. At a packed placed alias, an
// explicit all-mips SRV names the reader's remaining mips, not the writer's.
inline UINT BoundPackedAliasAllMipCount(const D3D12_RESOURCE_DESC& reader, UINT backingMips,
                                        const D3D12_SHADER_RESOURCE_VIEW_DESC& view) noexcept
{
    if (!backingMips || reader.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        !reader.Width || !reader.Height || !reader.DepthOrArraySize ||
        reader.SampleDesc.Count != 1u || reader.SampleDesc.Quality != 0u) {
        return 0u;
    }
    UINT firstMip;
    if (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
        view.Texture2DArray.PlaneSlice == 0u && view.Texture2DArray.MipLevels == UINT_MAX) {
        const auto& array = view.Texture2DArray;
        if (array.FirstArraySlice >= reader.DepthOrArraySize || !array.ArraySize ||
            array.ArraySize > reader.DepthOrArraySize - array.FirstArraySlice) {
            return 0u;
        }
        firstMip = array.MostDetailedMip;
    } else if (view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D && reader.DepthOrArraySize == 1u &&
               view.Texture2D.PlaneSlice == 0u && view.Texture2D.MipLevels == UINT_MAX) {
        firstMip = view.Texture2D.MostDetailedMip;
    } else {
        return 0u;
    }
    const UINT readerMips = EffectiveResourceMipLevels(reader);
    return firstMip < readerMips && readerMips < backingMips ? readerMips - firstMip : 0u;
}

inline UINT EffectiveResourceArrayOrDepth(const D3D12_RESOURCE_DESC& resDesc) noexcept
{
    return resDesc.DepthOrArraySize ? static_cast<UINT>(resDesc.DepthOrArraySize) : 1u;
}

inline UINT EffectiveMipDepth3D(UINT baseDepth, UINT mipSlice) noexcept
{
    const UINT safeBase = baseDepth ? baseDepth : 1u;
    if (mipSlice >= 32u) {
        return 1u;
    }
    const UINT scaled = safeBase >> mipSlice;
    return scaled ? scaled : 1u;
}

inline bool ClampMipSlice(UINT nativeMips, UINT& inOutMipSlice) noexcept
{
    const UINT safeMips = nativeMips ? nativeMips : 1u;
    if (inOutMipSlice >= safeMips) {
        inOutMipSlice = safeMips - 1u;
        return true;
    }
    return false;
}

inline bool ClampSrvMipRange(UINT nativeMips, UINT& inOutMostDetailedMip,
                             UINT& inOutMipLevels, float& inOutMinLodClamp) noexcept
{
    const UINT safeMips = nativeMips ? nativeMips : 1u;
    bool changed = false;
    if (inOutMostDetailedMip >= safeMips) {
        inOutMostDetailedMip = safeMips - 1u;
        changed = true;
    }
    const UINT remaining = safeMips - inOutMostDetailedMip;
    if (inOutMipLevels == 0u || (inOutMipLevels != UINT(-1) && inOutMipLevels > remaining)) {
        inOutMipLevels = remaining;
        changed = true;
    }
    const UINT effectiveViewMips = (inOutMipLevels == UINT(-1)) ? remaining : inOutMipLevels;
    const float maxLod = effectiveViewMips > 0u ? static_cast<float>(effectiveViewMips - 1u) : 0.0f;
    if (!std::isfinite(inOutMinLodClamp) || inOutMinLodClamp < 0.0f) {
        inOutMinLodClamp = 0.0f;
        changed = true;
    } else if (inOutMinLodClamp > maxLod) {
        inOutMinLodClamp = maxLod;
        changed = true;
    }
    return changed;
}

inline bool ClampArraySliceRange(UINT nativeArray, UINT& inOutFirstSlice, UINT& inOutArraySize) noexcept
{
    const UINT safeArray = nativeArray ? nativeArray : 1u;
    bool changed = false;
    if (inOutFirstSlice >= safeArray) {
        inOutFirstSlice = safeArray - 1u;
        changed = true;
    }
    const UINT remaining = safeArray - inOutFirstSlice;
    if (inOutArraySize == 0u || inOutArraySize == UINT(-1) || inOutArraySize > remaining) {
        inOutArraySize = remaining;
        changed = true;
    }
    return changed;
}

inline bool ClampTexture3DSliceRange(UINT nativeMips, UINT nativeDepth,
                                     UINT& inOutMipSlice, UINT& inOutFirstWSlice, UINT& inOutWSize) noexcept
{
    bool changed = ClampMipSlice(nativeMips, inOutMipSlice);
    const UINT mipDepth = EffectiveMipDepth3D(nativeDepth, inOutMipSlice);
    if (inOutFirstWSlice >= mipDepth) {
        inOutFirstWSlice = mipDepth - 1u;
        changed = true;
    }
    const UINT remaining = mipDepth - inOutFirstWSlice;
    if (inOutWSize == 0u || inOutWSize == UINT(-1) || inOutWSize > remaining) {
        inOutWSize = remaining;
        changed = true;
    }
    return changed;
}

inline bool ClampCubeArrayRange(UINT nativeArray, UINT& inOutFirstFace, UINT& inOutNumCubes) noexcept
{
    if (nativeArray < 6u) {
        return false;
    }
    bool changed = false;
    if (inOutFirstFace > nativeArray - 6u) {
        inOutFirstFace = nativeArray - 6u;
        changed = true;
    }
    const UINT maxCubes = (nativeArray - inOutFirstFace) / 6u;
    if (inOutNumCubes == 0u || inOutNumCubes == UINT(-1) || inOutNumCubes > maxCubes) {
        inOutNumCubes = maxCubes;
        changed = true;
    }
    return changed;
}

inline bool ClampBufferRange(UINT64 bufferBytes, UINT elemBytes,
                             UINT64& inOutFirstElement, UINT& inOutNumElements) noexcept
{
    if (elemBytes == 0u || bufferBytes == 0ull) {
        return false;
    }
    const UINT64 capacity = bufferBytes / static_cast<UINT64>(elemBytes);
    if (capacity == 0ull) {
        return false;
    }
    bool changed = false;
    if (inOutFirstElement >= capacity) {
        inOutFirstElement = 0ull;
        changed = true;
    }
    const UINT64 remaining = capacity - inOutFirstElement;
    const UINT maxCount = static_cast<UINT>(
        (std::min)(remaining, static_cast<UINT64>(UINT_MAX)));
    if (inOutNumElements == 0u || inOutNumElements > maxCount) {
        inOutNumElements = maxCount;
        changed = true;
    }
    return changed;
}

inline UINT MakeRawBufferNumElements(UINT64 spanBytes) noexcept
{
    const UINT64 rawDwords = spanBytes / 4ull;
    return (rawDwords <= static_cast<UINT64>(UINT_MAX))
        ? static_cast<UINT>(rawDwords)
        : UINT_MAX;
}

// Shared RAW/Structured/Typed buffer byte-range and 16-byte raw-start alignment calculation
// used by SRV and UAV structured-to-raw conversion, raw range queries, and raw-twin synthesis.
inline bool TryComputeRawBufferViewRange(
    DXGI_FORMAT format,
    UINT64 firstElement,
    UINT numElements,
    UINT structureByteStride,
    bool isRaw,
    bool allowTypedAndUnalignedSpan,
    UINT64& outStartBytes,
    UINT64& outSpanBytes,
    bool& outNeedsOffsetZeroShadow) noexcept
{
    outStartBytes = 0ull;
    outSpanBytes = 0ull;
    outNeedsOffsetZeroShadow = false;
    if (numElements == 0u) {
        return false;
    }
    UINT64 elemBytes = 0ull;
    if (isRaw) {
        elemBytes = 4ull;
    } else if (format == DXGI_FORMAT_UNKNOWN && structureByteStride != 0u) {
        elemBytes = static_cast<UINT64>(structureByteStride);
    } else if (allowTypedAndUnalignedSpan &&
               format != DXGI_FORMAT_UNKNOWN && structureByteStride == 0u) {
        elemBytes = static_cast<UINT64>(GetUncompressedDxgiFormatBytes(format));
    } else {
        return false;
    }
    if (elemBytes == 0ull || firstElement > UINT64_MAX / elemBytes ||
        static_cast<UINT64>(numElements) > UINT64_MAX / elemBytes) {
        return false;
    }
    const UINT64 startBytes = firstElement * elemBytes;
    const UINT64 spanBytes = static_cast<UINT64>(numElements) * elemBytes;
    // The products can each fit while the exclusive end wraps.
    if (spanBytes == 0ull || startBytes > UINT64_MAX - spanBytes) {
        return false;
    }
    UINT64 rawDwords = 0ull;
    if (allowTypedAndUnalignedSpan) {
        if (spanBytes > UINT64_MAX - 3ull) {
            return false;
        }
        rawDwords = (spanBytes + 3ull) / 4ull;
    } else {
        if ((spanBytes & 3ull) != 0ull) {
            return false;
        }
        rawDwords = spanBytes / 4ull;
    }
    if (rawDwords == 0ull || rawDwords > static_cast<UINT64>(UINT_MAX)) {
        return false;
    }
    outStartBytes = startBytes;
    outSpanBytes = spanBytes;
    outNeedsOffsetZeroShadow =
        ((startBytes & 15ull) != 0ull) ||
        (allowTypedAndUnalignedSpan && (spanBytes & 3ull) != 0ull);
    return true;
}

// Shared SRV/UAV raw-buffer view shells built on TryComputeRawBufferViewRange
// above. Per-type differences are confined to compile-time branches: the
// buffer dimension and RAW flag enums, SRV Shader4ComponentMapping, and UAV
// CounterOffsetInBytes validation/zeroing. Raw-twin construction omits UAV
// counters because D3D12 RAW UAVs forbid them.
template <typename DescT>
inline bool IsBufferDesc(const DescT& desc) noexcept
{
    constexpr bool uav = std::is_same_v<DescT, D3D12_UNORDERED_ACCESS_VIEW_DESC>;
    if constexpr (uav) {
        return desc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER;
    } else {
        return desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER;
    }
}

template <typename DescT>
inline constexpr UINT RawBufferFlagValue() noexcept
{
    if constexpr (std::is_same_v<DescT, D3D12_UNORDERED_ACCESS_VIEW_DESC>) {
        return static_cast<UINT>(D3D12_BUFFER_UAV_FLAG_RAW);
    } else {
        return static_cast<UINT>(D3D12_BUFFER_SRV_FLAG_RAW);
    }
}

template <typename DescT>
inline bool RawBufferViewRequiresShadow(const DescT& desc) noexcept
{
    return IsBufferDesc(desc) &&
        (static_cast<UINT>(desc.Buffer.Flags) & RawBufferFlagValue<DescT>()) != 0u &&
        (desc.Buffer.FirstElement & 3ull) != 0ull;
}

template <typename DescT>
inline bool TryConvertStructuredBufferDescToRaw(DescT& desc) noexcept
{
    constexpr bool uav = std::is_same_v<DescT, D3D12_UNORDERED_ACCESS_VIEW_DESC>;
    if (!IsBufferDesc(desc) ||
        (static_cast<UINT>(desc.Buffer.Flags) & RawBufferFlagValue<DescT>()) != 0u) {
        return false;
    }
    if constexpr (uav) {
        if (desc.Buffer.CounterOffsetInBytes != 0ull) {
            return false;
        }
    }
    UINT64 startBytes = 0ull;
    UINT64 spanBytes = 0ull;
    bool needsShadow = false;
    if (!TryComputeRawBufferViewRange(
            desc.Format, desc.Buffer.FirstElement, desc.Buffer.NumElements,
            desc.Buffer.StructureByteStride, /*isRaw=*/false, /*allowTypedAndUnalignedSpan=*/false,
            startBytes, spanBytes, needsShadow) ||
        needsShadow) {
        return false;
    }
    desc.Format = DXGI_FORMAT_R32_TYPELESS;
    desc.Buffer.FirstElement = startBytes / 4ull;
    desc.Buffer.NumElements = static_cast<UINT>(spanBytes / 4ull);
    desc.Buffer.StructureByteStride = 0u;
    if constexpr (uav) {
        desc.Buffer.CounterOffsetInBytes = 0ull;
        desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    } else {
        desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    }
    return true;
}

template <typename DescT>
inline bool TryComputeRawBufferDescRange(
    const DescT& desc,
    bool allowTypedAndUnalignedSpan,
    UINT64& outStartBytes,
    UINT64& outSpanBytes,
    bool& outNeedsOffsetZeroShadow) noexcept
{
    constexpr bool uav = std::is_same_v<DescT, D3D12_UNORDERED_ACCESS_VIEW_DESC>;
    bool invalid = !IsBufferDesc(desc);
    if constexpr (uav) {
        // The non-twin range keeps the no-counter precondition; the raw twin
        // (allowTypedAndUnalignedSpan) deliberately drops the counter.
        if (!allowTypedAndUnalignedSpan && desc.Buffer.CounterOffsetInBytes != 0ull) {
            invalid = true;
        }
    }
    if (invalid) {
        outStartBytes = 0ull;
        outSpanBytes = 0ull;
        outNeedsOffsetZeroShadow = false;
        return false;
    }
    return TryComputeRawBufferViewRange(
        desc.Format, desc.Buffer.FirstElement, desc.Buffer.NumElements,
        desc.Buffer.StructureByteStride,
        (static_cast<UINT>(desc.Buffer.Flags) & RawBufferFlagValue<DescT>()) != 0u,
        allowTypedAndUnalignedSpan,
        outStartBytes, outSpanBytes, outNeedsOffsetZeroShadow);
}

template <typename DescT>
inline DescT MakeOffsetZeroRawBufferDesc(
    UINT64 spanBytes,
    UINT componentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING) noexcept
{
    constexpr bool uav = std::is_same_v<DescT, D3D12_UNORDERED_ACCESS_VIEW_DESC>;
    DescT desc{};
    desc.Format = DXGI_FORMAT_R32_TYPELESS;
    if constexpr (uav) {
        desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    } else {
        desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        desc.Shader4ComponentMapping = SanitizeShader4ComponentMapping(componentMapping);
    }
    desc.Buffer.FirstElement = 0ull;
    desc.Buffer.NumElements = MakeRawBufferNumElements(spanBytes);
    desc.Buffer.StructureByteStride = 0u;
    if constexpr (uav) {
        desc.Buffer.CounterOffsetInBytes = 0ull;
        desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    } else {
        desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    }
    return desc;
}

template <typename DescT>
inline bool IsExplicitEmptyRawBufferDesc(const DescT& desc) noexcept
{
    constexpr bool uav = std::is_same_v<DescT, D3D12_UNORDERED_ACCESS_VIEW_DESC>;
    bool empty = IsBufferDesc(desc) &&
        desc.Buffer.NumElements == 0u &&
        static_cast<UINT>(desc.Buffer.Flags) == RawBufferFlagValue<DescT>() &&
        desc.Format == DXGI_FORMAT_R32_TYPELESS &&
        desc.Buffer.StructureByteStride == 0u;
    if constexpr (uav) {
        empty = empty && desc.Buffer.CounterOffsetInBytes == 0ull;
    }
    return empty;
}

template <typename DescT>
inline bool TryBuildRawTwinBufferDesc(
    const DescT& srcDesc,
    DescT& outRawDesc,
    UINT64& outStartBytes,
    UINT64& outSpanBytes,
    bool& outNeedsOffsetZeroShadow) noexcept
{
    constexpr bool uav = std::is_same_v<DescT, D3D12_UNORDERED_ACCESS_VIEW_DESC>;
    outRawDesc = {};
    if (!TryComputeRawBufferDescRange(srcDesc, /*allowTypedAndUnalignedSpan=*/true,
            outStartBytes, outSpanBytes, outNeedsOffsetZeroShadow)) {
        return false;
    }
    UINT componentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if constexpr (!uav) {
        componentMapping = srcDesc.Shader4ComponentMapping;
    }
    if (outNeedsOffsetZeroShadow) {
        outRawDesc = MakeOffsetZeroRawBufferDesc<DescT>((outSpanBytes + 3ull) & ~3ull, componentMapping);
        return true;
    }
    outRawDesc = MakeOffsetZeroRawBufferDesc<DescT>(outSpanBytes, componentMapping);
    outRawDesc.Buffer.FirstElement = outStartBytes / 4ull;
    return true;
}

struct StridedTypedBufferResult {
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT64 firstElement = 0ull;
    UINT numElements = 0u;
    bool useRaw = false;
    bool rawSpanEmpty = false;
};

// Resolves Xbox D3D12XBOX_BUFFER_*_FLAG_STRIDED_TYPED range and alignment into either
// a contiguous typed Desktop view or an aligned R32_TYPELESS RAW fallback view.
inline StridedTypedBufferResult ResolveStridedTypedBufferRange(
    DXGI_FORMAT typedFmt,
    UINT elemBytes,
    UINT64 firstElement,
    UINT byteOffset32,
    UINT requestedStride,
    const D3D12_RESOURCE_DESC* bufferResDesc,
    UINT64 rawStartAlignMask) noexcept
{
    StridedTypedBufferResult res{};
    const UINT strideBytes = (requestedStride != 0u) ? requestedStride : elemBytes;
    const UINT64 byteOffset = static_cast<UINT64>(byteOffset32);
    bool overflow = (firstElement > UINT64_MAX / static_cast<UINT64>(strideBytes));
    UINT64 startBytes = 0ull;
    if (!overflow) {
        const UINT64 elemOff = firstElement * static_cast<UINT64>(strideBytes);
        if (elemOff > UINT64_MAX - byteOffset) {
            overflow = true;
        } else {
            startBytes = elemOff + byteOffset;
        }
    }
    if (!bufferResDesc) {
        if (overflow) {
            startBytes = 0ull;
        }
        if (strideBytes == elemBytes && (startBytes % static_cast<UINT64>(elemBytes)) == 0ull) {
            res.format = typedFmt;
            res.firstElement = startBytes / static_cast<UINT64>(elemBytes);
            res.numElements = 1u;
            res.useRaw = false;
        } else {
            res.format = DXGI_FORMAT_R32_TYPELESS;
            res.firstElement = (startBytes & ~rawStartAlignMask) / 4ull;
            res.numElements = 1u;
            res.useRaw = true;
        }
        return res;
    }
    if (overflow || startBytes >= bufferResDesc->Width) {
        startBytes = 0ull;
    }
    const UINT64 tailBytes = bufferResDesc->Width - startBytes;
    if (strideBytes == elemBytes &&
        (startBytes % static_cast<UINT64>(elemBytes)) == 0ull &&
        tailBytes >= static_cast<UINT64>(elemBytes)) {
        const UINT64 elemCount = (std::min)(
            tailBytes / static_cast<UINT64>(elemBytes),
            static_cast<UINT64>(UINT_MAX));
        res.format = typedFmt;
        res.firstElement = startBytes / static_cast<UINT64>(elemBytes);
        res.numElements = static_cast<UINT>(elemCount);
        res.useRaw = false;
    } else {
        if ((startBytes & rawStartAlignMask) != 0ull) {
            startBytes &= ~rawStartAlignMask;
        }
        const UINT64 rawSpanBytes = (bufferResDesc->Width - startBytes) & ~3ull;
        const UINT64 rawElems = (std::min)(
            rawSpanBytes / 4ull,
            static_cast<UINT64>(UINT_MAX));
        res.format = DXGI_FORMAT_R32_TYPELESS;
        res.firstElement = startBytes / 4ull;
        res.numElements = static_cast<UINT>((std::max)(rawElems, 1ull));
        res.useRaw = true;
        res.rawSpanEmpty = (rawElems == 0ull);
    }
    return res;
}

inline void SynthesizeRtvDesc(const D3D12_RESOURCE_DESC& resDesc, DXGI_FORMAT format,
                              D3D12_RENDER_TARGET_VIEW_DESC& outDesc) noexcept
{
    outDesc = {};
    outDesc.Format = format;
    const UINT arraySize = EffectiveResourceArrayOrDepth(resDesc);
    switch (resDesc.Dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        if (arraySize > 1u) {
            outDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1DARRAY;
            outDesc.Texture1DArray = {0u, 0u, arraySize};
        } else {
            outDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1D;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (resDesc.SampleDesc.Count > 1u) {
            if (arraySize > 1u) {
                outDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
                outDesc.Texture2DMSArray = {0u, arraySize};
            } else {
                outDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
            }
        } else if (arraySize > 1u) {
            outDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
            outDesc.Texture2DArray = {0u, 0u, arraySize, 0u};
        } else {
            outDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
        outDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
        outDesc.Texture3D = {0u, 0u, arraySize};
        break;
    default:
        outDesc.ViewDimension = D3D12_RTV_DIMENSION_UNKNOWN;
        break;
    }
}

inline void SynthesizeDsvDesc(const D3D12_RESOURCE_DESC& resDesc, DXGI_FORMAT format,
                              D3D12_DEPTH_STENCIL_VIEW_DESC& outDesc) noexcept
{
    outDesc = {};
    outDesc.Format = format;
    const UINT arraySize = EffectiveResourceArrayOrDepth(resDesc);
    switch (resDesc.Dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        if (arraySize > 1u) {
            outDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1DARRAY;
            outDesc.Texture1DArray = {0u, 0u, arraySize};
        } else {
            outDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1D;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (resDesc.SampleDesc.Count > 1u) {
            if (arraySize > 1u) {
                outDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
                outDesc.Texture2DMSArray = {0u, arraySize};
            } else {
                outDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
            }
        } else if (arraySize > 1u) {
            outDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
            outDesc.Texture2DArray = {0u, 0u, arraySize};
        } else {
            outDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        }
        break;
    default:
        outDesc.ViewDimension = D3D12_DSV_DIMENSION_UNKNOWN;
        break;
    }
}

inline void SynthesizeSrvDesc(const D3D12_RESOURCE_DESC& resDesc, DXGI_FORMAT format,
                              D3D12_SHADER_RESOURCE_VIEW_DESC& outDesc,
                              UINT shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING) noexcept
{
    outDesc = {};
    outDesc.Format = format;
    outDesc.Shader4ComponentMapping = SanitizeShader4ComponentMapping(shader4ComponentMapping);
    const UINT mipLevels = EffectiveResourceMipLevels(resDesc);
    const UINT arraySize = EffectiveResourceArrayOrDepth(resDesc);
    const UINT planeSlice = IsStencilSrvViewFormat(format) ? 1u : 0u;
    switch (resDesc.Dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        if (arraySize > 1u) {
            outDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
            outDesc.Texture1DArray = {0u, mipLevels, 0u, arraySize, 0.0f};
        } else {
            outDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
            outDesc.Texture1D = {0u, mipLevels, 0.0f};
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (resDesc.SampleDesc.Count > 1u) {
            if (arraySize > 1u) {
                outDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
                outDesc.Texture2DMSArray = {0u, arraySize};
            } else {
                outDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
            }
        } else if (arraySize > 1u) {
            outDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            outDesc.Texture2DArray = {0u, mipLevels, 0u, arraySize, planeSlice, 0.0f};
        } else {
            outDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            outDesc.Texture2D = {0u, mipLevels, planeSlice, 0.0f};
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
        outDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        outDesc.Texture3D = {0u, mipLevels, 0.0f};
        break;
    default:
        outDesc.ViewDimension = D3D12_SRV_DIMENSION_UNKNOWN;
        break;
    }
}

inline void SynthesizeUavDesc(const D3D12_RESOURCE_DESC& resDesc, DXGI_FORMAT format,
                              D3D12_UNORDERED_ACCESS_VIEW_DESC& outDesc) noexcept
{
    outDesc = {};
    outDesc.Format = format;
    const UINT arraySize = EffectiveResourceArrayOrDepth(resDesc);
    switch (resDesc.Dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        if (arraySize > 1u) {
            outDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
            outDesc.Texture1DArray = {0u, 0u, arraySize};
        } else {
            outDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (arraySize > 1u) {
            outDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            outDesc.Texture2DArray = {0u, 0u, arraySize, 0u};
        } else {
            outDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
        outDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        outDesc.Texture3D = {0u, 0u, arraySize};
        break;
    default:
        outDesc.ViewDimension = D3D12_UAV_DIMENSION_UNKNOWN;
        break;
    }
}

inline bool ReconcileSrvPlaneSlice(D3D12_SHADER_RESOURCE_VIEW_DESC& desc) noexcept
{
    const UINT desiredPlane = IsStencilSrvViewFormat(desc.Format) ? 1u : 0u;
    if (desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D && desc.Texture2D.PlaneSlice != desiredPlane) {
        desc.Texture2D.PlaneSlice = desiredPlane;
        return true;
    }
    if (desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY && desc.Texture2DArray.PlaneSlice != desiredPlane) {
        desc.Texture2DArray.PlaneSlice = desiredPlane;
        return true;
    }
    return false;
}

inline void ReconcileSrvDimensionAndBounds(const D3D12_RESOURCE_DESC& resDesc,
                                           DXGI_FORMAT resolvedFmt,
                                           D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
                                           bool& outDimChanged,
                                           bool& outBoundsClamped) noexcept
{
    outDimChanged = false;
    outBoundsClamped = false;
    const UINT nativeMips = EffectiveResourceMipLevels(resDesc);
    const UINT nativeArray = EffectiveResourceArrayOrDepth(resDesc);
    const UINT planeSlice = IsStencilSrvViewFormat(resolvedFmt) ? 1u : 0u;

    switch (resDesc.Dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        if (desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1D) {
            outBoundsClamped = ClampSrvMipRange(
                nativeMips, desc.Texture1D.MostDetailedMip, desc.Texture1D.MipLevels,
                desc.Texture1D.ResourceMinLODClamp);
        } else if (desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1DARRAY) {
            const bool m = ClampSrvMipRange(
                nativeMips, desc.Texture1DArray.MostDetailedMip, desc.Texture1DArray.MipLevels,
                desc.Texture1DArray.ResourceMinLODClamp);
            const bool a = ClampArraySliceRange(
                nativeArray, desc.Texture1DArray.FirstArraySlice, desc.Texture1DArray.ArraySize);
            outBoundsClamped = m || a;
        } else {
            outDimChanged = true;
            if (nativeArray > 1u) {
                desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
                desc.Texture1DArray = {0u, nativeMips, 0u, nativeArray, 0.0f};
            } else {
                desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
                desc.Texture1D = {0u, nativeMips, 0.0f};
            }
        }
        break;

    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (resDesc.SampleDesc.Count > 1u) {
            if (desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS) {
                desc.Texture2DMS.UnusedField_NothingToDefine = 0u;
            } else if (desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) {
                outBoundsClamped = ClampArraySliceRange(
                    nativeArray, desc.Texture2DMSArray.FirstArraySlice, desc.Texture2DMSArray.ArraySize);
            } else if (desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
                UINT firstSlice = desc.Texture2DArray.FirstArraySlice;
                UINT arraySize = desc.Texture2DArray.ArraySize;
                outBoundsClamped = ClampArraySliceRange(nativeArray, firstSlice, arraySize);
                desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
                desc.Texture2DMSArray = {firstSlice, arraySize};
                outDimChanged = true;
            } else {
                outDimChanged = true;
                if (nativeArray > 1u) {
                    desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
                    desc.Texture2DMSArray = {0u, nativeArray};
                } else {
                    desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
                    desc.Texture2DMS = {0u};
                }
            }
        } else {
            const bool canBeCube = (nativeArray >= 6u) && (resDesc.Width == resDesc.Height);
            if (desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
                outBoundsClamped = ClampSrvMipRange(
                    nativeMips, desc.Texture2D.MostDetailedMip, desc.Texture2D.MipLevels,
                    desc.Texture2D.ResourceMinLODClamp);
            } else if (desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
                const bool m = ClampSrvMipRange(
                    nativeMips, desc.Texture2DArray.MostDetailedMip, desc.Texture2DArray.MipLevels,
                    desc.Texture2DArray.ResourceMinLODClamp);
                const bool a = ClampArraySliceRange(
                    nativeArray, desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize);
                outBoundsClamped = m || a;
            } else if (desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE) {
                if (canBeCube) {
                    outBoundsClamped = ClampSrvMipRange(
                        nativeMips, desc.TextureCube.MostDetailedMip, desc.TextureCube.MipLevels,
                        desc.TextureCube.ResourceMinLODClamp);
                } else {
                    UINT mdm = desc.TextureCube.MostDetailedMip;
                    UINT mips = desc.TextureCube.MipLevels;
                    float lod = desc.TextureCube.ResourceMinLODClamp;
                    outBoundsClamped = ClampSrvMipRange(nativeMips, mdm, mips, lod);
                    outDimChanged = true;
                    if (nativeArray > 1u) {
                        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                        desc.Texture2DArray = {mdm, mips, 0u, nativeArray, planeSlice, lod};
                    } else {
                        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                        desc.Texture2D = {mdm, mips, planeSlice, lod};
                    }
                }
            } else if (desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) {
                if (canBeCube) {
                    const bool m = ClampSrvMipRange(
                        nativeMips, desc.TextureCubeArray.MostDetailedMip, desc.TextureCubeArray.MipLevels,
                        desc.TextureCubeArray.ResourceMinLODClamp);
                    const bool c = ClampCubeArrayRange(
                        nativeArray, desc.TextureCubeArray.First2DArrayFace, desc.TextureCubeArray.NumCubes);
                    outBoundsClamped = m || c;
                } else {
                    UINT mdm = desc.TextureCubeArray.MostDetailedMip;
                    UINT mips = desc.TextureCubeArray.MipLevels;
                    float lod = desc.TextureCubeArray.ResourceMinLODClamp;
                    outBoundsClamped = ClampSrvMipRange(nativeMips, mdm, mips, lod);
                    outDimChanged = true;
                    if (nativeArray > 1u) {
                        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                        desc.Texture2DArray = {mdm, mips, 0u, nativeArray, planeSlice, lod};
                    } else {
                        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                        desc.Texture2D = {mdm, mips, planeSlice, lod};
                    }
                }
            } else if (desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS) {
                desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                desc.Texture2D = {0u, nativeMips, planeSlice, 0.0f};
                outDimChanged = true;
            } else if (desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) {
                UINT firstSlice = desc.Texture2DMSArray.FirstArraySlice;
                UINT arraySize = desc.Texture2DMSArray.ArraySize;
                outBoundsClamped = ClampArraySliceRange(nativeArray, firstSlice, arraySize);
                desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                desc.Texture2DArray = {0u, nativeMips, firstSlice, arraySize, planeSlice, 0.0f};
                outDimChanged = true;
            } else {
                outDimChanged = true;
                if (nativeArray > 1u) {
                    desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                    desc.Texture2DArray = {0u, nativeMips, 0u, nativeArray, planeSlice, 0.0f};
                } else {
                    desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    desc.Texture2D = {0u, nativeMips, planeSlice, 0.0f};
                }
            }
        }
        break;

    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
        if (desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE3D) {
            outBoundsClamped = ClampSrvMipRange(
                nativeMips, desc.Texture3D.MostDetailedMip, desc.Texture3D.MipLevels,
                desc.Texture3D.ResourceMinLODClamp);
        } else {
            outDimChanged = true;
            desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            desc.Texture3D = {0u, nativeMips, 0.0f};
        }
        break;

    default:
        break;
    }
}

template <typename DescT, auto kDim1D, auto kDim1DArray>
inline void Reconcile1dMipView(
    UINT nativeMips, UINT nativeArray, DescT& desc,
    bool& outDimChanged, bool& outBoundsClamped) noexcept
{
    if (desc.ViewDimension == kDim1D) {
        outBoundsClamped = ClampMipSlice(nativeMips, desc.Texture1D.MipSlice) || outBoundsClamped;
    } else if (desc.ViewDimension == kDim1DArray) {
        const bool m = ClampMipSlice(nativeMips, desc.Texture1DArray.MipSlice);
        const bool a = ClampArraySliceRange(nativeArray, desc.Texture1DArray.FirstArraySlice, desc.Texture1DArray.ArraySize);
        outBoundsClamped = m || a || outBoundsClamped;
    } else {
        outDimChanged = true;
        if (nativeArray > 1u) {
            desc.ViewDimension = kDim1DArray;
            desc.Texture1DArray = {0u, 0u, nativeArray};
        } else {
            desc.ViewDimension = kDim1D;
            desc.Texture1D = {0u};
        }
    }
}

template <typename DescT, auto kDim2DMS, auto kDim2DMSArray, auto kDim2DArray>
inline void Reconcile2dMsView(
    UINT nativeArray, DescT& desc,
    bool& outDimChanged, bool& outBoundsClamped) noexcept
{
    if (desc.ViewDimension == kDim2DMS) {
        desc.Texture2DMS.UnusedField_NothingToDefine = 0u;
    } else if (desc.ViewDimension == kDim2DMSArray) {
        outBoundsClamped = ClampArraySliceRange(
            nativeArray, desc.Texture2DMSArray.FirstArraySlice, desc.Texture2DMSArray.ArraySize) || outBoundsClamped;
    } else if (desc.ViewDimension == kDim2DArray) {
        UINT firstSlice = desc.Texture2DArray.FirstArraySlice;
        UINT arraySize = desc.Texture2DArray.ArraySize;
        outBoundsClamped = ClampArraySliceRange(nativeArray, firstSlice, arraySize) || outBoundsClamped;
        desc.ViewDimension = kDim2DMSArray;
        desc.Texture2DMSArray = {firstSlice, arraySize};
        outDimChanged = true;
    } else {
        outDimChanged = true;
        if (nativeArray > 1u) {
            desc.ViewDimension = kDim2DMSArray;
            desc.Texture2DMSArray = {0u, nativeArray};
        } else {
            desc.ViewDimension = kDim2DMS;
            desc.Texture2DMS = {0u};
        }
    }
}

inline void ReconcileUavDimensionAndBounds(const D3D12_RESOURCE_DESC& resDesc,
                                           D3D12_UNORDERED_ACCESS_VIEW_DESC& desc,
                                           bool& outDimChanged,
                                           bool& outBoundsClamped) noexcept
{
    outDimChanged = false;
    outBoundsClamped = false;
    const UINT nativeMips = EffectiveResourceMipLevels(resDesc);
    const UINT nativeArray = EffectiveResourceArrayOrDepth(resDesc);

    switch (resDesc.Dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        Reconcile1dMipView<D3D12_UNORDERED_ACCESS_VIEW_DESC,
            D3D12_UAV_DIMENSION_TEXTURE1D, D3D12_UAV_DIMENSION_TEXTURE1DARRAY>(
            nativeMips, nativeArray, desc, outDimChanged, outBoundsClamped);
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D) {
            const bool m = ClampMipSlice(nativeMips, desc.Texture2D.MipSlice);
            const bool p = (desc.Texture2D.PlaneSlice != 0u);
            desc.Texture2D.PlaneSlice = 0u;
            outBoundsClamped = m || p;
        } else if (desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) {
            const bool m = ClampMipSlice(nativeMips, desc.Texture2DArray.MipSlice);
            const bool a = ClampArraySliceRange(nativeArray, desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize);
            const bool p = (desc.Texture2DArray.PlaneSlice != 0u);
            desc.Texture2DArray.PlaneSlice = 0u;
            outBoundsClamped = m || a || p;
        } else {
            outDimChanged = true;
            if (nativeArray > 1u) {
                desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
                desc.Texture2DArray = {0u, 0u, nativeArray, 0u};
            } else {
                desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                desc.Texture2D = {0u, 0u};
            }
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
        if (desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE3D) {
            outBoundsClamped = ClampTexture3DSliceRange(
                nativeMips, nativeArray, desc.Texture3D.MipSlice,
                desc.Texture3D.FirstWSlice, desc.Texture3D.WSize);
        } else {
            outDimChanged = true;
            desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            desc.Texture3D = {0u, 0u, nativeArray};
        }
        break;
    default:
        break;
    }
}

inline void ReconcileRtvDimensionAndBounds(const D3D12_RESOURCE_DESC& resDesc,
                                           D3D12_RENDER_TARGET_VIEW_DESC& desc,
                                           bool& outDimChanged,
                                           bool& outBoundsClamped) noexcept
{
    outDimChanged = false;
    outBoundsClamped = false;
    const UINT nativeMips = EffectiveResourceMipLevels(resDesc);
    const UINT nativeArray = EffectiveResourceArrayOrDepth(resDesc);

    switch (resDesc.Dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        Reconcile1dMipView<D3D12_RENDER_TARGET_VIEW_DESC,
            D3D12_RTV_DIMENSION_TEXTURE1D, D3D12_RTV_DIMENSION_TEXTURE1DARRAY>(
            nativeMips, nativeArray, desc, outDimChanged, outBoundsClamped);
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (resDesc.SampleDesc.Count > 1u) {
            Reconcile2dMsView<D3D12_RENDER_TARGET_VIEW_DESC,
                D3D12_RTV_DIMENSION_TEXTURE2DMS, D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY,
                D3D12_RTV_DIMENSION_TEXTURE2DARRAY>(nativeArray, desc, outDimChanged, outBoundsClamped);
        } else if (desc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D) {
            const bool m = ClampMipSlice(nativeMips, desc.Texture2D.MipSlice);
            const bool p = (desc.Texture2D.PlaneSlice != 0u);
            desc.Texture2D.PlaneSlice = 0u;
            outBoundsClamped = m || p;
        } else if (desc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY) {
            const bool m = ClampMipSlice(nativeMips, desc.Texture2DArray.MipSlice);
            const bool a = ClampArraySliceRange(nativeArray, desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize);
            const bool p = (desc.Texture2DArray.PlaneSlice != 0u);
            desc.Texture2DArray.PlaneSlice = 0u;
            outBoundsClamped = m || a || p;
        } else if (desc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMS) {
            desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            desc.Texture2D = {0u, 0u};
            outDimChanged = true;
        } else if (desc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY) {
            UINT firstSlice = desc.Texture2DMSArray.FirstArraySlice;
            UINT arraySize = desc.Texture2DMSArray.ArraySize;
            outBoundsClamped = ClampArraySliceRange(nativeArray, firstSlice, arraySize);
            desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
            desc.Texture2DArray = {0u, firstSlice, arraySize, 0u};
            outDimChanged = true;
        } else {
            outDimChanged = true;
            if (nativeArray > 1u) {
                desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
                desc.Texture2DArray = {0u, 0u, nativeArray, 0u};
            } else {
                desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                desc.Texture2D = {0u, 0u};
            }
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
        if (desc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE3D) {
            outBoundsClamped = ClampTexture3DSliceRange(
                nativeMips, nativeArray, desc.Texture3D.MipSlice,
                desc.Texture3D.FirstWSlice, desc.Texture3D.WSize);
        } else {
            outDimChanged = true;
            desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
            desc.Texture3D = {0u, 0u, nativeArray};
        }
        break;
    default:
        break;
    }
}

inline void ReconcileDsvDimensionAndBounds(const D3D12_RESOURCE_DESC& resDesc,
                                           DXGI_FORMAT resolvedFmt,
                                           D3D12_DEPTH_STENCIL_VIEW_DESC& desc,
                                           bool& outDimChanged,
                                           bool& outBoundsClamped) noexcept
{
    outDimChanged = false;
    outBoundsClamped = false;
    const UINT nativeMips = EffectiveResourceMipLevels(resDesc);
    const UINT nativeArray = EffectiveResourceArrayOrDepth(resDesc);

    // Sanitize DSV flags (strip READ_ONLY_STENCIL on depth-only formats).
    UINT validMask = static_cast<UINT>(D3D12_DSV_FLAG_READ_ONLY_DEPTH);
    if (HasStencilChannel(resolvedFmt)) {
        validMask |= static_cast<UINT>(D3D12_DSV_FLAG_READ_ONLY_STENCIL);
    }
    const D3D12_DSV_FLAGS sanitizedFlags = static_cast<D3D12_DSV_FLAGS>(
        static_cast<UINT>(desc.Flags) & validMask);
    if (sanitizedFlags != desc.Flags) {
        desc.Flags = sanitizedFlags;
        outBoundsClamped = true;
    }

    switch (resDesc.Dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        Reconcile1dMipView<D3D12_DEPTH_STENCIL_VIEW_DESC,
            D3D12_DSV_DIMENSION_TEXTURE1D, D3D12_DSV_DIMENSION_TEXTURE1DARRAY>(
            nativeMips, nativeArray, desc, outDimChanged, outBoundsClamped);
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (resDesc.SampleDesc.Count > 1u) {
            Reconcile2dMsView<D3D12_DEPTH_STENCIL_VIEW_DESC,
                D3D12_DSV_DIMENSION_TEXTURE2DMS, D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY,
                D3D12_DSV_DIMENSION_TEXTURE2DARRAY>(nativeArray, desc, outDimChanged, outBoundsClamped);
        } else if (desc.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D) {
            outBoundsClamped = ClampMipSlice(nativeMips, desc.Texture2D.MipSlice) || outBoundsClamped;
        } else if (desc.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DARRAY) {
            const bool m = ClampMipSlice(nativeMips, desc.Texture2DArray.MipSlice);
            const bool a = ClampArraySliceRange(nativeArray, desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize);
            outBoundsClamped = m || a || outBoundsClamped;
        } else if (desc.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DMS) {
            desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            desc.Texture2D = {0u};
            outDimChanged = true;
        } else if (desc.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY) {
            UINT firstSlice = desc.Texture2DMSArray.FirstArraySlice;
            UINT arraySize = desc.Texture2DMSArray.ArraySize;
            outBoundsClamped = ClampArraySliceRange(nativeArray, firstSlice, arraySize) || outBoundsClamped;
            desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
            desc.Texture2DArray = {0u, firstSlice, arraySize};
            outDimChanged = true;
        } else {
            outDimChanged = true;
            if (nativeArray > 1u) {
                desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
                desc.Texture2DArray = {0u, 0u, nativeArray};
            } else {
                desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
                desc.Texture2D = {0u};
            }
        }
        break;
    default:
        break;
    }
}

} // namespace view_reconcile_detail

} // namespace pc_compat
