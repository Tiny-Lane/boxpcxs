#include "pc_compat_audio/audio_backend.h"

namespace pc_compat::audio {

AudioBackendHost::AudioBackendHost() = default;

AudioBackendHost::~AudioBackendHost() {
    Shutdown();
}

void AudioBackendHost::AttachSubsystems(const AudioBackendHostConfig& config) {
    acpShape_.AttachMixBus(mixBus_.get(), config.tapAcpShapeToMixBus);
    xapu_.AttachMixBus(mixBus_.get(), config.tapXApuToMixBus);
    chadXdsp_.AttachMixBus(mixBus_.get(), config.tapChadXdspToMixBus);
}

AudioStatus AudioBackendHost::InitializeWithWasapi(const AudioBackendHostConfig& config) {
    Shutdown();
    mixBus_ = std::make_unique<AudioMixBus>(config.outputSampleRate);
    AttachSubsystems(config);

    auto wasapi = std::make_unique<WasapiAudioSink>(config.outputSampleRate, config.allowHeadlessFallback);
    AudioMixBus* busPtr = mixBus_.get();
    const AudioStatus st = wasapi->Start([busPtr](float* outStereo, uint32_t frameCount) {
        busPtr->RenderInterleavedStereo(outStereo, frameCount);
    });
    if (!Succeeded(st)) {
        AttachSubsystems(AudioBackendHostConfig{config.outputSampleRate, false, false, false, false});
        acpShape_.AttachMixBus(nullptr, false);
        xapu_.AttachMixBus(nullptr, false);
        chadXdsp_.AttachMixBus(nullptr, false);
        mixBus_.reset();
        return st;
    }

    wasapiSink_ = wasapi.get();
    offlineSink_ = nullptr;
    sink_ = std::move(wasapi);
    initialized_ = true;
    return AudioStatus::Ok;
}

AudioStatus AudioBackendHost::InitializeOffline(const AudioBackendHostConfig& config) {
    Shutdown();
    mixBus_ = std::make_unique<AudioMixBus>(config.outputSampleRate);
    AttachSubsystems(config);

    auto offline = std::make_unique<OfflineCaptureSink>(config.outputSampleRate);
    AudioMixBus* busPtr = mixBus_.get();
    const AudioStatus st = offline->Start([busPtr](float* outStereo, uint32_t frameCount) {
        busPtr->RenderInterleavedStereo(outStereo, frameCount);
    });
    if (!Succeeded(st)) {
        acpShape_.AttachMixBus(nullptr, false);
        xapu_.AttachMixBus(nullptr, false);
        chadXdsp_.AttachMixBus(nullptr, false);
        mixBus_.reset();
        return st;
    }

    offlineSink_ = offline.get();
    wasapiSink_ = nullptr;
    sink_ = std::move(offline);
    initialized_ = true;
    return AudioStatus::Ok;
}

AudioStatus AudioBackendHost::UpgradeOfflineToWasapi(bool allowHeadlessFallback) {
    if (!initialized_ || !mixBus_) {
        AudioBackendHostConfig cfg{};
        cfg.allowHeadlessFallback = allowHeadlessFallback;
        return InitializeWithWasapi(cfg);
    }
    if (wasapiSink_) {
        return AudioStatus::Ok;
    }
    const uint32_t sampleRate = mixBus_->OutputSampleRate();
    auto wasapi = std::make_unique<WasapiAudioSink>(sampleRate, allowHeadlessFallback);
    AudioMixBus* busPtr = mixBus_.get();
    const AudioStatus st = wasapi->Start([busPtr](float* outStereo, uint32_t frameCount) {
        busPtr->RenderInterleavedStereo(outStereo, frameCount);
    });
    if (!Succeeded(st)) {
        return st;
    }
    if (sink_) {
        sink_->Stop();
    }
    wasapiSink_ = wasapi.get();
    offlineSink_ = nullptr;
    sink_ = std::move(wasapi);
    acpShape_.AttachMixBus(mixBus_.get(), true);
    return AudioStatus::Ok;
}

void AudioBackendHost::Shutdown() {
    if (sink_) {
        sink_->Stop();
        sink_.reset();
    }
    wasapiSink_ = nullptr;
    offlineSink_ = nullptr;

    chadXdsp_.Disconnect();
    xapu_.Disconnect();
    acpShape_.Disconnect();
    acpShape_.ReleaseShapeContexts();

    chadXdsp_.AttachMixBus(nullptr, false);
    xapu_.AttachMixBus(nullptr, false);
    acpShape_.AttachMixBus(nullptr, false);

    mixBus_.reset();
    initialized_ = false;
}

PcmStreamHandle AudioBackendHost::CreateDirectPcmStream(
    uint32_t sourceSampleRate,
    uint32_t channels,
    MixBusId bus,
    uint32_t ringCapacityFrames,
    float    gain)
{
    if (!mixBus_) {
        return kInvalidPcmStreamHandle;
    }
    VoiceParams vp{};
    vp.gain = gain;
    vp.bus = bus;
    return mixBus_->CreatePcmStream(sourceSampleRate, channels, ringCapacityFrames, vp);
}

} // namespace pc_compat::audio
