#pragma once

#include "desc_synthesis.h"

namespace pc_compat {

inline const D3D12_DEPTH_STENCIL_VIEW_DESC* ReconcileDesktopDsvDesc(
    ID3D12Device& device,
    ID3D12Resource* native,
    const D3D12_DEPTH_STENCIL_VIEW_DESC* inDesc,
    D3D12_DEPTH_STENCIL_VIEW_DESC& outDesc,
    DXGI_FORMAT originalScarlettFormat = DXGI_FORMAT_UNKNOWN,
    ScarlettViewReconcileResult* outDiag = nullptr) noexcept
{
    using namespace view_reconcile_detail;

    outDesc = {};
    ScarlettViewReconcileResult diag{};
    auto finish = [&](const D3D12_DEPTH_STENCIL_VIEW_DESC* result) noexcept {
        if (outDiag) {
            *outDiag = diag;
        }
        return result;
    };

    ID3D12Resource* unwrapped = nullptr;
    ResolveResourceAndOriginalFormat(native, unwrapped, originalScarlettFormat);

    D3D12_DEPTH_STENCIL_VIEW_DESC snapshot{};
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
        DXGI_FORMAT mapped = TranslateScarlettFormatToDesktop(outDesc.Format, ScarlettFormatUse::DepthStencil);
        if (IsTypelessResourceFormat(mapped)) {
            const DXGI_FORMAT concrete = DefaultDsvFormatForTypeless(mapped);
            if (concrete != DXGI_FORMAT_UNKNOWN) {
                mapped = concrete;
            }
        }
        outDesc.Format = mapped;
        diag.resolvedFormat = outDesc.Format;
        diag.modified = (outDesc.Format != snapshot.Format);
        diag.unsupportedOnDevice = (outDesc.Format != DXGI_FORMAT_UNKNOWN && !SupportsDepthStencil(device, outDesc.Format));
        return finish(&outDesc);
    }

    const D3D12_RESOURCE_DESC resDesc = unwrapped->GetDesc();
    const DXGI_FORMAT resFmt = resDesc.Format;
    diag.nativeResourceFormat = resFmt;

    const DXGI_FORMAT reqFmt = hasInput
        ? TranslateScarlettFormatToDesktop(snapshot.Format, ScarlettFormatUse::DepthStencil)
        : DXGI_FORMAT_UNKNOWN;

    DXGI_FORMAT resolvedFmt = DXGI_FORMAT_UNKNOWN;
    if (IsTypelessResourceFormat(resFmt)) {
        const DXGI_FORMAT dsvFmt = DefaultDsvFormatForTypeless(resFmt);
        resolvedFmt = (dsvFmt != DXGI_FORMAT_UNKNOWN) ? dsvFmt : reqFmt;
    } else if (IsDepthStencilDxgiFormat(resFmt)) {
        resolvedFmt = resFmt;
    } else {
        resolvedFmt = reqFmt;
    }

    diag.resolvedFormat = resolvedFmt;
    diag.unsupportedOnDevice =
        ((resDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0) ||
        (resolvedFmt == DXGI_FORMAT_UNKNOWN) ||
        !SupportsDepthStencil(device, resolvedFmt);

    if (!hasInput) {
        if (!IsTypelessResourceFormat(resFmt) && IsDepthStencilDxgiFormat(resFmt)) {
            return finish(nullptr);
        }
        SynthesizeDsvDesc(resDesc, resolvedFmt, outDesc);
        diag.synthesizedNullDesc = true;
        diag.modified = true;
        return finish(&outDesc);
    }

    outDesc = snapshot;
    outDesc.Format = resolvedFmt;
    bool dimChanged = false;
    bool boundsClamped = false;
    ReconcileDsvDimensionAndBounds(resDesc, resolvedFmt, outDesc, dimChanged, boundsClamped);
    diag.dimensionReconciled = dimChanged;
    diag.boundsClamped = boundsClamped;
    diag.modified = (outDesc.Format != snapshot.Format) || dimChanged || boundsClamped;
    return finish(&outDesc);
}

} // namespace pc_compat
