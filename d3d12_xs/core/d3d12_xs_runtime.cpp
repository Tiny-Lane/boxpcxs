#include "d3d12_xs_internal.h"
#include "dred_dump_common.h"
#include "../scarlett_resource_format_policy.h"
#include "../../common/runtime_context.h"

#include <csignal>
#include <cstdarg>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <tlhelp32.h>
#include <winreg.h>

namespace pc_compat::d3d12_internal {

void DumpDeviceRemovedForensics(ID3D12Device* dev, const char* contextTag) noexcept;

namespace {

HRESULT LastWin32Failure() noexcept
{
    const DWORD error = GetLastError();
    return HRESULT_FROM_WIN32(error == ERROR_SUCCESS ? ERROR_GEN_FAILURE : error);
}

struct PinnedModuleResult {
    HRESULT status = E_FAIL;
    HMODULE module = nullptr;
};

PinnedModuleResult LoadSystem32PinnedModule(const wchar_t* dllFileName) noexcept
{
    wchar_t path[MAX_PATH];
    const UINT sysDirLen = GetSystemDirectoryW(path, ARRAYSIZE(path));
    if (sysDirLen == 0) {
        return {LastWin32Failure(), nullptr};
    }

    const size_t nameLen = std::wcslen(dllFileName);
    // Need space for backslash, dllFileName, and terminating NUL.
    if (static_cast<size_t>(sysDirLen) + 1u + nameLen + 1u > ARRAYSIZE(path)) {
        return {HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER), nullptr};
    }

    path[sysDirLen] = L'\\';
    std::wmemcpy(path + sysDirLen + 1u, dllFileName, nameLen + 1u);

    const HMODULE loaded = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!loaded) {
        return {LastWin32Failure(), nullptr};
    }

    // Pin System32 module because returned Desktop D3D12/DXGI COM objects can outlive d3d12_xs.dll.
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(loaded),
            &pinned)) {
        const HRESULT err = LastWin32Failure();
        FreeLibrary(loaded);
        return {err, nullptr};
    }
    FreeLibrary(loaded);
    return {S_OK, pinned};
}

DesktopRuntime LoadDesktopRuntime() noexcept
{
    DesktopRuntime rt{};

    const PinnedModuleResult d3d12 = LoadSystem32PinnedModule(L"d3d12.dll");
    rt.d3d12LoadStatus = d3d12.status;
    if (SUCCEEDED(d3d12.status) && d3d12.module) {
        rt.serializeRootSignature = std::bit_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
            GetProcAddress(d3d12.module, "D3D12SerializeVersionedRootSignature"));
        rt.createRootSignatureDeserializer = std::bit_cast<PFN_D3D12_CREATE_ROOT_SIGNATURE_DESERIALIZER>(
            GetProcAddress(d3d12.module, "D3D12CreateRootSignatureDeserializer"));
        rt.createVersionedRootSignatureDeserializer = std::bit_cast<PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER>(
            GetProcAddress(d3d12.module, "D3D12CreateVersionedRootSignatureDeserializer"));
        rt.createDevice = std::bit_cast<PFN_D3D12_CREATE_DEVICE>(
            GetProcAddress(d3d12.module, "D3D12CreateDevice"));
        rt.getDebugInterface = std::bit_cast<PFN_D3D12_GET_DEBUG_INTERFACE>(
            GetProcAddress(d3d12.module, "D3D12GetDebugInterface"));
    }

    const PinnedModuleResult dxgi = LoadSystem32PinnedModule(L"dxgi.dll");
    rt.dxgiLoadStatus = dxgi.status;
    if (SUCCEEDED(dxgi.status) && dxgi.module) {
        rt.createDxgiFactory2 = std::bit_cast<PFN_CREATE_DXGI_FACTORY_2>(
            GetProcAddress(dxgi.module, "CreateDXGIFactory2"));
        rt.createDxgiFactory1 = std::bit_cast<PFN_CREATE_DXGI_FACTORY_1>(
            GetProcAddress(dxgi.module, "CreateDXGIFactory1"));
    }

    return rt;
}

// ---------------------------------------------------------------------------
// Verified Workspace DXGI Format Mapping (aligned with ttdb_texture_db.cpp)
// ---------------------------------------------------------------------------

static_assert(DXGI_FORMAT_R16G16B16A16_FLOAT == 10);
static_assert(DXGI_FORMAT_R16G16B16A16_UNORM == 11);
static_assert(DXGI_FORMAT_R10G10B10A2_UNORM == 24);
static_assert(DXGI_FORMAT_R8G8B8A8_UNORM == 28);
static_assert(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB == 29);
static_assert(DXGI_FORMAT_R16G16_FLOAT == 34);
static_assert(DXGI_FORMAT_R32_FLOAT == 41);
static_assert(DXGI_FORMAT_R8G8_UNORM == 49);
static_assert(DXGI_FORMAT_R16_FLOAT == 54);
static_assert(DXGI_FORMAT_R16_UNORM == 56);
static_assert(DXGI_FORMAT_R8_UNORM == 61);
static_assert(DXGI_FORMAT_A8_UNORM == 65);
static_assert(DXGI_FORMAT_BC1_UNORM == 71);
static_assert(DXGI_FORMAT_BC1_UNORM_SRGB == 72);
static_assert(DXGI_FORMAT_BC2_TYPELESS == 73);
static_assert(DXGI_FORMAT_BC2_UNORM == 74);
static_assert(DXGI_FORMAT_BC2_UNORM_SRGB == 75);
static_assert(DXGI_FORMAT_BC3_UNORM == 77);
static_assert(DXGI_FORMAT_BC3_UNORM_SRGB == 78);
static_assert(DXGI_FORMAT_BC4_UNORM == 80);
static_assert(DXGI_FORMAT_BC4_SNORM == 81);
static_assert(DXGI_FORMAT_BC5_UNORM == 83);
static_assert(DXGI_FORMAT_BC5_SNORM == 84);
static_assert(DXGI_FORMAT_B8G8R8A8_UNORM == 87);
static_assert(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB == 91);
static_assert(DXGI_FORMAT_BC6H_UF16 == 95);
static_assert(DXGI_FORMAT_BC6H_SF16 == 96);
static_assert(DXGI_FORMAT_BC7_UNORM == 98);
static_assert(DXGI_FORMAT_BC7_UNORM_SRGB == 99);

void PopulateWorkspaceDxgiFormatMetadata(
    DXGI_FORMAT format,
    D3D12XBOX_DXGI_FORMAT_INFO& outInfo) noexcept
{
    struct FormatMeta {
        DXGI_FORMAT fmt;
        DXGI_FORMAT concrete;
        UINT bytes;
        BOOL bc;
        BOOL srgb;
    };
    static constexpr FormatMeta kFormats[] = {
        {DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM, 8u, TRUE, FALSE},
        {DXGI_FORMAT_BC1_UNORM_SRGB, DXGI_FORMAT_BC1_UNORM_SRGB, 8u, TRUE, TRUE},
        {DXGI_FORMAT_BC2_TYPELESS, DXGI_FORMAT_BC2_UNORM, 16u, TRUE, FALSE},
        {DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC2_UNORM, 16u, TRUE, FALSE},
        {DXGI_FORMAT_BC2_UNORM_SRGB, DXGI_FORMAT_BC2_UNORM_SRGB, 16u, TRUE, TRUE},
        {DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC3_UNORM, 16u, TRUE, FALSE},
        {DXGI_FORMAT_BC3_UNORM_SRGB, DXGI_FORMAT_BC3_UNORM_SRGB, 16u, TRUE, TRUE},
        {DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_UNORM, 8u, TRUE, FALSE},
        {DXGI_FORMAT_BC4_SNORM, DXGI_FORMAT_BC4_SNORM, 8u, TRUE, FALSE},
        {DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_BC5_UNORM, 16u, TRUE, FALSE},
        {DXGI_FORMAT_BC5_SNORM, DXGI_FORMAT_BC5_SNORM, 16u, TRUE, FALSE},
        {DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_BC6H_UF16, 16u, TRUE, FALSE},
        {DXGI_FORMAT_BC6H_SF16, DXGI_FORMAT_BC6H_SF16, 16u, TRUE, FALSE},
        {DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_UNORM, 16u, TRUE, FALSE},
        {DXGI_FORMAT_BC7_UNORM_SRGB, DXGI_FORMAT_BC7_UNORM_SRGB, 16u, TRUE, TRUE},
        {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, 8u, FALSE, FALSE},
        {DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM, 8u, FALSE, FALSE},
        {DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM, 4u, FALSE, FALSE},
        {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 4u, FALSE, FALSE},
        {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 4u, FALSE, TRUE},
        {DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_FLOAT, 4u, FALSE, FALSE},
        {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_FLOAT, 4u, FALSE, FALSE},
        {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM, 4u, FALSE, FALSE},
        {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, 4u, FALSE, TRUE},
        {DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_UNORM, 2u, FALSE, FALSE},
        {DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_FLOAT, 2u, FALSE, FALSE},
        {DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_UNORM, 2u, FALSE, FALSE},
        {DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM, 1u, FALSE, FALSE},
        {DXGI_FORMAT_A8_UNORM, DXGI_FORMAT_A8_UNORM, 1u, FALSE, FALSE},
    };
    outInfo = {};
    outInfo.InputFormat = format;
    outInfo.ConcreteDesktopFormat = format;
    for (const auto& m : kFormats) {
        if (m.fmt == format) {
            outInfo.ConcreteDesktopFormat = m.concrete;
            outInfo.BytesPerElementOrBlock = m.bytes;
            outInfo.IsBlockCompressed = m.bc;
            outInfo.IsSrgb = m.srgb;
            outInfo.IsRecognizedWorkspaceFormat = TRUE;
            return;
        }
    }
    outInfo.IsRecognizedWorkspaceFormat = FALSE;
}

} // namespace

// ---------------------------------------------------------------------------
// Desktop Runtime Loading & Cross-TU Utilities
// ---------------------------------------------------------------------------

const DesktopRuntime& Runtime() noexcept
{
    static const DesktopRuntime runtime = LoadDesktopRuntime();
    return runtime;
}

DXGI_FORMAT ResolveFeatureQueryFormat(DXGI_FORMAT format, bool forDepthStencil, bool forUav) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        return DXGI_FORMAT_UNKNOWN;
    default:
        return pc_compat::ResolveScarlettQueryFormat(format, forDepthStencil, forUav);
    }
}

DXGI_FORMAT TranslateScarlettFormatToDesktop(DXGI_FORMAT format, ScarlettFormatUse use) noexcept
{
    static_assert(static_cast<int>(ScarlettFormatUse::Resource) == static_cast<int>(pc_compat::ScarlettFormatUse::Resource) &&
                  static_cast<int>(ScarlettFormatUse::RenderTarget) == static_cast<int>(pc_compat::ScarlettFormatUse::RenderTarget) &&
                  static_cast<int>(ScarlettFormatUse::DepthStencil) == static_cast<int>(pc_compat::ScarlettFormatUse::DepthStencil) &&
                  static_cast<int>(ScarlettFormatUse::ShaderResource) == static_cast<int>(pc_compat::ScarlettFormatUse::ShaderResource) &&
                  static_cast<int>(ScarlettFormatUse::UnorderedAccess) == static_cast<int>(pc_compat::ScarlettFormatUse::UnorderedAccess));
    return pc_compat::TranslateScarlettFormatToDesktop(format, static_cast<pc_compat::ScarlettFormatUse>(use));
}

void MarkScarlettClearResource(IUnknown* object)
{
    ComPtr<ID3D12Resource> resource;
    if (object && SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(resource.GetAddressOf())))) {
        // The clear tracker consumes this marker on the native resource. Title
        // private data now lives on the logical wrapper, including lazy objects.
        if (auto proxy = ScarlettResource::AcquireFromResource(resource.Get())) {
            resource = proxy->AcquireNativeIfMaterialized();
        }
        const UINT tag = 1;
        if (resource) resource->SetPrivateData(kScarlettClearRestoreCommon, sizeof(tag), &tag);
    }
}

bool IsWritableCompletionQword(UINT64 resolvedAddress) noexcept
{
    return FastQueryWritableCompletionQword(resolvedAddress);
}

// ---------------------------------------------------------------------------
// COM Proxy Wrapper for Xbox-Specific Device IIDs
// ---------------------------------------------------------------------------

XboxDeviceProxy::XboxDeviceProxy(
    ComPtr<ID3D12Device> desktopDevice,
    const D3D12XBOX_CREATE_DEVICE_PARAMETERS& createParams,
    const D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS& vmParams,
    D3D_FEATURE_LEVEL negotiatedLevel,
    bool isWarpFallback) noexcept
    : refCount_(1u)
    , realDevice_(std::move(desktopDevice))
    , createParams_(createParams)
    , vmParams_(vmParams)
    , negotiatedLevel_(negotiatedLevel)
    , isWarpFallback_(isWarpFallback)
{
}

// IUnknown
HRESULT STDMETHODCALLTYPE XboxDeviceProxy::QueryInterface(REFIID riid, void** ppvObject)
{
    if (!ppvObject) {
        return E_POINTER;
    }
    *ppvObject = nullptr;

    if (IsEqualIID(riid, __uuidof(IUnknown)) ||
        IsEqualIID(riid, __uuidof(ID3D12Object)) ||
        IsEqualIID(riid, __uuidof(ID3D12Device)) ||
        IsEqualIID(riid, IID_ID3D12XboxDeviceCompat) ||
        IsEqualIID(riid, IID_ID3D12DeviceX)) {
        *ppvObject = static_cast<ID3D12XboxDeviceCompat*>(this);
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE XboxDeviceProxy::AddRef()
{
    return refCount_.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

ULONG STDMETHODCALLTYPE XboxDeviceProxy::Release()
{
    const ULONG remaining = refCount_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
    if (remaining == 0u) {
        delete this;
    }
    return remaining;
}

// ID3D12Object / ID3D12Device pure passthrough forwarding to realDevice_
#define XDP_FWD(Ret, Name, Params, Args) \
    Ret STDMETHODCALLTYPE XboxDeviceProxy::Name Params { return realDevice_->Name Args; }
#define XDP_FWD_VOID(Name, Params, Args) \
    void STDMETHODCALLTYPE XboxDeviceProxy::Name Params { realDevice_->Name Args; }

XDP_FWD(HRESULT, GetPrivateData, (REFGUID guid, UINT* pDataSize, void* pData), (guid, pDataSize, pData))
XDP_FWD(HRESULT, SetPrivateData, (REFGUID guid, UINT DataSize, const void* pData), (guid, DataSize, pData))
XDP_FWD(HRESULT, SetPrivateDataInterface, (REFGUID guid, const IUnknown* pData), (guid, pData))
XDP_FWD(HRESULT, SetName, (LPCWSTR Name), (Name))
XDP_FWD(UINT, GetNodeCount, (), ())
XDP_FWD(HRESULT, CreateCommandQueue, (const D3D12_COMMAND_QUEUE_DESC* pDesc, REFIID riid, void** ppCommandQueue), (pDesc, riid, ppCommandQueue))
XDP_FWD(HRESULT, CreateCommandAllocator, (D3D12_COMMAND_LIST_TYPE type, REFIID riid, void** ppCommandAllocator), (type, riid, ppCommandAllocator))
XDP_FWD(HRESULT, CreateGraphicsPipelineState, (const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pDesc, REFIID riid, void** ppPipelineState), (pDesc, riid, ppPipelineState))
XDP_FWD(HRESULT, CreateComputePipelineState, (const D3D12_COMPUTE_PIPELINE_STATE_DESC* pDesc, REFIID riid, void** ppPipelineState), (pDesc, riid, ppPipelineState))
XDP_FWD(HRESULT, CreateCommandList, (UINT nodeMask, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator* pCommandAllocator, ID3D12PipelineState* pInitialState, REFIID riid, void** ppCommandList), (nodeMask, type, pCommandAllocator, pInitialState, riid, ppCommandList))
XDP_FWD(HRESULT, CheckFeatureSupport, (D3D12_FEATURE Feature, void* pFeatureSupportData, UINT FeatureSupportDataSize), (Feature, pFeatureSupportData, FeatureSupportDataSize))
XDP_FWD(HRESULT, CreateDescriptorHeap, (const D3D12_DESCRIPTOR_HEAP_DESC* pDescriptorHeapDesc, REFIID riid, void** ppvHeap), (pDescriptorHeapDesc, riid, ppvHeap))
XDP_FWD(UINT, GetDescriptorHandleIncrementSize, (D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapType), (DescriptorHeapType))
XDP_FWD(HRESULT, CreateRootSignature, (UINT nodeMask, const void* pBlobWithRootSignature, SIZE_T blobLengthInBytes, REFIID riid, void** ppvRootSignature), (nodeMask, pBlobWithRootSignature, blobLengthInBytes, riid, ppvRootSignature))
XDP_FWD_VOID(CreateConstantBufferView, (const D3D12_CONSTANT_BUFFER_VIEW_DESC* pDesc, D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor), (pDesc, DestDescriptor))
XDP_FWD_VOID(CreateShaderResourceView, (ID3D12Resource* pResource, const D3D12_SHADER_RESOURCE_VIEW_DESC* pDesc, D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor), (pResource, pDesc, DestDescriptor))
XDP_FWD_VOID(CreateUnorderedAccessView, (ID3D12Resource* pResource, ID3D12Resource* pCounterResource, const D3D12_UNORDERED_ACCESS_VIEW_DESC* pDesc, D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor), (pResource, pCounterResource, pDesc, DestDescriptor))
XDP_FWD_VOID(CreateRenderTargetView, (ID3D12Resource* pResource, const D3D12_RENDER_TARGET_VIEW_DESC* pDesc, D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor), (pResource, pDesc, DestDescriptor))
XDP_FWD_VOID(CreateDepthStencilView, (ID3D12Resource* pResource, const D3D12_DEPTH_STENCIL_VIEW_DESC* pDesc, D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor), (pResource, pDesc, DestDescriptor))
XDP_FWD_VOID(CreateSampler, (const D3D12_SAMPLER_DESC* pDesc, D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor), (pDesc, DestDescriptor))
XDP_FWD_VOID(CopyDescriptors, (UINT NumDestDescriptorRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* pDestDescriptorRangeStarts, const UINT* pDestDescriptorRangeSizes, UINT NumSrcDescriptorRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* pSrcDescriptorRangeStarts, const UINT* pSrcDescriptorRangeSizes, D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapsType), (NumDestDescriptorRanges, pDestDescriptorRangeStarts, pDestDescriptorRangeSizes, NumSrcDescriptorRanges, pSrcDescriptorRangeStarts, pSrcDescriptorRangeSizes, DescriptorHeapsType))
XDP_FWD_VOID(CopyDescriptorsSimple, (UINT NumDescriptors, D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptorRangeStart, D3D12_CPU_DESCRIPTOR_HANDLE SrcDescriptorRangeStart, D3D12_DESCRIPTOR_HEAP_TYPE DescriptorHeapsType), (NumDescriptors, DestDescriptorRangeStart, SrcDescriptorRangeStart, DescriptorHeapsType))
XDP_FWD(D3D12_RESOURCE_ALLOCATION_INFO, GetResourceAllocationInfo, (UINT visibleMask, UINT numResourceDescs, const D3D12_RESOURCE_DESC* pResourceDescs), (visibleMask, numResourceDescs, pResourceDescs))
XDP_FWD(D3D12_HEAP_PROPERTIES, GetCustomHeapProperties, (UINT nodeMask, D3D12_HEAP_TYPE heapType), (nodeMask, heapType))
XDP_FWD(HRESULT, CreateCommittedResource, (const D3D12_HEAP_PROPERTIES* pHeapProperties, D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC* pDesc, D3D12_RESOURCE_STATES InitialResourceState, const D3D12_CLEAR_VALUE* pOptimizedClearValue, REFIID riidResource, void** ppvResource), (pHeapProperties, HeapFlags, pDesc, InitialResourceState, pOptimizedClearValue, riidResource, ppvResource))
XDP_FWD(HRESULT, CreateHeap, (const D3D12_HEAP_DESC* pDesc, REFIID riid, void** ppvHeap), (pDesc, riid, ppvHeap))
XDP_FWD(HRESULT, CreatePlacedResource, (ID3D12Heap* pHeap, UINT64 HeapOffset, const D3D12_RESOURCE_DESC* pDesc, D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE* pOptimizedClearValue, REFIID riid, void** ppvResource), (pHeap, HeapOffset, pDesc, InitialState, pOptimizedClearValue, riid, ppvResource))
XDP_FWD(HRESULT, CreateReservedResource, (const D3D12_RESOURCE_DESC* pDesc, D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE* pOptimizedClearValue, REFIID riid, void** ppvResource), (pDesc, InitialState, pOptimizedClearValue, riid, ppvResource))
XDP_FWD(HRESULT, CreateSharedHandle, (ID3D12DeviceChild* pObject, const SECURITY_ATTRIBUTES* pAttributes, DWORD Access, LPCWSTR Name, HANDLE* pHandle), (pObject, pAttributes, Access, Name, pHandle))
XDP_FWD(HRESULT, OpenSharedHandle, (HANDLE NTHandle, REFIID riid, void** ppvObj), (NTHandle, riid, ppvObj))
XDP_FWD(HRESULT, OpenSharedHandleByName, (LPCWSTR Name, DWORD Access, HANDLE* pNTHandle), (Name, Access, pNTHandle))
XDP_FWD(HRESULT, MakeResident, (UINT NumObjects, ID3D12Pageable* const* ppObjects), (NumObjects, ppObjects))
XDP_FWD(HRESULT, Evict, (UINT NumObjects, ID3D12Pageable* const* ppObjects), (NumObjects, ppObjects))
XDP_FWD(HRESULT, CreateFence, (UINT64 InitialValue, D3D12_FENCE_FLAGS Flags, REFIID riid, void** ppFence), (InitialValue, Flags, riid, ppFence))
XDP_FWD(HRESULT, GetDeviceRemovedReason, (), ())
XDP_FWD_VOID(GetCopyableFootprints, (const D3D12_RESOURCE_DESC* pResourceDesc, UINT FirstSubresource, UINT NumSubresources, UINT64 BaseOffset, D3D12_PLACED_SUBRESOURCE_FOOTPRINT* pLayouts, UINT* pNumRows, UINT64* pRowSizeInBytes, UINT64* pTotalBytes), (pResourceDesc, FirstSubresource, NumSubresources, BaseOffset, pLayouts, pNumRows, pRowSizeInBytes, pTotalBytes))
XDP_FWD(HRESULT, CreateQueryHeap, (const D3D12_QUERY_HEAP_DESC* pDesc, REFIID riid, void** ppvHeap), (pDesc, riid, ppvHeap))
XDP_FWD(HRESULT, SetStablePowerState, (BOOL Enable), (Enable))
XDP_FWD(HRESULT, CreateCommandSignature, (const D3D12_COMMAND_SIGNATURE_DESC* pDesc, ID3D12RootSignature* pRootSignature, REFIID riid, void** ppvCommandSignature), (pDesc, pRootSignature, riid, ppvCommandSignature))
XDP_FWD_VOID(GetResourceTiling, (ID3D12Resource* pTiledResource, UINT* pNumTilesForEntireResource, D3D12_PACKED_MIP_INFO* pPackedMipDesc, D3D12_TILE_SHAPE* pStandardTileShapeForNonPackedMips, UINT* pNumSubresourceTilings, UINT FirstSubresourceTilingToGet, D3D12_SUBRESOURCE_TILING* pSubresourceTilingsForNonPackedMips), (pTiledResource, pNumTilesForEntireResource, pPackedMipDesc, pStandardTileShapeForNonPackedMips, pNumSubresourceTilings, FirstSubresourceTilingToGet, pSubresourceTilingsForNonPackedMips))
XDP_FWD(LUID, GetAdapterLuid, (), ())

#undef XDP_FWD
#undef XDP_FWD_VOID

// ID3D12XboxDeviceCompat
HRESULT STDMETHODCALLTYPE XboxDeviceProxy::GetCreateParameters(
    D3D12XBOX_CREATE_DEVICE_PARAMETERS* pOutParams)
{
    if (!pOutParams) {
        return E_POINTER;
    }
    *pOutParams = createParams_;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::GetVirtualMemoryParameters(
    D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS* pOutParams)
{
    if (!pOutParams) {
        return E_POINTER;
    }
    *pOutParams = vmParams_;
    return S_OK;
}

BOOL STDMETHODCALLTYPE XboxDeviceProxy::IsWarpFallback()
{
    return isWarpFallback_ ? TRUE : FALSE;
}

D3D_FEATURE_LEVEL STDMETHODCALLTYPE XboxDeviceProxy::GetNegotiatedFeatureLevel()
{
    return negotiatedLevel_;
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::ValidateXboxDxgiFormat(
    DXGI_FORMAT format,
    D3D12XBOX_DXGI_FORMAT_INFO* pOutInfo)
{
    if (!pOutInfo) {
        return E_POINTER;
    }

    PopulateWorkspaceDxgiFormatMetadata(format, *pOutInfo);
    if (pOutInfo->ConcreteDesktopFormat == DXGI_FORMAT_UNKNOWN) {
        return E_INVALIDARG;
    }

    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
    support.Format = pOutInfo->ConcreteDesktopFormat;
    const HRESULT hr = realDevice_->CheckFeatureSupport(
        D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support));
    if (SUCCEEDED(hr)) {
        pOutInfo->Support1 = support.Support1;
        pOutInfo->Support2 = support.Support2;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE XboxDeviceProxy::GetDesktopDevice(REFIID riid, void** ppvDevice)
{
    if (!ppvDevice) {
        return E_POINTER;
    }
    *ppvDevice = nullptr;
    return realDevice_->QueryInterface(riid, ppvDevice);
}

// ---------------------------------------------------------------------------
// CachedDeviceFeatures
// ---------------------------------------------------------------------------

namespace {

struct CachedDeviceFeaturesPod {
    LUID adapterLuid{};
    bool depthBoundsSupported = false;
    bool isUma = false;
    bool isCacheCoherentUma = false;
    bool gpuUploadHeapSupported = false;
    UINT64 dedicatedVideoMemoryBytes = 0ull;
    UINT64 sharedSystemMemoryBytes = 0ull;
    D3D12_VARIABLE_SHADING_RATE_TIER vrsTier = D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED;
    bool vrsAdditionalShadingRates = false;
    bool vrsSumCombinerSupported = false;
    bool valid = false;
};

std::atomic<LONG> g_crashLoggedOnce{0};
std::atomic<LONG> g_inUnhandledCrashFilter{0};
std::atomic<LPTOP_LEVEL_EXCEPTION_FILTER> g_prevUnhandledCrashFilter{nullptr};
std::atomic<ID3D12Device*> g_primaryDesktopDeviceForCrash{nullptr};
std::atomic<uint32_t> g_dredDumpCount{0u};
std::atomic<LONG> g_dredDumpInProgress{0};

void AppendCrashFmt(char* buf, size_t cap, size_t& pos, const char* fmt, ...) noexcept
{
    if (!buf || cap == 0u || pos + 1u >= cap || !fmt) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    const int n = std::vsnprintf(buf + pos, cap - pos, fmt, args);
    va_end(args);
    if (n > 0) {
        const size_t avail = cap - 1u - pos;
        const size_t adv = static_cast<size_t>(n);
        pos += (adv < avail) ? adv : avail;
    }
}

__declspec(noinline) bool SafeQueryDeviceRemovedReason(ID3D12Device* dev, HRESULT* outReason) noexcept
{
    if (!dev || !outReason) {
        return false;
    }
    __try {
        *outReason = dev->GetDeviceRemovedReason();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outReason = E_FAIL;
        return false;
    }
}

struct DredReportSink {
    HANDLE fileHandle = INVALID_HANDLE_VALUE;
    char buf[2048]{};
    size_t pos = 0u;

    void WriteRaw(const char* text, size_t len) noexcept
    {
        if (fileHandle != INVALID_HANDLE_VALUE) {
            DWORD written = 0u;
            WriteFile(fileHandle, text, static_cast<DWORD>(len), &written, nullptr);
        }
        OutputDebugStringA(text);
    }

    void Flush() noexcept
    {
        if (pos == 0u) return;
        buf[pos] = '\0';
        WriteRaw(buf, pos);
        pos = 0u;
    }

    void AppendBytes(const char* text, size_t len) noexcept
    {
        if (!text || len == 0u) return;
        if (len >= sizeof(buf) - 1u) {
            Flush();
            WriteRaw(text, len);
            return;
        }
        if (pos + len >= sizeof(buf) - 1u) Flush();
        std::memcpy(buf + pos, text, len);
        pos += len;
        buf[pos] = '\0';
    }

    void AppendFmt(const char* fmt, ...) noexcept
    {
        if (!fmt) return;
        char line[1536]{};
        va_list args;
        va_start(args, fmt);
        const int n = std::vsnprintf(line, sizeof(line), fmt, args);
        va_end(args);
        if (n > 0) {
            AppendBytes(line, (static_cast<size_t>(n) < sizeof(line) - 1u)
                                  ? static_cast<size_t>(n) : (sizeof(line) - 1u));
        }
    }
};

#if defined(__ID3D12InfoQueue_INTERFACE_DEFINED__)
const char* InfoQueueSeverityName(D3D12_MESSAGE_SEVERITY sev) noexcept
{
    switch (sev) {
    case D3D12_MESSAGE_SEVERITY_CORRUPTION: return "CORRUPTION";
    case D3D12_MESSAGE_SEVERITY_ERROR: return "ERROR";
    case D3D12_MESSAGE_SEVERITY_WARNING: return "WARNING";
    case D3D12_MESSAGE_SEVERITY_INFO: return "INFO";
    case D3D12_MESSAGE_SEVERITY_MESSAGE: return "MESSAGE";
    default: return "UNKNOWN";
    }
}

__declspec(noinline) void SafeDumpInfoQueue(ID3D12Device* dev, DredReportSink* sink) noexcept
{
    if (!dev || !sink) return;
    // Guarded by g_dredDumpInProgress so static storage avoids both heap and crash-stack pressure.
    static alignas(D3D12_MESSAGE) unsigned char s_infoQueueMsgBuf[8192]{};
    ID3D12InfoQueue* iq = nullptr;
    __try {
        const HRESULT qiHr = dev->QueryInterface(__uuidof(ID3D12InfoQueue), reinterpret_cast<void**>(&iq));
        if (FAILED(qiHr) || !iq) {
            sink->AppendFmt("INFO_QUEUE unavailable qiHr=0x%08lX\r\n", static_cast<DWORD>(qiHr));
            return;
        }
        const UINT64 totalStored = iq->GetNumStoredMessages();
        const UINT64 numAllowed = iq->GetNumStoredMessagesAllowedByRetrievalFilter();
        sink->AppendFmt("INFO_QUEUE stored=%llu allowed=%llu\r\n",
                        static_cast<unsigned long long>(totalStored),
                        static_cast<unsigned long long>(numAllowed));
        constexpr UINT64 kMaxMessages = 64ull;
        for (UINT64 i = (numAllowed > kMaxMessages) ? (numAllowed - kMaxMessages) : 0ull; i < numAllowed; ++i) {
            SIZE_T msgBytes = 0u;
            const HRESULT sizeHr = iq->GetMessage(i, nullptr, &msgBytes);
            if (FAILED(sizeHr) || msgBytes == 0u) {
                sink->AppendFmt("  msg[%llu] query-size-failed hr=0x%08lX\r\n",
                                static_cast<unsigned long long>(i), static_cast<DWORD>(sizeHr));
                continue;
            }
            if (msgBytes > sizeof(s_infoQueueMsgBuf)) {
                sink->AppendFmt("  msg[%llu] skipped-oversize bytes=%llu\r\n",
                                static_cast<unsigned long long>(i), static_cast<unsigned long long>(msgBytes));
                continue;
            }
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(s_infoQueueMsgBuf);
            const HRESULT getHr = iq->GetMessage(i, msg, &msgBytes);
            if (FAILED(getHr)) {
                sink->AppendFmt("  msg[%llu] get-failed hr=0x%08lX\r\n",
                                static_cast<unsigned long long>(i), static_cast<DWORD>(getHr));
                continue;
            }
            char descSanitized[1024]{};
            size_t outPos = 0u;
            if (msg->pDescription) {
                const size_t maxSrc = (msg->DescriptionByteLength > 0u)
                    ? msg->DescriptionByteLength : (sizeof(descSanitized) - 1u);
                for (size_t c = 0u; c < maxSrc && outPos + 1u < sizeof(descSanitized); ++c) {
                    const char ch = msg->pDescription[c];
                    if (ch == '\0') break;
                    const unsigned char uch = static_cast<unsigned char>(ch);
                    descSanitized[outPos++] = (ch == '\r' || ch == '\n' || ch == '\t')
                        ? ' ' : ((uch >= 0x20u && uch <= 0x7Eu) ? ch : '?');
                }
            }
            descSanitized[outPos] = '\0';
            sink->AppendFmt("  msg[%llu] sev=%s id=%d desc=%s\r\n",
                            static_cast<unsigned long long>(i), InfoQueueSeverityName(msg->Severity),
                            static_cast<int>(msg->ID), descSanitized);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        sink->AppendFmt("INFO_QUEUE exception caught while reading stored messages\r\n");
    }
    if (iq) {
        __try { iq->Release(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
}
#endif

__declspec(noinline) void SafeReadCrashBytes(
    UINT_PTR startAddr, size_t count, unsigned char* outBytes, bool* outValid) noexcept
{
    if (!outBytes || !outValid) return;
    for (size_t i = 0u; i < count; ++i) {
        outBytes[i] = 0u;
        outValid[i] = false;
        if (startAddr == 0u || startAddr > (static_cast<UINT_PTR>(~static_cast<UINT_PTR>(0u)) - i)) continue;
        const UINT_PTR addr = startAddr + i;
        if (addr < 0x10000u) continue;
        __try {
            outBytes[i] = *reinterpret_cast<const volatile unsigned char*>(addr);
            outValid[i] = true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            outValid[i] = false;
        }
    }
}

__declspec(noinline) size_t CaptureCrashStackFramesFromContext(
    const CONTEXT* srcCtx, UINT_PTR exceptionAddr,
    UINT_PTR* outFrames, size_t maxFrames, bool allowCurrentThreadFallback = true) noexcept
{
    size_t count = 0u;
    if (!outFrames || maxFrames == 0u) return 0u;
#if defined(_M_AMD64)
    if (srcCtx) {
        CONTEXT ctx{};
        __try {
            ctx = *srcCtx;
            if (ctx.Rip != 0ull) outFrames[count++] = static_cast<UINT_PTR>(ctx.Rip);
            else if (exceptionAddr != 0u) outFrames[count++] = exceptionAddr;
            while (count < maxFrames && ctx.Rip != 0ull) {
                const DWORD64 prevRip = ctx.Rip, prevRsp = ctx.Rsp;
                DWORD64 imageBase = 0ull;
                if (PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr)) {
                    PVOID handlerData = nullptr;
                    DWORD64 establisherFrame = 0ull;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fn, &ctx,
                                     &handlerData, &establisherFrame, nullptr);
                } else {
                    if (ctx.Rsp < 0x10000ull || (ctx.Rsp & 7ull) != 0ull) break;
                    ctx.Rip = *reinterpret_cast<const DWORD64*>(static_cast<UINT_PTR>(ctx.Rsp));
                    ctx.Rsp += 8ull;
                }
                if (ctx.Rip == 0ull || (ctx.Rip == prevRip && ctx.Rsp == prevRsp)) break;
                outFrames[count++] = static_cast<UINT_PTR>(ctx.Rip);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
#else
    (void)srcCtx;
#endif
    if (count == 0u && exceptionAddr != 0u) outFrames[count++] = exceptionAddr;
    if (allowCurrentThreadFallback && count < 2u && count < maxFrames) {
        void* bt[24]{};
        const USHORT captured = RtlCaptureStackBackTrace(
            0u, static_cast<ULONG>((std::min)(maxFrames, std::size(bt))), bt, nullptr);
        for (USHORT i = 0u; i < captured && count < maxFrames; ++i) {
            const UINT_PTR pc = reinterpret_cast<UINT_PTR>(bt[i]);
            if (pc != 0u && (count == 0u || outFrames[count - 1u] != pc)) outFrames[count++] = pc;
        }
    }
    return count;
}

HMODULE FormatModuleAddr(void* addr, char* out, size_t outSize) noexcept
{
    HMODULE mod = nullptr;
    if (addr && GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(addr), &mod) && mod) {
        char path[MAX_PATH]{};
        const DWORD n = GetModuleFileNameA(mod, path, MAX_PATH);
        const char* baseName = path;
        if (n > 0u) {
            for (DWORD i = n; i > 0u; --i) {
                if (path[i - 1u] == '\\' || path[i - 1u] == '/') {
                    baseName = path + i;
                    break;
                }
            }
        }
        const UINT64 rva = reinterpret_cast<UINT_PTR>(addr) - reinterpret_cast<UINT_PTR>(mod);
        std::snprintf(out, outSize, "%s+0x%llX (0x%p)", baseName, static_cast<unsigned long long>(rva), addr);
    } else {
        std::snprintf(out, outSize, "<unknown> (0x%p)", addr);
    }
    return mod;
}

__declspec(noinline) size_t CaptureRemoteThreadStackFrames(
    HANDLE hThread, UINT_PTR* outFrames, size_t maxFrames) noexcept
{
    if (!hThread || !outFrames || maxFrames == 0u) {
        return 0u;
    }
    if (SuspendThread(hThread) == static_cast<DWORD>(-1)) {
        return 0u;
    }
    size_t captured = 0u;
    __try {
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_FULL;
        if (GetThreadContext(hThread, &ctx) != 0) {
#if defined(_M_AMD64)
            const UINT_PTR rip = static_cast<UINT_PTR>(ctx.Rip);
#else
            const UINT_PTR rip = 0u;
#endif
            captured = CaptureCrashStackFramesFromContext(
                &ctx, rip, outFrames, maxFrames, false);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        captured = 0u;
    }
    (void)ResumeThread(hThread);
    return captured;
}

__declspec(noinline) void SafeFlushTelemetryOnCrash() noexcept
{
    __try {
        // Pass isExit=false so crash-time telemetry writes immediately without stopping
        // future periodic flushes or detaching GPU active pools if execution continues.
        FlushInProcessTelemetryNow(false);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void DumpOtherThreadsCrashForensics(HANDLE h, DWORD crashingTid) noexcept
{
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    constexpr SIZE_T kScratchBytes = 128u * 1024u;
    char* scratch = static_cast<char*>(
        VirtualAlloc(nullptr, kScratchBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!scratch) {
        return;
    }
    size_t pos = 0u;
    auto flushChunk = [&]() noexcept {
        if (pos > 0u) {
            DWORD written = 0u;
            WriteFile(h, scratch, static_cast<DWORD>(pos), &written, nullptr);
            pos = 0u;
        }
    };

    const DWORD curPid = GetCurrentProcessId();
    HANDLE hSnap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0u);
    if (hSnap == INVALID_HANDLE_VALUE) {
        AppendCrashFmt(
            scratch, kScratchBytes, pos,
            "OTHER_THREADS snapshot_failed err=%lu\r\n",
            GetLastError());
        flushChunk();
        VirtualFree(scratch, 0u, MEM_RELEASE);
        return;
    }

    constexpr uint32_t kMaxThreads = 96u;
    constexpr size_t kMaxFramesPerThread = 12u;
    constexpr size_t kIdleFramesLimit = 2u;
    constexpr size_t kFlushThreshold = kScratchBytes - 4096u;
    constexpr DWORD kMinOwnerPidSize = static_cast<DWORD>(
        offsetof(THREADENTRY32, th32OwnerProcessID) + sizeof(THREADENTRY32::th32OwnerProcessID));
    uint32_t dumpedThreads = 0u;
    uint32_t totalOtherThreads = 0u;

    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    if (Thread32First(hSnap, &te) != 0) {
        do {
            if (te.dwSize >= kMinOwnerPidSize &&
                te.th32OwnerProcessID == curPid &&
                te.th32ThreadID != crashingTid) {
                ++totalOtherThreads;
                if (dumpedThreads < kMaxThreads) {
                    if (pos >= kFlushThreshold) {
                        flushChunk();
                    }
                    UINT_PTR tFrames[kMaxFramesPerThread]{};
                    size_t tFrameCount = 0u;
                    HANDLE hThread = OpenThread(
                        THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                        FALSE,
                        te.th32ThreadID);
                    if (hThread != nullptr) {
                        tFrameCount = CaptureRemoteThreadStackFrames(
                            hThread, tFrames, kMaxFramesPerThread);
                        CloseHandle(hThread);
                    }

                    char frameText[kMaxFramesPerThread][256]{};
                    const HMODULE mainModule = pc_compat::runtime_context::TitleModule();
                    const HMODULE graphicsModule = GetModuleHandleW(L"d3d12_xs.dll");
                    bool isInteresting = false;
                    for (size_t i = 0u; i < tFrameCount; ++i) {
                        const HMODULE owner = FormatModuleAddr(
                            reinterpret_cast<void*>(tFrames[i]),
                            frameText[i],
                            sizeof(frameText[i]));
                        isInteresting |= owner && (owner == mainModule || owner == graphicsModule);
                    }
                    const size_t printCount = isInteresting
                        ? tFrameCount
                        : ((tFrameCount < kIdleFramesLimit) ? tFrameCount : kIdleFramesLimit);
                    AppendCrashFmt(
                        scratch, kScratchBytes, pos,
                        "THREAD tid=%lu frames=%u\r\n",
                        static_cast<unsigned long>(te.th32ThreadID),
                        static_cast<unsigned>(printCount));
                    for (size_t i = 0u; i < printCount; ++i) {
                        AppendCrashFmt(
                            scratch, kScratchBytes, pos,
                            "  [%u] %s\r\n",
                            static_cast<unsigned>(i),
                            frameText[i]);
                    }
                    ++dumpedThreads;
                }
            }
            te.dwSize = sizeof(te);
        } while (Thread32Next(hSnap, &te) != 0);
    }
    CloseHandle(hSnap);

    if (pos >= kFlushThreshold) {
        flushChunk();
    }
    AppendCrashFmt(
        scratch, kScratchBytes, pos,
        "OTHER_THREADS_SUMMARY dumped=%u total=%u\r\n",
        dumpedThreads,
        totalOtherThreads);
    flushChunk();
    VirtualFree(scratch, 0u, MEM_RELEASE);
}

// Stack-only (heap-allocation-free) sidecar file opener for crash & DRED forensics.
HANDLE OpenTelemetrySidecarFile(const wchar_t* suffix, DWORD disposition, bool seekEnd) noexcept
{
    wchar_t telPath[1024]{};
    const DWORD len = GetEnvironmentVariableW(
        L"PC_COMPAT_TELEMETRY_FILE", telPath, static_cast<DWORD>(std::size(telPath) - 16u));
    if (len == 0u || len >= std::size(telPath) - 16u) {
        return INVALID_HANDLE_VALUE;
    }
    wchar_t outPath[1040]{};
    std::swprintf(outPath, std::size(outPath), L"%ls%ls", telPath, suffix);
    HANDLE h = CreateFileW(
        outPath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        disposition, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (h != INVALID_HANDLE_VALUE && seekEnd) {
        LARGE_INTEGER zeroOffset{};
        SetFilePointerEx(h, zeroOffset, nullptr, FILE_END);
    }
    return h;
}

void WriteCrashForensicsReport(EXCEPTION_POINTERS* ep, const char* sourceTag) noexcept
{
    if (!ep || !ep->ExceptionRecord) {
        return;
    }
    if (g_crashLoggedOnce.exchange(1, std::memory_order_acq_rel) != 0) {
        return;
    }
    HANDLE h = OpenTelemetrySidecarFile(L".crash.txt", CREATE_ALWAYS, false);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    char buf[8192]{};
    size_t pos = 0u;
    char modStr[256]{};
    FormatModuleAddr(ep->ExceptionRecord->ExceptionAddress, modStr, sizeof(modStr));
    AppendCrashFmt(
        buf, sizeof(buf), pos,
        "CRASH source=%s code=0x%08lX flags=0x%08lX addr=%s tid=%lu dbg=%u\r\n"
        "info0=0x%llX info1=0x%llX\r\n",
        sourceTag ? sourceTag : "unknown",
        code, ep->ExceptionRecord->ExceptionFlags, modStr, GetCurrentThreadId(),
        IsDebuggerPresent() ? 1u : 0u,
        static_cast<unsigned long long>(ep->ExceptionRecord->NumberParameters > 0 ? ep->ExceptionRecord->ExceptionInformation[0] : 0),
        static_cast<unsigned long long>(ep->ExceptionRecord->NumberParameters > 1 ? ep->ExceptionRecord->ExceptionInformation[1] : 0));

    MEMORYSTATUSEX memStatus{};
    memStatus.dwLength = sizeof(memStatus);
    if (GlobalMemoryStatusEx(&memStatus) != 0) {
        constexpr double kMiB = 1024.0 * 1024.0;
        AppendCrashFmt(
            buf, sizeof(buf), pos,
            "MEM availPhys=%.1fMB totalPhys=%.1fMB availPage=%.1fMB totalPage=%.1fMB availVirtual=%.1fMB memLoad=%lu%%\r\n",
            static_cast<double>(memStatus.ullAvailPhys) / kMiB,
            static_cast<double>(memStatus.ullTotalPhys) / kMiB,
            static_cast<double>(memStatus.ullAvailPageFile) / kMiB,
            static_cast<double>(memStatus.ullTotalPageFile) / kMiB,
            static_cast<double>(memStatus.ullAvailVirtual) / kMiB,
            static_cast<unsigned long>(memStatus.dwMemoryLoad));
    } else {
        AppendCrashFmt(buf, sizeof(buf), pos, "MEM unavailable\r\n");
    }

    bool hasVramStats = false;
    pc_compat::ScarlettVramBudget::Stats vramStats{};
    try {
        if (auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
            vramStats = budget->SnapshotStats();
            hasVramStats = true;
        }
    } catch (...) {
        hasVramStats = false;
    }
    if (hasVramStats) {
        constexpr double kMiB = 1024.0 * 1024.0;
        AppendCrashFmt(
            buf, sizeof(buf), pos,
            "VRAM dxgiLocal=%.1f/%.1fMB dxgiNonLocal=%.1f/%.1fMB srvTex=%.1fMB umaL1=%.1fMB umaL0=%.1fMB staging=%.1fMB reclaims=%llu\r\n",
            static_cast<double>(vramStats.dxgiLocalUsageBytes) / kMiB,
            static_cast<double>(vramStats.dxgiLocalBudgetBytes) / kMiB,
            static_cast<double>(vramStats.dxgiNonLocalUsageBytes) / kMiB,
            static_cast<double>(vramStats.dxgiNonLocalBudgetBytes) / kMiB,
            static_cast<double>(vramStats.liveSrvTexL1Bytes) / kMiB,
            static_cast<double>(vramStats.liveUmaL1Bytes) / kMiB,
            static_cast<double>(vramStats.liveUmaL0Bytes) / kMiB,
            static_cast<double>(vramStats.liveStagingL0Bytes) / kMiB,
            static_cast<unsigned long long>(vramStats.reclaimTriggers));
    } else {
        AppendCrashFmt(buf, sizeof(buf), pos, "VRAM unavailable\r\n");
    }

    ID3D12Device* primaryDev = g_primaryDesktopDeviceForCrash.load(std::memory_order_acquire);
    HRESULT removedReason = S_OK;
    const bool queriedRemoved = SafeQueryDeviceRemovedReason(primaryDev, &removedReason);
    AppendCrashFmt(
        buf, sizeof(buf), pos,
        "DEVICE ptr=0x%p removedReason=0x%08lX queried=%u\r\n",
        static_cast<void*>(primaryDev),
        static_cast<DWORD>(removedReason),
        queriedRemoved ? 1u : 0u);
    if (pos + 1u < sizeof(buf)) {
        pos += FormatLastSyncTimeoutForCrash(buf + pos, sizeof(buf) - pos);
    }

    UINT_PTR ripAddr = reinterpret_cast<UINT_PTR>(ep->ExceptionRecord->ExceptionAddress);
#if defined(_M_AMD64)
    if (ep->ContextRecord) {
        const auto& c = *ep->ContextRecord;
        if (c.Rip != 0ull) {
            ripAddr = static_cast<UINT_PTR>(c.Rip);
        }
        AppendCrashFmt(
            buf, sizeof(buf), pos,
            "RIP=0x%llX RSP=0x%llX RBP=0x%llX RAX=0x%llX RBX=0x%llX RCX=0x%llX RDX=0x%llX\r\n"
            "RSI=0x%llX RDI=0x%llX R8=0x%llX R9=0x%llX R10=0x%llX R11=0x%llX R12=0x%llX R13=0x%llX R14=0x%llX R15=0x%llX EFLAGS=0x%08lX\r\n",
            static_cast<unsigned long long>(c.Rip), static_cast<unsigned long long>(c.Rsp),
            static_cast<unsigned long long>(c.Rbp), static_cast<unsigned long long>(c.Rax),
            static_cast<unsigned long long>(c.Rbx), static_cast<unsigned long long>(c.Rcx),
            static_cast<unsigned long long>(c.Rdx), static_cast<unsigned long long>(c.Rsi),
            static_cast<unsigned long long>(c.Rdi), static_cast<unsigned long long>(c.R8),
            static_cast<unsigned long long>(c.R9), static_cast<unsigned long long>(c.R10),
            static_cast<unsigned long long>(c.R11), static_cast<unsigned long long>(c.R12),
            static_cast<unsigned long long>(c.R13), static_cast<unsigned long long>(c.R14),
            static_cast<unsigned long long>(c.R15), static_cast<unsigned long>(c.EFlags));
    }
#endif
    if (ripAddr >= 0x10000u) {
        unsigned char ripBytes[24]{};
        bool ripValid[24]{};
        const UINT_PTR readStart = (ripAddr >= 8u) ? (ripAddr - 8u) : 0u;
        SafeReadCrashBytes(readStart, std::size(ripBytes), ripBytes, ripValid);
        const auto dumpBytes = [&](const char* label, size_t begin, size_t end, size_t pipeIdx) noexcept {
            AppendCrashFmt(buf, sizeof(buf), pos, "%s", label);
            for (size_t i = begin; i < end; ++i) {
                if (i == pipeIdx) AppendCrashFmt(buf, sizeof(buf), pos, " |");
                if (ripValid[i]) AppendCrashFmt(buf, sizeof(buf), pos, " %02X", static_cast<unsigned>(ripBytes[i]));
                else AppendCrashFmt(buf, sizeof(buf), pos, " ??");
            }
            AppendCrashFmt(buf, sizeof(buf), pos, "\r\n");
        };
        dumpBytes("RIP_BYTES[-8..+7]:", 0u, 16u, 8u);
        dumpBytes("RIP_BYTES[+0..+15]:", 8u, 24u, 24u);
    }

    UINT_PTR frames[24]{};
    const size_t nFrames = CaptureCrashStackFramesFromContext(
        ep->ContextRecord,
        reinterpret_cast<UINT_PTR>(ep->ExceptionRecord->ExceptionAddress),
        frames,
        std::size(frames));
    for (size_t i = 0u; i < nFrames && pos < sizeof(buf) - 128u; ++i) {
        FormatModuleAddr(reinterpret_cast<void*>(frames[i]), modStr, sizeof(modStr));
        AppendCrashFmt(buf, sizeof(buf), pos, "frame[%u] %s\r\n",
                       static_cast<unsigned>(i), modStr);
    }
    if (pos > 0u) {
        DWORD written = 0u;
        WriteFile(h, buf, static_cast<DWORD>(pos), &written, nullptr);
    }
    DumpOtherThreadsCrashForensics(h, GetCurrentThreadId());
    CloseHandle(h);
    // The SDK layers can raise a validation exception before the device is removed.
    constexpr DWORD kD3D12ValidationException = 0x87Du;
    if ((queriedRemoved && FAILED(removedReason)) ||
        ep->ExceptionRecord->ExceptionCode == kD3D12ValidationException) {
        DumpDeviceRemovedForensics(primaryDev, "crash");
    }
    SafeFlushTelemetryOnCrash();
}

LONG CALLBACK UnhandledCrashContinueHandler(EXCEPTION_POINTERS* ep) noexcept
{
    if (!ep || !ep->ExceptionRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    // Windows invokes Vectored Continue Handlers even after a VEH (such as
    // ScarlettReadOnlyPageGuard or cpu_isa_compat) handled the fault with
    // EXCEPTION_CONTINUE_EXECUTION. Ignore AV (0xC0000005), illegal instruction
    // (0xC000001D), and guard-page (0x80000001) here; genuinely unhandled faults
    // are still captured by UnhandledCrashExceptionFilter ("uef").
    if (code == 0x406D1388u || code == 0x40010006u || code == 0x4001000Au || code == 0xE06D7363u ||
        code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_ILLEGAL_INSTRUCTION ||
        code == EXCEPTION_GUARD_PAGE) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    WriteCrashForensicsReport(ep, "vch");
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG CALLBACK FatalBreakpointVectoredHandler(EXCEPTION_POINTERS* ep) noexcept
{
    if (!ep || !ep->ExceptionRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    // Only capture fatal non-SEH breakpoint (when no debugger is attached) or fastfail.
    // Never intercept 0xC0000005 AVs here because SafeSehReadAddress and title SEH catch AVs;
    // truly unhandled AVs are captured by UnhandledCrashExceptionFilter.
    const bool isNoDbgBreakpoint = (code == EXCEPTION_BREAKPOINT) && !IsDebuggerPresent();
    const bool isFastFail = (code == 0xC0000409u);
    if (!isNoDbgBreakpoint && !isFastFail) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    WriteCrashForensicsReport(ep, "veh");
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI UnhandledCrashExceptionFilter(EXCEPTION_POINTERS* ep) noexcept
{
    if (g_inUnhandledCrashFilter.exchange(1, std::memory_order_acq_rel) != 0) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (ep && ep->ExceptionRecord) {
        const DWORD code = ep->ExceptionRecord->ExceptionCode;
        if (code != 0x406D1388u && code != 0x40010006u && code != 0x4001000Au) {
            WriteCrashForensicsReport(ep, "uef");
        }
    }
    const LPTOP_LEVEL_EXCEPTION_FILTER prev = g_prevUnhandledCrashFilter.load(std::memory_order_acquire);
    LONG result = EXCEPTION_CONTINUE_SEARCH;
    if (prev && prev != &UnhandledCrashExceptionFilter) {
        result = prev(ep);
    }
    g_inUnhandledCrashFilter.store(0, std::memory_order_release);
    return result;
}

void WriteRuntimeAbortForensics(const char* sourceTag, DWORD syntheticCode) noexcept
{
    CONTEXT ctx{};
    RtlCaptureContext(&ctx);
    EXCEPTION_RECORD rec{};
    rec.ExceptionCode = syntheticCode;
    rec.ExceptionAddress = reinterpret_cast<PVOID>(ctx.Rip);
    EXCEPTION_POINTERS ep{};
    ep.ExceptionRecord = &rec;
    ep.ContextRecord = &ctx;
    WriteCrashForensicsReport(&ep, sourceTag ? sourceTag : "crt_abort");
}

[[noreturn]] void ScarlettTerminateHandler() noexcept
{
    WriteRuntimeAbortForensics("std_terminate", 0xC0000409u);
    std::abort();
}

void ScarlettPurecallHandler() noexcept
{
    WriteRuntimeAbortForensics("purecall", 0xC0000409u);
    std::abort();
}

void ScarlettInvalidParameterHandler(
    const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) noexcept
{
    WriteRuntimeAbortForensics("invalid_param", 0xC0000409u);
    std::abort();
}

void ScarlettSigAbrtHandler(int) noexcept
{
    WriteRuntimeAbortForensics("sigabrt", 0xC0000409u);
}

void EnsureVectoredCrashHandlersInstalled() noexcept
{
    static std::once_flag s_vectoredOnce;
    std::call_once(s_vectoredOnce, []() noexcept {
        std::set_terminate(&ScarlettTerminateHandler);
        (void)_set_purecall_handler(&ScarlettPurecallHandler);
        (void)_set_invalid_parameter_handler(&ScarlettInvalidParameterHandler);
        (void)std::signal(SIGABRT, &ScarlettSigAbrtHandler);
        (void)AddVectoredContinueHandler(1u, &UnhandledCrashContinueHandler);
        (void)AddVectoredExceptionHandler(0u, &FatalBreakpointVectoredHandler);
    });
}

[[maybe_unused]] const bool g_earlyVectoredCrashHandlersInit = []() noexcept {
    EnsureVectoredCrashHandlersInstalled();
    return true;
}();

void EnsureCrashContinueHandlerInstalled() noexcept
{
    EnsureVectoredCrashHandlersInstalled();
    static std::once_flag s_uefOnce;
    std::call_once(s_uefOnce, []() noexcept {
        const LPTOP_LEVEL_EXCEPTION_FILTER prev =
            SetUnhandledExceptionFilter(&UnhandledCrashExceptionFilter);
        if (prev != &UnhandledCrashExceptionFilter) {
            g_prevUnhandledCrashFilter.store(prev, std::memory_order_release);
        }
    });
}

} // namespace

std::atomic<bool> g_dredSettingsActive{false};

void SetDredSettingsActive(bool active) noexcept
{
    g_dredSettingsActive.store(active, std::memory_order_release);
}

bool IsDredSettingsActive() noexcept
{
    return g_dredSettingsActive.load(std::memory_order_acquire);
}

bool IsEffectiveDredEnabled() noexcept
{
    return DredDiagnosticsEnabled() && IsDredSettingsActive();
}

bool IsEffectiveSyncDiagEnabled() noexcept
{
    return pc_compat::sync_diag::IsActive();
}

TdrRegistrySnapshot QueryTdrRegistrySettings() noexcept
{
    using RegOpenKeyExWFn = LSTATUS(WINAPI*)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY);
    using RegQueryValueExWFn = LSTATUS(WINAPI*)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
    using RegCloseKeyFn = LSTATUS(WINAPI*)(HKEY);

    TdrRegistrySnapshot snap{};
    HMODULE regMod = ::GetModuleHandleW(L"KernelBase.dll");
    RegOpenKeyExWFn openFn = regMod
        ? reinterpret_cast<RegOpenKeyExWFn>(::GetProcAddress(regMod, "RegOpenKeyExW"))
        : nullptr;
    RegQueryValueExWFn queryFn = regMod
        ? reinterpret_cast<RegQueryValueExWFn>(::GetProcAddress(regMod, "RegQueryValueExW"))
        : nullptr;
    RegCloseKeyFn closeFn = regMod
        ? reinterpret_cast<RegCloseKeyFn>(::GetProcAddress(regMod, "RegCloseKey"))
        : nullptr;
    if (!openFn || !queryFn || !closeFn) {
        regMod = ::GetModuleHandleW(L"advapi32.dll");
        if (regMod) {
            openFn = reinterpret_cast<RegOpenKeyExWFn>(::GetProcAddress(regMod, "RegOpenKeyExW"));
            queryFn = reinterpret_cast<RegQueryValueExWFn>(::GetProcAddress(regMod, "RegQueryValueExW"));
            closeFn = reinterpret_cast<RegCloseKeyFn>(::GetProcAddress(regMod, "RegCloseKey"));
        }
    }
    if (!openFn || !queryFn || !closeFn) {
        return snap;
    }

    HKEY hKey = nullptr;
    const LSTATUS openStatus = openFn(
        HKEY_LOCAL_MACHINE,
        L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers",
        0u,
        KEY_READ,
        &hKey);
    if (openStatus != ERROR_SUCCESS || !hKey) {
        return snap;
    }
    snap.queried = true;
    auto readDword = [&](const wchar_t* name, bool& hasOut, DWORD& valOut) noexcept {
        DWORD type = 0u;
        DWORD val = 0u;
        DWORD cb = sizeof(val);
        if (queryFn(hKey, name, nullptr, &type, reinterpret_cast<LPBYTE>(&val), &cb) == ERROR_SUCCESS &&
            type == REG_DWORD && cb == sizeof(val)) {
            hasOut = true;
            valOut = val;
        }
    };
    readDword(L"TdrLevel", snap.hasTdrLevel, snap.tdrLevel);
    readDword(L"TdrDelay", snap.hasTdrDelay, snap.tdrDelay);
    readDword(L"TdrDdiDelay", snap.hasTdrDdiDelay, snap.tdrDdiDelay);
    closeFn(hKey);
    return snap;
}

void DumpDeviceRemovedForensics(ID3D12Device* dev, const char* contextTag) noexcept
{
    if (!dev) {
        return;
    }
    HRESULT reason = S_OK;
    const bool queriedReason = SafeQueryDeviceRemovedReason(dev, &reason);
    if (!FAILED(reason) && contextTag == nullptr) {
        return;
    }
    if (g_dredDumpInProgress.exchange(1, std::memory_order_acq_rel) != 0) {
        return;
    }

    constexpr uint32_t kMaxDredDumps = 4u;
    uint32_t dumpIndex = g_dredDumpCount.load(std::memory_order_acquire);
    while (dumpIndex < kMaxDredDumps &&
           !g_dredDumpCount.compare_exchange_weak(
               dumpIndex, dumpIndex + 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
    }
    if (dumpIndex >= kMaxDredDumps) {
        g_dredDumpInProgress.store(0, std::memory_order_release);
        return;
    }

    DredReportSink sink{};
    sink.fileHandle = OpenTelemetrySidecarFile(
        L".dred.txt", (dumpIndex == 0u) ? CREATE_ALWAYS : OPEN_ALWAYS, dumpIndex > 0u);

    sink.AppendFmt(
        "=== DRED_FORENSICS dump=%u/%u context=%s tid=%lu dev=0x%p reason=0x%08lX(%s) queried=%u ===\r\n",
        dumpIndex + 1u,
        kMaxDredDumps,
        contextTag ? contextTag : "<none>",
        GetCurrentThreadId(),
        static_cast<void*>(dev),
        static_cast<DWORD>(reason),
        dred_dump::DeviceRemovedReasonName(reason),
        queriedReason ? 1u : 0u);

    {
        const TdrRegistrySnapshot tdr = QueryTdrRegistrySettings();
        sink.AppendFmt(
            "DIAG_FLAGS: dred_env=%u dred_settings_active=%u dred_enabled=%u sync_diag_enabled=%u\r\n",
            DredDiagnosticsEnabled() ? 1u : 0u,
            IsDredSettingsActive() ? 1u : 0u,
            IsEffectiveDredEnabled() ? 1u : 0u,
            IsEffectiveSyncDiagEnabled() ? 1u : 0u);
        sink.AppendFmt(
            "TDR_REGISTRY: key_queried=%u TdrLevel=%s(%lu) TdrDelay=%s(%lu) TdrDdiDelay=%s(%lu)\r\n",
            tdr.queried ? 1u : 0u,
            tdr.hasTdrLevel ? "reg" : "default", static_cast<unsigned long>(tdr.tdrLevel),
            tdr.hasTdrDelay ? "reg" : "default", static_cast<unsigned long>(tdr.tdrDelay),
            tdr.hasTdrDdiDelay ? "reg" : "default", static_cast<unsigned long>(tdr.tdrDdiDelay));
        try {
            std::string queueForensics;
            queueForensics.reserve(4096u);
            FormatAlwaysOnSubmitAndFenceForensics(dev, queueForensics);
            if (!queueForensics.empty()) {
                size_t offset = 0u;
                while (offset < queueForensics.size()) {
                    const size_t chunk = (std::min<size_t>)(queueForensics.size() - offset, 1024u);
                    sink.AppendFmt("%.*s", static_cast<int>(chunk), queueForensics.data() + offset);
                    offset += chunk;
                }
            }
        } catch (...) {
            sink.AppendFmt("QUEUE_FENCES: formatting failed (OOM)\r\n");
        }
    }

#if defined(__ID3D12DeviceRemovedExtendedData_INTERFACE_DEFINED__)
    dred_dump::SafeDumpDredData(dev, &sink);
#else
    sink.AppendFmt("DRED unavailable (SDK headers lack ID3D12DeviceRemovedExtendedData)\r\n");
#endif

#if defined(__ID3D12InfoQueue_INTERFACE_DEFINED__)
    SafeDumpInfoQueue(dev, &sink);
#else
    sink.AppendFmt("INFO_QUEUE unavailable (SDK headers lack ID3D12InfoQueue)\r\n");
#endif

    sink.AppendFmt("=== END DRED_FORENSICS dump=%u ===\r\n", dumpIndex + 1u);
    sink.Flush();
    if (sink.fileHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(sink.fileHandle);
        sink.fileHandle = INVALID_HANDLE_VALUE;
    }
    g_dredDumpInProgress.store(0, std::memory_order_release);
}

void RegisterPrimaryDesktopDeviceForCrashForensics(ID3D12Device* device) noexcept
{
    if (device) {
        g_primaryDesktopDeviceForCrash.store(device, std::memory_order_release);
    }
}

void UnregisterPrimaryDesktopDeviceForCrashForensics(ID3D12Device* device) noexcept
{
    if (!device) {
        return;
    }
    ID3D12Device* expected = device;
    (void)g_primaryDesktopDeviceForCrash.compare_exchange_strong(
        expected, nullptr, std::memory_order_acq_rel);
}

CachedDeviceFeatures CachedDeviceFeatures::Query(ID3D12Device* device) noexcept
{
    EnsureCrashContinueHandlerInstalled();
    RegisterPrimaryDesktopDeviceForCrashForensics(device);
    CachedDeviceFeatures out{};
    if (!device) {
        return out;
    }
    const LUID adapterLuid = device->GetAdapterLuid();

    static SRWLOCK s_featLock = SRWLOCK_INIT;
    static std::array<CachedDeviceFeaturesPod, 4u> s_featCache{};
    static size_t s_featCount = 0u;

    const auto lookupAdapter = [&](DXGI_ADAPTER_DESC1* outDesc) noexcept {
        if (const auto createFactory1 = Runtime().createDxgiFactory1) {
            ComPtr<IDXGIFactory4> factory4;
            ComPtr<IDXGIAdapter1> adapter1;
            if (SUCCEEDED(createFactory1(IID_PPV_ARGS(factory4.GetAddressOf()))) &&
                SUCCEEDED(factory4->EnumAdapterByLuid(adapterLuid, IID_PPV_ARGS(adapter1.GetAddressOf())))) {
                if (outDesc) {
                    (void)adapter1->GetDesc1(outDesc);
                }
                adapter1.As(&out.adapter3);
            }
        }
    };
    const auto luidEq = [](const LUID& a, const LUID& b) noexcept {
        return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
    };

    CachedDeviceFeaturesPod pod{};
    bool cacheHit = false;
    if (!ShouldBypassEnvVarCache()) {
        AcquireSRWLockShared(&s_featLock);
        for (size_t i = 0u; i < s_featCount; ++i) {
            if (s_featCache[i].valid && luidEq(s_featCache[i].adapterLuid, adapterLuid)) {
                pod = s_featCache[i];
                cacheHit = true;
                break;
            }
        }
        ReleaseSRWLockShared(&s_featLock);
    }

    if (cacheHit) {
        out.depthBoundsSupported = pod.depthBoundsSupported;
        out.isUma = pod.isUma;
        out.isCacheCoherentUma = pod.isCacheCoherentUma;
        out.gpuUploadHeapSupported = pod.gpuUploadHeapSupported;
        out.dedicatedVideoMemoryBytes = pod.dedicatedVideoMemoryBytes;
        out.sharedSystemMemoryBytes = pod.sharedSystemMemoryBytes;
        out.vrsTier = pod.vrsTier;
        out.vrsAdditionalShadingRates = pod.vrsAdditionalShadingRates;
        out.vrsSumCombinerSupported = pod.vrsSumCombinerSupported;
        lookupAdapter(nullptr);
        out.initialized = true;
        return out;
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS2 opt2{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &opt2, sizeof(opt2)))) {
        out.depthBoundsSupported = opt2.DepthBoundsTestSupported != FALSE;
    }
    D3D12_FEATURE_DATA_ARCHITECTURE1 arch1{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch1, sizeof(arch1)))) {
        out.isUma = arch1.UMA != FALSE;
        out.isCacheCoherentUma = out.isUma && (arch1.CacheCoherentUMA != FALSE);
    }
    DXGI_ADAPTER_DESC1 adapterDesc{};
    lookupAdapter(&adapterDesc);
    out.dedicatedVideoMemoryBytes = static_cast<UINT64>(adapterDesc.DedicatedVideoMemory);
    out.sharedSystemMemoryBytes = static_cast<UINT64>(adapterDesc.SharedSystemMemory);
    D3D12_FEATURE_DATA_D3D12_OPTIONS6 opt6{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &opt6, sizeof(opt6)))) {
        out.vrsTier = opt6.VariableShadingRateTier;
        out.vrsAdditionalShadingRates = opt6.AdditionalShadingRatesSupported != FALSE;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS10 opt10{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS10, &opt10, sizeof(opt10)))) {
        out.vrsSumCombinerSupported = opt10.VariableRateShadingSumCombinerSupported != FALSE;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS16 opt16{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &opt16, sizeof(opt16)))) {
        out.gpuUploadHeapSupported = opt16.GPUUploadHeapSupported != FALSE;
    }
    if (!ShouldBypassEnvVarCache()) {
        pod = CachedDeviceFeaturesPod{
            adapterLuid, out.depthBoundsSupported, out.isUma, out.isCacheCoherentUma,
            out.gpuUploadHeapSupported, out.dedicatedVideoMemoryBytes, out.sharedSystemMemoryBytes,
            out.vrsTier, out.vrsAdditionalShadingRates, out.vrsSumCombinerSupported, true};
        AcquireSRWLockExclusive(&s_featLock);
        bool exists = false;
        for (size_t i = 0u; i < s_featCount; ++i) {
            if (luidEq(s_featCache[i].adapterLuid, adapterLuid)) {
                s_featCache[i] = pod;
                exists = true;
                break;
            }
        }
        if (!exists && s_featCount < s_featCache.size()) {
            s_featCache[s_featCount++] = pod;
        }
        ReleaseSRWLockExclusive(&s_featLock);
    }
    out.initialized = true;
    return out;
}

} // namespace pc_compat::d3d12_internal
