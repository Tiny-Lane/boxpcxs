#pragma once

#include "format_tables.h"

namespace pc_compat {

namespace view_reconcile_detail {

inline UINT EffectiveResourceMipLevels(const D3D12_RESOURCE_DESC& resDesc) noexcept
{
    const UINT mips = scarlett_format_policy_detail::ComputeEffectiveMipLevels(resDesc);
    return mips ? mips : 1u;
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
    if (spanBytes == 0ull) {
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

struct StridedTypedBufferResult {
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT64 firstElement = 0ull;
    UINT numElements = 0u;
    bool useRaw = false;
    bool boundsClamped = false;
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
        res.boundsClamped = true;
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
        res.boundsClamped = true;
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
            res.boundsClamped = true;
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
            outDesc.Texture1DArray.MipSlice = 0u;
            outDesc.Texture1DArray.FirstArraySlice = 0u;
            outDesc.Texture1DArray.ArraySize = arraySize;
        } else {
            outDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1D;
            outDesc.Texture1D.MipSlice = 0u;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (resDesc.SampleDesc.Count > 1u) {
            if (arraySize > 1u) {
                outDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
                outDesc.Texture2DMSArray.FirstArraySlice = 0u;
                outDesc.Texture2DMSArray.ArraySize = arraySize;
            } else {
                outDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
            }
        } else if (arraySize > 1u) {
            outDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
            outDesc.Texture2DArray.MipSlice = 0u;
            outDesc.Texture2DArray.FirstArraySlice = 0u;
            outDesc.Texture2DArray.ArraySize = arraySize;
            outDesc.Texture2DArray.PlaneSlice = 0u;
        } else {
            outDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            outDesc.Texture2D.MipSlice = 0u;
            outDesc.Texture2D.PlaneSlice = 0u;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
        outDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
        outDesc.Texture3D.MipSlice = 0u;
        outDesc.Texture3D.FirstWSlice = 0u;
        outDesc.Texture3D.WSize = arraySize;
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
    outDesc.Flags = D3D12_DSV_FLAG_NONE;
    const UINT arraySize = EffectiveResourceArrayOrDepth(resDesc);
    switch (resDesc.Dimension) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
        if (arraySize > 1u) {
            outDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1DARRAY;
            outDesc.Texture1DArray.MipSlice = 0u;
            outDesc.Texture1DArray.FirstArraySlice = 0u;
            outDesc.Texture1DArray.ArraySize = arraySize;
        } else {
            outDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1D;
            outDesc.Texture1D.MipSlice = 0u;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (resDesc.SampleDesc.Count > 1u) {
            if (arraySize > 1u) {
                outDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
                outDesc.Texture2DMSArray.FirstArraySlice = 0u;
                outDesc.Texture2DMSArray.ArraySize = arraySize;
            } else {
                outDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
            }
        } else if (arraySize > 1u) {
            outDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
            outDesc.Texture2DArray.MipSlice = 0u;
            outDesc.Texture2DArray.FirstArraySlice = 0u;
            outDesc.Texture2DArray.ArraySize = arraySize;
        } else {
            outDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            outDesc.Texture2D.MipSlice = 0u;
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
            outDesc.Texture1DArray.MostDetailedMip = 0u;
            outDesc.Texture1DArray.MipLevels = mipLevels;
            outDesc.Texture1DArray.FirstArraySlice = 0u;
            outDesc.Texture1DArray.ArraySize = arraySize;
            outDesc.Texture1DArray.ResourceMinLODClamp = 0.0f;
        } else {
            outDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
            outDesc.Texture1D.MostDetailedMip = 0u;
            outDesc.Texture1D.MipLevels = mipLevels;
            outDesc.Texture1D.ResourceMinLODClamp = 0.0f;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (resDesc.SampleDesc.Count > 1u) {
            if (arraySize > 1u) {
                outDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
                outDesc.Texture2DMSArray.FirstArraySlice = 0u;
                outDesc.Texture2DMSArray.ArraySize = arraySize;
            } else {
                outDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
            }
        } else if (arraySize > 1u) {
            outDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            outDesc.Texture2DArray.MostDetailedMip = 0u;
            outDesc.Texture2DArray.MipLevels = mipLevels;
            outDesc.Texture2DArray.FirstArraySlice = 0u;
            outDesc.Texture2DArray.ArraySize = arraySize;
            outDesc.Texture2DArray.PlaneSlice = planeSlice;
            outDesc.Texture2DArray.ResourceMinLODClamp = 0.0f;
        } else {
            outDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            outDesc.Texture2D.MostDetailedMip = 0u;
            outDesc.Texture2D.MipLevels = mipLevels;
            outDesc.Texture2D.PlaneSlice = planeSlice;
            outDesc.Texture2D.ResourceMinLODClamp = 0.0f;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
        outDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        outDesc.Texture3D.MostDetailedMip = 0u;
        outDesc.Texture3D.MipLevels = mipLevels;
        outDesc.Texture3D.ResourceMinLODClamp = 0.0f;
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
            outDesc.Texture1DArray.MipSlice = 0u;
            outDesc.Texture1DArray.FirstArraySlice = 0u;
            outDesc.Texture1DArray.ArraySize = arraySize;
        } else {
            outDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
            outDesc.Texture1D.MipSlice = 0u;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (arraySize > 1u) {
            outDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            outDesc.Texture2DArray.MipSlice = 0u;
            outDesc.Texture2DArray.FirstArraySlice = 0u;
            outDesc.Texture2DArray.ArraySize = arraySize;
            outDesc.Texture2DArray.PlaneSlice = 0u;
        } else {
            outDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            outDesc.Texture2D.MipSlice = 0u;
            outDesc.Texture2D.PlaneSlice = 0u;
        }
        break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
        outDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        outDesc.Texture3D.MipSlice = 0u;
        outDesc.Texture3D.FirstWSlice = 0u;
        outDesc.Texture3D.WSize = arraySize;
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
        if (desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE1D) {
            outBoundsClamped = ClampMipSlice(nativeMips, desc.Texture1D.MipSlice);
        } else if (desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE1DARRAY) {
            const bool m = ClampMipSlice(nativeMips, desc.Texture1DArray.MipSlice);
            const bool a = ClampArraySliceRange(
                nativeArray, desc.Texture1DArray.FirstArraySlice, desc.Texture1DArray.ArraySize);
            outBoundsClamped = m || a;
        } else {
            outDimChanged = true;
            if (nativeArray > 1u) {
                desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
                desc.Texture1DArray = {0u, 0u, nativeArray};
            } else {
                desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
                desc.Texture1D = {0u};
            }
        }
        break;

    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D) {
            const bool m = ClampMipSlice(nativeMips, desc.Texture2D.MipSlice);
            const bool p = (desc.Texture2D.PlaneSlice != 0u);
            desc.Texture2D.PlaneSlice = 0u;
            outBoundsClamped = m || p;
        } else if (desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) {
            const bool m = ClampMipSlice(nativeMips, desc.Texture2DArray.MipSlice);
            const bool a = ClampArraySliceRange(
                nativeArray, desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize);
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
        if (desc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE1D) {
            outBoundsClamped = ClampMipSlice(nativeMips, desc.Texture1D.MipSlice);
        } else if (desc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE1DARRAY) {
            const bool m = ClampMipSlice(nativeMips, desc.Texture1DArray.MipSlice);
            const bool a = ClampArraySliceRange(
                nativeArray, desc.Texture1DArray.FirstArraySlice, desc.Texture1DArray.ArraySize);
            outBoundsClamped = m || a;
        } else {
            outDimChanged = true;
            if (nativeArray > 1u) {
                desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1DARRAY;
                desc.Texture1DArray = {0u, 0u, nativeArray};
            } else {
                desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1D;
                desc.Texture1D = {0u};
            }
        }
        break;

    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (resDesc.SampleDesc.Count > 1u) {
            if (desc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMS) {
                desc.Texture2DMS.UnusedField_NothingToDefine = 0u;
            } else if (desc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY) {
                outBoundsClamped = ClampArraySliceRange(
                    nativeArray, desc.Texture2DMSArray.FirstArraySlice, desc.Texture2DMSArray.ArraySize);
            } else if (desc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY) {
                UINT firstSlice = desc.Texture2DArray.FirstArraySlice;
                UINT arraySize = desc.Texture2DArray.ArraySize;
                outBoundsClamped = ClampArraySliceRange(nativeArray, firstSlice, arraySize);
                desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
                desc.Texture2DMSArray = {firstSlice, arraySize};
                outDimChanged = true;
            } else {
                outDimChanged = true;
                if (nativeArray > 1u) {
                    desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
                    desc.Texture2DMSArray = {0u, nativeArray};
                } else {
                    desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
                    desc.Texture2DMS = {0u};
                }
            }
        } else {
            if (desc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D) {
                const bool m = ClampMipSlice(nativeMips, desc.Texture2D.MipSlice);
                const bool p = (desc.Texture2D.PlaneSlice != 0u);
                desc.Texture2D.PlaneSlice = 0u;
                outBoundsClamped = m || p;
            } else if (desc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY) {
                const bool m = ClampMipSlice(nativeMips, desc.Texture2DArray.MipSlice);
                const bool a = ClampArraySliceRange(
                    nativeArray, desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize);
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
        if (desc.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE1D) {
            outBoundsClamped = ClampMipSlice(nativeMips, desc.Texture1D.MipSlice) || outBoundsClamped;
        } else if (desc.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE1DARRAY) {
            const bool m = ClampMipSlice(nativeMips, desc.Texture1DArray.MipSlice);
            const bool a = ClampArraySliceRange(
                nativeArray, desc.Texture1DArray.FirstArraySlice, desc.Texture1DArray.ArraySize);
            outBoundsClamped = m || a || outBoundsClamped;
        } else {
            outDimChanged = true;
            if (nativeArray > 1u) {
                desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1DARRAY;
                desc.Texture1DArray = {0u, 0u, nativeArray};
            } else {
                desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1D;
                desc.Texture1D = {0u};
            }
        }
        break;

    case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
        if (resDesc.SampleDesc.Count > 1u) {
            if (desc.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DMS) {
                desc.Texture2DMS.UnusedField_NothingToDefine = 0u;
            } else if (desc.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY) {
                outBoundsClamped = ClampArraySliceRange(
                    nativeArray, desc.Texture2DMSArray.FirstArraySlice, desc.Texture2DMSArray.ArraySize) ||
                    outBoundsClamped;
            } else if (desc.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DARRAY) {
                UINT firstSlice = desc.Texture2DArray.FirstArraySlice;
                UINT arraySize = desc.Texture2DArray.ArraySize;
                outBoundsClamped = ClampArraySliceRange(nativeArray, firstSlice, arraySize) || outBoundsClamped;
                desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
                desc.Texture2DMSArray = {firstSlice, arraySize};
                outDimChanged = true;
            } else {
                outDimChanged = true;
                if (nativeArray > 1u) {
                    desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
                    desc.Texture2DMSArray = {0u, nativeArray};
                } else {
                    desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
                    desc.Texture2DMS = {0u};
                }
            }
        } else {
            if (desc.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D) {
                outBoundsClamped = ClampMipSlice(nativeMips, desc.Texture2D.MipSlice) || outBoundsClamped;
            } else if (desc.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DARRAY) {
                const bool m = ClampMipSlice(nativeMips, desc.Texture2DArray.MipSlice);
                const bool a = ClampArraySliceRange(
                    nativeArray, desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize);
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
        }
        break;

    default:
        break;
    }
}

} // namespace view_reconcile_detail

} // namespace pc_compat
