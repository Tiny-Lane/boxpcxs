#ifndef PC_COMPAT_XAPU_ABI_H_
#define PC_COMPAT_XAPU_ABI_H_

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// PC x64 compatibility interface aligned with Scarlett xapu.dll caller ABI:
//   - XApuConnect(const XAPU_CONNECT_CONFIG* config,
//                 XAPU_SHARED_MEMORY* outSharedMemory,
//                 XAPU_HANDLE* outSession)
//   - XApuDisconnect(XAPU_HANDLE session)
//   - XApuEnqueueCommand(XAPU_HANDLE session, const void* command, uint32_t* totalCommandCount)
//   - XApuGetResultCount(XAPU_HANDLE session, uint32_t* totalResultCount) -> uint32_t count
//   - XApuDequeueResult(XAPU_HANDLE session, XAPU_RESULT* outResult)
//
// All ABI structures match GDKX mf_x\xapu.h under #pragma pack(1).

#define XAPU_ABI_VERSION                3u
#define XAPU_MAX_STREAM_COUNT            500u
#define XAPU_MAX_QUEUED_COMMANDS_PER_STREAM 16u
#define XAPU_DEFAULT_SHARED_MEM_BYTES   0x104000u
#define XAPU_MAX_SHARED_MEM_BYTES       (256u * 1024u * 1024u)
#define XAPU_MAX_OUTPUT_ZERO_BYTES      (1u * 1024u * 1024u)
#define XAPU_MIN_COMMAND_HEADER_BYTES   12u

// Scarlett shared-memory slot geometry for Opus input and stereo PCM output.
#define XAPU_INPUT_SLOT_STRIDE          0x280u
#define XAPU_OUTPUT_REGION_OFFSET      0x14000u
#define XAPU_OUTPUT_SLOT_STRIDE         0x1E00u

#ifndef FACILITY_XAPU
#define FACILITY_XAPU                   0xAC8
#endif
#ifndef XAPUERROR
#define XAPUERROR(n)                    MAKE_HRESULT(SEVERITY_ERROR, FACILITY_XAPU, n)
#endif

#define XAPU_E_QUEUE_FULL               XAPUERROR(0x1000)
#define XAPU_E_PENDING_RESULTS          XAPUERROR(0x1001)
#define XAPU_E_INVALID_COMMAND          XAPUERROR(0x1002)
#define XAPU_E_INVALID_STREAM_INDEX     XAPUERROR(0x1003)
#define XAPU_E_NO_DEVICE_RESOURCES      XAPUERROR(0x1004)
#define XAPU_E_ALREADY_ACTIVE           XAPUERROR(0x1005)
#define XAPU_E_BUFFER_TOO_SMALL         XAPUERROR(0x1006)
#define XAPU_E_PROCESSING_ERROR         XAPUERROR(0x1007)
#define XAPU_E_BAD_OPUS_PACKET          XAPUERROR(0x1008)
#define XAPU_E_DEVICE_FAULT             XAPUERROR(0x1050)
#define XAPU_E_DEVICE_TIMEOUT           XAPUERROR(0x1051)
#define XAPU_E_DEVICE_FATAL_ERROR       XAPUERROR(0x1052)

// XApuConnectOptions bitmask (GDKX xapu.h).
#define XAPU_CONNECT_OPT_NONE                      0u
#define XAPU_CONNECT_OPT_DISABLE_FIFO_ORDERING     1u
#define XAPU_CONNECT_OPT_DEINTERLEAVED_INPUT       2u
#define XAPU_CONNECT_OPT_DEINTERLEAVED_OUTPUT      4u
#define XAPU_CONNECT_OPT_ENABLE_RESULT_READY_EVENT 8u

// XApuCommandOptions bitmask (GDKX xapu.h).
#define XAPU_CMD_OPT_NONE                          0u
#define XAPU_CMD_OPT_SIGNAL_ON_COMPLETION          1u
#define XAPU_CMD_OPT_FLUSH                         2u
#define XAPU_CMD_OPT_DECODER                       4u

// XApuStateOptions bitmask (GDKX xapu.h).
#define XAPU_STATE_NONE                            0u
#define XAPU_STATE_OUTPUT_READY                    1u
#define XAPU_STATE_NEED_MORE_INPUT                 2u
#define XAPU_STATE_MORE_OUTPUT_AVAILABLE           4u
#define XAPU_STATE_OUTPUT_SATURATION               8u

// Opaque 64-bit client session token (never a raw heap pointer).
typedef void* XAPU_HANDLE;

// Observed Scarlett XAPU command opcodes (XApuCommandType in GDKX xapu.h).
enum XAPU_COMMAND_OPCODE {
    XAPU_CMD_OPEN_STREAM   = 1u, // Activate: XApuDecodeConvertActivateCommand (0x38 bytes, channels at +0x18)
    XAPU_CMD_CLOSE_STREAM  = 2u, // Deactivate: XApuCommandId (0x18 bytes; 12-byte fallback at page edge)
    XAPU_CMD_DECODE_PACKET = 3u, // Process: XApuDecodeConvertCommand (0x40 bytes, inputPtr at +0x2C)
    XAPU_CMD_NOTIFY        = 4u, // Notify: XApuCommandId (0x18 bytes, unused)
    XAPU_CMD_RESET_STREAM  = 5u  // Reset: XApuCommandId (0x18 bytes)
};

#pragma pack(push, 1)

// 24-byte input config (XApuConnectInputParameters in GDKX xapu.h).
// Typical Scarlett values: { 1, 256, 2, 0x104000, 0, 1 }.
typedef struct XAPU_CONNECT_CONFIG {
    uint32_t codecOrVersion;       // +0x00: XApuProcessType (1=DecodeOpus, 2=DecodeConvertOpus, 3=ConvertPCM)
    uint32_t maxContexts;          // +0x04: maxStreamCount (observed 256)
    uint32_t maxChannelsOrSlots;   // +0x08: maxQueuedCommandsPerStream (observed 2)
    uint32_t sharedMemoryBytes;    // +0x0C: baseDataLength (observed 0x104000)
    uint32_t reserved0;            // +0x10: maxFrameCountPerOutput (0 for DecodeOpus)
    uint32_t flags;                // +0x14: XApuConnectOptions (observed 1 = DisableFifoOrdering)
} XAPU_CONNECT_CONFIG;

// 16-byte connect output descriptor (XApuConnectOutputParameters in GDKX xapu.h).
typedef struct XAPU_SHARED_MEMORY {
    void*    baseAddress;          // +0x00: baseData (16-byte aligned system memory base)
    HANDLE   resultReadyEvent;     // +0x08: Win32 event HANDLE if EnableResultReadyEvent is set, else NULL
} XAPU_SHARED_MEMORY;

// 24-byte base command header (XApuCommandId in GDKX xapu.h).
typedef struct XAPU_COMMAND_HEADER {
    uint32_t opcode;               // +0x00: XApuCommandType
    uint32_t voiceIndex;           // +0x04: streamIndex
    uint32_t sequence;             // +0x08: caller-assigned sequence (echoed untouched)
    uint32_t options;              // +0x0C: XApuCommandOptions
    void*    context;              // +0x10: caller context pointer (echoed untouched)
} XAPU_COMMAND_HEADER;

// 56-byte stream activation command (XApuDecodeConvertActivateCommand in GDKX xapu.h).
typedef struct XAPU_ACTIVATE_COMMAND {
    XAPU_COMMAND_HEADER id;                     // +0x00..+0x17
    uint32_t            channelCount;           // +0x18: 1 (mono) or 2 (stereo)
    uint32_t            initializeDataLength;   // +0x1C: unused (0)
    void*               initializeData;         // +0x20: unused (NULL)
    float               startPitch;             // +0x28: start pitch (ignored for DecodeOpus)
    uint32_t            processingBufferLength; // +0x2C: bytes (multiple of 16)
    void*               processingBuffer;       // +0x30: 16-byte aligned buffer inside baseData
} XAPU_ACTIVATE_COMMAND;

// Packed 64-byte decode/convert command (XApuDecodeConvertCommand in GDKX xapu.h).
typedef struct XAPU_DECODE_COMMAND {
    uint32_t    opcode;            // +0x00: id.type (3 = XAPU_CMD_DECODE_PACKET)
    uint32_t    voiceIndex;        // +0x04: id.streamIndex
    uint32_t    sequence;          // +0x08: id.sequence
    uint32_t    options;           // +0x0C: id.options (XApuCommandOptions)
    void*       context;           // +0x10: id.context
    float       pitchRampRate;     // +0x18: pitchRampRate
    float       sampleRateOrPitch; // +0x1C: targetPitch (e.g. 48000.0f)
    uint32_t    streamParam;       // +0x20: firstFrameIndex (Opus pre-skip frames)
    uint32_t    frameSamples;      // +0x24: frameCount (observed 0x3C0 = 960)
    uint32_t    inputBytes;        // +0x28: inputDataLength
    const void* inputPtr;          // +0x2C: inputData (unaligned pointer into baseData)
    uint32_t    outputBytes;       // +0x34: maxOutputDataLength
    void*       outputPtr;         // +0x38: outputData (pointer into baseData)
} XAPU_DECODE_COMMAND;

// Packed 80-byte (0x50) completion result (XApuResult in GDKX xapu.h).
typedef struct XAPU_RESULT {
    uint32_t    opcode;             // +0x00: echoed id.type
    uint32_t    voiceIndex;         // +0x04: echoed id.streamIndex
    uint32_t    sequence;           // +0x08: echoed id.sequence
    uint32_t    options;            // +0x0C: echoed id.options
    void*       context;            // +0x10: echoed id.context
    uint32_t    state;              // +0x18: XApuStateOptions
    uint64_t    stateData;          // +0x1C: packed stateData (unaligned under pack(1))
    uint64_t    totalExecutionTime; // +0x24: processing time in microseconds (unaligned under pack(1))
    HRESULT     errorCode;          // +0x2C: S_OK or error HRESULT
    uint32_t    outputFrameCount;   // +0x30: number of output PCM frames generated
    uint32_t    outputBytes;        // +0x34: outputDataLength (bytes written)
    void*       outputPtr;          // +0x38: echoed outputData pointer
    float       currentPitch;       // +0x40: current pitch
    uint32_t    inputDataLength;    // +0x44: echoed inputDataLength
    const void* inputData;          // +0x48: echoed inputData pointer
} XAPU_RESULT;

// 8-byte utilization report (XApuUtilization in GDKX xapu.h).
typedef struct XAPU_UTILIZATION {
    uint32_t availableStreamCount; // +0x00
    uint32_t maximumStreamCount;   // +0x04
} XAPU_UTILIZATION;

#pragma pack(pop)

// Exported C ABI declarations and matching function pointer typedefs.
HRESULT WINAPI XApuConnect(
    const XAPU_CONNECT_CONFIG* config,
    XAPU_SHARED_MEMORY*        outSharedMemory,
    XAPU_HANDLE*               outSession);

HRESULT WINAPI XApuDisconnect(
    XAPU_HANDLE session);

HRESULT WINAPI XApuEnqueueCommand(
    XAPU_HANDLE session,
    const void* command,
    uint32_t*   totalCommandCount);

uint32_t WINAPI XApuGetResultCount(
    XAPU_HANDLE session,
    uint32_t*   totalResultCount);

HRESULT WINAPI XApuGetUtilization(uint32_t processType, uint32_t channelCount, XAPU_UTILIZATION* utilization);

HRESULT WINAPI XApuDequeueResult(
    XAPU_HANDLE  session,
    XAPU_RESULT* outResult);

typedef HRESULT (WINAPI* PFN_XApuConnect)(
    const XAPU_CONNECT_CONFIG* config,
    XAPU_SHARED_MEMORY*        outSharedMemory,
    XAPU_HANDLE*               outSession);

typedef HRESULT (WINAPI* PFN_XApuDisconnect)(
    XAPU_HANDLE session);

typedef HRESULT (WINAPI* PFN_XApuEnqueueCommand)(
    XAPU_HANDLE session,
    const void* command,
    uint32_t*   totalCommandCount);

typedef uint32_t (WINAPI* PFN_XApuGetResultCount)(
    XAPU_HANDLE session,
    uint32_t*   totalResultCount);

typedef HRESULT (WINAPI* PFN_XApuDequeueResult)(
    XAPU_HANDLE  session,
    XAPU_RESULT* outResult);

#ifdef __cplusplus
}
#endif

#endif // PC_COMPAT_XAPU_ABI_H_
