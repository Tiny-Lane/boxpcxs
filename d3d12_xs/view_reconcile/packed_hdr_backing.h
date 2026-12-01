#pragma once

#include "packed_hdr.h"
#include "../srv_backing/srv_backing_formats.h"

namespace pc_compat::view_reconcile_detail {

// ReconcileDesktopSrvDesc supplies the requested format and normalized subresource
// range. A successful twin has exactly the source geometry and uses that same range.
[[nodiscard]] inline bool TryCreatePackedHdrSrvTwin(
    ID3D12Device& device, ID3D12Resource* sourceNative, DXGI_FORMAT viewFormat,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outTwin) noexcept
{
    if (!sourceNative) {
        return false;
    }
    const D3D12_RESOURCE_DESC sourceDesc = sourceNative->GetDesc();
    if (!CanCopyPackedHdrSrv(sourceDesc) ||
        ClassifyPackedHdrSrv(sourceDesc.Format, DXGI_FORMAT_UNKNOWN, viewFormat) != PackedHdrSrvMode::BitCopy) {
        return false;
    }
    D3D12_RESOURCE_DESC twinDesc{};
    return srv_backing::CrossFormatAliasTwinRegistry::Instance().GetOrCreateTwin(
        &device, sourceNative, sourceDesc, viewFormat, outTwin, twinDesc);
}

} // namespace pc_compat::view_reconcile_detail
