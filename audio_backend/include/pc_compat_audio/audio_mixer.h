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

using VoiceHandle     = uint32_t;
using PcmStreamHandle = uint32_t;

inline constexpr VoiceHandle     kInvalidVoiceHandle     = 0u;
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

struct MixerMeterStats {
    float    peakL                 = 0.0f;
    float    peakR                 = 0.0f;
    float    rmsL                  = 0.0f;
    float    rmsR                  = 0.0f;
    uint64_t framesRendered        = 0u;
    uint32_t activeClipVoices      = 0u;
    uint32_t activeStreamVoices    = 0u;
    uint64_t softLimitedSamples    = 0u;
    uint64_t sanitizedNonFinite    = 0u;
    uint64_t streamUnderrunEvents  = 0u;
    uint64_t streamUnderrunFrames  = 0u;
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

    void  SetMasterGain(float linearGain) noexcept;
    float GetMasterGain() const noexcept;
    void  SetBusGain(MixBusId bus, float linearGain) noexcept;
    float GetBusGain(MixBusId bus) const noexcept;
    void  SetMuted(bool muted) noexcept;
    bool  IsMuted() const noexcept;
    void  SetSoftLimiterEnabled(bool enabled) noexcept;
    bool  IsSoftLimiterEnabled() const noexcept;

    VoiceHandle PlayClipFloat(
        const float*       interleavedSamples,
        uint32_t           frameCount,
        uint32_t           sampleRate,
        uint32_t           channels,
        const VoiceParams& params = {});

    VoiceHandle PlayClipInt16(
        const int16_t*     interleavedSamples,
        uint32_t           frameCount,
        uint32_t           sampleRate,
        uint32_t           channels,
        const VoiceParams& params = {});

    bool UpdateVoiceParams(VoiceHandle handle, const VoiceParams& params);
    bool StopVoice(VoiceHandle handle);
    bool IsVoiceActive(VoiceHandle handle) const;
    void StopAllVoices();

    PcmStreamHandle CreatePcmStream(
        uint32_t           sourceSampleRate,
        uint32_t           channels,
        uint32_t           ringCapacityFrames = 48000u,
        const VoiceParams& params = {});

    uint32_t PushPcmStreamFloat(PcmStreamHandle handle, const float* interleavedSamples, uint32_t frameCount);
    uint32_t PushPcmStreamInt16(PcmStreamHandle handle, const int16_t* interleavedSamples, uint32_t frameCount);
    bool     UpdatePcmStreamParams(PcmStreamHandle handle, const VoiceParams& params);
    uint32_t GetPcmStreamBufferedFrames(PcmStreamHandle handle) const;
    bool     ClearPcmStream(PcmStreamHandle handle);
    bool     DestroyPcmStream(PcmStreamHandle handle);

    void RenderInterleavedStereo(float* outStereo, uint32_t frameCount) noexcept;

    MixerMeterStats GetMeterStats() const noexcept;
    void            ResetMeterStats() noexcept;

private:
    struct ClipVoice;
    struct StreamVoice;

    uint32_t outputSampleRate_ = kDefaultSampleRate;

    std::atomic<float> masterGain_{1.0f};
    std::array<std::atomic<float>, static_cast<size_t>(MixBusId::Count)> busGains_;
    std::atomic<bool>  muted_{false};
    std::atomic<bool>  softLimiterEnabled_{true};

    mutable std::shared_mutex mutex_;
    VoiceHandle        nextVoiceHandle_  = 1u;
    PcmStreamHandle    nextStreamHandle_ = 1u;
    std::vector<std::shared_ptr<ClipVoice>>   clipVoices_;
    std::vector<std::shared_ptr<StreamVoice>> streamVoices_;
    std::vector<std::shared_ptr<ClipVoice>>   renderClipsScratch_;
    std::vector<std::shared_ptr<StreamVoice>> renderStreamsScratch_;

    std::vector<float> scratchL_;
    std::vector<float> scratchR_;

    mutable std::mutex meterMutex_;
    MixerMeterStats    meterStats_{};
};

} // namespace pc_compat::audio
