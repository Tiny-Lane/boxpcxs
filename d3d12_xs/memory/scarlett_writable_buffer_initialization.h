#pragma once

#include <d3d12.h>
#include <wrl/client.h>

namespace pc_compat {

class ScarlettUmaUploader;
struct WritableBufferFamilyPlan;

// The caller reserves the deferred members and revalidates their registrations
// and mappings before publishing. The uploader must stay device-owned and
// unregistered for asynchronous uploads. Only a completed upload changes out.
HRESULT InitializeWritableBufferFamily(ID3D12Device& device,
    ScarlettUmaUploader& synchronousUploader, const WritableBufferFamilyPlan& plan,
    const D3D12_RESOURCE_DESC& compatibleDesc, Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept;

} // namespace pc_compat
