#include "pc_compat_audio/audio_decoders.h"
#include "codec_internal.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace pc_compat::audio {

namespace {

inline uint16_t ReadU16LE(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8u);
}

constexpr float kInt16ToFloat = 1.0f / 32768.0f;

} // namespace

// ---------------------------------------------------------------------------
// OpusStreamDecoder
// ---------------------------------------------------------------------------

OpusStreamDecoder::~OpusStreamDecoder() {
    Shutdown();
}

OpusStreamDecoder::OpusStreamDecoder(OpusStreamDecoder&& other) noexcept
    : handle_(other.handle_), sampleRate_(other.sampleRate_), channels_(other.channels_) {
    other.handle_ = nullptr;
    other.sampleRate_ = 0u;
    other.channels_ = 0u;
}

OpusStreamDecoder& OpusStreamDecoder::operator=(OpusStreamDecoder&& other) noexcept {
    if (this != &other) {
        Shutdown();
        handle_ = other.handle_;
        sampleRate_ = other.sampleRate_;
        channels_ = other.channels_;
        other.handle_ = nullptr;
        other.sampleRate_ = 0u;
        other.channels_ = 0u;
    }
    return *this;
}

AudioStatus OpusStreamDecoder::Initialize(uint32_t sampleRate, uint32_t channels) {
    Shutdown();
    if (channels < 1u || channels > 2u) {
        return AudioStatus::InvalidArg;
    }
    int err = 0;
    detail::OpusStreamHandle* h = detail::OpusStreamCreate(
        static_cast<int>(sampleRate), static_cast<int>(channels), &err);
    if (!h) {
        return (err == -7) ? AudioStatus::OutOfMemory : AudioStatus::InvalidArg;
    }
    handle_ = h;
    sampleRate_ = sampleRate;
    channels_ = channels;
    return AudioStatus::Ok;
}

void OpusStreamDecoder::Shutdown() noexcept {
    if (handle_) {
        detail::OpusStreamDestroy(handle_);
        handle_ = nullptr;
    }
    sampleRate_ = 0u;
    channels_ = 0u;
}

AudioStatus OpusStreamDecoder::Reset() noexcept {
    if (!handle_) {
        return AudioStatus::NotInitialized;
    }
    return (detail::OpusStreamReset(handle_) == 0) ? AudioStatus::Ok : AudioStatus::InternalError;
}

AudioStatus OpusStreamDecoder::DecodeFloat(
    const uint8_t* packetData,
    size_t         packetBytes,
    float*         outInterleavedFloat,
    uint32_t       maxOutFrames,
    uint32_t&      outFramesDecoded,
    bool           decodeFec) noexcept
{
    outFramesDecoded = 0u;
    if (!handle_) {
        return AudioStatus::NotInitialized;
    }
    if (!outInterleavedFloat || maxOutFrames == 0u) {
        return AudioStatus::InvalidArg;
    }
    if (packetBytes > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return AudioStatus::MalformedData;
    }
    if (packetData && packetBytes == 0u) {
        return AudioStatus::MalformedData;
    }

    const int n = detail::OpusStreamDecodeFloat(
        handle_,
        packetData,
        static_cast<int>(packetBytes),
        outInterleavedFloat,
        static_cast<int>(maxOutFrames),
        decodeFec ? 1 : 0);
    if (n < 0) {
        return AudioStatus::MalformedData;
    }
    outFramesDecoded = static_cast<uint32_t>(n);
    return AudioStatus::Ok;
}

AudioStatus OpusStreamDecoder::DecodeInt16(
    const uint8_t* packetData,
    size_t         packetBytes,
    int16_t*       outInterleavedInt16,
    uint32_t       maxOutFrames,
    uint32_t&      outFramesDecoded,
    bool           decodeFec) noexcept
{
    outFramesDecoded = 0u;
    if (!handle_) {
        return AudioStatus::NotInitialized;
    }
    if (!outInterleavedInt16 || maxOutFrames == 0u) {
        return AudioStatus::InvalidArg;
    }
    if (packetBytes > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return AudioStatus::MalformedData;
    }
    if (packetData && packetBytes == 0u) {
        return AudioStatus::MalformedData;
    }

    const int n = detail::OpusStreamDecodeInt16(
        handle_,
        packetData,
        static_cast<int>(packetBytes),
        outInterleavedInt16,
        static_cast<int>(maxOutFrames),
        decodeFec ? 1 : 0);
    if (n < 0) {
        return AudioStatus::MalformedData;
    }
    outFramesDecoded = static_cast<uint32_t>(n);
    return AudioStatus::Ok;
}

// ---------------------------------------------------------------------------
// Xma2StreamDecoder
// ---------------------------------------------------------------------------

Xma2StreamDecoder::~Xma2StreamDecoder() {
    Shutdown();
}

Xma2StreamDecoder::Xma2StreamDecoder(Xma2StreamDecoder&& other) noexcept
    : handle_(other.handle_), sampleRate_(other.sampleRate_), channels_(other.channels_) {
    other.handle_ = nullptr;
    other.sampleRate_ = 0u;
    other.channels_ = 0u;
}

Xma2StreamDecoder& Xma2StreamDecoder::operator=(Xma2StreamDecoder&& other) noexcept {
    if (this != &other) {
        Shutdown();
        handle_ = other.handle_;
        sampleRate_ = other.sampleRate_;
        channels_ = other.channels_;
        other.handle_ = nullptr;
        other.sampleRate_ = 0u;
        other.channels_ = 0u;
    }
    return *this;
}

AudioStatus Xma2StreamDecoder::Initialize(uint32_t sampleRate, uint32_t channels) {
    Shutdown();
    if (sampleRate == 0u || channels < 1u || channels > 2u) {
        return AudioStatus::InvalidArg;
    }
    detail::Xma2StreamHandle* h = detail::Xma2StreamCreate(static_cast<int>(sampleRate), static_cast<int>(channels));
    if (!h) {
        return AudioStatus::OutOfMemory;
    }
    handle_ = h;
    sampleRate_ = sampleRate;
    channels_ = channels;
    return AudioStatus::Ok;
}

void Xma2StreamDecoder::Shutdown() noexcept {
    if (handle_) {
        detail::Xma2StreamDestroy(handle_);
        handle_ = nullptr;
    }
    sampleRate_ = 0u;
    channels_ = 0u;
}

AudioStatus Xma2StreamDecoder::Reset() noexcept {
    if (!handle_) {
        return AudioStatus::NotInitialized;
    }
    detail::Xma2StreamReset(handle_);
    return AudioStatus::Ok;
}

AudioStatus Xma2StreamDecoder::DecodePackets(
    const uint8_t*        packetsData,
    size_t                packetCount,
    std::vector<int16_t>& outInterleavedPcm,
    DecodeResult*         outInfo)
{
    outInterleavedPcm.clear();
    if (!handle_) {
        if (outInfo) {
            *outInfo = {AudioStatus::NotInitialized, 0u, sampleRate_, channels_, "XMA2 stream decoder not initialized"};
        }
        return AudioStatus::NotInitialized;
    }
    if (!packetsData || packetCount == 0u) {
        if (outInfo) {
            *outInfo = {AudioStatus::InvalidArg, 0u, sampleRate_, channels_, "XMA2 packets pointer or count is empty"};
        }
        return AudioStatus::InvalidArg;
    }

    const bool ok = detail::Xma2StreamDecodePacketsInt16(handle_, packetsData, packetCount, outInterleavedPcm);
    if (!ok) {
        if (outInfo) {
            *outInfo = {AudioStatus::MalformedData, 0u, sampleRate_, channels_,
                        "XMA2 packet header invalid or corrupted"};
        }
        return AudioStatus::MalformedData;
    }

    const uint32_t frames = static_cast<uint32_t>(outInterleavedPcm.size() / static_cast<size_t>(channels_));
    if (outInfo) {
        *outInfo = {AudioStatus::Ok, frames, sampleRate_, channels_, ""};
    }
    return AudioStatus::Ok;
}

AudioStatus Xma2StreamDecoder::DecodeHardwareBuffer(
    const uint8_t*            bufferData,
    size_t                    bufferBytes,
    Xma2HardwareDecodeCursor& cursor,
    uint32_t                  minOutputFrames,
    std::vector<int16_t>&     outInterleavedPcm,
    DecodeResult*             outInfo)
{
    outInterleavedPcm.clear();
    if (!handle_) {
        if (outInfo) {
            *outInfo = {AudioStatus::NotInitialized, 0u, sampleRate_, channels_, "XMA2 stream decoder not initialized"};
        }
        return AudioStatus::NotInitialized;
    }
    if (!bufferData || bufferBytes < 2048u) {
        cursor.reachedEnd = true;
        if (outInfo) {
            *outInfo = {AudioStatus::InvalidArg, 0u, sampleRate_, channels_, "XMA2 hardware buffer smaller than one packet"};
        }
        return AudioStatus::InvalidArg;
    }

    detail::Xma2HwCursorInternal cur{};
    cur.bitOffset        = cursor.bitOffset;
    cur.subframeSkip     = cursor.subframeSkip;
    cur.loopCount        = cursor.loopCount;
    cur.loopStartBit     = cursor.loopStartBit;
    cur.loopEndBit       = cursor.loopEndBit;
    cur.loopSubframeSkip = cursor.loopSubframeSkip;
    cur.loopSubframeEnd  = cursor.loopSubframeEnd;
    cur.reachedEnd       = cursor.reachedEnd;

    const bool ok = detail::Xma2StreamDecodeHardwareInt16(
        handle_, bufferData, bufferBytes, cur, minOutputFrames, outInterleavedPcm);

    cursor.bitOffset    = cur.bitOffset;
    cursor.subframeSkip = cur.subframeSkip;
    cursor.loopCount    = cur.loopCount;
    cursor.reachedEnd   = cur.reachedEnd;

    if (!ok) {
        if (outInfo) {
            *outInfo = {AudioStatus::MalformedData, 0u, sampleRate_, channels_,
                        "XMA2 hardware buffer contained no valid decodable packets"};
        }
        return AudioStatus::MalformedData;
    }

    const uint32_t frames = static_cast<uint32_t>(outInterleavedPcm.size() / static_cast<size_t>(channels_));
    if (outInfo) {
        *outInfo = {AudioStatus::Ok, frames, sampleRate_, channels_, ""};
    }
    return AudioStatus::Ok;
}

bool Xma2StreamDecoder::SaveOverlapBuffer512(void* out512Bytes) const noexcept {
    return detail::Xma2StreamSaveOverlap512(handle_, out512Bytes);
}

bool Xma2StreamDecoder::RestoreOverlapBuffer512(const void* in512Bytes) noexcept {
    return detail::Xma2StreamRestoreOverlap512(handle_, in512Bytes);
}

// ---------------------------------------------------------------------------
// Codec Metadata & Stateless Decoders
// ---------------------------------------------------------------------------

const char* CodecIdToName(CodecId codecId) noexcept {
    switch (codecId) {
        case CodecId::Pcm16:      return "PCM16";
        case CodecId::FftIr:      return "FFT-IR";
        case CodecId::Xma2:       return "XMA2";
        case CodecId::Opus:       return "Opus";
        case CodecId::PcmFloat32: return "PCM-Float32";
        default:                  return "Unknown";
    }
}

bool IsCodecNativelyDecodable(CodecId codecId) noexcept {
    switch (codecId) {
        case CodecId::Pcm16:
        case CodecId::FftIr:
        case CodecId::Xma2:
        case CodecId::Opus:
        case CodecId::PcmFloat32:
            return true;
        default:
            return false;
    }
}

AudioStatus DecodePcm16ToFloat(
    const uint8_t*      data,
    size_t              dataBytes,
    uint32_t            channels,
    uint32_t            declaredFrames,
    std::vector<float>& outFloat,
    DecodeResult*       outInfo)
{
    outFloat.clear();
    if (!data || dataBytes < 2u || channels == 0u || channels > kMaxMixChannels) {
        if (outInfo) {
            *outInfo = {AudioStatus::MalformedData, 0u, 0u, channels, "Invalid PCM16 buffer or channel count"};
        }
        return AudioStatus::MalformedData;
    }

    const size_t bytesPerFrame = static_cast<size_t>(channels) * sizeof(int16_t);
    size_t frames = dataBytes / bytesPerFrame;
    if (declaredFrames > 0u) {
        frames = std::min<size_t>(frames, declaredFrames);
    }
    if (frames == 0u) {
        if (outInfo) {
            *outInfo = {AudioStatus::MalformedData, 0u, 0u, channels, "PCM16 buffer shorter than one frame"};
        }
        return AudioStatus::MalformedData;
    }

    const size_t totalSamples = frames * static_cast<size_t>(channels);
    outFloat.resize(totalSamples);
    for (size_t i = 0; i < totalSamples; ++i) {
        int16_t s = 0;
        std::memcpy(&s, data + i * sizeof(int16_t), sizeof(int16_t));
        outFloat[i] = static_cast<float>(s) * kInt16ToFloat;
    }

    if (outInfo) {
        *outInfo = {AudioStatus::Ok, static_cast<uint32_t>(frames), kDefaultSampleRate, channels, ""};
    }
    return AudioStatus::Ok;
}

AudioStatus DecodeXma2ToInt16(
    const uint8_t*        data,
    size_t                dataBytes,
    uint32_t              sampleRate,
    uint32_t              channels,
    uint32_t              declaredFrames,
    std::vector<int16_t>& outPcm,
    DecodeResult*         outInfo)
{
    outPcm.clear();
    if (!data || dataBytes < 2048u || channels < 1u || channels > 2u || sampleRate == 0u) {
        if (outInfo) {
            *outInfo = {AudioStatus::MalformedData, 0u, sampleRate, channels,
                        "XMA2 payload requires >= 2048 bytes, valid sampleRate, and 1..2 channels"};
        }
        return AudioStatus::MalformedData;
    }

    const bool ok = detail::DecodeXma2StreamInt16(
        data, dataBytes, static_cast<int>(sampleRate), static_cast<int>(channels), declaredFrames, outPcm);
    if (!ok || outPcm.empty()) {
        if (outInfo) {
            *outInfo = {AudioStatus::MalformedData, 0u, sampleRate, channels,
                        "XMA2 packet contained no valid decodable WMA Pro MDCT frames"};
        }
        return AudioStatus::MalformedData;
    }

    if (outInfo) {
        *outInfo = {
            AudioStatus::Ok,
            static_cast<uint32_t>(outPcm.size() / static_cast<size_t>(channels)),
            sampleRate,
            channels,
            ""};
    }
    return AudioStatus::Ok;
}

AudioStatus DecodeXma2ToFloat(
    const uint8_t*      data,
    size_t              dataBytes,
    uint32_t            sampleRate,
    uint32_t            channels,
    uint32_t            declaredFrames,
    std::vector<float>& outFloat,
    DecodeResult*       outInfo)
{
    outFloat.clear();
    std::vector<int16_t> pcm;
    const AudioStatus st = DecodeXma2ToInt16(data, dataBytes, sampleRate, channels, declaredFrames, pcm, outInfo);
    if (!Succeeded(st)) {
        return st;
    }
    outFloat.resize(pcm.size());
    for (size_t i = 0; i < pcm.size(); ++i) {
        outFloat[i] = static_cast<float>(pcm[i]) * kInt16ToFloat;
    }
    return AudioStatus::Ok;
}

bool InspectOpusPacket(
    const uint8_t*  packetData,
    size_t          packetBytes,
    uint32_t        sampleRate,
    OpusPacketInfo& outInfo) noexcept
{
    outInfo = {};
    if (!packetData || packetBytes == 0u || packetBytes > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return false;
    }
    int ch = 0;
    int frames = 0;
    int spf = 0;
    if (!detail::OpusInspectPacket(packetData, static_cast<int>(packetBytes), static_cast<int>(sampleRate), ch, frames, spf)) {
        return false;
    }
    outInfo.valid = true;
    outInfo.channels = static_cast<uint32_t>(ch);
    outInfo.frameCount = static_cast<uint32_t>(frames);
    outInfo.samplesPerFrame = static_cast<uint32_t>(spf);
    outInfo.totalSamples = outInfo.frameCount * outInfo.samplesPerFrame;
    return true;
}

AudioStatus DecodeOpusPagesToFloat(
    const std::vector<const uint8_t*>& pages,
    const std::vector<size_t>&         pageSizes,
    uint32_t                           channels,
    uint32_t                           declaredFrames,
    bool                               trimPreSkip,
    std::vector<float>&                outFloat,
    uint32_t                           maxOutputFrames,
    DecodeResult*                      outInfo)
{
    outFloat.clear();
    if (pages.empty() || pages.size() != pageSizes.size() || channels < 1u || channels > 2u) {
        if (outInfo) {
            *outInfo = {AudioStatus::InvalidArg, 0u, kDefaultSampleRate, channels, "Invalid Opus pages arguments"};
        }
        return AudioStatus::InvalidArg;
    }

    OpusStreamDecoder dec;
    const AudioStatus initSt = dec.Initialize(kDefaultSampleRate, channels);
    if (!Succeeded(initSt)) {
        if (outInfo) {
            *outInfo = {initSt, 0u, kDefaultSampleRate, channels, "Failed to initialize Opus decoder"};
        }
        return initSt;
    }

    std::vector<float> raw;
    if (maxOutputFrames > 0u) {
        raw.reserve((static_cast<size_t>(maxOutputFrames) + 2048u) * static_cast<size_t>(channels));
    } else if (declaredFrames > 0u && declaredFrames < (128u * 1024u * 1024u)) {
        raw.reserve((static_cast<size_t>(declaredFrames) + 2048u) * static_cast<size_t>(channels));
    }

    std::vector<float> frameBuf(5760u * static_cast<size_t>(channels));
    const size_t rawFrameCap = (maxOutputFrames > 0u)
        ? (static_cast<size_t>(maxOutputFrames) + 312u)
        : std::numeric_limits<size_t>::max();

    for (size_t pi = 0; pi < pages.size(); ++pi) {
        const uint8_t* page = pages[pi];
        const size_t pageLen = pageSizes[pi];
        if (!page || pageLen < 2u) {
            continue;
        }
        size_t pos = 0u;
        while (pos + 2u <= pageLen) {
            const uint16_t packetLen = ReadU16LE(page + pos);
            if (packetLen == 0u || pos + 2u + static_cast<size_t>(packetLen) > pageLen) {
                break;
            }
            uint32_t decoded = 0u;
            if (Succeeded(dec.DecodeFloat(page + pos + 2u, packetLen, frameBuf.data(), 5760u, decoded)) && decoded > 0u) {
                const size_t sampleCount = static_cast<size_t>(decoded) * static_cast<size_t>(channels);
                raw.insert(raw.end(), frameBuf.begin(), frameBuf.begin() + static_cast<ptrdiff_t>(sampleCount));
            }
            pos += 2u + static_cast<size_t>(packetLen);
            if ((raw.size() / static_cast<size_t>(channels)) >= rawFrameCap) {
                break;
            }
        }
        if ((raw.size() / static_cast<size_t>(channels)) >= rawFrameCap) {
            break;
        }
    }

    if (raw.empty()) {
        if (outInfo) {
            *outInfo = {AudioStatus::MalformedData, 0u, kDefaultSampleRate, channels,
                        "Opus pages produced zero valid decoded frames"};
        }
        return AudioStatus::MalformedData;
    }

    size_t skipFrames = 0u;
    const size_t totalFrames = raw.size() / static_cast<size_t>(channels);
    const size_t targetFrames = (declaredFrames > 0u)
        ? ((maxOutputFrames > 0u) ? std::min<size_t>(declaredFrames, maxOutputFrames) : static_cast<size_t>(declaredFrames))
        : static_cast<size_t>(maxOutputFrames);
    if (trimPreSkip && totalFrames > 312u &&
        ((targetFrames > 0u && totalFrames >= targetFrames + 312u) ||
         (targetFrames == 0u && totalFrames > 960u))) {
        skipFrames = 312u;
    }

    size_t outFrames = totalFrames - skipFrames;
    if (declaredFrames > 0u && outFrames > declaredFrames) {
        outFrames = declaredFrames;
    }
    if (maxOutputFrames > 0u && outFrames > maxOutputFrames) {
        outFrames = maxOutputFrames;
    }

    const size_t startIdx = skipFrames * static_cast<size_t>(channels);
    const size_t count = outFrames * static_cast<size_t>(channels);
    outFloat.assign(
        raw.begin() + static_cast<ptrdiff_t>(startIdx),
        raw.begin() + static_cast<ptrdiff_t>(startIdx + count));

    if (outInfo) {
        *outInfo = {AudioStatus::Ok, static_cast<uint32_t>(outFrames), kDefaultSampleRate, channels, ""};
    }
    return AudioStatus::Ok;
}

AudioStatus DecodeUnifiedToFloat(
    CodecId             codecId,
    const uint8_t*      data,
    size_t              dataBytes,
    uint32_t            sampleRate,
    uint32_t            channels,
    uint32_t            declaredFrames,
    std::vector<float>& outFloat,
    DecodeResult*       outInfo)
{
    outFloat.clear();
    switch (codecId) {
        case CodecId::Pcm16: {
            const AudioStatus st = DecodePcm16ToFloat(data, dataBytes, channels, declaredFrames, outFloat, outInfo);
            if (Succeeded(st) && outInfo && sampleRate > 0u) {
                outInfo->sampleRate = sampleRate;
            }
            return st;
        }
        case CodecId::PcmFloat32: {
            if (!data || dataBytes < sizeof(float) || channels == 0u || channels > kMaxMixChannels) {
                if (outInfo) {
                    *outInfo = {AudioStatus::MalformedData, 0u, sampleRate, channels, "Invalid float32 PCM buffer"};
                }
                return AudioStatus::MalformedData;
            }
            const size_t bytesPerFrame = static_cast<size_t>(channels) * sizeof(float);
            size_t frames = dataBytes / bytesPerFrame;
            if (declaredFrames > 0u) {
                frames = std::min<size_t>(frames, declaredFrames);
            }
            if (frames == 0u) {
                if (outInfo) {
                    *outInfo = {AudioStatus::MalformedData, 0u, sampleRate, channels, "Float32 PCM shorter than one frame"};
                }
                return AudioStatus::MalformedData;
            }
            outFloat.resize(frames * static_cast<size_t>(channels));
            std::memcpy(outFloat.data(), data, outFloat.size() * sizeof(float));
            if (outInfo) {
                *outInfo = {AudioStatus::Ok, static_cast<uint32_t>(frames),
                            sampleRate ? sampleRate : kDefaultSampleRate, channels, ""};
            }
            return AudioStatus::Ok;
        }
        case CodecId::FftIr:
            return DecodeFftIrToFloat(data, dataBytes, declaredFrames, outFloat, outInfo);
        case CodecId::Xma2:
            return DecodeXma2ToFloat(data, dataBytes, sampleRate ? sampleRate : 32000u, channels, declaredFrames, outFloat, outInfo);
        case CodecId::Opus: {
            if (!data || dataBytes == 0u || channels < 1u || channels > 2u) {
                if (outInfo) {
                    *outInfo = {AudioStatus::MalformedData, 0u, kDefaultSampleRate, channels, "Invalid Opus input buffer"};
                }
                return AudioStatus::MalformedData;
            }
            // Support both single raw RFC 6716 packets and 2048-byte ADAT length-prefixed pages.
            OpusPacketInfo pktInfo{};
            if (dataBytes < 2048u && InspectOpusPacket(data, dataBytes, kDefaultSampleRate, pktInfo)) {
                OpusStreamDecoder dec;
                const AudioStatus initSt = dec.Initialize(kDefaultSampleRate, channels);
                if (!Succeeded(initSt)) {
                    return initSt;
                }
                std::vector<float> tmp(5760u * static_cast<size_t>(channels));
                uint32_t decoded = 0u;
                const AudioStatus dst = dec.DecodeFloat(data, dataBytes, tmp.data(), 5760u, decoded);
                if (!Succeeded(dst) || decoded == 0u) {
                    if (outInfo) {
                        *outInfo = {AudioStatus::MalformedData, 0u, kDefaultSampleRate, channels, "Single Opus packet decode failed"};
                    }
                    return AudioStatus::MalformedData;
                }
                outFloat.assign(tmp.begin(), tmp.begin() + static_cast<ptrdiff_t>(static_cast<size_t>(decoded) * channels));
                if (outInfo) {
                    *outInfo = {AudioStatus::Ok, decoded, kDefaultSampleRate, channels, ""};
                }
                return AudioStatus::Ok;
            }

            std::vector<const uint8_t*> pages;
            std::vector<size_t> pageSizes;
            for (size_t off = 0u; off < dataBytes; off += 2048u) {
                pages.push_back(data + off);
                pageSizes.push_back(std::min<size_t>(2048u, dataBytes - off));
            }
            return DecodeOpusPagesToFloat(pages, pageSizes, channels, declaredFrames, true, outFloat, 0u, outInfo);
        }
        default:
            if (outInfo) {
                *outInfo = {AudioStatus::UnsupportedCodec, 0u, sampleRate, channels,
                            std::string("Unsupported audio codec ID: ") + std::to_string(static_cast<unsigned>(codecId))};
            }
            return AudioStatus::UnsupportedCodec;
    }
}

AudioStatus EncodeTestOpusCelt20msPacket(
    const float*          interleavedFloat960,
    uint32_t              channels,
    std::vector<uint8_t>& outPacket)
{
    outPacket.clear();
    if (!interleavedFloat960 || (channels != 1u && channels != 2u)) {
        return AudioStatus::InvalidArg;
    }
    std::vector<uint8_t> buf(256u, 0u);
    const int n = detail::OpusEncodeCeltTestPacketFloat(
        interleavedFloat960,
        static_cast<int>(channels),
        buf.data(),
        static_cast<int>(buf.size()));
    if (n <= 1) {
        return AudioStatus::InternalError;
    }
    outPacket.assign(buf.begin(), buf.begin() + n);
    return AudioStatus::Ok;
}

} // namespace pc_compat::audio
