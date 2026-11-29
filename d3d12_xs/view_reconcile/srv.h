#pragma once

#include "desc_synthesis.h"
#include "half_views.h"

namespace pc_compat {

// Convert a StructuredBuffer SRV (Format=UNKNOWN, StructureByteStride>0, Flags=NONE)
// to a Desktop R32_TYPELESS RAW SRV when start offset is 16-byte aligned and byte span
// is 4-byte aligned. Translated SM 6.6 DXIL shaders access untyped/structured buffers
// via rawBufferLoad; NVIDIA GPUs return zeros if rawBufferLoad targets a structured SRV.
// Callers must compute and preserve the original structured EncodeBufferStride before
// calling this helper so GPU stride tables keep the original element stride.
inline bool TryConvertStructuredBufferSrvToRaw(D3D12_SHADER_RESOURCE_VIEW_DESC& desc) noexcept
{
    if (desc.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
        return false;
    }
    if ((desc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u) {
        return false;
    }
    if (desc.Format != DXGI_FORMAT_UNKNOWN || desc.Buffer.StructureByteStride == 0u ||
        desc.Buffer.NumElements == 0u) {
        return false;
    }
    const UINT64 stride = static_cast<UINT64>(desc.Buffer.StructureByteStride);
    if (desc.Buffer.FirstElement > UINT64_MAX / stride) {
        return false;
    }
    const UINT64 startBytes = desc.Buffer.FirstElement * stride;
    const UINT64 spanBytes = static_cast<UINT64>(desc.Buffer.NumElements) * stride;
    if ((startBytes & 15ull) != 0ull || (spanBytes & 3ull) != 0ull || spanBytes == 0ull) {
        return false;
    }
    const UINT64 rawNumElements = spanBytes / 4ull;
    if (rawNumElements == 0ull || rawNumElements > static_cast<UINT64>(UINT_MAX)) {
        return false;
    }
    desc.Format = DXGI_FORMAT_R32_TYPELESS;
    desc.Buffer.FirstElement = startBytes / 4ull;
    desc.Buffer.NumElements = static_cast<UINT>(rawNumElements);
    desc.Buffer.StructureByteStride = 0u;
    desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    return true;
}

// Compute the byte range [startBytes, startBytes + spanBytes) of a StructuredBuffer or
// RAW ByteAddressBuffer SRV and report whether startBytes violates D3D12's 16-byte raw
// view alignment requirement (requiring an offset-0 shadow buffer for rawBufferLoad).
inline bool TryComputeRawBufferSrvRange(
    const D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
    UINT64& outStartBytes,
    UINT64& outSpanBytes,
    bool& outNeedsOffsetZeroShadow) noexcept
{
    outStartBytes = 0ull;
    outSpanBytes = 0ull;
    outNeedsOffsetZeroShadow = false;
    if (desc.ViewDimension != D3D12_SRV_DIMENSION_BUFFER || desc.Buffer.NumElements == 0u) {
        return false;
    }
    const bool isRaw = (desc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u;
    UINT64 elemBytes = 0ull;
    if (isRaw) {
        elemBytes = 4ull;
    } else if (desc.Format == DXGI_FORMAT_UNKNOWN && desc.Buffer.StructureByteStride != 0u) {
        elemBytes = static_cast<UINT64>(desc.Buffer.StructureByteStride);
    } else {
        return false;
    }
    if (desc.Buffer.FirstElement > UINT64_MAX / elemBytes) {
        return false;
    }
    const UINT64 startBytes = desc.Buffer.FirstElement * elemBytes;
    const UINT64 spanBytes = static_cast<UINT64>(desc.Buffer.NumElements) * elemBytes;
    if (spanBytes == 0ull || (spanBytes & 3ull) != 0ull) {
        return false;
    }
    const UINT64 rawDwords = spanBytes / 4ull;
    if (rawDwords == 0ull || rawDwords > static_cast<UINT64>(UINT_MAX)) {
        return false;
    }
    outStartBytes = startBytes;
    outSpanBytes = spanBytes;
    outNeedsOffsetZeroShadow = ((startBytes & 15ull) != 0ull);
    return true;
}

inline D3D12_SHADER_RESOURCE_VIEW_DESC MakeOffsetZeroRawSrvDesc(
    UINT64 spanBytes,
    UINT componentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING) noexcept
{
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.Format = DXGI_FORMAT_R32_TYPELESS;
    desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    desc.Shader4ComponentMapping = view_reconcile_detail::SanitizeShader4ComponentMapping(componentMapping);
    desc.Buffer.FirstElement = 0ull;
    const UINT64 rawDwords = spanBytes / 4ull;
    desc.Buffer.NumElements = (rawDwords <= static_cast<UINT64>(UINT_MAX))
        ? static_cast<UINT>(rawDwords)
        : UINT_MAX;
    desc.Buffer.StructureByteStride = 0u;
    desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    return desc;
}

inline D3D12_SHADER_RESOURCE_VIEW_DESC MakeNullRawBufferSrvDesc(
    UINT componentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING) noexcept
{
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.Format = DXGI_FORMAT_R32_TYPELESS;
    desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    desc.Shader4ComponentMapping = view_reconcile_detail::SanitizeShader4ComponentMapping(componentMapping);
    desc.Buffer.FirstElement = 0ull;
    desc.Buffer.NumElements = 1u;
    desc.Buffer.StructureByteStride = 0u;
    desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    return desc;
}

// Compute the byte range [startBytes, startBytes + spanBytes) for ANY buffer SRV
// (RAW, Structured, or Typed) to construct its R32_TYPELESS FLAG_RAW twin descriptor.
inline bool TryComputeRawTwinBufferSrvRange(
    const D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
    UINT64& outStartBytes,
    UINT64& outSpanBytes,
    bool& outNeedsOffsetZeroShadow) noexcept
{
    outStartBytes = 0ull;
    outSpanBytes = 0ull;
    outNeedsOffsetZeroShadow = false;
    if (desc.ViewDimension != D3D12_SRV_DIMENSION_BUFFER || desc.Buffer.NumElements == 0u) {
        return false;
    }
    const bool isRaw = (desc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u;
    UINT64 elemBytes = 0ull;
    if (isRaw) {
        elemBytes = 4ull;
    } else if (desc.Format == DXGI_FORMAT_UNKNOWN && desc.Buffer.StructureByteStride != 0u) {
        elemBytes = static_cast<UINT64>(desc.Buffer.StructureByteStride);
    } else if (desc.Format != DXGI_FORMAT_UNKNOWN && desc.Buffer.StructureByteStride == 0u) {
        elemBytes = static_cast<UINT64>(view_reconcile_detail::TypedFormatElementBytes(desc.Format));
    } else {
        return false;
    }
    if (elemBytes == 0ull || desc.Buffer.FirstElement > UINT64_MAX / elemBytes ||
        static_cast<UINT64>(desc.Buffer.NumElements) > UINT64_MAX / elemBytes) {
        return false;
    }
    const UINT64 startBytes = desc.Buffer.FirstElement * elemBytes;
    const UINT64 spanBytes = static_cast<UINT64>(desc.Buffer.NumElements) * elemBytes;
    if (spanBytes == 0ull || spanBytes > UINT64_MAX - 3ull) {
        return false;
    }
    const UINT64 rawDwords = (spanBytes + 3ull) / 4ull;
    if (rawDwords == 0ull || rawDwords > static_cast<UINT64>(UINT_MAX)) {
        return false;
    }
    outStartBytes = startBytes;
    outSpanBytes = spanBytes;
    outNeedsOffsetZeroShadow = ((startBytes & 15ull) != 0ull) || ((spanBytes & 3ull) != 0ull);
    return true;
}

inline bool TryBuildRawTwinBufferSrvDesc(
    const D3D12_SHADER_RESOURCE_VIEW_DESC& srcDesc,
    D3D12_SHADER_RESOURCE_VIEW_DESC& outRawDesc,
    UINT64& outStartBytes,
    UINT64& outSpanBytes,
    bool& outNeedsOffsetZeroShadow) noexcept
{
    outRawDesc = {};
    if (!TryComputeRawTwinBufferSrvRange(srcDesc, outStartBytes, outSpanBytes, outNeedsOffsetZeroShadow)) {
        return false;
    }
    if (outNeedsOffsetZeroShadow) {
        outRawDesc = MakeOffsetZeroRawSrvDesc((outSpanBytes + 3ull) & ~3ull, srcDesc.Shader4ComponentMapping);
        return true;
    }
    outRawDesc = MakeOffsetZeroRawSrvDesc(outSpanBytes, srcDesc.Shader4ComponentMapping);
    outRawDesc.Buffer.FirstElement = outStartBytes / 4ull;
    return true;
}

inline const D3D12_SHADER_RESOURCE_VIEW_DESC* ReconcileDesktopSrvDesc(
    ID3D12Device& device,
    ID3D12Resource* native,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* inDesc,
    D3D12_SHADER_RESOURCE_VIEW_DESC& outDesc,
    DXGI_FORMAT originalScarlettFormat = DXGI_FORMAT_UNKNOWN,
    ScarlettViewReconcileResult* outDiag = nullptr) noexcept
{
    using namespace view_reconcile_detail;

    outDesc = {};
    ScarlettViewReconcileResult diag{};
    auto finish = [&](const D3D12_SHADER_RESOURCE_VIEW_DESC* result) noexcept {
        if (outDiag) {
            *outDiag = diag;
        }
        return result;
    };

    ID3D12Resource* unwrapped = nullptr;
    ResolveResourceAndOriginalFormat(native, unwrapped, originalScarlettFormat);

    D3D12_SHADER_RESOURCE_VIEW_DESC snapshot{};
    bool hasInput = false;
    if (inDesc) {
        hasInput = ReadDescSafe(inDesc, snapshot);
        if (!hasInput) {
            diag.descReadFailed = true;
            if (!unwrapped) {
                return finish(nullptr);
            }
        } else {
            diag.requestedFormat = snapshot.Format;
        }
    }

    auto reconcileBufferSrv = [&](const D3D12_SHADER_RESOURCE_VIEW_DESC& src,
                                  const D3D12_RESOURCE_DESC* bufferResDesc) noexcept {
        outDesc = src;
        const UINT sanitizedMap = SanitizeShader4ComponentMapping(outDesc.Shader4ComponentMapping);
        const bool mapChanged = (sanitizedMap != outDesc.Shader4ComponentMapping);
        outDesc.Shader4ComponentMapping = sanitizedMap;
        diag.componentMappingSanitized = mapChanged;
        if (outDesc.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
            const bool fmtChanged = (outDesc.Format != DXGI_FORMAT_UNKNOWN);
            outDesc.Format = DXGI_FORMAT_UNKNOWN;
            diag.resolvedFormat = outDesc.Format;
            diag.modified = mapChanged || fmtChanged;
            return finish(&outDesc);
        }
        if (outDesc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
            const bool isRaw = (outDesc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0;
            const bool isStridedTyped =
                ((static_cast<UINT>(outDesc.Buffer.Flags) & kScarlettBufferFlagStridedTyped) != 0u) && !isRaw;
            const bool isStructured = (outDesc.Buffer.StructureByteStride != 0u) && !isRaw && !isStridedTyped;
            bool boundsClamped = false;
            bool strideFixed = false;
            if (isRaw) {
                // Raw buffer SRVs require DXGI_FORMAT_R32_TYPELESS, StructureByteStride == 0,
                // and 4-byte DWORD-aligned FirstElement (1 element = 1 DWORD).
                outDesc.Format = DXGI_FORMAT_R32_TYPELESS;
                if (outDesc.Buffer.StructureByteStride != 0u) {
                    outDesc.Buffer.StructureByteStride = 0u;
                    strideFixed = true;
                }
                if ((static_cast<UINT>(outDesc.Buffer.Flags) & kScarlettBufferFlagStridedTyped) != 0u) {
                    outDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                }
                if (bufferResDesc) {
                    boundsClamped = ClampBufferRange(
                        bufferResDesc->Width, 4u, outDesc.Buffer.FirstElement, outDesc.Buffer.NumElements) ||
                        boundsClamped;
                }
                diag.resolvedFormat = outDesc.Format;
                diag.boundsClamped = boundsClamped;
                diag.modified = (outDesc.Format != src.Format) || mapChanged || strideFixed || boundsClamped;
                return finish(&outDesc);
            }
            if (isStridedTyped) {
                // GDKX 261000 gen9/d3d12_xs.h:15914 (D3D12XBOX_BUFFER_SRV_FLAG_STRIDED_TYPED):
                // NumElements holds byte offset; StructureByteStride is allowed with a known format.
                DXGI_FORMAT typedFmt = TranslateScarlettFormatToDesktop(
                    outDesc.Format, ScarlettFormatUse::ShaderResource);
                if (IsTypelessResourceFormat(typedFmt)) {
                    const DXGI_FORMAT concrete = DefaultSrvFormatForTypeless(typedFmt);
                    if (concrete != DXGI_FORMAT_UNKNOWN) {
                        typedFmt = concrete;
                    }
                }
                const UINT elemBytes = TypedFormatElementBytes(typedFmt);
                if (typedFmt == DXGI_FORMAT_UNKNOWN || elemBytes == 0u) {
                    outDesc.Format = typedFmt;
                    outDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
                    diag.resolvedFormat = typedFmt;
                    diag.modified = true;
                    diag.unsupportedOnDevice = true;
                    return finish(&outDesc);
                }
                const UINT strideBytes = (outDesc.Buffer.StructureByteStride != 0u)
                    ? outDesc.Buffer.StructureByteStride
                    : elemBytes;
                const UINT64 byteOffset = static_cast<UINT64>(outDesc.Buffer.NumElements);
                bool overflow = (outDesc.Buffer.FirstElement > UINT64_MAX / static_cast<UINT64>(strideBytes));
                UINT64 startBytes = 0ull;
                if (!overflow) {
                    const UINT64 elemOff = outDesc.Buffer.FirstElement * static_cast<UINT64>(strideBytes);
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
                        outDesc.Format = typedFmt;
                        outDesc.Buffer.FirstElement = startBytes / static_cast<UINT64>(elemBytes);
                        outDesc.Buffer.NumElements = 1u;
                        outDesc.Buffer.StructureByteStride = 0u;
                        outDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
                        diag.unsupportedOnDevice = !SupportsShaderResource(device, typedFmt);
                    } else {
                        outDesc.Format = DXGI_FORMAT_R32_TYPELESS;
                        outDesc.Buffer.FirstElement = (startBytes & ~3ull) / 4ull;
                        outDesc.Buffer.NumElements = 1u;
                        outDesc.Buffer.StructureByteStride = 0u;
                        outDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                    }
                    diag.resolvedFormat = outDesc.Format;
                    diag.boundsClamped = true;
                    diag.modified = true;
                    return finish(&outDesc);
                }
                if (overflow || startBytes >= bufferResDesc->Width) {
                    startBytes = 0ull;
                    boundsClamped = true;
                }
                const UINT64 tailBytes = bufferResDesc->Width - startBytes;
                if (strideBytes == elemBytes &&
                    (startBytes % static_cast<UINT64>(elemBytes)) == 0ull &&
                    tailBytes >= static_cast<UINT64>(elemBytes)) {
                    const UINT64 elemCount = (std::min)(
                        tailBytes / static_cast<UINT64>(elemBytes),
                        static_cast<UINT64>(UINT_MAX));
                    outDesc.Format = typedFmt;
                    outDesc.Buffer.FirstElement = startBytes / static_cast<UINT64>(elemBytes);
                    outDesc.Buffer.NumElements = static_cast<UINT>(elemCount);
                    outDesc.Buffer.StructureByteStride = 0u;
                    outDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
                    diag.unsupportedOnDevice = !SupportsShaderResource(device, typedFmt);
                } else {
                    if ((startBytes & 3ull) != 0ull) {
                        startBytes &= ~3ull;
                        boundsClamped = true;
                    }
                    const UINT64 rawSpanBytes = (bufferResDesc->Width - startBytes) & ~3ull;
                    const UINT64 rawElems = (std::min)(
                        rawSpanBytes / 4ull,
                        static_cast<UINT64>(UINT_MAX));
                    outDesc.Format = DXGI_FORMAT_R32_TYPELESS;
                    outDesc.Buffer.FirstElement = startBytes / 4ull;
                    outDesc.Buffer.NumElements = static_cast<UINT>((std::max)(rawElems, 1ull));
                    outDesc.Buffer.StructureByteStride = 0u;
                    outDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                    if (rawElems == 0ull) {
                        diag.unsupportedOnDevice = true;
                    }
                }
                diag.resolvedFormat = outDesc.Format;
                diag.boundsClamped = boundsClamped;
                diag.modified = true;
                return finish(&outDesc);
            }
            if (isStructured) {
                // Structured buffers require DXGI_FORMAT_UNKNOWN.
                outDesc.Format = DXGI_FORMAT_UNKNOWN;
                if (bufferResDesc) {
                    boundsClamped = ClampBufferRange(
                        bufferResDesc->Width, outDesc.Buffer.StructureByteStride,
                        outDesc.Buffer.FirstElement, outDesc.Buffer.NumElements);
                }
                diag.resolvedFormat = outDesc.Format;
                diag.boundsClamped = boundsClamped;
                diag.modified = (outDesc.Format != src.Format) || mapChanged || boundsClamped;
                return finish(&outDesc);
            }
            DXGI_FORMAT typedFmt = TranslateScarlettFormatToDesktop(
                outDesc.Format, ScarlettFormatUse::ShaderResource);
            if (IsTypelessResourceFormat(typedFmt)) {
                const DXGI_FORMAT concrete = DefaultSrvFormatForTypeless(typedFmt);
                if (concrete != DXGI_FORMAT_UNKNOWN) {
                    typedFmt = concrete;
                }
            }
            outDesc.Format = typedFmt;
            if (bufferResDesc) {
                const UINT elemBytes = TypedFormatElementBytes(outDesc.Format);
                boundsClamped = ClampBufferRange(
                    bufferResDesc->Width, elemBytes, outDesc.Buffer.FirstElement, outDesc.Buffer.NumElements);
            }
            diag.resolvedFormat = outDesc.Format;
            diag.boundsClamped = boundsClamped;
            diag.modified = (outDesc.Format != src.Format) || mapChanged || boundsClamped;
            diag.unsupportedOnDevice = (outDesc.Format != DXGI_FORMAT_UNKNOWN &&
                                        !SupportsShaderResource(device, outDesc.Format));
            return finish(&outDesc);
        }
        diag.resolvedFormat = outDesc.Format;
        diag.modified = mapChanged;
        return finish(&outDesc);
    };

    const bool requestedStencilPlane = hasInput && (
        (snapshot.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D && snapshot.Texture2D.PlaneSlice == 1u) ||
        (snapshot.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY && snapshot.Texture2DArray.PlaneSlice == 1u));

    if (!unwrapped) {
        if (!hasInput) {
            return finish(nullptr);
        }
        if (snapshot.ViewDimension == D3D12_SRV_DIMENSION_BUFFER ||
            snapshot.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
            return reconcileBufferSrv(snapshot, nullptr);
        }
        outDesc = snapshot;
        DXGI_FORMAT translated = TranslateScarlettFormatToDesktop(
            outDesc.Format, ScarlettFormatUse::ShaderResource);
        if (requestedStencilPlane) {
            const DXGI_FORMAT stencilFmt = MapStencilFormatToTypelessFamily(GetTypelessFamily(translated));
            if (stencilFmt != DXGI_FORMAT_UNKNOWN) {
                translated = stencilFmt;
            }
        }
        outDesc.Format = MapDepthFormatToSrvFormat(translated);
        if (IsTypelessResourceFormat(outDesc.Format)) {
            const DXGI_FORMAT concrete = DefaultSrvFormatForTypeless(outDesc.Format);
            if (concrete != DXGI_FORMAT_UNKNOWN) {
                outDesc.Format = concrete;
            }
        }
        if (outDesc.Format == DXGI_FORMAT_B4G4R4A4_UNORM &&
            !SupportsShaderResource(device, DXGI_FORMAT_B4G4R4A4_UNORM)) {
            outDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        } else if (outDesc.Format == DXGI_FORMAT_B5G5R5A1_UNORM &&
                   !SupportsShaderResource(device, DXGI_FORMAT_B5G5R5A1_UNORM)) {
            outDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        }
        const UINT sanitizedMap = SanitizeShader4ComponentMapping(outDesc.Shader4ComponentMapping);
        const bool mapChanged = (sanitizedMap != outDesc.Shader4ComponentMapping);
        outDesc.Shader4ComponentMapping = sanitizedMap;
        const bool planeChanged = ReconcileSrvPlaneSlice(outDesc);
        diag.resolvedFormat = outDesc.Format;
        diag.componentMappingSanitized = mapChanged;
        diag.modified = (outDesc.Format != snapshot.Format) || planeChanged || mapChanged;
        diag.unsupportedOnDevice = (outDesc.Format != DXGI_FORMAT_UNKNOWN && !SupportsShaderResource(device, outDesc.Format));
        return finish(&outDesc);
    }

    const D3D12_RESOURCE_DESC resDesc = unwrapped->GetDesc();
    const DXGI_FORMAT resFmt = resDesc.Format;
    diag.nativeResourceFormat = resFmt;

    if (resDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (!hasInput) {
            return finish(nullptr);
        }
        return reconcileBufferSrv(snapshot, &resDesc);
    }

    const DXGI_FORMAT origTranslated = MapDepthFormatToSrvFormat(
        TranslateScarlettFormatToDesktop(originalScarlettFormat, ScarlettFormatUse::ShaderResource));
    const DXGI_FORMAT rawReqTranslated = hasInput
        ? TranslateScarlettFormatToDesktop(snapshot.Format, ScarlettFormatUse::ShaderResource)
        : DXGI_FORMAT_UNKNOWN;
    const DXGI_FORMAT reqFmt = hasInput
        ? MapDepthFormatToSrvFormat(rawReqTranslated)
        : DXGI_FORMAT_UNKNOWN;

    DXGI_FORMAT resolvedFmt = DXGI_FORMAT_UNKNOWN;
    if (IsTypelessResourceFormat(resFmt)) {
        const DXGI_FORMAT stencilForRes = MapStencilFormatToTypelessFamily(resFmt);
        const bool wantsStencil = (stencilForRes != DXGI_FORMAT_UNKNOWN) && (
            IsStencilSrvViewFormat(reqFmt) ||
            reqFmt == DXGI_FORMAT_R8_UINT ||
            (requestedStencilPlane && (
                reqFmt == DXGI_FORMAT_UNKNOWN ||
                IsTypelessResourceFormat(rawReqTranslated) ||
                IsDepthStencilDxgiFormat(snapshot.Format) ||
                IsDepthSrvViewFormat(reqFmt) ||
                reqFmt == DXGI_FORMAT_R8_UNORM)));
        if (wantsStencil) {
            resolvedFmt = stencilForRes;
        } else if (reqFmt != DXGI_FORMAT_UNKNOWN &&
            !IsTypelessResourceFormat(reqFmt) &&
            !IsDepthStencilDxgiFormat(reqFmt) &&
            GetTypelessFamily(reqFmt) == resFmt) {
            resolvedFmt = reqFmt;
        } else if (origTranslated != DXGI_FORMAT_UNKNOWN &&
                   !IsTypelessResourceFormat(origTranslated) &&
                   !IsDepthStencilDxgiFormat(origTranslated) &&
                   GetTypelessFamily(origTranslated) == resFmt) {
            resolvedFmt = origTranslated;
        } else {
            resolvedFmt = DefaultSrvFormatForTypeless(resFmt);
        }
    } else {
        if (IsDepthStencilDxgiFormat(resFmt)) {
            const DXGI_FORMAT resFamily = GetTypelessFamily(resFmt);
            const DXGI_FORMAT stencilForRes = MapStencilFormatToTypelessFamily(resFamily);
            if (stencilForRes != DXGI_FORMAT_UNKNOWN &&
                (IsStencilSrvViewFormat(reqFmt) || requestedStencilPlane || reqFmt == DXGI_FORMAT_R8_UINT)) {
                resolvedFmt = stencilForRes;
            } else if (reqFmt != DXGI_FORMAT_UNKNOWN &&
                !IsTypelessResourceFormat(reqFmt) &&
                !IsDepthStencilDxgiFormat(reqFmt) &&
                resFamily != DXGI_FORMAT_UNKNOWN &&
                GetTypelessFamily(reqFmt) == resFamily) {
                resolvedFmt = reqFmt;
            } else {
                resolvedFmt = MapDepthFormatToSrvFormat(resFmt);
            }
            diag.requiresTypelessResource = true;
        } else if (reqFmt == DXGI_FORMAT_UNKNOWN || reqFmt == resFmt) {
            resolvedFmt = resFmt;
        } else if ((reqFmt == DXGI_FORMAT_B4G4R4A4_UNORM || reqFmt == DXGI_FORMAT_B5G5R5A1_UNORM) &&
                   (resFmt == DXGI_FORMAT_R8G8B8A8_UNORM || resFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) {
            resolvedFmt = resFmt;
        } else if (reqFmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
                   (resFmt == DXGI_FORMAT_R11G11B10_FLOAT || resFmt == DXGI_FORMAT_R16G16B16A16_FLOAT)) {
            resolvedFmt = resFmt;
        } else {
            resolvedFmt = resFmt;
            const DXGI_FORMAT resFamily = GetTypelessFamily(resFmt);
            if (resFamily != DXGI_FORMAT_UNKNOWN && GetTypelessFamily(reqFmt) == resFamily) {
                diag.requiresTypelessResource = true;
            }
        }
    }

    diag.resolvedFormat = resolvedFmt;
    diag.unsupportedOnDevice =
        ((resDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0) ||
        IsDepthStencilDxgiFormat(resFmt) ||
        IsDepthStencilDxgiFormat(resolvedFmt) ||
        (resolvedFmt != DXGI_FORMAT_UNKNOWN && !SupportsShaderResource(device, resolvedFmt));

    if (!hasInput) {
        const bool forceE5AlphaOne =
            (resFmt == DXGI_FORMAT_R16G16B16A16_FLOAT) &&
            (originalScarlettFormat == DXGI_FORMAT_R9G9B9E5_SHAREDEXP ||
             origTranslated == DXGI_FORMAT_R9G9B9E5_SHAREDEXP);
        if (!IsTypelessResourceFormat(resFmt) && !IsDepthStencilDxgiFormat(resFmt) && !forceE5AlphaOne) {
            return finish(nullptr);
        }
        SynthesizeSrvDesc(resDesc, resolvedFmt, outDesc);
        if (forceE5AlphaOne) {
            outDesc.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 1, 2, 5);
            diag.componentMappingSanitized = true;
        }
        diag.synthesizedNullDesc = true;
        diag.modified = true;
        return finish(&outDesc);
    }

    outDesc = snapshot;
    outDesc.Format = resolvedFmt;
    UINT sanitizedMap = SanitizeShader4ComponentMapping(outDesc.Shader4ComponentMapping);
    // R9G9B9E5 has no alpha channel on console (reads 1.0); force W=1 when backed by RGBA16F.
    if (resolvedFmt == DXGI_FORMAT_R16G16B16A16_FLOAT &&
        (reqFmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP ||
         originalScarlettFormat == DXGI_FORMAT_R9G9B9E5_SHAREDEXP ||
         origTranslated == DXGI_FORMAT_R9G9B9E5_SHAREDEXP) &&
        ((sanitizedMap >> 9u) & 0x7u) == D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3) {
        sanitizedMap = (sanitizedMap & ~(0x7u << 9u)) |
            (static_cast<UINT>(D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1) << 9u);
    }
    const bool mapChanged = (sanitizedMap != outDesc.Shader4ComponentMapping);
    outDesc.Shader4ComponentMapping = sanitizedMap;

    bool dimChanged = false;
    bool boundsClamped = false;
    ReconcileSrvDimensionAndBounds(resDesc, resolvedFmt, outDesc, dimChanged, boundsClamped);
    const bool planeChanged = ReconcileSrvPlaneSlice(outDesc);
    diag.dimensionReconciled = dimChanged;
    diag.boundsClamped = boundsClamped;
    diag.componentMappingSanitized = mapChanged;
    diag.modified = (outDesc.Format != snapshot.Format) || dimChanged || boundsClamped || planeChanged || mapChanged;
    return finish(&outDesc);
}

// Reconciles a Desktop SRV descriptor and, when it is a typed 16-bit FLOAT/SINT
// buffer view, reinterprets it to its unsigned integer twin for shaders that
// access 16-bit halves through unsigned typed-buffer handles.
inline const D3D12_SHADER_RESOURCE_VIEW_DESC* ReconcileDesktopSrvDescForHalfView(
    ID3D12Device& device,
    ID3D12Resource* native,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* inDesc,
    D3D12_SHADER_RESOURCE_VIEW_DESC& outDesc,
    DXGI_FORMAT originalScarlettFormat = DXGI_FORMAT_UNKNOWN,
    ScarlettViewReconcileResult* outDiag = nullptr,
    HalfViewReinterpretInfo* outHalfInfo = nullptr) noexcept
{
    ScarlettViewReconcileResult diag{};
    const D3D12_SHADER_RESOURCE_VIEW_DESC* resolved = ReconcileDesktopSrvDesc(
        device, native, inDesc, outDesc, originalScarlettFormat, &diag);
    HalfViewReinterpretInfo halfInfo{};
    if (resolved != nullptr) {
        if (TryReinterpretBufferSrvForHalfView(outDesc, &halfInfo)) {
            diag.resolvedFormat = outDesc.Format;
            diag.modified = true;
            diag.unsupportedOnDevice =
                (outDesc.Format != DXGI_FORMAT_UNKNOWN &&
                 !view_reconcile_detail::SupportsShaderResource(device, outDesc.Format));
        }
    }
    if (outDiag) {
        *outDiag = diag;
    }
    if (outHalfInfo) {
        *outHalfInfo = halfInfo;
    }
    return resolved;
}

} // namespace pc_compat
