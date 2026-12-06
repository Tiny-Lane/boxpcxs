#pragma once

#include "scarlett_writable_buffer_family.h"
#include "scarlett_writable_buffer_use.h"

#include <d3d12.h>
#include <wrl/client.h>

namespace pc_compat {

class ScarlettCommandSubmission;
class WritableBufferMigrationReservation;

// The returned buffer keeps the physical heap and tile layout alive. It must
// receive its initial mapping and data on a retained submission before use.
HRESULT AllocateWritableBufferTiles(ID3D12Device& device, const D3D12_RESOURCE_DESC& compatibleDesc,
    const std::shared_ptr<const WritableBufferTileLayout>& tiles,
    Microsoft::WRL::ComPtr<ID3D12Resource>& out, Microsoft::WRL::ComPtr<ID3D12Heap>& outHeap) noexcept;

// The caller revalidates the deferred registrations and mappings before
// publishing. Only a completed upload changes out.
HRESULT InitializeWritableBufferFamily(ID3D12Device& device,
    ScarlettCommandSubmission& copyQueue, const WritableBufferFamilyPlan& plan,
    const D3D12_RESOURCE_DESC& compatibleDesc, Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept;

struct WritableBufferMigrationSource {
    ScarlettResourceAddressRegistry::ResolvedEntry binding;
    mapped_identity::PhysicalLayoutLease originalLayout;
};

// Reserve the title bindings and native source buffers, and leave sources in
// COMMON after their last queued use. Finish pending
// CPU publication and exclude CPU writes before the snapshot. Keep the copy
// submission alive through retirement, including failed submits.
// Publication must revalidate registry and mapping generations under the
// same reservation. The prepared buffer already owns its accepted GPU writes.
// Preparation leaves the source registrations and ownership intact.
HRESULT PrepareWritableBufferReplacement(ID3D12Device& device,
    ScarlettCommandSubmission& copyQueue, const WritableBufferFamilyPlan& plan,
    const D3D12_RESOURCE_DESC& compatibleDesc, std::span<const WritableBufferMigrationSource> sources,
    const WritableBufferMigrationReservation& reservation, Microsoft::WRL::ComPtr<ID3D12Resource>& out,
    DWORD waitBudgetMs = 5000u) noexcept;

} // namespace pc_compat
