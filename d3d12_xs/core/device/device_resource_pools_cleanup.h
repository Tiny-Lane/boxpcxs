#pragma once

#include <d3d12.h>

namespace pc_compat::d3d12_internal {

// Releases cached resources belonging to desktopDevice (and any entries whose
// ResourceLifecycleState has expired) across the process-wide device resource
// pools defined in d3d12_xs_device_resources.cpp. Safe during device teardown
// and DLL/process shutdown.
void ReleaseDeviceResourcePoolsForDevice(ID3D12Device* desktopDevice) noexcept;

} // namespace pc_compat::d3d12_internal
