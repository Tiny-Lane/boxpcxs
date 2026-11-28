#pragma once

#include "acp_shape_backend.h"
#include "audio_decoders.h"
#include "audio_mixer.h"
#include "audio_ring_buffer.h"
#include "audio_sink.h"
#include "audio_shared_host.h"
#include "audio_types.h"
#include "chad_xdsp_backend.h"
#include "xapu_queue_backend.h"

#include <memory>

namespace pc_compat::audio {

struct AudioBackendHostConfig {
    uint32_t outputSampleRate      = kDefaultSampleRate;
    bool     allowHeadlessFallback = true;
    bool     tapAcpShapeToMixBus   = true;
    bool     tapXApuToMixBus       = false;
    bool     tapChadXdspToMixBus   = false;
};

class AudioBackendHost {
public:
    AudioBackendHost();
    ~AudioBackendHost();

    AudioBackendHost(const AudioBackendHost&) = delete;
    AudioBackendHost& operator=(const AudioBackendHost&) = delete;

    AudioStatus InitializeWithWasapi(const AudioBackendHostConfig& config = {});
    AudioStatus InitializeOffline(const AudioBackendHostConfig& config = {});
    AudioStatus UpgradeOfflineToWasapi(bool allowHeadlessFallback = true);
    void        Shutdown();

    bool IsInitialized() const noexcept { return initialized_; }

    AudioMixBus&       MixBus() noexcept { return *mixBus_; }
    const AudioMixBus& MixBus() const noexcept { return *mixBus_; }

    AcpShapeBackend&       AcpShape() noexcept { return acpShape_; }
    const AcpShapeBackend& AcpShape() const noexcept { return acpShape_; }

    XApuQueueBackend&       XApu() noexcept { return xapu_; }
    const XApuQueueBackend& XApu() const noexcept { return xapu_; }

    ChadXdspBackend&       ChadXdsp() noexcept { return chadXdsp_; }
    const ChadXdspBackend& ChadXdsp() const noexcept { return chadXdsp_; }

    IAudioSink*         ActiveSink() noexcept { return sink_.get(); }
    WasapiAudioSink*    WasapiSink() noexcept { return wasapiSink_; }
    OfflineCaptureSink* OfflineSink() noexcept { return offlineSink_; }

    PcmStreamHandle CreateDirectPcmStream(
        uint32_t sourceSampleRate,
        uint32_t channels,
        MixBusId bus = MixBusId::BinkVideo,
        uint32_t ringCapacityFrames = 48000u,
        float    gain = 1.0f);

private:
    void AttachSubsystems(const AudioBackendHostConfig& config);

    bool                         initialized_ = false;
    std::unique_ptr<AudioMixBus> mixBus_;
    AcpShapeBackend              acpShape_;
    XApuQueueBackend             xapu_;
    ChadXdspBackend              chadXdsp_;
    std::unique_ptr<IAudioSink>  sink_;
    WasapiAudioSink*             wasapiSink_  = nullptr;
    OfflineCaptureSink*          offlineSink_ = nullptr;
};

} // namespace pc_compat::audio
