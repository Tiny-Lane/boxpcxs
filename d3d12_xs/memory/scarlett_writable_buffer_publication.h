#pragma once

#include "scarlett_writable_buffer_family.h"
#include <mutex>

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

} // namespace pc_compat
