#pragma once

#include <cstddef>
#include <cstdint>

namespace pc_compat::audio {

inline constexpr uint32_t kDefaultSampleRate        = 48000u;
inline constexpr uint32_t kDefaultOutputChannels    = 2u;
inline constexpr uint32_t kMaxMixChannels           = 8u;
inline constexpr uint32_t kDefaultMixBlockFrames    = 256u;

// Audio container codec IDs plus internal float32 PCM helper tag.
enum class CodecId : uint8_t {
    Pcm16      = 0u,
    FftIr      = 2u,
    Xma2       = 5u,
    Opus       = 11u,
    PcmFloat32 = 100u,
    Unknown    = 255u,
};

enum class MixBusId : uint8_t {
    Master    = 0u,
    Sfx       = 1u,
    Voice     = 2u,
    Music     = 3u,
    BinkVideo = 4u,
    Xdsp      = 5u,
    Count     = 6u,
};

enum class AudioStatus : int32_t {
    Ok                = 0,
    InvalidArg        = -1,
    OutOfMemory       = -2,
    NotInitialized    = -3,
    NotReady          = -4,
    NotFound          = -5,
    LimitReached      = -6,
    Pending           = -7,
    UnsupportedCodec  = -8,
    MalformedData     = -9,
    DeviceUnavailable = -10,
    InternalError     = -11,
};

inline constexpr bool Succeeded(AudioStatus status) noexcept {
    return status == AudioStatus::Ok;
}

// ---------------------------------------------------------------------------
// CHAD / XDSP ABI-aligned definitions (matches chad/chad_abi.h)
// ---------------------------------------------------------------------------

inline constexpr uint32_t kXDspMaxStreamLimit       = 4096u;
inline constexpr uint32_t kXDspDefaultMaxStreams    = 30u;
inline constexpr uint32_t kXDspDefaultMemBytes      = 393216u;
inline constexpr uint32_t kXDspDefaultBlockSamples  = 1024u;
inline constexpr uint32_t kXDspCommandRingCapacity  = 256u;

#pragma pack(push, 1)
struct XDspActivateConfig {
    uint32_t    streamType = 1u;                       // +0x00
    uint32_t    mode       = 0u;                       // +0x04
    uint32_t    blockSize  = kXDspDefaultBlockSamples; // +0x08
    uint32_t    channels   = 1u;                       // +0x0C
    uint32_t    irSamples  = 0u;                       // +0x10
    const void* irDataPtr  = nullptr;                  // +0x14
};
#pragma pack(pop)
static_assert(sizeof(XDspActivateConfig) == 28u);
static_assert(offsetof(XDspActivateConfig, irDataPtr) == 0x14u);

struct XDspStreamStatus {
    uint32_t state              = 0u; // +0x00: 1 = active, 0 = inactive
    uint32_t completedCommandId = 0u; // +0x04
    uint32_t reserved           = 0u; // +0x08
    uint32_t errorCode          = 0u; // +0x0C: 0 = no error
};
static_assert(sizeof(XDspStreamStatus) == 16u);
static_assert(offsetof(XDspStreamStatus, completedCommandId) == 0x04u);
static_assert(offsetof(XDspStreamStatus, errorCode) == 0x0Cu);

struct XDspSubmitCommandDesc {
    float       param0       = 1.0f;    // +0x00
    float       param1       = 0.0f;    // +0x04
    const void* inputBuffer  = nullptr; // +0x08
    void*       outputBuffer = nullptr; // +0x10
    uint64_t    flags        = 0u;      // +0x18
};
static_assert(sizeof(XDspSubmitCommandDesc) == 32u);
static_assert(offsetof(XDspSubmitCommandDesc, inputBuffer) == 0x08u);
static_assert(offsetof(XDspSubmitCommandDesc, outputBuffer) == 0x10u);

} // namespace pc_compat::audio
