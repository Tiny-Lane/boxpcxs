#pragma once

#include "../view_reconcile/desc_synthesis.h"

namespace pc_compat::descriptor_bridge_detail {

// A null resource does not erase the texture type the shader expects. The
// caller has already reconciled the view and checked the replacement format.
inline D3D12_SHADER_RESOURCE_VIEW_DESC NullTextureSrv(
    const D3D12_RESOURCE_DESC& resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* view,
    DXGI_FORMAT format) noexcept
{
    D3D12_SHADER_RESOURCE_VIEW_DESC out{};
    if (view && view->ViewDimension >= D3D12_SRV_DIMENSION_TEXTURE1D &&
        view->ViewDimension <= D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) {
        out = *view;
        out.Format = format;
        out.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (format != view->Format) view_reconcile_detail::ReconcileSrvPlaneSlice(out);
    } else {
        view_reconcile_detail::SynthesizeSrvDesc(resource, format, out);
        if (out.ViewDimension == D3D12_SRV_DIMENSION_UNKNOWN) {
            out.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            out.Texture2D = {0u, 1u, 0u, 0.0f};
        }
    }
    return out;
}

inline D3D12_UNORDERED_ACCESS_VIEW_DESC NullTextureUav(
    const D3D12_RESOURCE_DESC& resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC* view,
    DXGI_FORMAT format) noexcept
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC out{};
    if (view && ((view->ViewDimension >= D3D12_UAV_DIMENSION_TEXTURE1D &&
                  view->ViewDimension <= D3D12_UAV_DIMENSION_TEXTURE2DARRAY) ||
                 view->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE3D)) {
        out = *view;
        out.Format = format;
        if (format != view->Format) {
            if (out.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D) out.Texture2D.PlaneSlice = 0u;
            if (out.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY) out.Texture2DArray.PlaneSlice = 0u;
        }
    } else {
        view_reconcile_detail::SynthesizeUavDesc(resource, format, out);
        if (out.ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN) {
            out.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        }
    }
    return out;
}

} // namespace pc_compat::descriptor_bridge_detail
