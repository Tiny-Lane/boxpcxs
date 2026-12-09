// CPU-only check of the production pass-probe reservation policy.
#include "../d3d12_xs/scarlett_present_capture.h"

int main()
{
    using Probe = pc_compat::ScarlettPassProbeCapture;
    using Kind = Probe::ProbeKind;
    if (!SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_FRAMES", L"184,187") ||
        !SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_DIR", L".")) return 1;
    constexpr UINT exhausted = Probe::kMaxProbesPerFrame;
    static_assert(Probe::kCloseProbeSlots == 10u && Probe::kExternalProbeSlots == 2u && exhausted == 12u);
    const auto expect = [](pc_compat::ScarlettCaptureFrame frame, Kind kind, UINT expected) {
        const UINT actual = Probe::ReserveProbe(frame, kind);
        if (actual == expected) return true;
        std::fprintf(stderr, "scene=%u presentx-interval=%llu expected=%u actual=%u\n",
                     frame.scene, frame.present, expected, actual);
        return false;
    };
    if (!expect({185u, 7388u}, Kind::External, exhausted) ||
        !expect({184u, 0u}, Kind::External, exhausted)) return 1;
    for (UINT i = 0; i < 10u; ++i) {
        if (!expect({184u, 7387u}, Kind::Close, i)) return 1;
    }
    if (!expect({184u, 7387u}, Kind::Close, exhausted) ||
        !expect({184u, 7387u}, Kind::External, 10u) ||
        !expect({184u, 7387u}, Kind::External, 11u) ||
        !expect({184u, 7388u}, Kind::External, exhausted) ||
        !expect({184u, 7388u}, Kind::Close, exhausted) ||
        !expect({187u, 7390u}, Kind::External, 10u) ||
        !expect({187u, 7390u}, Kind::Close, 0u)) return 1;
    std::puts("PASS: configured scenes reserve 10 close + 2 external slots without raising the 12-slot cap");
    return 0;
}
