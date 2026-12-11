// CPU-only check of the production pass-probe reservation policy.
#include "../../scarlett_present_capture.h"

int main()
{
    using Probe = pc_compat::ScarlettPassProbeCapture;
    using Kind = Probe::ProbeKind;
    if (!SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_FRAMES", L"184,187") ||
        !SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_DIR", L".") ||
        !SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_EXTERNAL", L"0") ||
        !SetEnvironmentVariableW(L"PC_COMPAT_D3D12_CAPTURE_UI_TRACE", L"1") ||
        !SetEnvironmentVariableW(L"PC_COMPAT_D3D12_PASS_PROBE_COMPUTE_SHADER",
            L"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef")) return 1;
    if (!Probe::IsEnabled() || Probe::WantsExternalTargets() ||
        !pc_compat::sync_diag::IsUiTraceFrame(1u, 33ull) ||
        pc_compat::sync_diag::IsUiTraceFrame(1u, 34ull) ||
        pc_compat::sync_diag::IsUiTraceFrame(2u, 33ull)) return 1;
    auto sha = Probe::ParseExposureDigest(
        L"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", 64u);
    if (!sha || !Probe::MatchesComputeShader(*sha)) return 1;
    sha->back() ^= 1u;
    if (Probe::MatchesComputeShader(*sha)) return 1;
    constexpr UINT exhausted = Probe::kMaxProbesPerFrame;
    static_assert(Probe::kCloseProbeSlots == 10u && Probe::kGeneralCloseProbeSlots == 9u &&
        Probe::kReservedHdrCloseSlot == 9u && Probe::kReservedHdrCloseSlots == 1u &&
        Probe::kExternalProbeSlots == 2u &&
        Probe::kSmallComputeSlots == 2u && Probe::kVolumeComputeSlots == 2u &&
        Probe::kExposureProbeSlots == 2u && Probe::kFirstComputeSlot == 12u &&
        Probe::kExposureProbeSlot == 16u && Probe::kSelectedGraphicsProbeSlot == 18u &&
        Probe::kSelectedGraphicsProbeSlots == 2u && exhausted == 20u);
    const auto expect = [](pc_compat::ScarlettCaptureFrame frame, Kind kind, UINT expected) {
        const UINT actual = Probe::ReserveProbe(frame, kind);
        if (actual == expected) return true;
        std::fprintf(stderr, "scene=%u presentx-interval=%llu expected=%u actual=%u\n",
                     frame.scene, frame.present, expected, actual);
        return false;
    };
    if (!expect({185u, 7388u}, Kind::External, exhausted) ||
        !expect({184u, 0u}, Kind::External, exhausted)) return 1;
    for (UINT i = 0; i < 9u; ++i) {
        if (!expect({184u, 7387u}, Kind::Close, i)) return 1;
    }
    if (!expect({184u, 7387u}, Kind::Close, exhausted) ||
        !expect({184u, 7387u}, Kind::CloseHdr, 9u) ||
        !expect({184u, 7387u}, Kind::CloseHdr, exhausted) ||
        !expect({184u, 7387u}, Kind::External, 10u) ||
        !expect({184u, 7387u}, Kind::External, 11u) ||
        !expect({184u, 7388u}, Kind::External, exhausted) ||
        !expect({184u, 7388u}, Kind::Close, exhausted) ||
        !expect({187u, 7390u}, Kind::External, 10u) ||
        !expect({187u, 7390u}, Kind::Close, 0u) ||
        !expect({187u, 7390u}, Kind::SmallCompute, 12u) ||
        !expect({187u, 7390u}, Kind::SmallCompute, 13u) ||
        !expect({187u, 7390u}, Kind::SmallCompute, exhausted) ||
        !expect({187u, 7390u}, Kind::VolumeCompute, 14u) ||
        !expect({187u, 7390u}, Kind::VolumeCompute, 15u) ||
        !expect({187u, 7390u}, Kind::VolumeCompute, exhausted) ||
        !expect({187u, 7390u}, Kind::Exposure, 16u) ||
        !expect({187u, 7390u}, Kind::Exposure, 17u) ||
        !expect({187u, 7390u}, Kind::Exposure, exhausted) ||
        !expect({187u, 7390u}, Kind::SelectedGraphics, 18u) ||
        !expect({187u, 7390u}, Kind::SelectedGraphics, 19u) ||
        !expect({187u, 7390u}, Kind::SelectedGraphics, exhausted) ||
        !expect({187u, 7390u}, Kind::CloseHdr, 9u) ||
        !expect({187u, 7390u}, Kind::CloseHdr, exhausted) ||
        !expect({187u, 7390u}, Kind::Close, 1u)) return 1;
    std::puts("PASS: configured scenes reserve independent close, external, compute, exposure and two selected-draw pair slots");

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = 1280u;
    desc.Height = 720u;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 3u;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1u;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    // Legal Texture2D RTVs of the same texture select different subresources.
    // Mip 2 exists, but its 320x180 extent is below this diagnostic's threshold.
    if (Probe::CloseColorSubresource(desc, 0u, 0u, 0u, 1u) != 0u ||
        Probe::CloseColorSubresource(desc, 1u, 0u, 0u, 1u) != 1u ||
        Probe::CloseColorSubresource(desc, 1u, 0u, 0u, UINT_MAX) != 1u ||
        Probe::CloseColorSubresource(desc, 2u, 0u, 0u, 1u) != UINT_MAX ||
        Probe::CloseColorSubresource(desc, 3u, 0u, 0u, 1u) != UINT_MAX ||
        Probe::CloseColorSubresource(desc, 1u, 1u, 0u, 1u) != UINT_MAX) return 1;
    desc.DepthOrArraySize = 2u;
    // Array slice 1 of mip 1 is subresource 1 + 1 * MipLevels(3) = 4; slice 2 is out of range.
    if (Probe::CloseColorSubresource(desc, 1u, 0u, 1u, 1u) != 4u ||
        Probe::CloseColorSubresource(desc, 1u, 0u, 2u, 1u) != UINT_MAX) return 1;
    std::puts("PASS: close probe follows the selected Texture2D color mip and leaves array/plane expansion off");
    return 0;
}
