#pragma once

#include "audio_types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pc_compat::audio {

class AudioMixBus;

using AudioRenderCallback = std::function<void(float* interleavedStereo, uint32_t frameCount)>;

enum class SinkState : uint8_t {
    Stopped                 = 0u,
    Running                 = 1u,
    RunningHeadlessFallback = 2u,
    Error                   = 3u,
};

struct WasapiEndpointProbe {
    bool         available        = false;
    long         hresult          = 0;
    std::wstring endpointName;
    uint32_t     mixSampleRate    = 0u;
    uint32_t     mixChannels      = 0u;
    uint32_t     mixBitsPerSample = 0u;
    bool         isFloatFormat    = false;
    std::string  diagnostic;
};

struct WasapiRuntimeStats {
    uint64_t underrunCount = 0u;
    uint64_t lateWakeCount = 0u;
    uint64_t reinitCount   = 0u;
    uint64_t maxCallbackUs = 0u;
};

struct WaveformAnalysis {
    uint32_t frameCount      = 0u;
    uint32_t channels        = 2u;
    float    rmsL            = 0.0f;
    float    rmsR            = 0.0f;
    float    peakAbsL        = 0.0f;
    float    peakAbsR        = 0.0f;
    float    dcOffsetL       = 0.0f;
    float    dcOffsetR       = 0.0f;
    uint64_t nanOrInfCount   = 0u;
    uint64_t outOfRangeCount = 0u;
};

class IAudioSink {
public:
    virtual ~IAudioSink() = default;

    virtual AudioStatus Start(AudioRenderCallback callback) = 0;
    virtual void        Stop() = 0;
    virtual SinkState   GetState() const noexcept = 0;
    virtual uint32_t    GetSampleRate() const noexcept = 0;
    virtual uint32_t    GetChannels() const noexcept = 0;
    virtual uint64_t    GetRenderedFrames() const noexcept = 0;
};

class WasapiAudioSink final : public IAudioSink {
public:
    explicit WasapiAudioSink(
        uint32_t sampleRate = kDefaultSampleRate,
        bool     allowHeadlessFallback = true);
    ~WasapiAudioSink() override;

    WasapiAudioSink(const WasapiAudioSink&) = delete;
    WasapiAudioSink& operator=(const WasapiAudioSink&) = delete;

    AudioStatus Start(AudioRenderCallback callback) override;
    void        Stop() override;
    SinkState   GetState() const noexcept override;
    uint32_t    GetSampleRate() const noexcept override { return sampleRate_; }
    uint32_t    GetChannels() const noexcept override { return kDefaultOutputChannels; }
    uint64_t    GetRenderedFrames() const noexcept override;

    long         GetLastHResult() const noexcept;
    std::string  GetDiagnosticMessage() const;
    std::wstring GetEndpointName() const;
    WasapiRuntimeStats GetRuntimeStats() const noexcept;

    static WasapiEndpointProbe ProbeDefaultEndpoint();

private:
    struct Impl;
    uint32_t              sampleRate_ = kDefaultSampleRate;
    bool                  allowHeadlessFallback_ = true;
    std::unique_ptr<Impl> impl_;
};

class OfflineCaptureSink final : public IAudioSink {
public:
    explicit OfflineCaptureSink(uint32_t sampleRate = kDefaultSampleRate);
    ~OfflineCaptureSink() override = default;

    AudioStatus Start(AudioRenderCallback callback) override;
    void        Stop() override;
    SinkState   GetState() const noexcept override { return state_; }
    uint32_t    GetSampleRate() const noexcept override { return sampleRate_; }
    uint32_t    GetChannels() const noexcept override { return kDefaultOutputChannels; }
    uint64_t    GetRenderedFrames() const noexcept override { return renderedFrames_; }

    AudioStatus PullFrames(uint32_t frameCount);
    AudioStatus PullFromBus(AudioMixBus& bus, uint32_t frameCount);

    void ResetCapture() noexcept;

    const std::vector<float>& GetCapturedSamples() const noexcept { return captured_; }
    uint32_t                  GetCapturedFrames() const noexcept;

    WaveformAnalysis AnalyzeWaveform() const noexcept;
    float            MeasureFrequencyMagnitudeGoertzel(float targetHz, uint32_t channel = 0u) const noexcept;
    bool             WriteWavPcm16(const std::wstring& outputPath) const;

private:
    uint32_t            sampleRate_     = kDefaultSampleRate;
    SinkState           state_          = SinkState::Stopped;
    uint64_t            renderedFrames_ = 0u;
    AudioRenderCallback callback_;
    std::vector<float>  captured_;
};

} // namespace pc_compat::audio
