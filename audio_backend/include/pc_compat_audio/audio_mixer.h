#pragma once

#include "audio_ring_buffer.h"
#include "audio_types.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <vector>

namespace pc_compat::audio {

using PcmStreamHandle = uint32_t;

inline constexpr PcmStreamHandle kInvalidPcmStreamHandle = 0u;

enum class ResampleQuality : uint8_t {
    Linear   = 0u,
    Hermite4 = 1u,
};

struct VoiceParams {
    float           gain     = 1.0f;  // Linear gain [0.0 .. 4.0]
    float           pan      = 0.0f;  // Constant-power pan [-1.0 = L, 0.0 = C, +1.0 = R]
    float           pitch    = 1.0f;  // Rate scale [0.125 .. 4.0]
    bool            loop     = false;
    MixBusId        bus      = MixBusId::Sfx;
    ResampleQuality resample = ResampleQuality::Hermite4;
};

namespace dsp {
float Hermite4(float y0, float y1, float y2, float y3, float t) noexcept;
float SoftLimit(float x) noexcept;
float Sanitize(float v) noexcept;
float FlushDenormal(float v) noexcept;
void  DownmixFrameToStereo(const float* inChannels, uint32_t channelCount, float& outL, float& outR) noexcept;
void  ComputeConstantPowerPan(float pan, float& outGainL, float& outGainR) noexcept;
} // namespace dsp

class AudioMixBus {
public:
    explicit AudioMixBus(uint32_t outputSampleRate = kDefaultSampleRate);
    ~AudioMixBus();

    AudioMixBus(const AudioMixBus&) = delete;
    AudioMixBus& operator=(const AudioMixBus&) = delete;

    uint32_t OutputSampleRate() const noexcept { return outputSampleRate_; }

    PcmStreamHandle CreatePcmStream(
        uint32_t           sourceSampleRate,
        uint32_t           channels,
        uint32_t           ringCapacityFrames = 48000u,
        const VoiceParams& params = {});

    uint32_t PushPcmStreamFloat(PcmStreamHandle handle, const float* interleavedSamples, uint32_t frameCount);
    uint32_t PushPcmStreamInt16(PcmStreamHandle handle, const int16_t* interleavedSamples, uint32_t frameCount);
    uint32_t GetPcmStreamBufferedFrames(PcmStreamHandle handle) const;
    bool     ClearPcmStream(PcmStreamHandle handle);
    bool     DestroyPcmStream(PcmStreamHandle handle);

    void RenderInterleavedStereo(float* outStereo, uint32_t frameCount) noexcept;

private:
    struct StreamVoice;

    uint32_t outputSampleRate_ = kDefaultSampleRate;

    mutable std::shared_mutex mutex_;
    PcmStreamHandle    nextStreamHandle_ = 1u;
    std::vector<std::shared_ptr<StreamVoice>> streamVoices_;
    std::vector<std::shared_ptr<StreamVoice>> renderStreamsScratch_;

    std::vector<float> scratchL_;
    std::vector<float> scratchR_;
};

} // namespace pc_compat::audio
