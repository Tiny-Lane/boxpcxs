#pragma once

#include <cmath>

namespace pc_compat::audio::dsp {

// Four-point cubic Hermite interpolation used by the mixer and XApu SRC.
inline float Hermite4(float y0, float y1, float y2, float y3, float t) noexcept {
    const float c0 = y1;
    const float c1 = 0.5f * (y2 - y0);
    const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + c0;
}

inline float Sanitize(float value) noexcept {
    return std::isfinite(value) ? value : 0.0f;
}

inline float FlushDenormal(float value) noexcept {
    return std::fabs(value) < 1e-20f ? 0.0f : value;
}

} // namespace pc_compat::audio::dsp
