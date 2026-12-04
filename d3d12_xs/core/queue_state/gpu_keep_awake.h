#pragma once

#include <d3d12.h>
#include <cstdint>

namespace pc_compat::d3d12_internal {

// Lightweight 3D-only GPU clock keep-awake helper.
// Runs a fence-paced pure-ALU compute ping (strictly 1 in flight) on an independent
// compute queue during active 3D rendering (>= 8 submits/frame) so discrete GPU drivers
// hold P0 clocks across CPU-side recording gaps, and auto-quiets on menus/idle.
// Gated by PC_COMPAT_D3D12_GPU_KEEP_AWAKE (default ON; set 0 to disable).
void NotifyGpuKeepAwakeSubmit(ID3D12Device* device, uint64_t frameIndex) noexcept;
void NotifyGpuKeepAwakePresent(uint64_t frameIndex) noexcept;
void ShutdownGpuKeepAwake() noexcept;

} // namespace pc_compat::d3d12_internal
