#pragma once

#include "../../common/srw_lock.h"

#include <shared_mutex>

#include "scarlett_writable_buffer_family.h"
#include <mutex>
#include <span>
#include <vector>

namespace pc_compat {

class ScarlettResource;
class ScarlettUmaUploader;

// One coordinator per device registry. The materialization callback enters
// before taking any per-proxy lock.
class ColdWritableBufferFamilies final {
public:
    using PrepareBackingFn = HRESULT (*)(void* context, ID3D12Resource& backing) noexcept;

    ColdWritableBufferFamilies(ID3D12Device& device,
        std::shared_ptr<ScarlettResourceAddressRegistry> registry) noexcept;

    HRESULT Materialize(ScarlettResource& seed, PrepareBackingFn prepareBacking = nullptr,
        void* context = nullptr) noexcept;

private:
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    const std::shared_ptr<ScarlettResourceAddressRegistry> registry_;
    std::mutex mutex_;
    std::shared_ptr<ScarlettUmaUploader> uploader_;
};

// The native backing owns the mapping lease. Callers collecting a list's
// dependencies retain the lease independently through native submission.
mapped_identity::PhysicalLayoutLease GetWritableBufferBackingLayout(ID3D12Resource& backing) noexcept;
// Returns the original layout only if this exact logical registration was
// included when the native backing was published.
mapped_identity::PhysicalLayoutLease GetWritableBufferRegistrationLayout(
    const ScarlettResourceAddressRegistry::ResolvedEntry& binding) noexcept;
bool HasWritableBufferBackingLayouts() noexcept;
bool HasJoinedWritableBufferLayouts() noexcept;
// If no shared backing exists, hold this through native enqueue so the first
// allocation cannot be published during an otherwise unguarded submission.
std::shared_lock<SrwLock> LockWithoutWritableBufferBackings();
// Borrowed identities for intersection with retained descriptor records. Do
// not dereference a pointer from this list without an independent reference.
void CollectWritableBufferBackingIdentities(std::vector<const ID3D12Resource*>& backings);
// The caller retains these native objects for the recorded batch. Collect
// leases by object identity so a new registration cannot retarget the batch.
void AppendWritableBufferBackingLayouts(std::span<IUnknown* const> retainedObjects,
    std::vector<mapped_identity::PhysicalLayoutLease>& layouts, bool joinedOnly = false);

} // namespace pc_compat
