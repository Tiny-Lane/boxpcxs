#include "d3d12_xs_abi.h"

#include <dxgi1_4.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

using PFN_CREATE_DXGI_FACTORY_1 = HRESULT(WINAPI*)(REFIID riid, void** ppFactory);

struct LoadedExports {
    PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serialize = nullptr;
    PFN_D3D12_CREATE_ROOT_SIGNATURE_DESERIALIZER deserialize = nullptr;
    PFN_D3D12_CONFIGURE_VIRTUAL_MEMORY_X configureVm = nullptr;
    PFN_D3D12_XBOX_CREATE_DEVICE createDevice = nullptr;
};

bool LoadAllExports(HMODULE dll, LoadedExports& out)
{
    out.serialize = std::bit_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
        GetProcAddress(dll, "D3D12SerializeVersionedRootSignature"));
    out.deserialize = std::bit_cast<PFN_D3D12_CREATE_ROOT_SIGNATURE_DESERIALIZER>(
        GetProcAddress(dll, "D3D12CreateRootSignatureDeserializer"));
    out.configureVm = std::bit_cast<PFN_D3D12_CONFIGURE_VIRTUAL_MEMORY_X>(
        GetProcAddress(dll, "D3D12ConfigureVirtualMemoryX"));
    out.createDevice = std::bit_cast<PFN_D3D12_XBOX_CREATE_DEVICE>(
        GetProcAddress(dll, "D3D12XboxCreateDevice"));

    if (!out.serialize || !out.deserialize || !out.configureVm || !out.createDevice) {
        std::fprintf(
            stderr,
            "FAIL: missing exports (serialize=%p deserialize=%p configureVm=%p createDevice=%p)\n",
            static_cast<const void*>(out.serialize),
            static_cast<const void*>(out.deserialize),
            static_cast<const void*>(out.configureVm),
            static_cast<const void*>(out.createDevice));
        return false;
    }
    std::puts("PASS: resolved all 4 d3d12_xs.dll exports via GetProcAddress");
    return true;
}

bool TestVirtualMemoryConfig(const LoadedExports& api,
                             D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS& outExpectedFinal)
{
    // 1. Default reset (nullptr)
    HRESULT hr = api.configureVm(nullptr);
    if (FAILED(hr)) {
        std::fprintf(stderr, "FAIL: D3D12ConfigureVirtualMemoryX(nullptr) returned 0x%08lX\n", hr);
        return false;
    }

    // Only 32 bytes are initialized by the console startup caller.
    alignas(D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS) UINT bootRequest[8]{};
    for (UINT units : {3u, 4u}) {
        bootRequest[1] = units;
        hr = api.configureVm(reinterpret_cast<const D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS*>(bootRequest));
        if (hr != S_OK) {
            std::fprintf(stderr, "FAIL: Scarlett boot VM request (%u units) returned 0x%08lX\n", units, hr);
            return false;
        }
    }
    bootRequest[1] = UINT_MAX;
    if (api.configureVm(reinterpret_cast<const D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS*>(bootRequest)) != E_INVALIDARG) {
        std::fputs("FAIL: oversized Scarlett boot VM request was accepted\n", stderr);
        return false;
    }

    // 2. Concurrent valid updates (thread safety check)
    std::atomic<bool> threadFailed{false};
    std::vector<std::thread> workers;
    workers.reserve(4);
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&, t]() {
            for (int iter = 0; iter < 64; ++iter) {
                D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS p{};
                p.Version = D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS_VERSION;
                p.Flags = (t % 2 == 0) ? D3D12XBOX_VIRTUAL_MEMORY_FLAG_NONE
                                       : D3D12XBOX_VIRTUAL_MEMORY_FLAG_USE_LARGE_PAGES;
                p.PageSizeBytes = (t % 2 == 0) ? D3D12XBOX_PAGE_SIZE_64KB : D3D12XBOX_PAGE_SIZE_2MB;
                p.GraphicsVaPoolSizeBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;
                p.ComputeVaPoolSizeBytes = 512ULL * 1024ULL * 1024ULL;
                p.SharedVaPoolSizeBytes = 1ULL * 1024ULL * 1024ULL * 1024ULL;
                if (FAILED(api.configureVm(&p))) {
                    threadFailed.store(true, std::memory_order_relaxed);
                    return;
                }
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    if (threadFailed.load(std::memory_order_relaxed)) {
        std::fputs("FAIL: concurrent D3D12ConfigureVirtualMemoryX calls failed\n", stderr);
        return false;
    }

    // 3. Explicit valid large-page config that must survive subsequent invalid rejections
    D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS valid{};
    valid.Version = D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS_VERSION;
    valid.Flags = D3D12XBOX_VIRTUAL_MEMORY_FLAG_USE_LARGE_PAGES |
                  D3D12XBOX_VIRTUAL_MEMORY_FLAG_ALLOW_OVERCOMMIT;
    valid.PageSizeBytes = D3D12XBOX_PAGE_SIZE_2MB;
    valid.GraphicsVaPoolSizeBytes = 8ULL * 1024ULL * 1024ULL * 1024ULL;
    valid.ComputeVaPoolSizeBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;
    valid.SharedVaPoolSizeBytes = 4ULL * 1024ULL * 1024ULL * 1024ULL;
    hr = api.configureVm(&valid);
    if (FAILED(hr)) {
        std::fprintf(stderr, "FAIL: valid D3D12ConfigureVirtualMemoryX returned 0x%08lX\n", hr);
        return false;
    }
    outExpectedFinal = valid;

    // 4. Invalid cases must all return E_INVALIDARG and preserve valid state
    auto expectInvalid = [&](const char* label, const D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS& bad) -> bool {
        const HRESULT badHr = api.configureVm(&bad);
        if (badHr != E_INVALIDARG) {
            std::fprintf(stderr, "FAIL: VM invalid case '%s' returned 0x%08lX (expected E_INVALIDARG)\n",
                         label, badHr);
            return false;
        }
        return true;
    };

    D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS badPage = valid;
    badPage.PageSizeBytes = 12345ULL;
    if (!expectInvalid("non-power-of-two page size", badPage)) return false;

    D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS unalignedPool = valid;
    unalignedPool.PageSizeBytes = D3D12XBOX_PAGE_SIZE_64KB;
    unalignedPool.GraphicsVaPoolSizeBytes = D3D12XBOX_PAGE_SIZE_64KB + 128ULL;
    if (!expectInvalid("unaligned graphics VA pool", unalignedPool)) return false;

    D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS hugeSinglePool = valid;
    hugeSinglePool.GraphicsVaPoolSizeBytes = 128ULL * 1024ULL * 1024ULL * 1024ULL;
    if (!expectInvalid("single pool exceeds max", hugeSinglePool)) return false;

    D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS hugeTotalPool = valid;
    hugeTotalPool.GraphicsVaPoolSizeBytes = 64ULL * 1024ULL * 1024ULL * 1024ULL;
    hugeTotalPool.ComputeVaPoolSizeBytes = 64ULL * 1024ULL * 1024ULL * 1024ULL;
    hugeTotalPool.SharedVaPoolSizeBytes = 64ULL * 1024ULL * 1024ULL * 1024ULL;
    if (!expectInvalid("total pools exceed 128 GiB ceiling", hugeTotalPool)) return false;

    D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS badVersion = valid;
    badVersion.Version = 99u;
    if (!expectInvalid("unsupported version", badVersion)) return false;

    D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS badFlags = valid;
    badFlags.Flags = 0x80000000u;
    if (!expectInvalid("unknown flags", badFlags)) return false;

    std::puts("PASS: D3D12ConfigureVirtualMemoryX validated default, concurrent, custom, and invalid inputs");
    return true;
}

bool TestRootSignatures(const LoadedExports& api, ComPtr<ID3DBlob>& outSanitizedBlob)
{
    // 1. Standard v1.0 serialize + deserialize round-trip
    D3D12_ROOT_PARAMETER param10{};
    param10.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    param10.Constants = {2u, 3u, 4u};
    param10.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc10{};
    desc10.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    desc10.Desc_1_0.NumParameters = 1u;
    desc10.Desc_1_0.pParameters = &param10;
    desc10.Desc_1_0.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ComPtr<ID3DBlob> blob10;
    HRESULT hr = api.serialize(&desc10, blob10.GetAddressOf(), nullptr);
    if (FAILED(hr) || !blob10 || blob10->GetBufferSize() == 0) {
        std::fprintf(stderr, "FAIL: v1.0 root signature serialization (0x%08lX)\n", hr);
        return false;
    }

    ComPtr<ID3D12RootSignatureDeserializer> deser10;
    hr = api.deserialize(blob10->GetBufferPointer(), blob10->GetBufferSize(),
                         IID_PPV_ARGS(deser10.GetAddressOf()));
    if (FAILED(hr) || !deser10) {
        std::fprintf(stderr, "FAIL: v1.0 deserialization (0x%08lX)\n", hr);
        return false;
    }
    const D3D12_ROOT_SIGNATURE_DESC* rt10 = deser10->GetRootSignatureDesc();
    if (!rt10 || rt10->Flags != desc10.Desc_1_0.Flags || rt10->NumParameters != 1u ||
        !rt10->pParameters || rt10->pParameters[0].Constants.ShaderRegister != 2u ||
        rt10->pParameters[0].Constants.RegisterSpace != 3u ||
        rt10->pParameters[0].Constants.Num32BitValues != 4u) {
        std::fputs("FAIL: v1.0 deserialized fields mismatch\n", stderr);
        return false;
    }
    std::printf("PASS: v1.0 root signature serialized (%zu bytes) and deserialized cleanly\n",
                blob10->GetBufferSize());

    // 2. Standard v1.1 serialize + deserialize
    D3D12_DESCRIPTOR_RANGE1 range11{};
    range11.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range11.NumDescriptors = 4u;
    range11.BaseShaderRegister = 0u;
    range11.RegisterSpace = 0u;
    range11.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC;
    range11.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    std::array<D3D12_ROOT_PARAMETER1, 2> params11{};
    params11[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params11[0].Constants = {0u, 0u, 8u};
    params11[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;

    params11[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params11[1].DescriptorTable.NumDescriptorRanges = 1u;
    params11[1].DescriptorTable.pDescriptorRanges = &range11;
    params11[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    const D3D12_ROOT_SIGNATURE_FLAGS expectedStandardFlags =
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
        D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
        D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc11{};
    desc11.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    desc11.Desc_1_1.NumParameters = static_cast<UINT>(params11.size());
    desc11.Desc_1_1.pParameters = params11.data();
    desc11.Desc_1_1.Flags = expectedStandardFlags;

    ComPtr<ID3DBlob> blob11;
    hr = api.serialize(&desc11, blob11.GetAddressOf(), nullptr);
    if (FAILED(hr) || !blob11 || blob11->GetBufferSize() == 0) {
        std::fprintf(stderr, "FAIL: v1.1 root signature serialization (0x%08lX)\n", hr);
        return false;
    }

    ComPtr<ID3D12RootSignatureDeserializer> deser11;
    hr = api.deserialize(blob11->GetBufferPointer(), blob11->GetBufferSize(),
                         IID_PPV_ARGS(deser11.GetAddressOf()));
    if (FAILED(hr) || !deser11 || !deser11->GetRootSignatureDesc() ||
        deser11->GetRootSignatureDesc()->Flags != expectedStandardFlags ||
        deser11->GetRootSignatureDesc()->NumParameters != 2u) {
        std::fprintf(stderr, "FAIL: v1.1 deserialization mismatch (0x%08lX)\n", hr);
        return false;
    }
    std::printf("PASS: v1.1 root signature serialized (%zu bytes) and deserialized cleanly\n",
                blob11->GetBufferSize());

    // 3. Xbox-only high flag bits sanitization on v1.0 & v1.1 (must preserve desktop flags!)
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC xboxDesc10 = desc10;
    const D3D12_ROOT_SIGNATURE_FLAGS expectedSanitized10 =
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
        D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS;
    xboxDesc10.Desc_1_0.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(
        static_cast<UINT>(expectedSanitized10) | 0x80000000u | 0x00010000u);

    ComPtr<ID3DBlob> sanitizedBlob10;
    ComPtr<ID3DBlob> errBlob10;
    hr = api.serialize(&xboxDesc10, sanitizedBlob10.GetAddressOf(), errBlob10.GetAddressOf());
    if (FAILED(hr) || !sanitizedBlob10 || sanitizedBlob10->GetBufferSize() == 0) {
        std::fprintf(stderr, "FAIL: Xbox-flag v1.0 sanitization failed (0x%08lX)\n", hr);
        return false;
    }
    ComPtr<ID3D12RootSignatureDeserializer> deserXbox10;
    hr = api.deserialize(sanitizedBlob10->GetBufferPointer(), sanitizedBlob10->GetBufferSize(),
                         IID_PPV_ARGS(deserXbox10.GetAddressOf()));
    if (FAILED(hr) || !deserXbox10 || !deserXbox10->GetRootSignatureDesc() ||
        deserXbox10->GetRootSignatureDesc()->Flags != expectedSanitized10) {
        std::fputs("FAIL: Xbox-flag v1.0 sanitized flags were not preserved cleanly\n", stderr);
        return false;
    }

    // v1.1 with Xbox high bits in both top-level Flags and descriptor range Flags
    D3D12_DESCRIPTOR_RANGE1 xboxRange11 = range11;
    xboxRange11.Flags = static_cast<D3D12_DESCRIPTOR_RANGE_FLAGS>(
        static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC) | 0x40000000u);
    std::array<D3D12_ROOT_PARAMETER1, 2> xboxParams11 = params11;
    xboxParams11[1].DescriptorTable.pDescriptorRanges = &xboxRange11;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC xboxDesc11{};
    xboxDesc11.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    xboxDesc11.Desc_1_1.NumParameters = static_cast<UINT>(xboxParams11.size());
    xboxDesc11.Desc_1_1.pParameters = xboxParams11.data();
    xboxDesc11.Desc_1_1.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(
        static_cast<UINT>(expectedStandardFlags) | 0x80000000u | 0x10000000u);

    ComPtr<ID3DBlob> sanitizedBlob11;
    hr = api.serialize(&xboxDesc11, sanitizedBlob11.GetAddressOf(), nullptr);
    if (FAILED(hr) || !sanitizedBlob11 || sanitizedBlob11->GetBufferSize() == 0) {
        std::fprintf(stderr, "FAIL: Xbox-flag v1.1 sanitization failed (0x%08lX)\n", hr);
        return false;
    }
    ComPtr<ID3D12RootSignatureDeserializer> deserXbox11;
    hr = api.deserialize(sanitizedBlob11->GetBufferPointer(), sanitizedBlob11->GetBufferSize(),
                         IID_PPV_ARGS(deserXbox11.GetAddressOf()));
    if (FAILED(hr) || !deserXbox11 || !deserXbox11->GetRootSignatureDesc() ||
        deserXbox11->GetRootSignatureDesc()->Flags != expectedStandardFlags) {
        std::fputs("FAIL: Xbox-flag v1.1 sanitized flags did not preserve standard flags\n", stderr);
        return false;
    }
    outSanitizedBlob = sanitizedBlob11;
    std::puts("PASS: Xbox-only high root-signature flag bits sanitized cleanly for v1.0 & v1.1 while preserving standard flags");

    // 4. Invalid inputs must still be rejected cleanly
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC badVer{};
    badVer.Version = static_cast<D3D_ROOT_SIGNATURE_VERSION>(0);
    ComPtr<ID3DBlob> rejectedBlob;
    ComPtr<ID3DBlob> diagBlob;
    hr = api.serialize(&badVer, rejectedBlob.GetAddressOf(), diagBlob.GetAddressOf());
    if (!FAILED(hr) || rejectedBlob) {
        std::fprintf(stderr, "FAIL: expected invalid version rejection (0x%08lX)\n", hr);
        return false;
    }

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC nullParams{};
    nullParams.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    nullParams.Desc_1_0.NumParameters = 1u;
    nullParams.Desc_1_0.pParameters = nullptr;
    hr = api.serialize(&nullParams, rejectedBlob.ReleaseAndGetAddressOf(), nullptr);
    if (!FAILED(hr) || rejectedBlob) {
        std::fprintf(stderr, "FAIL: expected null pParameters rejection (0x%08lX)\n", hr);
        return false;
    }

    constexpr unsigned char malformed[] = {0xDE, 0xAD, 0xBE, 0xEF};
    ComPtr<ID3D12RootSignatureDeserializer> badDeser;
    hr = api.deserialize(malformed, sizeof(malformed), IID_PPV_ARGS(badDeser.GetAddressOf()));
    if (!FAILED(hr) || badDeser) {
        std::fprintf(stderr, "FAIL: expected malformed blob rejection (0x%08lX)\n", hr);
        return false;
    }
    std::puts("PASS: invalid root signature version, null parameter array, and malformed blob rejected");
    return true;
}

bool CreateTexture2DAndVerify(
    ID3D12Device* device,
    DXGI_FORMAT format,
    UINT width,
    UINT height,
    const char* label)
{
    D3D12_HEAP_PROPERTIES heapProps{};
    heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
    heapProps.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    heapProps.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    heapProps.CreationNodeMask = 1u;
    heapProps.VisibleNodeMask = 1u;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Alignment = 0;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.Format = format;
    desc.SampleDesc = {1u, 0u};
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    ID3D12Resource* rawTex = nullptr;
    const HRESULT hr = device->CreateCommittedResource(
        &heapProps,
        D3D12_HEAP_FLAG_NONE,
        &desc,
        D3D12_RESOURCE_STATE_COMMON,
        nullptr,
        __uuidof(ID3D12Resource),
        reinterpret_cast<void**>(&rawTex));
    if (FAILED(hr) || !rawTex) {
        std::fprintf(stderr, "FAIL: CreateCommittedResource(%s) failed (0x%08lX)\n", label, hr);
        return false;
    }

    const D3D12_RESOURCE_DESC actual = rawTex->GetDesc();
    const ULONG remaining = rawTex->Release();
    if (actual.Format != format || actual.Width != width || actual.Height != height) {
        std::fprintf(stderr, "FAIL: committed resource %s desc mismatch\n", label);
        return false;
    }
    if (remaining != 0u) {
        std::fprintf(stderr, "FAIL: committed resource %s leaked (refcount=%lu)\n", label, remaining);
        return false;
    }
    std::printf("PASS: created and released committed %s texture (%ux%u, refcount->0)\n",
                label, width, height);
    return true;
}

bool AcquireSystemWarpAdapter(ComPtr<IDXGIAdapter1>& outWarp)
{
    wchar_t path[MAX_PATH];
    const UINT len = GetSystemDirectoryW(path, ARRAYSIZE(path));
    constexpr wchar_t suffix[] = L"\\dxgi.dll";
    if (len == 0 || len > ARRAYSIZE(path) - ARRAYSIZE(suffix)) {
        return false;
    }
    std::wmemcpy(path + len, suffix, ARRAYSIZE(suffix));
    HMODULE dxgi = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dxgi) {
        return false;
    }
    const auto createFactory1 = std::bit_cast<PFN_CREATE_DXGI_FACTORY_1>(
        GetProcAddress(dxgi, "CreateDXGIFactory1"));
    bool ok = false;
    if (createFactory1) {
        ComPtr<IDXGIFactory4> factory4;
        if (SUCCEEDED(createFactory1(__uuidof(IDXGIFactory4),
                                     reinterpret_cast<void**>(factory4.GetAddressOf()))) &&
            factory4) {
            ok = SUCCEEDED(factory4->EnumWarpAdapter(
                     __uuidof(IDXGIAdapter1),
                     reinterpret_cast<void**>(outWarp.GetAddressOf()))) &&
                 (outWarp != nullptr);
        }
    }
    FreeLibrary(dxgi);
    return ok;
}

bool TestScarlettCommandObjects(void* device, ID3D12Device* desktop, const FARPROC* vtable)
{
    using CreateQueue = HRESULT (STDMETHODCALLTYPE*)(void*, const ScarlettCommandQueueDesc*, REFIID, void**);
    using CreateDirectQueue = HRESULT (STDMETHODCALLTYPE*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
    using TimestampFrequency = HRESULT (STDMETHODCALLTYPE*)(void*, UINT64*);
    using Signal = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64);
    using CreateList = HRESULT (STDMETHODCALLTYPE*)(void*, const ScarlettCommandListDesc*,
        ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    using Close = HRESULT (STDMETHODCALLTYPE*)(void*);
    using Release = ULONG (STDMETHODCALLTYPE*)(void*);
    using Record = HRESULT (STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT, UINT64);
    using WaitFrame = HRESULT (STDMETHODCALLTYPE*)(void*, UINT, UINT, const void*, UINT, UINT64*);
    const auto createQueue = std::bit_cast<CreateQueue>(vtable[0x180 / sizeof(FARPROC)]);
    const auto createList = std::bit_cast<CreateList>(vtable[0x248 / sizeof(FARPROC)]);
    const ScarlettCommandQueueDesc queueDesc{D3D12_COMMAND_LIST_TYPE_COMPUTE,
        D3D12_COMMAND_QUEUE_FLAG_NONE, 3, 0};
    ComPtr<IUnknown> computeQueue;
    if (FAILED(createQueue(device, &queueDesc, __uuidof(ID3D12CommandQueue),
                           reinterpret_cast<void**>(computeQueue.GetAddressOf()))) || !computeQueue) {
        std::fputs("FAIL: Scarlett slot 0x180 did not create a compute queue\n", stderr);
        return false;
    }
    const auto createDirectQueue = std::bit_cast<CreateDirectQueue>(vtable[0x40 / sizeof(FARPROC)]);
    const D3D12_COMMAND_QUEUE_DESC directDesc{};
    ComPtr<IUnknown> directQueue;
    if (FAILED(createDirectQueue(device, &directDesc, __uuidof(ID3D12CommandQueue),
                                 reinterpret_cast<void**>(directQueue.GetAddressOf()))) || !directQueue) {
        std::fputs("FAIL: Scarlett slot 0x40 did not create a direct queue\n", stderr);
        return false;
    }
    const auto queueTable = *reinterpret_cast<const FARPROC* const*>(directQueue.Get());
    const auto frequency = std::bit_cast<TimestampFrequency>(queueTable[0x90 / sizeof(FARPROC)]);
    constexpr UINT64 guard = 0xBC67EADBA0784512ULL;
    UINT64 output[2]{0, guard};
    if (!frequency || FAILED(frequency(directQueue.Get(), output)) || output[0] == 0 || output[1] != guard) {
        std::fputs("FAIL: Scarlett slot 0x90 did not write exactly one GPU timestamp frequency\n", stderr);
        return false;
    }
    ComPtr<ID3D12Fence> fence;
    if (FAILED(desktop->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
        std::fputs("FAIL: CreateFence failed for the Scarlett queue signal test\n", stderr);
        return false;
    }
    const auto signal = std::bit_cast<Signal>(queueTable[0x80 / sizeof(FARPROC)]);
    HANDLE completed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!completed) {
        std::fputs("FAIL: CreateEventW failed for the Scarlett queue signal test\n", stderr);
        return false;
    }
    constexpr UINT64 fenceValue = 7;
    const bool fencePassed = signal && SUCCEEDED(signal(directQueue.Get(), fence.Get(), fenceValue)) &&
        SUCCEEDED(fence->SetEventOnCompletion(fenceValue, completed)) &&
        WaitForSingleObject(completed, 5000) == WAIT_OBJECT_0 && fence->GetCompletedValue() == fenceValue;
    CloseHandle(completed);
    if (!fencePassed) {
        std::fputs("FAIL: Scarlett slot 0x80 did not signal the native D3D12 fence\n", stderr);
        return false;
    }

    ComPtr<ID3D12CommandAllocator> allocator;
    if (FAILED(desktop->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              IID_PPV_ARGS(allocator.GetAddressOf())))) {
        std::fputs("FAIL: CreateCommandAllocator failed for the Scarlett command-list test\n", stderr);
        return false;
    }
    const ScarlettCommandListDesc listDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 2, 1, 0};
    void* list = nullptr;
    if (FAILED(createList(device, &listDesc, allocator.Get(), nullptr, kScarlettGraphicsCommandListIid, &list))
        || !list) {
        std::fputs("FAIL: Scarlett slot 0x248 rejected the startup command-list descriptor\n", stderr);
        return false;
    }
    const FARPROC* listVtable = *static_cast<const FARPROC* const*>(list);
    const auto record = std::bit_cast<Record>(listVtable[0x420 / sizeof(FARPROC)]);
    const auto close = std::bit_cast<Close>(listVtable[0x48 / sizeof(FARPROC)]);
    const auto release = std::bit_cast<Release>(listVtable[2]);
    const HRESULT recordHr = record(list, 0x700000, 0, 0, 0xffffffffff00ULL);
    const HRESULT closeHr = close(list);
    const ULONG refs = release(list);
    const bool mock = ScarlettGraphicsMockEnabled();
    const HRESULT expected = mock ? S_OK : E_NOTIMPL;
    using Slot328 = void (STDMETHODCALLTYPE*)(void*, UINT, UINT);
    using DispatchMeshX = void (STDMETHODCALLTYPE*)(void*, UINT, UINT64, UINT64, UINT64);
    using DispatchMesh = void (STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT);
    bool extraSlotsPassed = false;
    void* list2 = nullptr;
    if (SUCCEEDED(allocator->Reset()) &&
        SUCCEEDED(createList(device, &listDesc, allocator.Get(), nullptr, kScarlettGraphicsCommandListIid, &list2)) &&
        list2) {
        const FARPROC* list2Vtable = *static_cast<const FARPROC* const*>(list2);
        const auto slot328 = std::bit_cast<Slot328>(list2Vtable[0x328 / sizeof(FARPROC)]);
        const auto meshX = std::bit_cast<DispatchMeshX>(list2Vtable[0x320 / sizeof(FARPROC)]);
        const auto mesh = std::bit_cast<DispatchMesh>(list2Vtable[0x408 / sizeof(FARPROC)]);
        slot328(list2, 2u, 1u);
        meshX(list2, 0x34u, 0ull, 0ull, 0ull);
        mesh(list2, 0x34u, 1u, 1u);
        extraSlotsPassed = close(list2) == expected && release(list2) == 0;
    }
    const auto waitFrame = std::bit_cast<WaitFrame>(vtable[0x280 / sizeof(FARPROC)]);
    UINT64 firstToken = 1;
    UINT64 secondToken = 1;
    const HRESULT firstWait = waitFrame(device, 0, 0, nullptr, 0, &firstToken);
    const HRESULT secondWait = waitFrame(device, 0, 0, nullptr, 0, &secondToken);
    const bool tokensMatch = mock ? firstToken != 0 && secondToken == firstToken + 1
                                  : firstToken == 0 && secondToken == 0;
    const bool passed = recordHr == expected && closeHr == expected && refs == 0 && extraSlotsPassed &&
        firstWait == expected && secondWait == expected && tokensMatch;
    std::puts(passed
        ? "PASS: Scarlett queue and list creation and console-only recording status"
        : "FAIL: Scarlett command-list error propagation or lifetime mismatch");
    return passed;
}

bool TestScarlettPipelineStream(void* device, const FARPROC* vtable, ID3DBlob* rootBlob)
{
    using CreateStream = HRESULT (STDMETHODCALLTYPE*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
    using CreateRoot = HRESULT (STDMETHODCALLTYPE*)(void*, UINT, const void*, SIZE_T, REFIID, void**);
    const auto create = std::bit_cast<CreateStream>(vtable[0x2B0 / sizeof(FARPROC)]);
    const auto createRoot = std::bit_cast<CreateRoot>(vtable[0x80 / sizeof(FARPROC)]);
    ComPtr<ID3D12RootSignature> root;
    if (FAILED(createRoot(device, 0, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(),
                          IID_PPV_ARGS(root.GetAddressOf())))) {
        std::fputs("FAIL: Scarlett graphics pipeline stream test could not create its root signature\n", stderr);
        return false;
    }
    std::array<unsigned char, 0x2B0> bytes{};
    const auto put = [&bytes]<typename T>(size_t offset, const T& value) {
        std::memcpy(bytes.data() + offset, &value, sizeof(value));
    };
    put(0x8, root.Get());
    const D3D12_SHADER_BYTECODE pixelShaderMarker{nullptr, 1};
    put(0x30, pixelShaderMarker);
    put(0x280, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS);
    put(0x284, DXGI_FORMAT_R8G8B8A8_UNORM);
    put(0x2A4, 1u);
    put(0x2A8, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT);
    const D3D12_PIPELINE_STATE_STREAM_DESC stream{bytes.size(), bytes.data()};
    ComPtr<ID3D12PipelineState> pipeline;
    const HRESULT hr = create(device, &stream, IID_PPV_ARGS(pipeline.GetAddressOf()));
    const bool passed = ScarlettGraphicsMockEnabled() ? hr == S_OK && pipeline : hr == E_NOTIMPL && !pipeline;
    if (!passed) {
        std::fprintf(stderr, "FAIL: Scarlett graphics pipeline stream returned 0x%08lX\n", hr);
    }
    return passed;
}

bool TestScarlettDeviceAbi(const LoadedExports& api, ID3D12Device* desktop, ID3DBlob* rootBlob)
{
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = D3D12XBOX_SCARLETT_CREATE_VERSION;
    params.GraphicsCommandQueueRingSizeBytes = 1024u * 1024u;
    void* device = nullptr;
    const HRESULT hr = api.createDevice(nullptr, &params, __uuidof(ID3D12Device11), &device);
    if (FAILED(hr) || !device) {
        std::fprintf(stderr, "FAIL: Scarlett device creation returned 0x%08lX\n", hr);
        return false;
    }

    using Query = HRESULT (STDMETHODCALLTYPE*)(void*, REFIID, void**);
    using Release = ULONG (STDMETHODCALLTYPE*)(void*);
    using HeapProperties = D3D12_HEAP_PROPERTIES* (STDMETHODCALLTYPE*)(
        D3D12_HEAP_PROPERTIES*, void*, UINT, D3D12_HEAP_TYPE);
    using AllocationInfo = D3D12_RESOURCE_ALLOCATION_INFO* (STDMETHODCALLTYPE*)(
        D3D12_RESOURCE_ALLOCATION_INFO*, void*, UINT, UINT, const D3D12_RESOURCE_DESC*);
    const FARPROC* vtable = *static_cast<const FARPROC* const*>(device);
    const auto query = std::bit_cast<Query>(vtable[0]);
    const auto release = std::bit_cast<Release>(vtable[2]);
    const auto heapProperties = std::bit_cast<HeapProperties>(vtable[0xD0 / sizeof(FARPROC)]);
    const auto allocationInfo = std::bit_cast<AllocationInfo>(vtable[0xC8 / sizeof(FARPROC)]);

    void* queried = nullptr;
    bool passed = query(device, __uuidof(ID3D12Device11), &queried) == S_OK && queried == device;
    if (queried == device) {
        passed &= release(queried) == 1;
    }

    for (D3D12_HEAP_TYPE type : {D3D12_HEAP_TYPE_DEFAULT, D3D12_HEAP_TYPE_UPLOAD,
                               D3D12_HEAP_TYPE_READBACK}) {
        const auto expected = desktop->GetCustomHeapProperties(1, type);
        D3D12_HEAP_PROPERTIES actual{};
        passed &= heapProperties(&actual, device, 1, type) == &actual &&
                  actual.Type == expected.Type &&
                  actual.CPUPageProperty == expected.CPUPageProperty &&
                  actual.MemoryPoolPreference == expected.MemoryPoolPreference &&
                  actual.CreationNodeMask == expected.CreationNodeMask &&
                  actual.VisibleNodeMask == expected.VisibleNodeMask;
    }

    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = 65536;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const auto expected = desktop->GetResourceAllocationInfo(1, 1, &buffer);
    D3D12_RESOURCE_ALLOCATION_INFO actual{};
    passed &= allocationInfo(&actual, device, 1, 1, &buffer) == &actual &&
              actual.SizeInBytes == expected.SizeInBytes && actual.Alignment == expected.Alignment;

    // Verify RDNA2 narrow tiled texture allocation floor when graphics mock is active.
    {
        wchar_t prevMock[8]{};
        const DWORD prevMockLen = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_MOCK", prevMock, 8);
        SetEnvironmentVariableW(L"PC_COMPAT_D3D12_MOCK", L"1");
        struct TiledCase {
            D3D12_RESOURCE_DIMENSION dimension;
            UINT64 width;
            UINT height;
            UINT16 depthOrArray;
            UINT16 mips;
            DXGI_FORMAT format;
            UINT64 alignment;
            D3D12_TEXTURE_LAYOUT layout;
            UINT64 minExpectedBytes;
            UINT64 maxExpectedBytes;
        };
        const TiledCase cases[] = {
            {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1024, 4, 1, 1, DXGI_FORMAT_BC6H_UF16, D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x10000ull, 0x10000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 256, 4, 1, 1, DXGI_FORMAT_BC6H_UF16, D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x4000ull, 0x4000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 512, 4, 1, 1, DXGI_FORMAT_BC3_UNORM, D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x8000ull, 0x8000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1024, 4, 1, 1, DXGI_FORMAT_BC1_UNORM, D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x8000ull, 0x8000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 128, 4, 1, 1, DXGI_FORMAT_R16G16B16A16_UNORM, D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x4000ull, 0x4000ull},
            // Multi-mip small textures must NOT be over-allocated past a single 4 KiB tile.
            {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 4, 4, 1, 3, DXGI_FORMAT_B8G8R8A8_UNORM, D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x1000ull, 0x1000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 8, 8, 1, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x1000ull, 0x1000ull},
            // Multi-mip 4 KiB RDNA2 mip-tail cases verified against all 57 .ttpf archives.
            {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 128, 64, 1, 5, DXGI_FORMAT_BC5_UNORM, D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x4000ull, 0x4000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 128, 128, 1, 8, DXGI_FORMAT_BC1_UNORM, D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x3000ull, 0x3000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 512, 64, 1, 9, DXGI_FORMAT_BC7_UNORM, D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x10000ull, 0x10000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 64, 512, 1, 9, DXGI_FORMAT_BC1_UNORM, D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0xF000ull, 0xF000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 16, 16, 6, 5, DXGI_FORMAT_BC7_UNORM, D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x6000ull, 0x6000ull},
            // 64 KiB Standard Swizzle 3D textures (matching ttdb_graphics.ttpf TEX[200]/[575]/[901]).
            {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 256, 32, 8, 1, DXGI_FORMAT_R16_FLOAT, 0, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x40000ull, 0x40000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 256, 32, 8, 1, DXGI_FORMAT_R16_FLOAT, 0, static_cast<D3D12_TEXTURE_LAYOUT>(0x105), 0x40000ull, 0x40000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 256, 32, 8, 1, DXGI_FORMAT_R16_FLOAT, D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x40000ull, 0x40000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 32, 64, 32, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x80000ull, 0x80000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 32, 32, 32, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x40000ull, 0x40000ull},
        };
        for (const auto& tc : cases) {
            D3D12_RESOURCE_DESC tex{};
            tex.Dimension = tc.dimension;
            tex.Alignment = tc.alignment;
            tex.Width = tc.width;
            tex.Height = tc.height;
            tex.DepthOrArraySize = tc.depthOrArray;
            tex.MipLevels = tc.mips;
            tex.Format = tc.format;
            tex.SampleDesc = {1, 0};
            tex.Layout = tc.layout;
            D3D12_RESOURCE_ALLOCATION_INFO info{};
            const bool ok = allocationInfo(&info, device, 1, 1, &tex) == &info &&
                            info.SizeInBytes >= tc.minExpectedBytes &&
                            info.SizeInBytes <= tc.maxExpectedBytes &&
                            info.SizeInBytes != UINT64_MAX;
            if (!ok) {
                std::fprintf(stderr, "FAIL: Scarlett tiled allocation dim=%u %llux%ux%u mips=%u fmt=%u returned (%llu, %llu), expected [%llu..%llu]\n",
                             static_cast<UINT>(tc.dimension), tc.width, tc.height, tc.depthOrArray, tc.mips, static_cast<UINT>(tc.format),
                             info.SizeInBytes, info.Alignment, tc.minExpectedBytes, tc.maxExpectedBytes);
                passed = false;
            }
        }
        SetEnvironmentVariableW(L"PC_COMPAT_D3D12_MOCK", prevMockLen > 0 ? prevMock : nullptr);
    }
    const bool commandObjectsPassed = TestScarlettCommandObjects(device, desktop, vtable);
    const bool pipelineStreamPassed = TestScarlettPipelineStream(device, vtable, rootBlob);
    passed &= release(device) == 0;

    std::puts(passed
        ? "PASS: Scarlett vtable returns native heap properties and allocation info using its result-first ABI"
        : "FAIL: Scarlett heap/allocation ABI or COM lifetime mismatch");
    return passed && commandObjectsPassed && pipelineStreamPassed;
}

bool TestXboxCreateDevice(
    const LoadedExports& api,
    const D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS& expectedVm,
    ID3DBlob* sanitizedRootSigBlob)
{
    // 1. Validation & zero-out-on-error checks
    HRESULT hr = api.createDevice(nullptr, nullptr, __uuidof(ID3D12Device), nullptr);
    if (hr != E_POINTER) {
        std::fprintf(stderr, "FAIL: null ppvDevice returned 0x%08lX (expected E_POINTER)\n", hr);
        return false;
    }

    void* sentinel = reinterpret_cast<void*>(static_cast<uintptr_t>(0xDEADBEEFULL));
    D3D12XBOX_CREATE_DEVICE_PARAMETERS badParams{};
    badParams.Version = 0xFFFFFFFFu;
    hr = api.createDevice(nullptr, &badParams, __uuidof(ID3D12Device), &sentinel);
    if (hr != E_INVALIDARG || sentinel != nullptr) {
        std::fprintf(stderr, "FAIL: invalid Version check failed (hr=0x%08lX, out=%p)\n", hr, sentinel);
        return false;
    }

    sentinel = reinterpret_cast<void*>(static_cast<uintptr_t>(0xDEADBEEFULL));
    D3D12XBOX_CREATE_DEVICE_PARAMETERS badRing{};
    badRing.Version = D3D12_SDK_VERSION;
    badRing.GraphicsCommandQueueRingSizeBytes = 123u;
    hr = api.createDevice(nullptr, &badRing, __uuidof(ID3D12Device), &sentinel);
    if (hr != E_INVALIDARG || sentinel != nullptr) {
        std::fprintf(stderr, "FAIL: misaligned ring size check failed (hr=0x%08lX, out=%p)\n", hr, sentinel);
        return false;
    }

    // Unsupported IID must fail with E_NOINTERFACE and zero out ppvDevice
    constexpr GUID kBogusIid = {
        0x11112222u, 0x3333u, 0x4444u, {0x55u, 0x66u, 0x77u, 0x88u, 0x99u, 0xAAu, 0xBBu, 0xCCu}
    };
    sentinel = reinterpret_cast<void*>(static_cast<uintptr_t>(0xDEADBEEFULL));
    hr = api.createDevice(nullptr, nullptr, kBogusIid, &sentinel);
    if (hr != E_NOINTERFACE || sentinel != nullptr) {
        std::fprintf(stderr, "FAIL: unknown IID check failed (hr=0x%08lX, out=%p)\n", hr, sentinel);
        return false;
    }
    std::puts("PASS: D3D12XboxCreateDevice parameter & IID validation zeroed output on all errors");

    // 2. Live Desktop ID3D12Device creation
    D3D12XBOX_CREATE_DEVICE_PARAMETERS createParams{};
    createParams.Version = D3D12_SDK_VERSION;
    createParams.ProcessDebugFlags = D3D12XBOX_PROCESS_DEBUG_FLAG_NONE;
    createParams.GraphicsCommandQueueRingSizeBytes = 512u * 1024u;
    createParams.GraphicsScratchMemorySizeBytes = 1024u * 1024u;
    createParams.ComputeScratchMemorySizeBytes = 512u * 1024u;
    createParams.CreateDeviceFlags = D3D12XBOX_CREATE_DEVICE_FLAG_REQUIRE_SYNC_TO_VBLANK;
    createParams.AutoDepthStencil = TRUE;

    ID3D12Device* rawDevice = nullptr;
    hr = api.createDevice(nullptr, &createParams, __uuidof(ID3D12Device),
                          reinterpret_cast<void**>(&rawDevice));
    if (FAILED(hr) || !rawDevice) {
        std::fprintf(stderr, "FAIL: D3D12XboxCreateDevice(ID3D12Device) failed (0x%08lX)\n", hr);
        return false;
    }

    const UINT nodeCount = rawDevice->GetNodeCount();
    if (nodeCount < 1u) {
        std::fprintf(stderr, "FAIL: unexpected GetNodeCount()=%u\n", nodeCount);
        rawDevice->Release();
        return false;
    }
    std::printf("PASS: live Desktop ID3D12Device created (GetNodeCount=%u)\n", nodeCount);

    // Create real direct command queue
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    queueDesc.NodeMask = 0u;

    ID3D12CommandQueue* rawQueue = nullptr;
    hr = rawDevice->CreateCommandQueue(&queueDesc, __uuidof(ID3D12CommandQueue),
                                       reinterpret_cast<void**>(&rawQueue));
    if (FAILED(hr) || !rawQueue) {
        std::fprintf(stderr, "FAIL: CreateCommandQueue failed (0x%08lX)\n", hr);
        rawDevice->Release();
        return false;
    }
    const ULONG queueRem = rawQueue->Release();
    if (queueRem != 0u) {
        std::fprintf(stderr, "FAIL: ID3D12CommandQueue leaked (refcount=%lu)\n", queueRem);
        rawDevice->Release();
        return false;
    }
    std::puts("PASS: created and released live ID3D12CommandQueue (refcount->0)");

    // Bind our sanitized Xbox root signature blob on the live Desktop ID3D12Device!
    ID3D12RootSignature* rawRootSig = nullptr;
    hr = rawDevice->CreateRootSignature(
        0u,
        sanitizedRootSigBlob->GetBufferPointer(),
        sanitizedRootSigBlob->GetBufferSize(),
        __uuidof(ID3D12RootSignature),
        reinterpret_cast<void**>(&rawRootSig));
    if (FAILED(hr) || !rawRootSig) {
        std::fprintf(stderr, "FAIL: CreateRootSignature with sanitized blob failed (0x%08lX)\n", hr);
        rawDevice->Release();
        return false;
    }
    const ULONG rsRem = rawRootSig->Release();
    if (rsRem != 0u) {
        std::fprintf(stderr, "FAIL: ID3D12RootSignature leaked (refcount=%lu)\n", rsRem);
        rawDevice->Release();
        return false;
    }
    std::puts("PASS: live ID3D12Device accepted sanitized Xbox root signature blob (refcount->0)");

    // Create real committed BC7_UNORM and R8G8B8A8_UNORM resources
    if (!CreateTexture2DAndVerify(rawDevice, DXGI_FORMAT_BC7_UNORM, 256u, 256u, "BC7_UNORM") ||
        !CreateTexture2DAndVerify(rawDevice, DXGI_FORMAT_R8G8B8A8_UNORM, 128u, 128u, "R8G8B8A8_UNORM")) {
        rawDevice->Release();
        return false;
    }

    const bool scarlettPassed = TestScarlettDeviceAbi(api, rawDevice, sanitizedRootSigBlob);
    const ULONG devRem = rawDevice->Release();
    if (!scarlettPassed) {
        return false;
    }
    if (devRem != 0u) {
        std::fprintf(stderr, "FAIL: live ID3D12Device leaked (refcount=%lu)\n", devRem);
        return false;
    }
    std::puts("PASS: live Desktop ID3D12Device released cleanly (refcount->0)");

    // 3. Xbox-specific COM proxy wrapper (IID_ID3D12XboxDeviceCompat)
    ID3D12XboxDeviceCompat* xboxProxy = nullptr;
    hr = api.createDevice(nullptr, &createParams, IID_ID3D12XboxDeviceCompat,
                          reinterpret_cast<void**>(&xboxProxy));
    if (FAILED(hr) || !xboxProxy) {
        std::fprintf(stderr, "FAIL: D3D12XboxCreateDevice(IID_ID3D12XboxDeviceCompat) failed (0x%08lX)\n", hr);
        return false;
    }

    D3D12XBOX_CREATE_DEVICE_PARAMETERS recordedCreate{};
    D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS recordedVm{};
    if (FAILED(xboxProxy->GetCreateParameters(&recordedCreate)) ||
        FAILED(xboxProxy->GetVirtualMemoryParameters(&recordedVm))) {
        std::fputs("FAIL: proxy parameter getters failed\n", stderr);
        xboxProxy->Release();
        return false;
    }
    if (recordedCreate.Version != createParams.Version ||
        recordedCreate.GraphicsCommandQueueRingSizeBytes != createParams.GraphicsCommandQueueRingSizeBytes ||
        recordedCreate.GraphicsScratchMemorySizeBytes != createParams.GraphicsScratchMemorySizeBytes ||
        recordedCreate.AutoDepthStencil != TRUE) {
        std::fputs("FAIL: recorded create parameters mismatch on proxy\n", stderr);
        xboxProxy->Release();
        return false;
    }
    if (recordedVm.PageSizeBytes != expectedVm.PageSizeBytes ||
        recordedVm.GraphicsVaPoolSizeBytes != expectedVm.GraphicsVaPoolSizeBytes ||
        recordedVm.ComputeVaPoolSizeBytes != expectedVm.ComputeVaPoolSizeBytes ||
        recordedVm.SharedVaPoolSizeBytes != expectedVm.SharedVaPoolSizeBytes ||
        recordedVm.Flags != expectedVm.Flags) {
        std::fputs("FAIL: recorded virtual memory parameters mismatch on proxy\n", stderr);
        xboxProxy->Release();
        return false;
    }
    std::printf("PASS: Xbox COM proxy recorded create & VM params (adapter=%s, featureLevel=0x%X, nodeCount=%u)\n",
                xboxProxy->IsWarpFallback() ? "WARP" : "Hardware",
                static_cast<unsigned>(xboxProxy->GetNegotiatedFeatureLevel()),
                xboxProxy->GetNodeCount());

    // Verify COM QueryInterface on proxy (ID3D12Device, unknown)
    ID3D12Device* qiDevice = nullptr;
    if (FAILED(xboxProxy->QueryInterface(__uuidof(ID3D12Device), reinterpret_cast<void**>(&qiDevice))) ||
        !qiDevice) {
        std::fputs("FAIL: proxy QueryInterface(ID3D12Device) failed\n", stderr);
        xboxProxy->Release();
        return false;
    }
    if (!CreateTexture2DAndVerify(qiDevice, DXGI_FORMAT_BC7_UNORM, 64u, 64u, "Proxy-BC7_UNORM") ||
        !CreateTexture2DAndVerify(qiDevice, DXGI_FORMAT_BC2_UNORM, 64u, 64u, "Proxy-BC2_UNORM")) {
        qiDevice->Release();
        xboxProxy->Release();
        return false;
    }
    qiDevice->Release();

    void* badQi = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234ULL));
    if (xboxProxy->QueryInterface(kBogusIid, &badQi) != E_NOINTERFACE || badQi != nullptr) {
        std::fputs("FAIL: proxy unknown QI did not return E_NOINTERFACE/nullptr\n", stderr);
        xboxProxy->Release();
        return false;
    }

    // Verify workspace DXGI format validation helpers (71/72/73/74/75/98/99/28)
    D3D12XBOX_DXGI_FORMAT_INFO fmtInfo{};
    if (FAILED(xboxProxy->ValidateXboxDxgiFormat(DXGI_FORMAT_BC2_TYPELESS, &fmtInfo)) ||
        !fmtInfo.IsRecognizedWorkspaceFormat ||
        fmtInfo.ConcreteDesktopFormat != DXGI_FORMAT_BC2_UNORM ||
        fmtInfo.BytesPerElementOrBlock != 16u ||
        !fmtInfo.IsBlockCompressed ||
        (fmtInfo.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) == 0) {
        std::fputs("FAIL: ValidateXboxDxgiFormat(BC2_TYPELESS=73 -> BC2_UNORM=74) failed\n", stderr);
        xboxProxy->Release();
        return false;
    }
    if (FAILED(xboxProxy->ValidateXboxDxgiFormat(DXGI_FORMAT_BC1_UNORM_SRGB, &fmtInfo)) ||
        fmtInfo.BytesPerElementOrBlock != 8u || !fmtInfo.IsSrgb || !fmtInfo.IsBlockCompressed ||
        (fmtInfo.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) == 0) {
        std::fputs("FAIL: ValidateXboxDxgiFormat(BC1_UNORM_SRGB=72) failed\n", stderr);
        xboxProxy->Release();
        return false;
    }
    if (FAILED(xboxProxy->ValidateXboxDxgiFormat(DXGI_FORMAT_BC7_UNORM, &fmtInfo)) ||
        fmtInfo.BytesPerElementOrBlock != 16u || fmtInfo.IsSrgb || !fmtInfo.IsBlockCompressed ||
        (fmtInfo.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) == 0) {
        std::fputs("FAIL: ValidateXboxDxgiFormat(BC7_UNORM=98) failed\n", stderr);
        xboxProxy->Release();
        return false;
    }
    if (FAILED(xboxProxy->ValidateXboxDxgiFormat(DXGI_FORMAT_R8G8B8A8_UNORM, &fmtInfo)) ||
        fmtInfo.BytesPerElementOrBlock != 4u || fmtInfo.IsBlockCompressed ||
        (fmtInfo.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) == 0) {
        std::fputs("FAIL: ValidateXboxDxgiFormat(R8G8B8A8_UNORM=28) failed\n", stderr);
        xboxProxy->Release();
        return false;
    }
    if (xboxProxy->ValidateXboxDxgiFormat(DXGI_FORMAT_UNKNOWN, &fmtInfo) != E_INVALIDARG) {
        std::fputs("FAIL: ValidateXboxDxgiFormat(UNKNOWN) did not return E_INVALIDARG\n", stderr);
        xboxProxy->Release();
        return false;
    }
    std::puts("PASS: Xbox COM proxy ValidateXboxDxgiFormat verified BC1/BC2_TYPELESS->BC2_UNORM/BC7/RGBA8 against live GPU");

    const ULONG proxyRem = xboxProxy->Release();
    if (proxyRem != 0u) {
        std::fprintf(stderr, "FAIL: Xbox COM proxy leaked (refcount=%lu)\n", proxyRem);
        return false;
    }
    std::puts("PASS: Xbox COM proxy released cleanly (refcount->0)");

    // 4. Explicit IID_ID3D12DeviceX creation + explicit WARP adapter path
    ComPtr<IDXGIAdapter1> warpAdapter;
    if (!AcquireSystemWarpAdapter(warpAdapter)) {
        std::fputs("FAIL: could not enumerate System32 DXGI WARP adapter for fallback path test\n", stderr);
        return false;
    }
    ID3D12XboxDeviceCompat* warpProxy = nullptr;
    hr = api.createDevice(warpAdapter.Get(), nullptr, IID_ID3D12DeviceX,
                          reinterpret_cast<void**>(&warpProxy));
    if (FAILED(hr) || !warpProxy || !warpProxy->IsWarpFallback() || warpProxy->GetNodeCount() < 1u) {
        std::fprintf(stderr, "FAIL: explicit WARP IID_ID3D12DeviceX creation failed (0x%08lX)\n", hr);
        if (warpProxy) warpProxy->Release();
        return false;
    }
    if (!CreateTexture2DAndVerify(warpProxy, DXGI_FORMAT_BC7_UNORM, 64u, 64u, "WARP-BC7_UNORM")) {
        warpProxy->Release();
        return false;
    }
    const ULONG warpRem = warpProxy->Release();
    if (warpRem != 0u) {
        std::fprintf(stderr, "FAIL: WARP proxy leaked (refcount=%lu)\n", warpRem);
        return false;
    }
    std::puts("PASS: explicit WARP adapter + IID_ID3D12DeviceX verified and released cleanly (refcount->0)");
    return true;
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);

    if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        std::fprintf(stderr, "FAIL: SetDefaultDllDirectories failed (Win32 error %lu)\n",
                     GetLastError());
        return 1;
    }

    const HMODULE dll = LoadLibraryExW(
        L"d3d12_xs.dll",
        nullptr,
        LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) {
        std::fprintf(stderr, "FAIL: could not load d3d12_xs.dll (Win32 error %lu)\n",
                     GetLastError());
        return 1;
    }

    LoadedExports api{};
    bool passed = LoadAllExports(dll, api);

    D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS expectedVm{};
    if (passed) {
        passed = TestVirtualMemoryConfig(api, expectedVm);
    }

    ComPtr<ID3DBlob> sanitizedRootSigBlob;
    if (passed) {
        passed = TestRootSignatures(api, sanitizedRootSigBlob);
    }

    if (passed) {
        passed = TestXboxCreateDevice(api, expectedVm, sanitizedRootSigBlob.Get());
    }

    sanitizedRootSigBlob.Reset();
    FreeLibrary(dll);

    if (passed) {
        std::puts("ALL TESTS PASSED: d3d12_xs.dll verified across all 4 exports with 0 leaks");
        return 0;
    }
    return 1;
}
