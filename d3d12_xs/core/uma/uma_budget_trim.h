#pragma once

#include <d3d12.h>

#include <array>
#include <cstdint>
#include <memory>

namespace pc_compat {
class ScarlettDescriptorBridge;
class ScarlettSrvBackingResolver;
} // namespace pc_compat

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
    const std::shared_ptr<pc_compat::physical_budget::PhysicalMemoryAccount>& budget,
    UINT64 curFrameIndex) noexcept;

struct UmaMaintenancePassTelemetry {
    UINT64 passesRun = 0ull;
    UINT64 passWallUs = 0ull;
    UINT64 passMaxWallUs = 0ull;
    // Direct ledger reads per phase inside MaybeRunPresentSmoothVramMaintenance:
    // [0]=P1_AsyncPoll, [1]=P2_RecheckEntry, [2]=P3_PreKeptTrim,
    // [3]=P4_PostKeptPreStaging, [4]=P5_RetiredAndStaging.
    std::array<UINT64, 5u> phaseLedgerReads{};
    UINT64 asyncPollTrimPasses = 0ull;
    UINT64 asyncPollReleasedBytes = 0ull;
    UINT64 keptTrimPasses = 0ull;
    UINT64 keptTrimReleasedBytes = 0ull;
    UINT64 retiredDrainPasses = 0ull;
    UINT64 retiredDrainedBytes = 0ull;
    UINT64 globalVsOwnerFreeMismatches = 0ull;
    UINT64 lastGlobalFreeHeapBytes = 0ull;
    UINT64 lastOwnerStreamedFreeBytes = 0ull;
};

[[nodiscard]] UmaMaintenancePassTelemetry SnapshotUmaMaintenancePassTelemetry(
    bool resetCounters = false) noexcept;

// Trims idle staging/readback buffers held by command-list side pools under VRAM pressure.

} // namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal
