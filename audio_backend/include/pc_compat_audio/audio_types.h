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
// AcpHal / APU / SHAPE ABI-aligned definitions (matches acphal/acphal_abi.h)
// ---------------------------------------------------------------------------

using ApuAddress = uint32_t;
using AcpCommandId = uint32_t;

inline constexpr ApuAddress kApuInvalidAddress      = 0x00000000u;
inline constexpr ApuAddress kApuAddressBaseDefault  = 0x10000000u;
inline constexpr ApuAddress kApuAddressMaxLimit     = 0xF0000000u;

inline constexpr uint32_t kApuAllocCached           = 0x00000000u;
inline constexpr uint32_t kApuAllocNonCached        = 0x00000001u;
inline constexpr uint32_t kApuMinAlignment          = 4u;
inline constexpr uint32_t kApuCacheLineAlignment    = 64u;
inline constexpr uint32_t kApuXmaBufferAlignment    = 2048u;
inline constexpr uint32_t kApuPageSize              = 4096u;
inline constexpr uint32_t kAcpMaxShapeContextsType  = 4096u;
inline constexpr uint32_t kAcpMaxQueueLength        = 4096u;

enum class AcpShapeContextType : uint32_t {
    Src  = 0u,
    Eq   = 1u,
    Filt = 2u,
    Dma  = 3u,
    Pcm  = 4u,
    Xma  = 5u,
};

struct alignas(64) ShapeSrcContext {
    uint32_t   inputSampleRate;
    uint32_t   outputSampleRate;
    uint32_t   channelCount;
    uint32_t   phaseStep;
    uint32_t   phaseAccumulator;
    ApuAddress apuInputBuffer;
    ApuAddress apuOutputBuffer;
    uint32_t   inputBufferBytes;
    uint32_t   outputBufferBytes;
    uint32_t   flags;
    uint32_t   status;
    uint32_t   reserved[5];
};
static_assert(sizeof(ShapeSrcContext) == 64u, "ShapeSrcContext must match 64-byte SHAPE_SRC_CONTEXT");

struct alignas(64) ShapeEqContext {
    uint32_t   bandEnableMask;
    uint32_t   channelCount;
    float      lowGainDb;
    float      midGainDb;
    float      highGainDb;
    float      lowFreqHz;
    float      highFreqHz;
    float      compressorThresholdDb;
    float      compressorRatio;
    ApuAddress apuStateBuffer;
    uint32_t   flags;
    uint32_t   status;
    uint32_t   reserved[4];
};
static_assert(sizeof(ShapeEqContext) == 64u, "ShapeEqContext must match 64-byte SHAPE_EQ_CONTEXT");

struct alignas(64) ShapeFiltContext {
    uint32_t filterType;
    uint32_t channelCount;
    float    b0;
    float    b1;
    float    b2;
    float    a1;
    float    a2;
    float    z1;
    float    z2;
    uint32_t flags;
    uint32_t status;
    uint32_t reserved[5];
};
static_assert(sizeof(ShapeFiltContext) == 64u, "ShapeFiltContext must match 64-byte SHAPE_FILT_CONTEXT");

struct alignas(64) ShapeDmaContext {
    ApuAddress apuSourceAddress;
    ApuAddress apuDestAddress;
    uint32_t   transferSizeInBytes;
    uint32_t   bytesTransferred;
    uint32_t   channelCount;
    uint32_t   format;
    uint32_t   flags;
    uint32_t   status;
    uint32_t   reserved[8];
};
static_assert(sizeof(ShapeDmaContext) == 64u, "ShapeDmaContext must match 64-byte SHAPE_DMA_CONTEXT");

// sampleFormat: 0 = PCM16 signed LE, 1 = IEEE Float32
struct alignas(64) ShapePcmContext {
    ApuAddress apuInputBuffer;
    ApuAddress apuOutputBuffer;
    uint32_t   inputBufferBytes;
    uint32_t   outputBufferBytes;
    uint32_t   sampleFormat;
    uint32_t   channelCount;
    uint32_t   readOffsetBytes;
    uint32_t   writeOffsetBytes;
    uint32_t   loopStartSample;
    uint32_t   loopEndSample;
    uint32_t   loopCount;
    uint32_t   flags;
    uint32_t   status;
    uint32_t   reserved[3];
};
static_assert(sizeof(ShapePcmContext) == 64u, "ShapePcmContext must match 64-byte SHAPE_PCM_CONTEXT");

// sampleRateAndChannels encoding helper:
//   low 24 bits = sampleRate Hz (0 defaults to 48000)
//   bits [24..27] = channelCount (0 defaults to 1)
// validFlags: bit0 = inputBuffer0 valid, bit1 = inputBuffer1 valid
struct alignas(64) ShapeXmaContext {
    ApuAddress apuInputBuffer0;
    uint32_t   inputBuffer0Bytes;
    ApuAddress apuInputBuffer1;
    uint32_t   inputBuffer1Bytes;
    ApuAddress apuOutputBuffer;
    uint32_t   outputBufferBytes;
    uint32_t   inputBuffer0ReadOffsetBits;
    uint32_t   inputBuffer1ReadOffsetBits;
    uint32_t   outputBufferWriteOffsetBytes;
    uint32_t   outputBufferReadOffsetBytes;
    uint32_t   validFlags;
    uint32_t   loopStartSample;
    uint32_t   loopEndSample;
    uint32_t   loopCount;
    uint32_t   sampleRateAndChannels;
    uint32_t   errorStatus;
};
static_assert(sizeof(ShapeXmaContext) == 64u, "ShapeXmaContext must match 64-byte SHAPE_XMA_CONTEXT");

struct ScarlettXmaConsumePayload {
    uint32_t voiceIndex;
    uint32_t consumedBlocksDiv256;
};
static_assert(sizeof(ScarlettXmaConsumePayload) == 8u);

enum AcpCommandType : uint32_t {
    AcpCmdNoop                   = 0u,
    AcpCmdDma                    = 1u,
    AcpCmdFlowgraphSubmit        = 2u,
    AcpCmdFlowgraphTerminate     = 3u,
    AcpCmdFlowgraphSuspend       = 4u,
    AcpCmdFlowgraphResume        = 5u,
    AcpCmdConfigureShapeContexts = 6u,
    AcpCmdShapeProcess           = 7u,
    AcpCmdLoadFirmware           = 8u,
    AcpCmdUnloadFirmware         = 9u,
    AcpCmdSendFirmwareMessage    = 10u,
    AcpCmdSync                   = 11u,
    AcpCmdScarlettXmaConsume     = 0x12u,
};

enum AcpMessageType : uint32_t {
    AcpMsgNone                 = 0u,
    AcpMsgCommandCompleted     = 1u,
    AcpMsgFlowgraphTerminated  = 2u,
    AcpMsgError                = 3u,
};

struct AcpDmaCommandData {
    ApuAddress apuSourceAddress;
    ApuAddress apuDestAddress;
    uint32_t   sizeInBytes;
    uint32_t   flags;
};

struct AcpShapeCommandData {
    ApuAddress apuContextAddress;
    uint32_t   contextIndex;
    uint32_t   contextType;
    uint32_t   flags;
};

struct AcpMessageCommandCompleted {
    AcpCommandId   commandId;
    AcpCommandType commandType;
    int32_t        resultHr;
    uint32_t       bytesTransferred;
    uint32_t       contextIndex;
    uint32_t       flowgraphId;
};

struct AcpMessage {
    AcpMessageType             type;
    uint32_t                   sequenceNumber;
    uint64_t                   timestampQpc;
    AcpMessageCommandCompleted commandCompleted;
};

struct AcpQueueStatus {
    int32_t  connected;
    uint32_t commandQueueCapacity;
    uint32_t commandQueueDepth;
    uint32_t messageQueueCapacity;
    uint32_t messageQueueDepth;
    uint32_t activeFlowgraphs;
    uint64_t totalCommandsSubmitted;
    uint64_t totalCommandsCompleted;
    uint64_t totalMessagesPosted;
    uint64_t totalMessagesConsumed;
};

// ---------------------------------------------------------------------------
// XAPU ABI-aligned definitions (matches xapu/xapu_abi.h)
// ---------------------------------------------------------------------------

inline constexpr uint32_t kXApuDefaultSharedMemBytes = 0x104000u; // 1,064,960 bytes
inline constexpr uint32_t kXApuMaxSharedMemBytes     = 256u * 1024u * 1024u;
inline constexpr uint32_t kXApuDefaultQueueCapacity  = 1024u;
inline constexpr uint32_t kXApuMaxQueueCapacity      = 65536u;
inline constexpr uint32_t kXApuInputSlotStride       = 0x280u;    // 640 bytes/slot
inline constexpr uint32_t kXApuOutputRegionOffset    = 0x14000u;
inline constexpr uint32_t kXApuOutputSlotStride      = 0x1E00u;   // 960 * 2ch * 4B

enum XApuOpcode : uint32_t {
    XApuCmdOpenStream   = 1u,
    XApuCmdCloseStream  = 2u,
    XApuCmdDecodePacket = 3u,
    XApuCmdResetStream  = 5u,
};

struct XApuConnectConfig {
    uint32_t codecOrVersion     = 1u;
    uint32_t maxContexts        = 256u;
    uint32_t maxChannelsOrSlots = 2u;
    uint32_t sharedMemoryBytes  = kXApuDefaultSharedMemBytes;
    uint32_t reserved0          = 0u;
    uint32_t flags              = 1u;
};
static_assert(sizeof(XApuConnectConfig) == 24u);

struct XApuSharedMemory {
    void*    baseAddress = nullptr;
    uint64_t sizeBytes   = 0u;
};
static_assert(sizeof(XApuSharedMemory) == 16u);

struct XApuCommandHeader {
    uint32_t opcode     = 0u;
    uint32_t voiceIndex = 0u;
    uint32_t reserved   = 0u;
};
static_assert(sizeof(XApuCommandHeader) == 12u);

#pragma pack(push, 1)
struct XApuDecodeCommand {
    uint32_t    opcode            = XApuCmdDecodePacket; // +0x00
    uint32_t    voiceIndex        = 0u;                  // +0x04
    uint32_t    reserved08        = 0u;                  // +0x08
    uint32_t    reserved0C        = 0u;                  // +0x0C
    uint64_t    reserved10        = 0u;                  // +0x10
    uint32_t    reserved18        = 0u;                  // +0x18
    float       sampleRateOrPitch = 48000.0f;            // +0x1C
    uint32_t    streamParam       = 0u;                  // +0x20
    uint32_t    frameSamples      = 960u;                // +0x24
    uint32_t    inputBytes        = 0u;                  // +0x28
    const void* inputPtr          = nullptr;             // +0x2C
    uint32_t    outputBytes       = 0u;                  // +0x34
    void*       outputPtr         = nullptr;             // +0x38
};
#pragma pack(pop)
static_assert(sizeof(XApuDecodeCommand) == 64u);
static_assert(offsetof(XApuDecodeCommand, inputPtr) == 0x2Cu);
static_assert(offsetof(XApuDecodeCommand, outputBytes) == 0x34u);
static_assert(offsetof(XApuDecodeCommand, outputPtr) == 0x38u);

struct XApuResult {
    uint32_t opcode      = 0u;      // +0x00
    uint32_t voiceIndex  = 0u;      // +0x04
    int32_t  status      = 0;       // +0x08 (0 = S_OK)
    uint32_t flags       = 0u;      // +0x0C
    uint32_t reserved[9] = {};      // +0x10..0x33
    uint32_t outputBytes = 0u;      // +0x34
    void*    outputPtr   = nullptr; // +0x38
};
static_assert(sizeof(XApuResult) == 64u);
static_assert(offsetof(XApuResult, outputBytes) == 0x34u);
static_assert(offsetof(XApuResult, outputPtr) == 0x38u);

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
