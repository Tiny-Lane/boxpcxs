// CPU-only prepared Present trace policy and legacy log-prefix regression.
#include "../d3d12_xs/scarlett_present.h"

#include <cstdio>
#include <string_view>

namespace {

using pc_compat::ScarlettPresentPlane;
using namespace pc_compat::scarlett_present_detail;
using enum PresentTraceSampleRoute;

bool Check(bool passed, const char* name)
{
    if (!passed) std::fprintf(stderr, "FAIL: %s\n", name);
    return passed;
}

} // namespace

int main()
{
    D3D12_RESOURCE_DESC desc{};
    desc.Width = 16u;
    desc.Height = 16u;
    desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    constexpr float full[4]{0.0f, 0.0f, 1.0f, 1.0f};
    constexpr float four[4]{0.25f, 0.25f, 0.5f, 0.5f};
    constexpr float eight[4]{0.25f, 0.25f, 0.75f, 0.75f};
    constexpr float empty[4]{0.0f, 0.0f, 0.0f, 1.0f};
    constexpr float mixed[4]{0.0f, 0.0f, 0.5f, 0.125f};

    ScarlettPresentPlane plane{};
    plane.colorSpace = static_cast<uint32_t>(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    plane.scaleFilter = 1u; // bilinear
    const auto bilinear = DescribePreparedPresentPlane(&plane, true, 3u, desc, 16u, 16u, four, eight);
    plane.scaleFilter = 2u; // SINC4
    const auto sinc = DescribePreparedPresentPlane(&plane, true, 3u, desc, 16u, 16u, four, eight);
    if (!Check(bilinear.sampling == Linear && !bilinear.nonLinearUpscaleUsesLinear &&
               sinc.requestedFilter == 2u && sinc.sampling == Linear && sinc.nonLinearUpscaleUsesLinear,
               "same 16x16 textures, actual 4x4 crop upscaled to an 8x8 destination")) return 1;

    if (!Check(!DescribePreparedPresentPlane(&plane, true, 3u, desc, 16u, 16u, four, four).nonLinearUpscaleUsesLinear &&
               !DescribePreparedPresentPlane(&plane, true, 3u, desc, 16u, 16u, eight, four).nonLinearUpscaleUsesLinear &&
               !DescribePreparedPresentPlane(&plane, true, 3u, desc, 16u, 16u, four, empty).nonLinearUpscaleUsesLinear &&
               !DescribePreparedPresentPlane(&plane, true, 3u, desc, 16u, 16u, four, mixed).nonLinearUpscaleUsesLinear,
               "1:1, downscale, empty and mixed axes do not claim downgrade")) return 1;

    const auto copy = DescribePreparedPresentPlane(&plane, false, 3u, desc, 16u, 16u, full, full);
    const auto absent = DescribePreparedPresentPlane(nullptr, false, 0u, desc, 16u, 16u, full, full);
    if (!Check(copy.sampling == Copy && !copy.nonLinearUpscaleUsesLinear && copy.preparedDecode == 0u &&
               absent.sampling == Absent && !absent.nonLinearUpscaleUsesLinear,
               "direct Copy or absent overlay does not claim real sampler/decoder use")) return 1;

    // A CPU snapshot of two supported input encodings, not a display/HDR mode change.
    plane.colorSpace = static_cast<uint32_t>(DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020);
    const auto studioP1 = DescribePreparedPresentPlane(&plane, true, 4u, desc, 16u, 16u, four, eight);
    if (!Check(sinc.declaredColorSpace == 12u && sinc.preparedDecode == 3u &&
               studioP1.declaredColorSpace == 14u && studioP1.preparedDecode == 4u &&
               studioP1.sampling == Linear, "P1 declared input encoding and prepared decoder are separate")) return 1;
    plane.scaleFilter = 7u; // LANCZOS10
    plane.colorSpace = static_cast<uint32_t>(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    const auto lanczos = DescribePreparedPresentPlane(&plane, true, 3u, desc, 16u, 16u, four, eight);
    constexpr uint64_t seed = 7929u;
    const auto sincSignature = ExtendPresentPlaneTraceSignature(seed, bilinear, sinc);
    if (!Check(lanczos.nonLinearUpscaleUsesLinear &&
               sincSignature != ExtendPresentPlaneTraceSignature(seed, bilinear, studioP1) &&
               sincSignature != ExtendPresentPlaneTraceSignature(seed, bilinear, lanczos) &&
               sincSignature != ExtendPresentPlaneTraceSignature(seed, bilinear, absent),
               "color/encoded route, non-linear filter identity and P1 presence split transition keys")) return 1;

    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    plane.scaleFilter = 1u;
    plane.colorSpace = static_cast<uint32_t>(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    const auto fullSdr = DescribePreparedPresentPlane(&plane, true, 0u, desc, 16u, 16u, full, full);
    plane.colorSpace = static_cast<uint32_t>(DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709);
    const auto studioSdr = DescribePreparedPresentPlane(&plane, true, 0u, desc, 16u, 16u, full, full);
    if (!Check(fullSdr.declaredColorSpace == 0u && studioSdr.declaredColorSpace == 2u &&
               fullSdr.preparedDecode == studioSdr.preparedDecode &&
               ExtendPresentPlaneTraceSignature(seed, bilinear, fullSdr) !=
                   ExtendPresentPlaneTraceSignature(seed, bilinear, studioSdr),
               "declared P1 ColorSpace is observable even without a different decoder")) return 1;

    // Exercise the production format in the real trace buffer size. Old field
    // order and values are still a complete prefix of the emitted record.
    char line[640]{};
    const int len = std::snprintf(line, sizeof(line), kPresentPlanesTraceFormat,
        600u, 2u, "compose2", 16ull, 16u, 24u, 12u, 16ull, 16u, 24u,
        16u, 16u, 24u, 0u, 0u, 1u,
        bilinear.requestedFilter, PresentTraceSampleRouteName(bilinear.sampling), 0u,
        1u, studioP1.declaredColorSpace, studioP1.preparedDecode, studioP1.requestedFilter,
        PresentTraceSampleRouteName(studioP1.sampling), studioP1.nonLinearUpscaleUsesLinear ? 1u : 0u);
    constexpr std::string_view legacy = "[pc_compat][present_planes] frame=600 planes=2 mode=compose2 "
        "p0=16x16(fmt=24,cs=12) p1=16x16(fmt=24) bb=16x16(fmt=24,cs=0,hdr=0) subrect=1";
    constexpr std::string_view extra =
        " p0_requested_filter=1 p0_prepared_sampling=linear p0_upscale_linear_fallback=0"
        " p1_prepared_active=1 p1_declared_cs=14 p1_prepared_decode=4"
        " p1_requested_filter=2 p1_prepared_sampling=linear p1_upscale_linear_fallback=1";
    if (!Check(len > 0 && static_cast<size_t>(len) < sizeof(line) &&
               std::string_view(line).starts_with(legacy) && std::string_view(line).substr(legacy.size()) == extra,
               "640-byte trace keeps legacy prefix and appends prepared-only fields")) return 1;
    std::puts("PASS: Prepared Present sampling and P1 input trace; no renderer/output capability asserted");
}
