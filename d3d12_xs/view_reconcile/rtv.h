#pragma once

#include "desc_synthesis.h"
#include "packed_hdr.h"

namespace pc_compat {

inline const D3D12_RENDER_TARGET_VIEW_DESC* ReconcileDesktopRtvDesc(
    ID3D12Device& device,
    ID3D12Resource* native,
    const D3D12_RENDER_TARGET_VIEW_DESC* inDesc,
    D3D12_RENDER_TARGET_VIEW_DESC& outDesc,
    DXGI_FORMAT originalScarlettFormat = DXGI_FORMAT_UNKNOWN,
    ScarlettViewReconcileResult* outDiag = nullptr) noexcept
{
    using namespace view_reconcile_detail;

    outDesc = {};
    ScarlettViewReconcileResult diag{};
    auto finish = [&](const D3D12_RENDER_TARGET_VIEW_DESC* result) noexcept {
        if (outDiag) {
            *outDiag = diag;
        }
        return result;
    };

    ID3D12Resource* unwrapped = nullptr;
    ResolveResourceAndOriginalFormat(native, unwrapped, originalScarlettFormat);

    D3D12_RENDER_TARGET_VIEW_DESC snapshot{};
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

    if (!unwrapped) {
        if (!hasInput) {
            return finish(nullptr);
        }
        outDesc = snapshot;
        outDesc.Format = TranslateScarlettFormatToDesktop(outDesc.Format, ScarlettFormatUse::RenderTarget);
        if (IsTypelessResourceFormat(outDesc.Format)) {
            const DXGI_FORMAT concrete = DefaultRtvFormatForTypeless(outDesc.Format, false);
            if (concrete != DXGI_FORMAT_UNKNOWN) {
                outDesc.Format = concrete;
            }
        }
        if (outDesc.Format == DXGI_FORMAT_B4G4R4A4_UNORM &&
            !SupportsRenderTarget(device, DXGI_FORMAT_B4G4R4A4_UNORM)) {
            outDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        } else if (outDesc.Format == DXGI_FORMAT_B5G5R5A1_UNORM &&
                   !SupportsRenderTarget(device, DXGI_FORMAT_B5G5R5A1_UNORM)) {
            outDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        } else if (outDesc.Format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
                   !SupportsRenderTarget(device, DXGI_FORMAT_R9G9B9E5_SHAREDEXP)) {
            outDesc.Format = SupportsRenderTarget(device, kRgb9e5PreferredStandIn)
                ? kRgb9e5PreferredStandIn
                : kRgb9e5FallbackStandIn;
        }
        bool planeSanitized = false;
        if (outDesc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D && outDesc.Texture2D.PlaneSlice != 0u) {
            outDesc.Texture2D.PlaneSlice = 0u;
            planeSanitized = true;
        } else if (outDesc.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY &&
                   outDesc.Texture2DArray.PlaneSlice != 0u) {
            outDesc.Texture2DArray.PlaneSlice = 0u;
            planeSanitized = true;
        }
        diag.resolvedFormat = outDesc.Format;
        diag.modified = (outDesc.Format != snapshot.Format) || planeSanitized;
        diag.unsupportedOnDevice = (outDesc.Format != DXGI_FORMAT_UNKNOWN && !SupportsRenderTarget(device, outDesc.Format));
        return finish(&outDesc);
    }

    const D3D12_RESOURCE_DESC resDesc = unwrapped->GetDesc();
    const DXGI_FORMAT resFmt = resDesc.Format;
    diag.nativeResourceFormat = resFmt;

    if (resDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (!hasInput) {
            return finish(nullptr);
        }
        outDesc = snapshot;
        outDesc.Format = TranslateScarlettFormatToDesktop(outDesc.Format, ScarlettFormatUse::RenderTarget);
        if (IsTypelessResourceFormat(outDesc.Format)) {
            const DXGI_FORMAT concrete = DefaultRtvFormatForTypeless(outDesc.Format, false);
            if (concrete != DXGI_FORMAT_UNKNOWN) {
                outDesc.Format = concrete;
            }
        }
        bool boundsClamped = false;
        if (outDesc.ViewDimension == D3D12_RTV_DIMENSION_BUFFER) {
            const UINT elemBytes = GetUncompressedDxgiFormatBytes(outDesc.Format);
            boundsClamped = ClampBufferRange(
                resDesc.Width, elemBytes, outDesc.Buffer.FirstElement, outDesc.Buffer.NumElements);
        }
        diag.resolvedFormat = outDesc.Format;
        diag.boundsClamped = boundsClamped;
        diag.modified = (outDesc.Format != snapshot.Format) || boundsClamped;
        return finish(&outDesc);
    }

    const DXGI_FORMAT origTranslated =
        TranslateScarlettFormatToDesktop(originalScarlettFormat, ScarlettFormatUse::RenderTarget);
    const DXGI_FORMAT reqFmt = hasInput
        ? TranslateScarlettFormatToDesktop(snapshot.Format, ScarlettFormatUse::RenderTarget)
        : DXGI_FORMAT_UNKNOWN;

    DXGI_FORMAT resolvedFmt = DXGI_FORMAT_UNKNOWN;
    bool packedHdrRtvMismatch = false;
    if (IsRgb9e5StandInResourceFormat(resFmt) &&
        origTranslated == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
        (reqFmt == DXGI_FORMAT_UNKNOWN || reqFmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP)) {
        resolvedFmt = ResolveRgb9e5StandInResourceFormat(resFmt);
    } else if (IsRgb9e5StandInResourceFormat(resFmt) &&
               (reqFmt == DXGI_FORMAT_R32_UINT || reqFmt == DXGI_FORMAT_R32_SINT)) {
        resolvedFmt = reqFmt;
        packedHdrRtvMismatch = true;
    } else if (IsTypelessResourceFormat(resFmt)) {
        if (reqFmt != DXGI_FORMAT_UNKNOWN &&
            !IsTypelessDxgiFormat(reqFmt) &&
            !IsDepthStencilDxgiFormat(reqFmt) &&
            GetDxgiTypelessFamily(reqFmt) == resFmt) {
            resolvedFmt = reqFmt;
        } else if (origTranslated != DXGI_FORMAT_UNKNOWN &&
                   !IsTypelessDxgiFormat(origTranslated) &&
                   !IsDepthStencilDxgiFormat(origTranslated) &&
                   GetDxgiTypelessFamily(origTranslated) == resFmt) {
            resolvedFmt = origTranslated;
        } else {
            // Concrete _SRGB resources promoted to _TYPELESS carry originalScarlettFormat
            // and are handled by the origTranslated branch above. Do not guess _SRGB from
            // ALLOW_UNORDERED_ACCESS because CreateUmaResource synthetically injects UAV
            // on linear non-BC/non-sRGB textures in translated-only mode.
            resolvedFmt = DefaultRtvFormatForTypeless(resFmt, false);
        }
    } else {
        if (reqFmt == DXGI_FORMAT_UNKNOWN) {
            resolvedFmt = resFmt;
        } else if (reqFmt == resFmt) {
            resolvedFmt = resFmt;
        } else if ((reqFmt == DXGI_FORMAT_B4G4R4A4_UNORM || reqFmt == DXGI_FORMAT_B5G5R5A1_UNORM) &&
                   (resFmt == DXGI_FORMAT_R8G8B8A8_UNORM || resFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) {
            resolvedFmt = resFmt;
        } else if (!IsDepthStencilDxgiFormat(resFmt)) {
            resolvedFmt = resFmt;
            const DXGI_FORMAT resFamily = GetDxgiTypelessFamily(resFmt);
            if (resFamily != DXGI_FORMAT_UNKNOWN && GetDxgiTypelessFamily(reqFmt) == resFamily) {
                diag.requiresTypelessResource = true;
            }
        } else {
            resolvedFmt = reqFmt;
        }
    }

    diag.resolvedFormat = resolvedFmt;
    diag.unsupportedOnDevice =
        packedHdrRtvMismatch ||
        ((resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0) ||
        (resolvedFmt != DXGI_FORMAT_UNKNOWN && !SupportsRenderTarget(device, resolvedFmt));

    if (!hasInput) {
        if (!IsTypelessResourceFormat(resFmt) && !IsDepthStencilDxgiFormat(resFmt)) {
            return finish(nullptr);
        }
        SynthesizeRtvDesc(resDesc, resolvedFmt, outDesc);
        diag.synthesizedNullDesc = true;
        diag.modified = true;
        return finish(&outDesc);
    }

    outDesc = snapshot;
    outDesc.Format = resolvedFmt;
    bool dimChanged = false;
    bool boundsClamped = false;
    ReconcileRtvDimensionAndBounds(resDesc, outDesc, dimChanged, boundsClamped);
    diag.dimensionReconciled = dimChanged;
    diag.boundsClamped = boundsClamped;
    diag.modified = (outDesc.Format != snapshot.Format) || dimChanged || boundsClamped;
    return finish(&outDesc);
}

} // namespace pc_compat
