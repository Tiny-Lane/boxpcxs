// CPU-only regression for the destination rectangle used by Present composition.
#include "../d3d12_xs/scarlett_present.h"

#include <cstdio>

namespace {

using pc_compat::scarlett_present_detail::PresentDestinationRectKind;
using pc_compat::scarlett_present_detail::ResolvePresentDestinationRect;
using enum PresentDestinationRectKind;

bool ContainsCenter(const float (&rect)[4], UINT x, UINT y, UINT width, UINT height)
{
    // Coverage oracle only; actual host rasterizer interpolation is not tested here.
    const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(width);
    const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(height);
    return rect[0] < rect[2] && rect[1] < rect[3] &&
           u >= rect[0] && u <= rect[2] && v >= rect[1] && v <= rect[3];
}

bool Check(bool passed, const char* name)
{
    if (!passed) std::fprintf(stderr, "FAIL: %s\n", name);
    return passed;
}

} // namespace

int main()
{
    constexpr UINT w = 1920u;
    constexpr UINT h = 1080u;
    float rect[4]{0.0f, 0.0f, 1.0f, 1.0f};

    // Downscaling the source edges rounds the first column or row to (401,401) or (306,306).
    if (!Check(ResolvePresentDestinationRect({801.0f / 3840.0f, 0.0f, 802.0f / 3840.0f, 1.0f},
                                               w, h, rect) == SubRect &&
               ContainsCenter(rect, 400u, 240u, w, h) && !ContainsCenter(rect, 399u, 240u, w, h) &&
               !ContainsCenter(rect, 401u, 240u, w, h), "one column")) return 1;

    if (!Check(ResolvePresentDestinationRect({0.25f, 611.0f / 2160.0f, 0.75f, 612.0f / 2160.0f},
                                               w, h, rect) == SubRect &&
               ContainsCenter(rect, 960u, 305u, w, h) && !ContainsCenter(rect, 960u, 304u, w, h) &&
               !ContainsCenter(rect, 960u, 306u, w, h) && !ContainsCenter(rect, 100u, 305u, w, h),
               "one row, unchanged horizontal crop")) return 1;

    if (!Check(ResolvePresentDestinationRect({3839.0f / 3840.0f, 0.0f, 1.0f, 1.0f},
                                               w, h, rect) == SubRect &&
               ContainsCenter(rect, 1919u, 240u, w, h) && !ContainsCenter(rect, 1918u, 240u, w, h),
               "right edge")) return 1;

    if (!Check(ResolvePresentDestinationRect({800.125f / 1920.0f, 0.0f, 800.375f / 1920.0f, 1.0f},
                                               w, h, rect) == SubRect &&
               rect[0] > 799.5f / 1920.0f && rect[2] < 800.5f / 1920.0f && rect[0] < rect[2] &&
               !ContainsCenter(rect, 800u, 240u, w, h), "subpixel range contains no center")) return 1;

    if (!Check(ResolvePresentDestinationRect({-0.0009f, 0.0f, -0.0001f, 1.0f}, w, h, rect) == SubRect &&
               rect[0] == 0.0f && rect[2] == 0.0f && !ContainsCenter(rect, 0u, 240u, w, h),
               "tolerated range entirely outside clips to empty")) return 1;

    constexpr float invOdd = 1.0f / 1279.0f;
    if (!Check(ResolvePresentDestinationRect({0.25f, 0.0f, 0.75f, 1.0f}, 1279u, h, rect) == SubRect &&
               rect[0] == 320.0f * invOdd && rect[2] == 959.0f * invOdd,
               "ordinary odd-width edges retain integer projection")) return 1;

    if (!Check(ResolvePresentDestinationRect({0.0f, 0.0f, 1.0f, 1.0f}, w, h, rect) == Full &&
               rect[0] == 0.0f && rect[1] == 0.0f && rect[2] == 1920.0f * (1.0f / 1920.0f) &&
               rect[3] == 1080.0f * (1.0f / 1080.0f),
               "explicit full screen still permits direct copy")) return 1;

    if (!Check(ResolvePresentDestinationRect({0.5f, 0.25f, 0.5f, 0.75f}, w, h, rect) == Rejected &&
               rect[0] == 0.0f && rect[1] == 0.0f && rect[2] == 1920.0f * (1.0f / 1920.0f) &&
               rect[3] == 1080.0f * (1.0f / 1080.0f), "invalid input leaves fallback unchanged")) return 1;

    std::puts("PASS: narrow destination rectangles retain coverage; ordinary and full-screen geometry unchanged");
}
