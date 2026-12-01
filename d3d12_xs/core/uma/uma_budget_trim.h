#pragma once

#include <d3d12.h>

#include <memory>

namespace pc_compat {
class ScarlettDescriptorBridge;
class ScarlettSrvBackingResolver;
class ScarlettVramBudget;
} // namespace pc_compat

namespace pc_compat::d3d12_internal {
struct ActivePassSharedState;
}

namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal {

void NoteTextureTrueUsed(const ID3D12Resource* res, UINT64 frame) noexcept;
// Lightweight bindless/SRV descriptor-slot LRU frame-stamp feedback helpers.
// Safe to call from any recording thread; hot same-frame hits are lock-free.
void NoteBindlessSlotSampled(
    UINT64 slotKey,
    ID3D12Resource* resource,
    UINT64 frame,
    UINT64 estimatedBytes = 0ull) noexcept;
// Native cold-slot clears and successful direct mirror restores. A zero slot
// key records a clear without associating it with the CPU feedback tracker.
void NoteColdBindlessSlotPurged(UINT64 slotKey, const ID3D12Resource* resource) noexcept;
void NoteColdBindlessSlotRestored() noexcept;
void MaybeRunPresentSmoothVramMaintenance(
    const std::shared_ptr<ActivePassSharedState>& activePassShared,
    pc_compat::ScarlettSrvBackingResolver* srvBacking,
    pc_compat::ScarlettDescriptorBridge* descriptors,
    pc_compat::ScarlettVramBudget* budget,
    UINT64 curFrameIndex) noexcept;

void QueryTargetedDirtyState(
    ID3D12Resource* tex,
    UINT64& outInvalidatedGen) noexcept;

// Trims idle staging/readback buffers held by command-list side pools under VRAM pressure.
UINT64 TrimIdleCmdListStagingPools(UINT64 targetUploadBytes, UINT64 targetReadbackBytes) noexcept;

} // namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal
