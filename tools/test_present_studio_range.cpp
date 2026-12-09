// CPU-only policy check and code-value oracle for Studio-range SDR Present.
#include "../d3d12_xs/scarlett_present.h"

#include <cstdio>

using pc_compat::scarlett_present_detail::ShouldExpandStudioRgb8;
constexpr auto rgba = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr auto studio = DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709;
constexpr auto full = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
constexpr auto absent = DXGI_FORMAT_UNKNOWN;

static_assert(ShouldExpandStudioRgb8(rgba, studio, absent, rgba, full, false));
static_assert(!ShouldExpandStudioRgb8(rgba, full, absent, rgba, full, false));
static_assert(!ShouldExpandStudioRgb8(rgba, studio, rgba, rgba, full, false));
static_assert(!ShouldExpandStudioRgb8(rgba, studio, absent, rgba, full, true));
static_assert(!ShouldExpandStudioRgb8(rgba, studio, absent, rgba, studio, false));
static_assert(!ShouldExpandStudioRgb8(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, studio, absent, rgba, full, false));
static_assert(!ShouldExpandStudioRgb8(DXGI_FORMAT_R10G10B10A2_UNORM, studio, absent, rgba, full, false));
static_assert(!ShouldExpandStudioRgb8(DXGI_FORMAT_B8G8R8A8_UNORM, studio, absent, rgba, full, false));
static_assert(!ShouldExpandStudioRgb8(rgba, studio, absent, DXGI_FORMAT_R16G16B16A16_FLOAT, full, false));
static_assert(!ShouldExpandStudioRgb8(rgba, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709,
                                    absent, rgba, full, false));

// Reference only: a pixel readback must still test the actual GPU conversion.
constexpr unsigned ExpectedFullCode(unsigned code, bool expand) {
    if (!expand) return code;
    if (code <= 16u) return 0u;
    if (code >= 235u) return 255u;
    return (255u * (code - 16u) + 109u) / 219u;
}
static_assert(ExpectedFullCode(16u, true) == 0u && ExpectedFullCode(235u, true) == 255u);
static_assert(ExpectedFullCode(16u, false) == 16u && ExpectedFullCode(235u, false) == 235u);

int main() {
    std::puts("PASS: only single-plane SDR RGBA8 Studio-range expands; endpoint oracle 16/235 -> 0/255");
}
