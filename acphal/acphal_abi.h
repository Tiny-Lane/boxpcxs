#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <objbase.h>
#include <unknwn.h>

#include <cstddef>
#include <cstdint>

// Avoid Win32 <winuser.h> GetMessage -> GetMessageW macro collision with IAcpHal::GetMessage.
#ifdef GetMessage
#undef GetMessage
#endif

// ---------------------------------------------------------------------------
// Documented Xbox One / Scarlett APU Shared Heap ABI Types & Constants
// ---------------------------------------------------------------------------

using APU_ADDRESS = UINT32;

inline constexpr APU_ADDRESS APU_INVALID_ADDRESS       = 0x00000000u;
inline constexpr APU_ADDRESS APU_ADDRESS_BASE_DEFAULT  = 0x10000000u;
inline constexpr APU_ADDRESS APU_ADDRESS_MAX_LIMIT     = 0xF0000000u;

// GDKX apu.h flags (0x1 = cached, 0x2 = non-cached).
inline constexpr UINT32 APU_ALLOC_CACHED               = 0x00000001u;
inline constexpr UINT32 APU_ALLOC_NONCACHED            = 0x00000002u;
inline constexpr UINT32 APU_ALLOC_WRITE_COMBINED       = 0x00000002u;

// GDKX apu.h / acphal.h error codes.
inline constexpr HRESULT APU_E_HEAP_ALREADY_ALLOCATED =
    MAKE_HRESULT(SEVERITY_ERROR, 0xACAu, 0x001u);
inline constexpr HRESULT APU_E_HEAP_NOT_ALLOCATED =
    MAKE_HRESULT(SEVERITY_ERROR, 0xACAu, 0x002u);

inline constexpr HRESULT ACP_E_ALREADY_ALLOCATED =
    MAKE_HRESULT(SEVERITY_ERROR, 0xAC8u, 0x001u);
inline constexpr HRESULT ACP_E_NOT_ALLOCATED =
    MAKE_HRESULT(SEVERITY_ERROR, 0xAC8u, 0x002u);
inline constexpr HRESULT ACP_E_QUEUE_FULL =
    MAKE_HRESULT(SEVERITY_ERROR, 0xAC8u, 0x003u);
inline constexpr HRESULT ACP_E_INVALID_COMMAND =
    MAKE_HRESULT(SEVERITY_ERROR, 0xAC8u, 0x004u);
inline constexpr HRESULT ACP_E_ALREADY_CONNECTED =
    MAKE_HRESULT(SEVERITY_ERROR, 0xAC8u, 0x009u);
inline constexpr HRESULT ACP_E_NOT_CONNECTED =
    MAKE_HRESULT(SEVERITY_ERROR, 0xAC8u, 0x00Au);

inline constexpr UINT32 APU_MINIMUM_ALIGNMENT          = 4u;
inline constexpr UINT32 APU_CACHE_LINE_ALIGNMENT       = 64u;
inline constexpr UINT32 APU_XMA_BUFFER_ALIGNMENT       = 2048u;
inline constexpr UINT32 APU_PAGE_SIZE                  = 4096u;

struct ApuHeapState {
    UINT32 bytesFree;
    UINT32 bytesAllocated;
    UINT32 bytesLost;
    UINT32 maximumBlockSizeAvailable;
    UINT32 allocationCount;
};
static_assert(sizeof(ApuHeapState) == 20u);

// ---------------------------------------------------------------------------
// Documented SHAPE Hardware Audio Engine Context Layouts (64-byte aligned)
// ---------------------------------------------------------------------------

struct alignas(64) SHAPE_SRC_CONTEXT
{
    UINT32 inputSampleRate;
    UINT32 outputSampleRate;
    UINT32 channelCount;
    UINT32 phaseStep;
    UINT32 phaseAccumulator;
    APU_ADDRESS apuInputBuffer;
    APU_ADDRESS apuOutputBuffer;
    UINT32 inputBufferBytes;
    UINT32 outputBufferBytes;
    UINT32 flags;
    UINT32 status;
    UINT32 reserved[5];
};
static_assert(sizeof(SHAPE_SRC_CONTEXT) == 64, "SHAPE_SRC_CONTEXT must be 64 bytes");

struct alignas(64) SHAPE_EQ_CONTEXT
{
    UINT32 bandEnableMask;
    UINT32 channelCount;
    FLOAT  lowGainDb;
    FLOAT  midGainDb;
    FLOAT  highGainDb;
    FLOAT  lowFreqHz;
    FLOAT  highFreqHz;
    FLOAT  compressorThresholdDb;
    FLOAT  compressorRatio;
    APU_ADDRESS apuStateBuffer;
    UINT32 flags;
    UINT32 status;
    UINT32 reserved[4];
};
static_assert(sizeof(SHAPE_EQ_CONTEXT) == 64, "SHAPE_EQ_CONTEXT must be 64 bytes");

struct alignas(64) SHAPE_FILT_CONTEXT
{
    UINT32 filterType;
    UINT32 channelCount;
    FLOAT  b0;
    FLOAT  b1;
    FLOAT  b2;
    FLOAT  a1;
    FLOAT  a2;
    FLOAT  z1;
    FLOAT  z2;
    UINT32 flags;
    UINT32 status;
    UINT32 reserved[5];
};
static_assert(sizeof(SHAPE_FILT_CONTEXT) == 64, "SHAPE_FILT_CONTEXT must be 64 bytes");

struct alignas(64) SHAPE_DMA_CONTEXT
{
    APU_ADDRESS apuSourceAddress;
    APU_ADDRESS apuDestAddress;
    UINT32 transferSizeInBytes;
    UINT32 bytesTransferred;
    UINT32 channelCount;
    UINT32 format;
    UINT32 flags;
    UINT32 status;
    UINT32 reserved[8];
};
static_assert(sizeof(SHAPE_DMA_CONTEXT) == 64, "SHAPE_DMA_CONTEXT must be 64 bytes");

struct alignas(64) SHAPE_PCM_CONTEXT
{
    APU_ADDRESS apuInputBuffer;
    APU_ADDRESS apuOutputBuffer;
    UINT32 inputBufferBytes;
    UINT32 outputBufferBytes;
    UINT32 sampleFormat;
    UINT32 channelCount;
    UINT32 readOffsetBytes;
    UINT32 writeOffsetBytes;
    UINT32 loopStartSample;
    UINT32 loopEndSample;
    UINT32 loopCount;
    UINT32 flags;
    UINT32 status;
    UINT32 reserved[3];
};
static_assert(sizeof(SHAPE_PCM_CONTEXT) == 64, "SHAPE_PCM_CONTEXT must be 64 bytes");

struct alignas(64) SHAPE_XMA_CONTEXT
{
    APU_ADDRESS apuInputBuffer0;
    UINT32 inputBuffer0Bytes;
    APU_ADDRESS apuInputBuffer1;
    UINT32 inputBuffer1Bytes;
    APU_ADDRESS apuOutputBuffer;
    UINT32 outputBufferBytes;
    UINT32 inputBuffer0ReadOffsetBits;
    UINT32 inputBuffer1ReadOffsetBits;
    UINT32 outputBufferWriteOffsetBytes;
    UINT32 outputBufferReadOffsetBytes;
    UINT32 validFlags;
    UINT32 loopStartSample;
    UINT32 loopEndSample;
    UINT32 loopCount;
    UINT32 sampleRateAndChannels;
    UINT32 errorStatus;
};
static_assert(sizeof(SHAPE_XMA_CONTEXT) == 64, "SHAPE_XMA_CONTEXT must be 64 bytes");

struct ACP_SHAPE_CONTEXTS
{
    UINT32 numSrcContexts;
    UINT32 numEqContexts;
    UINT32 numFiltContexts;
    UINT32 numDmaContexts;
    UINT32 numPcmContexts;
    UINT32 numXmaContexts;

    SHAPE_SRC_CONTEXT*  aSrcContexts;
    SHAPE_EQ_CONTEXT*   aEqContexts;
    SHAPE_FILT_CONTEXT* aFiltContexts;
    SHAPE_DMA_CONTEXT*  aDmaContexts;
    SHAPE_PCM_CONTEXT*  aPcmContexts;
    SHAPE_XMA_CONTEXT*  aXmaContexts;
};

inline constexpr UINT32 ACP_MAX_SHAPE_CONTEXTS_PER_TYPE = 4096u;
inline constexpr UINT32 ACP_MAX_QUEUE_LENGTH            = 4096u;

// ---------------------------------------------------------------------------
// Documented IAcpHal Command & Message Structures
// ---------------------------------------------------------------------------

using ACP_COMMAND_ID = UINT32;

enum ACP_COMMAND_TYPE : UINT32
{
    ACP_COMMAND_TYPE_NOOP                     = 0,
    ACP_COMMAND_TYPE_DMA                      = 1,
    ACP_COMMAND_TYPE_FLOWGRAPH_SUBMIT         = 2,
    ACP_COMMAND_TYPE_FLOWGRAPH_TERMINATE      = 3,
    ACP_COMMAND_TYPE_FLOWGRAPH_SUSPEND        = 4,
    ACP_COMMAND_TYPE_FLOWGRAPH_RESUME         = 5,
    ACP_COMMAND_TYPE_CONFIGURE_SHAPE_CONTEXTS = 6,
    ACP_COMMAND_TYPE_SHAPE_PROCESS            = 7,
    ACP_COMMAND_TYPE_LOAD_FIRMWARE            = 8,
    ACP_COMMAND_TYPE_UNLOAD_FIRMWARE          = 9,
    ACP_COMMAND_TYPE_SEND_FIRMWARE_MESSAGE    = 10,
    ACP_COMMAND_TYPE_SYNC                     = 11,
    ACP_COMMAND_TYPE_MAX                      = 12
};

inline constexpr UINT32 ACP_COMMAND_FLAG_NONE                = 0x00000000u;
inline constexpr UINT32 ACP_COMMAND_FLAG_SUPPRESS_COMPLETION = 0x00000001u;
inline constexpr UINT32 ACP_COMMAND_FLAG_BARRIER             = 0x00000002u;

struct ACP_DMA_COMMAND_DATA
{
    APU_ADDRESS apuSourceAddress;
    APU_ADDRESS apuDestAddress;
    UINT32      sizeInBytes;
    UINT32      flags;
};

struct ACP_FLOWGRAPH_COMMAND_DATA
{
    UINT32      flowgraphId;
    APU_ADDRESS apuFlowgraphAddress;
    UINT32      sizeInBytes;
    UINT32      flags;
};

struct ACP_SHAPE_COMMAND_DATA
{
    APU_ADDRESS apuContextAddress;
    UINT32      contextIndex;
    UINT32      contextType;
    UINT32      flags;
};
static_assert(sizeof(ACP_SHAPE_COMMAND_DATA) == 16u);

inline constexpr UINT32 ACP_SHAPE_CONTEXT_TYPE_DMA = 3u;
inline constexpr UINT32 ACP_SHAPE_CONTEXT_TYPE_PCM = 4u;
inline constexpr UINT32 ACP_SHAPE_CONTEXT_TYPE_XMA = 5u;

// Slot 2 arg3 for standalone callers using the opt-in typed SHAPE protocol.
inline constexpr UINT32 PC_ACPHAL_SHAPE_COMMAND_TAG = 0x50414853u; // "SHAP"

struct ACP_FIRMWARE_COMMAND_DATA
{
    UINT32      firmwareId;
    APU_ADDRESS apuBufferAddress;
    UINT32      sizeInBytes;
    UINT32      flags;
};

enum ACP_MESSAGE_TYPE : UINT32
{
    ACP_MESSAGE_TYPE_NONE                 = 0,
    ACP_MESSAGE_TYPE_COMMAND_COMPLETED    = 1,
    ACP_MESSAGE_TYPE_FLOWGRAPH_TERMINATED = 2,
    ACP_MESSAGE_TYPE_ERROR                = 3
};

struct ACP_MESSAGE_COMMAND_COMPLETED
{
    ACP_COMMAND_ID   commandId;
    ACP_COMMAND_TYPE commandType;
    HRESULT          result;
    UINT32           bytesTransferred;
    UINT32           contextIndex;
    UINT32           flowgraphId;
};

struct ACP_MESSAGE
{
    ACP_MESSAGE_TYPE type;
    UINT32           sequenceNumber;
    UINT64           timestampQpc;
    ACP_MESSAGE_COMMAND_COMPLETED commandCompleted;
};

struct ACP_QUEUE_STATUS
{
    BOOL   connected;
    UINT32 commandQueueCapacity;
    UINT32 commandQueueDepth;
    UINT32 messageQueueCapacity;
    UINT32 messageQueueDepth;
    UINT32 activeFlowgraphs;
    UINT64 totalCommandsSubmitted;
    UINT64 totalCommandsCompleted;
    UINT64 totalMessagesPosted;
    UINT64 totalMessagesConsumed;
};

// ---------------------------------------------------------------------------
// IAcpHal COM Interface
// ---------------------------------------------------------------------------

DECLARE_INTERFACE_IID_(IAcpHal, IUnknown, "8A6D6A3B-5B8E-4E21-9A74-3C7E4D92F101")
{
    // IUnknown
    STDMETHOD(QueryInterface)(THIS_ REFIID riid, void** ppvObject) PURE;
    STDMETHOD_(ULONG, AddRef)(THIS) PURE;
    STDMETHOD_(ULONG, Release)(THIS) PURE;

    // IAcpHal lifecycle
    STDMETHOD(Connect)(THIS_ UINT32 commandQueueLength, UINT32 messageQueueLength) PURE;
    STDMETHOD(Disconnect)(THIS) PURE;

    // Command submission
    STDMETHOD(SubmitCommand)(
        THIS_
        ACP_COMMAND_TYPE commandType,
        ACP_COMMAND_ID commandId,
        UINT32 commandFlags,
        const void* commandData) PURE;

    // Message retrieval & waiting
    STDMETHOD(GetMessage)(THIS_ ACP_MESSAGE* message, BOOL wait) PURE;
    STDMETHOD(WaitForMessage)(THIS_ UINT32 timeoutMilliseconds) PURE;

    // Queue status & management
    STDMETHOD(GetQueueStatus)(THIS_ ACP_QUEUE_STATUS* status) PURE;
    STDMETHOD(FlushCommands)(THIS) PURE;
    STDMETHOD(FlushMessages)(THIS) PURE;
    STDMETHOD(SetMessageEvent)(THIS_ HANDLE eventHandle) PURE;
};

// ---------------------------------------------------------------------------
// Exported Function Pointer Types & Prototypes (All 9 AcpHal.dll Exports)
// ---------------------------------------------------------------------------

struct ScarlettAcpHal;

// GDKX acphal.h message type bitmasks.
inline constexpr UINT32 SCARLETT_ACP_MESSAGE_TYPE_AUDIO_FRAME_START    = 0x01u;
inline constexpr UINT32 SCARLETT_ACP_MESSAGE_TYPE_FLOWGRAPH_COMPLETED  = 0x02u;
inline constexpr UINT32 SCARLETT_ACP_MESSAGE_TYPE_SRC_BLOCKED          = 0x04u;
inline constexpr UINT32 SCARLETT_ACP_MESSAGE_TYPE_DMA_BLOCKED          = 0x08u;
inline constexpr UINT32 SCARLETT_ACP_MESSAGE_TYPE_COMMAND_COMPLETED    = 0x10u;
inline constexpr UINT32 SCARLETT_ACP_MESSAGE_TYPE_FLOWGRAPH_TERMINATED = 0x20u;
inline constexpr UINT32 SCARLETT_ACP_MESSAGE_TYPE_ERROR                = 0x40u;
inline constexpr UINT32 SCARLETT_ACP_MESSAGE_TYPE_DISCONNECTED         = 0x80u;
inline constexpr UINT32 SCARLETT_ACP_MESSAGE_TYPE_MASK                 = 0xFFu;

#pragma pack(push, 1)
struct SCARLETT_ACP_MESSAGE_AUDIO_FRAME_START
{
    UINT32 audioFrame;
};

struct SCARLETT_ACP_MESSAGE_FLOWGRAPH_COMPLETED
{
    APU_ADDRESS flowgraph;
};

struct SCARLETT_ACP_MESSAGE_SHAPE_COMMAND_BLOCKED
{
    UINT32      contextIndex;
    APU_ADDRESS flowgraph;
};

struct SCARLETT_ACP_MESSAGE_COMMAND_COMPLETED
{
    UINT32 commandType;
    UINT64 commandId;
    UINT32 audioFrame;
};

struct SCARLETT_ACP_MESSAGE_FLOWGRAPH_TERMINATED
{
    APU_ADDRESS flowgraph;
    UINT32      numCommandsCompleted;
    UINT32      reason;
};

struct SCARLETT_ACP_MESSAGE_ERROR
{
    HRESULT errorCode;
    UINT32  additionalData;
};

struct SCARLETT_ACP_MESSAGE
{
    UINT32 type;
    UINT32 droppedMessageCount;
    UINT32 usec;
    union
    {
        SCARLETT_ACP_MESSAGE_AUDIO_FRAME_START     audioFrameStart;
        SCARLETT_ACP_MESSAGE_FLOWGRAPH_COMPLETED   flowgraphCompleted;
        SCARLETT_ACP_MESSAGE_SHAPE_COMMAND_BLOCKED shapeCommandBlocked;
        SCARLETT_ACP_MESSAGE_COMMAND_COMPLETED     commandCompleted;
        SCARLETT_ACP_MESSAGE_FLOWGRAPH_TERMINATED  flowgraphTerminated;
        SCARLETT_ACP_MESSAGE_ERROR                 error;
    };
};
#pragma pack(pop)

static_assert(sizeof(SCARLETT_ACP_MESSAGE_COMMAND_COMPLETED) == 16u);
static_assert(offsetof(SCARLETT_ACP_MESSAGE_COMMAND_COMPLETED, commandId) == 0x04u);
static_assert(sizeof(SCARLETT_ACP_MESSAGE) == 28u);
static_assert(offsetof(SCARLETT_ACP_MESSAGE, commandCompleted) == 0x0Cu);

struct SCARLETT_ACP_XMA_CONSUME_PAYLOAD
{
    UINT32 voiceIndex;
    UINT32 consumedBlocksDiv256;
};
static_assert(sizeof(SCARLETT_ACP_XMA_CONSUME_PAYLOAD) == 8,
              "SCARLETT_ACP_XMA_CONSUME_PAYLOAD must be 8 bytes");

struct ScarlettAcpHalVtable
{
    HRESULT (STDMETHODCALLTYPE* Connect)(ScarlettAcpHal*, UINT32, UINT32);
    HRESULT (STDMETHODCALLTYPE* Disconnect)(ScarlettAcpHal*);
    HRESULT (STDMETHODCALLTYPE* SubmitCommand)(ScarlettAcpHal*, UINT32, UINT64, UINT32,
                                                const void*, APU_ADDRESS);
    bool (STDMETHODCALLTYPE* PopMessage)(ScarlettAcpHal*, SCARLETT_ACP_MESSAGE*);
    UINT32 (STDMETHODCALLTYPE* GetNumMessages)(ScarlettAcpHal*);
    void (STDMETHODCALLTYPE* Destroy)(ScarlettAcpHal*);
    HRESULT (STDMETHODCALLTYPE* ReservedSlot6)(ScarlettAcpHal*, UINT64, UINT64, UINT64, UINT64);
    HRESULT (STDMETHODCALLTYPE* ReservedSlot7)(ScarlettAcpHal*, UINT64, UINT64, UINT64, UINT64);
    HRESULT (STDMETHODCALLTYPE* ReservedSlot8)(ScarlettAcpHal*, UINT64, UINT64, UINT64, UINT64);
    HRESULT (STDMETHODCALLTYPE* ReservedSlot9)(ScarlettAcpHal*, UINT64, UINT64, UINT64, UINT64);
    HRESULT (STDMETHODCALLTYPE* ReservedSlot10)(ScarlettAcpHal*, UINT64, UINT64, UINT64, UINT64);
    HRESULT (STDMETHODCALLTYPE* ReservedSlot11)(ScarlettAcpHal*, UINT64, UINT64, UINT64, UINT64);
};

struct ScarlettAcpHal
{
    const ScarlettAcpHalVtable* vtable;
};

static_assert(offsetof(ScarlettAcpHalVtable, Connect) == 0x00);
static_assert(offsetof(ScarlettAcpHalVtable, Disconnect) == 0x08);
static_assert(offsetof(ScarlettAcpHalVtable, SubmitCommand) == 0x10);
static_assert(offsetof(ScarlettAcpHalVtable, PopMessage) == 0x18);
static_assert(offsetof(ScarlettAcpHalVtable, GetNumMessages) == 0x20);
static_assert(offsetof(ScarlettAcpHalVtable, Destroy) == 0x28);
static_assert(offsetof(ScarlettAcpHalVtable, ReservedSlot6) == 0x30);
static_assert(offsetof(ScarlettAcpHalVtable, ReservedSlot11) == 0x58);

extern "C" {

using PFN_AcpHalAllocateShapeContexts = HRESULT(STDAPICALLTYPE*)(ACP_SHAPE_CONTEXTS* contextData);
#ifdef PC_ACPHAL_DESKTOP_TEST
using AcpHalFactoryObject             = IAcpHal;
#else
using AcpHalFactoryObject             = ScarlettAcpHal;
#endif
using PFN_AcpHalCreate                = HRESULT(STDAPICALLTYPE*)(AcpHalFactoryObject** acpHal);
using PFN_AcpHalReleaseShapeContexts  = HRESULT(STDAPICALLTYPE*)();
using PFN_ApuAlloc                    = HRESULT(STDAPICALLTYPE*)(void** virtualAddress,
                                                                  APU_ADDRESS* apuAddress,
                                                                  UINT32 sizeInBytes,
                                                                  UINT32 alignmentInBytes,
                                                                  UINT32 flags);
using PFN_ApuCreateHeap               = HRESULT(STDAPICALLTYPE*)(UINT32 cachedSizeInBytes,
                                                                  UINT32 nonCachedSizeInBytes);
using PFN_ApuFree                     = void(STDAPICALLTYPE*)(void* virtualAddress);
using PFN_ApuIsVirtualAddressValid    = bool(STDAPICALLTYPE*)(const void* virtualAddress,
                                                               UINT32 physicalAlignmentInBytes);
using PFN_ApuMapApuAddress            = void*(STDAPICALLTYPE*)(APU_ADDRESS apuAddress);
using PFN_ApuMapVirtualAddress        = APU_ADDRESS(STDAPICALLTYPE*)(const void* virtualAddress);
using PFN_PcCompatAudioGetSharedHost  = const void*(STDAPICALLTYPE*)(UINT32 requestedAbiVersion);

HRESULT STDAPICALLTYPE AcpHalAllocateShapeContexts(ACP_SHAPE_CONTEXTS* contextData);
HRESULT STDAPICALLTYPE AcpHalCreate(AcpHalFactoryObject** acpHal);
HRESULT STDAPICALLTYPE AcpHalReleaseShapeContexts();
HRESULT STDAPICALLTYPE ApuAlloc(void** virtualAddress,
                                APU_ADDRESS* apuAddress,
                                UINT32 sizeInBytes,
                                UINT32 alignmentInBytes,
                                UINT32 flags);
HRESULT STDAPICALLTYPE ApuCreateHeap(UINT32 cachedSizeInBytes, UINT32 nonCachedSizeInBytes);
void STDAPICALLTYPE ApuFree(void* virtualAddress);
HRESULT STDAPICALLTYPE ApuHeapGetState(ApuHeapState* state, UINT32 flags);
bool STDAPICALLTYPE ApuIsVirtualAddressValid(const void* virtualAddress,
                                             UINT32 physicalAlignmentInBytes);
void* STDAPICALLTYPE ApuMapApuAddress(APU_ADDRESS apuAddress);
APU_ADDRESS STDAPICALLTYPE ApuMapVirtualAddress(const void* virtualAddress);
const void* STDAPICALLTYPE PcCompatAudioGetSharedHost(UINT32 requestedAbiVersion);

} // extern "C"
