#pragma once

#include "../scarlett_gpu_written_tracker.h"
#include "scarlett_writable_buffer_family.h"

#include <d3d12.h>
#include <wrl/client.h>

namespace pc_compat {

class ScarlettCommandSubmission;
class ScarlettUmaUploader;

// The caller reserves the deferred members and revalidates their registrations
// and mappings before publishing. The uploader must stay device-owned and
// unregistered for asynchronous uploads. Only a completed upload changes out.
HRESULT InitializeWritableBufferFamily(ID3D12Device& device,
    ScarlettUmaUploader& synchronousUploader, const WritableBufferFamilyPlan& plan,
    const D3D12_RESOURCE_DESC& compatibleDesc, Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept;

struct WritableBufferMigrationSource {
    ScarlettResourceAddressRegistry::ResolvedEntry binding;
    mapped_identity::PhysicalLayoutLease originalLayout;
};

struct WritableBufferMigrationFence {
    ID3D12Fence* fence;
    UINT64 value;
};

struct PreparedWritableBufferReplacement {
    Microsoft::WRL::ComPtr<ID3D12Resource> native;
    std::vector<GpuWrittenResourceTracker::ByteRange> gpuOwned;
};

// Reserve the affected title bindings and provide the last uses on every
// queue, with source buffers in COMMON after those points. Finish pending
// CPU publication and exclude CPU writes before the snapshot. Keep the copy
// submission alive through retirement, including failed submits.
// Publication must revalidate registry and mapping generations under the
// same reservation. Preparation leaves registrations and ownership intact.
HRESULT PrepareWritableBufferReplacement(ID3D12Device& device,
    ScarlettCommandSubmission& copyQueue, const WritableBufferFamilyPlan& plan,
    const D3D12_RESOURCE_DESC& compatibleDesc, std::span<const WritableBufferMigrationSource> sources,
    std::span<const WritableBufferMigrationFence> priorUses, PreparedWritableBufferReplacement& out) noexcept;

} // namespace pc_compat
