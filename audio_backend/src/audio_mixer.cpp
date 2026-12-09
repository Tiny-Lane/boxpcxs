#include "pc_compat_audio/audio_mixer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace pc_compat::audio {

namespace {

constexpr float kHalfPi       = 1.57079632679489661923f;
constexpr float kInvSqrt2     = 0.70710678118654752440f;

inline float Clamp(float v, float lo, float hi) noexcept {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

inline VoiceParams SanitizeVoiceParams(const VoiceParams& in) noexcept {
    VoiceParams out = in;
    out.gain  = Clamp(dsp::Sanitize(in.gain), 0.0f, 4.0f);
    out.pan   = Clamp(dsp::Sanitize(in.pan), -1.0f, 1.0f);
    out.pitch = Clamp(dsp::Sanitize(in.pitch), 0.125f, 4.0f);
    if (static_cast<uint8_t>(out.bus) >= static_cast<uint8_t>(MixBusId::Count)) {
        out.bus = MixBusId::Sfx;
    }
    return out;
}

} // namespace

namespace dsp {

// 4-point cubic Hermite interpolation resampler.
float Hermite4(float y0, float y1, float y2, float y3, float t) noexcept {
    const float c0 = y1;
    const float c1 = 0.5f * (y2 - y0);
    const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + c0;
}

// Linear transparent below 0.80; smooth tanh soft-knee limiting above 0.80 up to 0.98.
float SoftLimit(float x) noexcept {
    const float ax = std::fabs(x);
    if (ax <= 0.80f) {
        return x;
    }
    const float limited = 0.80f + 0.18f * std::tanh((ax - 0.80f) / 0.18f);
    return (x >= 0.0f) ? limited : -limited;
}

float Sanitize(float v) noexcept {
    return std::isfinite(v) ? v : 0.0f;
}

float FlushDenormal(float v) noexcept {
    return (std::fabs(v) < 1e-20f) ? 0.0f : v;
}

// Downmixes 1/2/4/5.1(6)/7.1(8) interleaved channels into stereo using ITU-R BS.775 folddown coefficients.
void DownmixFrameToStereo(const float* inChannels, uint32_t channelCount, float& outL, float& outR) noexcept {
    if (!inChannels || channelCount == 0u) {
        outL = 0.0f;
        outR = 0.0f;
        return;
    }
    switch (channelCount) {
        case 1u:
            outL = inChannels[0];
            outR = inChannels[0];
            break;
        case 2u:
            outL = inChannels[0];
            outR = inChannels[1];
            break;
        case 4u:
            // FL, FR, BL, BR
            outL = inChannels[0] + kInvSqrt2 * inChannels[2];
            outR = inChannels[1] + kInvSqrt2 * inChannels[3];
            break;
        case 6u:
            // Standard 5.1 (SMPTE / WASAPI order: FL, FR, FC, LFE, BL, BR)
            outL = inChannels[0] + kInvSqrt2 * inChannels[2] + 0.25f * inChannels[3] + kInvSqrt2 * inChannels[4];
            outR = inChannels[1] + kInvSqrt2 * inChannels[2] + 0.25f * inChannels[3] + kInvSqrt2 * inChannels[5];
            break;
        case 8u:
            // Standard 7.1 (FL, FR, FC, LFE, BL, BR, SL, SR)
            outL = inChannels[0] + kInvSqrt2 * inChannels[2] + 0.25f * inChannels[3]
                 + 0.5f * inChannels[4] + 0.5f * inChannels[6];
            outR = inChannels[1] + kInvSqrt2 * inChannels[2] + 0.25f * inChannels[3]
                 + 0.5f * inChannels[5] + 0.5f * inChannels[7];
            break;
        default: {
            float l = 0.0f;
            float r = 0.0f;
            for (uint32_t c = 0u; c < channelCount; ++c) {
                if ((c & 1u) == 0u) {
                    l += inChannels[c];
                } else {
                    r += inChannels[c];
                }
            }
            const float norm = 1.0f / static_cast<float>(std::max(1u, (channelCount + 1u) / 2u));
            outL = l * norm;
            outR = r * norm;
            break;
        }
    }
}

void ComputeConstantPowerPan(float pan, float& outGainL, float& outGainR) noexcept {
    const float p = Clamp(pan, -1.0f, 1.0f);
    const float angle = (p * 0.5f + 0.5f) * kHalfPi;
    outGainL = std::cos(angle) * 1.41421356f;
    outGainR = std::sin(angle) * 1.41421356f;
    // At pan = 0, cos(pi/4)*sqrt(2) == 1.0 and sin(pi/4)*sqrt(2) == 1.0 so center preserves unity stereo gain.
}

} // namespace dsp

struct AudioMixBus::StreamVoice {
    PcmStreamHandle       handle     = kInvalidPcmStreamHandle;
    uint32_t              sampleRate = kDefaultSampleRate;
    uint32_t              channels   = 2u;
    std::mutex            consumeMutex;
    VoiceParams           params{};
    LockFreePcmRingBuffer ring;

    // Resampling sliding window of last 4 stereo frames for Hermite4 / linear interpolation.
    std::array<float, 4>  histL{};
    std::array<float, 4>  histR{};
    uint32_t              primedFrames = 0u;
    double                fracCursor   = 0.0;
    // Anti-click underrun decay state (32-sample smooth ramp when ring runs dry mid-block).
    float                 lastOutL     = 0.0f;
    float                 lastOutR     = 0.0f;
    uint32_t              underrunFade = 0u;

    void ResetHistory() noexcept {
        histL.fill(0.0f);
        histR.fill(0.0f);
        primedFrames = 0u;
        fracCursor = 0.0;
        lastOutL = 0.0f;
        lastOutR = 0.0f;
        underrunFade = 0u;
    }

    bool PullOneStereoFrame(float& outL, float& outR) noexcept {
        float tmp[kMaxMixChannels]{};
        if (ring.PopInterleavedFloat(tmp, 1u) == 0u) {
            return false;
        }
        dsp::DownmixFrameToStereo(tmp, channels, outL, outR);
        return true;
    }

    bool ShiftInOneFrame() noexcept {
        float l = 0.0f;
        float r = 0.0f;
        if (!PullOneStereoFrame(l, r)) {
            return false;
        }
        if (primedFrames == 0u) {
            histL = {l, l, l, l};
            histR = {r, r, r, r};
            primedFrames = 1u;
        } else if (primedFrames == 1u) {
            histL[2] = l;
            histL[3] = l;
            histR[2] = r;
            histR[3] = r;
            primedFrames = 2u;
        } else if (primedFrames == 2u) {
            histL[3] = l;
            histR[3] = r;
            primedFrames = 4u;
        } else {
            histL[0] = histL[1];
            histL[1] = histL[2];
            histL[2] = histL[3];
            histL[3] = l;

            histR[0] = histR[1];
            histR[1] = histR[2];
            histR[2] = histR[3];
            histR[3] = r;
        }
        return true;
    }
};

AudioMixBus::AudioMixBus(uint32_t outputSampleRate)
    : outputSampleRate_(outputSampleRate > 0u ? outputSampleRate : kDefaultSampleRate)
{
    scratchL_.reserve(2048u);
    scratchR_.reserve(2048u);
    renderStreamsScratch_.reserve(64u);
}

AudioMixBus::~AudioMixBus() = default;

PcmStreamHandle AudioMixBus::CreatePcmStream(
    uint32_t           sourceSampleRate,
    uint32_t           channels,
    uint32_t           ringCapacityFrames,
    const VoiceParams& params)
{
    if (sourceSampleRate == 0u || channels == 0u || channels > kMaxMixChannels || ringCapacityFrames == 0u) {
        return kInvalidPcmStreamHandle;
    }

    auto stream = std::make_shared<StreamVoice>();
    if (!stream->ring.Initialize(ringCapacityFrames, channels)) {
        return kInvalidPcmStreamHandle;
    }
    stream->sampleRate = sourceSampleRate;
    stream->channels = channels;
    stream->params = SanitizeVoiceParams(params);

    std::unique_lock<std::shared_mutex> lock(mutex_);
    const PcmStreamHandle handle = nextStreamHandle_++;
    if (nextStreamHandle_ == kInvalidPcmStreamHandle) {
        nextStreamHandle_ = 1u;
    }
    stream->handle = handle;
    streamVoices_.push_back(std::move(stream));
    return handle;
}

uint32_t AudioMixBus::PushPcmStreamFloat(PcmStreamHandle handle, const float* interleavedSamples, uint32_t frameCount) {
    if (handle == kInvalidPcmStreamHandle || !interleavedSamples || frameCount == 0u) {
        return 0u;
    }
    std::shared_ptr<StreamVoice> stream;
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        for (const auto& s : streamVoices_) {
            if (s && s->handle == handle) {
                stream = s;
                break;
            }
        }
    }
    return stream ? stream->ring.PushInterleavedFloat(interleavedSamples, frameCount) : 0u;
}

uint32_t AudioMixBus::PushPcmStreamInt16(PcmStreamHandle handle, const int16_t* interleavedSamples, uint32_t frameCount) {
    if (handle == kInvalidPcmStreamHandle || !interleavedSamples || frameCount == 0u) {
        return 0u;
    }
    std::shared_ptr<StreamVoice> stream;
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        for (const auto& s : streamVoices_) {
            if (s && s->handle == handle) {
                stream = s;
                break;
            }
        }
    }
    return stream ? stream->ring.PushInterleavedInt16(interleavedSamples, frameCount) : 0u;
}

uint32_t AudioMixBus::GetPcmStreamBufferedFrames(PcmStreamHandle handle) const {
    if (handle == kInvalidPcmStreamHandle) {
        return 0u;
    }
    std::shared_ptr<StreamVoice> stream;
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        for (const auto& s : streamVoices_) {
            if (s && s->handle == handle) {
                stream = s;
                break;
            }
        }
    }
    return stream ? stream->ring.AvailableReadFrames() : 0u;
}

bool AudioMixBus::ClearPcmStream(PcmStreamHandle handle) {
    if (handle == kInvalidPcmStreamHandle) {
        return false;
    }
    std::shared_ptr<StreamVoice> stream;
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        for (auto& s : streamVoices_) {
            if (s && s->handle == handle) {
                stream = s;
                break;
            }
        }
    }
    if (!stream) {
        return false;
    }
    std::lock_guard<std::mutex> cLock(stream->consumeMutex);
    stream->ring.Clear();
    stream->ResetHistory();
    return true;
}

bool AudioMixBus::DestroyPcmStream(PcmStreamHandle handle) {
    if (handle == kInvalidPcmStreamHandle) {
        return false;
    }
    std::unique_lock<std::shared_mutex> lock(mutex_);
    const auto it = std::remove_if(
        streamVoices_.begin(),
        streamVoices_.end(),
        [handle](const std::shared_ptr<StreamVoice>& s) { return !s || s->handle == handle; });
    const bool found = (it != streamVoices_.end());
    streamVoices_.erase(it, streamVoices_.end());
    return found;
}

void AudioMixBus::RenderInterleavedStereo(float* outStereo, uint32_t frameCount) noexcept {
    if (!outStereo || frameCount == 0u) {
        return;
    }

    if (scratchL_.size() < frameCount) {
        scratchL_.resize(frameCount);
        scratchR_.resize(frameCount);
    }
    std::fill_n(scratchL_.data(), frameCount, 0.0f);
    std::fill_n(scratchR_.data(), frameCount, 0.0f);

    renderStreamsScratch_.clear();
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        renderStreamsScratch_.insert(renderStreamsScratch_.end(), streamVoices_.begin(), streamVoices_.end());
    }

    // Mix lock-free SPSC stream voices without blocking PushPcmStream*
    constexpr uint32_t kUnderrunFadeSamples = 32u;
    for (auto& streamPtr : renderStreamsScratch_) {
        if (!streamPtr) {
            continue;
        }
        auto& s = *streamPtr;
        std::lock_guard<std::mutex> cLock(s.consumeMutex);
        const uint32_t avail = s.ring.AvailableReadFrames();
        if (avail == 0u && s.primedFrames == 0u && s.underrunFade == 0u) {
            continue;
        }
        const VoiceParams sp = s.params;
        float panL = 1.0f;
        float panR = 1.0f;
        dsp::ComputeConstantPowerPan(sp.pan, panL, panR);
        const float gainL = sp.gain * panL;
        const float gainR = sp.gain * panR;
        const double step = (static_cast<double>(s.sampleRate) / static_cast<double>(outputSampleRate_))
                          * static_cast<double>(sp.pitch);

        // Fast exact 1:1 path when source rate matches master rate and pitch == 1.0
        if (s.sampleRate == outputSampleRate_ && std::fabs(sp.pitch - 1.0f) < 1e-5f) {
            for (uint32_t i = 0u; i < frameCount; ++i) {
                float l = 0.0f;
                float r = 0.0f;
                if (!s.PullOneStereoFrame(l, r)) {
                    if (s.underrunFade > 0u) {
                        const float ramp = static_cast<float>(s.underrunFade - 1u) / static_cast<float>(kUnderrunFadeSamples);
                        scratchL_[i] += s.lastOutL * ramp;
                        scratchR_[i] += s.lastOutR * ramp;
                        --s.underrunFade;
                        continue;
                    }
                    s.lastOutL = 0.0f;
                    s.lastOutR = 0.0f;
                    break;
                }
                const float outL = l * gainL;
                const float outR = r * gainR;
                scratchL_[i] += outL;
                scratchR_[i] += outR;
                s.lastOutL = outL;
                s.lastOutR = outR;
                s.underrunFade = (std::fabs(outL) > 1e-5f || std::fabs(outR) > 1e-5f) ? kUnderrunFadeSamples : 0u;
            }
            continue;
        }

        // General resampled streaming path (Hermite4 or Linear)
        while (s.primedFrames < 4u) {
            if (!s.ShiftInOneFrame()) {
                break;
            }
        }
        if (s.primedFrames < 2u) {
            if (s.underrunFade > 0u) {
                for (uint32_t i = 0u; i < frameCount && s.underrunFade > 0u; ++i) {
                    const float ramp = static_cast<float>(s.underrunFade - 1u) / static_cast<float>(kUnderrunFadeSamples);
                    scratchL_[i] += s.lastOutL * ramp;
                    scratchR_[i] += s.lastOutR * ramp;
                    --s.underrunFade;
                }
                if (s.underrunFade == 0u) {
                    s.ResetHistory();
                }
            }
            continue;
        }

        for (uint32_t i = 0u; i < frameCount; ++i) {
            bool underrun = false;
            while (s.fracCursor >= 1.0) {
                if (!s.ShiftInOneFrame()) {
                    underrun = true;
                    break;
                }
                s.fracCursor -= 1.0;
            }
            if (underrun) {
                if (s.underrunFade > 0u) {
                    while (i < frameCount && s.underrunFade > 0u) {
                        const float ramp = static_cast<float>(s.underrunFade - 1u) / static_cast<float>(kUnderrunFadeSamples);
                        scratchL_[i] += s.lastOutL * ramp;
                        scratchR_[i] += s.lastOutR * ramp;
                        --s.underrunFade;
                        ++i;
                    }
                }
                if (s.underrunFade == 0u) {
                    s.ResetHistory();
                }
                break;
            }

            const float t = static_cast<float>(s.fracCursor);
            float l = 0.0f;
            float r = 0.0f;
            if (sp.resample == ResampleQuality::Hermite4 && s.primedFrames >= 4u) {
                l = dsp::Hermite4(s.histL[0], s.histL[1], s.histL[2], s.histL[3], t);
                r = dsp::Hermite4(s.histR[0], s.histR[1], s.histR[2], s.histR[3], t);
            } else {
                l = s.histL[1] + (s.histL[2] - s.histL[1]) * t;
                r = s.histR[1] + (s.histR[2] - s.histR[1]) * t;
            }
            const float outL = l * gainL;
            const float outR = r * gainR;
            scratchL_[i] += outL;
            scratchR_[i] += outR;
            s.lastOutL = outL;
            s.lastOutR = outR;
            s.underrunFade = (std::fabs(outL) > 1e-5f || std::fabs(outR) > 1e-5f) ? kUnderrunFadeSamples : 0u;
            s.fracCursor += step;
        }
    }

    renderStreamsScratch_.clear();

    // Apply sanitization and soft limiting.
    for (uint32_t i = 0u; i < frameCount; ++i) {
        float l = scratchL_[i];
        float r = scratchR_[i];

        if (!std::isfinite(l)) {
            l = 0.0f;
        }
        if (!std::isfinite(r)) {
            r = 0.0f;
        }

        l = dsp::SoftLimit(l);
        r = dsp::SoftLimit(r);

        l = dsp::FlushDenormal(l);
        r = dsp::FlushDenormal(r);

        outStereo[static_cast<size_t>(i) * 2u]      = l;
        outStereo[static_cast<size_t>(i) * 2u + 1u] = r;
    }
}

} // namespace pc_compat::audio
