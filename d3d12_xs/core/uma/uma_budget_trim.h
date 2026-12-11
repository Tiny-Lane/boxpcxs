#pragma once

#include <d3d12.h>

#include <cstdint>
#include <memory>

namespace pc_compat {
class ScarlettDescriptorBridge;
class ScarlettSrvBackingResolver;
} // namespace pc_compat

namespace pc_compat::scarlett_compute {
class UmaRootBufferPool;
}

namespace pc_compat::physical_budget {
class PhysicalMemoryAccount;
}

namespace pc_compat::d3d12_internal {
struct ActivePassSharedState;
}

namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal {

void NoteTextureTrueUsed(const ID3D12Resource* res, UINT64 frame) noexcept;
void MaybeRunPresentSmoothVramMaintenance(
    const std::shared_ptr<ActivePassSharedState>& activePassShared,
    pc_compat::ScarlettSrvBackingResolver* srvBacking,
    pc_compat::ScarlettDescriptorBridge* descriptors,
    pc_compat::scarlett_compute::UmaRootBufferPool* rootBuffers,
    const std::shared_ptr<pc_compat::physical_budget::PhysicalMemoryAccount>& budget,
    UINT64 curFrameIndex) noexcept;

} // namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal
