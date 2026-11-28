#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <unknwn.h>
#include <d3d12.h>

#include <cstdint>

// =============================================================================
// Clean-room PC-compatible Xbox Series X|S DirectStorage ABI (dstorage_xs.h)
//
// Grounded in publicly documented Microsoft GDK Xbox DirectStorage interfaces:
//   - IDStorageFactoryX / X1 / X2
//   - IDStorageFileX
//   - IDStorageStatusArrayX
//   - IDStorageQueueX / X1 / X2
//   - DStorageGetFactory
// =============================================================================

#pragma warning(push)
#pragma warning(disable : 4201) // nameless struct/union
#pragma pack(push, 16)

constexpr UINT16 DSTORAGE_MIN_QUEUE_CAPACITY = 0x80u;
constexpr UINT16 DSTORAGE_MAX_QUEUE_CAPACITY = 0x2000u;
constexpr UINT32 DSTORAGE_MAX_DESTINATION_SIZE = 0x2000000u;
constexpr UINT32 DSTORAGE_REQUEST_MAX_NAME   = 64u;

// Standard Microsoft DirectStorage HRESULT codes (facility 0x924, 0x8924xxxx)
constexpr HRESULT E_DSTORAGE_ALREADY_RUNNING               = static_cast<HRESULT>(0x89240001L);
constexpr HRESULT E_DSTORAGE_NOT_RUNNING                   = static_cast<HRESULT>(0x89240002L);
constexpr HRESULT E_DSTORAGE_INVALID_QUEUE_CAPACITY        = static_cast<HRESULT>(0x89240003L);
constexpr HRESULT E_DSTORAGE_XVD_NOT_REGISTERED            = static_cast<HRESULT>(0x89240004L);
constexpr HRESULT E_DSTORAGE_END_OF_FILE                   = static_cast<HRESULT>(0x89240007L);
constexpr HRESULT E_DSTORAGE_REQUEST_TOO_LARGE             = static_cast<HRESULT>(0x89240008L);
constexpr HRESULT E_DSTORAGE_ACCESS_VIOLATION              = static_cast<HRESULT>(0x89240009L);
constexpr HRESULT E_DSTORAGE_FILE_NOT_OPEN                 = static_cast<HRESULT>(0x8924000BL);
constexpr HRESULT E_DSTORAGE_RESERVED_FIELDS               = static_cast<HRESULT>(0x8924000CL);
constexpr HRESULT E_DSTORAGE_INVALID_BCPACK_MODE           = static_cast<HRESULT>(0x8924000DL);
constexpr HRESULT E_DSTORAGE_INVALID_SWIZZLE_MODE          = static_cast<HRESULT>(0x8924000EL);
constexpr HRESULT E_DSTORAGE_INVALID_DESTINATION_SIZE      = static_cast<HRESULT>(0x8924000FL);
constexpr HRESULT E_DSTORAGE_QUEUE_CLOSED                  = static_cast<HRESULT>(0x89240010L);
constexpr HRESULT E_DSTORAGE_TOO_MANY_QUEUES               = static_cast<HRESULT>(0x89240012L);
constexpr HRESULT E_DSTORAGE_INVALID_QUEUE_PRIORITY        = static_cast<HRESULT>(0x89240013L);
constexpr HRESULT E_DSTORAGE_TOO_MANY_FILES                = static_cast<HRESULT>(0x89240014L);
constexpr HRESULT E_DSTORAGE_INDEX_BOUND                   = static_cast<HRESULT>(0x89240015L);
constexpr HRESULT E_DSTORAGE_IO_TIMEOUT                    = static_cast<HRESULT>(0x89240016L);
constexpr HRESULT E_DSTORAGE_INVALID_FILE_HANDLE           = static_cast<HRESULT>(0x89240017L);
constexpr HRESULT E_DSTORAGE_INVALID_FILE_OFFSET           = static_cast<HRESULT>(0x8924001AL);
constexpr HRESULT E_DSTORAGE_INVALID_SOURCE_TYPE           = static_cast<HRESULT>(0x8924001BL);
constexpr HRESULT E_DSTORAGE_INVALID_INTERMEDIATE_SIZE     = static_cast<HRESULT>(0x8924001CL);
constexpr HRESULT E_DSTORAGE_STAGING_BUFFER_LOCKED         = static_cast<HRESULT>(0x8924001FL);
constexpr HRESULT E_DSTORAGE_INVALID_STAGING_BUFFER_SIZE   = static_cast<HRESULT>(0x89240020L);
constexpr HRESULT E_DSTORAGE_STAGING_BUFFER_TOO_SMALL      = static_cast<HRESULT>(0x89240021L);
constexpr HRESULT E_DSTORAGE_INVALID_FENCE                 = static_cast<HRESULT>(0x89240022L);
constexpr HRESULT E_DSTORAGE_INVALID_STATUS_ARRAY          = static_cast<HRESULT>(0x89240023L);
constexpr HRESULT E_DSTORAGE_INVALID_MEMORY_QUEUE_PRIORITY = static_cast<HRESULT>(0x89240024L);

// Decompression-specific HRESULT codes
constexpr HRESULT E_DSTORAGE_DECOMPRESSION_ERROR           = static_cast<HRESULT>(0x89240030L);
constexpr HRESULT E_DSTORAGE_ZLIB_BAD_HEADER               = static_cast<HRESULT>(0x89240031L);
constexpr HRESULT E_DSTORAGE_ZLIB_BAD_DATA                 = static_cast<HRESULT>(0x89240032L);
constexpr HRESULT E_DSTORAGE_ZLIB_PARITY_FAIL              = static_cast<HRESULT>(0x89240033L);
constexpr HRESULT E_DSTORAGE_BCPACK_BAD_HEADER             = static_cast<HRESULT>(0x89240034L);
constexpr HRESULT E_DSTORAGE_BCPACK_BAD_DATA               = static_cast<HRESULT>(0x89240035L);
constexpr HRESULT E_DSTORAGE_BCPACK_UNSUPPORTED_HW_CODEC   = static_cast<HRESULT>(0x89240036L);
constexpr HRESULT E_DSTORAGE_COMPRESSED_DATA_TOO_LARGE     = static_cast<HRESULT>(0x89240039L);

// =============================================================================
// Enumerations (Microsoft GDK dstorage_xs.h)
// =============================================================================

enum DSTORAGE_PRIORITY : INT8 {
    DSTORAGE_PRIORITY_LOW      = -1,
    DSTORAGE_PRIORITY_NORMAL   = 0,
    DSTORAGE_PRIORITY_HIGH     = 1,
    DSTORAGE_PRIORITY_REALTIME = 2,
    DSTORAGE_PRIORITY_FIRST    = DSTORAGE_PRIORITY_LOW,
    DSTORAGE_PRIORITY_LAST     = DSTORAGE_PRIORITY_REALTIME,
    DSTORAGE_PRIORITY_COUNT    = 4
};

enum DSTORAGE_REQUEST_SOURCE_TYPE : UINT64 {
    DSTORAGE_REQUEST_SOURCE_FILE   = 0,
    DSTORAGE_REQUEST_SOURCE_MEMORY = 1
};

enum DSTORAGE_BCPACK_MODE : UINT64 {
    DSTORAGE_BCPACK_MODE_NONE = 0,
    DSTORAGE_BCPACK_MODE_BC1  = 1,
    DSTORAGE_BCPACK_MODE_BC2  = 2,
    DSTORAGE_BCPACK_MODE_BC3  = 3,
    DSTORAGE_BCPACK_MODE_BC4  = 4,
    DSTORAGE_BCPACK_MODE_BC5  = 5,
    DSTORAGE_BCPACK_MODE_BC6H = 6,
    DSTORAGE_BCPACK_MODE_BC7  = 7
};

enum DSTORAGE_SWIZZLE_MODE : UINT64 {
    DSTORAGE_SWIZZLE_MODE_NONE               = 0,
    DSTORAGE_SWIZZLE_MODE_4K_4K_8K           = 1,
    DSTORAGE_SWIZZLE_MODE_4K_4K_24K          = 2,
    DSTORAGE_SWIZZLE_MODE_4K_12K_4K_4K_8K    = 3,
    DSTORAGE_SWIZZLE_MODE_4K_12K_4K_12K      = 4,
    DSTORAGE_SWIZZLE_MODE_MAX
};

enum DSTORAGE_COMMAND_TYPE : INT32 {
    DSTORAGE_COMMAND_TYPE_NONE    = -1,
    DSTORAGE_COMMAND_TYPE_REQUEST = 0,
    DSTORAGE_COMMAND_TYPE_STATUS  = 1,
    DSTORAGE_COMMAND_TYPE_SIGNAL  = 2,
    DSTORAGE_COMMAND_TYPE_EVENT   = 3
};

enum DSTORAGE_DEBUG : UINT32 {
    DSTORAGE_DEBUG_NONE                = 0x00u,
    DSTORAGE_DEBUG_SHOW_ERRORS         = 0x01u,
    DSTORAGE_DEBUG_BREAK_ON_ERROR      = 0x02u,
    DSTORAGE_DEBUG_RECORD_OBJECT_NAMES = 0x04u
};

enum DSTORAGE_STAGING_BUFFER_SIZE : UINT32 {
    DSTORAGE_STAGING_BUFFER_SIZE_0    = 0u,
    DSTORAGE_STAGING_BUFFER_SIZE_16MB = 16u * 1024u * 1024u,
    DSTORAGE_STAGING_BUFFER_SIZE_20MB = 20u * 1024u * 1024u,
    DSTORAGE_STAGING_BUFFER_SIZE_24MB = 24u * 1024u * 1024u,
    DSTORAGE_STAGING_BUFFER_SIZE_28MB = 28u * 1024u * 1024u,
    DSTORAGE_STAGING_BUFFER_SIZE_32MB = 32u * 1024u * 1024u
};

// Forward declarations
struct IDStorageFileX;
struct IDStorageStatusArrayX;
struct IDStorageQueueX;
struct IDStorageQueueX1;
struct IDStorageQueueX2;
struct IDStorageFactoryX;
struct IDStorageFactoryX1;
struct IDStorageFactoryX2;

// =============================================================================
// Structures & Unions (Microsoft GDK dstorage_xs.h)
// =============================================================================

union DSTORAGE_QUEUE_OPTIONS {
    struct {
        UINT64 AutoSubmitDisabled : 1;
        UINT64 Reserved : 63;
    };
    UINT64 AsUINT64;
};
static_assert(sizeof(DSTORAGE_QUEUE_OPTIONS) == sizeof(UINT64));

struct DSTORAGE_QUEUE_DESC {
    DSTORAGE_REQUEST_SOURCE_TYPE SourceType;
    UINT16 Capacity;
    DSTORAGE_PRIORITY Priority;
    const CHAR* Name;
};

struct DSTORAGE_QUEUE_DESC1 {
    DSTORAGE_REQUEST_SOURCE_TYPE SourceType;
    UINT16 Capacity;
    DSTORAGE_PRIORITY Priority;
    const CHAR* Name;
    DSTORAGE_QUEUE_OPTIONS Options;
};

struct DSTORAGE_QUEUE_INFO {
    DSTORAGE_QUEUE_DESC Desc;
    UINT16 EmptySlotCount;
    UINT16 RequestCountUntilAutoSubmit;
};

struct DSTORAGE_QUEUE_INFO1 {
    DSTORAGE_QUEUE_DESC1 Desc;
    UINT16 EmptySlotCount;
    UINT16 RequestCountUntilAutoSubmit;
};

union DSTORAGE_REQUEST_OPTIONS {
    struct {
        UINT64 ZlibDecompress : 1;
        DSTORAGE_BCPACK_MODE BcpackMode : 4;
        DSTORAGE_SWIZZLE_MODE SwizzleMode : 16;
        UINT64 DestinationIsPhysicalPages : 1;
        DSTORAGE_REQUEST_SOURCE_TYPE SourceType : 1;
        UINT64 SourceIsPhysicalPages : 1;
        UINT64 Reserved : 40;
    };
    UINT64 AsUINT64;
};
static_assert(sizeof(DSTORAGE_REQUEST_OPTIONS) == sizeof(UINT64));

struct DSTORAGE_REQUEST {
    DSTORAGE_REQUEST_OPTIONS Options;
    union {
        void* Destination;
        struct {
            PULONG_PTR DestinationPageArray;
            UINT16 DestinationPageOffset;
        };
    };
    UINT32 DestinationSize;
    union {
        struct {
            IDStorageFileX* File;
            UINT64 FileOffset;
        };
        void* Source;
        struct {
            PULONG_PTR SourcePageArray;
            UINT16 SourcePageOffset;
        };
    };
    UINT32 SourceSize;
    UINT32 IntermediateSize;
    UINT64 CancellationTag;
    const CHAR* Name;
};

struct DSTORAGE_ERROR_RECORD {
    UINT32 FailureCount;
    struct {
        HRESULT HResult;
        DSTORAGE_COMMAND_TYPE CommandType;
        union {
            struct {
                DSTORAGE_REQUEST_OPTIONS Options;
                void* Destination;
                UINT32 DestinationSize;
                WCHAR Filename[MAX_PATH];
                UINT64 FileOffset;
                void* Source;
                UINT32 SourceSize;
                UINT64 CancellationTag;
                CHAR Name[DSTORAGE_REQUEST_MAX_NAME];
            } Request;
            struct {
                IDStorageStatusArrayX* StatusArray;
                UINT32 Index;
            } Status;
            struct {
                ID3D12Fence* Fence;
                UINT64 Value;
            } Signal;
            struct {
                HANDLE Handle;
            } Event;
        };
    } FirstFailure;
};

struct DSTORAGE_PRIORITY_STATS {
    UINT32 CurrentQueueCount;
    UINT32 MaxQueueCount;
    UINT32 CumulativeQueueCount;
    UINT32 TotalStatusCount;
    UINT32 TotalFenceCount;
    UINT32 PendingRequestCount;
    UINT32 TotalRequestCount;
    UINT64 TotalRequestSourceByteCount;
    UINT64 TotalRequestDestinationByteCount;
};

struct DSTORAGE_STATS {
    DSTORAGE_PRIORITY_STATS LowPriorityStats;
    DSTORAGE_PRIORITY_STATS NormalPriorityStats;
    DSTORAGE_PRIORITY_STATS HighPriorityStats;
    DSTORAGE_PRIORITY_STATS RealtimePriorityStats;
    UINT8 CurrentOpenVirtualDiskCount;
    UINT8 MaxOpenVirtualDiskCount;
    UINT32 CumulativeOpenVirtualDiskCount;
    UINT32 PendingStorageRequestCount;
    UINT32 TotalStorageRequestCount;
    UINT32 StorageRetries;
    UINT32 StorageErrors;
    UINT32 PendingDecompressionRequestCount;
    UINT32 TotalDecompressionRequestCount;
    UINT32 DecompressionErrors;
    UINT32 StagingBufferStallCount;
    UINT32 CurrentOpenFileCount;
    UINT32 MaxOpenFileCount;
    UINT32 CumulativeOpenFileCount;
    UINT32 CurrentTitleMemoryUsageBytes;
    UINT32 MaxTitleMemoryUsageBytes;
    UINT32 ErrorCount;
};

// =============================================================================
// COM Interfaces (Microsoft GDK dstorage_xs.h)
//
// Verified against Microsoft GDKX 261000 xbox/include/gen9/dstorage_xs.h.
// =============================================================================

struct __declspec(novtable) __declspec(uuid("43704f9f-27c6-4a9f-8815-d16527894df4"))
IDStorageFileX : public IUnknown {
    virtual void STDMETHODCALLTYPE Close() = 0;
    virtual HANDLE STDMETHODCALLTYPE GetHandle() = 0;
};

inline constexpr GUID XboxStorageFileXIid{
    0x43704f9fu, 0x27c6u, 0x4a9fu, {0x88u, 0x15u, 0xd1u, 0x65u, 0x27u, 0x89u, 0x4du, 0xf4u}
};

struct __declspec(novtable) __declspec(uuid("cd66d752-2786-44f7-9070-e2a6fdad3f1b"))
IDStorageStatusArrayX : public IUnknown {
    virtual bool STDMETHODCALLTYPE IsComplete(UINT32 index) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetHResult(UINT32 index) = 0;
};

inline constexpr GUID XboxStorageStatusArrayIid{
    0xcd66d752u, 0x2786u, 0x44f7u, {0x90u, 0x70u, 0xe2u, 0xa6u, 0xfdu, 0xadu, 0x3fu, 0x1bu}
};

inline constexpr GUID kLegacyPcStorageStatusArrayIid{
    0x82397587u, 0x7cd5u, 0x453bu, {0xa0u, 0x2eu, 0x31u, 0x37u, 0x9bu, 0xd6u, 0x46u, 0x56u}
};

struct __declspec(novtable) __declspec(uuid("a3f6649a-8c2c-4b3a-8b6e-10186a04b9bc"))
IDStorageQueueX : public IUnknown {
    virtual void STDMETHODCALLTYPE EnqueueRequest(_In_ const DSTORAGE_REQUEST* request) = 0;
    virtual void STDMETHODCALLTYPE EnqueueStatus(_In_ IDStorageStatusArrayX* statusArray, UINT32 index) = 0;
    virtual void STDMETHODCALLTYPE EnqueueSignal(_In_ ID3D12Fence* fence, UINT64 value) = 0;
    virtual void STDMETHODCALLTYPE Submit() = 0;
    virtual void STDMETHODCALLTYPE CancelRequestsWithTag(UINT64 mask, UINT64 value) = 0;
    virtual void STDMETHODCALLTYPE Close() = 0;
    virtual HANDLE STDMETHODCALLTYPE GetErrorEvent() = 0;
    virtual void STDMETHODCALLTYPE RetrieveErrorRecord(_Out_ DSTORAGE_ERROR_RECORD* record) = 0;
    virtual void STDMETHODCALLTYPE Query(_Out_ DSTORAGE_QUEUE_INFO* info) = 0;
};

struct __declspec(novtable) __declspec(uuid("3c02cb0c-c050-4195-99a1-a1ce94ba33c5"))
IDStorageQueueX1 : public IDStorageQueueX {
    virtual void STDMETHODCALLTYPE EnqueueSetEvent(HANDLE handle) = 0;
};

struct __declspec(novtable) __declspec(uuid("3af5c948-6297-426c-bffc-8f18959fb87b"))
IDStorageQueueX2 : public IDStorageQueueX1 {
    virtual void STDMETHODCALLTYPE Query1(_Out_ DSTORAGE_QUEUE_INFO1* info) = 0;
};

inline constexpr GUID XboxStorageQueueXIid{
    0xa3f6649au, 0x8c2cu, 0x4b3au, {0x8bu, 0x6eu, 0x10u, 0x18u, 0x6au, 0x04u, 0xb9u, 0xbcu}
};
inline constexpr GUID XboxStorageQueueX1Iid{
    0x3c02cb0cu, 0xc050u, 0x4195u, {0x99u, 0xa1u, 0xa1u, 0xceu, 0x94u, 0xbau, 0x33u, 0xc5u}
};
inline constexpr GUID XboxStorageQueueX2Iid{
    0x3af5c948u, 0x6297u, 0x426cu, {0xbfu, 0xfcu, 0x8fu, 0x18u, 0x95u, 0x9fu, 0xb8u, 0x7bu}
};

inline constexpr GUID kLegacyPcStorageQueueXIid{
    0xcfdbd83fu, 0x9e06u, 0x4fdau, {0x8eu, 0xa5u, 0x69u, 0x04u, 0x21u, 0x37u, 0xf4u, 0x9bu}
};
inline constexpr GUID kLegacyPcStorageQueueX1Iid{
    0xdd2f482cu, 0x5effu, 0x41e8u, {0x9cu, 0x9eu, 0xd2u, 0x37u, 0x4bu, 0x27u, 0x81u, 0x28u}
};
inline constexpr GUID kLegacyPcStorageQueueX2Iid{
    0xb1c9d643u, 0x3a49u, 0x44a2u, {0xb4u, 0x6fu, 0x65u, 0x36u, 0x49u, 0x47u, 0x0du, 0x18u}
};

struct __declspec(novtable) __declspec(uuid("fb3b54ac-bf82-463a-b777-73195837864d"))
IDStorageFactoryX : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateQueue(
        _In_ const DSTORAGE_QUEUE_DESC* desc,
        REFIID riid,
        _COM_Outptr_ void** ppv) = 0;
    virtual HRESULT STDMETHODCALLTYPE OpenFile(
        _In_z_ const WCHAR* path,
        REFIID riid,
        _COM_Outptr_ void** ppv) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateStatusArray(
        UINT32 capacity,
        _In_opt_ PCSTR name,
        REFIID riid,
        _COM_Outptr_ void** ppv) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCpuAffinity(UINT64 affinity) = 0;
    virtual void STDMETHODCALLTYPE SetDebugFlags(UINT32 flags) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetStagingBufferSize(UINT32 size) = 0;
};

struct __declspec(novtable) __declspec(uuid("c74c2a5b-1e43-46a5-a224-9116358e1118"))
IDStorageFactoryX1 : public IDStorageFactoryX {
    virtual void STDMETHODCALLTYPE GetStats(_Out_ DSTORAGE_STATS* stats) = 0;
};

struct __declspec(novtable) __declspec(uuid("62959d11-d45f-4884-a0a3-f7862ea243ae"))
IDStorageFactoryX2 : public IDStorageFactoryX1 {
    virtual HRESULT STDMETHODCALLTYPE CreateQueue1(
        _In_ const DSTORAGE_QUEUE_DESC1* desc,
        REFIID riid,
        _COM_Outptr_ void** ppv) = 0;
};

inline constexpr GUID XboxStorageFactoryXIid{
    0xfb3b54acu, 0xbf82u, 0x463au, {0xb7u, 0x77u, 0x73u, 0x19u, 0x58u, 0x37u, 0x86u, 0x4du}
};
inline constexpr GUID XboxStorageFactoryX1Iid{
    0xc74c2a5bu, 0x1e43u, 0x46a5u, {0xa2u, 0x24u, 0x91u, 0x16u, 0x35u, 0x8eu, 0x11u, 0x18u}
};
inline constexpr GUID XboxStorageFactoryX2Iid{
    0x62959d11u, 0xd45fu, 0x4884u, {0xa0u, 0xa3u, 0xf7u, 0x86u, 0x2eu, 0xa2u, 0x43u, 0xaeu}
};

inline constexpr GUID kLegacyPcStorageFactoryXIid{
    0x6924ea0cu, 0xc3cdu, 0x4826u, {0xb1u, 0x0au, 0xf6u, 0x4fu, 0x4eu, 0xd9u, 0x27u, 0xc1u}
};
inline constexpr GUID kLegacyPcStorageFactoryX1Iid{
    0xa7b4f1b2u, 0x3d58u, 0x4a0du, {0x9fu, 0x4eu, 0x71u, 0xc8u, 0x95u, 0xe2u, 0x3du, 0x11u}
};

using PFN_DSTORAGE_GET_FACTORY = HRESULT(WINAPI*)(REFIID riid, _COM_Outptr_ void** ppv);

extern "C" HRESULT WINAPI DStorageGetFactory(REFIID riid, _COM_Outptr_ void** ppv);

#pragma pack(pop)
#pragma warning(pop)
