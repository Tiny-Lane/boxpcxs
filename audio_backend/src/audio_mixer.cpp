#include "pc_compat_audio/audio_mixer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace pc_compat::audio {

namespace {

constexpr float kHalfPi       = 1.57079632679489661923f;
constexpr float kInvSqrt2     = 0.70710678118654752440f;
constexpr float kInt16ToFloat = 1.0f / 32768.0f;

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

struct AudioMixBus::ClipVoice {
    VoiceHandle        handle     = kInvalidVoiceHandle;
    uint32_t           sampleRate = kDefaultSampleRate;
    uint32_t           channels   = 1u;
    uint32_t           frameCount = 0u;
    double             cursor     = 0.0;
    mutable std::mutex paramMutex;
    VoiceParams        params{};
    std::vector<float> samples;
    std::atomic<bool>  finished{false};
    std::atomic<bool>  stopRequested{false};

    void SampleStereoAt(double pos, ResampleQuality quality, bool loop, float& outL, float& outR) const noexcept {
        if (frameCount == 0u) {
            outL = 0.0f;
            outR = 0.0f;
            return;
        }
        const int64_t i1 = static_cast<int64_t>(std::floor(pos));
        const float frac = static_cast<float>(pos - static_cast<double>(i1));

        auto indexClamp = [this, loop](int64_t idx) noexcept -> uint32_t {
            if (loop) {
                const int64_t n = static_cast<int64_t>(frameCount);
                int64_t wrapped = idx % n;
                if (wrapped < 0) {
                    wrapped += n;
                }
                return static_cast<uint32_t>(wrapped);
            }
            if (idx < 0) {
                return 0u;
            }
            if (idx >= static_cast<int64_t>(frameCount)) {
                return frameCount - 1u;
            }
            return static_cast<uint32_t>(idx);
        };

        auto frameLR = [this, &indexClamp](int64_t idx, float& l, float& r) noexcept {
            const uint32_t fi = indexClamp(idx);
            dsp::DownmixFrameToStereo(samples.data() + static_cast<size_t>(fi) * channels, channels, l, r);
        };

        if (quality == ResampleQuality::Hermite4 && frameCount >= 4u) {
            float l0 = 0.0f, r0 = 0.0f, l1 = 0.0f, r1 = 0.0f;
            float l2 = 0.0f, r2 = 0.0f, l3 = 0.0f, r3 = 0.0f;
            frameLR(i1 - 1, l0, r0);
            frameLR(i1,     l1, r1);
            frameLR(i1 + 1, l2, r2);
            frameLR(i1 + 2, l3, r3);
            outL = dsp::Hermite4(l0, l1, l2, l3, frac);
            outR = dsp::Hermite4(r0, r1, r2, r3, frac);
        } else {
            float l1 = 0.0f, r1 = 0.0f, l2 = 0.0f, r2 = 0.0f;
            frameLR(i1,     l1, r1);
            frameLR(i1 + 1, l2, r2);
            outL = l1 + (l2 - l1) * frac;
            outR = r1 + (r2 - r1) * frac;
        }
    }
};

struct AudioMixBus::StreamVoice {
    PcmStreamHandle       handle     = kInvalidPcmStreamHandle;
    uint32_t              sampleRate = kDefaultSampleRate;
    uint32_t              channels   = 2u;
    mutable std::mutex    paramMutex;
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
    for (auto& g : busGains_) {
        g.store(1.0f, std::memory_order_relaxed);
    }
    scratchL_.reserve(2048u);
    scratchR_.reserve(2048u);
    renderClipsScratch_.reserve(64u);
    renderStreamsScratch_.reserve(64u);
}

AudioMixBus::~AudioMixBus() = default;

void AudioMixBus::SetMasterGain(float linearGain) noexcept {
    masterGain_.store(Clamp(dsp::Sanitize(linearGain), 0.0f, 4.0f), std::memory_order_relaxed);
}

float AudioMixBus::GetMasterGain() const noexcept {
    return masterGain_.load(std::memory_order_relaxed);
}

void AudioMixBus::SetBusGain(MixBusId bus, float linearGain) noexcept {
    const size_t idx = static_cast<size_t>(bus);
    if (idx < busGains_.size()) {
        busGains_[idx].store(Clamp(dsp::Sanitize(linearGain), 0.0f, 4.0f), std::memory_order_relaxed);
    }
}

float AudioMixBus::GetBusGain(MixBusId bus) const noexcept {
    const size_t idx = static_cast<size_t>(bus);
    return (idx < busGains_.size()) ? busGains_[idx].load(std::memory_order_relaxed) : 1.0f;
}

void AudioMixBus::SetMuted(bool muted) noexcept {
    muted_.store(muted, std::memory_order_relaxed);
}

bool AudioMixBus::IsMuted() const noexcept {
    return muted_.load(std::memory_order_relaxed);
}

void AudioMixBus::SetSoftLimiterEnabled(bool enabled) noexcept {
    softLimiterEnabled_.store(enabled, std::memory_order_relaxed);
}

bool AudioMixBus::IsSoftLimiterEnabled() const noexcept {
    return softLimiterEnabled_.load(std::memory_order_relaxed);
}

VoiceHandle AudioMixBus::PlayClipFloat(
    const float*       interleavedSamples,
    uint32_t           frameCount,
    uint32_t           sampleRate,
    uint32_t           channels,
    const VoiceParams& params)
{
    if (!interleavedSamples || frameCount == 0u || sampleRate == 0u ||
        channels == 0u || channels > kMaxMixChannels) {
        return kInvalidVoiceHandle;
    }

    auto voice = std::make_shared<ClipVoice>();
    voice->sampleRate = sampleRate;
    voice->channels = channels;
    voice->frameCount = frameCount;
    voice->params = SanitizeVoiceParams(params);
    voice->samples.assign(
        interleavedSamples,
        interleavedSamples + static_cast<size_t>(frameCount) * static_cast<size_t>(channels));

    std::unique_lock<std::shared_mutex> lock(mutex_);
    const VoiceHandle handle = nextVoiceHandle_++;
    if (nextVoiceHandle_ == kInvalidVoiceHandle) {
        nextVoiceHandle_ = 1u;
    }
    voice->handle = handle;
    clipVoices_.push_back(std::move(voice));
    return handle;
}

VoiceHandle AudioMixBus::PlayClipInt16(
    const int16_t*     interleavedSamples,
    uint32_t           frameCount,
    uint32_t           sampleRate,
    uint32_t           channels,
    const VoiceParams& params)
{
    if (!interleavedSamples || frameCount == 0u || sampleRate == 0u ||
        channels == 0u || channels > kMaxMixChannels) {
        return kInvalidVoiceHandle;
    }
    const size_t total = static_cast<size_t>(frameCount) * static_cast<size_t>(channels);
    std::vector<float> flt(total);
    for (size_t i = 0; i < total; ++i) {
        flt[i] = static_cast<float>(interleavedSamples[i]) * kInt16ToFloat;
    }
    return PlayClipFloat(flt.data(), frameCount, sampleRate, channels, params);
}

bool AudioMixBus::UpdateVoiceParams(VoiceHandle handle, const VoiceParams& params) {
    if (handle == kInvalidVoiceHandle) {
        return false;
    }
    std::shared_ptr<ClipVoice> voice;
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        for (auto& v : clipVoices_) {
            if (v && v->handle == handle) {
                voice = v;
                break;
            }
        }
    }
    if (!voice) {
        return false;
    }
    std::lock_guard<std::mutex> pLock(voice->paramMutex);
    voice->params = SanitizeVoiceParams(params);
    return true;
}

bool AudioMixBus::StopVoice(VoiceHandle handle) {
    if (handle == kInvalidVoiceHandle) {
        return false;
    }
    std::unique_lock<std::shared_mutex> lock(mutex_);
    const auto it = std::remove_if(
        clipVoices_.begin(),
        clipVoices_.end(),
        [handle](const std::shared_ptr<ClipVoice>& v) {
            if (!v) return true;
            if (v->handle == handle) {
                v->stopRequested.store(true, std::memory_order_release);
                return true;
            }
            return false;
        });
    const bool found = (it != clipVoices_.end());
    clipVoices_.erase(it, clipVoices_.end());
    return found;
}

bool AudioMixBus::IsVoiceActive(VoiceHandle handle) const {
    if (handle == kInvalidVoiceHandle) {
        return false;
    }
    std::shared_lock<std::shared_mutex> lock(mutex_);
    for (const auto& v : clipVoices_) {
        if (v && v->handle == handle &&
            !v->finished.load(std::memory_order_acquire) &&
            !v->stopRequested.load(std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

void AudioMixBus::StopAllVoices() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (auto& v : clipVoices_) {
        if (v) {
            v->stopRequested.store(true, std::memory_order_release);
        }
    }
    clipVoices_.clear();
}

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

bool AudioMixBus::UpdatePcmStreamParams(PcmStreamHandle handle, const VoiceParams& params) {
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
    std::lock_guard<std::mutex> pLock(stream->paramMutex);
    stream->params = SanitizeVoiceParams(params);
    return true;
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

    uint32_t activeClips = 0u;
    uint32_t activeStreams = 0u;
    uint64_t limitedCount = 0u;
    uint64_t nonFiniteCount = 0u;
    uint64_t underrunEvents = 0u;
    uint64_t underrunFrames = 0u;

    if (scratchL_.size() < frameCount) {
        scratchL_.resize(frameCount);
        scratchR_.resize(frameCount);
    }
    std::fill_n(scratchL_.data(), frameCount, 0.0f);
    std::fill_n(scratchR_.data(), frameCount, 0.0f);

    renderClipsScratch_.clear();
    renderStreamsScratch_.clear();
    {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        renderClipsScratch_.insert(renderClipsScratch_.end(), clipVoices_.begin(), clipVoices_.end());
        renderStreamsScratch_.insert(renderStreamsScratch_.end(), streamVoices_.begin(), streamVoices_.end());
    }

    bool anyClipFinished = false;

    // 1. Mix clip voices without holding AudioMixBus::mutex_
    for (auto& voicePtr : renderClipsScratch_) {
        if (!voicePtr || voicePtr->finished.load(std::memory_order_acquire) ||
            voicePtr->stopRequested.load(std::memory_order_acquire) || voicePtr->frameCount == 0u) {
            continue;
        }
        ++activeClips;
        auto& v = *voicePtr;
        VoiceParams vp{};
        {
            std::lock_guard<std::mutex> pLock(v.paramMutex);
            vp = v.params;
        }
        const float busGain = GetBusGain(vp.bus);
        float panL = 1.0f;
        float panR = 1.0f;
        dsp::ComputeConstantPowerPan(vp.pan, panL, panR);
        const float gainL = vp.gain * busGain * panL;
        const float gainR = vp.gain * busGain * panR;
        const double step = (static_cast<double>(v.sampleRate) / static_cast<double>(outputSampleRate_))
                          * static_cast<double>(vp.pitch);

        for (uint32_t i = 0u; i < frameCount; ++i) {
            if (v.stopRequested.load(std::memory_order_relaxed)) {
                v.finished.store(true, std::memory_order_release);
                anyClipFinished = true;
                break;
            }
            if (!vp.loop && v.cursor >= static_cast<double>(v.frameCount)) {
                v.finished.store(true, std::memory_order_release);
                anyClipFinished = true;
                break;
            }
            float l = 0.0f;
            float r = 0.0f;
            v.SampleStereoAt(v.cursor, vp.resample, vp.loop, l, r);
            scratchL_[i] += l * gainL;
            scratchR_[i] += r * gainR;
            v.cursor += step;
            if (vp.loop && v.cursor >= static_cast<double>(v.frameCount)) {
                v.cursor = std::fmod(v.cursor, static_cast<double>(v.frameCount));
            }
        }
    }

    if (anyClipFinished) {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        clipVoices_.erase(
            std::remove_if(
                clipVoices_.begin(),
                clipVoices_.end(),
                [](const std::shared_ptr<ClipVoice>& v) {
                    return !v || v->finished.load(std::memory_order_acquire) ||
                           v->stopRequested.load(std::memory_order_acquire);
                }),
            clipVoices_.end());
    }

    // 2. Mix lock-free SPSC stream voices without blocking PushPcmStream*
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
        ++activeStreams;

        VoiceParams sp{};
        {
            std::lock_guard<std::mutex> pLock(s.paramMutex);
            sp = s.params;
        }
        const float busGain = GetBusGain(sp.bus);
        float panL = 1.0f;
        float panR = 1.0f;
        dsp::ComputeConstantPowerPan(sp.pan, panL, panR);
        const float gainL = sp.gain * busGain * panL;
        const float gainR = sp.gain * busGain * panR;
        const double step = (static_cast<double>(s.sampleRate) / static_cast<double>(outputSampleRate_))
                          * static_cast<double>(sp.pitch);

        // Fast exact 1:1 path when source rate matches master rate and pitch == 1.0
        if (s.sampleRate == outputSampleRate_ && std::fabs(sp.pitch - 1.0f) < 1e-5f) {
            bool countedUnderrun = false;
            for (uint32_t i = 0u; i < frameCount; ++i) {
                float l = 0.0f;
                float r = 0.0f;
                if (!s.PullOneStereoFrame(l, r)) {
                    if (s.underrunFade > 0u) {
                        if (!countedUnderrun) {
                            ++underrunEvents;
                            countedUnderrun = true;
                        }
                        ++underrunFrames;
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
                ++underrunEvents;
                for (uint32_t i = 0u; i < frameCount && s.underrunFade > 0u; ++i) {
                    const float ramp = static_cast<float>(s.underrunFade - 1u) / static_cast<float>(kUnderrunFadeSamples);
                    scratchL_[i] += s.lastOutL * ramp;
                    scratchR_[i] += s.lastOutR * ramp;
                    --s.underrunFade;
                    ++underrunFrames;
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
                    ++underrunEvents;
                    while (i < frameCount && s.underrunFade > 0u) {
                        const float ramp = static_cast<float>(s.underrunFade - 1u) / static_cast<float>(kUnderrunFadeSamples);
                        scratchL_[i] += s.lastOutL * ramp;
                        scratchR_[i] += s.lastOutR * ramp;
                        --s.underrunFade;
                        ++underrunFrames;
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

    renderClipsScratch_.clear();
    renderStreamsScratch_.clear();

    // 3. Apply master gain, mute, sanitization, soft limiter, and update metering
    const float masterGain = muted_.load(std::memory_order_relaxed)
        ? 0.0f
        : (masterGain_.load(std::memory_order_relaxed) * GetBusGain(MixBusId::Master));
    const bool useLimiter = softLimiterEnabled_.load(std::memory_order_relaxed);

    float peakL = 0.0f;
    float peakR = 0.0f;
    double sumSqL = 0.0;
    double sumSqR = 0.0;

    for (uint32_t i = 0u; i < frameCount; ++i) {
        float l = scratchL_[i] * masterGain;
        float r = scratchR_[i] * masterGain;

        if (!std::isfinite(l)) {
            l = 0.0f;
            ++nonFiniteCount;
        }
        if (!std::isfinite(r)) {
            r = 0.0f;
            ++nonFiniteCount;
        }

        if (useLimiter) {
            if (std::fabs(l) > 0.80f) ++limitedCount;
            if (std::fabs(r) > 0.80f) ++limitedCount;
            l = dsp::SoftLimit(l);
            r = dsp::SoftLimit(r);
        } else {
            l = Clamp(l, -1.0f, 1.0f);
            r = Clamp(r, -1.0f, 1.0f);
        }

        l = dsp::FlushDenormal(l);
        r = dsp::FlushDenormal(r);

        outStereo[static_cast<size_t>(i) * 2u]      = l;
        outStereo[static_cast<size_t>(i) * 2u + 1u] = r;

        peakL = std::max(peakL, std::fabs(l));
        peakR = std::max(peakR, std::fabs(r));
        sumSqL += static_cast<double>(l) * static_cast<double>(l);
        sumSqR += static_cast<double>(r) * static_cast<double>(r);
    }

    const float rmsL = static_cast<float>(std::sqrt(sumSqL / static_cast<double>(frameCount)));
    const float rmsR = static_cast<float>(std::sqrt(sumSqR / static_cast<double>(frameCount)));

    std::lock_guard<std::mutex> mlock(meterMutex_);
    meterStats_.peakL = peakL;
    meterStats_.peakR = peakR;
    meterStats_.rmsL = rmsL;
    meterStats_.rmsR = rmsR;
    meterStats_.framesRendered += frameCount;
    meterStats_.activeClipVoices = activeClips;
    meterStats_.activeStreamVoices = activeStreams;
    meterStats_.softLimitedSamples += limitedCount;
    meterStats_.sanitizedNonFinite += nonFiniteCount;
    meterStats_.streamUnderrunEvents += underrunEvents;
    meterStats_.streamUnderrunFrames += underrunFrames;
}

MixerMeterStats AudioMixBus::GetMeterStats() const noexcept {
    std::lock_guard<std::mutex> lock(meterMutex_);
    return meterStats_;
}

void AudioMixBus::ResetMeterStats() noexcept {
    std::lock_guard<std::mutex> lock(meterMutex_);
    meterStats_ = {};
}

} // namespace pc_compat::audio
