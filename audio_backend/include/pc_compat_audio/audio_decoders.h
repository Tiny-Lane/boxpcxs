#pragma once

#include "audio_types.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pc_compat::audio {

namespace detail {
struct OpusStreamHandle;
struct Xma2StreamHandle;
} // namespace detail

struct DecodeResult {
    AudioStatus status        = AudioStatus::Ok;
    uint32_t    framesDecoded = 0u;
    uint32_t    sampleRate    = 0u;
    uint32_t    channels      = 0u;
    std::string diagnostic;
};

struct OpusPacketInfo {
    bool     valid           = false;
    uint32_t channels        = 0u;
    uint32_t frameCount      = 0u;
    uint32_t samplesPerFrame = 0u;
    uint32_t totalSamples    = 0u;
};

// Stateful RFC 6716 Opus stream decoder.
// Supports 8/12/16/24/48 kHz mono and stereo, full CELT + SILK + Hybrid, zero external DLLs.
class OpusStreamDecoder {
public:
    OpusStreamDecoder() = default;
    ~OpusStreamDecoder();

    OpusStreamDecoder(const OpusStreamDecoder&) = delete;
    OpusStreamDecoder& operator=(const OpusStreamDecoder&) = delete;
    OpusStreamDecoder(OpusStreamDecoder&& other) noexcept;
    OpusStreamDecoder& operator=(OpusStreamDecoder&& other) noexcept;

    AudioStatus Initialize(uint32_t sampleRate = kDefaultSampleRate, uint32_t channels = 2u);
    void Shutdown() noexcept;
    AudioStatus Reset() noexcept;

    bool IsInitialized() const noexcept { return handle_ != nullptr; }
    uint32_t SampleRate() const noexcept { return sampleRate_; }
    uint32_t Channels() const noexcept { return channels_; }

    AudioStatus DecodeFloat(
        const uint8_t* packetData,
        size_t         packetBytes,
        float*         outInterleavedFloat,
        uint32_t       maxOutFrames,
        uint32_t&      outFramesDecoded,
        bool           decodeFec = false) noexcept;

    AudioStatus DecodeInt16(
        const uint8_t* packetData,
        size_t         packetBytes,
        int16_t*       outInterleavedInt16,
        uint32_t       maxOutFrames,
        uint32_t&      outFramesDecoded,
        bool           decodeFec = false) noexcept;

private:
    detail::OpusStreamHandle* handle_     = nullptr;
    uint32_t                  sampleRate_ = 0u;
    uint32_t                  channels_   = 0u;
};

const char* CodecIdToName(CodecId codecId) noexcept;
bool IsCodecNativelyDecodable(CodecId codecId) noexcept;

// Codec 0: Raw signed 16-bit little-endian PCM -> interleaved float32 [-1, 1].
AudioStatus DecodePcm16ToFloat(
    const uint8_t*      data,
    size_t              dataBytes,
    uint32_t            channels,
    uint32_t            declaredFrames,
    std::vector<float>& outFloat,
    DecodeResult*       outInfo = nullptr);

// Codec 2: Partitioned 2048-point Real-FFT Convolution Reverb Impulse Response (FFT-IR).
void InverseFft2048RealHalfSpec(const float* halfSpec2048, float* outTime2048) noexcept;
void ForwardFft2048RealHalfSpec(const float* time2048, float* outHalfSpec2048) noexcept;

AudioStatus DecodeFftIrToFloat(
    const uint8_t*      data,
    size_t              dataBytes,
    uint32_t            validSampleCount,
    std::vector<float>& outFloat,
    DecodeResult*       outInfo = nullptr,
    bool                normalize = true);

AudioStatus DecodeFftIrToInt16(
    const uint8_t*        data,
    size_t                dataBytes,
    uint32_t              validSampleCount,
    std::vector<int16_t>& outPcm,
    DecodeResult*         outInfo = nullptr);

// Codec 5: Xbox Media Audio 2 (XMA2, 2048-byte packets, 512-sample WMA Pro MDCT frames).
struct Xma2HardwareDecodeCursor {
    uint32_t bitOffset        = 0u;    // Bit offset in current buffer (0 = packet 0 firstOff; >=32 = exact bit offset)
    uint32_t subframeSkip     = 0u;    // Pending 128-sample subframes to discard before emitting
    uint32_t loopCount        = 0u;    // 0 = no loop, 1..254 = finite loops remaining, 255 = infinite loop
    uint32_t loopStartBit     = 0u;    // Bit offset where loop restarts (w[3] & 0x03FFFFFF)
    uint32_t loopEndBit       = 0u;    // Bit offset of last frame before loop wrap (w[4] & 0x03FFFFFF)
    uint32_t loopSubframeSkip = 0u;    // Subframes to skip at loopStartBit ((w[1] >> 17) & 7)
    uint32_t loopSubframeEnd  = 3u;    // Subframes - 1 to keep at loopEndBit ((w[1] >> 12) & 3)
    bool     reachedEnd       = false; // True when current buffer is exhausted and no loop remains
};

class Xma2StreamDecoder {
public:
    Xma2StreamDecoder() = default;
    ~Xma2StreamDecoder();

    Xma2StreamDecoder(const Xma2StreamDecoder&) = delete;
    Xma2StreamDecoder& operator=(const Xma2StreamDecoder&) = delete;
    Xma2StreamDecoder(Xma2StreamDecoder&& other) noexcept;
    Xma2StreamDecoder& operator=(Xma2StreamDecoder&& other) noexcept;

    AudioStatus Initialize(uint32_t sampleRate, uint32_t channels);
    void Shutdown() noexcept;
    AudioStatus Reset() noexcept;

    bool IsInitialized() const noexcept { return handle_ != nullptr; }
    uint32_t SampleRate() const noexcept { return sampleRate_; }
    uint32_t Channels() const noexcept { return channels_; }

    // Incrementally decodes `packetCount` 2048-byte XMA2 packets while preserving
    // MDCT overlap-add state, scale factors, and cross-packet bit buffer across calls.
    AudioStatus DecodePackets(
        const uint8_t*        packetsData,
        size_t                packetCount,
        std::vector<int16_t>& outInterleavedPcm,
        DecodeResult*         outInfo = nullptr);

    // Decodes incrementally from a Scarlett hardware XMA2 input buffer honoring
    // InputBufferReadOffset (bit offset), PacketSkipCount (pkt[3]), continuation packets
    // (firstOff == 0x7FFF), SubframeSkipCount, and hardware LoopStart/LoopEnd/LoopCount.
    AudioStatus DecodeHardwareBuffer(
        const uint8_t*            bufferData,
        size_t                    bufferBytes,
        Xma2HardwareDecodeCursor& cursor,
        uint32_t                  minOutputFrames,
        std::vector<int16_t>&     outInterleavedPcm,
        DecodeResult*             outInfo = nullptr);

    // Saves/restores the 512-byte hardware OverlapAddBuffer (w[8]) for seamless voice handoffs.
    bool SaveOverlapBuffer512(void* out512Bytes) const noexcept;
    bool RestoreOverlapBuffer512(const void* in512Bytes) noexcept;

private:
    detail::Xma2StreamHandle* handle_     = nullptr;
    uint32_t                  sampleRate_ = 0u;
    uint32_t                  channels_   = 0u;
};

AudioStatus DecodeXma2ToInt16(
    const uint8_t*        data,
    size_t                dataBytes,
    uint32_t              sampleRate,
    uint32_t              channels,
    uint32_t              declaredFrames,
    std::vector<int16_t>& outPcm,
    DecodeResult*         outInfo = nullptr);

AudioStatus DecodeXma2ToFloat(
    const uint8_t*      data,
    size_t              dataBytes,
    uint32_t            sampleRate,
    uint32_t            channels,
    uint32_t            declaredFrames,
    std::vector<float>& outFloat,
    DecodeResult*       outInfo = nullptr);

// Codec 11: Opus RFC 6716 packet inspection & ADAT 2048-byte length-prefixed page decoding.
bool InspectOpusPacket(
    const uint8_t*  packetData,
    size_t          packetBytes,
    uint32_t        sampleRate,
    OpusPacketInfo& outInfo) noexcept;

AudioStatus DecodeOpusPagesToFloat(
    const std::vector<const uint8_t*>& pages,
    const std::vector<size_t>&         pageSizes,
    uint32_t                           channels,
    uint32_t                           declaredFrames,
    bool                               trimPreSkip,
    std::vector<float>&                outFloat,
    uint32_t                           maxOutputFrames = 0u,
    DecodeResult*                      outInfo = nullptr);

// Unified multi-codec entry point. Gracefully returns AudioStatus::UnsupportedCodec or
// AudioStatus::MalformedData without crashing when encountering unknown or corrupt payloads.
AudioStatus DecodeUnifiedToFloat(
    CodecId             codecId,
    const uint8_t*      data,
    size_t              dataBytes,
    uint32_t            sampleRate,
    uint32_t            channels,
    uint32_t            declaredFrames,
    std::vector<float>& outFloat,
    DecodeResult*       outInfo = nullptr);

// Deterministic RFC 6716 Fullband CELT 20 ms (960-sample @ 48 kHz) encoder helper for offline tests.
AudioStatus EncodeTestOpusCelt20msPacket(
    const float*          interleavedFloat960,
    uint32_t              channels,
    std::vector<uint8_t>& outPacket);

} // namespace pc_compat::audio
