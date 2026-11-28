#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <cwchar>

// Clean-room PC compatibility ABI definitions grounded in publicly documented
// Microsoft GDK / Direct3D 12.X (Xbox Series X|S) C/COM interfaces.

constexpr UINT D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS_VERSION = 1u;
constexpr UINT D3D12XBOX_MAX_SUPPORTED_CREATE_VERSION = 0x00FFFFFFu;
constexpr UINT D3D12XBOX_SCARLETT_CREATE_VERSION = 0x00020004u;

namespace pc_compat {

// Stage tags in the fixed Scarlett graphics stream. The desktop stream
// builder must use the SDK enums instead. In particular, desktop AS == 0x18.
inline constexpr UINT kScarlettGraphicsStreamMeshTag = 0x18u;          // +0x010
inline constexpr UINT kScarlettGraphicsStreamAmplificationTag = 0x17u; // +0x058

} // namespace pc_compat

inline bool ScarlettGraphicsMockEnabledUncached() noexcept
{
    wchar_t value[2]{};
    return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_MOCK", value, 2) == 1 && value[0] == L'1';
}

inline bool ScarlettGraphicsMockEnabled() noexcept
{
    // Unit/integration test binaries (*_test.exe) toggle PC_COMPAT_D3D12_MOCK at runtime
    // via SetEnvironmentVariableW inside a single DLL load. In production processes,
    // cache the value in a function-local static to eliminate PEB-lock contention.
    static const bool bypassCache = []() noexcept {
        wchar_t path[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (len < 9u || len >= MAX_PATH) {
            return false;
        }
        return _wcsicmp(path + (len - 9u), L"_test.exe") == 0;
    }();
    if (bypassCache) {
        return ScarlettGraphicsMockEnabledUncached();
    }
    static const bool cached = ScarlettGraphicsMockEnabledUncached();
    return cached;
}

constexpr UINT64 D3D12XBOX_PAGE_SIZE_4KB  = 4ULL * 1024ULL;
constexpr UINT64 D3D12XBOX_PAGE_SIZE_64KB = 64ULL * 1024ULL;
constexpr UINT64 D3D12XBOX_PAGE_SIZE_2MB  = 2ULL * 1024ULL * 1024ULL;
constexpr UINT64 D3D12XBOX_PAGE_SIZE_4MB  = 4ULL * 1024ULL * 1024ULL;

constexpr UINT64 D3D12XBOX_DEFAULT_GRAPHICS_VA_POOL_BYTES = 4ULL * 1024ULL * 1024ULL * 1024ULL;
constexpr UINT64 D3D12XBOX_DEFAULT_COMPUTE_VA_POOL_BYTES  = 1ULL * 1024ULL * 1024ULL * 1024ULL;
constexpr UINT64 D3D12XBOX_DEFAULT_SHARED_VA_POOL_BYTES   = 2ULL * 1024ULL * 1024ULL * 1024ULL;
constexpr UINT64 D3D12XBOX_MAX_SINGLE_VA_POOL_BYTES       = 64ULL * 1024ULL * 1024ULL * 1024ULL;
constexpr UINT64 D3D12XBOX_MAX_TOTAL_VA_POOL_BYTES        = 128ULL * 1024ULL * 1024ULL * 1024ULL;

constexpr UINT D3D12XBOX_DEFAULT_COMMAND_QUEUE_RING_BYTES = 256u * 1024u;
constexpr UINT D3D12XBOX_MIN_COMMAND_QUEUE_RING_BYTES     = 4u * 1024u;
constexpr UINT D3D12XBOX_MAX_COMMAND_QUEUE_RING_BYTES     = 256u * 1024u * 1024u;
constexpr UINT D3D12XBOX_MAX_SCRATCH_MEMORY_BYTES         = 512u * 1024u * 1024u;

// Standard Desktop D3D12_ROOT_SIGNATURE_FLAGS mask (bits 0..11 in Windows SDK 10.0.28000.0).
constexpr UINT D3D12XBOX_DESKTOP_ROOT_SIGNATURE_FLAGS_MASK =
    static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT) |
    static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS) |
    static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS) |
    static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS) |
    static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS) |
    static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS) |
    static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT) |
    static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE) |
    static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_DENY_AMPLIFICATION_SHADER_ROOT_ACCESS) |
    static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_DENY_MESH_SHADER_ROOT_ACCESS) |
    static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED) |
    static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED);

enum D3D12XBOX_PROCESS_DEBUG_FLAGS : UINT {
    D3D12XBOX_PROCESS_DEBUG_FLAG_NONE                         = 0x0u,
    D3D12XBOX_PROCESS_DEBUG_FLAG_DEBUG                        = 0x1u,
    D3D12XBOX_PROCESS_DEBUG_FLAG_INSTRUMENTED                 = 0x2u,
    D3D12XBOX_PROCESS_DEBUG_FLAG_ENABLE_COMMON_STATE_PROMOTION = 0x4u,
    D3D12XBOX_PROCESS_DEBUG_FLAG_VALIDATED                    = 0x8u,
    D3D12XBOX_PROCESS_DEBUG_FLAG_INSTRUMENTED_SHADER_DEBUGGING = 0x10u,
};

enum D3D12XBOX_CREATE_DEVICE_FLAGS : UINT {
    D3D12XBOX_CREATE_DEVICE_FLAG_NONE                   = 0x0u,
    D3D12XBOX_CREATE_DEVICE_FLAG_REQUIRE_SYNC_TO_VBLANK = 0x1u,
    D3D12XBOX_CREATE_DEVICE_FLAG_DISABLE_GPU_VALIDATION = 0x2u,
};

enum D3D12XBOX_VIRTUAL_MEMORY_FLAGS : UINT {
    D3D12XBOX_VIRTUAL_MEMORY_FLAG_NONE            = 0x0u,
    D3D12XBOX_VIRTUAL_MEMORY_FLAG_USE_LARGE_PAGES = 0x1u,
    D3D12XBOX_VIRTUAL_MEMORY_FLAG_ALLOW_OVERCOMMIT = 0x2u,
};

struct D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS {
    UINT Version;
    UINT Flags;
    UINT64 PageSizeBytes;
    UINT64 GraphicsVaPoolSizeBytes;
    UINT64 ComputeVaPoolSizeBytes;
    UINT64 SharedVaPoolSizeBytes;
};

struct D3D12XBOX_CREATE_DEVICE_PARAMETERS {
    UINT Version;
    D3D12XBOX_PROCESS_DEBUG_FLAGS ProcessDebugFlags;
    UINT GraphicsCommandQueueRingSizeBytes;
    UINT GraphicsScratchMemorySizeBytes;
    UINT ComputeScratchMemorySizeBytes;
    BOOL DisableGeometryShaderAllocations;
    BOOL DisableTessellationShaderAllocations;
    D3D12XBOX_CREATE_DEVICE_FLAGS CreateDeviceFlags;
    BOOL AutoDepthStencil;
    UINT Reserved[4];
};

struct D3D12XBOX_DXGI_FORMAT_INFO {
    DXGI_FORMAT InputFormat;
    DXGI_FORMAT ConcreteDesktopFormat;
    UINT BytesPerElementOrBlock;
    BOOL IsBlockCompressed;
    BOOL IsSrgb;
    BOOL IsRecognizedWorkspaceFormat;
    D3D12_FORMAT_SUPPORT1 Support1;
    D3D12_FORMAT_SUPPORT2 Support2;
};

struct ScarlettCommandQueueDesc {
    D3D12_COMMAND_LIST_TYPE type;
    D3D12_COMMAND_QUEUE_FLAGS flags;
    UINT engineOrPipeIndex;
    UINT queueIndex;
};

struct ScarlettCommandListDesc {
    D3D12_COMMAND_LIST_TYPE type;
    UINT flags;
    UINT nodeMask;
    UINT resourceBarrierBatchSize;
};

static_assert(sizeof(ScarlettCommandQueueDesc) == 16);
static_assert(sizeof(ScarlettCommandListDesc) == 16);

inline constexpr GUID kScarlettGraphicsCommandListIid{
    0xc3827890, 0x4024, 0x474c, {0x98, 0xcf, 0x64, 0x5b, 0x51, 0xdc, 0x48, 0x74}
};

// Clean-room PC compatibility device wrapper IIDs.
// Querying either IID from D3D12XboxCreateDevice returns a COM proxy implementing
// ID3D12XboxDeviceCompat (which derives from ID3D12Device and delegates all
// standard ID3D12Device methods to the real System32 Desktop ID3D12Device).
// {7D312B50-4A42-4D9E-8F1C-9E3A12D00001}
inline constexpr GUID IID_ID3D12XboxDeviceCompat = {
    0x7d312b50u, 0x4a42u, 0x4d9eu, {0x8fu, 0x1cu, 0x9eu, 0x3au, 0x12u, 0xd0u, 0x00u, 0x01u}
};

// Clean-room Xbox device compatibility alias IID.
// {7D312B50-4A42-4D9E-8F1C-9E3A12D00002}
inline constexpr GUID IID_ID3D12DeviceX = {
    0x7d312b50u, 0x4a42u, 0x4d9eu, {0x8fu, 0x1cu, 0x9eu, 0x3au, 0x12u, 0xd0u, 0x00u, 0x02u}
};

struct DECLSPEC_UUID("7D312B50-4A42-4D9E-8F1C-9E3A12D00001") DECLSPEC_NOVTABLE
ID3D12XboxDeviceCompat : public ID3D12Device {
    virtual HRESULT STDMETHODCALLTYPE GetCreateParameters(
        _Out_ D3D12XBOX_CREATE_DEVICE_PARAMETERS* pOutParams) = 0;

    virtual HRESULT STDMETHODCALLTYPE GetVirtualMemoryParameters(
        _Out_ D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS* pOutParams) = 0;

    virtual BOOL STDMETHODCALLTYPE IsWarpFallback() = 0;

    virtual D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetNegotiatedFeatureLevel() = 0;

    virtual HRESULT STDMETHODCALLTYPE ValidateXboxDxgiFormat(
        DXGI_FORMAT format,
        _Out_ D3D12XBOX_DXGI_FORMAT_INFO* pOutInfo) = 0;

    virtual HRESULT STDMETHODCALLTYPE GetDesktopDevice(
        REFIID riid,
        _COM_Outptr_ void** ppvDevice) = 0;
};

using PFN_D3D12_CONFIGURE_VIRTUAL_MEMORY_X =
    HRESULT(WINAPI*)(const D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS* pParams);

using PFN_D3D12_XBOX_CREATE_DEVICE =
    HRESULT(WINAPI*)(IUnknown* pAdapter,
                     const D3D12XBOX_CREATE_DEVICE_PARAMETERS* pParameters,
                     REFIID riid,
                     void** ppvDevice);

extern "C" {

HRESULT WINAPI D3D12ConfigureVirtualMemoryX(
    _In_opt_ const D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS* pParams);

HRESULT WINAPI D3D12XboxCreateDevice(
    _In_opt_ IUnknown* pAdapter,
    _In_opt_ const D3D12XBOX_CREATE_DEVICE_PARAMETERS* pParameters,
    _In_ REFIID riid,
    _COM_Outptr_ void** ppvDevice);

} // extern "C"
