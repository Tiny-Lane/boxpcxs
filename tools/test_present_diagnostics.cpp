// CPU-only regression for the output acceptance telemetry.
#include "../d3d12_xs/scarlett_present.h"

#include <cstdio>

int main()
{
    pc_compat::ScarlettPresentPlaneTelemetry telemetry;
    // Two layouts were prepared, but the second has not returned from DXGI.
    telemetry.presentCalls.store(2u);
    telemetry.present3dCalls.store(2u);
    telemetry.RecordDxgiResult(true, S_OK);
    if (telemetry.presentCalls.load() != 2u || telemetry.dxgiResults.load() != 1u ||
        telemetry.dxgiAccepted.load() != 1u || telemetry.dxgiAccepted3d.load() != 1u) return 1;

    // A non-S_OK result is observable but cannot advance an acceptance count.
    telemetry.RecordDxgiResult(true, DXGI_STATUS_OCCLUDED);
    if (telemetry.dxgiResults.load() != 2u || telemetry.dxgiAccepted.load() != 1u ||
        telemetry.latestDxgiResult.load() != static_cast<uint32_t>(DXGI_STATUS_OCCLUDED)) return 1;

    telemetry.presentCalls.store(3u);
    telemetry.RecordDxgiResult(false, DXGI_ERROR_DEVICE_REMOVED);
    if (telemetry.dxgiResults.load() != 3u || telemetry.dxgiAccepted.load() != 1u ||
        telemetry.latestDxgiResult.load() != static_cast<uint32_t>(DXGI_ERROR_DEVICE_REMOVED)) return 1;

    telemetry.presentCalls.store(4u);
    telemetry.RecordDxgiResult(false, S_OK);
    if (telemetry.dxgiResults.load() != 4u || telemetry.dxgiAccepted.load() != 2u ||
        telemetry.dxgiAccepted3d.load() != 1u || telemetry.presentCalls.load() != 4u) return 1;
    std::puts("PASS: prepared and final DXGI results are separate; only S_OK advances acceptance");
}
