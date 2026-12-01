#pragma once

#include "desc_synthesis.h"
#include "half_views.h"

namespace pc_compat {

// Convert a StructuredBuffer UAV (Format=UNKNOWN, StructureByteStride>0, Flags=NONE,
// CounterOffsetInBytes==0) to a Desktop R32_TYPELESS RAW UAV when start offset is
// 16-byte aligned (D3D12 #345) and byte span is 4-byte aligned. Translated SM 6.6 DXIL
// shaders issue rawBufferStore against untyped/structured UAVs; NVIDIA GPUs drop
// rawBufferStore writes to structured UAVs. Callers must preserve the original
// structured EncodeBufferStride before calling this helper.
inline bool TryConvertStructuredBufferUavToRaw(D3D12_UNORDERED_ACCESS_VIEW_DESC& desc) noexcept
{
    if (desc.ViewDimension != D3D12_UAV_DIMENSION_BUFFER) {
        return false;
    }
    if ((desc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u) {
        return false;
    }
    if (desc.Format != DXGI_FORMAT_UNKNOWN || desc.Buffer.StructureByteStride == 0u ||
        desc.Buffer.NumElements == 0u || desc.Buffer.CounterOffsetInBytes != 0ull) {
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
    desc.Buffer.CounterOffsetInBytes = 0ull;
    desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    return true;
}

// Compute the byte range [startBytes, startBytes + spanBytes) of a StructuredBuffer or
// RAW ByteAddressBuffer UAV (with no counter) and report whether startBytes violates
// D3D12's 16-byte raw view alignment requirement (D3D12 #345).
inline bool TryComputeRawBufferUavRange(
    const D3D12_UNORDERED_ACCESS_VIEW_DESC& desc,
    UINT64& outStartBytes,
    UINT64& outSpanBytes,
    bool& outNeedsOffsetZeroShadow) noexcept
{
    outStartBytes = 0ull;
    outSpanBytes = 0ull;
    outNeedsOffsetZeroShadow = false;
    if (desc.ViewDimension != D3D12_UAV_DIMENSION_BUFFER ||
        desc.Buffer.NumElements == 0u ||
        desc.Buffer.CounterOffsetInBytes != 0ull) {
        return false;
    }
    const bool isRaw = (desc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u;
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

inline D3D12_UNORDERED_ACCESS_VIEW_DESC MakeOffsetZeroRawUavDesc(UINT64 spanBytes) noexcept
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
    desc.Format = DXGI_FORMAT_R32_TYPELESS;
    desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    desc.Buffer.FirstElement = 0ull;
    const UINT64 rawDwords = spanBytes / 4ull;
    desc.Buffer.NumElements = (rawDwords <= static_cast<UINT64>(UINT_MAX))
        ? static_cast<UINT>(rawDwords)
        : UINT_MAX;
    desc.Buffer.StructureByteStride = 0u;
    desc.Buffer.CounterOffsetInBytes = 0ull;
    desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    return desc;
}

// Compute the byte range [startBytes, startBytes + spanBytes) for ANY buffer UAV
// (RAW, Structured, or Typed) to construct its R32_TYPELESS FLAG_RAW twin descriptor.
// Counters are omitted on the raw twin because D3D12 RAW UAVs forbid counters.
inline bool TryComputeRawTwinBufferUavRange(
    const D3D12_UNORDERED_ACCESS_VIEW_DESC& desc,
    UINT64& outStartBytes,
    UINT64& outSpanBytes,
    bool& outNeedsOffsetZeroShadow) noexcept
{
    outStartBytes = 0ull;
    outSpanBytes = 0ull;
    outNeedsOffsetZeroShadow = false;
    if (desc.ViewDimension != D3D12_UAV_DIMENSION_BUFFER || desc.Buffer.NumElements == 0u) {
        return false;
    }
    const bool isRaw = (desc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u;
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

inline bool TryBuildRawTwinBufferUavDesc(
    const D3D12_UNORDERED_ACCESS_VIEW_DESC& srcDesc,
    D3D12_UNORDERED_ACCESS_VIEW_DESC& outRawDesc,
    UINT64& outStartBytes,
    UINT64& outSpanBytes,
    bool& outNeedsOffsetZeroShadow) noexcept
{
    outRawDesc = {};
    if (!TryComputeRawTwinBufferUavRange(srcDesc, outStartBytes, outSpanBytes, outNeedsOffsetZeroShadow)) {
        return false;
    }
    if (outNeedsOffsetZeroShadow) {
        outRawDesc = MakeOffsetZeroRawUavDesc((outSpanBytes + 3ull) & ~3ull);
        return true;
    }
    outRawDesc = MakeOffsetZeroRawUavDesc(outSpanBytes);
    outRawDesc.Buffer.FirstElement = outStartBytes / 4ull;
    return true;
}

inline const D3D12_UNORDERED_ACCESS_VIEW_DESC* ReconcileDesktopUavDesc(
    ID3D12Device& device,
    ID3D12Resource* native,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* inDesc,
    D3D12_UNORDERED_ACCESS_VIEW_DESC& outDesc,
    DXGI_FORMAT originalScarlettFormat = DXGI_FORMAT_UNKNOWN,
    ScarlettViewReconcileResult* outDiag = nullptr) noexcept
{
    using namespace view_reconcile_detail;

    outDesc = {};
    ScarlettViewReconcileResult diag{};
    auto finish = [&](const D3D12_UNORDERED_ACCESS_VIEW_DESC* result) noexcept {
        if (outDiag) {
            *outDiag = diag;
        }
        return result;
    };

    ID3D12Resource* unwrapped = nullptr;
    ResolveResourceAndOriginalFormat(native, unwrapped, originalScarlettFormat);

    D3D12_UNORDERED_ACCESS_VIEW_DESC snapshot{};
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

    auto reconcileBufferUav = [&](const D3D12_UNORDERED_ACCESS_VIEW_DESC& src,
                                  const D3D12_RESOURCE_DESC* bufferResDesc) noexcept {
        outDesc = src;
        if (outDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
            const bool isRaw = (outDesc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
            const bool isStridedTyped =
                ((static_cast<UINT>(outDesc.Buffer.Flags) & kScarlettBufferFlagStridedTyped) != 0u) && !isRaw;
            const bool isStructured = (outDesc.Buffer.StructureByteStride != 0u) && !isRaw && !isStridedTyped;
            bool boundsClamped = false;
            bool strideFixed = false;
            if (isRaw) {
                // Raw UAVs require DXGI_FORMAT_R32_TYPELESS, StructureByteStride == 0,
                // and 16-byte aligned FirstElement (multiple of 4 dwords, D3D12 #345).
                outDesc.Format = DXGI_FORMAT_R32_TYPELESS;
                if (outDesc.Buffer.StructureByteStride != 0u) {
                    outDesc.Buffer.StructureByteStride = 0u;
                    strideFixed = true;
                }
                if ((static_cast<UINT>(outDesc.Buffer.Flags) & kScarlettBufferFlagStridedTyped) != 0u) {
                    outDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                }
                if ((outDesc.Buffer.FirstElement & 3ull) != 0ull) {
                    outDesc.Buffer.FirstElement &= ~3ull;
                    boundsClamped = true;
                }
                if (bufferResDesc) {
                    boundsClamped = ClampBufferRange(
                        bufferResDesc->Width, 4u, outDesc.Buffer.FirstElement, outDesc.Buffer.NumElements) ||
                        boundsClamped;
                }
                diag.resolvedFormat = outDesc.Format;
                diag.boundsClamped = boundsClamped;
                diag.modified = (outDesc.Format != src.Format) || strideFixed || boundsClamped;
                return finish(&outDesc);
            }
            if (isStridedTyped) {
                // GDKX 261000 gen9/d3d12_xs.h:16318 (D3D12XBOX_BUFFER_UAV_FLAG_STRIDED_TYPED):
                // NumElements holds byte offset; StructureByteStride is allowed with a known format.
                DXGI_FORMAT fmt = StripSrgbDxgiFormat(
                    TranslateScarlettFormatToDesktop(outDesc.Format, ScarlettFormatUse::UnorderedAccess));
                if (IsTypelessResourceFormat(fmt)) {
                    const DXGI_FORMAT concrete = FallbackUavFormatInFamily(device, fmt, DefaultUavFormatForTypeless(fmt));
                    if (concrete != DXGI_FORMAT_UNKNOWN) {
                        fmt = concrete;
                    }
                }
                if (fmt == DXGI_FORMAT_R16_UNORM &&
                    !SupportsTypedUavStore(device, DXGI_FORMAT_R16_UNORM) &&
                    SupportsTypedUavStore(device, DXGI_FORMAT_R16_UINT)) {
                    fmt = DXGI_FORMAT_R16_UINT;
                }
                const UINT elemBytes = TypedFormatElementBytes(fmt);
                if (fmt == DXGI_FORMAT_UNKNOWN || elemBytes == 0u) {
                    outDesc.Format = fmt;
                    outDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
                    diag.resolvedFormat = fmt;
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
                        outDesc.Format = fmt;
                        outDesc.Buffer.FirstElement = startBytes / static_cast<UINT64>(elemBytes);
                        outDesc.Buffer.NumElements = 1u;
                        outDesc.Buffer.StructureByteStride = 0u;
                        outDesc.Buffer.CounterOffsetInBytes = 0ull;
                        outDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
                        diag.unsupportedOnDevice = !SupportsTypedUavStore(device, fmt);
                    } else {
                        outDesc.Format = DXGI_FORMAT_R32_TYPELESS;
                        outDesc.Buffer.FirstElement = (startBytes & ~15ull) / 4ull;
                        outDesc.Buffer.NumElements = 1u;
                        outDesc.Buffer.StructureByteStride = 0u;
                        outDesc.Buffer.CounterOffsetInBytes = 0ull;
                        outDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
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
                    outDesc.Format = fmt;
                    outDesc.Buffer.FirstElement = startBytes / static_cast<UINT64>(elemBytes);
                    outDesc.Buffer.NumElements = static_cast<UINT>(elemCount);
                    outDesc.Buffer.StructureByteStride = 0u;
                    outDesc.Buffer.CounterOffsetInBytes = 0ull;
                    outDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
                    diag.unsupportedOnDevice = !SupportsTypedUavStore(device, fmt);
                } else {
                    if ((startBytes & 15ull) != 0ull) {
                        startBytes &= ~15ull;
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
                    outDesc.Buffer.CounterOffsetInBytes = 0ull;
                    outDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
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
                outDesc.Format = DXGI_FORMAT_UNKNOWN;
                if (bufferResDesc) {
                    boundsClamped = ClampBufferRange(
                        bufferResDesc->Width, outDesc.Buffer.StructureByteStride,
                        outDesc.Buffer.FirstElement, outDesc.Buffer.NumElements);
                }
                diag.resolvedFormat = outDesc.Format;
                diag.boundsClamped = boundsClamped;
                diag.modified = (outDesc.Format != src.Format) || boundsClamped;
                return finish(&outDesc);
            }
            DXGI_FORMAT fmt = StripSrgbDxgiFormat(
                TranslateScarlettFormatToDesktop(outDesc.Format, ScarlettFormatUse::UnorderedAccess));
            if (IsTypelessResourceFormat(fmt)) {
                const DXGI_FORMAT concrete = FallbackUavFormatInFamily(device, fmt, DefaultUavFormatForTypeless(fmt));
                if (concrete != DXGI_FORMAT_UNKNOWN) {
                    fmt = concrete;
                }
            }
            if (fmt == DXGI_FORMAT_R16_UNORM &&
                !SupportsTypedUavStore(device, DXGI_FORMAT_R16_UNORM) &&
                SupportsTypedUavStore(device, DXGI_FORMAT_R16_UINT)) {
                fmt = DXGI_FORMAT_R16_UINT;
            }
            outDesc.Format = fmt;
            if (bufferResDesc) {
                const UINT elemBytes = TypedFormatElementBytes(outDesc.Format);
                boundsClamped = ClampBufferRange(
                    bufferResDesc->Width, elemBytes, outDesc.Buffer.FirstElement, outDesc.Buffer.NumElements);
            }
            diag.resolvedFormat = fmt;
            diag.boundsClamped = boundsClamped;
            diag.modified = (outDesc.Format != src.Format) || boundsClamped;
            diag.unsupportedOnDevice = (fmt != DXGI_FORMAT_UNKNOWN && !SupportsTypedUavStore(device, fmt));
            return finish(&outDesc);
        }
        diag.resolvedFormat = outDesc.Format;
        return finish(&outDesc);
    };

    if (!unwrapped) {
        if (!hasInput) {
            return finish(nullptr);
        }
        if (snapshot.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
            return reconcileBufferUav(snapshot, nullptr);
        }
        outDesc = snapshot;
        DXGI_FORMAT fmt = StripSrgbDxgiFormat(
            TranslateScarlettFormatToDesktop(outDesc.Format, ScarlettFormatUse::UnorderedAccess));
        if (IsTypelessResourceFormat(fmt)) {
            const DXGI_FORMAT concrete = FallbackUavFormatInFamily(device, fmt, DefaultUavFormatForTypeless(fmt));
            if (concrete != DXGI_FORMAT_UNKNOWN) {
                fmt = concrete;
            }
        }
        if (fmt == DXGI_FORMAT_B4G4R4A4_UNORM && !SupportsTypedUavStore(device, DXGI_FORMAT_B4G4R4A4_UNORM)) {
            fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        } else if (fmt == DXGI_FORMAT_B5G5R5A1_UNORM && !SupportsTypedUavStore(device, DXGI_FORMAT_B5G5R5A1_UNORM)) {
            fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        } else if (fmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
                   !SupportsTypedUavStore(device, DXGI_FORMAT_R9G9B9E5_SHAREDEXP)) {
            fmt = SupportsTypedUavStore(device, DXGI_FORMAT_R11G11B10_FLOAT)
                ? DXGI_FORMAT_R11G11B10_FLOAT
                : DXGI_FORMAT_R16G16B16A16_FLOAT;
        }
        if (fmt == DXGI_FORMAT_R16_UNORM &&
            !SupportsTypedUavStore(device, DXGI_FORMAT_R16_UNORM) &&
            SupportsTypedUavStore(device, DXGI_FORMAT_R16_UINT)) {
            fmt = DXGI_FORMAT_R16_UINT;
        }
        outDesc.Format = fmt;
        diag.resolvedFormat = fmt;
        diag.modified = (outDesc.Format != snapshot.Format);
        diag.unsupportedOnDevice = (fmt != DXGI_FORMAT_UNKNOWN && !SupportsTypedUavStore(device, fmt));
        return finish(&outDesc);
    }

    const D3D12_RESOURCE_DESC resDesc = unwrapped->GetDesc();
    const DXGI_FORMAT resFmt = resDesc.Format;
    diag.nativeResourceFormat = resFmt;

    if (resDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (!hasInput) {
            return finish(nullptr);
        }
        return reconcileBufferUav(snapshot, &resDesc);
    }

    const DXGI_FORMAT origLinear = StripSrgbDxgiFormat(
        TranslateScarlettFormatToDesktop(originalScarlettFormat, ScarlettFormatUse::UnorderedAccess));
    const DXGI_FORMAT reqLinear = hasInput
        ? StripSrgbDxgiFormat(TranslateScarlettFormatToDesktop(snapshot.Format, ScarlettFormatUse::UnorderedAccess))
        : DXGI_FORMAT_UNKNOWN;

    DXGI_FORMAT resolvedFmt = DXGI_FORMAT_UNKNOWN;
    if (IsTypelessResourceFormat(resFmt)) {
        DXGI_FORMAT candidate = DXGI_FORMAT_UNKNOWN;
        if (reqLinear != DXGI_FORMAT_UNKNOWN &&
            !IsTypelessDxgiFormat(reqLinear) &&
            !IsDepthStencilDxgiFormat(reqLinear) &&
            GetTypelessFamily(reqLinear) == resFmt) {
            candidate = reqLinear;
        } else if (origLinear != DXGI_FORMAT_UNKNOWN &&
                   !IsTypelessDxgiFormat(origLinear) &&
                   !IsDepthStencilDxgiFormat(origLinear) &&
                   GetTypelessFamily(origLinear) == resFmt) {
            candidate = origLinear;
        } else {
            candidate = DefaultUavFormatForTypeless(resFmt);
        }

        const DXGI_FORMAT supported = FallbackUavFormatInFamily(device, resFmt, candidate);
        resolvedFmt = (supported != DXGI_FORMAT_UNKNOWN) ? supported : candidate;
    } else {
        if (IsSrgbDxgiFormat(resFmt)) {
            resolvedFmt = StripSrgbDxgiFormat(resFmt);
            diag.requiresTypelessResource = true;
        } else if (reqLinear == DXGI_FORMAT_UNKNOWN || reqLinear == resFmt) {
            resolvedFmt = resFmt;
        } else if ((reqLinear == DXGI_FORMAT_B4G4R4A4_UNORM || reqLinear == DXGI_FORMAT_B5G5R5A1_UNORM) &&
                   resFmt == DXGI_FORMAT_R8G8B8A8_UNORM) {
            resolvedFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        } else if (reqLinear == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
                   (resFmt == DXGI_FORMAT_R11G11B10_FLOAT || resFmt == DXGI_FORMAT_R16G16B16A16_FLOAT)) {
            resolvedFmt = resFmt;
        } else if (!IsDepthStencilDxgiFormat(resFmt)) {
            resolvedFmt = resFmt;
            const DXGI_FORMAT resFamily = GetTypelessFamily(resFmt);
            if (resFamily != DXGI_FORMAT_UNKNOWN && GetTypelessFamily(reqLinear) == resFamily) {
                diag.requiresTypelessResource = true;
            }
        } else {
            resolvedFmt = reqLinear;
        }

        if (resolvedFmt != DXGI_FORMAT_UNKNOWN && !SupportsTypedUavStore(device, resolvedFmt)) {
            const DXGI_FORMAT family = GetTypelessFamily(resFmt);
            if (family != DXGI_FORMAT_UNKNOWN &&
                FallbackUavFormatInFamily(device, family, DXGI_FORMAT_UNKNOWN) != DXGI_FORMAT_UNKNOWN) {
                diag.requiresTypelessResource = true;
            }
        }
    }

    diag.resolvedFormat = resolvedFmt;
    diag.unsupportedOnDevice =
        ((resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0) ||
        IsSrgbDxgiFormat(resFmt) ||
        IsSrgbDxgiFormat(resolvedFmt) ||
        IsDepthStencilDxgiFormat(resolvedFmt) ||
        (resolvedFmt != DXGI_FORMAT_UNKNOWN && !SupportsTypedUavStore(device, resolvedFmt));

    if (!hasInput) {
        if (!IsTypelessResourceFormat(resFmt) &&
            !IsDepthStencilDxgiFormat(resFmt) &&
            !IsSrgbDxgiFormat(resFmt)) {
            return finish(nullptr);
        }
        SynthesizeUavDesc(resDesc, resolvedFmt, outDesc);
        diag.synthesizedNullDesc = true;
        diag.modified = true;
        return finish(&outDesc);
    }

    outDesc = snapshot;
    outDesc.Format = resolvedFmt;
    bool dimChanged = false;
    bool boundsClamped = false;
    ReconcileUavDimensionAndBounds(resDesc, outDesc, dimChanged, boundsClamped);
    diag.dimensionReconciled = dimChanged;
    diag.boundsClamped = boundsClamped;
    diag.modified = (outDesc.Format != snapshot.Format) || dimChanged || boundsClamped;
    return finish(&outDesc);
}

// Reconciles a Desktop UAV descriptor and, when it is a typed 16-bit FLOAT/SINT
// buffer view, reinterprets it to its unsigned integer twin for shaders that
// access 16-bit halves through unsigned typed-buffer handles.
inline const D3D12_UNORDERED_ACCESS_VIEW_DESC* ReconcileDesktopUavDescForHalfView(
    ID3D12Device& device,
    ID3D12Resource* native,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* inDesc,
    D3D12_UNORDERED_ACCESS_VIEW_DESC& outDesc,
    DXGI_FORMAT originalScarlettFormat = DXGI_FORMAT_UNKNOWN,
    ScarlettViewReconcileResult* outDiag = nullptr,
    HalfViewReinterpretInfo* outHalfInfo = nullptr) noexcept
{
    ScarlettViewReconcileResult diag{};
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* resolved = ReconcileDesktopUavDesc(
        device, native, inDesc, outDesc, originalScarlettFormat, &diag);
    HalfViewReinterpretInfo halfInfo{};
    if (resolved != nullptr) {
        // Preserve diagnostic visibility if ReconcileDesktopUavDesc substituted
        // R16_UNORM -> R16_UINT on a device lacking R16_UNORM typed UAV store.
        const DXGI_FORMAT requestedLinear = view_reconcile_detail::StripSrgbDxgiFormat(
            TranslateScarlettFormatToDesktop(diag.requestedFormat, ScarlettFormatUse::UnorderedAccess));
        if (IsTypedBufferUavDesc(outDesc) &&
            requestedLinear == DXGI_FORMAT_R16_UNORM &&
            outDesc.Format == DXGI_FORMAT_R16_UINT) {
            halfInfo.kind = HalfViewFormatKind::InexactConversion;
            halfInfo.originalFormat = requestedLinear;
            halfInfo.effectiveFormat = outDesc.Format;
            halfInfo.encodedStride = EncodeHalfViewUnsignedBufferStride(outDesc.Format);
            halfInfo.inexact = true;
        } else if (TryReinterpretBufferUavForHalfView(outDesc, &halfInfo)) {
            diag.resolvedFormat = outDesc.Format;
            diag.modified = true;
            diag.unsupportedOnDevice =
                (outDesc.Format != DXGI_FORMAT_UNKNOWN &&
                 !view_reconcile_detail::SupportsTypedUavStore(device, outDesc.Format));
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

// Extract the Texture2D/Texture2DArray plane slice from a UAV description.
[[nodiscard]] inline UINT ExtractUavPlaneSlice(
    const D3D12_UNORDERED_ACCESS_VIEW_DESC& uavDesc) noexcept
{
    if (uavDesc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D) {
        return uavDesc.Texture2D.PlaneSlice;
    }
    if (uavDesc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) {
        return uavDesc.Texture2DArray.PlaneSlice;
    }
    return 0u;
}

// Map a depth/stencil/sRGB/unsupported UAV view format to a desktop typed-UAV-safe format
// for shadow colour-twin UAVs.
[[nodiscard]] inline DXGI_FORMAT MapShadowUavViewFormat(
    ID3D12Device* device,
    DXGI_FORMAT viewFormat,
    UINT planeSlice = 0u,
    DXGI_FORMAT sourceFormat = DXGI_FORMAT_UNKNOWN) noexcept
{
    if (planeSlice == 1u && view_reconcile_detail::IsStencilBearingDepthFormat(sourceFormat)) {
        return DXGI_FORMAT_R8_UINT;
    }
    switch (viewFormat) {
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        return DXGI_FORMAT_R8_UINT;
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
    case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        return (device && view_reconcile_detail::SupportsTypedUavStore(*device, DXGI_FORMAT_R11G11B10_FLOAT))
            ? DXGI_FORMAT_R11G11B10_FLOAT
            : DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return viewFormat;
    }
}

// Map a source resource format to a UAV-compatible desktop colour-twin resource format.
[[nodiscard]] inline DXGI_FORMAT MapShadowUavResourceFormat(
    ID3D12Device& device,
    DXGI_FORMAT format,
    DXGI_FORMAT requestedViewFormat = DXGI_FORMAT_UNKNOWN,
    UINT planeSlice = 0u) noexcept
{
    const bool wantsStencil =
        view_reconcile_detail::Is8BitStencilShadowUavFormat(requestedViewFormat) ||
        planeSlice == 1u;
    switch (format) {
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_R16_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        if (wantsStencil && format != DXGI_FORMAT_D32_FLOAT) {
            return DXGI_FORMAT_R8_TYPELESS;
        }
        return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
        if (wantsStencil) {
            return DXGI_FORMAT_R8_TYPELESS;
        }
        return view_reconcile_detail::Is16BitShadowUavFormat(requestedViewFormat)
            ? DXGI_FORMAT_R16_TYPELESS
            : DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
    case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        return view_reconcile_detail::SupportsTypedUavStore(device, DXGI_FORMAT_R11G11B10_FLOAT)
            ? DXGI_FORMAT_R11G11B10_FLOAT
            : DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        break;
    }
    if (view_reconcile_detail::IsTypelessResourceFormat(format)) {
        if (view_reconcile_detail::FallbackUavFormatInFamily(
                device, format, DXGI_FORMAT_UNKNOWN) != DXGI_FORMAT_UNKNOWN) {
            return format;
        }
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    if (format == DXGI_FORMAT_UNKNOWN ||
        view_reconcile_detail::IsSrgbDxgiFormat(format) ||
        !view_reconcile_detail::SupportsTypedUavStore(device, format)) {
        const DXGI_FORMAT family = view_reconcile_detail::GetTypelessFamily(format);
        if (family != DXGI_FORMAT_UNKNOWN &&
            view_reconcile_detail::FallbackUavFormatInFamily(
                device, family, DXGI_FORMAT_UNKNOWN) != DXGI_FORMAT_UNKNOWN) {
            return family;
        }
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    return format;
}

} // namespace pc_compat
