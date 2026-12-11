// CPU-only output transition and HDR reference-white controls.
#include "../../scarlett_present.h"

#include <cmath>
#include <cstdio>

namespace {

using pc_compat::scarlett_present_detail::PresentCompositionWhiteNits;
using pc_compat::scarlett_present_detail::PresentOutputColor;
using pc_compat::scarlett_present_detail::PresentOutputColorCache;
using pc_compat::scarlett_present_detail::SdrWhiteNitsFromDisplayConfig;
using pc_compat::scarlett_present_detail::SelectPresentOutputFormat;

constexpr DXGI_FORMAT kScRgb = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_FORMAT kSdr = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr PresentOutputColor kKnownSdr{true, false};
static_assert(SelectPresentOutputFormat(kScRgb, kKnownSdr) == kSdr);
static_assert(SelectPresentOutputFormat(kScRgb, {}) == kScRgb);

bool Check(bool passed, const char* label) noexcept
{
    if (!passed) std::fprintf(stderr, "FAIL: %s\n", label);
    return passed;
}

// ST 2084 reference for the neutral, opaque UI control. This is an oracle for
// the luminance fed into composition, independent of a physical HDR monitor.
double EncodePq(double nits) noexcept
{
    const double y = std::pow(nits / 10000.0, 2610.0 / 16384.0);
    return std::pow((3424.0 / 4096.0 + 2413.0 / 128.0 * y) /
                        (1.0 + 2392.0 / 128.0 * y),
                    2523.0 / 32.0);
}

} // namespace

int main()
{
    // The zero-level path reads the configured fallback once at runtime.
    if (!Check(SetEnvironmentVariableW(L"PC_COMPAT_HDR_PAPER_WHITE", L"200") != FALSE &&
               SdrWhiteNitsFromDisplayConfig(0u) == 200.0f &&
               SdrWhiteNitsFromDisplayConfig(1000u) == 80.0f,
               "configured fallback and scRGB white levels")) {
        return 1;
    }
    const PresentOutputColor kHdr160{true, true, SdrWhiteNitsFromDisplayConfig(2000u)};
    const PresentOutputColor kHdr300{true, true, SdrWhiteNitsFromDisplayConfig(3750u)};
    if (!Check(kHdr160.sdrWhiteNits == 160.0f && kHdr300.sdrWhiteNits == 300.0f &&
               SelectPresentOutputFormat(kScRgb, kHdr160) == kScRgb,
               "HDR white levels and FP16 output")) {
        return 1;
    }
    int monitorAIdentity = 0;
    int monitorBIdentity = 0;
    const auto monitorA = reinterpret_cast<HMONITOR>(&monitorAIdentity);
    const auto monitorB = reinterpret_cast<HMONITOR>(&monitorBIdentity);
    constexpr PresentOutputColor kHdrMissingWhite{true, true};
    constexpr PresentOutputColor kWhiteOnly{false, false, 300.0f};
    PresentOutputColorCache whiteCache{};
    if (!Check(PresentCompositionWhiteNits(true, kHdrMissingWhite) == 200.0f,
               "known HDR mode with unavailable white uses configured fallback") ||
        !Check(PresentCompositionWhiteNits(true, kWhiteOnly) == 300.0f,
               "active HDR swapchain can use a valid white reading when display mode is unavailable") ||
        !Check(whiteCache.Observe(monitorA, 10ull, kHdr160) &&
               !whiteCache.Observe(monitorA, 11ull, kWhiteOnly) && whiteCache.color.isHdr &&
               PresentCompositionWhiteNits(true, whiteCache.color) == 300.0f,
               "same display keeps known HDR mode and observes its new white level") ||
        !Check(!whiteCache.Observe(monitorA, 12ull, kHdrMissingWhite) &&
               PresentCompositionWhiteNits(true, whiteCache.color) == 300.0f,
               "same display retains white through a transient query failure") ||
        !Check(whiteCache.Observe(monitorB, 13ull, kHdrMissingWhite) &&
               PresentCompositionWhiteNits(true, whiteCache.color) == 200.0f,
               "moving to a display without a white reading uses the configured fallback")) {
        return 1;
    }
    PresentOutputColorCache cache{};
    if (!Check(cache.NeedsProbe(monitorA, 10ull) && cache.Observe(monitorA, 10ull, kKnownSdr),
               "first output") ||
        !Check(!cache.NeedsProbe(monitorA, 20ull) && cache.NeedsProbe(monitorB, 20ull),
               "unchanged output is bounded; monitor move takes effect immediately") ||
        !Check(cache.Observe(monitorB, 20ull, kHdr160) &&
               SelectPresentOutputFormat(kScRgb, cache.color) == kScRgb,
               "SDR to HDR move restores FP16 without a resize") ||
        !Check(!cache.NeedsProbe(monitorB, 1019ull) && cache.NeedsProbe(monitorB, 1020ull) &&
               !cache.Observe(monitorB, 1020ull, kHdr300) &&
               PresentCompositionWhiteNits(true, cache.color) == 300.0f,
               "white change updates constants without changing native route") ||
        !Check(cache.NeedsProbe(monitorB, 2020ull) && cache.Observe(monitorB, 2020ull, kKnownSdr) &&
               SelectPresentOutputFormat(kScRgb, cache.color) == kSdr,
               "same monitor HDR off selects SDR without a resize") ||
        !Check(cache.NeedsProbe(monitorB, 3020ull) && cache.Observe(monitorB, 3020ull, kHdr160) &&
               SelectPresentOutputFormat(kScRgb, cache.color) == kScRgb,
               "same monitor HDR on restores FP16 without a resize")) {
        return 1;
    }
    const double white160 = EncodePq(PresentCompositionWhiteNits(true, kHdr160));
    const double white300 = EncodePq(PresentCompositionWhiteNits(true, kHdr300));
    if (!Check(std::abs(white160 - 0.55595525) < 1e-7 && std::abs(white300 - 0.62186284) < 1e-7,
               "opaque white UI over black, expected PQ levels at 160 and 300 nits") ||
        !Check(PresentCompositionWhiteNits(false, kHdr160) == PresentCompositionWhiteNits(false, kHdr300),
               "SDR tone mapping keeps its existing reference")) {
        return 1;
    }

    std::puts("PASS: Present monitor/HDR transitions and composited SDR white controls");
    return 0;
}
