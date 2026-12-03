#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <stdint.h>

// PC x64 compatibility ABI aligned with GDKX mf_x\xdspaudio.h (#pragma pack(1)):
//   - XDspConnectWithMaximumStreamLimit(void* baseBuffer, UINT32 baseBufferLength,
//                                       UINT32 aggregateImpulseResponseInSeconds,
//                                       UINT32 maximumStreamCount,
//                                       UINT32 maximumChannelCount,
//                                       HANDLE* outSessionHandle)
//   - XDspDisconnect(HANDLE sessionHandle)
//   - XDspActivate(HANDLE sessionHandle, const XDspActivateConfig* config,
//                  XDspStreamStatus** outStatusBlock, HANDLE* outStreamHandle)
//   - XDspDeactivate(HANDLE streamHandle)
//   - XDspSubmitCommand(HANDLE streamHandle, const XDspSubmitCommandDesc* commandDesc,
//                       UINT32* outCommandId)

#define XDSP_ABI_VERSION              3u
#define XDSP_MAX_STREAM_LIMIT         4096u
#define XDSP_MAX_QUEUE_DEPTH          4096u
#define XDSP_DEFAULT_BLOCK_SAMPLES    1024u
#define XDSP_MAX_OUTPUT_ZERO_BYTES    (64u * 1024u)
#define XDSP_COMMAND_RING_CAPACITY    256u

#ifndef FACILITY_XDSP
#define FACILITY_XDSP                                       0xAC8
#endif
#ifndef XDSPERROR
#define XDSPERROR(n)                                        MAKE_HRESULT(SEVERITY_ERROR, FACILITY_XDSP, n)
#endif

#define XDSP_E_QUEUE_FULL                                   XDSPERROR(0x10A0)
#define XDSP_E_PENDING_RESULTS                              XDSPERROR(0x10A1)
#define XDSP_E_NO_DEVICE_RESOURCES                          XDSPERROR(0x10A2)
#define XDSP_E_DEVICE_FATAL_ERROR                           XDSPERROR(0x10A3)
#define XDSP_E_NOT_ALL_HANDLES_DEACTIVATED                  XDSPERROR(0x10A4)
#define XDSP_E_MAX_CLIENTS_EXCEEDED                         XDSPERROR(0x10A5)
#define XDSP_E_MAX_AGGREGATE_IMPULSE_RESPONSE_EXCEEDED      XDSPERROR(0x10A6)
#define XDSP_E_INVALID_IMPULSE_RESPONSE_LENGTH              XDSPERROR(0x10A7)

#define XDSP_E_NOT_ACTIVE             HRESULT_FROM_WIN32(ERROR_INVALID_STATE)
#define XDSP_E_STREAM_LIMIT_REACHED   XDSP_E_NO_DEVICE_RESOURCES

#pragma pack(push, 1)
// 28-byte stream/convolution activation config (XDspActivationParameters in GDKX xdspaudio.h).
typedef struct XDspActivateConfig {
    UINT32      streamType;      // +0x00: XDspProcessType (1=Convolution, 2=ForwardFFT, 3=InverseFFT)
    UINT32      mode;            // +0x04: XDspActivationOptions (0, 2=Deinterleaved, 4=Polar, 8=StereoIR)
    UINT32      blockSize;       // +0x08: blockFrameCount (observed 0x400 = 1024)
    UINT32      channels;        // +0x0C: channelCount (1 or 2)
    UINT32      irSamples;       // +0x10: impulseResponseLengthInFloats (or 0)
    const void* irDataPtr;       // +0x14: unaligned float* impulseResponse (or NULL)
} XDspActivateConfig;

// 16-byte per-stream completion status block (XDspStatus in GDKX xdspaudio.h).
typedef struct XDspStreamStatus {
    UINT32  lastSubmittedCommandSequence; // +0x00: last command sequence ingested by XDspSubmitCommand
    UINT32  lastProcessedCommandSequence; // +0x04: last command sequence processed by XDSP
    UINT32  firstFailedCommandSequence;   // +0x08: first failed command sequence (0 = no failure)
    HRESULT result;                       // +0x0C: S_OK (0) when no failure, else error HRESULT
} XDspStreamStatus;

// 32-byte DSP submit descriptor (XDspCommand in GDKX xdspaudio.h).
typedef struct XDspSubmitCommandDesc {
    float       beginScale;            // +0x00: convolution start scale (default 1.0f)
    float       endScale;              // +0x04: convolution end scale (default 1.0f)
    const void* inputBuffer;           // +0x08: float* inputBlockBuffer
    void*       outputBuffer;          // +0x10: float* outputBlockBuffer
    float*      blockBufferMultiplier; // +0x18: optional multiplier buffer (ForwardFFT only)
} XDspSubmitCommandDesc;
#pragma pack(pop)

#ifdef __cplusplus
extern "C" {
#endif

typedef HRESULT (WINAPI* PFN_XDspConnectWithMaximumStreamLimit)(
    void*   baseBuffer,
    UINT32  baseBufferLength,
    UINT32  aggregateImpulseResponseInSeconds,
    UINT32  maximumStreamCount,
    UINT32  maximumChannelCount,
    HANDLE* outSessionHandle);

typedef HRESULT (WINAPI* PFN_XDspDisconnect)(
    HANDLE sessionHandle);

typedef HRESULT (WINAPI* PFN_XDspActivate)(
    HANDLE                    sessionHandle,
    const XDspActivateConfig* config,
    XDspStreamStatus**        outStatusBlock,
    HANDLE*                   outStreamHandle);

typedef HRESULT (WINAPI* PFN_XDspDeactivate)(
    HANDLE streamHandle);

typedef HRESULT (WINAPI* PFN_XDspSubmitCommand)(
    HANDLE                       streamHandle,
    const XDspSubmitCommandDesc* commandDesc,
    UINT32*                      outCommandId);

HRESULT WINAPI XDspConnect(float* baseBuffer, UINT32 baseBufferLength,
                          UINT32 aggregateImpulseResponseInSeconds, HANDLE* outSessionHandle);
HRESULT WINAPI XDspSubmitCommandWithEnvelope(HANDLE streamHandle,
    const XDspSubmitCommandDesc* commandDesc, const float* envelope, UINT32* outCommandId);

HRESULT WINAPI XDspConnectWithMaximumStreamLimit(
    void*   baseBuffer,
    UINT32  baseBufferLength,
    UINT32  aggregateImpulseResponseInSeconds,
    UINT32  maximumStreamCount,
    UINT32  maximumChannelCount,
    HANDLE* outSessionHandle);

HRESULT WINAPI XDspDisconnect(
    HANDLE sessionHandle);

HRESULT WINAPI XDspActivate(
    HANDLE                    sessionHandle,
    const XDspActivateConfig* config,
    XDspStreamStatus**        outStatusBlock,
    HANDLE*                   outStreamHandle);

HRESULT WINAPI XDspDeactivate(
    HANDLE streamHandle);

HRESULT WINAPI XDspSubmitCommand(
    HANDLE                       streamHandle,
    const XDspSubmitCommandDesc* commandDesc,
    UINT32*                      outCommandId);

#ifdef __cplusplus
} // extern "C"
#endif

