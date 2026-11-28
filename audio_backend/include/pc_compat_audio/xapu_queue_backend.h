#pragma once

#include "audio_decoders.h"
#include "audio_mixer.h"
#include "audio_types.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace pc_compat::audio {

struct XApuBackendStats {
    uint64_t commandsEnqueued   = 0u;
    uint64_t resultsDequeued    = 0u;
    uint64_t packetsDecodedOk   = 0u;
    uint64_t packetsFailed      = 0u;
    uint64_t totalDecodedFrames = 0u;
    uint32_t activeVoices       = 0u;
    uint32_t pendingResults     = 0u;
};

class XApuQueueBackend {
public:
    XApuQueueBackend() = default;
    ~XApuQueueBackend();

    XApuQueueBackend(const XApuQueueBackend&) = delete;
    XApuQueueBackend& operator=(const XApuQueueBackend&) = delete;

    void AttachMixBus(AudioMixBus* mixBus, bool tapDecodedAudioToBus = false) noexcept;

    AudioStatus Connect(const XApuConnectConfig* config, XApuSharedMemory* outSharedMemory);
    AudioStatus Disconnect();
    bool        IsConnected() const noexcept;

    XApuSharedMemory GetSharedMemory() const noexcept;

    AudioStatus EnqueueCommand(const void* command, size_t commandBytes, uint32_t flags = 0u);
    AudioStatus OpenStream(uint32_t voiceIndex, uint32_t channels, uint32_t flags = 0u);
    AudioStatus CloseStream(uint32_t voiceIndex, uint32_t flags = 0u);
    AudioStatus DecodePacket(const XApuDecodeCommand& cmd, uint32_t flags = 0u);
    AudioStatus ResetStream(uint32_t voiceIndex, uint32_t flags = 0u);

    uint32_t    GetResultCount(uint32_t flags = 0u) const;
    AudioStatus DequeueResult(XApuResult& outResult);

    XApuBackendStats GetStats() const;

private:
    struct VoiceSlot {
        bool              open             = false;
        uint32_t          channels         = 2u;
        OpusStreamDecoder decoder;
        PcmStreamHandle   busStream        = kInvalidPcmStreamHandle;
        uint64_t          decodedFrames    = 0u;
        uint64_t          totalInputBytes  = 0u;
        uint64_t          totalOutputBytes = 0u;
    };

    void PushResultLocked(const XApuResult& result);

    mutable std::mutex mutex_;
    bool               connected_         = false;
    XApuConnectConfig  config_{};
    void*              sharedBuffer_      = nullptr;
    size_t             sharedBufferBytes_ = 0u;

    std::vector<XApuResult> resultRing_;
    size_t                  ringHead_  = 0u;
    size_t                  ringCount_ = 0u;

    std::unordered_map<uint32_t, std::unique_ptr<VoiceSlot>> voices_;

    AudioMixBus* mixBus_        = nullptr;
    bool         tapAudioToBus_ = false;

    uint64_t commandsEnqueued_   = 0u;
    uint64_t resultsDequeued_    = 0u;
    uint64_t packetsDecodedOk_   = 0u;
    uint64_t packetsFailed_      = 0u;
    uint64_t totalDecodedFrames_ = 0u;
};

} // namespace pc_compat::audio
