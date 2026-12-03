#include "pc_compat_audio/audio_decoders.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace pc_compat::audio {

namespace {

constexpr int    kFftSize = 2048;
constexpr double kTwoPi   = 6.283185307179586476925286766559;

inline float SafeFloat(float v) noexcept {
    return std::isfinite(v) ? v : 0.0f;
}

void Radix2FftInPlace(std::array<float, kFftSize>& re, std::array<float, kFftSize>& im, bool inverse) noexcept {
    int j = 0;
    for (int i = 1; i < kFftSize; ++i) {
        int bit = kFftSize >> 1;
        while ((j & bit) != 0) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            std::swap(re[static_cast<size_t>(i)], re[static_cast<size_t>(j)]);
            std::swap(im[static_cast<size_t>(i)], im[static_cast<size_t>(j)]);
        }
    }

    const double sign = inverse ? 1.0 : -1.0;
    for (int len = 2; len <= kFftSize; len <<= 1) {
        const double ang = sign * kTwoPi / static_cast<double>(len);
        const float wlenR = static_cast<float>(std::cos(ang));
        const float wlenI = static_cast<float>(std::sin(ang));
        const int half = len >> 1;
        for (int i = 0; i < kFftSize; i += len) {
            float wR = 1.0f;
            float wI = 0.0f;
            for (int k = 0; k < half; ++k) {
                const size_t idx0 = static_cast<size_t>(i + k);
                const size_t idx1 = static_cast<size_t>(i + k + half);
                const float uR = re[idx0];
                const float uI = im[idx0];
                const float vR = re[idx1] * wR - im[idx1] * wI;
                const float vI = re[idx1] * wI + im[idx1] * wR;
                re[idx0] = uR + vR;
                im[idx0] = uI + vI;
                re[idx1] = uR - vR;
                im[idx1] = uI - vI;
                const float nextR = wR * wlenR - wI * wlenI;
                wI = wR * wlenI + wI * wlenR;
                wR = nextR;
            }
        }
    }

    if (inverse) {
        constexpr float kInvN = 1.0f / static_cast<float>(kFftSize);
        for (size_t i = 0; i < static_cast<size_t>(kFftSize); ++i) {
            re[i] *= kInvN;
            im[i] *= kInvN;
        }
    }
}

} // namespace

// 2048-point inverse real FFT from packed half-spectrum representation.
void InverseFft2048RealHalfSpec(const float* halfSpec2048, float* outTime2048) noexcept {
    if (!halfSpec2048 || !outTime2048) {
        return;
    }

    std::array<float, kFftSize> re{};
    std::array<float, kFftSize> im{};

    re[0] = SafeFloat(halfSpec2048[0]);
    im[0] = 0.0f;
    re[static_cast<size_t>(kFftSize / 2)] = SafeFloat(halfSpec2048[1]);
    im[static_cast<size_t>(kFftSize / 2)] = 0.0f;
    for (int k = 1; k < kFftSize / 2; ++k) {
        const float r = SafeFloat(halfSpec2048[static_cast<size_t>(2 * k)]);
        const float x = SafeFloat(halfSpec2048[static_cast<size_t>(2 * k + 1)]);
        re[static_cast<size_t>(k)] = r;
        im[static_cast<size_t>(k)] = x;
        re[static_cast<size_t>(kFftSize - k)] = r;
        im[static_cast<size_t>(kFftSize - k)] = -x;
    }

    Radix2FftInPlace(re, im, true);
    for (size_t i = 0; i < static_cast<size_t>(kFftSize); ++i) {
        outTime2048[i] = re[i];
    }
}

void ForwardFft2048RealHalfSpec(const float* time2048, float* outHalfSpec2048) noexcept {
    if (!time2048 || !outHalfSpec2048) {
        return;
    }

    std::array<float, kFftSize> re{};
    std::array<float, kFftSize> im{};
    for (size_t i = 0; i < static_cast<size_t>(kFftSize); ++i) {
        re[i] = SafeFloat(time2048[i]);
        im[i] = 0.0f;
    }

    Radix2FftInPlace(re, im, false);
    outHalfSpec2048[0] = re[0];
    outHalfSpec2048[1] = re[static_cast<size_t>(kFftSize / 2)];
    for (int k = 1; k < kFftSize / 2; ++k) {
        outHalfSpec2048[static_cast<size_t>(2 * k)]     = re[static_cast<size_t>(k)];
        outHalfSpec2048[static_cast<size_t>(2 * k + 1)] = im[static_cast<size_t>(k)];
    }
}

AudioStatus DecodeFftIrToFloat(
    const uint8_t*      data,
    size_t              dataBytes,
    uint32_t            validSampleCount,
    std::vector<float>& outFloat,
    DecodeResult*       outInfo,
    bool                normalize)
{
    outFloat.clear();
    constexpr size_t kPartBytes = static_cast<size_t>(kFftSize) * sizeof(float); // 8192 bytes per 1024-sample partition
    if (!data || dataBytes < kPartBytes || dataBytes % kPartBytes != 0u) {
        if (outInfo) {
            *outInfo = {AudioStatus::MalformedData, 0u, kDefaultSampleRate, 1u,
                        "FFT-IR payload is null or smaller than one 8192-byte partition"};
        }
        return AudioStatus::MalformedData;
    }

    const size_t numParts = dataBytes / kPartBytes;
    std::vector<float> ir;
    ir.reserve(numParts * 1024u);

    std::array<float, kFftSize> halfSpec{};
    std::array<float, kFftSize> timeBuf{};

    for (size_t p = 0; p < numParts; ++p) {
        std::memcpy(halfSpec.data(), data + p * kPartBytes, kPartBytes);
        InverseFft2048RealHalfSpec(halfSpec.data(), timeBuf.data());
        // Verified 50%-overlap partitioned convolution IR: second half [1024..2047] is causal 1024-sample slice.
        ir.insert(ir.end(), timeBuf.begin() + 1024, timeBuf.end());
    }

    size_t outLen = ir.size();
    if (validSampleCount > 0u && validSampleCount < outLen) {
        outLen = validSampleCount;
    }
    if (validSampleCount == 0u) {
        while (outLen > 1u && std::fabs(ir[outLen - 1u]) < 1e-7f) {
            --outLen;
        }
    }

    float maxAbs = 0.0f;
    for (size_t i = 0; i < outLen; ++i) {
        if (std::isfinite(ir[i])) {
            maxAbs = std::max(maxAbs, std::fabs(ir[i]));
        }
    }
    const float scale = (normalize && maxAbs > 1.0f) ? (1.0f / maxAbs) : 1.0f;

    outFloat.resize(outLen);
    for (size_t i = 0; i < outLen; ++i) {
        const float v = std::isfinite(ir[i]) ? (ir[i] * scale) : 0.0f;
        outFloat[i] = normalize ? std::clamp(v, -1.0f, 1.0f) : v;
    }

    if (outInfo) {
        *outInfo = {AudioStatus::Ok, static_cast<uint32_t>(outFloat.size()), kDefaultSampleRate, 1u, ""};
    }
    return AudioStatus::Ok;
}

AudioStatus DecodeFftIrToInt16(
    const uint8_t*        data,
    size_t                dataBytes,
    uint32_t              validSampleCount,
    std::vector<int16_t>& outPcm,
    DecodeResult*         outInfo)
{
    outPcm.clear();
    std::vector<float> floatIr;
    const AudioStatus st = DecodeFftIrToFloat(data, dataBytes, validSampleCount, floatIr, outInfo);
    if (!Succeeded(st)) {
        return st;
    }
    outPcm.resize(floatIr.size());
    for (size_t i = 0; i < floatIr.size(); ++i) {
        const float scaled = std::clamp(floatIr[i] * 32767.0f, -32768.0f, 32767.0f);
        outPcm[i] = static_cast<int16_t>(std::lrintf(scaled));
    }
    return AudioStatus::Ok;
}

} // namespace pc_compat::audio
