// CPU-only policy check and code-value oracle for Studio-range SDR Present.
#include "../d3d12_xs/scarlett_present.h"

#include <cstdio>

using pc_compat::scarlett_present_detail::IsStudioRgb8Input;
constexpr auto rgba = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr auto studio = DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709;
constexpr auto full = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
static_assert(IsStudioRgb8Input(rgba, studio));
static_assert(!IsStudioRgb8Input(rgba, full));
static_assert(!IsStudioRgb8Input(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, studio));
static_assert(!IsStudioRgb8Input(DXGI_FORMAT_R10G10B10A2_UNORM, studio));
static_assert(!IsStudioRgb8Input(DXGI_FORMAT_B8G8R8A8_UNORM, studio));
static_assert(!IsStudioRgb8Input(rgba, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709));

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
    std::puts("PASS: typed RGBA8 Studio input is independently classified; RGB endpoint oracle 16/235 -> 0/255");
}
