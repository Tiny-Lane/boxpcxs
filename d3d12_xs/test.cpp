#include "d3d12_xs_abi.h"
#include "../common/scarlett_native_unwrap.h"
#include "test_common_runner.h"
#include "tests/fixtures/buffer_readback_fixture.h"
#include "tests/fixtures/guard_clock_fixture.h"
#include "tests/fixtures/native_compute_fixture.h"
#include "tests/fixtures/native_texture_fixture.h"
#include "tests/fixtures/native_image_join_fixture.h"
#include "tests/fixtures/native_layered_texture_fixture.h"
#include "tests/fixtures/native_mip_gather_fixture.h"
#include "tests/fixtures/native_multi_sampler_fixture.h"
#include "tests/fixtures/native_raw_buffer_read_fixture.h"
#include "tests/fixtures/native_vector_round_fixture.h"
#include "tests/fixtures/native_vector_ops_fixture.h"
#include "tests/fixtures/native_wave_ops_fixture.h"
#include "tests/fixtures/native_wide_views_fixture.h"
#include "tests/fixtures/native_graphics_fixture.h"
#include "tests/fixtures/native_amplification_fixture.h"
#include "tests/fixtures/native_graphics_packed_fixture.h"
#include "tests/fixtures/native_scalar_gap_fixture.h"
#include "tests/fixtures/native_scalar_sop1_gap_fixture.h"
#include "tests/fixtures/native_vector_gap_fixture.h"
#include "tests/fixtures/native_vector_sdwa_fixture.h"
#include "tests/fixtures/native_branch_gap_fixture.h"
#include "tests/fixtures/native_mixed_buffer_view_fixture.h"
#include "tests/fixtures/native_graphics_atomic64_fixture.h"
#include "tests/fixtures/native_dispatch_mesh_fixture.h"
#include "tests/fixtures/native_root_index_gap_fixture.h"
#include "tests/fixtures/native_stream_options_fixture.h"
#include "tests/fixtures/native_scalar_sop1b_gap_fixture.h"
#include "tests/fixtures/native_branch_sopp_gap_fixture.h"
#include "tests/fixtures/native_vector_sdwa_unary_fixture.h"
#include "tests/fixtures/native_heap_gather_fixture.h"
#include "tests/fixtures/native_graphics_flow_gap_fixture.h"
#include "tests/fixtures/native_graphics_sopp_fixture.h"
#include "tests/fixtures/native_dual_source_fixture.h"
#include "translated/native_graphics_bindings.h"
#include "translated/translated_root_indexed_views.h"

#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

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
    std::puts("PASS: resolved 4 Xbox ABI exports");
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
    const D3D12_HEAP_PROPERTIES heapProps = pc_compat::test_fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    const D3D12_RESOURCE_DESC desc = pc_compat::test_fixtures::Texture2DDesc(width, height, format);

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
    return pc_compat::test_fixtures::AcquireSystemWarpAdapter(outWarp);
}

bool TestScarlettGpuOnlyIndexBufferView(void* device, const FARPROC* deviceVtable, IUnknown* queue)
{
    using CreatePlaced = HRESULT (STDMETHODCALLTYPE*)(void*, D3D12_GPU_VIRTUAL_ADDRESS,
        const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    using CreateList = HRESULT (STDMETHODCALLTYPE*)(void*, const ScarlettCommandListDesc*,
        ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    using SetIndexBuffer = void (STDMETHODCALLTYPE*)(void*, const D3D12_INDEX_BUFFER_VIEW*);
    using Close = HRESULT (STDMETHODCALLTYPE*)(void*);
    using Copy = void (STDMETHODCALLTYPE*)(void*, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT64);
    using Execute = void (STDMETHODCALLTYPE*)(void*, UINT, void* const*, UINT64, UINT);
    using Signal = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64);

    constexpr UINT bufferBytes = 64u * 1024u;
    constexpr UINT indexOffset = 4096u;
    constexpr std::array<UINT16, 3> indices{2u, 0u, 1u};
    const auto check = [](const char* operation, HRESULT actual, HRESULT expected = S_OK) {
        if (actual == expected) return true;
        std::fprintf(stderr, "FAIL: GPU-only index %s returned 0x%08lX, expected 0x%08lX\n",
            operation, static_cast<DWORD>(actual), static_cast<DWORD>(expected));
        return false;
    };
    void* const reserved = VirtualAlloc(nullptr, bufferBytes, MEM_RESERVE, PAGE_NOACCESS);
    if (!reserved) return false;
    const bool passed = [&]() {
        const auto titleVa = reinterpret_cast<UINT_PTR>(reserved);
        const D3D12_RESOURCE_DESC bufferDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, bufferBytes,
            1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> indexBuffer, nativeIndex;
        const auto createPlaced = std::bit_cast<CreatePlaced>(deviceVtable[0x160 / sizeof(FARPROC)]);
        if (FAILED(createPlaced(device, titleVa, &bufferDesc, D3D12_RESOURCE_STATE_COMMON,
                nullptr, IID_PPV_ARGS(indexBuffer.GetAddressOf()))) ||
            !pc_compat::UnwrapScarlettNativeResource(indexBuffer.Get(), nativeIndex) ||
            indexBuffer->GetGPUVirtualAddress() != titleVa) return false;

        // A reserved address makes this exercise the registered GPU fallback on
        // every adapter, even if its native GPU and CPU address ranges coincide.
        MEMORY_BASIC_INFORMATION memory{};
        if (VirtualQuery(reserved, &memory, sizeof(memory)) != sizeof(memory) ||
            memory.State != MEM_RESERVE) return false;

        ComPtr<ID3D12Device> desktop;
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12Fence> fence;
        if (FAILED(nativeIndex->GetDevice(IID_PPV_ARGS(desktop.GetAddressOf()))) ||
            FAILED(desktop->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(allocator.GetAddressOf()))) ||
            FAILED(desktop->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) return false;
        const auto makeBuffer = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state,
                                    ComPtr<ID3D12Resource>& output) {
            D3D12_HEAP_PROPERTIES props{};
            props.Type = type;
            props.CreationNodeMask = 1u;
            props.VisibleNodeMask = 1u;
            auto desc = bufferDesc;
            desc.Width = sizeof(indices);
            return desktop->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
                state, nullptr, IID_PPV_ARGS(output.GetAddressOf()));
        };
        ComPtr<ID3D12Resource> upload, readback;
        if (FAILED(makeBuffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upload)) ||
            FAILED(makeBuffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readback))) return false;
        const D3D12_RANGE noRead{0, 0};
        void* mapped = nullptr;
        if (FAILED(upload->Map(0, &noRead, &mapped))) return false;
        std::memcpy(mapped, indices.data(), sizeof(indices));
        const D3D12_INDEX_BUFFER_VIEW uploadView{reinterpret_cast<UINT_PTR>(mapped),
            static_cast<UINT>(sizeof(indices)), DXGI_FORMAT_R16_UINT};
        const D3D12_INDEX_BUFFER_VIEW gpuView{titleVa + indexOffset,
            static_cast<UINT>(sizeof(indices)), DXGI_FORMAT_R16_UINT};

        const auto createList = std::bit_cast<CreateList>(deviceVtable[0x248 / sizeof(FARPROC)]);
        const auto* queueVtable = *reinterpret_cast<const FARPROC* const*>(queue);
        const auto execute = std::bit_cast<Execute>(queueVtable[0x118 / sizeof(FARPROC)]);
        const auto signal = std::bit_cast<Signal>(queueVtable[0x80 / sizeof(FARPROC)]);
        // This list view exposes the translated IA vtable. The private startup
        // view supports transfers but rejects graphics recording slots.
        const ScarlettCommandListDesc listDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 6u, 1u, 0u};
        const auto makeList = [&](ComPtr<IUnknown>& list) {
            return createList(device, &listDesc, allocator.Get(), nullptr, __uuidof(ID3D12GraphicsCommandList),
                reinterpret_cast<void**>(list.GetAddressOf()));
        };
        const auto submitCopy = [&](bool initialize, UINT64 fenceValue) {
            ComPtr<IUnknown> list;
            if (!check("create GPU copy list", makeList(list)) || !list) return false;
            const auto* listVtable = *reinterpret_cast<const FARPROC* const*>(list.Get());
            const auto setIndex = std::bit_cast<SetIndexBuffer>(listVtable[0x178 / sizeof(FARPROC)]);
            const auto close = std::bit_cast<Close>(listVtable[0x48 / sizeof(FARPROC)]);
            const auto copy = std::bit_cast<Copy>(listVtable[0x78 / sizeof(FARPROC)]);
            if (initialize) {
                copy(list.Get(), indexBuffer.Get(), indexOffset, upload.Get(), 0u, sizeof(indices));
            } else {
                setIndex(list.Get(), &uploadView);
                setIndex(list.Get(), nullptr);
                setIndex(list.Get(), &gpuView);
                copy(list.Get(), readback.Get(), 0u, indexBuffer.Get(), indexOffset, sizeof(indices));
            }
            if (!check(initialize ? "close upload list" : "close index view and readback list",
                    close(list.Get()))) return false;
            void* lists[]{list.Get()};
            execute(queue, 1u, lists, 0u, 0u);
            const HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!done) return false;
            const bool completed = SUCCEEDED(signal(queue, fence.Get(), fenceValue)) &&
                SUCCEEDED(fence->SetEventOnCompletion(fenceValue, done)) &&
                WaitForSingleObject(done, 5000u) == WAIT_OBJECT_0 && fence->GetCompletedValue() == fenceValue;
            CloseHandle(done);
            return completed;
        };
        const bool copied = submitCopy(true, 1u) && submitCopy(false, 2u);
        upload->Unmap(0, nullptr);
        const D3D12_RANGE read{0, sizeof(indices)};
        if (!copied || FAILED(readback->Map(0, &read, &mapped))) return false;
        const bool bytesMatch = std::memcmp(mapped, indices.data(), sizeof(indices)) == 0;
        readback->Unmap(0, &noRead);
        if (!bytesMatch) return false;

        const auto checkView = [&](const char* name, D3D12_GPU_VIRTUAL_ADDRESS va, HRESULT expected) {
            ComPtr<IUnknown> list;
            if (!check("create range validation list", makeList(list)) || !list) return false;
            const auto* listVtable = *reinterpret_cast<const FARPROC* const*>(list.Get());
            const auto setIndex = std::bit_cast<SetIndexBuffer>(listVtable[0x178 / sizeof(FARPROC)]);
            const auto close = std::bit_cast<Close>(listVtable[0x48 / sizeof(FARPROC)]);
            const D3D12_INDEX_BUFFER_VIEW view{va, gpuView.SizeInBytes, gpuView.Format};
            setIndex(list.Get(), &view);
            return check(name, close(list.Get()), expected);
        };
        if (!checkView("reject zero VA", 0ull, E_INVALIDARG) ||
            !checkView("reject view past end", titleVa + bufferBytes - sizeof(UINT16), E_NOINTERFACE)) return false;

        // A newer, short exact registration must not hide the previous full-view
        // match at the setter. The draw resolver still clamps the newer view.
        auto shortDesc = bufferDesc;
        shortDesc.Width = sizeof(UINT16);
        ComPtr<ID3D12Resource> shortBuffer, nativeShort;
        return SUCCEEDED(createPlaced(device, titleVa, &shortDesc, D3D12_RESOURCE_STATE_COMMON,
                   nullptr, IID_PPV_ARGS(shortBuffer.GetAddressOf()))) &&
            pc_compat::UnwrapScarlettNativeResource(shortBuffer.Get(), nativeShort) &&
            checkView("accept older full registration", titleVa, S_OK);
    }();
    VirtualFree(reserved, 0, MEM_RELEASE);
    std::puts(passed ? "PASS: GPU-only index subrange setter, upload view, and range rejection"
                     : "FAIL: GPU-only index subrange setter or GPU readback");
    return passed;
}

// Queue a real GPU copy behind a gate, reset the logical wrapper onto an
// independent allocator, and require the next submission to return before
// the gate opens. Exact readback verifies that neither generation was lost.
bool TestScarlettFenceHeldRecordingGeneration(void* device, ID3D12Device* desktop,
                                           const FARPROC* vtable, IUnknown* queue)
{
    using CreateAllocator = HRESULT (STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE,
        REFIID, void**);
    using CreateList = HRESULT (STDMETHODCALLTYPE*)(void*, const ScarlettCommandListDesc*,
        ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    using Close = HRESULT (STDMETHODCALLTYPE*)(void*);
    using Reset = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12CommandAllocator*, ID3D12PipelineState*, UINT);
    using Copy = void (STDMETHODCALLTYPE*)(void*, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT64);
    using Execute = void (STDMETHODCALLTYPE*)(void*, UINT, void* const*, UINT64, UINT);
    using FenceOp = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64);

    ComPtr<ID3D12CommandAllocator> alloc[2];
    const auto createAlloc = std::bit_cast<CreateAllocator>(vtable[0x48 / sizeof(FARPROC)]);
    if (FAILED(createAlloc(device, D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc[0].GetAddressOf()))) ||
        FAILED(desktop->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                               IID_PPV_ARGS(alloc[1].GetAddressOf())))) {
        return false;
    }
    auto buffer = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = type;
        heap.CreationNodeMask = 1u;
        heap.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = 16u;
        d.Height = 1u;
        d.DepthOrArraySize = 1u;
        d.MipLevels = 1u;
        d.SampleDesc.Count = 1u;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return desktop->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state,
                                                nullptr, IID_PPV_ARGS(out.GetAddressOf()));
    };
    ComPtr<ID3D12Resource> upload, intermediate, readback;
    if (FAILED(buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upload)) ||
        FAILED(buffer(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, intermediate)) ||
        FAILED(buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readback))) return false;
    constexpr UINT64 pattern = 0x123456789ABCDEFull;
    void* mapped = nullptr;
    const D3D12_RANGE noRead{0, 0};
    if (FAILED(upload->Map(0, &noRead, &mapped))) return false;
    std::memcpy(mapped, &pattern, sizeof(pattern));
    upload->Unmap(0, nullptr);

    const ScarlettCommandListDesc desc{D3D12_COMMAND_LIST_TYPE_DIRECT, 2u, 1u, 0u};
    const auto create = std::bit_cast<CreateList>(vtable[0x248 / sizeof(FARPROC)]);
    ComPtr<IUnknown> list;
    if (FAILED(create(device, &desc, alloc[0].Get(), nullptr, kScarlettGraphicsCommandListIid,
                      reinterpret_cast<void**>(list.GetAddressOf()))) || !list) return false;
    const auto* lt = *reinterpret_cast<const FARPROC* const*>(list.Get());
    const auto* qt = *reinterpret_cast<const FARPROC* const*>(queue);
    const auto close = std::bit_cast<Close>(lt[0x48 / sizeof(FARPROC)]);
    const auto reset = std::bit_cast<Reset>(lt[0x458 / sizeof(FARPROC)]);
    const auto copy = std::bit_cast<Copy>(lt[0x78 / sizeof(FARPROC)]);
    const auto execute = std::bit_cast<Execute>(qt[0x118 / sizeof(FARPROC)]);
    const auto wait = std::bit_cast<FenceOp>(qt[0x88 / sizeof(FARPROC)]);
    const auto signal = std::bit_cast<FenceOp>(qt[0x80 / sizeof(FARPROC)]);
    ComPtr<ID3D12Fence> gate, done;
    if (FAILED(desktop->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gate.GetAddressOf()))) ||
        FAILED(desktop->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(done.GetAddressOf())))) return false;
    copy(list.Get(), intermediate.Get(), 0, upload.Get(), 0, sizeof(pattern));
    if (FAILED(close(list.Get())) || FAILED(wait(queue, gate.Get(), 1))) return false;
    void* submitted[]{list.Get()};
    execute(queue, 1, submitted, 0, 0);
    std::atomic<bool> returned{false};
    HRESULT secondHr = E_FAIL;
    std::thread submitter([&] {
        secondHr = reset(list.Get(), alloc[1].Get(), nullptr, 0);
        if (SUCCEEDED(secondHr)) {
            copy(list.Get(), readback.Get(), 0, intermediate.Get(), 0, sizeof(pattern));
            secondHr = close(list.Get());
        }
        if (SUCCEEDED(secondHr)) {
            execute(queue, 1, submitted, 0, 0);
            secondHr = signal(queue, done.Get(), 1);
        }
        returned.store(true, std::memory_order_release);
    });
    // The retained allocator must also wait for native submission and the
    // tracked fence. The list resets onto different command memory.
    std::atomic<bool> allocatorReturned{false};
    HRESULT allocatorHr = E_FAIL;
    std::thread allocatorReset([&] {
        allocatorHr = alloc[0]->Reset();
        allocatorReturned.store(true, std::memory_order_release);
    });
    const ULONGLONG start = GetTickCount64();
    while (!returned.load(std::memory_order_acquire) &&
           !allocatorReturned.load(std::memory_order_acquire) &&
           GetTickCount64() - start < 100u) Sleep(1);
    // An unresolved title fence now keeps the recording in the scheduler,
    // rather than placing an unsignaled wait in the global GPU write chain.
    // Until detached recording ownership exists, Reset must preserve it.
    bool ok = !returned.load(std::memory_order_acquire) &&
        !allocatorReturned.load(std::memory_order_acquire) && done->GetCompletedValue() == 0;
    ok &= SUCCEEDED(gate->Signal(1));
    submitter.join();
    allocatorReset.join();
    ok &= SUCCEEDED(allocatorHr);
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) return false;
    const bool completed = SUCCEEDED(secondHr) && SUCCEEDED(done->SetEventOnCompletion(1, event)) &&
        WaitForSingleObject(event, 5000) == WAIT_OBJECT_0 && done->GetCompletedValue() == 1;
    CloseHandle(event);
    if (completed) {
        const D3D12_RANGE read{0, sizeof(pattern)};
        mapped = nullptr;
        if (SUCCEEDED(readback->Map(0, &read, &mapped))) {
            UINT64 actual = 0;
            std::memcpy(&actual, mapped, sizeof(actual));
            readback->Unmap(0, &noRead);
            ok &= actual == pattern;
        } else ok = false;
    } else ok = false;
    std::puts(ok ? "PASS: held title fence preserves both Reset boundaries and both GPU copies"
                 : "FAIL: held title fence reset or GPU data");
    return ok;
}

// A future fence must not enter the native global write-ordering chain.
// Otherwise producer's Execute inherits the consumer's unsignaled marker,
// and producer's subsequent Signal can never reach that consumer.
bool TestScarlettFutureFenceProducer(void* device, ID3D12Device* desktop,
    const FARPROC* vtable, IUnknown* consumer, IUnknown* producer)
{
    using CreateAllocator = HRESULT (STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE,
        REFIID, void**);
    using CreateList = HRESULT (STDMETHODCALLTYPE*)(void*, const ScarlettCommandListDesc*,
        ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    using Close = HRESULT (STDMETHODCALLTYPE*)(void*);
    using WriteValue = void (STDMETHODCALLTYPE*)(void*, UINT_PTR, UINT64, UINT64, UINT);
    using Execute = void (STDMETHODCALLTYPE*)(void*, UINT, void* const*, UINT64, UINT);
    using FenceOp = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64);
    ComPtr<ID3D12CommandAllocator> alloc[2];
    ComPtr<IUnknown> list[2];
    const D3D12_COMMAND_LIST_TYPE types[]{D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE};
    auto createAlloc = std::bit_cast<CreateAllocator>(vtable[0x48 / sizeof(FARPROC)]);
    auto create = std::bit_cast<CreateList>(vtable[0x248 / sizeof(FARPROC)]);
    for (unsigned i = 0; i < 2; ++i) {
        if (FAILED(createAlloc(device, types[i], __uuidof(ID3D12CommandAllocator),
            reinterpret_cast<void**>(alloc[i].GetAddressOf())))) return false;
        ScarlettCommandListDesc desc{types[i], 6, 1, 0};
        if (FAILED(create(device, &desc, alloc[i].Get(), nullptr, __uuidof(ID3D12GraphicsCommandList),
            reinterpret_cast<void**>(list[i].GetAddressOf())))) return false;
    }
    ComPtr<ID3D12Fence> gate, done;
    if (FAILED(desktop->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gate.GetAddressOf()))) ||
        FAILED(desktop->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(done.GetAddressOf())))) return false;
    auto* values = static_cast<volatile UINT64*>(VirtualAlloc(nullptr, 8u * 1024u * 1024u,
        MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!values) return false;
    bool ok = true;
    for (unsigned i = 0; i < 2; ++i) {
        const auto* lt = *reinterpret_cast<const FARPROC* const*>(list[i].Get());
        std::bit_cast<WriteValue>(lt[0x240 / sizeof(FARPROC)])(list[i].Get(),
            reinterpret_cast<UINT_PTR>(values + i), 71u + i, 0, 0);
        ok &= SUCCEEDED(std::bit_cast<Close>(lt[0x48 / sizeof(FARPROC)])(list[i].Get()));
    }
    const auto* ct = *reinterpret_cast<const FARPROC* const*>(consumer);
    const auto* pt = *reinterpret_cast<const FARPROC* const*>(producer);
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ok &= event != nullptr;
    if (ok) {
        void* c[]{list[0].Get()}, *p[]{list[1].Get()};
        using WaitX = HRESULT(STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64, ScarlettResourceBarrierSyncParams*);
        using Signal2X = HRESULT(STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64, ScarlettResourceBarrierSyncParams*, ScarlettResourceBarrierSyncParams*);
        ScarlettResourceBarrierSyncParams top{0x4000, 0, 0, kScarlettFlushRangeAll};
        ScarlettResourceBarrierSyncParams bottom{0x00108000, 0, reinterpret_cast<UINT_PTR>(values), 16};
        ok &= SUCCEEDED(std::bit_cast<WaitX>(ct[0x128 / sizeof(FARPROC)])(consumer, gate.Get(), 1, &top));
        std::bit_cast<Execute>(ct[0x118 / sizeof(FARPROC)])(consumer, 1, c, 1, 0);
        ok &= SUCCEEDED(std::bit_cast<FenceOp>(ct[0x80 / sizeof(FARPROC)])(consumer, done.Get(), 1));
        ok &= values[0] == 0 && done->GetCompletedValue() == 0;
        std::bit_cast<Execute>(pt[0x118 / sizeof(FARPROC)])(producer, 1, p, 1, 0);
        ok &= SUCCEEDED(std::bit_cast<Signal2X>(pt[0x110 / sizeof(FARPROC)])(producer, gate.Get(), 1, &bottom, &top));
        ok &= SUCCEEDED(done->SetEventOnCompletion(1, event)) &&
              WaitForSingleObject(event, 5000) == WAIT_OBJECT_0;
        ok &= gate->GetCompletedValue() == 1 && values[0] == 71 && values[1] == 72;
    }
    if (event) CloseHandle(event);
    // On failure keep publication addresses live for outstanding GPU work.
    if (ok) VirtualFree(const_cast<UINT64*>(values), 0, MEM_RELEASE);
    std::puts(ok ? "PASS: future title fence does not deadlock global GPU write ordering"
                 : "FAIL: future title fence blocked producer or lost publication");
    return ok;
}

// The title may reset a retained recording before another queue has submitted
// its value producer. The reset must preserve the old recording and wait for
// real progress, not poison the consumer queue on the first failed probe.
bool TestScarlettDelayedValueProducer(void* device, ID3D12Device* desktop,
                                     const FARPROC* vtable, IUnknown* consumer, IUnknown* producer)
{
    using CreateAllocator = HRESULT (STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE,
        REFIID, void**);
    using CreateList = HRESULT (STDMETHODCALLTYPE*)(void*, const ScarlettCommandListDesc*,
        ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    using Close = HRESULT (STDMETHODCALLTYPE*)(void*);
    using Reset = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12CommandAllocator*, ID3D12PipelineState*, UINT);
    using WaitValue = void (STDMETHODCALLTYPE*)(void*, UINT_PTR, UINT, UINT64, UINT);
    using WriteValue = void (STDMETHODCALLTYPE*)(void*, UINT_PTR, UINT64, UINT64, UINT);
    using Execute = void (STDMETHODCALLTYPE*)(void*, UINT, void* const*, UINT64, UINT);
    using FenceOp = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64);
    const auto createAlloc = std::bit_cast<CreateAllocator>(vtable[0x48 / sizeof(FARPROC)]);
    ComPtr<ID3D12CommandAllocator> alloc[3];
    const D3D12_COMMAND_LIST_TYPE types[]{D3D12_COMMAND_LIST_TYPE_DIRECT,
        D3D12_COMMAND_LIST_TYPE_COMPUTE, D3D12_COMMAND_LIST_TYPE_DIRECT};
    for (size_t i=0; i<3; ++i) {
        if (FAILED(createAlloc(device, types[i], __uuidof(ID3D12CommandAllocator),
            reinterpret_cast<void**>(alloc[i].GetAddressOf()))))
            return false;
    }
    const auto create = std::bit_cast<CreateList>(vtable[0x248 / sizeof(FARPROC)]);
    ComPtr<IUnknown> lists[2];
    for (size_t i=0; i<2; ++i) {
        const ScarlettCommandListDesc desc{types[i], 6u, 1u, 0u};
        if (FAILED(create(device, &desc, alloc[i].Get(), nullptr, __uuidof(ID3D12GraphicsCommandList),
            reinterpret_cast<void**>(lists[i].GetAddressOf()))) || !lists[i]) return false;
    }
    const auto* ct = *reinterpret_cast<const FARPROC* const*>(consumer);
    const auto* pt = *reinterpret_cast<const FARPROC* const*>(producer);
    const auto* lt = *reinterpret_cast<const FARPROC* const*>(lists[0].Get());
    const auto* wt = *reinterpret_cast<const FARPROC* const*>(lists[1].Get());
    const auto close = std::bit_cast<Close>(lt[0x48 / sizeof(FARPROC)]);
    const auto reset = std::bit_cast<Reset>(lt[0x458 / sizeof(FARPROC)]);
    const auto waitValue = std::bit_cast<WaitValue>(lt[0x250 / sizeof(FARPROC)]);
    const auto writeValue = std::bit_cast<WriteValue>(wt[0x240 / sizeof(FARPROC)]);
    const auto execC = std::bit_cast<Execute>(ct[0x118 / sizeof(FARPROC)]);
    const auto execP = std::bit_cast<Execute>(pt[0x118 / sizeof(FARPROC)]);
    const auto signal = std::bit_cast<FenceOp>(ct[0x80 / sizeof(FARPROC)]);
    // Large ordinary CPU region deliberately exercises deferred QWORD publication.
    void* backing = VirtualAlloc(nullptr, 8u * 1024u * 1024u,
        MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!backing) return false;
    auto* value = static_cast<volatile UINT64*>(backing);
    ComPtr<ID3D12Fence> done;
    bool ok = SUCCEEDED(desktop->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(done.GetAddressOf())));
    if (ok) {
        waitValue(lists[0].Get(), reinterpret_cast<UINT_PTR>(backing), D3D12_COMPARISON_FUNC_GREATER_EQUAL, 41u, 0);
        writeValue(lists[1].Get(), reinterpret_cast<UINT_PTR>(backing), 41u, 0, 0);
        const HRESULT c0 = close(lists[0].Get());
        const HRESULT c1 = std::bit_cast<Close>(wt[0x48 / sizeof(FARPROC)])(lists[1].Get());
        std::printf("Delayed producer close: %08lX %08lX\n", static_cast<unsigned long>(c0), static_cast<unsigned long>(c1));
        ok = SUCCEEDED(c0) && SUCCEEDED(c1);
    }
    if (ok) {
        void* c[]{lists[0].Get()}; void* p[]{lists[1].Get()};
        execC(consumer, 1, c, 1, 0);
        std::atomic<bool> entered{false}, returned{false};
        HRESULT resetHr = E_FAIL;
        std::thread resetter([&] {
            entered.store(true, std::memory_order_release);
            resetHr = reset(lists[0].Get(), alloc[2].Get(), nullptr, 0);
            returned.store(true, std::memory_order_release);
        });
        while (!entered.load(std::memory_order_acquire)) Sleep(1);
        Sleep(100);
        ok = !returned.load(std::memory_order_acquire);
        std::printf("Delayed producer before submit: blocked=%d value=%llu\n", ok, static_cast<unsigned long long>(*value));
        execP(producer, 1, p, 1, 0);
        resetter.join();
        std::printf("Delayed producer after submit: reset=%08lX value=%llu\n", static_cast<unsigned long>(resetHr), static_cast<unsigned long long>(*value));
        ok &= SUCCEEDED(resetHr);
        if (SUCCEEDED(resetHr)) ok &= SUCCEEDED(close(lists[0].Get()));
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (event) {
            const HRESULT sig = signal(consumer, done.Get(), 1);
            const DWORD waitResult = SUCCEEDED(sig) && SUCCEEDED(done->SetEventOnCompletion(1, event)) ? WaitForSingleObject(event, 5000) : WAIT_FAILED;
            std::printf("Delayed producer signal=%08lX wait=%lu value=%llu\n", static_cast<unsigned long>(sig), waitResult, static_cast<unsigned long long>(*value));
            ok &= SUCCEEDED(sig) && waitResult == WAIT_OBJECT_0 && *value == 41u;
            CloseHandle(event);
        } else ok = false;
    }
    lists[0].Reset(); lists[1].Reset();
    VirtualFree(backing, 0, MEM_RELEASE);
    std::puts(ok ? "PASS: delayed cross-queue value producer releases retained recording without poisoning queue"
                 : "FAIL: delayed value producer or recording reset");
    return ok;
}

// Reproduce the title's A -> B -> C -> D dependency chain. B must
// publish before C can execute, even though B and D share a title list.
bool TestScarlettInterleavedValueSegments(void* device, ID3D12Device* desktop,
    const FARPROC* vtable, IUnknown* segmentedQueue, IUnknown* producerQueue,
    D3D12_COMMAND_LIST_TYPE segmentedType, D3D12_COMMAND_LIST_TYPE producerType)
{
    using CreateAllocator = HRESULT (STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE,
        REFIID, void**);
    using CreateList = HRESULT (STDMETHODCALLTYPE*)(void*, const ScarlettCommandListDesc*,
        ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    using Close = HRESULT (STDMETHODCALLTYPE*)(void*);
    using WaitValue = void (STDMETHODCALLTYPE*)(void*, UINT_PTR, UINT, UINT64, UINT);
    using WriteValue = void (STDMETHODCALLTYPE*)(void*, UINT_PTR, UINT64, UINT64, UINT);
    using Execute = void (STDMETHODCALLTYPE*)(void*, UINT, void* const*, UINT64, UINT);
    using Signal = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64);
    const auto createAlloc = std::bit_cast<CreateAllocator>(vtable[0x48 / sizeof(FARPROC)]);
    const auto create = std::bit_cast<CreateList>(vtable[0x248 / sizeof(FARPROC)]);
    ComPtr<ID3D12CommandAllocator> alloc[2];
    ComPtr<IUnknown> lists[2];
    const D3D12_COMMAND_LIST_TYPE types[]{segmentedType, producerType};
    for (size_t i = 0; i < 2; ++i) {
        if (FAILED(createAlloc(device, types[i], __uuidof(ID3D12CommandAllocator),
            reinterpret_cast<void**>(alloc[i].GetAddressOf())))) return false;
        const ScarlettCommandListDesc desc{types[i], 6u, 1u, 0u};
        if (FAILED(create(device, &desc, alloc[i].Get(), nullptr, __uuidof(ID3D12GraphicsCommandList),
            reinterpret_cast<void**>(lists[i].GetAddressOf())))) return false;
    }
    auto* values = static_cast<volatile UINT64*>(VirtualAlloc(nullptr, 8u * 1024u * 1024u,
        MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!values) return false;
    auto addr = [&](size_t i) { return reinterpret_cast<UINT_PTR>(values + i); };
    auto wait = [&](size_t list, size_t i) {
        auto* vt = *reinterpret_cast<const FARPROC* const*>(lists[list].Get());
        std::bit_cast<WaitValue>(vt[0x250 / sizeof(FARPROC)])(
            lists[list].Get(), addr(i), D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1, 0);
    };
    auto write = [&](size_t list, size_t i) {
        auto* vt = *reinterpret_cast<const FARPROC* const*>(lists[list].Get());
        std::bit_cast<WriteValue>(vt[0x240 / sizeof(FARPROC)])(lists[list].Get(), addr(i), 1, 0, 0);
    };
    using AllocateScratch = void* (STDMETHODCALLTYPE*)(void*, UINT, UINT);
    const auto* segmentedListVt = *reinterpret_cast<const FARPROC* const*>(lists[0].Get());
    using SetName = HRESULT (STDMETHODCALLTYPE*)(void*, LPCWSTR);
    if (FAILED(std::bit_cast<SetName>(segmentedListVt[0x30 / sizeof(FARPROC)])(
            lists[0].Get(), L"Interleaved value producer"))) {
        VirtualFree(const_cast<UINT64*>(values), 0, MEM_RELEASE);
        return false;
    }
    auto* scratch = static_cast<UINT64*>(std::bit_cast<AllocateScratch>(segmentedListVt[0x4A0 / sizeof(FARPROC)])(
        lists[0].Get(), 64, 16));
    if (!scratch) { VirtualFree(const_cast<UINT64*>(values), 0, MEM_RELEASE); return false; }
    *scratch = 0x12345678;
    wait(0, 0); write(0, 1); wait(0, 2); write(0, 3);
    if (*scratch != 0x12345678) return false;
    wait(1, 1); write(1, 2);
    bool ok = true;
    for (const auto& list : lists) {
        auto* vt = *reinterpret_cast<const FARPROC* const*>(list.Get());
        ok &= SUCCEEDED(std::bit_cast<Close>(vt[0x48 / sizeof(FARPROC)])(list.Get()));
    }
    ComPtr<ID3D12Fence> done;
    ok &= SUCCEEDED(desktop->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(done.GetAddressOf())));
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ok &= event != nullptr;
    const auto* segmentedVt = *reinterpret_cast<const FARPROC* const*>(segmentedQueue);
    const auto* producerVt = *reinterpret_cast<const FARPROC* const*>(producerQueue);
    if (ok) {
        void* c[]{lists[0].Get()}; void* g[]{lists[1].Get()};
        values[0] = 1;
        std::bit_cast<Execute>(segmentedVt[0x118 / sizeof(FARPROC)])(segmentedQueue, 1, c, 1, 0);
        const UINT64 start = GetTickCount64();
        while (!values[1] && GetTickCount64() - start < 2000u) Sleep(1);
        const bool prefixPublished = values[1] == 1 && values[2] == 0 && values[3] == 0;
        std::bit_cast<Execute>(producerVt[0x118 / sizeof(FARPROC)])(producerQueue, 1, g, 1, 0);
        const HRESULT sig = std::bit_cast<Signal>(segmentedVt[0x80 / sizeof(FARPROC)])(segmentedQueue, done.Get(), 1);
        ok = prefixPublished && SUCCEEDED(sig) &&
            SUCCEEDED(done->SetEventOnCompletion(1, event)) &&
            WaitForSingleObject(event, 5000) == WAIT_OBJECT_0 &&
            values[1] == 1 && values[2] == 1 && values[3] == 1;
        if (!ok) {
            // Keep the failure diagnosable without leaving a dangling CPU
            // publication target. No recovery writes on the success path.
            std::printf("Interleaved segments prefix=%d signal=%08lX values=%llu/%llu/%llu\n",
                prefixPublished, static_cast<unsigned long>(sig),
                static_cast<unsigned long long>(values[1]),
                static_cast<unsigned long long>(values[2]),
                static_cast<unsigned long long>(values[3]));
        }
    }
    if (event) CloseHandle(event);
    lists[0].Reset(); lists[1].Reset();
    if (ok) VirtualFree(const_cast<UINT64*>(values), 0, MEM_RELEASE);
    std::printf("%s: interleaved GPU value segments on type %u publish B before C, then D\n",
        ok ? "PASS" : "FAIL", static_cast<UINT>(segmentedType));
    return ok;
}

// Regression for cross-queue AB-BA deadlock: a pooled Direct command list that
// previously underwent external native unwrapping (e.g. FSR pass) and SetPrivateData
// must still seal its prefix before a subsequent value wait and preserve private data.
bool TestScarlettUnwrappedAndPrivateDataValueSplit(void* device, ID3D12Device* desktop,
    const FARPROC* vtable, IUnknown* directQueue, IUnknown* computeQueue)
{
    using CreateAllocator = HRESULT (STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
    using CreateList = HRESULT (STDMETHODCALLTYPE*)(void*, const ScarlettCommandListDesc*,
        ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    using GetPrivateDataFn = HRESULT (STDMETHODCALLTYPE*)(void*, REFGUID, UINT*, void*);
    using SetPrivateDataFn = HRESULT (STDMETHODCALLTYPE*)(void*, REFGUID, UINT, const void*);
    using SetPrivateDataIfaceFn = HRESULT (STDMETHODCALLTYPE*)(void*, REFGUID, const IUnknown*);
    using SetNameFn = HRESULT (STDMETHODCALLTYPE*)(void*, LPCWSTR);
    using Close = HRESULT (STDMETHODCALLTYPE*)(void*);
    using Reset = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12CommandAllocator*, ID3D12PipelineState*, UINT);
    using WaitValue = void (STDMETHODCALLTYPE*)(void*, UINT_PTR, UINT, UINT64, UINT);
    using WriteValue = void (STDMETHODCALLTYPE*)(void*, UINT_PTR, UINT64, UINT64, UINT);
    using Execute = void (STDMETHODCALLTYPE*)(void*, UINT, void* const*, UINT64, UINT);
    using Signal = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64);

    const auto createAlloc = std::bit_cast<CreateAllocator>(vtable[0x48 / sizeof(FARPROC)]);
    const auto create = std::bit_cast<CreateList>(vtable[0x248 / sizeof(FARPROC)]);
    ComPtr<ID3D12CommandAllocator> directAlloc[2], computeAlloc;
    if (FAILED(createAlloc(device, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                           reinterpret_cast<void**>(directAlloc[0].GetAddressOf()))) ||
        FAILED(createAlloc(device, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                           reinterpret_cast<void**>(directAlloc[1].GetAddressOf()))) ||
        FAILED(createAlloc(device, D3D12_COMMAND_LIST_TYPE_COMPUTE, __uuidof(ID3D12CommandAllocator),
                           reinterpret_cast<void**>(computeAlloc.GetAddressOf())))) return false;

    ComPtr<IUnknown> directList, computeList;
    const ScarlettCommandListDesc directDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 6u, 1u, 0u};
    const ScarlettCommandListDesc computeDesc{D3D12_COMMAND_LIST_TYPE_COMPUTE, 6u, 1u, 0u};
    if (FAILED(create(device, &directDesc, directAlloc[0].Get(), nullptr, __uuidof(ID3D12GraphicsCommandList),
                      reinterpret_cast<void**>(directList.GetAddressOf()))) ||
        FAILED(create(device, &computeDesc, computeAlloc.Get(), nullptr, __uuidof(ID3D12GraphicsCommandList),
                      reinterpret_cast<void**>(computeList.GetAddressOf())))) return false;

    const auto* dvt = *reinterpret_cast<const FARPROC* const*>(directList.Get());
    const auto* cvt = *reinterpret_cast<const FARPROC* const*>(computeList.Get());
    const auto getPriv = std::bit_cast<GetPrivateDataFn>(dvt[0x18 / sizeof(FARPROC)]);
    const auto setPriv = std::bit_cast<SetPrivateDataFn>(dvt[0x20 / sizeof(FARPROC)]);
    const auto setPrivIface = std::bit_cast<SetPrivateDataIfaceFn>(dvt[0x28 / sizeof(FARPROC)]);
    const auto setName = std::bit_cast<SetNameFn>(dvt[0x30 / sizeof(FARPROC)]);
    const auto dClose = std::bit_cast<Close>(dvt[0x48 / sizeof(FARPROC)]);
    const auto dReset = std::bit_cast<Reset>(dvt[0x458 / sizeof(FARPROC)]);
    const auto dWait = std::bit_cast<WaitValue>(dvt[0x250 / sizeof(FARPROC)]);
    const auto dWrite = std::bit_cast<WriteValue>(dvt[0x240 / sizeof(FARPROC)]);
    const auto cClose = std::bit_cast<Close>(cvt[0x48 / sizeof(FARPROC)]);
    const auto cWait = std::bit_cast<WaitValue>(cvt[0x250 / sizeof(FARPROC)]);
    const auto cWrite = std::bit_cast<WriteValue>(cvt[0x240 / sizeof(FARPROC)]);

    // Frame 1: simulate amd_fidelityfx_xbox unwrapping the pooled Direct list + title SetPrivateData.
    constexpr GUID kTestBytesGuid = {0x9B31A210u, 0x4C22u, 0x4E81u, {0x81u, 0x10u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u}};
    constexpr GUID kTestIfaceGuid = {0x9B31A211u, 0x4C22u, 0x4E81u, {0x81u, 0x10u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x78u}};
    constexpr GUID kDebugObjectNameW = {0x429b8c22u, 0x9188u, 0x4b0cu, {0x87u, 0x42u, 0xacu, 0xb0u, 0xbfu, 0x85u, 0xc2u, 0x00u}};
    const UINT32 privMagic = 0x5A17C0DEu;
    ComPtr<ID3D12Fence> privFence;
    if (FAILED(desktop->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(privFence.GetAddressOf())))) return false;
    const wchar_t* kListLabel = L"PooledDirectList";
    if (FAILED(setPriv(directList.Get(), kTestBytesGuid, sizeof(privMagic), &privMagic)) ||
        FAILED(setPrivIface(directList.Get(), kTestIfaceGuid, privFence.Get())) ||
        FAILED(setName(directList.Get(), kListLabel))) return false;
    // Keep an external COM reference alive across Reset and prefix sealing,
    // rather than testing only a completed external pass with no reference.
    ComPtr<ID3D12GraphicsCommandList> nativeCmd;
    {
        bool wrapped = false;
        if (!pc_compat::UnwrapScarlettNativeCommandList(directList.Get(), nativeCmd, &wrapped) ||
            !wrapped || !nativeCmd) return false;
        ComPtr<pc_compat::IScarlettExternalPassNotifier> notifier;
        if (!pc_compat::QueryScarlettExternalPassNotifier(directList.Get(), notifier) || !notifier) return false;
        pc_compat::ScopedExternalNativeComputePass passScope(notifier.Get());
    }
    if (FAILED(dClose(directList.Get()))) return false;
    if (FAILED(dReset(directList.Get(), directAlloc[1].Get(), nullptr, 0u))) return false;
    ComPtr<ID3D12Device> retainedOwner;
    if (FAILED(nativeCmd->GetDevice(IID_PPV_ARGS(&retainedOwner))) ||
        nativeCmd->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;

    // Frame 2: same Direct list reused for Write(FA10=1) -> Wait(FA18==1), while Compute waits FA10 -> writes FA18.
    auto* values = static_cast<volatile UINT64*>(VirtualAlloc(
        nullptr, 8u * 1024u * 1024u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!values) return false;
    const auto addrA = reinterpret_cast<UINT_PTR>(values + 0);
    const auto addrB = reinterpret_cast<UINT_PTR>(values + 1);
    dWrite(directList.Get(), addrA, 1ull, 0ull, 0u);
    dWait(directList.Get(), addrB, D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1ull, 1u);
    cWait(computeList.Get(), addrA, D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1ull, 0u);
    cWrite(computeList.Get(), addrB, 1ull, 0ull, 0u);

    bool ok = SUCCEEDED(dClose(directList.Get())) && SUCCEEDED(cClose(computeList.Get()));
    ComPtr<ID3D12Fence> done;
    ok &= SUCCEEDED(desktop->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(done.GetAddressOf())));
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ok &= event != nullptr;
    const auto* dqt = *reinterpret_cast<const FARPROC* const*>(directQueue);
    const auto* cqt = *reinterpret_cast<const FARPROC* const*>(computeQueue);
    if (ok) {
        void* cl[]{computeList.Get()};
        void* dl[]{directList.Get()};
        // Submit Compute first (held on addrA), then Direct (must publish addrA prefix before waiting on addrB).
        std::bit_cast<Execute>(cqt[0x118 / sizeof(FARPROC)])(computeQueue, 1u, cl, 1ull, 0u);
        std::bit_cast<Execute>(dqt[0x118 / sizeof(FARPROC)])(directQueue, 1u, dl, 1ull, 0u);
        const HRESULT sig = std::bit_cast<Signal>(dqt[0x80 / sizeof(FARPROC)])(directQueue, done.Get(), 1ull);
        ok = SUCCEEDED(sig) &&
             SUCCEEDED(done->SetEventOnCompletion(1ull, event)) &&
             WaitForSingleObject(event, 5000u) == WAIT_OBJECT_0 &&
             values[0] == 1ull && values[1] == 1ull;
    }
    if (ok) {
        UINT32 readMagic = 0u;
        UINT readSize = sizeof(readMagic);
        ComPtr<IUnknown> readIface;
        UINT ifaceSize = sizeof(IUnknown*);
        wchar_t nameBuf[64]{};
        UINT nameBytes = sizeof(nameBuf);
        ok &= SUCCEEDED(getPriv(directList.Get(), kTestBytesGuid, &readSize, &readMagic)) &&
              readSize == sizeof(readMagic) && readMagic == privMagic &&
              SUCCEEDED(getPriv(directList.Get(), kTestIfaceGuid, &ifaceSize,
                                reinterpret_cast<void**>(readIface.GetAddressOf()))) &&
              readIface.Get() == static_cast<IUnknown*>(privFence.Get()) &&
              SUCCEEDED(getPriv(directList.Get(), kDebugObjectNameW, &nameBytes, nameBuf)) &&
              nameBytes == wcslen(kListLabel) * sizeof(wchar_t) &&
              std::memcmp(nameBuf, kListLabel, nameBytes) == 0;
        // Clearing PrivateData/Interface must drop wrapper refcounts cleanly without dual native leaks.
        readIface.Reset();
        UINT clearedSize = sizeof(readMagic);
        ok &= SUCCEEDED(setPriv(directList.Get(), kTestBytesGuid, 0u, nullptr)) &&
              getPriv(directList.Get(), kTestBytesGuid, &clearedSize, &readMagic) == DXGI_ERROR_NOT_FOUND &&
              clearedSize == 0u &&
              SUCCEEDED(setPrivIface(directList.Get(), kTestIfaceGuid, nullptr));
        // Only privFence itself should hold a ref after clearing SetPrivateDataInterface.
        privFence->AddRef();
        const ULONG refsAfterClear = privFence->Release();
        ok &= (refsAfterClear == 1u);
    }
    if (event) CloseHandle(event);
    directList.Reset();
    computeList.Reset();
    // The old native view remains a valid COM object even after the logical
    // wrapper is released; its reference is not a permanent wrapper pin.
    if (ok) ok = nativeCmd->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT;
    nativeCmd.Reset();
    if (ok) VirtualFree(const_cast<UINT64*>(values), 0, MEM_RELEASE);
    std::puts(ok ? "PASS: externally unwrapped + private-data Direct list splits value-wait prefix without deadlock"
                 : "FAIL: externally unwrapped Direct list deadlocked or lost private data");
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
    using Record = void (STDMETHODCALLTYPE*)(void*, UINT, UINT, D3D12_GPU_VIRTUAL_ADDRESS, SIZE_T);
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
    for (UINT i = 0; i < 38u; ++i) {
        if (!queueTable[i]) {
            std::fprintf(stderr, "FAIL: null GDKX queue slot 0x%X\n", i * 8u);
            return false;
        }
    }
    using Kickoff = void (STDMETHODCALLTYPE*)(void*);
    std::bit_cast<Kickoff>(queueTable[0xD8 / sizeof(FARPROC)])(directQueue.Get());
    const auto frequency = std::bit_cast<TimestampFrequency>(queueTable[0x90 / sizeof(FARPROC)]);
    constexpr UINT64 guard = 0xBC67EADBA0784512ULL;
    UINT64 output[2]{0, guard};
    if (!frequency || FAILED(frequency(directQueue.Get(), output)) || output[0] == 0 || output[1] != guard) {
        std::fputs("FAIL: Scarlett slot 0x90 did not write exactly one GPU timestamp frequency\n", stderr);
        return false;
    }
    using ClockCalibration = HRESULT (STDMETHODCALLTYPE*)(void*, UINT64*, UINT64*);
    using QueueGetDesc = void (STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_QUEUE_DESC*);
    const auto calibration = std::bit_cast<ClockCalibration>(queueTable[0x98 / sizeof(FARPROC)]);
    const auto getDesc = std::bit_cast<QueueGetDesc>(queueTable[0xE0 / sizeof(FARPROC)]);
    struct { D3D12_COMMAND_QUEUE_DESC desc; UINT64 guard; } descOutput{{}, guard};
    getDesc(directQueue.Get(), &descOutput.desc);
    UINT64 gpuTime[2]{0, guard}, cpuTime[2]{0, guard};
    if (descOutput.guard != guard || descOutput.desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
        FAILED(calibration(directQueue.Get(), gpuTime, cpuTime)) ||
        gpuTime[1] != guard || cpuTime[1] != guard || cpuTime[0] == 0) {
        std::fputs("FAIL: queue descriptor or clock calibration ABI\n", stderr);
        return false;
    }
    ComPtr<ID3D12Fence> fence;
    if (FAILED(desktop->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
        std::fputs("FAIL: CreateFence failed for the Scarlett queue signal test\n", stderr);
        return false;
    }
    using Signal2X = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64,
        ScarlettResourceBarrierSyncParams*, ScarlettResourceBarrierSyncParams*);
    using WaitX = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64,
        ScarlettResourceBarrierSyncParams*);
    using SignalX = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64, UINT);
    const auto signal2 = std::bit_cast<Signal2X>(queueTable[0x110 / sizeof(FARPROC)]);
    const auto waitX = std::bit_cast<WaitX>(queueTable[0x128 / sizeof(FARPROC)]);
    const auto signalX = std::bit_cast<SignalX>(queueTable[0xC8 / sizeof(FARPROC)]);
    ScarlettResourceBarrierSyncParams invalid{0x00010000u, 0u, 0u, 0xffffffffff00ULL};
    ScarlettResourceBarrierSyncParams bottom{0x700000u, 0u, 0u, 0xffffffffff00ULL};
    ScarlettResourceBarrierSyncParams top{0x00004000u, 0u, 0u, 0xffffffffff00ULL};
    ScarlettResourceBarrierSyncParams overflow{0x00004000u, 0u, UINT64_MAX - 7u, 16u};
    if (signal2(directQueue.Get(), fence.Get(), 100, &invalid, nullptr) != E_INVALIDARG ||
        signal2(directQueue.Get(), fence.Get(), 100, nullptr, &bottom) != E_INVALIDARG ||
        waitX(directQueue.Get(), fence.Get(), 100, &overflow) != E_INVALIDARG ||
        signalX(directQueue.Get(), fence.Get(), 100, 0x00000002u) != E_INVALIDARG ||
        signalX(directQueue.Get(), fence.Get(), UINT64_MAX, 0u) != E_INVALIDARG ||
        waitX(directQueue.Get(), fence.Get(), UINT64_MAX, nullptr) != E_INVALIDARG ||
        fence->GetCompletedValue() != 0) {
        std::fputs("FAIL: invalid queue synchronization was accepted\n", stderr);
        return false;
    }
    // Valid cache/phase flags must follow the same native retirement and CPU
    // publication ordering as a plain signal. Use a second title queue to
    // consume the point before signaling another fence value.
    const auto computeTable = *reinterpret_cast<const FARPROC* const*>(computeQueue.Get());
    const auto waitComputeX = std::bit_cast<WaitX>(computeTable[0x128 / sizeof(FARPROC)]);
    const auto signalComputeX = std::bit_cast<SignalX>(computeTable[0xC8 / sizeof(FARPROC)]);
    if (FAILED(waitComputeX(computeQueue.Get(), fence.Get(), 1u, &top)) ||
        FAILED(signalComputeX(computeQueue.Get(), fence.Get(), 2u, 0x00200000u)) ||
        fence->GetCompletedValue() != 0u ||
        FAILED(signal2(directQueue.Get(), fence.Get(), 1u, &bottom, &top))) {
        std::fputs("FAIL: valid cross-queue synchronization flags\n", stderr);
        return false;
    }
    HANDLE phaseEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!phaseEvent) return false;
    const bool phasePassed = SUCCEEDED(fence->SetEventOnCompletion(2u, phaseEvent)) &&
        WaitForSingleObject(phaseEvent, 5000u) == WAIT_OBJECT_0 &&
        fence->GetCompletedValue() == 2u;
    CloseHandle(phaseEvent);
    if (!phasePassed) {
        std::fputs("FAIL: cross-queue synchronization retirement\n", stderr);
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

    {
        using CreateFence = HRESULT (STDMETHODCALLTYPE*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
        using MultipleFenceEvent = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12Fence* const*,
            const UINT64*, UINT, D3D12_MULTIPLE_FENCE_WAIT_FLAGS, HANDLE);
        const auto createFence = std::bit_cast<CreateFence>(vtable[0x120 / sizeof(FARPROC)]);
        const auto multiEvent = std::bit_cast<MultipleFenceEvent>(vtable[0x2A0 / sizeof(FARPROC)]);
        ComPtr<ID3D12Fence> wrappedFence, nativeFence;
        ComPtr<ID3D12Device> nativeOwner;
        if (FAILED(createFence(device, 0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&wrappedFence))) ||
            FAILED(wrappedFence->GetDevice(pc_compat::kScarlettNativeDeviceUnwrapIid,
                reinterpret_cast<void**>(nativeOwner.GetAddressOf()))) ||
            FAILED(nativeOwner->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&nativeFence)))) {
            std::fputs("FAIL: multi-fence event setup\n", stderr);
            return false;
        }
        const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) return false;
        ID3D12Fence* fences[]{wrappedFence.Get(), nativeFence.Get()};
        const UINT64 allTargets[]{1u, 1u};
        const UINT64 anyTargets[]{2u, 2u};
        // Exercise ALL with a CPU producer and a real GPU queue signal;
        // ANY must complete without waiting for the other unsignaled fence.
        const bool all = SUCCEEDED(multiEvent(device, fences, allTargets, 2u, D3D12_MULTIPLE_FENCE_WAIT_FLAG_ALL, event)) &&
            SUCCEEDED(wrappedFence->Signal(1u)) && WaitForSingleObject(event, 0u) == WAIT_TIMEOUT &&
            SUCCEEDED(signal(directQueue.Get(), nativeFence.Get(), 1u)) &&
            WaitForSingleObject(event, 5000u) == WAIT_OBJECT_0;
        const bool any = all &&
            SUCCEEDED(multiEvent(device, fences, anyTargets, 2u, D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY, event)) &&
            SUCCEEDED(signal(directQueue.Get(), wrappedFence.Get(), 2u)) &&
            WaitForSingleObject(event, 5000u) == WAIT_OBJECT_0 && nativeFence->GetCompletedValue() == 1u &&
            SUCCEEDED(multiEvent(device, fences, allTargets, 2u, D3D12_MULTIPLE_FENCE_WAIT_FLAG_ALL, nullptr));
        CloseHandle(event);
        if (!all || !any) {
            std::fputs("FAIL: multi-fence ALL/ANY completion semantics\n", stderr);
            return false;
        }
        std::puts("PASS: mixed wrapped/native multi-fence ALL and ANY events, GPU signal and synchronous wait");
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
    constexpr UINT list8Slots = 150u;
    for (UINT slot = 0; slot < list8Slots; ++slot) {
        if (!listVtable[slot]) {
            release(list);
            std::fprintf(stderr, "FAIL: null GDKX list slot 0x%X\n", slot * 8u);
            return false;
        }
    }
    using LegacyBarrier = UINT64 (STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
    const auto barrier = std::bit_cast<LegacyBarrier>(listVtable[0xD0 / sizeof(FARPROC)]);
    if (barrier(list, 0u, nullptr) != 0u) {
        close(list);
        release(list);
        std::fputs("FAIL: empty ResourceBarrier returned deferred Xbox actions\n", stderr);
        return false;
    }
    record(list, 0x700000, 0, 0, 0xffffffffff00ULL);
    const HRESULT closeHr = close(list);
    const ULONG refs = release(list);
    using Slot328 = UINT64 (STDMETHODCALLTYPE*)(void*, UINT64, UINT64);
    using DispatchMeshX = void (STDMETHODCALLTYPE*)(void*, UINT, UINT64, UINT64, UINT64);
    using DispatchMesh = void (STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT);
    bool extraSlotsPassed = false;
    void* list2 = nullptr;
    if (SUCCEEDED(allocator->Reset()) &&
        SUCCEEDED(createList(device, &listDesc, allocator.Get(), nullptr, kScarlettGraphicsCommandListIid, &list2)) &&
        list2) {
        const FARPROC* list2Vtable = *static_cast<const FARPROC* const*>(list2);
        const auto slot328 = std::bit_cast<Slot328>(list2Vtable[0x328 / sizeof(FARPROC)]);
        // DONT_SYNC_ON_CLEAR (2) is a conservative no-op hint on desktop D3D12.
        const UINT64 safeHintResult = slot328(list2, 2u, 1u);
        const UINT64 safeHintOffResult = slot328(list2, 2u, 0u);
        const HRESULT slotHr = close(list2);
        const ULONG slotRefs = release(list2);
        extraSlotsPassed = safeHintResult == 0u && safeHintOffResult == 0u && slotHr == S_OK && slotRefs == 0;
        // Unsupported DriverHintX features must still invalidate the command list recording.
        void* list3 = nullptr;
        if (extraSlotsPassed && SUCCEEDED(allocator->Reset()) &&
            SUCCEEDED(createList(device, &listDesc, allocator.Get(), nullptr, kScarlettGraphicsCommandListIid, &list3)) &&
            list3) {
            const FARPROC* list3Vtable = *static_cast<const FARPROC* const*>(list3);
            const auto slot328Reject = std::bit_cast<Slot328>(list3Vtable[0x328 / sizeof(FARPROC)]);
            const UINT64 badHintResult = slot328Reject(list3, 0xFFFFu, 1u);
            const HRESULT badSlotHr = close(list3);
            const ULONG badSlotRefs = release(list3);
            extraSlotsPassed = badHintResult == 0u && badSlotHr == E_NOTIMPL && badSlotRefs == 0;
        } else {
            extraSlotsPassed = false;
        }
        // A real graphics/compute workload without a pipeline is not an
        // optional console-only ABI operation: Close must reject it.
        const ScarlettCommandListDesc bindingDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 6u, 1u, 0u};
        for (UINT kind = 0u; kind < 12u && extraSlotsPassed; ++kind) {
            void* rejected = nullptr;
            if (FAILED(allocator->Reset()) ||
                FAILED(createList(device, &bindingDesc, allocator.Get(), nullptr,
                                  __uuidof(ID3D12GraphicsCommandList), &rejected)) || !rejected) {
                extraSlotsPassed = false;
                break;
            }
            const FARPROC* rejectedVtable = *static_cast<const FARPROC* const*>(rejected);
            using Draw = void (STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT, UINT);
            using DrawIndexed = void (STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT, INT, UINT);
            if (kind == 0u) std::bit_cast<DispatchMeshX>(rejectedVtable[0x320 / sizeof(FARPROC)])(
                rejected, 0x34u, 0ull, 0ull, 0ull);
            else if (kind == 1u) std::bit_cast<DispatchMesh>(rejectedVtable[0x408 / sizeof(FARPROC)])(
                rejected, 0x34u, 1u, 1u);
            else if (kind == 2u) std::bit_cast<Draw>(rejectedVtable[0x60 / sizeof(FARPROC)])(
                rejected, 3u, 1u, 0u, 0u);
            else if (kind == 3u) std::bit_cast<DrawIndexed>(rejectedVtable[0x68 / sizeof(FARPROC)])(
                rejected, 3u, 1u, 0u, 0, 0u);
            else if (kind == 5u) std::bit_cast<Draw>(rejectedVtable[0x280 / sizeof(FARPROC)])(
                rejected, 1u, 1u, 1u, 0u);
            else if (kind == 7u) {
                using GetCommandSize = UINT (STDMETHODCALLTYPE*)(void*);
                extraSlotsPassed = std::bit_cast<GetCommandSize>(rejectedVtable[0x2E8 / sizeof(FARPROC)])(rejected) == 0u;
            } else if (kind == 8u) {
                using DepthBias = void (STDMETHODCALLTYPE*)(void*, INT, FLOAT, FLOAT, BOOL);
                std::bit_cast<DepthBias>(rejectedVtable[0x300 / sizeof(FARPROC)])(rejected, 1, 0.5f, 2.0f, TRUE);
            } else if (kind == 9u) {
                using LiveDebug = HRESULT (STDMETHODCALLTYPE*)(void*, void*);
                extraSlotsPassed = std::bit_cast<LiveDebug>(rejectedVtable[0x480 / sizeof(FARPROC)])(rejected, nullptr) == E_NOTIMPL;
            } else if (kind == 10u || kind == 11u) {
                using RootView = void (STDMETHODCALLTYPE*)(void*, UINT, UINT64);
                // SDK title slots include 32 through 127; 128 must still fail recording.
                std::bit_cast<RootView>(rejectedVtable[0x150 / sizeof(FARPROC)])(rejected, kind == 10u ? 32u : 128u, 0x10000ull);
            } else std::bit_cast<DispatchMesh>(rejectedVtable[0x70 / sizeof(FARPROC)])(
                rejected, kind == 6u ? 0u : 1u, 1u, 1u);
            const HRESULT rejectedHr = close(rejected);
            const ULONG rejectedRefs = release(rejected);
            extraSlotsPassed = extraSlotsPassed &&
                ((kind == 6u || kind == 10u) ? SUCCEEDED(rejectedHr) : FAILED(rejectedHr)) && rejectedRefs == 0;
            if (!extraSlotsPassed) {
                std::fprintf(stderr, "FAIL: workload case %u Close=0x%08lX refs=%lu\n",
                             kind, static_cast<DWORD>(rejectedHr), rejectedRefs);
            }
        }
    }
    const auto waitFrame = std::bit_cast<WaitFrame>(vtable[0x280 / sizeof(FARPROC)]);
    UINT64 firstToken = 1;
    UINT64 secondToken = 1;
    const HRESULT firstWait = waitFrame(device, 0, 0, nullptr, 0, &firstToken);
    const HRESULT secondWait = waitFrame(device, 0, 0, nullptr, 0, &secondToken);
    const bool tokensMatch = firstToken != 0 && secondToken == firstToken + 1;
    const bool passed = closeHr == S_OK && refs == 0 && extraSlotsPassed &&
        firstWait == S_OK && secondWait == S_OK && tokensMatch;
    std::puts(passed
        ? "PASS: console-only and zero-group recording; missing draw/mesh/compute PSO rejection"
        : "FAIL: Scarlett command-list error propagation or lifetime mismatch");
    return passed;
}

// Both desktop and translated compute proxies must return the caller's
// shader and all six SDK default limits through the guest GetComputeDesc slot.
bool CheckDefaultComputeDesc(ID3D12PipelineState* pipeline, ID3D12RootSignature* root,
                             const std::vector<uint8_t>& shader, UINT nodeMask = 0u)
{
    using GetComputeDescX = HRESULT (STDMETHODCALLTYPE*)(ID3D12PipelineState*,
        D3D12_COMPUTE_PIPELINE_STATE_DESC*, void*, UINT);
    const auto* vtable = *reinterpret_cast<const FARPROC* const*>(pipeline);
    const auto getComputeDesc = std::bit_cast<GetComputeDescX>(vtable[0x50 / sizeof(FARPROC)]);
    std::array<UINT, 7> extension{};
    std::fill(extension.begin() + 1, extension.end(), UINT_MAX);
    D3D12_COMPUTE_PIPELINE_STATE_DESC returned{};
    return SUCCEEDED(getComputeDesc(pipeline, &returned, extension.data(), 1u)) &&
        returned.pRootSignature == root && returned.CS.BytecodeLength == shader.size() &&
        returned.CS.pShaderBytecode && !shader.empty() &&
        std::memcmp(returned.CS.pShaderBytecode, shader.data(), shader.size()) == 0 &&
        returned.Flags == D3D12_PIPELINE_STATE_FLAG_NONE && returned.NodeMask == nodeMask &&
        !returned.CachedPSO.pCachedBlob && !returned.CachedPSO.CachedBlobSizeInBytes &&
        extension == std::array<UINT, 7>{};
}

bool TestScarlettPipelineStream(void* device, const FARPROC* vtable, ID3DBlob* rootBlob,
                                PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE serialize)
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
    put(0x10, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS);
    put(0x28, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS);
    put(0x40, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS);
    put(0x58, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS);
    put(0x70, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS);
    D3D12_BLEND_DESC blend{};
    for (auto& rt : blend.RenderTarget) {
        rt.SrcBlend = rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        rt.BlendOp = rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    put(0x88, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND);
    put(0x8C, blend);
    put(0x1D8, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK);
    put(0x1DC, UINT_MAX);
    D3D12_RASTERIZER_DESC raster{};
    raster.FillMode = D3D12_FILL_MODE_SOLID;
    raster.CullMode = D3D12_CULL_MODE_NONE;
    raster.DepthClipEnable = TRUE;
    put(0x1E0, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER);
    put(0x1E4, raster);
    D3D12_DEPTH_STENCIL_DESC1 depth{};
    depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    depth.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    depth.FrontFace = depth.BackFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
        D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    put(0x210, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1);
    put(0x214, depth);
    put(0x250, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC);
    put(0x254, DXGI_SAMPLE_DESC{1u, 0u});
    put(0x260, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT);
    put(0x278, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY);
    put(0x27C, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    put(0x280, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS);
    put(0x284, DXGI_FORMAT_R8G8B8A8_UNORM);
    put(0x2A4, 1u);
    put(0x2A8, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT);
    const D3D12_PIPELINE_STATE_STREAM_DESC stream{bytes.size(), bytes.data()};

    // A null pointer with nonzero bytecode length must never produce a PSO.
    put(0x30, D3D12_SHADER_BYTECODE{nullptr, 1});
    ComPtr<ID3D12PipelineState> pipeline;
    const HRESULT invalidHr = create(device, &stream, IID_PPV_ARGS(pipeline.GetAddressOf()));
    if (SUCCEEDED(invalidHr) || pipeline) {
        std::fputs("FAIL: invalid Scarlett graphics pipeline stream accepted\n", stderr);
        return false;
    }

    // Exercise the real host PSO path with valid shaders rather than a mock identity.
    constexpr char source[] =
        "float4 vs(uint id : SV_VertexID) : SV_Position { return float4(0, 0, 0, 1); }\n"
        "float4 ps() : SV_Target { return float4(1, 0, 0, 1); }";
    std::vector<uint8_t> vsBytes;
    std::vector<uint8_t> psBytes;
    const bool vsOk = pc_compat::test_fixtures::CompileHlslShaderDxbc(
        std::string_view(source, sizeof(source) - 1u), "vs", "vs_5_0", 0u, vsBytes);
    const bool psOk = pc_compat::test_fixtures::CompileHlslShaderDxbc(
        std::string_view(source, sizeof(source) - 1u), "ps", "ps_5_0", 0u, psBytes);
    HRESULT hr = E_FAIL;
    if (vsOk && psOk) {
        put(0x18, D3D12_SHADER_BYTECODE{vsBytes.data(), vsBytes.size()});
        put(0x30, D3D12_SHADER_BYTECODE{psBytes.data(), psBytes.size()});
        hr = create(device, &stream, IID_PPV_ARGS(pipeline.GetAddressOf()));
    }
    const bool streamPassed = hr == S_OK && pipeline;
    pipeline.Reset();

    using pc_compat::test_fixtures::NativeGraphicsShader;
    const auto nativeVs = NativeGraphicsShader(true, false);
    put(0x18, D3D12_SHADER_BYTECODE{nativeVs.data(), nativeVs.size()});
    // Revisit both a rejected and a valid stage with fresh caller storage.
    for (int i : {0, 1, 2, 0, 1}) {
        const auto nativePs = NativeGraphicsShader(false, i == 1, i == 0);
        put(0x30, D3D12_SHADER_BYTECODE{nativePs.data(), nativePs.size()});
        const auto original = bytes;
        const auto status = create(device, &stream, IID_PPV_ARGS(&pipeline));
        if (original != bytes || (i == 0 ? (status != DXGI_ERROR_UNSUPPORTED || pipeline) :
                (FAILED(status) || !pipeline || !pc_compat::test_fixtures::CheckNativeColor(
                    pipeline.Get(), root.Get(), i == 1 ? 0xff00ff00u : 0xff0000ffu)))) {
            std::fprintf(stderr, "FAIL: native graphics PSO and color readback %d hr=0x%08lX\n", i, status);
            return false;
        }
        pipeline.Reset();
    }
    // GETPC is relative to its own next word in each stage. Load a
    // literal whose neighbour looks like a branch into the table.
    for (UINT mode=0;mode<14;++mode) {
        using pc_compat::test_fixtures::NativeLinkCase;
        const UINT table[]{0xbf810000,2,0xbf82fffe,0x3f800000,0xbf810000,0xbf9f0000};
        const auto stage=[&](bool vertex) {
            if (vertex && (mode==8 || mode==9)) {
                // Offset 4 selects the final word. An eight-byte mask
                // also admits a one-past index and cannot prove safety.
                const UINT ops[]{0xbe881f00,0x8008ff08,64u,0x82098009,
                    mode==8 ? 0xbe8c0384u : 0xbe8c0388u,mode==8 ? 0x870c840cu : 0x870c880cu,
                    0x80080c08,0x82098009,0xf4000284,0xfa000000,0xbf8cc07f,0x7e16020a};
                return NativeGraphicsShader(true,false,false,0,NativeLinkCase::Single,0,ops,table);
            }
            if (vertex) {
                // A carry chain creates the VGPR pair for GLOBAL_LOAD.
                // Read the final table word into clip W. Reject a
                // nonzero high half, a one-past address and an early EXP.
                const UINT ops[]{0xbe881f00,0x8008ff08,68u,0x82098009,mode==6 ? 0x7e180284u : 0x7e180280u,
                    0xd70f020c,0x0000110c,0xd528020d,mode==5 ? 0x00081281u : 0x00081280u,
                    0xdc308000,0x0b7d000c,mode==7 ? 0xbf800000u : 0xbf8c3f70u};
                return NativeGraphicsShader(true,false,false,0,NativeLinkCase::Single,0,ops,table);
            }
            if (mode>=12) {
                // ADD of the GETPC low word inside an EXECZ arm writes
                // a temporary that dies at the join. Mode 13 targets
                // the saved EXEC pair itself and must stay rejected.
                const UINT ops[]{0xbe881f00,0x8008ff08,84u,0x82098009,
                    0x7e100280,0xbe94047e,0x7da41080,0xbf880003,
                    mode==12 ? 0x800cff08u : 0x8014ff08u,0u,
                    mode==12 ? 0x820d8009u : 0x82158009u,0xbefe0414,
                    0xf4000284,0xfa000000,0xbf8cc07f,0x7e0a020au};
                return NativeGraphicsShader(false,false,false,0,NativeLinkCase::Single,0,ops,table);
            }
            if (mode>=10) {
                // Crossing SCC edges duplicate the shared NOP before
                // GETPC. Its physical guest offset still selects the
                // last table word, and a one-past offset still fails.
                const UINT ops[]{0xbf068080,0xbf840002,0xbf068080,0xbf850001,0xbf800000,
                    0xbe881f00,0x8008ff08,mode==10 ? 52u : 56u,0x82098009,
                    0xf4000284,0xfa000000,0xbf8cc07f,0x7e0a020a};
                return NativeGraphicsShader(false,false,false,0,NativeLinkCase::Single,0,ops,table);
            }
            const UINT test=mode;
            // Seven words after GETPC, three export/end words, then
            // two header words and the first data DWORD.
            const UINT ops[]{0xbe881f00,0x8008ff08,test==1 ? 56u : 52u,
                test==2 ? 0x82098109u : 0x82098009u,0xf4000284,0xfa000000,
                test==3 ? 0xbf800000u : 0xbf8cc07fu,0x7e0a020au};
            return NativeGraphicsShader(false,false,false,0,NativeLinkCase::Single,0,ops,
                std::span(table).first(test==4 ? 4u : std::size(table)));
        };
        const auto vs=stage(true), ps=stage(false);
        put(0x18,D3D12_SHADER_BYTECODE{vs.data(),vs.size()});
        put(0x30,D3D12_SHADER_BYTECODE{ps.data(),ps.size()});
        const auto status=create(device,&stream,IID_PPV_ARGS(&pipeline));
        if (mode!=0 && mode!=8 && mode!=10 && mode!=12 ? (status!=DXGI_ERROR_UNSUPPORTED || pipeline) :
            (FAILED(status) || !pipeline ||
             !pc_compat::test_fixtures::CheckNativeColor(pipeline.Get(),root.Get(),0xffffffffu))) {
            std::fprintf(stderr,"FAIL: graphics PC-relative table mode=%u hr=0x%08lX\n",mode,status);
            return false;
        }
        pipeline.Reset();
    }
    const auto varyingVs = NativeGraphicsShader(true, false, false, 3);
    put(0x18, D3D12_SHADER_BYTECODE{varyingVs.data(), varyingVs.size()});
    for (UINT row : {2u, 3u}) {
        const auto varyingPs = NativeGraphicsShader(false, false, false, static_cast<uint8_t>(row));
        put(0x30, D3D12_SHADER_BYTECODE{varyingPs.data(), varyingPs.size()});
        const auto status = create(device, &stream, IID_PPV_ARGS(&pipeline));
        if (row == 2 ? (status != DXGI_ERROR_UNSUPPORTED || pipeline) :
            (FAILED(status) || !pipeline || !pc_compat::test_fixtures::CheckNativeColor(pipeline.Get(),root.Get(),0))) {
            std::fprintf(stderr,"FAIL: varying row %u graphics PSO and readback hr=0x%08lX\n",row,status);
            return false;
        }
        pipeline.Reset();
    }
    if (!pc_compat::test_fixtures::CheckPackedVaryings(device,create,root.Get(),bytes)) return false;
    if (!pc_compat::test_fixtures::CheckNativeGraphicsAtomic64(device, create, root.Get(), bytes, createRoot, serialize)) return false;
    if (!pc_compat::test_fixtures::CheckNativeStreamOptions(device, create, root.Get())) return false;
    if (!pc_compat::test_fixtures::CheckNativeGraphicsSopp(device, create, root.Get(), bytes)) return false;
    if (!pc_compat::test_fixtures::CheckNativeDualSource(device, create, root.Get(), bytes)) return false;
    {
        using namespace pc_compat::test_fixtures;
        // Keep the pixel bytecode alive through both valid and rejected PSOs.
        const auto gapPs = NativeGraphicsShader(false, false);
        put(0x30, D3D12_SHADER_BYTECODE{gapPs.data(), gapPs.size()});
        for (auto mode : {GraphicsFlowGapCase::VccLoopNz, GraphicsFlowGapCase::VccLoopZ,
                         GraphicsFlowGapCase::VccLoopNested, GraphicsFlowGapCase::ParkedMask,
                         GraphicsFlowGapCase::RecoveredVector, GraphicsFlowGapCase::SharedTailFirst,
                         GraphicsFlowGapCase::SharedTailSecond}) {
            const auto gapVs = NativeGraphicsFlowGapShader(mode);
            put(0x18, D3D12_SHADER_BYTECODE{gapVs.data(), gapVs.size()});
            const auto original = bytes;
            const HRESULT status = create(device, &stream, IID_PPV_ARGS(&pipeline));
            if (original != bytes || FAILED(status) || !pipeline ||
                !CheckNativeColor(pipeline.Get(), root.Get(), 0xff0000ffu)) {
                std::fprintf(stderr, "FAIL: backward VCC loop case %u hr=0x%08lX\n", unsigned(mode), status);
                return false;
            }
            pipeline.Reset();
        }
        for (auto mode : {GraphicsFlowGapCase::VccLoopVarying, GraphicsFlowGapCase::VccLoopClobbered,
                         GraphicsFlowGapCase::MixedMask, GraphicsFlowGapCase::LostLane,
                         GraphicsFlowGapCase::StaleVector, GraphicsFlowGapCase::SharedTailMissing,
                         GraphicsFlowGapCase::StaleWord}) {
            const auto gapVs = NativeGraphicsFlowGapShader(mode);
            put(0x18, D3D12_SHADER_BYTECODE{gapVs.data(), gapVs.size()});
            if (create(device, &stream, IID_PPV_ARGS(&pipeline)) != DXGI_ERROR_UNSUPPORTED || pipeline)
                return false;
        }
        put(0x18, D3D12_SHADER_BYTECODE{nativeVs.data(), nativeVs.size()});
    }
    const auto greenPs = NativeGraphicsShader(false,true);
    {
        using namespace pc_compat::test_fixtures;
        const auto saved=bytes;
        put(0x30,D3D12_SHADER_BYTECODE{greenPs.data(),greenPs.size()});
        for (UINT ia : {17u,19u}) {
            const auto vs=NativeGraphicsShader(true,false,false,0,NativeLinkCase::Single,ia);
            put(0x18,D3D12_SHADER_BYTECODE{vs.data(),vs.size()});
            put(0x27C,ia==17 ? 19u : 32u);
            const auto original=bytes;
            const HRESULT status=create(device,&stream,IID_PPV_ARGS(&pipeline));
            if (FAILED(status) || !pipeline || original!=bytes ||
                !CheckNativeColor(pipeline.Get(),root.Get(),0xff00ff00u,NativeLinkCase::Single,device,false,ia)) {
                std::fprintf(stderr,"FAIL: native polygon stream IA=%u hr=0x%08lX\n",ia,status);
                return false;
            }
            pipeline.Reset();
        }
        put(0x18,D3D12_SHADER_BYTECODE{nativeVs.data(),nativeVs.size()});
        put(0x27C,17u); // IA RECTLIST is not a valid PSO topology type.
        if (create(device,&stream,IID_PPV_ARGS(&pipeline))!=E_INVALIDARG || pipeline) return false;
        bytes=saved;
        std::puts("PASS: guest RECT and QUAD stream PSOs fill all 64 pixels, invalid IA-as-PSO rejected");
    }
    // Keep the guest stream ABI (MS tag 0x18). IA and empty tessellation
    // stages are absent from a mesh pipeline, even with zero elements.
    ComPtr<ID3D12Device> host;
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 meshCaps{};
    if (FAILED(root->GetDevice(IID_PPV_ARGS(&host)))) return false;
    if (SUCCEEDED(host->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7,&meshCaps,sizeof(meshCaps))) &&
        meshCaps.MeshShaderTier!=D3D12_MESH_SHADER_TIER_NOT_SUPPORTED) {
        using namespace pc_compat::test_fixtures;
        auto meshBytes=bytes;
        const UINT tag=0x18;
        std::memcpy(meshBytes.data()+0x10,&tag,sizeof(tag));
        const D3D12_SHADER_BYTECODE ps{greenPs.data(),greenPs.size()};
        const auto positionPS=NativeGraphicsShader(false,false,false,1,NativeLinkCase::PositionOnly);
        // An unloaded SRV must match the creation root, but drawing
        // the triangle does not bind or touch a descriptor heap.
        D3D12_DESCRIPTOR_RANGE meshRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,3,0,0};
        D3D12_ROOT_PARAMETER meshTable{};
        meshTable.ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        meshTable.DescriptorTable={1,&meshRange};
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC meshDesc{};
        meshDesc.Version=D3D_ROOT_SIGNATURE_VERSION_1_0;
        D3D12_STATIC_SAMPLER_DESC meshSampler{};
        meshSampler.AddressU=meshSampler.AddressV=meshSampler.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        meshSampler.ComparisonFunc=D3D12_COMPARISON_FUNC_NEVER;
        meshSampler.MaxAnisotropy=1;
        meshSampler.MaxLOD=1.f;
        meshSampler.ShaderRegister=3;
        meshSampler.RegisterSpace=1;
        meshDesc.Desc_1_0={1,&meshTable,1,&meshSampler};
        ComPtr<ID3DBlob> meshBlob;
        ComPtr<ID3D12RootSignature> meshTableRoot;
        if (FAILED(serialize(&meshDesc,&meshBlob,nullptr)) ||
            FAILED(createRoot(device,0,meshBlob->GetBufferPointer(),meshBlob->GetBufferSize(),
                              IID_PPV_ARGS(&meshTableRoot)))) return false;
        for (auto mode:{MeshCase::Static,MeshCase::Dynamic,MeshCase::Duplicate,MeshCase::NoM0,
                       MeshCase::NoIndices,MeshCase::NoPosition,MeshCase::NullOnly,MeshCase::Unbounded,
                       MeshCase::GuardedCounts,MeshCase::EarlyOverwrite,MeshCase::MaskOutsideExec,MeshCase::VoteOutsideExec,
                       MeshCase::VoteLoopClobber,MeshCase::MissingBypassWord,MeshCase::ChangedPredicateSave,
                       MeshCase::WrongVoteNz,MeshCase::WrongVoteZ,MeshCase::ChangedLaneShift,
                       MeshCase::ChangedNestedRestore,MeshCase::EarlyLdsPair,
                       MeshCase::EscapedSiblingWord,MeshCase::WaveMin,MeshCase::WaveMinMissingHalf,
                       MeshCase::WaveMinWrongMask,MeshCase::WaveMinScratch,
                       MeshCase::WaveMinLoop,MeshCase::WaveMinBadLatch,MeshCase::WaveMinForward,MeshCase::WaveMinCrossing,
                       MeshCase::RetiredValue,MeshCase::RetiredWrongEdge,MeshCase::RetiredOverwrite,MeshCase::RetiredEscape,
                       MeshCase::RelativeKey,MeshCase::RelativeMismatch,MeshCase::RelativeStale,MeshCase::RelativeDrain,
                       MeshCase::RelativeSparse,MeshCase::RelativeFault,
                       MeshCase::RelativeNoV0,MeshCase::RelativeNoV0Fault,MeshCase::RelativeOverflow,
                       MeshCase::SharedFirst,MeshCase::SharedSecond,MeshCase::SharedMissing,
                       MeshCase::ScalarPark,MeshCase::ScalarParkStale,MeshCase::ScalarAlias,MeshCase::ScalarAliasSingle,
                       MeshCase::ComplementValue,MeshCase::ComplementWrongFlag,
                       MeshCase::ComplementWrongEdge,MeshCase::ComplementStale,
                       MeshCase::UnloadedSrv,MeshCase::UnloadedWrongRoot,
                       MeshCase::UnloadedSampler,MeshCase::UnloadedWrongSampler,
                       MeshCase::UnloadedWrongPriv,MeshCase::UnloadedWrongUsers,MeshCase::LoadedWithoutUse,
                       MeshCase::LooseCounts,MeshCase::VaryingCounts,
                       MeshCase::ExtraGuard,MeshCase::LooseExtraGuard,MeshCase::StaleGuard,
                       MeshCase::WaveTailCounts,MeshCase::WaveTailMismatch,MeshCase::PositionOnlyPS,
                       MeshCase::CheckedTail,MeshCase::MissingTail,MeshCase::Bitset,MeshCase::BitsetMask,
                       MeshCase::GuardedPrimitive,MeshCase::WrongPrimitiveGuard,MeshCase::EscapedPrimitive}) {
            const bool gradient=mode==MeshCase::PositionOnlyPS;
            auto* meshRoot=mode>=MeshCase::UnloadedSrv && mode<=MeshCase::LoadedWithoutUse ?
                meshTableRoot.Get() : root.Get();
            std::memcpy(meshBytes.data()+8,&meshRoot,sizeof(meshRoot));
            const D3D12_SHADER_BYTECODE selected=gradient ?
                D3D12_SHADER_BYTECODE{positionPS.data(),positionPS.size()} : ps;
            std::memcpy(meshBytes.data()+0x30,&selected,sizeof(selected));
            const auto shader=NativeMeshShader(false,mode);
            const D3D12_SHADER_BYTECODE ms{shader.data(),shader.size()};
            std::memcpy(meshBytes.data()+0x18,&ms,sizeof(ms));
            std::vector<unsigned char> packed;
            for (auto [begin,end]:{std::pair{0,0x40},std::pair{0x88,0x260},std::pair{0x278,0x2b0}})
                packed.insert(packed.end(),meshBytes.begin()+begin,meshBytes.begin()+end);
            const D3D12_PIPELINE_STATE_STREAM_DESC meshStream{packed.size(),packed.data()};
            const auto status=create(device,&meshStream,IID_PPV_ARGS(&pipeline));
            const bool fault=mode==MeshCase::MissingTail || mode==MeshCase::RelativeFault ||
                             mode==MeshCase::RelativeNoV0Fault;
            const bool valid=mode==MeshCase::Static || mode==MeshCase::Dynamic || fault || mode==MeshCase::CheckedTail ||
                             mode==MeshCase::GuardedCounts || mode==MeshCase::ExtraGuard || mode==MeshCase::WaveTailCounts ||
                             mode==MeshCase::Bitset || mode==MeshCase::WaveMin || mode==MeshCase::WaveMinLoop || mode==MeshCase::WaveMinForward ||
                             mode==MeshCase::GuardedPrimitive || mode==MeshCase::RetiredValue ||
                             mode==MeshCase::RelativeKey || mode==MeshCase::RelativeSparse || mode==MeshCase::ScalarPark ||
                             mode==MeshCase::SharedFirst || mode==MeshCase::SharedSecond ||
                             mode==MeshCase::RelativeNoV0 || mode==MeshCase::RelativeOverflow ||
                             mode==MeshCase::ScalarAlias || mode==MeshCase::ComplementValue || gradient;
            if ((valid || mode==MeshCase::UnloadedSrv || mode==MeshCase::UnloadedSampler) ?
                        (FAILED(status) || !pipeline || !CheckNativeColor(pipeline.Get(),meshRoot,
                           gradient ? 0u : fault ? 0xffff0000u : 0xff00ff00u,
                           NativeLinkCase::Single,device,true,0,fault)) :
                        (status!=DXGI_ERROR_UNSUPPORTED || pipeline)) {
                std::fprintf(stderr,"FAIL: mesh stream and readback %u hr=0x%08lX\n",UINT(mode),status);
                return false;
            }
            pipeline.Reset();
        }
        std::memcpy(meshBytes.data()+0x30,&ps,sizeof(ps));
        std::puts("PASS: guest DispatchMesh, bounded counts, cross-wave tail coverage, missing EXP fault and 8x8 readback");
        if (!CheckNativeAmplification(device,create,meshBytes,root.Get())) return false;
        if (!CheckNativeDispatchMesh(device,create,meshBytes,root.Get())) return false;
    } else std::puts("SKIP: mesh output readback requires MeshShaderTier support");
    if (!pc_compat::test_fixtures::CheckNativeVaryings(device, create, root.Get(), bytes, createRoot, serialize)) return false;
    D3D12_INPUT_ELEMENT_DESC inputElement{"POSITION",0,DXGI_FORMAT_R32_FLOAT,
        0,0,D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0};
    // A nonempty layout is equally invalid when it follows both stages.
    put(0x18,D3D12_SHADER_BYTECODE{nativeVs.data(),nativeVs.size()});
    put(0x30,D3D12_SHADER_BYTECODE{greenPs.data(),greenPs.size()});
    put(0x268,D3D12_INPUT_LAYOUT_DESC{&inputElement,1});
    if (create(device,&stream,IID_PPV_ARGS(&pipeline))!=DXGI_ERROR_UNSUPPORTED || pipeline) return false;
    put(0x268,D3D12_INPUT_LAYOUT_DESC{});
    put(0x18, D3D12_SHADER_BYTECODE{vsBytes.data(), vsBytes.size()});
    std::puts("PASS: native VS/PS patched exports, 8x8 colors, interpolated gradient and invalid linkage");

    // Exercise both stream orders with an integer attachment sharing RT0's
    // blend state. The caller's stream must remain valid for repeated use.
    constexpr char mrtSource[] =
        "void ps(out float4 color : SV_Target0, out uint tag : SV_Target1) {"
        " color = float4(1, 0, 0, 1); tag = 7; }";
    std::vector<uint8_t> mrtBytes;
    if (!pc_compat::test_fixtures::CompileHlslShaderDxbc(
            mrtSource, "ps", "ps_5_0", 0u, mrtBytes)) return false;
    auto sharedBlend = blend;
    sharedBlend.RenderTarget[0].BlendEnable = TRUE;
    sharedBlend.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    put(0x8C, sharedBlend);
    put(0x30, D3D12_SHADER_BYTECODE{mrtBytes.data(), mrtBytes.size()});
    put(0x288, DXGI_FORMAT_R8_UINT);
    put(0x2A4, 2u);
    for (unsigned order = 0; order < 2; ++order) {
        if (order) std::rotate(bytes.begin() + 0x88, bytes.begin() + 0x280, bytes.begin() + 0x2A8);
        const auto original = bytes;
        const HRESULT mrtHr = create(device, &stream, IID_PPV_ARGS(pipeline.GetAddressOf()));
        if (FAILED(mrtHr) || !pipeline || original != bytes) {
            std::fprintf(stderr, "FAIL: mixed integer RTV stream order=%u hr=0x%08lX\n", order, mrtHr);
            return false;
        }
        pipeline.Reset();
    }

    // Exercise the actual GDKX extension slots with SDK default descriptors
    // and an unsupported non-default option. Do not pass host vtables as Xbox PSOs.
    using CreateGraphicsX = HRESULT (STDMETHODCALLTYPE*)(void*,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, UINT, const void*, REFIID, void**);
    using CreateComputeX = HRESULT (STDMETHODCALLTYPE*)(void*,
        const D3D12_COMPUTE_PIPELINE_STATE_DESC*, UINT, const void*, REFIID, void**);
    const auto createGraphicsX = std::bit_cast<CreateGraphicsX>(vtable[0x1E0 / sizeof(FARPROC)]);
    const auto createComputeX = std::bit_cast<CreateComputeX>(vtable[0x1F0 / sizeof(FARPROC)]);
    bool graphicsXPassed = false, computeXPassed = false;
    if (vsOk && psOk) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC graphics{};
        graphics.pRootSignature = root.Get();
        graphics.VS = {vsBytes.data(), vsBytes.size()};
        graphics.PS = {psBytes.data(), psBytes.size()};
        graphics.BlendState = blend;
        graphics.SampleMask = UINT_MAX;
        graphics.RasterizerState = raster;
        graphics.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        graphics.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        graphics.DepthStencilState.FrontFace = graphics.DepthStencilState.BackFace = depth.FrontFace;
        graphics.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        graphics.NumRenderTargets = 1u;
        graphics.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        graphics.SampleDesc = {1u, 0u};
        std::array<std::array<UINT, 16>, 3> extensions{};
        extensions[1][0] = 2u;
        extensions[1][1] = UINT_MAX;
        extensions[2][0] = 3u;
        const HRESULT defaultHr = createGraphicsX(device, &graphics, 3u, extensions.data(),
            IID_PPV_ARGS(pipeline.GetAddressOf()));
        graphicsXPassed = SUCCEEDED(defaultHr) && pipeline;
        pipeline.Reset();
        // Both descriptor entry points must translate the guest stages and
        // register a graphics view just like the stream path. A native cache
        // from the caller is unrelated to the newly generated desktop DXIL.
        using CreateGraphics = HRESULT (STDMETHODCALLTYPE*)(void*,
            const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
        const auto createGraphics = std::bit_cast<CreateGraphics>(vtable[0x50 / sizeof(FARPROC)]);
        const auto wrongRow = NativeGraphicsShader(false,false,false,2);
        const UINT staleCache = 0xabcdef01;
        for (bool extended : {false,true}) {
            auto desc = graphics;
            const auto submit = [&]() {
                pipeline.Reset();
                return extended ? createGraphicsX(device,&desc,3,extensions.data(),IID_PPV_ARGS(&pipeline))
                                : createGraphics(device,&desc,IID_PPV_ARGS(&pipeline));
            };
            const auto rejected = [&]() { return submit()==DXGI_ERROR_UNSUPPORTED && !pipeline; };
            if (!extended && (FAILED(submit()) || !pipeline)) return false; // desktop DXBC
            desc.VS = {nativeVs.data(),nativeVs.size()};
            if (!rejected()) return false; // guest VS with desktop PS
            desc.PS = {greenPs.data(),greenPs.size()};
            desc.CachedPSO = {&staleCache,sizeof(staleCache)};
            if (FAILED(submit()) || !pipeline || desc.VS.pShaderBytecode!=nativeVs.data() ||
                desc.PS.pShaderBytecode!=greenPs.data() || desc.CachedPSO.pCachedBlob!=&staleCache ||
                !pc_compat::test_fixtures::CheckNativeColor(pipeline.Get(),root.Get(),0xff00ff00u)) {
                std::fprintf(stderr,"FAIL: native descriptor graphics readback X=%d\n",int(extended));
                return false;
            }
            desc.CachedPSO = {};
            for (UINT type : {19u,32u,0u,17u,UINT_MAX}) {
                desc.PrimitiveTopologyType=static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(type);
                const auto status=submit();
                const bool valid=type==19u || type==32u;
                if (UINT(desc.PrimitiveTopologyType)!=type ||
                    (valid ? FAILED(status) || !pipeline : status!=E_INVALIDARG || pipeline)) {
                    std::fprintf(stderr,"FAIL: guest PSO topology=%u X=%d hr=0x%08lX\n",type,int(extended),status);
                    return false;
                }
            }
            desc.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            desc.InputLayout = {&inputElement,1};
            if (!rejected()) return false;
            desc.InputLayout = {};
            desc.GS = desc.VS;
            if (!rejected()) return false;
            desc.GS = {};
            desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UINT;
            if (!rejected()) return false;
            desc.RTVFormats[0] = graphics.RTVFormats[0];
            desc.VS = {varyingVs.data(),varyingVs.size()};
            desc.PS = {wrongRow.data(),wrongRow.size()};
            if (!rejected()) return false;
            desc.VS = graphics.VS;
            if (!rejected()) return false; // desktop VS with guest PS
        }
        std::puts("PASS: standard and extended native graphics, color readback and linkage rejection");
        extensions[0][1] = 1u;
        graphicsXPassed = graphicsXPassed &&
            createGraphicsX(device, &graphics, 3u, extensions.data(),
                IID_PPV_ARGS(pipeline.GetAddressOf())) == E_NOTIMPL && !pipeline;
    }

    constexpr char computeSource[] = "[numthreads(1,1,1)] void cs() {}";
    std::vector<uint8_t> csBytes;
    if (pc_compat::test_fixtures::CompileHlslShaderDxbc(
        std::string_view(computeSource, sizeof(computeSource) - 1u), "cs", "cs_5_0", 0u, csBytes)) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};
        compute.pRootSignature = root.Get();
        compute.CS = {csBytes.data(), csBytes.size()};
        std::array<UINT, 7> extension{};
        const HRESULT defaultHr = createComputeX(device, &compute, 1u, extension.data(),
            IID_PPV_ARGS(pipeline.GetAddressOf()));
        computeXPassed = SUCCEEDED(defaultHr) && pipeline &&
            CheckDefaultComputeDesc(pipeline.Get(), root.Get(), csBytes);
        pipeline.Reset();
        extension[1] = 1u;
        computeXPassed = computeXPassed &&
            createComputeX(device, &compute, 1u, extension.data(),
                IID_PPV_ARGS(pipeline.GetAddressOf())) == E_NOTIMPL && !pipeline;
    }
    pipeline.Reset();
    std::puts(graphicsXPassed ? "PASS: GDKX graphics extension validation" : "FAIL: GDKX graphics extension validation");
    std::puts(computeXPassed ? "PASS: GDKX compute extension round trip" : "FAIL: GDKX compute extension round trip");
    const bool passed = streamPassed && graphicsXPassed && computeXPassed;
    if (!passed) {
        std::fprintf(stderr, "FAIL: valid Scarlett graphics pipeline stream returned 0x%08lX\n", hr);
    } else {
        std::puts("PASS: invalid Scarlett stream rejected and valid graphics PSO created");
    }
    return passed;
}

bool TestScarlettDeviceAbi(const LoadedExports& api)
{
    D3D12XBOX_CREATE_DEVICE_PARAMETERS desktopParams{};
    desktopParams.Version = D3D12_SDK_VERSION;
    desktopParams.GraphicsCommandQueueRingSizeBytes = 1024u * 1024u;
    ID3D12Device* desktop = nullptr;
    HRESULT hr = api.createDevice(nullptr, &desktopParams, __uuidof(ID3D12Device),
                                  reinterpret_cast<void**>(&desktop));
    if (FAILED(hr) || !desktop) {
        std::fprintf(stderr, "FAIL: Desktop device creation for Scarlett ABI test returned 0x%08lX\n", hr);
        return false;
    }

    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = D3D12XBOX_SCARLETT_CREATE_VERSION;
    params.GraphicsCommandQueueRingSizeBytes = 1024u * 1024u;
    void* device = nullptr;
    hr = api.createDevice(nullptr, &params, __uuidof(ID3D12Device11), &device);
    if (FAILED(hr) || !device) {
        desktop->Release();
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

    // All three allocation interfaces use the same packing core, with
    // distinct SDK DESC/DESC1 strides and per-resource offsets.
    using AllocationInfo1 = D3D12_RESOURCE_ALLOCATION_INFO* (STDMETHODCALLTYPE*)(
        D3D12_RESOURCE_ALLOCATION_INFO*, void*, UINT, UINT,
        const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_ALLOCATION_INFO1*);
    using AllocationInfo2 = D3D12_RESOURCE_ALLOCATION_INFO* (STDMETHODCALLTYPE*)(
        D3D12_RESOURCE_ALLOCATION_INFO*, void*, UINT, UINT,
        const D3D12_RESOURCE_DESC1*, D3D12_RESOURCE_ALLOCATION_INFO1*);
    const auto allocation1 = std::bit_cast<AllocationInfo1>(vtable[0x2F8 / sizeof(FARPROC)]);
    const auto allocation2 = std::bit_cast<AllocationInfo2>(vtable[0x360 / sizeof(FARPROC)]);
    D3D12_RESOURCE_DESC pair[2]{buffer, buffer};
    pair[1].Width *= 2;
    D3D12_RESOURCE_DESC1 pair1[2]{};
    std::memcpy(&pair1[0], &pair[0], sizeof(buffer));
    std::memcpy(&pair1[1], &pair[1], sizeof(buffer));
    struct AllocationDetails { D3D12_RESOURCE_ALLOCATION_INFO1 entries[2]; UINT64 guard; };
    constexpr UINT64 allocationGuard = 0x94FEDEAD12AB8071ull;
    AllocationDetails details1{{}, allocationGuard}, details2{{}, allocationGuard};
    D3D12_RESOURCE_ALLOCATION_INFO total0{}, total1{}, total2{};
    passed &= allocationInfo(&total0, device, 1, 2, pair) == &total0;
    passed &= allocation1(&total1, device, 1, 2, pair, details1.entries) == &total1;
    passed &= allocation2(&total2, device, 1, 2, pair1, details2.entries) == &total2;
    passed &= total0.SizeInBytes == 3 * buffer.Width && total0.Alignment == expected.Alignment &&
              total0.SizeInBytes == total1.SizeInBytes && total0.Alignment == total1.Alignment &&
              total0.SizeInBytes == total2.SizeInBytes && total0.Alignment == total2.Alignment &&
              details1.entries[0].Offset == 0 && details1.entries[0].SizeInBytes == buffer.Width &&
              details1.entries[1].Offset == buffer.Width && details1.entries[1].SizeInBytes == 2 * buffer.Width &&
              std::memcmp(details1.entries, details2.entries, sizeof(details1.entries)) == 0 &&
              details1.guard == allocationGuard && details2.guard == allocationGuard;

    // A render-graph volume must reserve the guest tile span before packing
    // its neighbor. This shape uses thick tiles for UAV and thin tiles for RT.
    D3D12_RESOURCE_DESC volume{
        D3D12_RESOURCE_DIMENSION_TEXTURE3D, 0u, 129u, 33u, 17u, 1u,
        DXGI_FORMAT_R16_FLOAT, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
        D3D12_RESOURCE_FLAG_NONE};
    for (const auto flags : {D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET}) {
        volume.Flags = flags;
        const auto nativeVolume = desktop->GetResourceAllocationInfo(1u, 1u, &volume);
        const D3D12_RESOURCE_DESC volumePair[]{volume, buffer};
        D3D12_RESOURCE_ALLOCATION_INFO volumeTotal{};
        D3D12_RESOURCE_ALLOCATION_INFO1 volumeDetails[2]{};
        const UINT64 guestTiles = flags == D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET ? 17ull : 10ull;
        const UINT64 guestVolumeBytes = guestTiles * D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        const UINT64 volumeBytes = (std::max)(guestVolumeBytes, nativeVolume.SizeInBytes);
        const bool volumePlacement = nativeVolume.SizeInBytes != UINT64_MAX &&
            allocation1(&volumeTotal, device, 1u, 2u, volumePair, volumeDetails) == &volumeTotal &&
            volumeDetails[0].SizeInBytes == volumeBytes &&
            volumeDetails[1].Offset == volumeBytes &&
            volumeTotal.SizeInBytes == volumeBytes + buffer.Width;
        std::printf("%s: volume placement flags=%x guest=%llu desktop=%llu nextOffset=%llu\n",
            volumePlacement ? "PASS" : "FAIL", static_cast<UINT>(flags), guestVolumeBytes,
            nativeVolume.SizeInBytes, volumeDetails[1].Offset);
        passed &= volumePlacement;
    }
    // Even a tiny RT volume cannot opt into the 4 KiB streaming alignment.
    volume.Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
    volume.Width = 4u;
    volume.Height = 4u;
    volume.DepthOrArraySize = 4u;
    volume.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_RESOURCE_ALLOCATION_INFO smallRt{};
    const bool rejectedSmallRt = allocationInfo(&smallRt, device, 1u, 1u, &volume) == &smallRt &&
        smallRt.SizeInBytes == UINT64_MAX && smallRt.Alignment == 0u;
    if (!rejectedSmallRt) std::fputs("FAIL: small-aligned RT volume returned an allocation footprint\n", stderr);
    passed &= rejectedSmallRt;

    // A title-side RGB9E5 RT/UAV allocation remains packed when the desktop
    // materializes a wider writable texture. Keep this independent of the
    // adapter's physical placement alignment and padding rules.
    D3D12_FEATURE_DATA_FORMAT_SUPPORT packedSupport{DXGI_FORMAT_R9G9B9E5_SHAREDEXP};
    const bool nativePackedWritable = SUCCEEDED(desktop->CheckFeatureSupport(
        D3D12_FEATURE_FORMAT_SUPPORT, &packedSupport, sizeof(packedSupport))) &&
        (packedSupport.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0 &&
        (packedSupport.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
    if (!nativePackedWritable) {
        D3D12_RESOURCE_DESC packed{};
        packed.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        packed.Width = 1920;
        packed.Height = 1080;
        packed.DepthOrArraySize = 1;
        packed.MipLevels = 1;
        packed.Format = DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
        packed.SampleDesc = {1, 0};
        const auto packedNative = desktop->GetResourceAllocationInfo(1, 1, &packed);
        packed.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_RESOURCE_DESC1 packed1{};
        std::memcpy(&packed1, &packed, sizeof(packed));
        D3D12_RESOURCE_ALLOCATION_INFO packed0Result{}, packed2Result{};
        D3D12_RESOURCE_ALLOCATION_INFO1 packedDetail{};
        const bool usesTitleBytes = allocationInfo(&packed0Result, device, 1, 1, &packed) == &packed0Result &&
            allocation2(&packed2Result, device, 1, 1, &packed1, &packedDetail) == &packed2Result &&
            packedNative.SizeInBytes != UINT64_MAX && packedNative.SizeInBytes != 0 &&
            packed0Result.SizeInBytes == packedNative.SizeInBytes &&
            packed2Result.SizeInBytes == packedNative.SizeInBytes &&
            packed0Result.Alignment == packedNative.Alignment && packed2Result.Alignment == packedNative.Alignment &&
            packedDetail.Offset == 0 && packedDetail.SizeInBytes == packedNative.SizeInBytes &&
            packedDetail.Alignment == packedNative.Alignment;
        std::printf("%s: RGB9E5 title allocation expected=%llu actual=%llu details=%llu\n",
                    usesTitleBytes ? "PASS" : "FAIL", packedNative.SizeInBytes,
                    packed0Result.SizeInBytes, packedDetail.SizeInBytes);
        passed &= usesTitleBytes;
    }

    using Footprints1 = void (STDMETHODCALLTYPE*)(void*, const D3D12_RESOURCE_DESC1*, UINT, UINT, UINT64,
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT*, UINT*, UINT64*, UINT64*);
    const auto footprints1 = std::bit_cast<Footprints1>(vtable[0x380 / sizeof(FARPROC)]);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT nativeFootprint{}, actualFootprint{};
    UINT nativeRows = 0, actualRows = 0;
    UINT64 nativeRowBytes = 0, actualRowBytes = 0, nativeTotal = 0, actualTotal = 0;
    desktop->GetCopyableFootprints(&buffer, 0, 1, 0, &nativeFootprint, &nativeRows, &nativeRowBytes, &nativeTotal);
    footprints1(device, &pair1[0], 0, 1, 0, &actualFootprint, &actualRows, &actualRowBytes, &actualTotal);
    passed &= actualTotal == nativeTotal && actualRowBytes == nativeRowBytes &&
              actualRows == nativeRows && actualFootprint.Offset == nativeFootprint.Offset &&
              actualFootprint.Footprint.RowPitch == nativeFootprint.Footprint.RowPitch;

    for (UINT i = 0; i < 139u; ++i) passed &= vtable[i] != nullptr;
    using CreateList1 = HRESULT (STDMETHODCALLTYPE*)(void*, UINT, D3D12_COMMAND_LIST_TYPE,
        D3D12_COMMAND_LIST_FLAGS, REFIID, void**);
    struct RejectedOutput { void* object; UINT64 guard; } rejected{device, allocationGuard};
    const auto unsupportedCreate = std::bit_cast<CreateList1>(vtable[0x2D0 / sizeof(FARPROC)]);
    passed &= unsupportedCreate(device, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT,
        D3D12_COMMAND_LIST_FLAG_NONE, __uuidof(ID3D12GraphicsCommandList), &rejected.object) == E_NOTIMPL &&
        rejected.object == nullptr && rejected.guard == allocationGuard;
    using EnumerateMetaCommands = HRESULT (STDMETHODCALLTYPE*)(void*, UINT*, void*);
    UINT metaCount = 1u;
    passed &= std::bit_cast<EnumerateMetaCommands>(vtable[0x310 / sizeof(FARPROC)])(
        device, &metaCount, nullptr) == E_NOTIMPL && metaCount == 0;
    std::puts(passed ? "PASS: allocation interfaces, footprints1, typed rejection outputs and SDK vtable extents"
                     : "FAIL: allocation interfaces, footprints1 or typed rejection outputs");

    const auto createPlaced = std::bit_cast<HRESULT (STDMETHODCALLTYPE*)(
        void*, D3D12_GPU_VIRTUAL_ADDRESS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
        const D3D12_CLEAR_VALUE*, REFIID, void**)>(vtable[0x160 / sizeof(FARPROC)]);
    const auto createPlaced1 = std::bit_cast<HRESULT (STDMETHODCALLTYPE*)(
        void*, D3D12_GPU_VIRTUAL_ADDRESS, const D3D12_RESOURCE_DESC1*, D3D12_BARRIER_LAYOUT,
        const D3D12_CLEAR_VALUE*, REFIID, void**)>(vtable[0x428 / sizeof(FARPROC)]);
    const auto createCommitted3 = std::bit_cast<HRESULT (STDMETHODCALLTYPE*)(
        void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC1*,
        D3D12_BARRIER_LAYOUT, const D3D12_CLEAR_VALUE*, ID3D12ProtectedResourceSession*, UINT,
        const DXGI_FORMAT*, REFIID, void**)>(vtable[0x3F8 / sizeof(FARPROC)]);
    const auto expectRejected = [&](HRESULT expectedHr, auto&& create) {
        void* output = device;
        const HRESULT status = create(&output);
        const bool rejected = status == expectedHr && output == nullptr;
        if (!rejected) {
            std::fprintf(stderr, "FAIL: Scarlett resource rejection returned 0x%08lX, wanted 0x%08lX with null output\n",
                static_cast<DWORD>(status), static_cast<DWORD>(expectedHr));
            if (SUCCEEDED(status) && output && output != device) {
                static_cast<IUnknown*>(output)->Release();
            }
        }
        return rejected;
    };
    passed &= expectRejected(E_INVALIDARG, [&](void** out) {
        return createPlaced(device, 0ull, &buffer, D3D12_RESOURCE_STATE_COMMON,
            nullptr, __uuidof(ID3D12Resource), out);
    });
    passed &= expectRejected(E_INVALIDARG, [&](void** out) {
        return createPlaced1(device, 0ull, &pair1[0], D3D12_BARRIER_LAYOUT_COMMON,
            nullptr, __uuidof(ID3D12Resource), out);
    });

    std::vector<std::byte> titleBacking(64u * 1024u);
    const auto titleVa = static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(reinterpret_cast<UINT_PTR>(titleBacking.data()));
    constexpr D3D12_HEAP_PROPERTIES defaultHeap{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC1 feedback{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 32ull, 32u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, {4u, 4u, 1u}};
    // Xbox enum values differ from the desktop SDK enum in this test.
    for (const UINT format : {187u, 188u}) {
        feedback.Format = static_cast<DXGI_FORMAT>(format);
        D3D12_RESOURCE_DESC feedbackLegacy{};
        std::memcpy(&feedbackLegacy, &feedback, sizeof(feedbackLegacy));
        passed &= expectRejected(E_NOTIMPL, [&](void** out) {
            return createPlaced(device, titleVa, &feedbackLegacy, D3D12_RESOURCE_STATE_COMMON,
                nullptr, __uuidof(ID3D12Resource), out);
        });
        passed &= expectRejected(E_NOTIMPL, [&](void** out) {
            return createPlaced1(device, titleVa, &feedback, D3D12_BARRIER_LAYOUT_COMMON,
                nullptr, __uuidof(ID3D12Resource), out);
        });
        passed &= expectRejected(E_NOTIMPL, [&](void** out) {
            return createCommitted3(device, &defaultHeap, D3D12_HEAP_FLAG_NONE, &feedback,
                D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr, 0u, nullptr, __uuidof(ID3D12Resource), out);
        });
        // A known feedback format is unsupported even without region metadata.
        auto noRegion = feedback;
        noRegion.SamplerFeedbackMipRegion = {};
        D3D12_RESOURCE_ALLOCATION_INFO unsupported{};
        passed &= allocation2(&unsupported, device, 1u, 1u, &noRegion, nullptr) == &unsupported &&
            unsupported.SizeInBytes == UINT64_MAX;
    }
    feedback.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    passed &= expectRejected(E_INVALIDARG, [&](void** out) {
        return createPlaced1(device, titleVa, &feedback, D3D12_BARRIER_LAYOUT_COMMON,
            nullptr, __uuidof(ID3D12Resource), out);
    });
    passed &= expectRejected(E_INVALIDARG, [&](void** out) {
        return createCommitted3(device, &defaultHeap, D3D12_HEAP_FLAG_NONE, &feedback,
            D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr, 0u, nullptr, __uuidof(ID3D12Resource), out);
    });

    constexpr D3D12_RESOURCE_DESC1 validTexture{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 32ull, 32u, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM,
        {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE, {}};
    std::array badShapes{validTexture, validTexture, validTexture, validTexture, validTexture, validTexture};
    badShapes[0].Dimension = D3D12_RESOURCE_DIMENSION_UNKNOWN;
    badShapes[1].Height = 0u;
    badShapes[2].Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
    badShapes[3].DepthOrArraySize = 0u;
    badShapes[4].MipLevels = 7u; // A 32x32 texture has at most six levels.
    badShapes[5].Format = DXGI_FORMAT_UNKNOWN;
    for (const auto& bad : badShapes) {
        D3D12_RESOURCE_DESC plain{};
        std::memcpy(&plain, &bad, sizeof(plain));
        passed &= expectRejected(E_INVALIDARG, [&](void** out) {
            return createPlaced(device, titleVa, &plain, D3D12_RESOURCE_STATE_COMMON,
                nullptr, __uuidof(ID3D12Resource), out);
        });
        passed &= expectRejected(E_INVALIDARG, [&](void** out) {
            return createPlaced1(device, titleVa, &bad, D3D12_BARRIER_LAYOUT_COMMON,
                nullptr, __uuidof(ID3D12Resource), out);
        });
    }
    auto completeMipChain = validTexture;
    completeMipChain.MipLevels = 0u;
    ComPtr<ID3D12Resource> validPlaced;
    passed &= SUCCEEDED(createPlaced1(device, titleVa, &completeMipChain, D3D12_BARRIER_LAYOUT_COMMON,
        nullptr, IID_PPV_ARGS(validPlaced.GetAddressOf()))) && validPlaced;
    validPlaced.Reset();

    std::array badQueries{validTexture, validTexture, validTexture, validTexture, validTexture};
    badQueries[0].Alignment = 0x3000ull;
    badQueries[1].Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    badQueries[1].SampleDesc.Count = D3D12_MAX_MULTISAMPLE_SAMPLE_COUNT + 1u;
    badQueries[2].Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL; // Incompatible RGBA8 format.
    badQueries[3].Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    badQueries[3].Width = UINT64_MAX;
    badQueries[3].Height = UINT_MAX;
    badQueries[3].DepthOrArraySize = UINT16_MAX;
    badQueries[3].Format = DXGI_FORMAT_R16_FLOAT;
    badQueries[3].Layout = D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE;
    badQueries[4].Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    badQueries[4].Format = DXGI_FORMAT_D32_FLOAT;
    for (const auto& bad : badQueries) {
        D3D12_RESOURCE_DESC plain{};
        std::memcpy(&plain, &bad, sizeof(plain));
        D3D12_RESOURCE_ALLOCATION_INFO invalid0{}, invalid2{};
        const D3D12_RESOURCE_DESC1 batch[]{validTexture, bad};
        AllocationDetails details{{}, allocationGuard};
        const bool invalid = allocationInfo(&invalid0, device, 1u, 1u, &plain) == &invalid0 &&
            invalid0.SizeInBytes == UINT64_MAX &&
            allocation2(&invalid2, device, 1u, 2u, batch, details.entries) == &invalid2 &&
            invalid2.SizeInBytes == UINT64_MAX &&
            details.entries[0].Offset == UINT64_MAX && details.entries[1].SizeInBytes == UINT64_MAX &&
            details.guard == allocationGuard;
        if (!invalid) std::fputs("FAIL: invalid Scarlett allocation query returned a footprint\n", stderr);
        passed &= invalid;
    }

    // Verify RDNA2 narrow tiled texture allocation floor.
    {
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
            // 64 KiB placement for 3D streaming payloads (ttdb_graphics.ttpf TEX[200]/[575]/[901]).
            {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 256, 32, 8, 1, DXGI_FORMAT_R16_FLOAT, 0, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x40000ull, 0x40000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 256, 32, 8, 1, DXGI_FORMAT_R16_FLOAT, 0, static_cast<D3D12_TEXTURE_LAYOUT>(0x105), 0x40000ull, 0x40000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 256, 32, 8, 1, DXGI_FORMAT_R16_FLOAT, D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x40000ull, 0x40000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 32, 64, 32, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x80000ull, 0x80000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 32, 32, 32, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x40000ull, 0x40000ull},
            // The non-power-of-two shape distinguishes thick 4 KiB, thick 64 KiB and thin 64 KiB addressing.
            {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 129, 33, 17, 1, DXGI_FORMAT_R16_FLOAT, 0, D3D12_TEXTURE_LAYOUT_UNKNOWN, 0x70000ull, 0x70000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 129, 33, 17, 1, DXGI_FORMAT_R16_FLOAT, 0, static_cast<D3D12_TEXTURE_LAYOUT>(0x105), 0x70000ull, 0x70000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 129, 33, 17, 1, DXGI_FORMAT_R16_FLOAT, 0, static_cast<D3D12_TEXTURE_LAYOUT>(0x109), 0xA0000ull, 0xA0000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 129, 33, 17, 1, DXGI_FORMAT_R16_FLOAT, 0, static_cast<D3D12_TEXTURE_LAYOUT>(0x111), 0xA0000ull, 0xA0000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 129, 33, 17, 1, DXGI_FORMAT_R16_FLOAT, 0, static_cast<D3D12_TEXTURE_LAYOUT>(0x11A), 0xA0000ull, 0xA0000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 129, 33, 17, 1, DXGI_FORMAT_R16_FLOAT, 0, static_cast<D3D12_TEXTURE_LAYOUT>(0x118), 0x110000ull, 0x110000ull},
            {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 129, 33, 17, 1, DXGI_FORMAT_R16_FLOAT, 0, static_cast<D3D12_TEXTURE_LAYOUT>(0x11B), 0x110000ull, 0x110000ull},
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
        D3D12_RESOURCE_DESC variableVolume{
            D3D12_RESOURCE_DIMENSION_TEXTURE3D, 0, 129, 33, 17, 1, DXGI_FORMAT_R16_FLOAT,
            {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
        for (UINT layout : {0x10Cu, 0x10Du, 0x10Eu, 0x10Fu, 0x11Cu, 0x11Du, 0x11Eu, 0x11Fu}) {
            variableVolume.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(layout);
            D3D12_RESOURCE_ALLOCATION_INFO info{};
            if (allocationInfo(&info, device, 1, 1, &variableVolume) != &info || info.SizeInBytes != UINT64_MAX) {
                std::fprintf(stderr, "FAIL: unsupported variable volume swizzle 0x%X returned a footprint\n", layout);
                passed = false;
            }
        }
    }
    passed &= release(device) == 0;
    passed &= desktop->Release() == 0;

    std::puts(passed
        ? "PASS: Scarlett vtable returns native heap properties and allocation info using its result-first ABI"
        : "FAIL: Scarlett heap/allocation ABI or COM lifetime mismatch");
    return passed;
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

    // Strict GDKX boundary/alignment rejections (zero ring, under-min, misaligned, out-of-range)
    auto expectInvalidParams = [&](const D3D12XBOX_CREATE_DEVICE_PARAMETERS& invalid, const char* label) -> bool {
        void* outDev = reinterpret_cast<void*>(static_cast<uintptr_t>(0xDEADBEEFULL));
        const HRESULT checkHr = api.createDevice(nullptr, &invalid, __uuidof(ID3D12Device), &outDev);
        if (checkHr != E_INVALIDARG || outDev != nullptr) {
            std::fprintf(stderr, "FAIL: %s check failed (hr=0x%08lX, out=%p)\n", label, checkHr, outDev);
            return false;
        }
        return true;
    };

    {
        D3D12XBOX_CREATE_DEVICE_PARAMETERS p{};
        p.Version = D3D12XBOX_SCARLETT_CREATE_VERSION;
        p.GraphicsCommandQueueRingSizeBytes = 0u;
        if (!expectInvalidParams(p, "zero command queue ring size")) {
            return false;
        }

        p.GraphicsCommandQueueRingSizeBytes = 64u * 1024u;
        if (!expectInvalidParams(p, "under-minimum (<128 KiB) ring size")) {
            return false;
        }

        p.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_MIN_COMMAND_QUEUE_RING_BYTES + 4u * 1024u;
        if (!expectInvalidParams(p, "non-64KiB-aligned ring size")) {
            return false;
        }

        p.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES - 1u;
        if (!expectInvalidParams(p, "out-of-range near-sentinel ring size")) {
            return false;
        }

        p.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
        p.GraphicsScratchMemorySizeBytes = 123u;
        if (!expectInvalidParams(p, "misaligned graphics scratch size")) {
            return false;
        }

        p.GraphicsScratchMemorySizeBytes = D3D12XBOX_MAX_SCRATCH_MEMORY_BYTES + D3D12XBOX_DEVICE_SIZE_ALIGNMENT_BYTES;
        if (!expectInvalidParams(p, "out-of-range graphics scratch size")) {
            return false;
        }

        p.GraphicsScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
        p.ComputeScratchMemorySizeBytes = 4u * 1024u;
        if (!expectInvalidParams(p, "non-64KiB-aligned compute scratch size")) {
            return false;
        }

        p.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES - 1u;
        if (!expectInvalidParams(p, "out-of-range near-sentinel compute scratch size")) {
            return false;
        }

        p.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
        p.pDXRStackBuffer = 0x0000000100000000ull;
        p.DXRStackBufferOverrideSizeBytes = 0u;
        if (!expectInvalidParams(p, "non-zero DXR stack buffer with zero override size")) {
            return false;
        }

        p.pDXRStackBuffer = 0ull;
        p.DXRStackBufferOverrideSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
        if (!expectInvalidParams(p, "out-of-range DXR stack override size")) {
            return false;
        }

        p.DXRStackBufferOverrideSizeBytes = 0u;
        p.AmplificationShaderIndirectArgsBufferSize = 123u;
        if (!expectInvalidParams(p, "misaligned amplification indirect args size")) {
            return false;
        }

        p.AmplificationShaderIndirectArgsBufferSize = D3D12XBOX_DEFAULT_SIZE_BYTES;
        p.AmplificationShaderPayloadBufferSize = D3D12XBOX_DEFAULT_SIZE_BYTES - 1u;
        if (!expectInvalidParams(p, "out-of-range amplification payload size")) {
            return false;
        }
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
    createParams.DisableGeometryShaderAllocations = TRUE;
    createParams.CreateDeviceFlags = D3D12XBOX_CREATE_DEVICE_FLAG_ENABLE_AUTO_HDR;
    createParams.AutoHDRPaperWhiteLevelNits = 200u;

    // DEMO-DEVICE-01 regression: GDKX D3D12XBOX_DEFAULT_SIZE_BYTES (UINT(-1))
    // sentinels must normalize to documented defaults and succeed on both the
    // compat proxy and Scarlett ID3D12Device11 creation paths, even with dirty
    // struct padding bytes and a non-zero pOffchipTessellationBuffer VA.
    {
        D3D12XBOX_CREATE_DEVICE_PARAMETERS defaultParams{};
        std::memset(&defaultParams, 0xCC, sizeof(defaultParams));
        defaultParams.Version = D3D12XBOX_SCARLETT_CREATE_VERSION;
        defaultParams.ProcessDebugFlags = D3D12XBOX_PROCESS_DEBUG_FLAG_NONE;
        defaultParams.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
        defaultParams.pOffchipTessellationBuffer = 0x0000000180000000ull;
        defaultParams.GraphicsScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
        defaultParams.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_SIZE_BYTES;
        defaultParams.DisableGeometryShaderAllocations = FALSE;
        defaultParams.DisableTessellationShaderAllocations = FALSE;
        defaultParams.DisableDXR = FALSE;
        defaultParams.DisableAutomaticDPBBBreakBatchEvents = FALSE;
        defaultParams.pDXRStackBuffer = 0ull;
        defaultParams.DXRStackBufferOverrideSizeBytes = 0u;
        defaultParams.CreateDeviceFlags = D3D12XBOX_CREATE_DEVICE_FLAG_NONE;
        defaultParams.AutoHDRPaperWhiteLevelNits = 0u;
        defaultParams.DisableAutomaticCommandSegmentChaining = FALSE;
        defaultParams.AmplificationShaderIndirectArgsBufferSize = D3D12XBOX_DEFAULT_SIZE_BYTES;
        defaultParams.AmplificationShaderPayloadBufferSize = D3D12XBOX_DEFAULT_SIZE_BYTES;

        ID3D12XboxDeviceCompat* defaultProxy = nullptr;
        hr = api.createDevice(nullptr, &defaultParams, IID_ID3D12XboxDeviceCompat,
                              reinterpret_cast<void**>(&defaultProxy));
        if (FAILED(hr) || !defaultProxy) {
            std::fprintf(stderr, "FAIL: DEMO-DEVICE-01 default-size compat creation failed (0x%08lX)\n", hr);
            return false;
        }
        D3D12XBOX_CREATE_DEVICE_PARAMETERS normalizedDefaults{};
        if (FAILED(defaultProxy->GetCreateParameters(&normalizedDefaults)) ||
            normalizedDefaults.Version != D3D12XBOX_SCARLETT_CREATE_VERSION ||
            normalizedDefaults.GraphicsCommandQueueRingSizeBytes != D3D12XBOX_DEFAULT_COMMAND_QUEUE_RING_BYTES ||
            normalizedDefaults.pOffchipTessellationBuffer != defaultParams.pOffchipTessellationBuffer ||
            normalizedDefaults.GraphicsScratchMemorySizeBytes != D3D12XBOX_DEFAULT_GRAPHICS_SCRATCH_MEMORY_BYTES ||
            normalizedDefaults.ComputeScratchMemorySizeBytes != D3D12XBOX_DEFAULT_COMPUTE_SCRATCH_MEMORY_BYTES ||
            normalizedDefaults.AmplificationShaderIndirectArgsBufferSize != D3D12XBOX_DEFAULT_AMPLIFICATION_INDIRECT_ARGS_BYTES ||
            normalizedDefaults.AmplificationShaderPayloadBufferSize != D3D12XBOX_DEFAULT_AMPLIFICATION_PAYLOAD_BYTES) {
            std::fputs("FAIL: DEMO-DEVICE-01 normalized default device parameters mismatch\n", stderr);
            defaultProxy->Release();
            return false;
        }
        if (defaultProxy->Release() != 0u) {
            std::fputs("FAIL: DEMO-DEVICE-01 compat proxy leaked\n", stderr);
            return false;
        }

        void* scarlettDefaultDevice = nullptr;
        hr = api.createDevice(nullptr, &defaultParams, __uuidof(ID3D12Device11), &scarlettDefaultDevice);
        if (FAILED(hr) || !scarlettDefaultDevice) {
            std::fprintf(stderr, "FAIL: DEMO-DEVICE-01 Scarlett device creation with D3D12XBOX_DEFAULT_SIZE_BYTES failed (0x%08lX)\n", hr);
            return false;
        }
        using ReleaseFn = ULONG (STDMETHODCALLTYPE*)(void*);
        const FARPROC* vtable = *static_cast<const FARPROC* const*>(scarlettDefaultDevice);
        const auto release = std::bit_cast<ReleaseFn>(vtable[2]);
        if (release(scarlettDefaultDevice) != 0u) {
            std::fputs("FAIL: DEMO-DEVICE-01 Scarlett default device leaked\n", stderr);
            return false;
        }
        std::puts("PASS: DEMO-DEVICE-01 D3D12XBOX_DEFAULT_SIZE_BYTES normalized and created compat + Scarlett devices cleanly");
    }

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

    const ULONG devRem = rawDevice->Release();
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
        recordedCreate.ComputeScratchMemorySizeBytes != createParams.ComputeScratchMemorySizeBytes ||
        recordedCreate.DisableGeometryShaderAllocations != TRUE ||
        recordedCreate.CreateDeviceFlags != D3D12XBOX_CREATE_DEVICE_FLAG_ENABLE_AUTO_HDR ||
        recordedCreate.AutoHDRPaperWhiteLevelNits != 200u) {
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

bool TestScarlettStandardCommandLists(const LoadedExports& api, ID3D12Device* device,
                                      ID3D12Device* desktop, ID3D12InfoQueue* infoQueue)
{
    const auto check = [](HRESULT hr, const char* operation) {
        if (FAILED(hr)) {
            std::fprintf(stderr, "FAIL: DEMO-LIST-01 %s returned 0x%08lX\n", operation, hr);
        }
        return SUCCEEDED(hr);
    };
    if (!check(infoQueue->PushEmptyStorageFilter(), "capture unfiltered Debug Layer messages")) {
        return false;
    }
    struct RestoreDebugFilter {
        ID3D12InfoQueue* queue;
        ~RestoreDebugFilter() { queue->PopStorageFilter(); }
    } restoreDebugFilter{infoQueue};

    const auto* vtable = *reinterpret_cast<const FARPROC* const*>(device);
    using CreateListX = HRESULT (STDMETHODCALLTYPE*)(ID3D12Device*, const ScarlettCommandListDesc*,
        ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    using CreateComputeX = HRESULT (STDMETHODCALLTYPE*)(ID3D12Device*,
        const D3D12_COMPUTE_PIPELINE_STATE_DESC*, UINT, const void*, REFIID, void**);
    const auto createListX = std::bit_cast<CreateListX>(vtable[0x248 / sizeof(FARPROC)]);
    const auto createComputeX = std::bit_cast<CreateComputeX>(vtable[0x1F0 / sizeof(FARPROC)]);

    D3D12_ROOT_PARAMETER constant{};
    constant.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    constant.Constants.Num32BitValues = 1;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    rootDesc.Desc_1_0.NumParameters = 1;
    rootDesc.Desc_1_0.pParameters = &constant;
    ComPtr<ID3DBlob> rootBlob;
    ComPtr<ID3D12RootSignature> root;
    if (!check(api.serialize(&rootDesc, rootBlob.GetAddressOf(), nullptr), "serialize compute root") ||
        !check(device->CreateRootSignature(0, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(),
                                          IID_PPV_ARGS(root.GetAddressOf())), "create compute root")) {
        return false;
    }

    // A dispatch after Reset requires the actual initial PSO to be bound.
    ComPtr<ID3D12PipelineState> pso, unregisteredPso;
    bool psoCreated = false;
    {
        constexpr char source[] = "[numthreads(1,1,1)] void cs() {}";
        std::vector<uint8_t> csBytes;
        if (pc_compat::test_fixtures::CompileHlslShaderDxbc(
                std::string_view(source, sizeof(source) - 1u), "cs", "cs_5_0", 0u, csBytes)) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
            psoDesc.pRootSignature = root.Get();
            psoDesc.CS = {csBytes.data(), csBytes.size()};
            psoCreated = check(createComputeX(device, &psoDesc, 0, nullptr,
                                             IID_PPV_ARGS(pso.GetAddressOf())), "create Scarlett compute PSO") &&
                check(desktop->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(unregisteredPso.GetAddressOf())),
                      "create native PSO without a title binding");
        } else {
            std::fputs("FAIL: DEMO-LIST-01 system shader compiler failed\n", stderr);
        }
    }
    if (!psoCreated) {
        return false;
    }

    const auto makeBuffer = [&](D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state,
                                ComPtr<ID3D12Resource>& resource) {
        D3D12_HEAP_PROPERTIES props{};
        props.Type = heap;
        props.CreationNodeMask = props.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = sizeof(UINT64);
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1u;
        desc.SampleDesc.Count = 1u;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return check(desktop->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state,
                                                       nullptr, IID_PPV_ARGS(resource.GetAddressOf())),
                     "create transfer buffer");
    };
    ComPtr<ID3D12Resource> upload, readback;
    if (!makeBuffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upload) ||
        !makeBuffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readback)) {
        return false;
    }

    enum class CreateEntry { StandardSdk, DeviceSlot, Extended };
    const auto exercise = [&](D3D12_COMMAND_LIST_TYPE type, CreateEntry entry) {
        const bool bundle = type == D3D12_COMMAND_LIST_TYPE_BUNDLE;
        const bool usesComputePso = type == D3D12_COMMAND_LIST_TYPE_DIRECT ||
                                   type == D3D12_COMMAND_LIST_TYPE_COMPUTE;
        const auto create = [&](D3D12_COMMAND_LIST_TYPE listType, ID3D12CommandAllocator* allocator,
                                ID3D12PipelineState* initial, ComPtr<ID3D12GraphicsCommandList>& list) {
            if (entry == CreateEntry::DeviceSlot) {
                return device->CreateCommandList(0, listType, allocator, initial,
                                                 IID_PPV_ARGS(list.GetAddressOf()));
            }
            // GDKX 261000's standard inline calls CreateCommandListX with flags and batch size zero.
            const ScarlettCommandListDesc desc{listType, entry == CreateEntry::Extended ? 6u : 0u, 0u, 0u};
            return createListX(device, &desc, allocator, initial, IID_PPV_ARGS(list.GetAddressOf()));
        };
        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        queueDesc.Type = bundle ? D3D12_COMMAND_LIST_TYPE_DIRECT : type;
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<ID3D12CommandAllocator> allocator, parentAllocator, nativeBundleAllocator;
        ComPtr<ID3D12GraphicsCommandList> list, parent, nativeBundle;
        ComPtr<ID3D12Fence> fence;
        if (!check(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.GetAddressOf())), "create queue") ||
            !check(device->CreateCommandAllocator(type, IID_PPV_ARGS(allocator.GetAddressOf())), "create allocator") ||
            !check(desktop->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())), "create fence") ||
            !check(create(type, allocator.Get(), nullptr, list), "create list") ||
            !check(list->Close(), "close newly created list")) {
            return false;
        }
        if (list->GetType() != type) {
            std::fputs("FAIL: DEMO-LIST-01 incorrect list type\n", stderr);
            return false;
        }
        if (bundle &&
            (!check(device->CreateCommandAllocator(queueDesc.Type, IID_PPV_ARGS(parentAllocator.GetAddressOf())),
                    "create parent allocator") ||
             !check(create(queueDesc.Type, parentAllocator.Get(), nullptr, parent), "create parent list") ||
             !check(parent->Close(), "close newly created parent list"))) {
            return false;
        }
        if (bundle && entry == CreateEntry::StandardSdk) {
            if (!check(desktop->CreateCommandAllocator(type, IID_PPV_ARGS(nativeBundleAllocator.GetAddressOf())),
                       "create native bundle allocator") ||
                !check(desktop->CreateCommandList(0u, type, nativeBundleAllocator.Get(), nullptr,
                                                 IID_PPV_ARGS(nativeBundle.GetAddressOf())),
                       "create native bundle")) {
                return false;
            }
            nativeBundle->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            if (!check(nativeBundle->Close(), "close native bundle")) {
                return false;
            }
        }
        // Signal is at 0x80 on GDKX after the two GPU marker entries.
        using Signal = HRESULT (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
        const auto* queueVtable = *reinterpret_cast<const FARPROC* const*>(queue.Get());
        const auto signal = std::bit_cast<Signal>(queueVtable[0x80 / sizeof(FARPROC)]);
        // Xbox places the query methods before root binding, unlike the desktop SDK.
        const auto* listVtable = *reinterpret_cast<const FARPROC* const*>(list.Get());
        using SetRoot = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*);
        using SetConstant = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
        const auto setRoot = std::bit_cast<SetRoot>(listVtable[0x108 / sizeof(FARPROC)]);
        const auto setConstant = std::bit_cast<SetConstant>(listVtable[0x128 / sizeof(FARPROC)]);

        const D3D12_RANGE bytes{0u, sizeof(UINT64)};
        const D3D12_RANGE none{};
        for (UINT64 pass = 1; pass <= 2; ++pass) {
            ID3D12PipelineState* const initial = pass == 2 && usesComputePso ? pso.Get() : nullptr;
            if (!check(allocator->Reset(), "reset allocator") ||
                !check(list->Reset(allocator.Get(), initial), initial ? "reset with PSO" : "reset without PSO")) {
                return false;
            }
            if (initial) {
                setRoot(list.Get(), root.Get());
                setConstant(list.Get(), 0, 1, 0);
                list->Dispatch(1, 1, 1);
            }
            ID3D12GraphicsCommandList* toSubmit = list.Get();
            if (bundle) {
                list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                if (!check(list->Close(), "close recorded bundle") ||
                    !check(parentAllocator->Reset(), "reset parent allocator") ||
                    !check(parent->Reset(parentAllocator.Get(), nullptr), "reset parent list")) {
                    return false;
                }
                parent->ExecuteBundle(list.Get());
                if (nativeBundle) {
                    parent->ExecuteBundle(nativeBundle.Get());
                }
                toSubmit = parent.Get();
            }

            const UINT64 pattern = 0x123456789ABCDEF0ull + static_cast<UINT64>(type) * 8u +
                                   static_cast<UINT64>(entry) * 2u + pass;
            void* mapped = nullptr;
            if (!check(upload->Map(0, &none, &mapped), "map upload")) {
                return false;
            }
            std::memcpy(mapped, &pattern, sizeof(pattern));
            upload->Unmap(0, &bytes);
            toSubmit->CopyBufferRegion(readback.Get(), 0, upload.Get(), 0, sizeof(pattern));
            if (!check(toSubmit->Close(), "close recorded list")) {
                return false;
            }
            ID3D12CommandList* submitted[]{toSubmit};
            queue->ExecuteCommandLists(1, submitted);
            const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!event) {
                return false;
            }
            const bool signaled = check(signal(queue.Get(), fence.Get(), pass), "signal queue fence") &&
                check(fence->SetEventOnCompletion(pass, event), "register queue fence event") &&
                WaitForSingleObject(event, 10000) == WAIT_OBJECT_0 && fence->GetCompletedValue() == pass;
            CloseHandle(event);
            if (!signaled || !check(desktop->GetDeviceRemovedReason(), "check device after submission") ||
                !check(readback->Map(0, &bytes, &mapped), "map readback")) {
                std::fputs("FAIL: DEMO-LIST-01 queue submission did not complete successfully\n", stderr);
                return false;
            }
            UINT64 actual = 0;
            std::memcpy(&actual, mapped, sizeof(actual));
            readback->Unmap(0, &none);
            if (actual != pattern) {
                std::fputs("FAIL: DEMO-LIST-01 incorrect command list readback\n", stderr);
                return false;
            }
        }
        return true;
    };

    const auto checkMessages = [&] {
        const UINT64 count = infoQueue->GetNumStoredMessages();
        for (UINT64 index = 0; index < count; ++index) {
            SIZE_T size = 0;
            if (!check(infoQueue->GetMessage(index, nullptr, &size), "size Debug Layer message")) {
                return false;
            }
            std::vector<uint8_t> bytes(size);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
            if (!check(infoQueue->GetMessage(index, message, &size), "read Debug Layer message")) {
                return false;
            }
            if (message->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
                message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
                std::fprintf(stderr, "FAIL: DEMO-LIST-01 Debug Layer id=%d: %s\n",
                             static_cast<int>(message->ID), message->pDescription);
                return false;
            }
        }
        infoQueue->ClearStoredMessages();
        return true;
    };
    for (const auto entry : {CreateEntry::StandardSdk, CreateEntry::DeviceSlot, CreateEntry::Extended}) {
        for (const auto type : {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE,
                               D3D12_COMMAND_LIST_TYPE_COPY, D3D12_COMMAND_LIST_TYPE_BUNDLE}) {
            if (entry == CreateEntry::Extended &&
                (type == D3D12_COMMAND_LIST_TYPE_COPY || type == D3D12_COMMAND_LIST_TYPE_BUNDLE)) {
                continue; // Kickoff and chaining flags are supported on Direct and Compute.
            }
            const bool recorded = exercise(type, entry);
            if (!checkMessages() || !recorded) {
                std::fprintf(stderr, "FAIL: DEMO-LIST-01 creation entry=%u list type=%u\n",
                             static_cast<UINT>(entry), static_cast<UINT>(type));
                return false;
            }
        }
    }
    const auto expect = [](HRESULT actual, HRESULT wanted, const char* operation) {
        if (actual != wanted) {
            std::fprintf(stderr, "FAIL: %s returned 0x%08lX, expected 0x%08lX\n",
                         operation, static_cast<DWORD>(actual), static_cast<DWORD>(wanted));
            return false;
        }
        return true;
    };
    constexpr HRESULT unavailable = DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    for (const auto type : {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE}) {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        const ScarlettCommandListDesc desc{type, 0u, 0u, 0u};
        const auto create = [&](ID3D12PipelineState* initial) {
            return createListX(device, &desc, allocator.Get(), initial, IID_PPV_ARGS(list.ReleaseAndGetAddressOf()));
        };
        if (!check(device->CreateCommandAllocator(type, IID_PPV_ARGS(allocator.GetAddressOf())),
                   "create initial-state allocator") ||
            !expect(create(unregisteredPso.Get()), unavailable, "reject unregistered initial PSO") || list ||
            !check(create(pso.Get()), "create list with registered initial PSO") ||
            !check(list->Close(), "close list with registered initial PSO") ||
            !expect(list->Reset(allocator.Get(), unregisteredPso.Get()), unavailable,
                    "reject Reset with unregistered initial PSO") ||
            !check(list->Reset(allocator.Get(), pso.Get()), "retry Reset on closed list with registered PSO")) {
            return false;
        }
        list->ClearState(pso.Get());
        if (!check(list->Close(), "ClearState with registered PSO") ||
            !check(list->Reset(allocator.Get(), nullptr), "reset for invalid PSO bind")) {
            return false;
        }
        list->SetPipelineState(unregisteredPso.Get());
        if (!expect(list->Close(), unavailable, "lock unregistered PSO bind failure into Close") ||
            !check(list->Reset(allocator.Get(), nullptr), "reset for invalid ClearState PSO")) {
            return false;
        }
        list->ClearState(unregisteredPso.Get());
        if (!expect(list->Close(), unavailable, "lock ClearState PSO failure into Close") ||
            !checkMessages()) {
            return false;
        }
    }

    for (const auto type : {D3D12_COMMAND_LIST_TYPE_COPY, D3D12_COMMAND_LIST_TYPE_BUNDLE}) {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        const ScarlettCommandListDesc desc{type, 0u, 0u, 0u};
        if (!check(device->CreateCommandAllocator(type, IID_PPV_ARGS(allocator.GetAddressOf())),
                   "create ClearState rejection allocator") ||
            !check(createListX(device, &desc, allocator.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())),
                   "create ClearState rejection list")) {
            return false;
        }
        list->ClearState(nullptr);
        if (!expect(list->Close(), DXGI_ERROR_INVALID_CALL, "reject ClearState on COPY or BUNDLE") ||
            !checkMessages()) {
            return false;
        }
    }

    ComPtr<ID3D12CommandAllocator> allocator, nativeAllocator;
    ComPtr<ID3D12GraphicsCommandList> list, nativeDirect;
    ComPtr<ID3D12DescriptorHeap> visibleHeap, cpuHeap;
    const ScarlettCommandListDesc direct{D3D12_COMMAND_LIST_TYPE_DIRECT, 0u, 0u, 0u};
    const D3D12_DESCRIPTOR_HEAP_DESC visibleDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    const D3D12_DESCRIPTOR_HEAP_DESC cpuDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 8u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    if (!check(device->CreateCommandAllocator(direct.type, IID_PPV_ARGS(allocator.GetAddressOf())),
               "create descriptor binding allocator") ||
        !check(createListX(device, &direct, allocator.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())),
               "create descriptor binding list") ||
        !check(device->CreateDescriptorHeap(&visibleDesc, IID_PPV_ARGS(visibleHeap.GetAddressOf())),
               "create shader-visible views") ||
        !check(device->CreateDescriptorHeap(&cpuDesc, IID_PPV_ARGS(cpuHeap.GetAddressOf())),
               "create CPU-only samplers") ||
        !check(desktop->CreateCommandAllocator(direct.type, IID_PPV_ARGS(nativeAllocator.GetAddressOf())),
               "create native DIRECT allocator") ||
        !check(desktop->CreateCommandList(0u, direct.type, nativeAllocator.Get(), nullptr,
                                         IID_PPV_ARGS(nativeDirect.GetAddressOf())), "create non-bundle native list") ||
        !check(nativeDirect->Close(), "close non-bundle native list")) {
        return false;
    }
    using BindHeaps = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
    const auto* listVtable = *reinterpret_cast<const FARPROC* const*>(list.Get());
    const auto bind = std::bit_cast<BindHeaps>(listVtable[0x100 / sizeof(FARPROC)]);
    ID3D12DescriptorHeap* const heaps[]{visibleHeap.Get(), cpuHeap.Get()};
    bind(list.Get(), 1u, heaps);
    if (!check(list->Close(), "bind shader-visible heap") ||
        !check(list->Reset(allocator.Get(), nullptr), "reset for invalid heap binding")) {
        return false;
    }
    bind(list.Get(), 2u, heaps);
    if (!expect(list->Close(), E_INVALIDARG, "reject mixed visible and CPU-only heap set") ||
        !check(list->Reset(allocator.Get(), nullptr), "reset for invalid ExecuteBundle")) {
        return false;
    }
    list->ExecuteBundle(nativeDirect.Get());
    if (!expect(list->Close(), DXGI_ERROR_INVALID_CALL, "reject a raw DIRECT list passed as a bundle") ||
        !checkMessages()) {
        return false;
    }

    // API-06: a bundle submitted directly to a queue is rejected (queue
    // dependency failure) instead of executing.
    {
        ComPtr<ID3D12CommandAllocator> bundleAllocator;
        ComPtr<ID3D12GraphicsCommandList> bundle;
        ComPtr<ID3D12CommandQueue> bundleQueue;
        ComPtr<ID3D12Fence> bundleFence;
        D3D12_COMMAND_QUEUE_DESC bundleQueueDesc{};
        bundleQueueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        const ScarlettCommandListDesc bundleDesc{D3D12_COMMAND_LIST_TYPE_BUNDLE, 0u, 0u, 0u};
        if (!check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE,
                                                  IID_PPV_ARGS(bundleAllocator.GetAddressOf())),
                   "create bundle allocator for queue submission") ||
            !check(createListX(device, &bundleDesc, bundleAllocator.Get(), nullptr,
                               IID_PPV_ARGS(bundle.GetAddressOf())),
                   "create bundle for queue submission") ||
            !check(device->CreateCommandQueue(&bundleQueueDesc,
                                               IID_PPV_ARGS(bundleQueue.GetAddressOf())),
                   "create queue for bundle submission") ||
            !check(desktop->CreateFence(0u, D3D12_FENCE_FLAG_NONE,
                                         IID_PPV_ARGS(bundleFence.GetAddressOf())),
                   "create bundle submission fence")) {
            return false;
        }
        bundle->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        if (!check(bundle->Close(), "close bundle for queue submission")) {
            return false;
        }
        ID3D12CommandList* bundleSubmitted[]{bundle.Get()};
        bundleQueue->ExecuteCommandLists(1u, bundleSubmitted);
        using BundleSignal = HRESULT (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
        const auto* bundleQueueVtable = *reinterpret_cast<const FARPROC* const*>(bundleQueue.Get());
        const auto bundleSignal = std::bit_cast<BundleSignal>(bundleQueueVtable[0x80 / sizeof(FARPROC)]);
        const HRESULT signalHr = bundleSignal(bundleQueue.Get(), bundleFence.Get(), 1u);
        const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!check(event != nullptr, "create bundle fence event")) {
            return false;
        }
        const bool registered = check(SUCCEEDED(bundleFence->SetEventOnCompletion(1u, event)),
                                      "register bundle fence event");
        const DWORD waited = registered ? WaitForSingleObject(event, 250u) : WAIT_FAILED;
        CloseHandle(event);
        const bool rejected = FAILED(signalHr) && registered && waited != WAIT_OBJECT_0 &&
            bundleFence->GetCompletedValue() == 0u;
        if (!check(rejected ? S_OK : E_FAIL, "reject bundle submitted directly to a queue")) {
            return false;
        }
    }

    std::puts("PASS: DEMO-LIST-01 command list validation, Reset, native bundle interop, GPU readback, and zero Debug Layer errors");
    return true;
}

constexpr char kBarrierRegistrationPrefix[] = "BoxPCXS barrier-origin registration oracle:";

void CALLBACK CountBarrierRegistrationMessage(
    D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY, D3D12_MESSAGE_ID id,
    LPCSTR description, void* context)
{
    if (id == D3D12_MESSAGE_ID_STRING_FROM_APPLICATION && description &&
        std::strncmp(description, kBarrierRegistrationPrefix, sizeof(kBarrierRegistrationPrefix) - 1u) == 0) {
        ++*static_cast<UINT*>(context);
    }
}

bool TestBarrierOriginCallbackRegistration(const LoadedExports& api)
{
    using namespace pc_compat::test_fixtures;
    const auto check = [](bool ok, const char* label) {
        if (!ok) std::fprintf(stderr, "FAIL: barrier-origin registration: %s\n", label);
        return ok;
    };
    const HMODULE desktop = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!check(desktop != nullptr, "load System32 d3d12.dll")) return false;
    const auto releaseDesktop = MakeScopeExit([&] { FreeLibrary(desktop); });
    const auto getDebug = std::bit_cast<decltype(&D3D12GetDebugInterface)>(
        GetProcAddress(desktop, "D3D12GetDebugInterface"));
    ComPtr<ID3D12Debug> debug;
    if (!check(getDebug && SUCCEEDED(getDebug(IID_PPV_ARGS(debug.GetAddressOf()))) && debug,
               "acquire D3D12 debug layer")) return false;
    debug->EnableDebugLayer();
    ComPtr<IDXGIAdapter1> warp;
    if (!check(AcquireSystemWarpAdapter(warp), "enumerate WARP adapter")) return false;

    wchar_t tempDir[MAX_PATH]{};
    wchar_t tempFile[MAX_PATH]{};
    const DWORD pathLength = GetTempPathW(ARRAYSIZE(tempDir), tempDir);
    if (!check(pathLength != 0 && pathLength < ARRAYSIZE(tempDir) &&
               GetTempFileNameW(tempDir, L"bpx", 0, tempFile) != 0,
               "allocate telemetry test path")) return false;
    const std::wstring traceFile = std::wstring(tempFile) + L".barriers.txt";
    const auto deleteFiles = MakeScopeExit([&] {
        DeleteFileW(traceFile.c_str());
        DeleteFileW(tempFile);
    });
    const ScopedEnvVar traceOutput(L"PC_COMPAT_TELEMETRY_FILE", tempFile);
    const ScopedEnvVar traceEnabled(L"PC_COMPAT_D3D12_TRACE_BARRIER_ORIGIN", L"1");
    const ScopedEnvVar avoidReenableDebug(L"PC_COMPAT_D3D12_DEBUG", L"0");
    const auto traceCount = [&](const char* message) {
        std::ifstream trace{std::filesystem::path(traceFile)};
        UINT count = 0;
        for (std::string line; std::getline(trace, line);) {
            if (line == message) ++count;
        }
        return count;
    };
    const auto createNative = [&](ComPtr<ID3D12Device>& device) {
        return SUCCEEDED(api.createDevice(warp.Get(), nullptr, IID_PPV_ARGS(device.GetAddressOf()))) && device;
    };
    ComPtr<ID3D12Device> native;
    ComPtr<ID3D12InfoQueue1> queue;
    if (!check(createNative(native) && SUCCEEDED(native.As(&queue)) && queue,
               "create raw WARP device and query its InfoQueue1")) return false;
    if (!check(SUCCEEDED(queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, FALSE)),
               "allow controlled error messages")) return false;
    UINT externalSamples = 0;
    const auto checkMessage = [&](const char* message, UINT expectedExternal) {
        const HRESULT hr = queue->AddApplicationMessage(D3D12_MESSAGE_SEVERITY_ERROR, message);
        const UINT originSamples = traceCount(message);
        if (SUCCEEDED(hr) && originSamples == 1u && externalSamples == expectedExternal) return true;
        std::fprintf(stderr, "FAIL: %s (message hr=0x%08lX, origin samples=%u expected=1, "
                             "independent samples=%u expected=%u)\n",
                     message, static_cast<unsigned long>(hr), originSamples, externalSamples, expectedExternal);
        return false;
    };
    DWORD externalCookie = 0;
    if (!check(SUCCEEDED(queue->RegisterMessageCallback(
            &CountBarrierRegistrationMessage, D3D12_MESSAGE_CALLBACK_FLAG_NONE,
            &externalSamples, &externalCookie)), "register independent callback")) return false;
    auto unregisterExternal = MakeScopeExit([&] {
        (void)queue->UnregisterMessageCallback(externalCookie);
    });
    {
        ComPtr<ID3D12Device> secondNative;
        if (!check(createNative(secondNative), "repeat native creation")) return false;
        D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
        params.Version = D3D12XBOX_SCARLETT_CREATE_VERSION;
        params.GraphicsCommandQueueRingSizeBytes = 1024u * 1024u;
        ComPtr<IUnknown> wrapper;
        if (!check(SUCCEEDED(api.createDevice(warp.Get(), &params, __uuidof(ID3D12Device11),
                   reinterpret_cast<void**>(wrapper.GetAddressOf()))) && wrapper,
                   "create Scarlett wrapper on the same adapter")) return false;
        ComPtr<ID3D12Device> unwrapped;
        ComPtr<IUnknown> firstId, secondId, wrapperId;
        if (!check(SUCCEEDED(wrapper->QueryInterface(pc_compat::kScarlettNativeDeviceUnwrapIid,
                       reinterpret_cast<void**>(unwrapped.GetAddressOf()))) && unwrapped &&
                   SUCCEEDED(native.As(&firstId)) && SUCCEEDED(secondNative.As(&secondId)) &&
                   SUCCEEDED(unwrapped.As(&wrapperId)) && firstId.Get() == secondId.Get() &&
                   firstId.Get() == wrapperId.Get(), "all three creations share the native COM identity")) return false;
        constexpr char message[] = "BoxPCXS barrier-origin registration oracle: shared";
        if (!checkMessage(message, 1u)) return false;
    }
    constexpr char afterWrapper[] = "BoxPCXS barrier-origin registration oracle: raw survives wrapper";
    if (!checkMessage(afterWrapper, 2u)) return false;
    if (!check(SUCCEEDED(queue->UnregisterMessageCallback(externalCookie)),
               "independent callback cookie still belongs to its registrant")) return false;
    unregisterExternal.Dismiss();
    queue.Reset();
    if (!check(native.Detach()->Release() == 0u, "callback registration did not retain the native device")) return false;

    constexpr char newDevice[] = "BoxPCXS barrier-origin registration oracle: recreated device";
    if (!check(createNative(native) && SUCCEEDED(native.As(&queue)) && queue &&
               SUCCEEDED(queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, FALSE)),
               "create a new debug device on the same adapter") ||
        !checkMessage(newDevice, 2u)) return false;
    queue.Reset();
    if (!check(native.Detach()->Release() == 0u, "recreated native device releases cleanly")) return false;
    std::puts("PASS: barrier-origin callback follows native device lifetime and preserves unrelated callbacks");
    return true;
}

bool TestScarlettDebugLayer(const LoadedExports& api, bool testStandardLists)
{
    wchar_t sysDir[MAX_PATH]{};
    const UINT sysLen = GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir));
    constexpr wchar_t kD3d12Suffix[] = L"\\d3d12.dll";
    if (sysLen == 0u || sysLen > ARRAYSIZE(sysDir) - ARRAYSIZE(kD3d12Suffix)) {
        std::fputs("FAIL: GetSystemDirectoryW failed for debug layer load\n", stderr);
        return false;
    }
    std::wmemcpy(sysDir + sysLen, kD3d12Suffix, ARRAYSIZE(kD3d12Suffix));
    HMODULE d3d12Mod = LoadLibraryExW(sysDir, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!d3d12Mod) {
        std::fputs("FAIL: could not load System32 d3d12.dll for debug layer\n", stderr);
        return false;
    }
    using PFN_GET_DEBUG = HRESULT (WINAPI*)(REFIID, void**);
    const auto getDebug = std::bit_cast<PFN_GET_DEBUG>(GetProcAddress(d3d12Mod, "D3D12GetDebugInterface"));
    ComPtr<ID3D12Debug> debugController;
    if (!getDebug || FAILED(getDebug(IID_PPV_ARGS(debugController.GetAddressOf()))) || !debugController) {
        FreeLibrary(d3d12Mod);
        std::fputs("FAIL: D3D12GetDebugInterface unavailable for #538 regression test\n", stderr);
        return false;
    }
    debugController->EnableDebugLayer();

    ComPtr<IDXGIAdapter1> warpAdapter;
    if (!AcquireSystemWarpAdapter(warpAdapter)) {
        FreeLibrary(d3d12Mod);
        std::fputs("FAIL: AcquireSystemWarpAdapter failed for #538 regression test\n", stderr);
        return false;
    }

    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = D3D12XBOX_SCARLETT_CREATE_VERSION;
    params.ProcessDebugFlags = D3D12XBOX_PROCESS_DEBUG_FLAG_DEBUG;
    params.GraphicsCommandQueueRingSizeBytes = 1024u * 1024u;
    void* rawScarlettDev = nullptr;
    HRESULT hr = api.createDevice(warpAdapter.Get(), &params, __uuidof(ID3D12Device11), &rawScarlettDev);
    if (FAILED(hr) || !rawScarlettDev) {
        FreeLibrary(d3d12Mod);
        std::fprintf(stderr, "FAIL: Scarlett WARP debug device creation failed (0x%08lX)\n", hr);
        return false;
    }

    using ReleaseFn = ULONG (STDMETHODCALLTYPE*)(void*);
    using CreateQueueFn = HRESULT (STDMETHODCALLTYPE*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
    using CreateAllocFn = HRESULT (STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
    using CreateCommittedFn = HRESULT (STDMETHODCALLTYPE*)(
        void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    using CreateListXFn = HRESULT (STDMETHODCALLTYPE*)(
        void*, const ScarlettCommandListDesc*, ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    using CreateCommittedXFn = HRESULT (STDMETHODCALLTYPE*)(
        void*, const D3D12_HEAP_PROPERTIES*, UINT, const D3D12_RESOURCE_DESC1*,
        UINT, const D3D12_CLEAR_VALUE*, const void*, UINT, const void*, REFIID, void**);
    using CreatePlacedXFn = HRESULT (STDMETHODCALLTYPE*)(
        void*, D3D12_GPU_VIRTUAL_ADDRESS, const D3D12_RESOURCE_DESC*,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    using CreatePlacedX1Fn = HRESULT (STDMETHODCALLTYPE*)(
        void*, D3D12_GPU_VIRTUAL_ADDRESS, const D3D12_RESOURCE_DESC1*,
        D3D12_BARRIER_LAYOUT, const D3D12_CLEAR_VALUE*, REFIID, void**);
    using CloseFn = HRESULT (STDMETHODCALLTYPE*)(void*);
    using CopyTexFn = void (STDMETHODCALLTYPE*)(
        void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
        const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
    using CopyTexFlagsFn = void (STDMETHODCALLTYPE*)(
        void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
        const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*, UINT);
    using CopyResFn = void (STDMETHODCALLTYPE*)(void*, ID3D12Resource*, ID3D12Resource*);
    using CopyResFlagsFn = void (STDMETHODCALLTYPE*)(void*, ID3D12Resource*, ID3D12Resource*, UINT);
    using BarrierFn = void (STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
    using ExecListsFn = void (STDMETHODCALLTYPE*)(void*, UINT, ID3D12CommandList* const*);
    using SignalFn = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64);

    const FARPROC* devVt = *static_cast<const FARPROC* const*>(rawScarlettDev);
    const auto devRelease = std::bit_cast<ReleaseFn>(devVt[2]);
    const auto createQueue = std::bit_cast<CreateQueueFn>(devVt[0x40 / sizeof(FARPROC)]);
    const auto createAlloc = std::bit_cast<CreateAllocFn>(devVt[0x48 / sizeof(FARPROC)]);
    const auto createCommitted = std::bit_cast<CreateCommittedFn>(devVt[0xD8 / sizeof(FARPROC)]);
    const auto createPlacedX = std::bit_cast<CreatePlacedXFn>(devVt[0x160 / sizeof(FARPROC)]);
    const auto createListX = std::bit_cast<CreateListXFn>(devVt[0x248 / sizeof(FARPROC)]);
    const auto createCommittedX = std::bit_cast<CreateCommittedXFn>(devVt[0x3F8 / sizeof(FARPROC)]);
    const auto createPlacedX1 = std::bit_cast<CreatePlacedX1Fn>(devVt[0x428 / sizeof(FARPROC)]);

    bool passed = false;
    do {
        ComPtr<ID3D12CommandAllocator> alloc1;
        ComPtr<ID3D12CommandAllocator> alloc2;
        ComPtr<ID3D12CommandAllocator> alloc3;
        if (FAILED(createAlloc(rawScarlettDev, D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc1.GetAddressOf()))) ||
            FAILED(createAlloc(rawScarlettDev, D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc2.GetAddressOf()))) ||
            FAILED(createAlloc(rawScarlettDev, D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc3.GetAddressOf())))) {
            std::fputs("FAIL: CreateCommandAllocator failed in #538 test\n", stderr);
            break;
        }

        ComPtr<ID3D12Device> desktopDev;
        ComPtr<ID3D12InfoQueue> infoQueue;
        if (FAILED(alloc1->GetDevice(pc_compat::kScarlettNativeDeviceUnwrapIid,
                reinterpret_cast<void**>(desktopDev.GetAddressOf()))) || !desktopDev ||
            FAILED(desktopDev.As(&infoQueue)) || !infoQueue) {
            std::fputs("FAIL: could not acquire ID3D12InfoQueue on WARP debug device\n", stderr);
            break;
        }
        infoQueue->ClearStoredMessages();
        if (testStandardLists &&
            !TestScarlettStandardCommandLists(api, static_cast<ID3D12Device*>(rawScarlettDev),
                                              desktopDev.Get(), infoQueue.Get())) {
            break;
        }
        infoQueue->ClearStoredMessages();

        const D3D12_COMMAND_QUEUE_DESC qDesc{};
        ComPtr<IUnknown> queueUnk;
        if (FAILED(createQueue(rawScarlettDev, &qDesc, __uuidof(ID3D12CommandQueue),
                               reinterpret_cast<void**>(queueUnk.GetAddressOf()))) || !queueUnk) {
            std::fputs("FAIL: CreateCommandQueue failed in #538 test\n", stderr);
            break;
        }
        const FARPROC* qVt = *reinterpret_cast<const FARPROC* const*>(queueUnk.Get());
        const auto execLists = std::bit_cast<ExecListsFn>(qVt[0x50 / sizeof(FARPROC)]);
        const auto signalQ = std::bit_cast<SignalFn>(qVt[0x80 / sizeof(FARPROC)]);

        // Agent06: exercise the actual 0x428 ABI, not just the policy function.
        // An explicit UAV buffer must retain its capability after lazy materialization.
        const bool placedBufferCapabilitiesOk = [&]() {
            constexpr SIZE_T bytes = 256u * 1024u;
            void* backing = VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (!backing) return false;
            const bool ok = [&]() {
                D3D12_RESOURCE_DESC1 desc{};
                desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                desc.Width = bytes;
                desc.Height = 1;
                desc.DepthOrArraySize = 1;
                desc.MipLevels = 1;
                desc.Format = DXGI_FORMAT_UNKNOWN;
                desc.SampleDesc = {1u, 0u};
                desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                ComPtr<ID3D12Resource> proxy;
                if (FAILED(createPlacedX1(rawScarlettDev, reinterpret_cast<UINT_PTR>(backing),
                                          &desc, D3D12_BARRIER_LAYOUT_COMMON, nullptr,
                                          IID_PPV_ARGS(proxy.GetAddressOf()))) || !proxy)
                    return false;
                ComPtr<ID3D12Resource> native;
                if (!pc_compat::UnwrapScarlettNativeResource(proxy.Get(), native) || !native)
                    return false;
                const auto requested = proxy->GetDesc();
                const auto actual = native->GetDesc();
                return requested.Width == bytes && actual.Width == bytes &&
                    (requested.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
                    (actual.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
                    actual.SampleDesc.Count == 1;
            }();
            VirtualFree(backing, 0, MEM_RELEASE);
            return ok;
        }();
        if (!placedBufferCapabilitiesOk) {
            std::fputs("FAIL: 0x428 explicit UAV buffer capability lost\\n", stderr);
            break;
        }
        std::puts("PASS: 0x428 explicit UAV buffer native capability");

        // Reproduce both failing title descriptions, plus the other supported
        // depth family. Desktop depth and writable colour backing are separate.
        const auto testDepthUavCapability = [&](DXGI_FORMAT format, UINT width, UINT height, UINT16 layers) {
            void* backing = VirtualAlloc(nullptr, 16u * 1024u * 1024u,
                                         MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (!backing) return false;
            const bool ok = [&]() {
                D3D12_RESOURCE_DESC1 desc{};
                desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                desc.Width = width;
                desc.Height = height;
                desc.DepthOrArraySize = layers;
                desc.MipLevels = 1;
                desc.Format = format;
                desc.SampleDesc = {1u, 0u};
                desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(0x80300006u);
                ComPtr<ID3D12Resource> proxy;
                const HRESULT hr = createPlacedX1(rawScarlettDev,
                    reinterpret_cast<UINT_PTR>(backing), &desc,
                    D3D12_BARRIER_LAYOUT_COMMON, nullptr,
                    IID_PPV_ARGS(proxy.GetAddressOf()));
                if (FAILED(hr) || !proxy) {
                    std::printf("Depth array CreatePlacedResourceX1 hr=0x%08lX\n", static_cast<DWORD>(hr));
                    return false;
                }
                ComPtr<ID3D12Resource> native;
                if (!pc_compat::UnwrapScarlettNativeResource(proxy.Get(), native) || !native) {
                    std::puts("Depth array unwrap failed");
                    return false;
                }
                // GetDesc is desktop-facing; Xbox GetPlacementDescX returns the title description.
                D3D12_RESOURCE_DESC title{};
                using PlacementDescFn = D3D12_RESOURCE_DESC*(STDMETHODCALLTYPE*)(D3D12_RESOURCE_DESC*, void*);
                const auto* vt = *reinterpret_cast<const FARPROC* const*>(proxy.Get());
                if (std::bit_cast<PlacementDescFn>(vt[0x78 / sizeof(FARPROC)])(&title, proxy.Get()) != &title)
                    return false;
                const auto actual = native->GetDesc();
                std::printf("Depth array titleFlags=0x%X nativeFlags=0x%X fmt=%u size=%llux%u layers=%u samples=%u\n",
                    static_cast<UINT>(title.Flags), static_cast<UINT>(actual.Flags), static_cast<UINT>(actual.Format),
                    static_cast<unsigned long long>(actual.Width), actual.Height, static_cast<UINT>(actual.DepthOrArraySize), actual.SampleDesc.Count);
                return title.Flags == desc.Flags && actual.Width == width &&
                    actual.Height == height && actual.DepthOrArraySize == layers &&
                    actual.Format == format &&
                    actual.SampleDesc.Count == 1u &&
                    (actual.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
                    !(actual.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            }();
            VirtualFree(backing, 0, MEM_RELEASE);
            return ok;
        };
        if (!testDepthUavCapability(DXGI_FORMAT_R16_TYPELESS, 512u, 512u, 6u) ||
            !testDepthUavCapability(DXGI_FORMAT_R32G8X24_TYPELESS, 1280u, 720u, 1u) ||
            !testDepthUavCapability(DXGI_FORMAT_R24G8_TYPELESS, 1280u, 720u, 1u) ||
            !testDepthUavCapability(DXGI_FORMAT_R32_TYPELESS, 512u, 512u, 1u)) {
            std::fputs("FAIL: 0x428 depth UAV twin capability\n", stderr);
            break;
        }
        std::puts("PASS: 0x428 single- and dual-plane depth UAV twin capability");

        // Non-RT, non-DS 9-mip BC1 textures (subresources 0..8) created via 0x428 and 0x3F8.
        D3D12_RESOURCE_DESC1 texDesc1{};
        texDesc1.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texDesc1.Alignment = 0u;
        texDesc1.Width = 256u;
        texDesc1.Height = 256u;
        texDesc1.DepthOrArraySize = 1u;
        texDesc1.MipLevels = 9u;
        texDesc1.Format = DXGI_FORMAT_BC1_UNORM;
        texDesc1.SampleDesc = {1u, 0u};
        texDesc1.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        texDesc1.Flags = D3D12_RESOURCE_FLAG_NONE;

        D3D12_RESOURCE_DESC texDesc{};
        std::memcpy(&texDesc, &texDesc1, sizeof(texDesc));

        std::vector<uint8_t> dummyUmaBacking(128u * 1024u, 0x00u);
        ComPtr<ID3D12Resource> texA;
        ComPtr<ID3D12Resource> texB;
        ComPtr<ID3D12Resource> texC;
        ComPtr<ID3D12Resource> texD;
        if (FAILED(createPlacedX1(rawScarlettDev,
                                  static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(reinterpret_cast<UINT_PTR>(dummyUmaBacking.data())),
                                  &texDesc1, D3D12_BARRIER_LAYOUT_COMMON, nullptr,
                                  IID_PPV_ARGS(texA.GetAddressOf()))) ||
            FAILED(createPlacedX1(rawScarlettDev,
                                  static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(reinterpret_cast<UINT_PTR>(dummyUmaBacking.data())),
                                  &texDesc1, D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr,
                                  IID_PPV_ARGS(texB.GetAddressOf()))) ||
            FAILED(createCommittedX(rawScarlettDev, nullptr, 0u, &texDesc1,
                                    static_cast<UINT>(D3D12_BARRIER_LAYOUT_COMMON), nullptr,
                                    nullptr, 0u, nullptr,
                                    IID_PPV_ARGS(texC.GetAddressOf()))) ||
            FAILED(createPlacedX(rawScarlettDev,
                                 static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(reinterpret_cast<UINT_PTR>(dummyUmaBacking.data())),
                                 &texDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                 IID_PPV_ARGS(texD.GetAddressOf())))) {
            std::fputs("FAIL: failed to create multi-mip non-RT/non-DS textures in #538 test\n", stderr);
            break;
        }

        // Compute exact desktop copyable footprints for all 9 mips of BC1 256x256.
        std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 9> footprints{};
        std::array<UINT, 9> numRows{};
        std::array<UINT64, 9> rowSizes{};
        UINT64 totalCopyBytes = 0ull;
        desktopDev->GetCopyableFootprints(&texDesc, 0u, 9u, 0ull,
                                          footprints.data(), numRows.data(), rowSizes.data(), &totalCopyBytes);
        if (totalCopyBytes == 0ull) {
            std::fputs("FAIL: GetCopyableFootprints returned 0\n", stderr);
            break;
        }

        D3D12_HEAP_PROPERTIES upHeap{};
        upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        upHeap.CreationNodeMask = 1u;
        upHeap.VisibleNodeMask = 1u;
        D3D12_HEAP_PROPERTIES rbHeap{};
        rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
        rbHeap.CreationNodeMask = 1u;
        rbHeap.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC bufDesc{};
        bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bufDesc.Width = totalCopyBytes;
        bufDesc.Height = 1u;
        bufDesc.DepthOrArraySize = 1u;
        bufDesc.MipLevels = 1u;
        bufDesc.Format = DXGI_FORMAT_UNKNOWN;
        bufDesc.SampleDesc = {1u, 0u};
        bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bufDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

        ComPtr<ID3D12Resource> uploadBuf;
        ComPtr<ID3D12Resource> readbackBuf;
        if (FAILED(createCommitted(rawScarlettDev, &upHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                   IID_PPV_ARGS(uploadBuf.GetAddressOf()))) ||
            FAILED(createCommitted(rawScarlettDev, &rbHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                   IID_PPV_ARGS(readbackBuf.GetAddressOf())))) {
            std::fputs("FAIL: failed to create upload/readback buffers in #538 test\n", stderr);
            break;
        }

        // Fill upload buffer with deterministic per-mip pattern for subresources 1..8.
        void* mappedUp = nullptr;
        const D3D12_RANGE emptyRead{0u, 0u};
        if (FAILED(uploadBuf->Map(0u, &emptyRead, &mappedUp)) || !mappedUp) {
            std::fputs("FAIL: uploadBuf Map failed in #538 test\n", stderr);
            break;
        }
        auto* upBytes = static_cast<uint8_t*>(mappedUp);
        std::memset(upBytes, 0, static_cast<size_t>(totalCopyBytes));
        for (UINT mip = 1u; mip < 9u; ++mip) {
            const UINT64 baseOff = footprints[mip].Offset;
            const UINT rowPitch = footprints[mip].Footprint.RowPitch;
            for (UINT r = 0u; r < numRows[mip]; ++r) {
                for (UINT64 c = 0ull; c < rowSizes[mip]; ++c) {
                    upBytes[baseOff + static_cast<UINT64>(r) * rowPitch + c] =
                        static_cast<uint8_t>((mip * 31u + r * 7u + c) & 0xFFu);
                }
            }
        }
        uploadBuf->Unmap(0u, nullptr);

        const ScarlettCommandListDesc listDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 2u, 1u, 0u};
        auto createDirectList = [&](ID3D12CommandAllocator* alloc, void*& outList) -> bool {
            outList = nullptr;
            return SUCCEEDED(createListX(rawScarlettDev, &listDesc, alloc, nullptr,
                                         kScarlettGraphicsCommandListIid, &outList)) && outList != nullptr;
        };

        // List 1: upload into texA[1..8] via CopyTextureRegionX (0x80), then copy texA[1..8] -> texB[1..8] via 0x2A8.
        void* list1 = nullptr;
        void* list2 = nullptr;
        void* list3 = nullptr;
        if (!createDirectList(alloc1.Get(), list1) ||
            !createDirectList(alloc2.Get(), list2) ||
            !createDirectList(alloc3.Get(), list3)) {
            std::fputs("FAIL: failed to create direct command lists in #538 test\n", stderr);
            if (list1) std::bit_cast<ReleaseFn>((*static_cast<const FARPROC* const*>(list1))[2])(list1);
            if (list2) std::bit_cast<ReleaseFn>((*static_cast<const FARPROC* const*>(list2))[2])(list2);
            if (list3) std::bit_cast<ReleaseFn>((*static_cast<const FARPROC* const*>(list3))[2])(list3);
            break;
        }
        const FARPROC* clVt = *static_cast<const FARPROC* const*>(list1);
        const auto clRelease = std::bit_cast<ReleaseFn>(clVt[2]);
        const auto clClose = std::bit_cast<CloseFn>(clVt[0x48 / sizeof(FARPROC)]);
        const auto clCopyTex = std::bit_cast<CopyTexFn>(clVt[0x80 / sizeof(FARPROC)]);
        const auto clCopyRes = std::bit_cast<CopyResFn>(clVt[0x88 / sizeof(FARPROC)]);
        const auto clBarrier = std::bit_cast<BarrierFn>(clVt[0xD0 / sizeof(FARPROC)]);
        const auto clCopyTexFlags = std::bit_cast<CopyTexFlagsFn>(clVt[0x2A8 / sizeof(FARPROC)]);
        const auto clCopyResFlags = std::bit_cast<CopyResFlagsFn>(clVt[0x2B0 / sizeof(FARPROC)]);

        for (UINT mip = 1u; mip < 9u; ++mip) {
            D3D12_TEXTURE_COPY_LOCATION dstLoc{};
            dstLoc.pResource = texA.Get();
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dstLoc.SubresourceIndex = mip;
            D3D12_TEXTURE_COPY_LOCATION srcLoc{};
            srcLoc.pResource = uploadBuf.Get();
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcLoc.PlacedFootprint = footprints[mip];
            clCopyTex(list1, &dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
        }
        for (UINT mip = 1u; mip < 9u; ++mip) {
            D3D12_TEXTURE_COPY_LOCATION dstLoc{};
            dstLoc.pResource = texB.Get();
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dstLoc.SubresourceIndex = mip;
            D3D12_TEXTURE_COPY_LOCATION srcLoc{};
            srcLoc.pResource = texA.Get();
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            srcLoc.SubresourceIndex = mip;
            clCopyTexFlags(list1, &dstLoc, 0u, 0u, 0u, &srcLoc, nullptr, 0u);
        }
        const HRESULT close1 = clClose(list1);

        // List 2: cross-list CopyTextureRegion reading texB[1..8] as source into texC[1..8] (exact #538 repro!).
        for (UINT mip = 1u; mip < 9u; ++mip) {
            D3D12_TEXTURE_COPY_LOCATION dstLoc{};
            dstLoc.pResource = texC.Get();
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dstLoc.SubresourceIndex = mip;
            D3D12_TEXTURE_COPY_LOCATION srcLoc{};
            srcLoc.pResource = texB.Get();
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            srcLoc.SubresourceIndex = mip;
            if ((mip & 1u) != 0u) {
                clCopyTex(list2, &dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
            } else {
                clCopyTexFlags(list2, &dstLoc, 0u, 0u, 0u, &srcLoc, nullptr, 0u);
            }
        }
        const HRESULT close2 = clClose(list2);

        // List 3: legacy ResourceBarrier transitions + CopyResource (0x88/0x2B0) + readback of texC[1..8].
        D3D12_RESOURCE_BARRIER legacyToSrc{};
        legacyToSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        legacyToSrc.Transition = {
            texC.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
        D3D12_RESOURCE_BARRIER legacyToDst{};
        legacyToDst.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        legacyToDst.Transition = {
            texB.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
        const D3D12_RESOURCE_BARRIER preBarriers[2]{legacyToSrc, legacyToDst};
        clBarrier(list3, 2u, preBarriers);
        clCopyRes(list3, texB.Get(), texC.Get());
        clCopyResFlags(list3, texC.Get(), texB.Get(), 0u);
        // Same-resource cross-mip copy (texD[1] -> texD[2], distinct subresources on DIRECT list)
        // plus copy texC[1] -> texD[1] first so texD exercises 0x160 CreatePlacedResourceX.
        {
            D3D12_TEXTURE_COPY_LOCATION d1{texD.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {1u}};
            D3D12_TEXTURE_COPY_LOCATION s1{texC.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {1u}};
            clCopyTex(list3, &d1, 0u, 0u, 0u, &s1, nullptr);
            D3D12_TEXTURE_COPY_LOCATION d2{texD.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {2u}};
            D3D12_BOX box4x4{0u, 0u, 0u, 4u, 4u, 1u};
            clCopyTexFlags(list3, &d2, 0u, 0u, 0u, &d1, &box4x4, 0u);
        }
        for (UINT mip = 1u; mip < 9u; ++mip) {
            D3D12_TEXTURE_COPY_LOCATION dstLoc{};
            dstLoc.pResource = readbackBuf.Get();
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dstLoc.PlacedFootprint = footprints[mip];
            D3D12_TEXTURE_COPY_LOCATION srcLoc{};
            srcLoc.pResource = texC.Get();
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            srcLoc.SubresourceIndex = mip;
            clCopyTex(list3, &dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
        }
        const HRESULT close3 = clClose(list3);

        if (FAILED(close1) || FAILED(close2) || FAILED(close3)) {
            std::fprintf(stderr, "FAIL: command list close failed (0x%08lX, 0x%08lX, 0x%08lX)\n",
                         close1, close2, close3);
            clRelease(list1);
            clRelease(list2);
            clRelease(list3);
            break;
        }

        ID3D12CommandList* batch1[1]{static_cast<ID3D12CommandList*>(list1)};
        ID3D12CommandList* batch2[1]{static_cast<ID3D12CommandList*>(list2)};
        ID3D12CommandList* batch3[1]{static_cast<ID3D12CommandList*>(list3)};
        execLists(queueUnk.Get(), 1u, batch1);
        execLists(queueUnk.Get(), 1u, batch2);
        execLists(queueUnk.Get(), 1u, batch3);

        ComPtr<ID3D12Fence> fence;
        HANDLE evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const bool synced = evt != nullptr &&
            SUCCEEDED(desktopDev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))) &&
            SUCCEEDED(signalQ(queueUnk.Get(), fence.Get(), 1ull)) &&
            SUCCEEDED(fence->SetEventOnCompletion(1ull, evt)) &&
            WaitForSingleObject(evt, 10000u) == WAIT_OBJECT_0;
        if (evt) {
            CloseHandle(evt);
        }
        clRelease(list1);
        clRelease(list2);
        clRelease(list3);
        if (!synced) {
            std::fputs("FAIL: fence wait failed in #538 test\n", stderr);
            break;
        }

        const bool copyFailuresOk = [&]() {
            auto desc = texDesc;
            desc.Width = desc.Height = 8u;
            desc.MipLevels = 2u;
            const auto makeTexture = [&](DXGI_FORMAT format, UINT size, ComPtr<ID3D12Resource>& resource) {
                D3D12_RESOURCE_DESC1 requested{};
                std::memcpy(&requested, &desc, sizeof(desc));
                requested.Width = requested.Height = size;
                requested.Format = format;
                return SUCCEEDED(createCommittedX(rawScarlettDev, nullptr, 0u, &requested,
                    static_cast<UINT>(D3D12_BARRIER_LAYOUT_COMMON), nullptr, nullptr, 0u, nullptr,
                    IID_PPV_ARGS(resource.GetAddressOf())));
            };
            const auto subresource = [](ID3D12Resource* resource, UINT mip = 0u) {
                return D3D12_TEXTURE_COPY_LOCATION{resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {mip}};
            };
            ComPtr<ID3D12Resource> src, badFormat, wideBc, narrowLinear;
            if (!makeTexture(DXGI_FORMAT_BC1_UNORM, 8u, src) ||
                !makeTexture(DXGI_FORMAT_R8_UINT, 8u, badFormat) ||
                !makeTexture(DXGI_FORMAT_BC1_UNORM, 20u, wideBc) ||
                !makeTexture(DXGI_FORMAT_R32G32_UINT, 5u, narrowLinear)) {
                return false;
            }

            for (const bool flags : {false, true}) {
                const auto copyRegion = [&](void* list, const D3D12_TEXTURE_COPY_LOCATION& dst,
                                             const D3D12_TEXTURE_COPY_LOCATION& source,
                                             const D3D12_BOX* box = nullptr, UINT x = 0u) {
                    if (flags) clCopyTexFlags(list, &dst, x, 0u, 0u, &source, box, 0u);
                    else clCopyTex(list, &dst, x, 0u, 0u, &source, box);
                };
                const auto copyWhole = [&](void* list, ID3D12Resource* dst, ID3D12Resource* source) {
                    if (flags) clCopyResFlags(list, dst, source, 0u);
                    else clCopyRes(list, dst, source);
                };
                const auto checkRejected = [&](const char* name, HRESULT expected, const auto& record) {
                    ComPtr<ID3D12CommandAllocator> allocator;
                    void* list = nullptr;
                    if (FAILED(createAlloc(rawScarlettDev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                          IID_PPV_ARGS(allocator.GetAddressOf()))) ||
                        !createDirectList(allocator.Get(), list)) return false;
                    record(list);
                    const HRESULT actual = clClose(list);
                    // Rejected recordings, including a valid prefix, never reach the GPU.
                    clRelease(list);
                    if (actual == expected) return true;
                    std::fprintf(stderr, "FAIL: C03-CopyDrop %s flags=%u Close=0x%08lX expected=0x%08lX\n",
                                 name, static_cast<UINT>(flags), static_cast<DWORD>(actual), static_cast<DWORD>(expected));
                    return false;
                };
                if (!checkRejected("region invalid subresource", E_INVALIDARG, [&](void* list) {
                        copyRegion(list, subresource(badFormat.Get()), subresource(src.Get(), 2u));
                    }) ||
                    !checkRejected("whole missing resource", E_INVALIDARG, [&](void* list) {
                        copyWhole(list, badFormat.Get(), nullptr);
                    }) ||
                    !checkRejected("region incompatible formats", DXGI_ERROR_UNSUPPORTED, [&](void* list) {
                        copyRegion(list, subresource(badFormat.Get()), subresource(src.Get()));
                    }) ||
                    !checkRejected("whole incompatible formats", DXGI_ERROR_UNSUPPORTED, [&](void* list) {
                        copyWhole(list, badFormat.Get(), src.Get());
                    }) ||
                    !checkRejected("whole incompatible second mip", DXGI_ERROR_UNSUPPORTED, [&](void* list) {
                        // Mip 0 fits in 5x5 elements. Mip 1 has 3x3 BC blocks versus 2x2 elements.
                        copyWhole(list, narrowLinear.Get(), wideBc.Get());
                    })) return false;

                ComPtr<ID3D12Resource> regionDst, wholeDst;
                if (!makeTexture(DXGI_FORMAT_BC4_UNORM, 8u, regionDst) ||
                    !makeTexture(DXGI_FORMAT_R32G32_UINT, 2u, wholeDst)) return false;

                constexpr UINT mips = 2u;
                std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, mips> bcFootprints{}, linearFootprints{};
                std::array<UINT, mips> rows{}, linearRows{};
                std::array<UINT64, mips> rowBytes{}, linearRowBytes{};
                UINT64 bcBytes = 0u, linearBytes = 0u;
                desktopDev->GetCopyableFootprints(&desc, 0u, mips, 0u, bcFootprints.data(),
                    rows.data(), rowBytes.data(), &bcBytes);
                const auto linearDesc = wholeDst->GetDesc();
                desktopDev->GetCopyableFootprints(&linearDesc, 0u, mips, 0u, linearFootprints.data(),
                    linearRows.data(), linearRowBytes.data(), &linearBytes);
                if (rows != linearRows || rowBytes != linearRowBytes) return false;
                constexpr UINT64 alignment = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
                const UINT64 secondWindow = ((std::max)(bcBytes, linearBytes) + alignment - 1u) & ~(alignment - 1u);
                const SIZE_T bufferBytes = static_cast<SIZE_T>(2u * secondWindow);
                auto transferDesc = bufDesc;
                transferDesc.Width = bufferBytes;
                ComPtr<ID3D12Resource> upload, readback;
                if (FAILED(desktopDev->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &transferDesc,
                              D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(upload.GetAddressOf()))) ||
                    FAILED(desktopDev->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &transferDesc,
                              D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(readback.GetAddressOf())))) return false;
                const auto sourcePattern = [](UINT mip, UINT row, UINT64 x) {
                    return static_cast<uint8_t>(0x20u + mip * 32u + row * 16u + x);
                };
                constexpr uint8_t canary = 0xDAu;
                void* mapped = nullptr;
                if (FAILED(upload->Map(0u, &emptyRead, &mapped)) || !mapped) return false;
                auto* bytes = static_cast<uint8_t*>(mapped);
                std::memset(bytes, canary, bufferBytes);
                for (UINT mip = 0u; mip < mips; ++mip) {
                    const auto& fp = bcFootprints[mip];
                    for (UINT row = 0u; row < rows[mip]; ++row) {
                        for (UINT64 x = 0u; x < rowBytes[mip]; ++x) {
                            bytes[fp.Offset + row * fp.Footprint.RowPitch + x] = sourcePattern(mip, row, x);
                        }
                    }
                }
                upload->Unmap(0u, nullptr);

                const auto placed = [](ID3D12Resource* buffer, D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp,
                                        DXGI_FORMAT format, UINT64 base = 0u) {
                    D3D12_TEXTURE_COPY_LOCATION location{buffer, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                    fp.Offset += base;
                    fp.Footprint.Format = format;
                    location.PlacedFootprint = fp;
                    return location;
                };
                ComPtr<ID3D12CommandAllocator> allocator;
                void* okList = nullptr;
                if (FAILED(createAlloc(rawScarlettDev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                      IID_PPV_ARGS(allocator.GetAddressOf()))) ||
                    !createDirectList(allocator.Get(), okList)) return false;
                const auto transition = [](ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                            D3D12_RESOURCE_STATES after) {
                    D3D12_RESOURCE_BARRIER barrier{};
                    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
                    return barrier;
                };
                const D3D12_RESOURCE_BARRIER initialize[]{
                    transition(src.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST),
                    transition(regionDst.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST),
                    transition(wholeDst.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)};
                clBarrier(okList, static_cast<UINT>(std::size(initialize)), initialize);

                for (UINT mip = 0u; mip < mips; ++mip) {
                    copyRegion(okList, subresource(src.Get(), mip),
                               placed(upload.Get(), bcFootprints[mip], DXGI_FORMAT_BC1_UNORM));
                    copyRegion(okList, subresource(regionDst.Get(), mip),
                               placed(upload.Get(), bcFootprints[mip], DXGI_FORMAT_BC4_UNORM, secondWindow));
                    copyRegion(okList, subresource(wholeDst.Get(), mip),
                               placed(upload.Get(), linearFootprints[mip], DXGI_FORMAT_R32G32_UINT, secondWindow));
                }
                const auto readSource = transition(src.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                   D3D12_RESOURCE_STATE_COPY_SOURCE);
                clBarrier(okList, 1u, &readSource);
                // Copy the upper-left BC1 block to the upper-right BC4 block.
                const D3D12_BOX firstBlock{0u, 0u, 0u, 4u, 4u, 1u};
                copyRegion(okList, subresource(regionDst.Get()), subresource(src.Get()), &firstBlock, 4u);
                copyWhole(okList, wholeDst.Get(), src.Get());
                const D3D12_BOX emptyBox{0u, 0u, 0u, 0u, 4u, 1u};
                copyRegion(okList, subresource(regionDst.Get()), subresource(src.Get()), &emptyBox);
                copyWhole(okList, wholeDst.Get(), wholeDst.Get());
                const D3D12_RESOURCE_BARRIER readResults[]{
                    transition(regionDst.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE),
                    transition(wholeDst.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE)};
                clBarrier(okList, static_cast<UINT>(std::size(readResults)), readResults);
                for (UINT mip = 0u; mip < mips; ++mip) {
                    copyRegion(okList, placed(readback.Get(), bcFootprints[mip], DXGI_FORMAT_BC4_UNORM),
                               subresource(regionDst.Get(), mip));
                    copyRegion(okList, placed(readback.Get(), linearFootprints[mip], DXGI_FORMAT_R32G32_UINT, secondWindow),
                               subresource(wholeDst.Get(), mip));
                }
                const HRESULT close = clClose(okList);
                if (FAILED(close)) {
                    clRelease(okList);
                    std::fprintf(stderr, "FAIL: C03-CopyDrop valid copies flags=%u Close=0x%08lX\n",
                                 static_cast<UINT>(flags), static_cast<DWORD>(close));
                    return false;
                }
                const UINT64 completionValue = flags ? 3u : 2u;
                HANDLE completion = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (!completion) {
                    clRelease(okList);
                    return false;
                }
                ID3D12CommandList* batch[]{static_cast<ID3D12CommandList*>(okList)};
                execLists(queueUnk.Get(), 1u, batch);
                const bool completed = SUCCEEDED(signalQ(queueUnk.Get(), fence.Get(), completionValue)) &&
                    SUCCEEDED(fence->SetEventOnCompletion(completionValue, completion)) &&
                    WaitForSingleObject(completion, 10000u) == WAIT_OBJECT_0;
                CloseHandle(completion);
                clRelease(okList);
                const D3D12_RANGE range{0u, bufferBytes};
                if (!completed || FAILED(readback->Map(0u, &range, &mapped)) || !mapped) return false;
                bytes = static_cast<uint8_t*>(mapped);
                bool matched = true;
                for (UINT mip = 0u; mip < mips; ++mip) {
                    const auto& bcFp = bcFootprints[mip];
                    const auto& linearFp = linearFootprints[mip];
                    for (UINT row = 0u; row < rows[mip]; ++row) {
                        for (UINT64 x = 0u; x < rowBytes[mip]; ++x) {
                            const uint8_t regionExpected = mip == 0u && row == 0u && x >= 8u
                                ? sourcePattern(0u, 0u, x - 8u) : canary;
                            const uint8_t regionActual = bytes[bcFp.Offset + row * bcFp.Footprint.RowPitch + x];
                            const uint8_t wholeActual = bytes[secondWindow + linearFp.Offset +
                                row * linearFp.Footprint.RowPitch + x];
                            matched &= regionActual == regionExpected && wholeActual == sourcePattern(mip, row, x);
                        }
                    }
                }
                readback->Unmap(0u, &emptyRead);
                if (!matched) {
                    std::fprintf(stderr, "FAIL: C03-CopyDrop readback or region canary flags=%u\n",
                                 static_cast<UINT>(flags));
                    return false;
                }
            }
            return true;
        }();
        if (!copyFailuresOk) {
            std::fputs("FAIL: C03-CopyDrop command recording and readback\n", stderr);
            break;
        }
        std::puts("PASS: C03-CopyDrop common/Flags HRESULT, all-mip readback and region canary");

        // Inspect D3D12 Debug Layer InfoQueue for ANY errors (especially #538 and #527).
        UINT errorCount = 0u;
        UINT err538Count = 0u;
        UINT err527Count = 0u;
        const UINT64 numMsgs = infoQueue->GetNumStoredMessages();
        for (UINT64 i = 0ull; i < numMsgs; ++i) {
            SIZE_T msgLen = 0u;
            if (FAILED(infoQueue->GetMessage(i, nullptr, &msgLen)) || msgLen == 0u) {
                continue;
            }
            std::vector<uint8_t> msgBuf(msgLen);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(msgBuf.data());
            if (FAILED(infoQueue->GetMessage(i, msg, &msgLen))) {
                continue;
            }
            if (msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
                ++errorCount;
                if (msg->ID == static_cast<D3D12_MESSAGE_ID>(538)) {
                    ++err538Count;
                } else if (msg->ID == static_cast<D3D12_MESSAGE_ID>(527)) {
                    ++err527Count;
                }
                std::fprintf(stderr, "D3D12_ERROR id=%d: %s\n",
                             static_cast<int>(msg->ID),
                             msg->pDescription ? msg->pDescription : "(null)");
            }
        }

        // Verify pixel data preserved across texA -> texB -> texC -> texB -> texC -> readback.
        bool dataOk = false;
        void* mappedRb = nullptr;
        const D3D12_RANGE fullRead{0u, static_cast<SIZE_T>(totalCopyBytes)};
        if (SUCCEEDED(readbackBuf->Map(0u, &fullRead, &mappedRb)) && mappedRb) {
            const auto* rbBytes = static_cast<const uint8_t*>(mappedRb);
            dataOk = true;
            for (UINT mip = 1u; mip < 9u && dataOk; ++mip) {
                const UINT64 baseOff = footprints[mip].Offset;
                const UINT rowPitch = footprints[mip].Footprint.RowPitch;
                for (UINT r = 0u; r < numRows[mip] && dataOk; ++r) {
                    for (UINT64 c = 0ull; c < rowSizes[mip]; ++c) {
                        const uint8_t expected =
                            static_cast<uint8_t>((mip * 31u + r * 7u + c) & 0xFFu);
                        const uint8_t actual =
                            rbBytes[baseOff + static_cast<UINT64>(r) * rowPitch + c];
                        if (actual != expected) {
                            std::fprintf(stderr,
                                         "FAIL: readback mismatch mip=%u row=%u col=%llu got=0x%02X exp=0x%02X\n",
                                         mip, r, static_cast<unsigned long long>(c), actual, expected);
                            dataOk = false;
                            break;
                        }
                    }
                }
            }
            readbackBuf->Unmap(0u, &emptyRead);
        } else {
            std::fputs("FAIL: readbackBuf Map failed in #538 test\n", stderr);
        }

        if (errorCount != 0u) {
            std::fprintf(stderr, "FAIL: D3D12 Debug Layer reported %u error(s) (#538=%u, #527=%u)\n",
                         errorCount, err538Count, err527Count);
            break;
        }
        if (!dataOk) {
            break;
        }
        // Regression for DEMO-UMA-01 / DEMO-UMA-02: standard (non-placed) SHADER_VISIBLE
        // CBV_SRV_UAV descriptor heaps must expose a CPU-readable synthetic mirror token alias
        // matching Xbox unified CPU/GPU descriptor handles.
        {
            using CreateDescHeapFn = HRESULT(STDMETHODCALLTYPE*)(
                void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
            using CreateSrvFn = void(STDMETHODCALLTYPE*)(
                void*, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
            using HeapCpuStartFn = SIZE_T(STDMETHODCALLTYPE*)(void*);
            using HeapGpuStartFn = UINT64(STDMETHODCALLTYPE*)(void*);
            const auto devCreateHeap = std::bit_cast<CreateDescHeapFn>(devVt[14]);
            const auto devCreateSrv = std::bit_cast<CreateSrvFn>(devVt[18]);
            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = 16u;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            void* rawHeap = nullptr;
            if (FAILED(devCreateHeap(rawScarlettDev, &hd, __uuidof(ID3D12DescriptorHeap), &rawHeap)) || !rawHeap) {
                std::fprintf(stderr, "FAIL: standard SHADER_VISIBLE CreateDescriptorHeap failed\n");
                break;
            }
            const FARPROC* hVt = *static_cast<const FARPROC* const*>(rawHeap);
            const auto hRelease = std::bit_cast<ReleaseFn>(hVt[2]);
            const auto hCpuStart = std::bit_cast<HeapCpuStartFn>(hVt[9]);
            const auto hGpuStart = std::bit_cast<HeapGpuStartFn>(hVt[10]);
            const SIZE_T cpuStart = hCpuStart(rawHeap);
            const UINT64 gpuStart = hGpuStart(rawHeap);
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Texture2D.MipLevels = 1u;
            uint32_t magic = 0u;
            const bool unifiedReadable = (cpuStart != 0u) && (gpuStart == static_cast<UINT64>(cpuStart));
            bool watched = false;
            if (unifiedReadable) {
                auto* const mirror = reinterpret_cast<void*>(cpuStart);
                const bool resetReady = ResetWriteWatch(mirror, sizeof(magic)) == 0u;
                devCreateSrv(rawScarlettDev, texD.Get(), &srv, {cpuStart});
                std::memcpy(&magic, mirror, sizeof(magic));
                const auto checkDirtyPage = [&](ULONG_PTR expectedCount) {
                    void* page = nullptr;
                    ULONG_PTR count = 1u;
                    DWORD granularity = 0u;
                    const UINT status = GetWriteWatch(WRITE_WATCH_FLAG_RESET, mirror, sizeof(magic),
                        &page, &count, &granularity);
                    return status == 0u && count == expectedCount && (count == 0u || page == mirror);
                };
                watched = resetReady && checkDirtyPage(1u) && checkDirtyPage(0u);
                const uint32_t clearedToken = 0u;
                std::memcpy(mirror, &clearedToken, sizeof(clearedToken));
                watched = watched && checkDirtyPage(1u);
            }
            hRelease(rawHeap);
            if (!unifiedReadable || magic != 0x53434D54u) {
                std::fprintf(stderr,
                             "FAIL: standard SHADER_VISIBLE heap lacks unified CPU mirror token alias "
                             "(cpu=0x%llX gpu=0x%llX magic=0x%08X)\n",
                             static_cast<unsigned long long>(cpuStart),
                             static_cast<unsigned long long>(gpuStart), magic);
                break;
            }
            if (!watched) {
                std::puts("FAIL: shader-visible descriptor mirror did not track API and raw writes");
                break;
            }
            std::puts("PASS: shader-visible descriptor mirror tracks API and raw writes");
        }
        passed = true;
    } while (false);

    const ULONG devRem = devRelease(rawScarlettDev);
    debugController.Reset();
    FreeLibrary(d3d12Mod);
    if (devRem != 0u) {
        std::fprintf(stderr, "FAIL: Scarlett WARP debug device leaked (refcount=%lu)\n", devRem);
        return false;
    }
    if (passed) {
        std::puts("PASS: Scarlett CopyTextureRegion/CopyResource on non-RT/non-DS multi-mip textures passed with 0 D3D12 Debug Layer errors (#538=0, #527=0) and exact readback");
    }
    return passed;
}

// Regression for DEMO-CLEAR-01: committed R8G8B8A8_UNORM RTV and D32_FLOAT DSV resources
// created via ScarlettDevice::CreateCommittedResource must participate in the COMMON
// clear-restore invariant so ClearRenderTargetView, ClearDepthStencilView, CopyTextureRegion,
// Close, ExecuteCommandLists, and Reset succeed with 0 Debug Layer errors and exact readback.
bool TestScarlettCommittedClearAndReadback(const LoadedExports& api)
{
    wchar_t sysDir[MAX_PATH]{};
    const UINT sysLen = GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir));
    constexpr wchar_t kD3d12Suffix[] = L"\\d3d12.dll";
    if (sysLen == 0u || sysLen > ARRAYSIZE(sysDir) - ARRAYSIZE(kD3d12Suffix)) {
        std::fputs("FAIL: GetSystemDirectoryW failed for committed clear test\n", stderr);
        return false;
    }
    std::wmemcpy(sysDir + sysLen, kD3d12Suffix, ARRAYSIZE(kD3d12Suffix));
    HMODULE d3d12Mod = LoadLibraryExW(sysDir, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!d3d12Mod) {
        std::fputs("FAIL: could not load System32 d3d12.dll for committed clear test\n", stderr);
        return false;
    }
    using PFN_GET_DEBUG = HRESULT (WINAPI*)(REFIID, void**);
    const auto getDebug = std::bit_cast<PFN_GET_DEBUG>(GetProcAddress(d3d12Mod, "D3D12GetDebugInterface"));
    ComPtr<ID3D12Debug> debugController;
    if (!getDebug || FAILED(getDebug(IID_PPV_ARGS(debugController.GetAddressOf()))) || !debugController) {
        FreeLibrary(d3d12Mod);
        std::fputs("FAIL: D3D12GetDebugInterface unavailable for committed clear test\n", stderr);
        return false;
    }
    debugController->EnableDebugLayer();

    ComPtr<IDXGIAdapter1> warpAdapter;
    if (!AcquireSystemWarpAdapter(warpAdapter)) {
        debugController.Reset();
        FreeLibrary(d3d12Mod);
        std::fputs("FAIL: AcquireSystemWarpAdapter failed for committed clear test\n", stderr);
        return false;
    }

    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = D3D12XBOX_SCARLETT_CREATE_VERSION;
    params.ProcessDebugFlags = D3D12XBOX_PROCESS_DEBUG_FLAG_DEBUG;
    params.GraphicsCommandQueueRingSizeBytes = 1024u * 1024u;
    void* rawScarlettDev = nullptr;
    const HRESULT createDevHr = api.createDevice(
        warpAdapter.Get(), &params, __uuidof(ID3D12Device11), &rawScarlettDev);
    if (FAILED(createDevHr) || !rawScarlettDev) {
        debugController.Reset();
        FreeLibrary(d3d12Mod);
        std::fprintf(stderr, "FAIL: Scarlett WARP debug device creation failed for committed clear test (0x%08lX)\n",
                     createDevHr);
        return false;
    }

    using ReleaseFn = ULONG (STDMETHODCALLTYPE*)(void*);
    using CreateQueueFn = HRESULT (STDMETHODCALLTYPE*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
    using CreateAllocFn = HRESULT (STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
    using CreateDescHeapFn = HRESULT (STDMETHODCALLTYPE*)(
        void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
    using GetDescIncFn = UINT (STDMETHODCALLTYPE*)(void*, D3D12_DESCRIPTOR_HEAP_TYPE);
    using CreateRtvFn = void (STDMETHODCALLTYPE*)(
        void*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
    using CreateDsvFn = void (STDMETHODCALLTYPE*)(
        void*, ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
    using CreateCommittedFn = HRESULT (STDMETHODCALLTYPE*)(
        void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
        D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    using CreateListXFn = HRESULT (STDMETHODCALLTYPE*)(
        void*, const ScarlettCommandListDesc*, ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    using HeapCpuStartFn = SIZE_T (STDMETHODCALLTYPE*)(void*);
    using CloseFn = HRESULT (STDMETHODCALLTYPE*)(void*);
    using ResetListFn = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12CommandAllocator*, ID3D12PipelineState*);
    using CopyTexFn = void (STDMETHODCALLTYPE*)(
        void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
        const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
    using BarrierFn = void (STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
    using ClearDsvFn = void (STDMETHODCALLTYPE*)(
        void*, SIZE_T, D3D12_CLEAR_FLAGS, float, UINT8, UINT, const D3D12_RECT*);
    using ClearRtvFn = void (STDMETHODCALLTYPE*)(
        void*, SIZE_T, const float*, UINT, const D3D12_RECT*);
    using ExecListsFn = void (STDMETHODCALLTYPE*)(void*, UINT, ID3D12CommandList* const*);
    using SignalFn = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64);

    const FARPROC* devVt = *static_cast<const FARPROC* const*>(rawScarlettDev);
    const auto devRelease = std::bit_cast<ReleaseFn>(devVt[2]);
    const auto createQueue = std::bit_cast<CreateQueueFn>(devVt[0x40 / sizeof(FARPROC)]);
    const auto createAlloc = std::bit_cast<CreateAllocFn>(devVt[0x48 / sizeof(FARPROC)]);
    const auto createDescHeap = std::bit_cast<CreateDescHeapFn>(devVt[0x70 / sizeof(FARPROC)]);
    const auto getDescInc = std::bit_cast<GetDescIncFn>(devVt[0x78 / sizeof(FARPROC)]);
    const auto createRtv = std::bit_cast<CreateRtvFn>(devVt[0xA0 / sizeof(FARPROC)]);
    const auto createDsv = std::bit_cast<CreateDsvFn>(devVt[0xA8 / sizeof(FARPROC)]);
    const auto createCommitted = std::bit_cast<CreateCommittedFn>(devVt[0xD8 / sizeof(FARPROC)]);
    const auto createListX = std::bit_cast<CreateListXFn>(devVt[0x248 / sizeof(FARPROC)]);

    bool passed = false;
    do {
        ComPtr<ID3D12CommandAllocator> alloc;
        if (FAILED(createAlloc(rawScarlettDev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                               IID_PPV_ARGS(alloc.GetAddressOf()))) || !alloc) {
            std::fputs("FAIL: CreateCommandAllocator failed in committed clear test\n", stderr);
            break;
        }

        ComPtr<ID3D12Device> desktopDev;
        ComPtr<ID3D12InfoQueue> infoQueue;
        if (FAILED(alloc->GetDevice(pc_compat::kScarlettNativeDeviceUnwrapIid,
                reinterpret_cast<void**>(desktopDev.GetAddressOf()))) || !desktopDev ||
            FAILED(desktopDev.As(&infoQueue)) || !infoQueue) {
            std::fputs("FAIL: could not acquire ID3D12InfoQueue in committed clear test\n", stderr);
            break;
        }
        infoQueue->ClearStoredMessages();

        const D3D12_COMMAND_QUEUE_DESC qDesc{};
        ComPtr<IUnknown> queueUnk;
        if (FAILED(createQueue(rawScarlettDev, &qDesc, __uuidof(ID3D12CommandQueue),
                               reinterpret_cast<void**>(queueUnk.GetAddressOf()))) || !queueUnk) {
            std::fputs("FAIL: CreateCommandQueue failed in committed clear test\n", stderr);
            break;
        }
        const FARPROC* qVt = *reinterpret_cast<const FARPROC* const*>(queueUnk.Get());
        const auto execLists = std::bit_cast<ExecListsFn>(qVt[0x50 / sizeof(FARPROC)]);
        const auto signalQ = std::bit_cast<SignalFn>(qVt[0x80 / sizeof(FARPROC)]);

        const D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{
            D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        const D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{
            D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 5u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        ComPtr<IUnknown> rtvHeapUnk;
        ComPtr<IUnknown> dsvHeapUnk;
        if (FAILED(createDescHeap(rawScarlettDev, &rtvHeapDesc, __uuidof(ID3D12DescriptorHeap),
                                  reinterpret_cast<void**>(rtvHeapUnk.GetAddressOf()))) || !rtvHeapUnk ||
            FAILED(createDescHeap(rawScarlettDev, &dsvHeapDesc, __uuidof(ID3D12DescriptorHeap),
                                  reinterpret_cast<void**>(dsvHeapUnk.GetAddressOf()))) || !dsvHeapUnk) {
            std::fputs("FAIL: CreateDescriptorHeap(RTV/DSV) failed in committed clear test\n", stderr);
            break;
        }
        const FARPROC* rtvHeapVt = *reinterpret_cast<const FARPROC* const*>(rtvHeapUnk.Get());
        const FARPROC* dsvHeapVt = *reinterpret_cast<const FARPROC* const*>(dsvHeapUnk.Get());
        const SIZE_T rtvStart = std::bit_cast<HeapCpuStartFn>(rtvHeapVt[9])(rtvHeapUnk.Get());
        const SIZE_T dsvStart = std::bit_cast<HeapCpuStartFn>(dsvHeapVt[9])(dsvHeapUnk.Get());
        const UINT rtvStride = getDescInc(rawScarlettDev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        const UINT dsvStride = getDescInc(rawScarlettDev, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        if (rtvStart == 0u || dsvStart == 0u || rtvStride == 0u || dsvStride == 0u) {
            std::fputs("FAIL: RTV/DSV descriptor heap handles invalid in committed clear test\n", stderr);
            break;
        }

        constexpr UINT kTexSize = 16u;
        D3D12_HEAP_PROPERTIES defHeap{};
        defHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        defHeap.CreationNodeMask = 1u;
        defHeap.VisibleNodeMask = 1u;

        D3D12_RESOURCE_DESC rtDesc{};
        rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rtDesc.Width = kTexSize;
        rtDesc.Height = kTexSize;
        rtDesc.DepthOrArraySize = 1u;
        rtDesc.MipLevels = 1u;
        rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rtDesc.SampleDesc = {1u, 0u};
        rtDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        constexpr uint8_t kClear1Rgba[4]{0x33u, 0x66u, 0xCCu, 0xFFu};
        constexpr float kClear1Color[4]{
            static_cast<float>(kClear1Rgba[0]) / 255.0f,
            static_cast<float>(kClear1Rgba[1]) / 255.0f,
            static_cast<float>(kClear1Rgba[2]) / 255.0f,
            static_cast<float>(kClear1Rgba[3]) / 255.0f};
        D3D12_CLEAR_VALUE rtClearVal{};
        rtClearVal.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        std::memcpy(rtClearVal.Color, kClear1Color, sizeof(kClear1Color));

        D3D12_RESOURCE_DESC dsDesc = rtDesc;
        dsDesc.Format = DXGI_FORMAT_D32_FLOAT;
        dsDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE dsClearVal{};
        dsClearVal.Format = DXGI_FORMAT_D32_FLOAT;
        dsClearVal.DepthStencil = {0.75f, 0u};

        ComPtr<ID3D12Resource> rtTex;
        ComPtr<ID3D12Resource> rtNullDescTex;
        ComPtr<ID3D12Resource> dsTex;
        if (FAILED(createCommitted(rawScarlettDev, &defHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
                                   D3D12_RESOURCE_STATE_RENDER_TARGET, &rtClearVal,
                                   IID_PPV_ARGS(rtTex.GetAddressOf()))) || !rtTex ||
            FAILED(createCommitted(rawScarlettDev, &defHeap, D3D12_HEAP_FLAG_NONE, &rtDesc,
                                   D3D12_RESOURCE_STATE_COMMON, nullptr,
                                   IID_PPV_ARGS(rtNullDescTex.GetAddressOf()))) || !rtNullDescTex ||
            FAILED(createCommitted(rawScarlettDev, &defHeap, D3D12_HEAP_FLAG_NONE, &dsDesc,
                                   D3D12_RESOURCE_STATE_DEPTH_WRITE, &dsClearVal,
                                   IID_PPV_ARGS(dsTex.GetAddressOf()))) || !dsTex) {
            std::fputs("FAIL: CreateCommittedResource(RTV/DSV) failed in committed clear test\n", stderr);
            break;
        }

        D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
        rtvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        const SIZE_T rtv0 = rtvStart;
        const SIZE_T rtv1 = rtvStart + rtvStride;
        const SIZE_T dsv0 = dsvStart;
        const SIZE_T dsv1 = dsvStart + dsvStride;
        createRtv(rawScarlettDev, rtTex.Get(), &rtvDesc, {rtv0});
        createRtv(rawScarlettDev, rtNullDescTex.Get(), nullptr, {rtv1});
        createDsv(rawScarlettDev, dsTex.Get(), &dsvDesc, {dsv0});
        createDsv(rawScarlettDev, dsTex.Get(), nullptr, {dsv1});

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT colorFootprint{};
        UINT colorRows = 0u;
        UINT64 colorRowBytes = 0ull;
        UINT64 colorTotalBytes = 0ull;
        desktopDev->GetCopyableFootprints(
            &rtDesc, 0u, 1u, 0ull, &colorFootprint, &colorRows, &colorRowBytes, &colorTotalBytes);

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT depthFootprint{};
        UINT depthRows = 0u;
        UINT64 depthRowBytes = 0ull;
        UINT64 depthTotalBytes = 0ull;
        desktopDev->GetCopyableFootprints(
            &dsDesc, 0u, 1u, 0ull, &depthFootprint, &depthRows, &depthRowBytes, &depthTotalBytes);
        if (colorTotalBytes == 0ull || depthTotalBytes == 0ull) {
            std::fputs("FAIL: GetCopyableFootprints returned 0 in committed clear test\n", stderr);
            break;
        }

        D3D12_HEAP_PROPERTIES rbHeap{};
        rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
        rbHeap.CreationNodeMask = 1u;
        rbHeap.VisibleNodeMask = 1u;
        auto makeReadbackBuf = [&](UINT64 bytes, ComPtr<ID3D12Resource>& outBuf) -> bool {
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = bytes;
            bd.Height = 1u;
            bd.DepthOrArraySize = 1u;
            bd.MipLevels = 1u;
            bd.Format = DXGI_FORMAT_UNKNOWN;
            bd.SampleDesc = {1u, 0u};
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            return SUCCEEDED(createCommitted(rawScarlettDev, &rbHeap, D3D12_HEAP_FLAG_NONE, &bd,
                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(outBuf.GetAddressOf()))) && outBuf != nullptr;
        };
        ComPtr<ID3D12Resource> rbColor0;
        ComPtr<ID3D12Resource> rbColor1;
        ComPtr<ID3D12Resource> rbDepth;
        if (!makeReadbackBuf(colorTotalBytes, rbColor0) ||
            !makeReadbackBuf(colorTotalBytes, rbColor1) ||
            !makeReadbackBuf(depthTotalBytes, rbDepth)) {
            std::fputs("FAIL: failed to create readback buffers in committed clear test\n", stderr);
            break;
        }

        const ScarlettCommandListDesc listDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 6u, 1u, 0u};
        void* rawList = nullptr;
        if (FAILED(createListX(rawScarlettDev, &listDesc, alloc.Get(), nullptr,
                               __uuidof(ID3D12GraphicsCommandList), &rawList)) || !rawList) {
            std::fputs("FAIL: CreateCommandListX failed in committed clear test\n", stderr);
            break;
        }
        const FARPROC* clVt = *static_cast<const FARPROC* const*>(rawList);
        const auto clRelease = std::bit_cast<ReleaseFn>(clVt[2]);
        const auto clClose = std::bit_cast<CloseFn>(clVt[0x48 / sizeof(FARPROC)]);
        const auto clReset = std::bit_cast<ResetListFn>(clVt[0x50 / sizeof(FARPROC)]);
        const auto clCopyTex = std::bit_cast<CopyTexFn>(clVt[0x80 / sizeof(FARPROC)]);
        const auto clBarrier = std::bit_cast<BarrierFn>(clVt[0xD0 / sizeof(FARPROC)]);
        const auto clClearDsv = std::bit_cast<ClearDsvFn>(clVt[0x198 / sizeof(FARPROC)]);
        const auto clClearRtv = std::bit_cast<ClearRtvFn>(clVt[0x1A0 / sizeof(FARPROC)]);
        using ResolveFn = void (STDMETHODCALLTYPE*)(
            void*, ID3D12Resource*, UINT, ID3D12Resource*, UINT, DXGI_FORMAT);
        const auto clResolve = std::bit_cast<ResolveFn>(clVt[0x98 / sizeof(FARPROC)]);

        ComPtr<ID3D12Fence> fence;
        HANDLE fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!fenceEvent ||
            FAILED(desktopDev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
            if (fenceEvent) {
                CloseHandle(fenceEvent);
            }
            clRelease(rawList);
            std::fputs("FAIL: failed to create fence/event in committed clear test\n", stderr);
            break;
        }

        auto executeAndWait = [&](UINT64 fenceVal) -> bool {
            ID3D12CommandList* batch[1]{static_cast<ID3D12CommandList*>(rawList)};
            execLists(queueUnk.Get(), 1u, batch);
            return SUCCEEDED(signalQ(queueUnk.Get(), fence.Get(), fenceVal)) &&
                   SUCCEEDED(fence->SetEventOnCompletion(fenceVal, fenceEvent)) &&
                   WaitForSingleObject(fenceEvent, 10000u) == WAIT_OBJECT_0;
        };

        auto verifyRgba8Readback = [&](ID3D12Resource* rb, const uint8_t expected[4], const char* tag) -> bool {
            void* mapped = nullptr;
            const D3D12_RANGE readRange{0u, static_cast<SIZE_T>(colorTotalBytes)};
            const D3D12_RANGE emptyWrite{0u, 0u};
            if (FAILED(rb->Map(0u, &readRange, &mapped)) || !mapped) {
                std::fprintf(stderr, "FAIL: Map(%s) failed in committed clear test\n", tag);
                return false;
            }
            const auto* bytes = static_cast<const uint8_t*>(mapped);
            bool ok = true;
            for (UINT y = 0u; y < kTexSize && ok; ++y) {
                for (UINT x = 0u; x < kTexSize; ++x) {
                    const uint8_t* px = bytes + static_cast<SIZE_T>(y) * colorFootprint.Footprint.RowPitch +
                                        static_cast<SIZE_T>(x) * 4u;
                    if (px[0] != expected[0] || px[1] != expected[1] ||
                        px[2] != expected[2] || px[3] != expected[3]) {
                        std::fprintf(stderr,
                                     "FAIL: %s pixel (%u,%u) mismatch got=(%u,%u,%u,%u) exp=(%u,%u,%u,%u)\n",
                                     tag, x, y, px[0], px[1], px[2], px[3],
                                     expected[0], expected[1], expected[2], expected[3]);
                        ok = false;
                        break;
                    }
                }
            }
            rb->Unmap(0u, &emptyWrite);
            return ok;
        };

        auto verifyDepth32Readback = [&](ID3D12Resource* rb, float expectedDepth, const char* tag) -> bool {
            void* mapped = nullptr;
            const D3D12_RANGE readRange{0u, static_cast<SIZE_T>(depthTotalBytes)};
            const D3D12_RANGE emptyWrite{0u, 0u};
            if (FAILED(rb->Map(0u, &readRange, &mapped)) || !mapped) {
                std::fprintf(stderr, "FAIL: Map(%s) failed in committed clear test\n", tag);
                return false;
            }
            const auto* bytes = static_cast<const uint8_t*>(mapped);
            bool ok = true;
            for (UINT y = 0u; y < kTexSize && ok; ++y) {
                for (UINT x = 0u; x < kTexSize; ++x) {
                    float actualDepth = 0.0f;
                    std::memcpy(&actualDepth,
                                bytes + static_cast<SIZE_T>(y) * depthFootprint.Footprint.RowPitch +
                                    static_cast<SIZE_T>(x) * sizeof(float),
                                sizeof(float));
                    if (actualDepth != expectedDepth) {
                        std::fprintf(stderr, "FAIL: %s depth (%u,%u) mismatch got=%.6f exp=%.6f\n",
                                     tag, x, y, actualDepth, expectedDepth);
                        ok = false;
                        break;
                    }
                }
            }
            rb->Unmap(0u, &emptyWrite);
            return ok;
        };

        // Frame 1: explicit title transitions + ClearRenderTargetView + ClearDepthStencilView + CopyTextureRegion.
        constexpr uint8_t kClearNullRgba[4]{0x12u, 0x34u, 0x56u, 0xFFu};
        constexpr float kClearNullColor[4]{
            static_cast<float>(kClearNullRgba[0]) / 255.0f,
            static_cast<float>(kClearNullRgba[1]) / 255.0f,
            static_cast<float>(kClearNullRgba[2]) / 255.0f,
            static_cast<float>(kClearNullRgba[3]) / 255.0f};
        D3D12_RESOURCE_BARRIER toWrite[2]{};
        toWrite[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toWrite[0].Transition = {
            rtTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET};
        toWrite[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toWrite[1].Transition = {
            dsTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE};
        clBarrier(rawList, 2u, toWrite);
        clClearRtv(rawList, rtv0, kClear1Color, 0u, nullptr);
        clClearRtv(rawList, rtv1, kClearNullColor, 0u, nullptr);
        clClearDsv(rawList, dsv0, D3D12_CLEAR_FLAG_DEPTH, 0.75f, 0u, 0u, nullptr);

        D3D12_RESOURCE_BARRIER toCopy[2]{};
        toCopy[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy[0].Transition = {
            rtTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
        toCopy[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy[1].Transition = {
            dsTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE};
        clBarrier(rawList, 2u, toCopy);

        auto copySub0ToBuf = [&](ID3D12Resource* dstBuf, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp,
                                 ID3D12Resource* srcTex) {
            D3D12_TEXTURE_COPY_LOCATION dstLoc{};
            dstLoc.pResource = dstBuf;
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dstLoc.PlacedFootprint = fp;
            D3D12_TEXTURE_COPY_LOCATION srcLoc{};
            srcLoc.pResource = srcTex;
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            srcLoc.SubresourceIndex = 0u;
            clCopyTex(rawList, &dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
        };
        copySub0ToBuf(rbColor0.Get(), colorFootprint, rtTex.Get());
        copySub0ToBuf(rbColor1.Get(), colorFootprint, rtNullDescTex.Get());
        copySub0ToBuf(rbDepth.Get(), depthFootprint, dsTex.Get());

        D3D12_RESOURCE_BARRIER toCommon[2]{};
        toCommon[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCommon[0].Transition = {
            rtTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON};
        toCommon[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCommon[1].Transition = {
            dsTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON};
        clBarrier(rawList, 2u, toCommon);

        const HRESULT close1Hr = clClose(rawList);
        if (close1Hr != S_OK) {
            std::fprintf(stderr, "FAIL: committed RTV/DSV Frame 1 Close returned 0x%08lX (expected S_OK)\n",
                         close1Hr);
            CloseHandle(fenceEvent);
            clRelease(rawList);
            break;
        }
        bool runOk = executeAndWait(1ull) &&
            verifyRgba8Readback(rbColor0.Get(), kClear1Rgba, "frame1-rtv0") &&
            verifyRgba8Readback(rbColor1.Get(), kClearNullRgba, "frame1-rtv1-nulldesc") &&
            verifyDepth32Readback(rbDepth.Get(), 0.75f, "frame1-dsv0");

        // Frame 2: reset and clear again without manual barriers to prove COMMON resting invariant.
        if (runOk) {
            constexpr uint8_t kClear2Rgba[4]{0xAAu, 0x55u, 0x11u, 0xFFu};
            constexpr float kClear2Color[4]{
                static_cast<float>(kClear2Rgba[0]) / 255.0f,
                static_cast<float>(kClear2Rgba[1]) / 255.0f,
                static_cast<float>(kClear2Rgba[2]) / 255.0f,
                static_cast<float>(kClear2Rgba[3]) / 255.0f};
            const HRESULT resetAllocHr = alloc->Reset();
            const HRESULT resetListHr = SUCCEEDED(resetAllocHr) ? clReset(rawList, alloc.Get(), nullptr) : resetAllocHr;
            if (FAILED(resetListHr)) {
                std::fprintf(stderr, "FAIL: committed clear test Frame 2 Reset failed (0x%08lX)\n", resetListHr);
                runOk = false;
            } else {
                clClearRtv(rawList, rtv0, kClear2Color, 0u, nullptr);
                clClearDsv(rawList, dsv1, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
                           0.25f, 0u, 0u, nullptr);
                copySub0ToBuf(rbColor0.Get(), colorFootprint, rtTex.Get());
                copySub0ToBuf(rbDepth.Get(), depthFootprint, dsTex.Get());
                const HRESULT close2Hr = clClose(rawList);
                if (close2Hr != S_OK) {
                    std::fprintf(stderr, "FAIL: committed RTV/DSV Frame 2 Close returned 0x%08lX (expected S_OK)\n",
                                 close2Hr);
                    runOk = false;
                } else {
                    runOk = executeAndWait(2ull) &&
                        verifyRgba8Readback(rbColor0.Get(), kClear2Rgba, "frame2-rtv0") &&
                        verifyDepth32Readback(rbDepth.Get(), 0.25f, "frame2-dsv1-nulldesc");
                }
            }
        }

        if (runOk) {
            runOk = [&]() {
                D3D12_RESOURCE_DESC ds24Desc = dsDesc;
                ds24Desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
                ComPtr<ID3D12Resource> ds24;
                if (FAILED(createCommitted(rawScarlettDev, &defHeap, D3D12_HEAP_FLAG_NONE, &ds24Desc,
                                           D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&ds24))) || !ds24) {
                    std::fputs("FAIL: D24S8 clear flag test resource creation\n", stderr);
                    return false;
                }
                D3D12_DEPTH_STENCIL_VIEW_DESC ds24View = dsvDesc;
                ds24View.Format = ds24Desc.Format;
                const SIZE_T ds24Writable = dsvStart + 2u * dsvStride;
                const SIZE_T ds24ReadOnlyDepth = ds24Writable + dsvStride;
                const SIZE_T ds24ReadOnlyStencil = ds24ReadOnlyDepth + dsvStride;
                createDsv(rawScarlettDev, ds24.Get(), &ds24View, {ds24Writable});
                ds24View.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
                createDsv(rawScarlettDev, ds24.Get(), &ds24View, {ds24ReadOnlyDepth});
                ds24View.Flags = D3D12_DSV_FLAG_READ_ONLY_STENCIL;
                createDsv(rawScarlettDev, ds24.Get(), &ds24View, {ds24ReadOnlyStencil});

                ComPtr<ID3D12Resource> nativeDs24;
                if (!pc_compat::UnwrapScarlettNativeResource(ds24.Get(), nativeDs24)) return false;
                const auto nativeDs24Desc = nativeDs24->GetDesc();
                D3D12_PLACED_SUBRESOURCE_FOOTPRINT planeFootprints[2]{};
                UINT64 planeBytes[2]{};
                ComPtr<ID3D12Resource> planeBuffers[2];
                ComPtr<ID3D12Resource> titlePlaneBuffers[2];
                for (UINT plane = 0u; plane < 2u; ++plane) {
                    desktopDev->GetCopyableFootprints(
                        &nativeDs24Desc, plane, 1u, 0ull, &planeFootprints[plane], nullptr, nullptr, &planeBytes[plane]);
                    if (planeBytes[plane] == 0ull || FAILED(pc_compat::test_fixtures::CreateCommittedBuffer(
                            desktopDev.Get(), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                            planeBytes[plane], planeBuffers[plane])) ||
                        FAILED(pc_compat::test_fixtures::CreateCommittedBuffer(
                            desktopDev.Get(), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                            planeBytes[plane], titlePlaneBuffers[plane]))) {
                        std::fputs("FAIL: D24S8 clear flag test readback creation\n", stderr);
                        return false;
                    }
                }
                if (FAILED(alloc->Reset()) || FAILED(clReset(rawList, alloc.Get(), nullptr))) {
                    std::fputs("FAIL: D24S8 clear flag test reset\n", stderr);
                    return false;
                }
                const auto transition = [&](UINT subresource, D3D12_RESOURCE_STATES before,
                                            D3D12_RESOURCE_STATES after) {
                    D3D12_RESOURCE_BARRIER barrier{};
                    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    barrier.Transition = {ds24.Get(), subresource, before, after};
                    clBarrier(rawList, 1u, &barrier);
                };
                const auto both = D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL;
                transition(D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
                           D3D12_RESOURCE_STATE_DEPTH_WRITE);
                clClearDsv(rawList, ds24Writable, both, 0.25f, 0x37u, 0u, nullptr);
                transition(0u, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_DEPTH_READ);
                clClearDsv(rawList, ds24ReadOnlyDepth, both, 0.75f, 0xA5u, 0u, nullptr);
                transition(0u, D3D12_RESOURCE_STATE_DEPTH_READ, D3D12_RESOURCE_STATE_COMMON);
                transition(1u, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);
                const HRESULT clearClose = clClose(rawList);
                if (clearClose != S_OK || !executeAndWait(3ull)) {
                    std::fprintf(stderr, "FAIL: D24S8 mixed clear list Close=0x%08lX or fence wait failed\n",
                                 static_cast<unsigned long>(clearClose));
                    return false;
                }

                // Observe the title clear with an independent native readback.
                // The SDK's D24S8 footprints use separate depth and stencil formats.
                pc_compat::test_fixtures::CommandQueueFixture readback;
                if (FAILED(readback.Initialize(desktopDev.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT, false))) {
                    std::fputs("FAIL: native D24S8 readback queue initialization\n", stderr);
                    return false;
                }
                const auto toCopy = pc_compat::test_fixtures::TransitionBarrier(
                    nativeDs24.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                readback.List()->ResourceBarrier(1u, &toCopy);
                for (UINT plane = 0u; plane < 2u; ++plane) {
                    D3D12_TEXTURE_COPY_LOCATION dst{};
                    dst.pResource = planeBuffers[plane].Get();
                    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    dst.PlacedFootprint = planeFootprints[plane];
                    D3D12_TEXTURE_COPY_LOCATION src{};
                    src.pResource = nativeDs24.Get();
                    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    src.SubresourceIndex = plane;
                    readback.List()->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
                }
                const auto toCommon = pc_compat::test_fixtures::TransitionBarrier(
                    nativeDs24.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                readback.List()->ResourceBarrier(1u, &toCommon);
                const HRESULT readbackHr = readback.SubmitAndWait();
                if (FAILED(readbackHr)) {
                    std::fprintf(stderr, "FAIL: native D24S8 readback completed with 0x%08lX\n",
                                 static_cast<unsigned long>(readbackHr));
                    return false;
                }
                const auto verifyPlane = [&](ID3D12Resource& readbackBuffer, UINT plane, const char* tag) {
                    void* pixels = nullptr;
                    const D3D12_RANGE readRange{0u, static_cast<SIZE_T>(planeBytes[plane])};
                    constexpr D3D12_RANGE unmapRange{};
                    if (FAILED(readbackBuffer.Map(0u, &readRange, &pixels)) || !pixels) return false;
                    bool exact = true;
                    for (UINT y = 0u; y < kTexSize && exact; ++y) {
                        const auto* row = static_cast<const uint8_t*>(pixels) +
                                          SIZE_T{y} * planeFootprints[plane].Footprint.RowPitch;
                        for (UINT x = 0u; x < kTexSize && exact; ++x) {
                            if (plane == 0u) {
                                UINT packedDepth = 0u;
                                std::memcpy(&packedDepth, row + x * sizeof(packedDepth), sizeof(packedDepth));
                                exact = (packedDepth & 0x00FFFFFFu) == 0x00400000u;
                            } else {
                                exact = row[x] == 0xA5u;
                            }
                        }
                    }
                    readbackBuffer.Unmap(0u, &unmapRange);
                    if (!exact) {
                        std::fprintf(stderr, "FAIL: %s produced the wrong D24S8 plane %u\n", tag, plane);
                    }
                    return exact;
                };
                if (!verifyPlane(*planeBuffers[0].Get(), 0u, "native readback") ||
                    !verifyPlane(*planeBuffers[1].Get(), 1u, "native readback")) {
                    return false;
                }

                using CopyTexFlagsFn = void (STDMETHODCALLTYPE*)(
                    void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                    const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*, UINT);
                const auto clCopyTexFlags = std::bit_cast<CopyTexFlagsFn>(clVt[0x2A8 / sizeof(FARPROC)]);
                if (FAILED(alloc->Reset()) || FAILED(clReset(rawList, alloc.Get(), nullptr))) return false;
                transition(D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                           D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION titleSrc{};
                titleSrc.pResource = ds24.Get();
                titleSrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                D3D12_TEXTURE_COPY_LOCATION titleDst{};
                titleDst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                for (UINT plane = 0u; plane < 2u; ++plane) {
                    titleSrc.SubresourceIndex = plane;
                    titleDst.pResource = titlePlaneBuffers[plane].Get();
                    titleDst.PlacedFootprint = planeFootprints[plane];
                    if (plane == 0u) {
                        clCopyTex(rawList, &titleDst, 0u, 0u, 0u, &titleSrc, nullptr);
                    } else {
                        clCopyTexFlags(rawList, &titleDst, 0u, 0u, 0u, &titleSrc, nullptr, 0u);
                    }
                }
                transition(D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                           D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                const HRESULT planeClose = clClose(rawList);
                if (FAILED(planeClose) || !executeAndWait(4ull) ||
                    !verifyPlane(*titlePlaneBuffers[0].Get(), 0u, "Scarlett 0x80") ||
                    !verifyPlane(*titlePlaneBuffers[1].Get(), 1u, "Scarlett 0x2A8")) {
                    std::fprintf(stderr, "FAIL: Scarlett D24S8 plane copy Close=0x%08lX or readback failed\n",
                                 static_cast<unsigned long>(planeClose));
                    return false;
                }

                // Keep the stencil footprint and select depth. The invalid copy
                // must fail Close without ever reaching the native Debug Layer.
                ComPtr<IUnknown> invalidPlaneList;
                if (FAILED(createListX(rawScarlettDev, &listDesc, alloc.Get(), nullptr,
                        __uuidof(ID3D12GraphicsCommandList),
                        reinterpret_cast<void**>(invalidPlaneList.GetAddressOf()))) || !invalidPlaneList) {
                    return false;
                }
                titleSrc.SubresourceIndex = 0u;
                clCopyTex(invalidPlaneList.Get(), &titleDst, 0u, 0u, 0u, &titleSrc, nullptr);
                const HRESULT invalidPlaneClose = clClose(invalidPlaneList.Get());
                if (invalidPlaneClose != E_INVALIDARG) {
                    std::fprintf(stderr, "FAIL: D24S8 copy with the wrong plane footprint returned 0x%08lX\n",
                                 static_cast<unsigned long>(invalidPlaneClose));
                    return false;
                }
                const struct {
                    SIZE_T handle;
                    D3D12_CLEAR_FLAGS flags;
                } noWritableAspect[]{
                    {dsv0, static_cast<D3D12_CLEAR_FLAGS>(0u)},
                    {dsv0, static_cast<D3D12_CLEAR_FLAGS>(4u)},
                    {dsv0, D3D12_CLEAR_FLAG_STENCIL},
                    {ds24ReadOnlyDepth, D3D12_CLEAR_FLAG_DEPTH},
                    {ds24ReadOnlyStencil, D3D12_CLEAR_FLAG_STENCIL},
                };
                // Each bad clear gets a fresh list and is never submitted.
                for (const auto& rejected : noWritableAspect) {
                    ComPtr<IUnknown> invalidList;
                    if (FAILED(createListX(rawScarlettDev, &listDesc, alloc.Get(), nullptr,
                            __uuidof(ID3D12GraphicsCommandList),
                            reinterpret_cast<void**>(invalidList.GetAddressOf()))) || !invalidList) return false;
                    clClearDsv(invalidList.Get(), rejected.handle, rejected.flags, 0.5f, 0u, 0u, nullptr);
                    const HRESULT result = clClose(invalidList.Get());
                    if (result != E_INVALIDARG) {
                        std::fprintf(stderr, "FAIL: clear with no writable aspect returned 0x%08lX\n", result);
                        return false;
                    }
                }
                std::printf("PASS: mixed DSV clear and Scarlett D24S8 plane copies matched native readback;"
                            " invalid clears and the wrong plane failed Close (footprint formats %u/%u)\n",
                            static_cast<unsigned>(planeFootprints[0].Footprint.Format),
                            static_cast<unsigned>(planeFootprints[1].Footprint.Format));
                return true;
            }();
        }

        if (runOk) {
            // Exercise the published ResolveSubresourceX slot with a real multisampled source.
            runOk = [&]() {
                D3D12_RESOURCE_DESC msaaDesc = rtDesc;
                msaaDesc.SampleDesc = {4u, 0u};
                D3D12_RESOURCE_DESC incompatibleDesc = rtDesc;
                incompatibleDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                ComPtr<ID3D12Resource> msaaSrc, incompatibleDst;
                if (FAILED(createCommitted(rawScarlettDev, &defHeap, D3D12_HEAP_FLAG_NONE, &msaaDesc,
                                           D3D12_RESOURCE_STATE_COMMON, nullptr,
                                           IID_PPV_ARGS(msaaSrc.GetAddressOf()))) || !msaaSrc ||
                    FAILED(desktopDev->CreateCommittedResource(
                        &defHeap, D3D12_HEAP_FLAG_NONE, &incompatibleDesc,
                        D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr,
                        IID_PPV_ARGS(incompatibleDst.GetAddressOf()))) || !incompatibleDst) {
                    std::fputs("FAIL: MSAA resolve test resource creation\n", stderr);
                    return false;
                }
                const SIZE_T msaaRtv = rtvStart + 2u * rtvStride;
                D3D12_RENDER_TARGET_VIEW_DESC msaaRtvDesc{};
                msaaRtvDesc.Format = rtDesc.Format;
                msaaRtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
                createRtv(rawScarlettDev, msaaSrc.Get(), &msaaRtvDesc, {msaaRtv});
                if (FAILED(alloc->Reset()) || FAILED(clReset(rawList, alloc.Get(), nullptr))) {
                    std::fputs("FAIL: compatible MSAA resolve test reset\n", stderr);
                    return false;
                }
                auto transition = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                      D3D12_RESOURCE_STATES after) {
                    const auto barrier = pc_compat::test_fixtures::TransitionBarrier(resource, before, after);
                    clBarrier(rawList, 1u, &barrier);
                };
                transition(msaaSrc.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
                clClearRtv(rawList, msaaRtv, kClear1Color, 0u, nullptr);
                transition(msaaSrc.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
                transition(rtTex.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RESOLVE_DEST);
                clResolve(rawList, rtTex.Get(), 0u, msaaSrc.Get(), 0u, rtDesc.Format);
                transition(rtTex.Get(), D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
                copySub0ToBuf(rbColor0.Get(), colorFootprint, rtTex.Get());
                transition(rtTex.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                if (clClose(rawList) != S_OK || !executeAndWait(5ull) ||
                    !verifyRgba8Readback(rbColor0.Get(), kClear1Rgba, "compatible-msaa-resolve")) {
                    std::fputs("FAIL: compatible MSAA resolve readback\n", stderr);
                    return false;
                }
                if (FAILED(alloc->Reset()) || FAILED(clReset(rawList, alloc.Get(), nullptr))) {
                    std::fputs("FAIL: incompatible MSAA resolve test reset\n", stderr);
                    return false;
                }
                // Keep all resource states and shapes valid. Only the host format pair is
                // incompatible, and the rejected recording must never reach the queue.
                clResolve(rawList, incompatibleDst.Get(), 0u, msaaSrc.Get(), 0u, rtDesc.Format);
                const HRESULT rejectedHr = clClose(rawList);
                if (rejectedHr != DXGI_ERROR_UNSUPPORTED) {
                    std::fprintf(stderr, "FAIL: incompatible MSAA resolve Close returned 0x%08lX\n", rejectedHr);
                    return false;
                }
                std::puts("PASS: compatible Scarlett MSAA resolve pixels and incompatible format Close rejection");
                return true;
            }();
        }
        CloseHandle(fenceEvent);
        clRelease(rawList);

        // Release committed RT/DS wrappers while descriptor heaps remain alive to verify
        // ScarlettResource destroy hooks purge descriptor ClearMetadata without leaking.
        const ULONG rtRem = rtTex.Reset();
        const ULONG rtNullRem = rtNullDescTex.Reset();
        const ULONG dsRem = dsTex.Reset();
        if (rtRem != 0u || rtNullRem != 0u || dsRem != 0u) {
            std::fprintf(stderr, "FAIL: committed RT/DS leaked on release (rt=%lu rtNull=%lu ds=%lu)\n",
                         rtRem, rtNullRem, dsRem);
            runOk = false;
        }

        UINT errorCount = 0u;
        const UINT64 numMsgs = infoQueue->GetNumStoredMessages();
        for (UINT64 i = 0ull; i < numMsgs; ++i) {
            SIZE_T msgLen = 0u;
            if (FAILED(infoQueue->GetMessage(i, nullptr, &msgLen)) || msgLen == 0u) {
                continue;
            }
            std::vector<uint8_t> msgBuf(msgLen);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(msgBuf.data());
            if (FAILED(infoQueue->GetMessage(i, msg, &msgLen))) {
                continue;
            }
            if (msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
                ++errorCount;
                std::fprintf(stderr, "D3D12_ERROR(committed-clear) id=%d: %s\n",
                             static_cast<int>(msg->ID),
                             msg->pDescription ? msg->pDescription : "(null)");
            }
        }
        if (errorCount != 0u) {
            std::fprintf(stderr, "FAIL: D3D12 Debug Layer reported %u error(s) in committed clear test\n",
                         errorCount);
            break;
        }
        passed = runOk;
    } while (false);

    const ULONG devRem = devRelease(rawScarlettDev);
    debugController.Reset();
    FreeLibrary(d3d12Mod);
    if (devRem != 0u) {
        std::fprintf(stderr, "FAIL: committed clear test Scarlett device leaked (refcount=%lu)\n", devRem);
        return false;
    }
    if (passed) {
        std::puts("PASS: Scarlett committed R8G8B8A8_UNORM RTV + D32_FLOAT DSV Clear/Copy/Close/Reset passed with 0 D3D12 Debug Layer errors and exact color/depth readback");
    }
    return passed;
}

struct ScarlettQueueFixture {
    ID3D12Device* desktop = nullptr;
    void* scarlett = nullptr;
    const FARPROC* vtable = nullptr;
    ComPtr<IUnknown> directQueue;
    ComPtr<IUnknown> computeQueue;

    bool EnsureInitialized(const LoadedExports& api)
    {
        if (desktop && scarlett && vtable && directQueue && computeQueue) {
            return true;
        }
        D3D12XBOX_CREATE_DEVICE_PARAMETERS desktopParams{};
        desktopParams.Version = D3D12_SDK_VERSION;
        desktopParams.GraphicsCommandQueueRingSizeBytes = 1024u * 1024u;
        HRESULT hr = api.createDevice(nullptr, &desktopParams, __uuidof(ID3D12Device),
                                      reinterpret_cast<void**>(&desktop));
        if (FAILED(hr) || !desktop) {
            std::fprintf(stderr, "FAIL: fixture Desktop ID3D12Device creation failed (0x%08lX)\n", hr);
            return false;
        }
        D3D12XBOX_CREATE_DEVICE_PARAMETERS scarlettParams{};
        scarlettParams.Version = D3D12XBOX_SCARLETT_CREATE_VERSION;
        scarlettParams.GraphicsCommandQueueRingSizeBytes = 1024u * 1024u;
        hr = api.createDevice(nullptr, &scarlettParams, __uuidof(ID3D12Device11), &scarlett);
        if (FAILED(hr) || !scarlett) {
            std::fprintf(stderr, "FAIL: fixture Scarlett ID3D12Device11 creation failed (0x%08lX)\n", hr);
            desktop->Release();
            desktop = nullptr;
            return false;
        }
        vtable = *static_cast<const FARPROC* const*>(scarlett);

        using CreateComputeQueue = HRESULT (STDMETHODCALLTYPE*)(void*, const ScarlettCommandQueueDesc*, REFIID, void**);
        using CreateDirectQueue = HRESULT (STDMETHODCALLTYPE*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
        const auto createCompute = std::bit_cast<CreateComputeQueue>(vtable[0x180 / sizeof(FARPROC)]);
        const auto createDirect = std::bit_cast<CreateDirectQueue>(vtable[0x40 / sizeof(FARPROC)]);
        const ScarlettCommandQueueDesc computeDesc{D3D12_COMMAND_LIST_TYPE_COMPUTE, D3D12_COMMAND_QUEUE_FLAG_NONE, 3, 0};
        const D3D12_COMMAND_QUEUE_DESC directDesc{};
        if (FAILED(createCompute(scarlett, &computeDesc, __uuidof(ID3D12CommandQueue),
                                 reinterpret_cast<void**>(computeQueue.GetAddressOf()))) || !computeQueue ||
            FAILED(createDirect(scarlett, &directDesc, __uuidof(ID3D12CommandQueue),
                                reinterpret_cast<void**>(directQueue.GetAddressOf()))) || !directQueue) {
            std::fputs("FAIL: fixture queue creation failed\n", stderr);
            (void)Teardown();
            return false;
        }
        return true;
    }

    bool Active() const noexcept {
        return desktop != nullptr || scarlett != nullptr || directQueue != nullptr || computeQueue != nullptr;
    }

    bool Teardown()
    {
        bool clean = true;
        directQueue.Reset();
        computeQueue.Reset();
        if (scarlett) {
            using Release = ULONG (STDMETHODCALLTYPE*)(void*);
            const auto release = std::bit_cast<Release>(vtable[2]);
            const ULONG rem = release(scarlett);
            if (rem != 0u) {
                std::fprintf(stderr, "FAIL: fixture Scarlett ID3D12Device11 leaked (refcount=%lu)\n", rem);
                clean = false;
            }
            scarlett = nullptr;
            vtable = nullptr;
        }
        if (desktop) {
            const ULONG rem = desktop->Release();
            if (rem != 0u) {
                std::fprintf(stderr, "FAIL: fixture Desktop ID3D12Device leaked (refcount=%lu)\n", rem);
                clean = false;
            }
            desktop = nullptr;
        }
        return clean;
    }
};

struct TestRunState {
    HMODULE dll = nullptr;
    LoadedExports api{};
    bool exportsReady = false;
    bool vmReady = false;
    D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS expectedVm{};
    ComPtr<ID3DBlob> sanitizedRootSigBlob;
    ScarlettQueueFixture queueFixture{};

    bool EnsureVmParams()
    {
        if (vmReady) return true;
        if (!TestVirtualMemoryConfig(api, expectedVm)) return false;
        vmReady = true;
        return true;
    }

    bool EnsureRootSig()
    {
        if (sanitizedRootSigBlob) return true;
        return TestRootSignatures(api, sanitizedRootSigBlob);
    }
};

bool RunExportSurface(TestRunState& s)
{
    if (!s.exportsReady) return false;
    // Retired private host commands must not be discoverable through the DLL.
    for (const char* name : {"BoxPcXsPrewarmComputeV1", "BoxPcXsPrewarmGraphicsV1",
                             "BoxPcXsListPrewarmPackV1", "BoxPcXsIsMenuPrewarmHoldingInputV1"}) {
        if (GetProcAddress(s.dll, name)) return false;
    }
    return true;
}

bool RunVirtualMemoryConfig(TestRunState& s)
{
    if (!TestVirtualMemoryConfig(s.api, s.expectedVm)) return false;
    s.vmReady = true;
    return true;
}

bool RunRootSignatures(TestRunState& s)
{
    return TestRootSignatures(s.api, s.sanitizedRootSigBlob);
}

bool RunXboxCreateDevice(TestRunState& s)
{
    if (!s.EnsureVmParams() || !s.EnsureRootSig()) return false;
    return TestXboxCreateDevice(s.api, s.expectedVm, s.sanitizedRootSigBlob.Get());
}

bool RunScarlettDeviceAbi(TestRunState& s)
{
    return TestScarlettDeviceAbi(s.api);
}

bool RunScarlettCommandObjects(TestRunState& s)
{
    if (!s.queueFixture.EnsureInitialized(s.api)) return false;
    return TestScarlettCommandObjects(s.queueFixture.scarlett, s.queueFixture.desktop, s.queueFixture.vtable);
}

bool RunScarlettFenceHeldRecording(TestRunState& s)
{
    if (!s.queueFixture.EnsureInitialized(s.api)) return false;
    return TestScarlettFenceHeldRecordingGeneration(
        s.queueFixture.scarlett, s.queueFixture.desktop, s.queueFixture.vtable, s.queueFixture.directQueue.Get());
}

bool RunScarlettFutureFenceProducer(TestRunState& s)
{
    if (!s.queueFixture.EnsureInitialized(s.api)) return false;
    return TestScarlettFutureFenceProducer(
        s.queueFixture.scarlett, s.queueFixture.desktop, s.queueFixture.vtable,
        s.queueFixture.directQueue.Get(), s.queueFixture.computeQueue.Get());
}

bool RunScarlettDelayedValueProducer(TestRunState& s)
{
    if (!s.queueFixture.EnsureInitialized(s.api)) return false;
    return TestScarlettDelayedValueProducer(
        s.queueFixture.scarlett, s.queueFixture.desktop, s.queueFixture.vtable,
        s.queueFixture.directQueue.Get(), s.queueFixture.computeQueue.Get());
}

bool RunScarlettInterleavedComputeDirect(TestRunState& s)
{
    if (!s.queueFixture.EnsureInitialized(s.api)) return false;
    return TestScarlettInterleavedValueSegments(
        s.queueFixture.scarlett, s.queueFixture.desktop, s.queueFixture.vtable,
        s.queueFixture.computeQueue.Get(), s.queueFixture.directQueue.Get(),
        D3D12_COMMAND_LIST_TYPE_COMPUTE, D3D12_COMMAND_LIST_TYPE_DIRECT);
}

bool RunScarlettInterleavedDirectCompute(TestRunState& s)
{
    if (!s.queueFixture.EnsureInitialized(s.api)) return false;
    return TestScarlettInterleavedValueSegments(
        s.queueFixture.scarlett, s.queueFixture.desktop, s.queueFixture.vtable,
        s.queueFixture.directQueue.Get(), s.queueFixture.computeQueue.Get(),
        D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE);
}

bool RunScarlettUnwrappedPrivateDataValueSplit(TestRunState& s)
{
    if (!s.queueFixture.EnsureInitialized(s.api)) return false;
    return TestScarlettUnwrappedAndPrivateDataValueSplit(
        s.queueFixture.scarlett, s.queueFixture.desktop, s.queueFixture.vtable,
        s.queueFixture.directQueue.Get(), s.queueFixture.computeQueue.Get());
}

bool RunScarlettLazyObjectMetadata(TestRunState& s)
{
    if (!s.queueFixture.EnsureInitialized(s.api)) return false;
    using CreatePlaced = HRESULT (STDMETHODCALLTYPE*)(void*, D3D12_GPU_VIRTUAL_ADDRESS,
        const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    using CreateHeap = HRESULT (STDMETHODCALLTYPE*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
    const auto createPlaced = std::bit_cast<CreatePlaced>(s.queueFixture.vtable[0x160 / sizeof(FARPROC)]);
    const auto createHeap = std::bit_cast<CreateHeap>(s.queueFixture.vtable[0x70 / sizeof(FARPROC)]);
    const auto check = [](bool condition, const char* step) {
        if (!condition) std::fprintf(stderr, "FAIL: wrapper metadata: %s\n", step);
        return condition;
    };

    const auto releaseBacking = [](void* address) { VirtualFree(address, 0u, MEM_RELEASE); };
    std::unique_ptr<void, decltype(releaseBacking)> backing(
        VirtualAlloc(nullptr, 64u * 1024u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), releaseBacking);
    if (!check(backing != nullptr, "allocate title texture backing")) return false;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = 64u;
    desc.Height = 64u;
    desc.DepthOrArraySize = desc.MipLevels = 1u;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1u;
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    heapDesc.NumDescriptors = 8u;

    // A native fence supplies an observable COM lifetime for both wrappers.
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12Resource> texture;
    ComPtr<ID3D12DescriptorHeap> heap;
    if (!check(SUCCEEDED(s.queueFixture.desktop->CreateFence(0u, D3D12_FENCE_FLAG_NONE,
                       IID_PPV_ARGS(fence.GetAddressOf()))), "create private-data interface") ||
        !check(SUCCEEDED(createPlaced(s.queueFixture.scarlett,
                       reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(backing.get()), &desc,
                       D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(texture.GetAddressOf()))),
               "create deferred placed texture") ||
        !check(SUCCEEDED(createHeap(s.queueFixture.scarlett, &heapDesc, IID_PPV_ARGS(heap.GetAddressOf()))),
               "create CPU descriptor heap")) return false;

    constexpr GUID kBlob = {0xe7c9902bu, 0xeb2eu, 0x429cu, {0xb1u, 0x3au, 0x73u, 0x6fu, 0x7eu, 0x43u, 0xe2u, 0x1fu}};
    constexpr GUID kInterface = {0xaa754da5u, 0x359du, 0x4284u, {0x8eu, 0xa2u, 0x2bu, 0x21u, 0x33u, 0x81u, 0x2cu, 0x9du}};
    constexpr GUID kName = {0x429b8c22u, 0x9188u, 0x4b0cu, {0x87u, 0x42u, 0xacu, 0xb0u, 0xbfu, 0x85u, 0xc2u, 0x00u}};
    constexpr UINT kTextureValue = 0x12345678u;
    constexpr UINT kHeapValue = 0xa5a5a5a5u;
    const auto readBlob = [&](ID3D12Object& object, UINT expected) {
        UINT value = 0u;
        UINT bytes = sizeof(value);
        return SUCCEEDED(object.GetPrivateData(kBlob, &bytes, &value)) && bytes == sizeof(value) && value == expected;
    };
    const auto readName = [&](ID3D12Object& object, const wchar_t* expected) {
        wchar_t actual[64]{};
        UINT bytes = sizeof(actual) - sizeof(wchar_t);
        return SUCCEEDED(object.GetPrivateData(kName, &bytes, actual)) && std::wcscmp(actual, expected) == 0;
    };
    const auto readInterface = [&](ID3D12Object& object) {
        ComPtr<IUnknown> result;
        UINT bytes = sizeof(IUnknown*);
        return SUCCEEDED(object.GetPrivateData(kInterface, &bytes, result.GetAddressOf())) && result.Get() == fence.Get();
    };
    const auto notFound = [](ID3D12Object& object, REFGUID key) {
        UINT bytes = 0u;
        return object.GetPrivateData(key, &bytes, nullptr) == DXGI_ERROR_NOT_FOUND;
    };
    fence->AddRef();
    const ULONG initialRefs = fence->Release();
    constexpr wchar_t kDeferredName[] = L"Deferred title texture";
    constexpr wchar_t kHeapName[] = L"CPU sampler heap";
    if (!check(SUCCEEDED(texture->SetPrivateData(kBlob, sizeof(kTextureValue), &kTextureValue)) &&
               SUCCEEDED(heap->SetPrivateData(kBlob, sizeof(kHeapValue), &kHeapValue)) &&
               readBlob(*texture.Get(), kTextureValue) && readBlob(*heap.Get(), kHeapValue), "write distinct blobs") ||
        !check(SUCCEEDED(texture->SetName(kDeferredName)) && SUCCEEDED(heap->SetName(kHeapName)) &&
               readName(*texture.Get(), kDeferredName) && readName(*heap.Get(), kHeapName), "name both wrappers") ||
        !check(SUCCEEDED(texture->SetPrivateDataInterface(kInterface, fence.Get())) &&
               SUCCEEDED(heap->SetPrivateDataInterface(kInterface, fence.Get())) &&
               readInterface(*texture.Get()) && readInterface(*heap.Get()), "store and read interface")) return false;

    UINT bytes = 0u;
    if (!check(SUCCEEDED(texture->GetPrivateData(kBlob, &bytes, nullptr)) && bytes == sizeof(UINT), "query blob size")) {
        return false;
    }
    UINT tooShort = 0xfeedbeefu;
    bytes = 1u;
    if (!check(texture->GetPrivateData(kBlob, &bytes, &tooShort) == DXGI_ERROR_MORE_DATA &&
               bytes == sizeof(UINT) && tooShort == 0xfeedbeefu, "short read preserves destination")) return false;

    // Explicit unwrap forces materialization. It receives the debug label,
    // while application metadata remains attached to the title object.
    ComPtr<ID3D12Resource> native;
    if (!check(SUCCEEDED(texture->QueryInterface(pc_compat::kScarlettNativeResourceUnwrapIid,
                   reinterpret_cast<void**>(native.GetAddressOf()))) && native, "materialize the placed texture") ||
        !check(readBlob(*texture.Get(), kTextureValue) && readInterface(*texture.Get()) &&
               readName(*texture.Get(), kDeferredName) && readName(*native.Get(), kDeferredName), "retain metadata and replay name") ||
        !check(notFound(*native.Get(), kBlob) && notFound(*native.Get(), kInterface), "keep title data off the native resource")) return false;

    constexpr wchar_t kUpdatedName[] = L"Materialized title texture";
    if (!check(SUCCEEDED(texture->SetName(kUpdatedName)) && readName(*texture.Get(), kUpdatedName) &&
               readName(*native.Get(), kUpdatedName) && readName(*heap.Get(), kHeapName), "update only the named object")) {
        return false;
    }

    // Replace and clear an interface, then release the last wrapper with an
    // outstanding entry. Keeping the native resource alive must retain no fence.
    if (!check(SUCCEEDED(heap->SetPrivateData(kInterface, sizeof(kHeapValue), &kHeapValue)) &&
               SUCCEEDED(heap->SetPrivateData(kInterface, 0u, nullptr)) && notFound(*heap.Get(), kInterface),
               "replace interface with a blob, then clear it") ||
        !check(SUCCEEDED(texture->SetPrivateData(kBlob, sizeof(kHeapValue), &kHeapValue)) &&
               readBlob(*texture.Get(), kHeapValue), "replace blob after materialization") ||
        !check(SUCCEEDED(texture->SetPrivateDataInterface(kInterface, nullptr)) && notFound(*texture.Get(), kInterface) &&
               SUCCEEDED(texture->SetPrivateDataInterface(kInterface, fence.Get())), "clear and restore interface")) return false;
    heap.Reset();
    fence->AddRef();
    if (!check(fence->Release() == initialRefs + 1u, "only the remaining wrapper retains the interface")) return false;
    texture.Reset();
    fence->AddRef();
    return check(fence->Release() == initialRefs, "final wrapper release drops the interface");
}

bool RunScarlettGpuOnlyIbv(TestRunState& s)
{
    if (!s.queueFixture.EnsureInitialized(s.api)) return false;
    return TestScarlettGpuOnlyIndexBufferView(
        s.queueFixture.scarlett, s.queueFixture.vtable, s.queueFixture.directQueue.Get());
}

bool RunScarlettPipelineStream(TestRunState& s)
{
    if (!s.EnsureRootSig() || !s.queueFixture.EnsureInitialized(s.api)) return false;
    return TestScarlettPipelineStream(
        s.queueFixture.scarlett, s.queueFixture.vtable, s.sanitizedRootSigBlob.Get(), s.api.serialize);
}

bool RunScarlettRawSamplerRangeCopy(TestRunState& s)
{
    if (!s.queueFixture.EnsureInitialized(s.api)) return false;
    void* const device = s.queueFixture.scarlett;
    const FARPROC* const table = s.queueFixture.vtable;
    using CreateHeapFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
    using CpuStartFn = SIZE_T(STDMETHODCALLTYPE*)(void*);
    using CreateSamplerFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_SAMPLER_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
    using CopyRangesFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*,
        UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE);
    using CopySimpleFn = void(STDMETHODCALLTYPE*)(void*, UINT, SIZE_T, UINT64, UINT);
    const auto createHeap = std::bit_cast<CreateHeapFn>(table[14u]);
    const auto createSampler = std::bit_cast<CreateSamplerFn>(table[22u]);
    const auto copyRanges = std::bit_cast<CopyRangesFn>(table[0xB8u / sizeof(FARPROC)]);
    const auto copySimple = std::bit_cast<CopySimpleFn>(table[0xC0u / sizeof(FARPROC)]);
    constexpr auto type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    const D3D12_DESCRIPTOR_HEAP_DESC desc{type, 8u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    ComPtr<IUnknown> source, dest;
    const auto makeHeap = [&](ComPtr<IUnknown>& heap) -> SIZE_T {
        if (FAILED(createHeap(device, &desc, __uuidof(ID3D12DescriptorHeap),
                               reinterpret_cast<void**>(heap.GetAddressOf())))) return 0u;
        const auto heapTable = *reinterpret_cast<const FARPROC* const*>(heap.Get());
        return std::bit_cast<CpuStartFn>(heapTable[9u])(heap.Get());
    };
    const SIZE_T src = makeHeap(source), dst = makeHeap(dest);
    const UINT step = s.queueFixture.desktop->GetDescriptorHandleIncrementSize(type);
    constexpr uint32_t samplerMagic = 0x534D5054u;
    if (!src || !dst || step < 16u) return false;
    const auto handleAt = [step](SIZE_T base, UINT slot) -> D3D12_CPU_DESCRIPTOR_HANDLE {
        return {base + SIZE_T{step} * slot};
    };
    const auto bytesAt = [&](SIZE_T base, UINT slot) { return reinterpret_cast<void*>(handleAt(base, slot).ptr); };
    D3D12_SAMPLER_DESC a{};
    a.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    a.AddressU = a.AddressV = a.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    a.MaxAnisotropy = 1u;
    a.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    a.MaxLOD = D3D12_FLOAT32_MAX;
    auto b = a;
    b.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    createSampler(device, &a, handleAt(src, 0u));
    createSampler(device, &b, handleAt(src, 1u));
    createSampler(device, &a, handleAt(src, 3u));
    createSampler(device, &a, handleAt(dst, 0u));
    createSampler(device, &a, handleAt(dst, 1u));
    createSampler(device, &b, handleAt(dst, 4u));
    uint32_t magic = 0u;
    std::memcpy(&magic, bytesAt(src, 0u), sizeof(magic));
    if (magic != samplerMagic || std::memcmp(bytesAt(src, 0u), bytesAt(src, 1u), step) == 0) return false;

    // Slot 2 has no prior API write. Slot 3 has a stale native sampler.
    std::memcpy(bytesAt(src, 2u), bytesAt(src, 1u), step);
    std::memcpy(bytesAt(src, 3u), bytesAt(src, 1u), step);
    const D3D12_CPU_DESCRIPTOR_HANDLE sources[]{handleAt(src, 2u), handleAt(src, 0u)};
    const UINT sourceCounts[]{2u, 1u};
    const D3D12_CPU_DESCRIPTOR_HANDLE targets[]{handleAt(dst, 0u), handleAt(dst, 1u), handleAt(dst, 4u)};
    copyRanges(device, ARRAYSIZE(targets), targets, nullptr, ARRAYSIZE(sources), sources, sourceCounts, type);
    const auto rangeMatches = [&]() {
        return std::memcmp(bytesAt(dst, 0u), bytesAt(src, 1u), step) == 0 &&
            std::memcmp(bytesAt(dst, 1u), bytesAt(src, 1u), step) == 0 &&
            std::memcmp(bytesAt(dst, 4u), bytesAt(src, 0u), step) == 0;
    };
    if (!rangeMatches()) {
        std::puts("FAIL: Scarlett 0xB8 lost a raw or mixed sampler range");
        return false;
    }

    // A token with a nonexistent store record invalidates the whole request.
    std::memcpy(bytesAt(src, 5u), bytesAt(src, 1u), step);
    constexpr uint32_t invalidRecord = UINT32_MAX;
    std::memcpy(static_cast<uint8_t*>(bytesAt(src, 5u)) + 8u, &invalidRecord, sizeof(invalidRecord));
    const D3D12_CPU_DESCRIPTOR_HANDLE invalid[]{handleAt(src, 0u), handleAt(src, 5u)};
    copyRanges(device, 2u, targets, nullptr, ARRAYSIZE(invalid), invalid, nullptr, type);
    if (!rangeMatches()) {
        std::puts("FAIL: Scarlett 0xB8 published part of an invalid sampler range");
        return false;
    }
    std::memcpy(bytesAt(src, 6u), bytesAt(src, 1u), step);
    copySimple(device, 1u, handleAt(dst, 4u).ptr, handleAt(src, 6u).ptr, type);
    if (std::memcmp(bytesAt(dst, 4u), bytesAt(src, 1u), step) != 0) return false;

    // A placed mirror can also be covered by a registered title page pool.
    // That coverage must not make a rejected heap copy eligible for raw copying.
    using RegisterRangeFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, UINT, HANDLE*);
    using UnregisterRangeFn = HRESULT(STDMETHODCALLTYPE*)(void*, HANDLE);
    const auto registerRange = std::bit_cast<RegisterRangeFn>(table[0x250u / sizeof(FARPROC)]);
    const auto unregisterRange = std::bit_cast<UnregisterRangeFn>(table[0x258u / sizeof(FARPROC)]);
    const auto freeBacking = [](void* p) { VirtualFree(p, 0u, MEM_RELEASE); };
    constexpr SIZE_T pageBytes = 65536u;
    const std::unique_ptr<void, decltype(freeBacking)> backing(
        VirtualAlloc(nullptr, pageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), freeBacking);
    if (!backing || SIZE_T{step} * desc.NumDescriptors > 4096u) return false;
    const SIZE_T page = reinterpret_cast<SIZE_T>(backing.get());
    HANDLE registration = nullptr;
    if (FAILED(registerRange(device, page, 1u, &registration)) || !registration) return false;
    const auto unregister = [device, unregisterRange](void* h) { (void)unregisterRange(device, h); };
    const std::unique_ptr<void, decltype(unregister)> rangeGuard(registration, unregister);
    const struct {
        D3D12_DESCRIPTOR_HEAP_DESC desc;
        SIZE_T address;
        SIZE_T bytes;
    } placed{{type, desc.NumDescriptors, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u},
        page + 4096u, SIZE_T{step} * desc.NumDescriptors};
    ComPtr<IUnknown> overlapHeap;
    if (FAILED(createHeap(device, &placed.desc, __uuidof(ID3D12DescriptorHeap),
            reinterpret_cast<void**>(overlapHeap.GetAddressOf()))) || !overlapHeap) return false;
    const auto overlapTable = *reinterpret_cast<const FARPROC* const*>(overlapHeap.Get());
    if (std::bit_cast<CpuStartFn>(overlapTable[9u])(overlapHeap.Get()) != placed.address) return false;

    createSampler(device, &a, handleAt(placed.address, 1u));
    createSampler(device, &b, handleAt(placed.address, 2u));
    createSampler(device, &a, handleAt(placed.address, 3u));
    const auto* const mirrorBytes = reinterpret_cast<const uint8_t*>(placed.address);
    const std::vector<uint8_t> initial(mirrorBytes, mirrorBytes + placed.bytes);
    const auto rejectsWithoutMutation = [&](UINT to, SIZE_T from) {
        copySimple(device, 2u, handleAt(placed.address, to).ptr, from, type);
        return std::memcmp(mirrorBytes, initial.data(), initial.size()) == 0;
    };
    if (!rejectsWithoutMutation(2u, handleAt(placed.address, 1u).ptr) ||
        !rejectsWithoutMutation(1u, handleAt(placed.address, 2u).ptr) ||
        !rejectsWithoutMutation(1u, handleAt(placed.address, 1u).ptr) ||
        !rejectsWithoutMutation(4u, placed.address - step)) {
        std::puts("FAIL: Scarlett 0xC0 retried a registered descriptor span as raw memory");
        return false;
    }

    // An untracked descriptor inside the same page pool is a valid raw source.
    const SIZE_T external = page + 8192u;
    std::memcpy(reinterpret_cast<void*>(external), bytesAt(placed.address, 2u), step);
    copySimple(device, 1u, handleAt(placed.address, 6u).ptr, external, type);
    if (std::memcmp(bytesAt(placed.address, 6u), reinterpret_cast<const void*>(external), step) != 0) {
        std::puts("FAIL: Scarlett 0xC0 lost a legitimate external raw descriptor");
        return false;
    }
    copySimple(device, 1u, handleAt(dst, 5u).ptr, handleAt(placed.address, 6u).ptr, type);
    return std::memcmp(bytesAt(dst, 5u), bytesAt(src, 1u), step) == 0;
}

bool RunScarlettDebugLayer(TestRunState& s)
{
    return TestScarlettDebugLayer(s.api, true);
}

bool RunScarlettDebugLayerCopyState(TestRunState& s)
{
    return TestScarlettDebugLayer(s.api, false);
}

bool RunScarlettCommittedClearReadback(TestRunState& s)
{
    return TestScarlettCommittedClearAndReadback(s.api);
}

bool TestScarlettChildDeviceAndMirror(const LoadedExports& api)
{
    using CreateQueue = HRESULT (STDMETHODCALLTYPE*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
    using CreateAlloc = HRESULT (STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
    using CreateList = HRESULT (STDMETHODCALLTYPE*)(void*, const ScarlettCommandListDesc*,
        ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    using CreateHeap = HRESULT (STDMETHODCALLTYPE*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
    using CreateFence = HRESULT (STDMETHODCALLTYPE*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
    using CreatePlaced = HRESULT (STDMETHODCALLTYPE*)(void*, D3D12_GPU_VIRTUAL_ADDRESS,
        const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    using CpuStart = SIZE_T (STDMETHODCALLTYPE*)(void*);
    using BindHeaps = void (STDMETHODCALLTYPE*)(void*, UINT, void* const*);
    using Close = HRESULT (STDMETHODCALLTYPE*)(void*);

    const auto vtable = [](IUnknown* object) {
        return *reinterpret_cast<const FARPROC* const*>(object);
    };
    const auto check = [](bool ok, const char* message) {
        if (!ok) std::fprintf(stderr, "FAIL: %s\n", message);
        return ok;
    };
    const auto committed = [](SIZE_T address) {
        MEMORY_BASIC_INFORMATION info{};
        return address != 0u &&
            VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) == sizeof(info) &&
            info.State == MEM_COMMIT && (info.Protect & PAGE_READWRITE) != 0u;
    };
    const auto freed = [](SIZE_T address) {
        MEMORY_BASIC_INFORMATION info{};
        return VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) == sizeof(info) &&
            info.State == MEM_FREE;
    };

    // Two non-overlapping guest ranges exercise external heap storage and lazy texture creation.
    constexpr SIZE_T pageBytes = 65536u;
    const auto releaseBacking = [](void* ptr) { VirtualFree(ptr, 0, MEM_RELEASE); };
    std::unique_ptr<void, decltype(releaseBacking)> backing(
        VirtualAlloc(nullptr, 2u * pageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), releaseBacking);
    if (!check(backing != nullptr, "allocate guest backing")) return false;

    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = D3D12XBOX_SCARLETT_CREATE_VERSION;
    params.GraphicsCommandQueueRingSizeBytes = 1024u * 1024u;
    ComPtr<IUnknown> guest, secondGuest;
    if (!check(SUCCEEDED(api.createDevice(nullptr, &params, __uuidof(ID3D12Device11),
                                        reinterpret_cast<void**>(guest.GetAddressOf()))) && guest &&
               SUCCEEDED(api.createDevice(nullptr, &params, __uuidof(ID3D12Device11),
                                        reinterpret_cast<void**>(secondGuest.GetAddressOf()))) && secondGuest &&
               secondGuest.Get() != guest.Get(), "create two distinct Scarlett devices")) return false;
    IUnknown* const guestIdentity = guest.Get();
    IUnknown* const secondIdentity = secondGuest.Get();
    ComPtr<ID3D12Device> native, secondNative;
    if (!check(pc_compat::UnwrapScarlettNativeDevice(guestIdentity, native) &&
               pc_compat::UnwrapScarlettNativeDevice(secondIdentity, secondNative) &&
               native && secondNative &&
               native->GetAdapterLuid().LowPart == secondNative->GetAdapterLuid().LowPart &&
               native->GetAdapterLuid().HighPart == secondNative->GetAdapterLuid().HighPart,
               "unwrap both devices on the same adapter")) return false;

    const FARPROC* dev = vtable(guestIdentity);
    const auto createHeap = std::bit_cast<CreateHeap>(dev[0x70 / sizeof(FARPROC)]);
    const auto createAllocator = std::bit_cast<CreateAlloc>(dev[0x48 / sizeof(FARPROC)]);
    const auto createList = std::bit_cast<CreateList>(dev[0x248 / sizeof(FARPROC)]);
    const auto createQueue = std::bit_cast<CreateQueue>(dev[0x40 / sizeof(FARPROC)]);
    const auto createFence = std::bit_cast<CreateFence>(dev[0x120 / sizeof(FARPROC)]);
    const auto createPlaced = std::bit_cast<CreatePlaced>(dev[0x160 / sizeof(FARPROC)]);
    struct HeapRequest {
        D3D12_DESCRIPTOR_HEAP_DESC desc;
        SIZE_T address{};
        SIZE_T bytes{};
    };
    HeapRequest cpu{{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 8u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u}};
    HeapRequest visible = cpu;
    visible.desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    HeapRequest placed = visible;
    placed.address = reinterpret_cast<SIZE_T>(backing.get());
    placed.bytes = SIZE_T{placed.desc.NumDescriptors} *
        native->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    ComPtr<ID3D12DescriptorHeap> cpuHeap, visibleHeap, placedHeap, secondHeap;
    if (!check(SUCCEEDED(createHeap(guestIdentity, &cpu.desc, IID_PPV_ARGS(cpuHeap.GetAddressOf()))) && cpuHeap &&
               SUCCEEDED(createHeap(guestIdentity, &visible.desc, IID_PPV_ARGS(visibleHeap.GetAddressOf()))) && visibleHeap &&
               SUCCEEDED(createHeap(guestIdentity, &placed.desc, IID_PPV_ARGS(placedHeap.GetAddressOf()))) && placedHeap &&
               SUCCEEDED(createHeap(secondIdentity, &cpu.desc, IID_PPV_ARGS(secondHeap.GetAddressOf()))) && secondHeap,
               "create CPU, visible, placed and sibling descriptor heaps")) return false;
    const auto cpuStart = std::bit_cast<CpuStart>(vtable(cpuHeap.Get())[9]);
    const SIZE_T cpuVa = cpuStart(cpuHeap.Get());
    const SIZE_T visibleVa = cpuStart(visibleHeap.Get());
    const SIZE_T secondVa = cpuStart(secondHeap.Get());
    if (!check(committed(cpuVa) && committed(visibleVa) && committed(secondVa) &&
               cpuVa != visibleVa && cpuVa != secondVa &&
               cpuStart(placedHeap.Get()) == placed.address, "initial descriptor mirror addresses")) return false;

    const D3D12_COMMAND_QUEUE_DESC queueDesc{};
    const ScarlettCommandListDesc listDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 6u, 1u, 0u};
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    if (!check(SUCCEEDED(createAllocator(guestIdentity, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                       IID_PPV_ARGS(allocator.GetAddressOf()))) && allocator &&
               SUCCEEDED(createList(guestIdentity, &listDesc, allocator.Get(), nullptr,
                                   IID_PPV_ARGS(list.GetAddressOf()))) && list &&
               SUCCEEDED(createQueue(guestIdentity, &queueDesc, IID_PPV_ARGS(queue.GetAddressOf()))) && queue &&
               SUCCEEDED(createFence(guestIdentity, 0, D3D12_FENCE_FLAG_NONE,
                                    IID_PPV_ARGS(fence.GetAddressOf()))) && fence, "create Scarlett command objects"))
        return false;

    D3D12_RESOURCE_DESC texture{};
    texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture.Width = texture.Height = 64;
    texture.DepthOrArraySize = texture.MipLevels = 1;
    texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texture.SampleDesc.Count = 1;
    ComPtr<ID3D12Resource> lazyTexture;
    if (!check(SUCCEEDED(createPlaced(guestIdentity, placed.address + pageBytes,
                                     &texture, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                     IID_PPV_ARGS(lazyTexture.GetAddressOf()))) && lazyTexture, "create lazy texture"))
        return false;

    const auto expectParent = [&](ID3D12DeviceChild* child, IUnknown* expected, ID3D12Device* expectedNative) {
        // ID3D12DeviceChild has the same GetDevice slot in the desktop and Scarlett ABIs.
        ComPtr<ID3D12Device> base;
        ComPtr<ID3D12Device11> extended;
        ComPtr<IUnknown> baseIdentity, extendedIdentity;
        ComPtr<ID3D12Device> explicitlyNative;
        return SUCCEEDED(child->GetDevice(IID_PPV_ARGS(base.GetAddressOf()))) && base &&
            SUCCEEDED(base.As(&baseIdentity)) && baseIdentity.Get() == expected &&
            SUCCEEDED(child->GetDevice(IID_PPV_ARGS(extended.GetAddressOf()))) && extended &&
            SUCCEEDED(extended.As(&extendedIdentity)) && extendedIdentity.Get() == expected &&
            SUCCEEDED(child->GetDevice(pc_compat::kScarlettNativeDeviceUnwrapIid,
                reinterpret_cast<void**>(explicitlyNative.GetAddressOf()))) &&
            explicitlyNative.Get() == expectedNative;
    };

    if (!check(guest.Detach()->Release() != 0u && secondGuest.Detach()->Release() != 0u &&
               committed(cpuVa) && committed(visibleVa) && committed(secondVa),
               "children preserve both devices and all mirrors after external parent release")) return false;
    for (auto* child : std::array<ID3D12DeviceChild*, 8>{cpuHeap.Get(), visibleHeap.Get(), placedHeap.Get(),
            allocator.Get(), list.Get(), queue.Get(), fence.Get(), lazyTexture.Get()}) {
        if (!check(expectParent(child, guestIdentity, native.Get()), "Scarlett child parent and native identities"))
            return false;
    }
    if (!check(expectParent(secondHeap.Get(), secondIdentity, secondNative.Get()),
               "sibling heap keeps its own parent identity")) return false;

    ComPtr<ID3D12Resource> materialized;
    bool unwrapped = false;
    if (!check(pc_compat::UnwrapScarlettNativeResource(lazyTexture.Get(), materialized, &unwrapped) &&
               materialized && unwrapped && expectParent(lazyTexture.Get(), guestIdentity, native.Get()),
               "texture materialization preserves guest identity")) return false;
    ComPtr<ID3D12Device> desktopParent;
    if (!check(SUCCEEDED(materialized->GetDevice(IID_PPV_ARGS(desktopParent.GetAddressOf()))) &&
               desktopParent.Get() == native.Get(), "the native texture still returns the desktop device")) return false;

    // An ordinary closed recording retains its visible heap's registration and mirror.
    const auto bindHeaps = std::bit_cast<BindHeaps>(vtable(list.Get())[0x100 / sizeof(FARPROC)]);
    const auto close = std::bit_cast<Close>(vtable(list.Get())[0x48 / sizeof(FARPROC)]);
    void* heaps[]{visibleHeap.Get()};
    bindHeaps(list.Get(), 1, heaps);
    if (!check(SUCCEEDED(close(list.Get())), "close list after recording the visible heap bind")) return false;
    visibleHeap.Reset();
    cpuHeap.Reset();
    placedHeap.Reset();
    if (!check(committed(visibleVa) && freed(cpuVa) && committed(placed.address),
               "recording keeps the visible mirror and placed memory remains caller-owned")) return false;
    list.Reset();
    if (!check(freed(visibleVa) && committed(secondVa),
               "last recording holder releases its mirror without affecting the second device")) return false;
    secondHeap.Reset();
    if (!check(freed(secondVa), "sibling mirror releases with its own heap")) return false;

    ComPtr<IUnknown> finalOwner;
    if (!check(SUCCEEDED(lazyTexture->GetDevice(IID_PPV_ARGS(finalOwner.GetAddressOf()))) &&
               finalOwner.Get() == guestIdentity, "recover the original guest device through the resource")) return false;
    fence.Reset();
    queue.Reset();
    allocator.Reset();
    lazyTexture.Reset();
    if (!check(finalOwner.Detach()->Release() == 0u, "guest device retires after all child references")) return false;
    std::puts("PASS: Scarlett child ownership, native unwrap, mirror recording lifetime and placed backing");
    return true;
}

// Pixel roots can carry a two-word VA before a table, with no IA flag.
// Keep the physical identity even when one of the SRVs has no consumer.
bool RunGraphicsRootDictionaryChecks()
{
    using namespace pc_compat::compute_detail;
    constexpr UINT declarations[]{
        1,0,2,3,8, 3,0,1,5,0x10a, 4,0,0,3,0, 5,0,1,0,11, 6,0,1,0,12
    };
    constexpr UINT header[]{0x43425844,0,0,0,0,1,72,1,36,0x56495250,28};
    constexpr uint8_t priv[]{
        0xdc,0xe2,2,0,12,1,1,1, 0xe2,0, 0x14,0,0x10,0,0xa0,0,0,0,
        0,0,0x11,0x11,1,24,24,24,3,0
    };
    std::array<uint8_t,sizeof(header)+sizeof(priv)> container{};
    std::memcpy(container.data(),header,sizeof(header));
    std::memcpy(container.data()+sizeof(header),priv,sizeof(priv));
    const auto layout=CompleteRootLayout({reinterpret_cast<const uint8_t*>(declarations),
        sizeof(declarations)},container,13,{11,12});
    constexpr auto srv=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    NativeTableRange ranges[]{
        {srv,2,UINT_MAX,0,UINT_MAX,0,UINT_MAX,3,true},
        {srv,1,UINT_MAX,1,UINT_MAX,0,0,5,false}
    };
    GraphicsRootDictionary dict;
    const auto read=[&] { return ReadGraphicsDictionary(layout,ranges,dict); };
    if (!read() || dict.flags!=0xc00 || dict.keys.size()!=2 ||
        dict.keys[0]!=GraphicsRootKey{0,8,2,3,0,srv,true} ||
        dict.keys[1]!=GraphicsRootKey{1,10,1,5,0,srv,false} ||
        dict.samplerRecords.size()!=9 || dict.samplerRecords.back()!=3) return false;
    // Neither the same name in a table nor an out-of-span ordinal can
    // stand in for a root VA. A failed parse cannot publish partial keys.
    const auto original=dict;
    ranges[0].rootSrv=false;
    if (read()) return false;
    ranges[0].rootSrv=true;
    ranges[1].ordinal=1;
    if (read()) return false;
    ranges[1].ordinal=0;
    for (UINT index:{3u,4u,8u,14u,26u}) {
        auto& byte=container[sizeof(header)+index];
        byte^=index==3 ? 2 : index==26 ? 1 : 0x40;
        if (read() || dict!=original) return false;
        byte=priv[index];
    }
    container[sizeof(header)+3]=D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    if (!read() || dict.flags!=0xc01 || dict==original || HasEmbeddedImageDictionary(layout,ranges))
        return false;

    // Keep the same user slots but replace the table SRV run by a CBV
    // run. Exercise the exact post-lowering proof with a real dictionary.
    container[sizeof(header)+3]=0;
    constexpr uint8_t cbvRun[]{0,0,0x10,0,0xa0,0};
    std::memcpy(container.data()+sizeof(header)+12,cbvRun,sizeof(cbvRun));
    pc_compat::native_shader::Program program;
    program.storage.resize(84+sizeof(declarations));
    program.storage[40]=84;
    program.storage[56]=5;
    std::memcpy(program.storage.data()+84,declarations,sizeof(declarations));
    program.payload=program.storage;
    ImageProgram image;
    image.heapRegisters={11,12};
    image.views.push_back({rdna::Kind::Constants,1});
    rdna::Emitter emitter{program,image};
    emitter.graphicsStage=emitter.pixelShader=true;
    const auto prove=[&](bool mesh=false) {
        pc_compat::native_shader::GraphicsSignature sig;
        sig.registers.push_back({5,1,D3D12_DESCRIPTOR_RANGE_TYPE_CBV});
        return ProveGraphicsDictionary(emitter,container,13,sig,mesh) &&
               sig.registers.front().declarationOnly;
    };
    if (!prove()) return false;
    image.tableLoads.set(0);
    if (prove()) return false;
    image.tableLoads.reset();
    emitter.measured.set(0);
    if (prove()) return false;
    emitter.measured.reset();
    image.views[0].bytes=4;
    if (prove()) return false;
    image.views[0].bytes=0;
    emitter.pixelShader=false;
    std::array<uint8_t,0x44f> io{};
    io.back()=13;
    program.io=io;
    image.heapRegisters={19,20};
    return !prove(true);
}

// CPU coverage for root-indexed base-table preparation. The existing
// fixtures in this file cannot drive a translated graphics draw with a
// 700-slot root-indexed table to GPU readback, so this case exercises the
// exact CPU predicate used by PrepareRootIndexedTableScoped: slots inside
// the certified skip span must not reach prepareSourceView, and every slot
// at or beyond it must. The fake heap pointer is never dereferenced by the
// scoped helper (pointer equality and numeric bounds only).
bool RunRootIndexedBasePrepareCoverage()
{
    const auto check = [](bool condition, const char* step) {
        if (!condition) {
            std::fprintf(stderr, "FAIL: root-indexed base prepare coverage: %s\n", step);
        }
        return condition;
    };

    auto* const fakeHeap =
        reinterpret_cast<ID3D12DescriptorHeap*>(static_cast<uintptr_t>(0x10000u));
    const auto runScenario = [&](UINT baseTableSpan, UINT skipSpan,
                                 const std::vector<uint32_t>& indices,
                                 std::vector<uint32_t>& prepared) {
        prepared.clear();
        UINT requiredSpan = 0u;
        for (const uint32_t idx : indices) {
            requiredSpan = (std::max)(requiredSpan, idx + 1u);
        }
        pc_compat::translated_gfx::RootIndexedTableRequest req{};
        req.tableSlot = 0u;
        req.titleHandle = 0x10000ull;
        req.baseTableSpan = baseTableSpan;
        req.requiredSpan = requiredSpan;
        req.relativeIndices = std::span<const uint32_t>(indices.data(), indices.size());
        req.basePrepareSkipSpan = skipSpan;
        int rollbackCount = 0;
        const char* error = nullptr;
        pc_compat::translated_gfx::ResolvedRootIndexedTable out{};
        const bool ok = pc_compat::translated_gfx::PrepareRootIndexedTableScoped(
            req,
            [&](const pc_compat::translated_gfx::RootIndexedTableRequest& r,
                pc_compat::translated_gfx::ResolvedRootIndexedTable& candidate) noexcept {
                candidate.heap = fakeHeap;
                candidate.heapIndex = 0u;
                candidate.resolvedSpan = r.requiredSpan;
                candidate.isSampler = false;
                candidate.lifetimeRetained = false;
                return true;
            },
            [](const pc_compat::translated_gfx::ResolvedRootIndexedTable&) noexcept { return true; },
            [&](uint8_t, UINT64, uint32_t relIndex, UINT) noexcept {
                prepared.push_back(relIndex);
                return true;
            },
            [&]() noexcept { ++rollbackCount; },
            fakeHeap, 8192u, 0u, out, &error);
        return ok && rollbackCount == 0 && out.lifetimeRetained;
    };

    const auto expectPrepared = [&](UINT baseTableSpan, UINT skipSpan,
                                    const std::vector<uint32_t>& indices,
                                    const std::vector<uint32_t>& expectedPrepared) {
        std::vector<uint32_t> prepared;
        return runScenario(baseTableSpan, skipSpan, indices, prepared) &&
            prepared == expectedPrepared;
    };
    if (!check(expectPrepared(700u, 683u, {0u, 682u, 683u, 699u}, {683u, 699u}),
               "incomplete prefix coverage preserves per-slot preparation") ||
        !check(expectPrepared(513u, 513u, {511u, 512u}, {}),
               "513-slot full coverage includes last slot") ||
        !check(expectPrepared(1025u, 1025u, {511u, 512u, 1024u, 1025u}, {1025u}),
               "1025-slot full coverage still prepares a view beyond the base span") ||
        !check(expectPrepared(513u, 1025u, {512u, 513u}, {513u}),
               "planned coverage stays within the base span") ||
        !check(expectPrepared(700u, 0u, {0u, 699u}, {0u, 699u}),
               "uncertified coverage prepares every index")) {
        return false;
    }
    std::puts("PASS: root-indexed base prepare respects certified coverage and resolved boundaries");
    return true;
}

// GPU wide-table readback through the production title compute dispatch
// path (DEMO-LIST-01 primitives): a 1024-slot SRV descriptor table whose
// slots reference disjoint canary words of one pool buffer; each dispatch
// binds the one-descriptor table starting at the probed slot (FXC cannot
// compile a 1024-entry resource-array shader: SM5 register/index limits),
// followed by a CPU descriptor rewrite of slot 699 and a
// neighbor-slot check. This drives production descriptor binding, GPU
// execution, and readback for a wide table.
//
// Scope limitation: this does NOT drive the graphics root-indexed path
// (ResolveRootIndexedTable / PrepareRootIndexedTableScoped). That path
// requires a title translated graphics plan carrying rootIndexedViews, which
// no fixture in this file can synthesize (DXBC compiled here does not
// produce translated root-indexed metadata). Graphics root-indexed skip-span
// behavior remains covered only by the CPU case above.
bool RunWideTableGpuReadback(TestRunState& s)
{
    if (!s.queueFixture.EnsureInitialized(s.api)) {
        return false;
    }
    void* const titleDeviceVoid = s.queueFixture.scarlett;
    ID3D12Device* const titleDevice = reinterpret_cast<ID3D12Device*>(titleDeviceVoid);
    ID3D12Device* const desktop = s.queueFixture.desktop;
    const FARPROC* const deviceVtable = s.queueFixture.vtable;
    const auto check = [](bool condition, const char* step) {
        if (!condition) {
            std::fprintf(stderr, "FAIL: wide-table GPU readback: %s\n", step);
        }
        return condition;
    };

    constexpr UINT kTableSlots = 1024u;
    constexpr UINT kRewriteSlot = 699u;
    constexpr uint32_t kRewriteCanary = 0xC0FFEE69u;

    // Compute shader: output[0] = bound table entry [0].
    constexpr char shaderSource[] =
        "StructuredBuffer<uint> g_table;\n"
        "RWStructuredBuffer<uint> g_out;\n"
        "[numthreads(1, 1, 1)]\n"
        "void cs() { g_out[0] = g_table[0]; }\n";
    std::vector<uint8_t> csBytes;
    if (!check(pc_compat::test_fixtures::CompileHlslShaderDxbc(
                   std::string_view(shaderSource, sizeof(shaderSource) - 1u), "cs", "cs_5_0", 0u,
                   csBytes),
               "compile wide-table compute shader")) {
        return false;
    }

    // Root signature: one-descriptor SRV table + root UAV. The bound table
    // start offset selects the probed slot in the 1024-slot title heap.
    D3D12_DESCRIPTOR_RANGE srvRange{};
    srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors = 1u;
    srvRange.BaseShaderRegister = 0u;
    srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    srvRange.RegisterSpace = 0u;
    std::array<D3D12_ROOT_PARAMETER, 2> rootParams{};
    rootParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rootParams[0].DescriptorTable.NumDescriptorRanges = 1u;
    rootParams[0].DescriptorTable.pDescriptorRanges = &srvRange;
    rootParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rootParams[1].Descriptor.ShaderRegister = 0u;
    rootParams[1].Descriptor.RegisterSpace = 0u;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    rootDesc.Desc_1_0.NumParameters = static_cast<UINT>(rootParams.size());
    rootDesc.Desc_1_0.pParameters = rootParams.data();
    rootDesc.Desc_1_0.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    ComPtr<ID3DBlob> rootBlob;
    ComPtr<ID3D12RootSignature> root;
    if (!check(SUCCEEDED(s.api.serialize(&rootDesc, rootBlob.GetAddressOf(), nullptr)) &&
                   SUCCEEDED(titleDevice->CreateRootSignature(
                       0u, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(),
                       IID_PPV_ARGS(root.GetAddressOf()))) && root,
               "create wide-table root signature")) {
        return false;
    }

    using CreateComputeX = HRESULT (STDMETHODCALLTYPE*)(ID3D12Device*,
        const D3D12_COMPUTE_PIPELINE_STATE_DESC*, UINT, const void*, REFIID, void**);
    const auto createComputeX =
        std::bit_cast<CreateComputeX>(deviceVtable[0x1F0 / sizeof(FARPROC)]);
    ComPtr<ID3D12PipelineState> pso;
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = root.Get();
        psoDesc.CS = {csBytes.data(), csBytes.size()};
        if (!check(SUCCEEDED(createComputeX(titleDevice, &psoDesc, 0u, nullptr,
                                             IID_PPV_ARGS(pso.GetAddressOf()))) &&
                         pso,
                     "create wide-table compute PSO")) {
            return false;
        }
    }

    // Title descriptor heap with one SRV per slot.
    using CreateHeap = HRESULT (STDMETHODCALLTYPE*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*,
        REFIID, void**);
    const auto createHeap = std::bit_cast<CreateHeap>(deviceVtable[0x70 / sizeof(FARPROC)]);
    using GetIncrement = UINT (STDMETHODCALLTYPE*)(void*, D3D12_DESCRIPTOR_HEAP_TYPE);
    const auto getIncrement = std::bit_cast<GetIncrement>(deviceVtable[0x78 / sizeof(FARPROC)]);
    using CreateSRV = void (STDMETHODCALLTYPE*)(void*, ID3D12Resource*,
        const D3D12_SHADER_RESOURCE_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
    const auto createSRV = std::bit_cast<CreateSRV>(deviceVtable[0x90 / sizeof(FARPROC)]);

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.NumDescriptors = kTableSlots;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> heap;
    if (!check(SUCCEEDED(createHeap(titleDeviceVoid, &heapDesc,
                                     IID_PPV_ARGS(heap.GetAddressOf()))) && heap,
               "create wide title descriptor heap")) {
        return false;
    }
    const UINT increment = getIncrement(titleDeviceVoid, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (!check(increment != 0u, "title descriptor increment")) {
        return false;
    }
    const auto* const heapVtable = *reinterpret_cast<const FARPROC* const*>(heap.Get());
    using HandleStart = UINT64 (STDMETHODCALLTYPE*)(void*);
    const auto cpuStartFn = std::bit_cast<HandleStart>(heapVtable[0x48 / sizeof(FARPROC)]);
    const auto gpuStartFn = std::bit_cast<HandleStart>(heapVtable[0x50 / sizeof(FARPROC)]);
    const UINT64 cpuStart = cpuStartFn(heap.Get());
    const UINT64 gpuStart = gpuStartFn(heap.Get());
    if (!check(cpuStart != 0ull && gpuStart != 0ull, "title heap handle starts")) {
        return false;
    }
    const auto slotHandle = [&](UINT slot) {
        D3D12_CPU_DESCRIPTOR_HANDLE handle{};
        handle.ptr = static_cast<SIZE_T>(cpuStart + UINT64{slot} * increment);
        return handle;
    };

    // Title buffers: canary pool (one uint per slot), rewrite filler, output.
    const auto makeTitleBuffer = [&](UINT64 bytes, D3D12_RESOURCE_FLAGS flags,
                                     D3D12_RESOURCE_STATES state,
                                     ComPtr<ID3D12Resource>& out) {
        const D3D12_HEAP_PROPERTIES props =
            pc_compat::test_fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
        const D3D12_RESOURCE_DESC desc = pc_compat::test_fixtures::BufferDesc(bytes, flags);
        return check(SUCCEEDED(titleDevice->CreateCommittedResource(
                         &props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                         IID_PPV_ARGS(out.GetAddressOf()))) && out,
                     "create title buffer");
    };
    ComPtr<ID3D12Resource> pool, filler, outBuffer;
    constexpr UINT storeBufferBytes = 64;
    if (!makeTitleBuffer(UINT64{kTableSlots} * sizeof(uint32_t), D3D12_RESOURCE_FLAG_NONE,
                         D3D12_RESOURCE_STATE_COMMON, pool) ||
        !makeTitleBuffer(sizeof(uint32_t), D3D12_RESOURCE_FLAG_NONE,
                         D3D12_RESOURCE_STATE_COMMON, filler) ||
        !makeTitleBuffer(storeBufferBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, outBuffer)) {
        return false;
    }

    const auto makePoolSrvDesc = [](UINT slot) {
        D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
        desc.Format = DXGI_FORMAT_R32_UINT;
        desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        desc.Buffer.FirstElement = slot;
        desc.Buffer.NumElements = 1u;
        desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
        return desc;
    };
    for (UINT slot = 0u; slot < kTableSlots; ++slot) {
        const D3D12_SHADER_RESOURCE_VIEW_DESC desc = makePoolSrvDesc(slot);
        createSRV(titleDeviceVoid, pool.Get(), &desc, slotHandle(slot));
    }

    // CPU-seeded upload payloads and a desktop readback buffer.
    std::array<uint32_t, kTableSlots> canaries{};
    for (UINT slot = 0u; slot < kTableSlots; ++slot) {
        canaries[slot] = 0xA1100000u + slot;
    }
    ComPtr<ID3D12Resource> uploadPool, uploadFiller, readback;
    if (!check(SUCCEEDED(pc_compat::test_fixtures::CreateSeededUploadBuffer(
                   desktop,
                   std::span<const std::byte>(
                       reinterpret_cast<const std::byte*>(canaries.data()), sizeof(canaries)),
                   uploadPool)),
               "seed canary upload") ||
        !check(SUCCEEDED(pc_compat::test_fixtures::CreateSeededUploadBuffer(
                   desktop,
                   std::span<const std::byte>(
                       reinterpret_cast<const std::byte*>(&kRewriteCanary), sizeof(kRewriteCanary)),
                   uploadFiller)),
               "seed rewrite upload") ||
        !check(SUCCEEDED(pc_compat::test_fixtures::CreateCommittedBuffer(
                   desktop, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                   4*sizeof(uint32_t), readback)),
               "create readback buffer")) {
        return false;
    }

    // Title compute queue/allocator/list plus a desktop fence (DEMO-LIST-01 pattern).
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12Fence> fence;
    if (!check(SUCCEEDED(titleDevice->CreateCommandQueue(
                   &queueDesc, IID_PPV_ARGS(queue.GetAddressOf()))) && queue &&
                   SUCCEEDED(titleDevice->CreateCommandAllocator(
                       D3D12_COMMAND_LIST_TYPE_COMPUTE,
                       IID_PPV_ARGS(allocator.GetAddressOf()))) && allocator &&
                   SUCCEEDED(desktop->CreateFence(
                       0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))) && fence,
               "create wide-table queue resources")) {
        return false;
    }
    using CreateListX = HRESULT (STDMETHODCALLTYPE*)(ID3D12Device*,
        const ScarlettCommandListDesc*, ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID,
        void**);
    const auto createListX =
        std::bit_cast<CreateListX>(deviceVtable[0x248 / sizeof(FARPROC)]);
    ComPtr<ID3D12GraphicsCommandList> list;
    {
        const ScarlettCommandListDesc listDesc{D3D12_COMMAND_LIST_TYPE_COMPUTE, 0u, 0u, 0u};
        if (!check(SUCCEEDED(createListX(titleDevice, &listDesc, allocator.Get(), nullptr,
                                          IID_PPV_ARGS(list.GetAddressOf()))) && list &&
                       SUCCEEDED(list->Close()),
                   "create and close wide-table list")) {
            return false;
        }
    }
    const auto* const listVtable = *reinterpret_cast<const FARPROC* const*>(list.Get());
    using SetRoot = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*);
    const auto setRoot = std::bit_cast<SetRoot>(listVtable[0x108 / sizeof(FARPROC)]);
    using SetHeaps = void (STDMETHODCALLTYPE*)(void*, UINT, void* const*);
    const auto setHeaps = std::bit_cast<SetHeaps>(listVtable[0x100 / sizeof(FARPROC)]);
    using SetTable = void (STDMETHODCALLTYPE*)(void*, UINT, UINT64);
    const auto setTable = std::bit_cast<SetTable>(listVtable[0x118 / sizeof(FARPROC)]);
    using SetRootUav = void (STDMETHODCALLTYPE*)(void*, UINT, UINT64);
    const auto setRootUav = std::bit_cast<SetRootUav>(listVtable[0x168 / sizeof(FARPROC)]);
    using ResourceBarrierX = void (STDMETHODCALLTYPE*)(void*, UINT,
        const D3D12_RESOURCE_BARRIER*, UINT, void*);
    const auto resourceBarrier =
        std::bit_cast<ResourceBarrierX>(listVtable[0x460 / sizeof(FARPROC)]);
    const auto* const queueVtable = *reinterpret_cast<const FARPROC* const*>(queue.Get());
    using Signal = HRESULT (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
    const auto signal = std::bit_cast<Signal>(queueVtable[0x80 / sizeof(FARPROC)]);

    // Independent fixture families can add submissions without
    // coordinating fence values or observing a previous completion.
    UINT64 fenceValue=0;
    const auto submitAndWait = [&]() {
        ++fenceValue;
        ID3D12CommandList* submitted[]{list.Get()};
        queue->ExecuteCommandLists(1u, submitted);
        const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!check(event != nullptr, "create fence event")) {
            return false;
        }
        const HRESULT signalHr=signal(queue.Get(), fence.Get(), fenceValue);
        if (FAILED(signalHr)) std::fprintf(stderr,"wide-table signal failed 0x%08lx\n",signalHr);
        const bool signaled = check(SUCCEEDED(signalHr),
                                     "signal wide-table fence") &&
            check(SUCCEEDED(fence->SetEventOnCompletion(fenceValue, event)),
                  "register wide-table fence event") &&
            WaitForSingleObject(event, 10000u) == WAIT_OBJECT_0 &&
            fence->GetCompletedValue() == fenceValue;
        CloseHandle(event);
        return check(signaled && SUCCEEDED(desktop->GetDeviceRemovedReason()),
                     "wide-table submission completed without device removal");
    };
    const auto transitionOut = [&](D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = outBuffer.Get();
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter = after;
        resourceBarrier(list.Get(), 1u, &barrier, 0u, nullptr);
    };

    // Fill the pool and filler buffers through the title list (fence value 1).
    if (!check(SUCCEEDED(allocator->Reset()) &&
                   SUCCEEDED(list->Reset(allocator.Get(), nullptr)),
               "reset list for canary fill")) {
        return false;
    }
    list->CopyBufferRegion(pool.Get(), 0u, uploadPool.Get(), 0u, sizeof(canaries));
    list->CopyBufferRegion(filler.Get(), 0u, uploadFiller.Get(), 0u, sizeof(kRewriteCanary));
    if (!check(SUCCEEDED(list->Close()), "close canary fill list") || !submitAndWait()) {
        return false;
    }

    const UINT64 outVa = outBuffer->GetGPUVirtualAddress();
    const auto runDispatch = [&](UINT index, uint32_t expected, bool rootOutput = true, UINT byteOffset = 0) {
        if (!check(SUCCEEDED(allocator->Reset()) &&
                       SUCCEEDED(list->Reset(allocator.Get(), pso.Get())),
                   "reset list for wide-table dispatch")) {
            return false;
        }
        setRoot(list.Get(), root.Get());
        void* heaps[]{heap.Get()};
        setHeaps(list.Get(), 1u, heaps);
        setTable(list.Get(), 0u, gpuStart + UINT64{index} * increment);
        if (rootOutput) setRootUav(list.Get(), 1u, outVa);
        list->Dispatch(1u, 1u, 1u);
        transitionOut(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(readback.Get(), 0u, outBuffer.Get(), byteOffset, sizeof(uint32_t));
        transitionOut(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (!check(SUCCEEDED(list->Close()), "close wide-table dispatch list") ||
            !submitAndWait()) {
            return false;
        }
        const D3D12_RANGE bytes{0u, sizeof(uint32_t)};
        const D3D12_RANGE none{};
        void* mapped = nullptr;
        if (!check(SUCCEEDED(readback->Map(0u, &bytes, &mapped)) && mapped, "map wide readback")) {
            return false;
        }
        uint32_t actual = 0u;
        std::memcpy(&actual, mapped, sizeof(actual));
        readback->Unmap(0u, &none);
        if (!check(actual == expected, "wide-table GPU readback canary")) {
            std::fprintf(stderr,
                         "FAIL: wide-table slot %u got 0x%08X expected 0x%08X\n", index, actual,
                         expected);
            return false;
        }
        return true;
    };

    // Slot beyond the 512-slot buffer window, and the last table slot.
    if (!runDispatch(kRewriteSlot, canaries[kRewriteSlot]) ||
        !runDispatch(kTableSlots - 1u, canaries[kTableSlots - 1u])) {
        return false;
    }
    // CPU descriptor rewrite of slot 699 must be visible to the next dispatch,
    // while the untouched neighbor slot keeps its original canary.
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
        desc.Format = DXGI_FORMAT_R32_UINT;
        desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        desc.Buffer.FirstElement = 0u;
        desc.Buffer.NumElements = 1u;
        desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
        createSRV(titleDeviceVoid, filler.Get(), &desc, slotHandle(kRewriteSlot));
    }
    if (!runDispatch(kRewriteSlot, kRewriteCanary) ||
        !runDispatch(kRewriteSlot + 1u, canaries[kRewriteSlot + 1u])) {
        return false;
    }
    std::puts("PASS: wide-table GPU readback (1024 slots, beyond-window and last slot, "
              "descriptor rewrite visible)");

    // Reuse the same completed queue and canary output to prove that an
    // actual native store reaches the descriptor table via both PSO slots.
    srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    srvRange.BaseShaderRegister = 7;
    rootDesc.Desc_1_0.NumParameters = 1;
    if (!check(SUCCEEDED(s.api.serialize(&rootDesc, rootBlob.ReleaseAndGetAddressOf(), nullptr)) &&
            SUCCEEDED(titleDevice->CreateRootSignature(0, rootBlob->GetBufferPointer(),
                rootBlob->GetBufferSize(), IID_PPV_ARGS(root.ReleaseAndGetAddressOf()))),
            "create native store root")) return false;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_TYPELESS;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.NumElements = 1;
    uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    titleDevice->CreateUnorderedAccessView(outBuffer.Get(), nullptr, &uav, slotHandle(kRewriteSlot));
    const auto createStore = [&](std::vector<uint8_t> bytes, bool standard = false) {
        if (bytes.empty()) return E_FAIL;
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root.Get();
        desc.CS = {bytes.data(), bytes.size()};
        pso.Reset();
        return standard ? titleDevice->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso))
                        : createComputeX(titleDevice, &desc, 0, nullptr, IID_PPV_ARGS(&pso));
    };
    using pc_compat::test_fixtures::NativeStoreShader;
    auto corrupt = NativeStoreShader(1, 7);
    if (corrupt.empty()) return false;
    auto badDirectory = corrupt;
    badDirectory[44 + 32] ^= 1;
    auto wrongStage = corrupt;
    wrongStage[44 + 2] = 1;
    corrupt.back() ^= 1;
    if (!check(createStore(badDirectory) == DXGI_ERROR_UNSUPPORTED && !pso &&
            createStore(wrongStage) == DXGI_ERROR_UNSUPPORTED && !pso &&
            createStore(corrupt) == DXGI_ERROR_UNSUPPORTED && !pso &&
            createStore(NativeStoreShader(1, 7, true)) == DXGI_ERROR_UNSUPPORTED && !pso &&
            createStore(NativeStoreShader(1, 8)) == DXGI_ERROR_UNSUPPORTED && !pso,
            "reject corrupt stream, unknown instruction and mismatched root")) return false;
    for (UINT i = 0; i < 3; ++i) {
        const UINT value = i == 1 ? 0x9182b34cu : 0x17df051eu;
        const HRESULT hr = createStore(NativeStoreShader(value, 7), i == 1);
        if (FAILED(hr) || !pso) {
            std::fprintf(stderr, "FAIL: native store PSO hr=0x%08lX\n", hr);
            return false;
        }
        if (i == 0) {
            // Make GetCachedBlob the first consumer of a fresh native PSO.
            // A host with single-PSO caching must return a completed result.
            D3D12_FEATURE_DATA_SHADER_CACHE cache{};
            if (!check(pso->GetCachedBlob(nullptr) == E_POINTER &&
                       SUCCEEDED(desktop->CheckFeatureSupport(D3D12_FEATURE_SHADER_CACHE, &cache, sizeof(cache))),
                       "query native compute PSO blob support")) return false;
            if (cache.SupportFlags & D3D12_SHADER_CACHE_SUPPORT_SINGLE_PSO) {
                ComPtr<ID3DBlob> blob;
                if (!check(SUCCEEDED(pso->GetCachedBlob(&blob)) && blob &&
                           blob->GetBufferPointer() && blob->GetBufferSize() != 0,
                           "resolve native compute PSO through GetCachedBlob")) return false;
            }
        }
        if (!runDispatch(kRewriteSlot, value, false)) return false;
    }
    std::puts("PASS: native store DXIL, PSO and table UAV readback (X, standard, repeat)");

    using pc_compat::test_fixtures::ReflectedStore;
    // Guest registers describe a logical interface. The physical instruction
    // fetches the first table entry, irrespective of the UAV range's position.
    D3D12_DESCRIPTOR_RANGE ranges[] = {srvRange, srvRange};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].RegisterSpace = ranges[1].RegisterSpace = 3;
    rootParams[0].DescriptorTable = {2, ranges};
    if (!check(SUCCEEDED(s.api.serialize(&rootDesc, rootBlob.ReleaseAndGetAddressOf(), nullptr)) &&
            SUCCEEDED(titleDevice->CreateRootSignature(0, rootBlob->GetBufferPointer(),
                rootBlob->GetBufferSize(), IID_PPV_ARGS(root.ReleaseAndGetAddressOf()))),
            "create logical table root")) return false;
    if (!check(createStore(ReflectedStore(1, 6, 3, 1, 0, 7)) == DXGI_ERROR_UNSUPPORTED && !pso &&
            createStore(ReflectedStore(1, 6, 4, 1, 0, 6)) == DXGI_ERROR_UNSUPPORTED && !pso &&
            createStore(ReflectedStore(1, 6, 3, 8, 8, 6)) == DXGI_ERROR_UNSUPPORTED && !pso,
            "reject inconsistent PSV, register space or stride")) return false;
    for (UINT i = 0; i < 3; ++i) {
        const UINT stride = i == 1 ? storeBufferBytes : 1u;
        const UINT value = i == 1 ? 0x18512badu : 0x6230ffeeu + i;
        const UINT offset = i == 1 ? 12 : 4;
        uav.Format = i == 1 ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
        uav.Buffer.Flags = i == 1 ? D3D12_BUFFER_UAV_FLAG_NONE : D3D12_BUFFER_UAV_FLAG_RAW;
        uav.Buffer.StructureByteStride = i == 1 ? stride : 0;
        uav.Buffer.NumElements = i == 1 ? 1 : storeBufferBytes / 4;
        titleDevice->CreateUnorderedAccessView(outBuffer.Get(), nullptr, &uav, slotHandle(kRewriteSlot));
        const auto hr = createStore(ReflectedStore(value, 6, 3, stride, offset, 6), i == 1);
        if (FAILED(hr) || !pso) {
            std::fprintf(stderr, "FAIL: mapped store %u creation hr=0x%08lX\n", i, hr);
            return false;
        }
        if (!runDispatch(kRewriteSlot, value, false, offset)) return false;
    }
    using pc_compat::test_fixtures::StoreMode;
    for (auto mode : {StoreMode::Clobber, StoreMode::WrongTable, StoreMode::HighAddress,
                      StoreMode::MissingWait, StoreMode::WrongResource}) {
        if (!check(createStore(ReflectedStore(1, 6, 3, 1, 32, 6, mode)) == DXGI_ERROR_UNSUPPORTED &&
                   !pso, "reject broken table address, descriptor or wait dependency")) return false;
    }
    if (!check(SUCCEEDED(createStore(ReflectedStore(0xa867abcd, 6, 3, 1, 32, 6, StoreMode::Multiple))) &&
               pso, "create aliased multi-store pipeline") ||
        !runDispatch(kRewriteSlot, 0xa867abcd, false, 0) ||
        !runDispatch(kRewriteSlot, UINT_MAX, false, 4) ||
        !runDispatch(kRewriteSlot, 1, false, 8) ||
        !runDispatch(kRewriteSlot, 0x3f800000, false, 32)) return false;
    // A raw view and a normalized structured view can have the exact same
    // byte span. A mismatch must fail Close, never discard a producer.
    const auto rejectView = [&](UINT stride, UINT count) {
        uav.Format = stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
        uav.Buffer.Flags = stride ? D3D12_BUFFER_UAV_FLAG_NONE : D3D12_BUFFER_UAV_FLAG_RAW;
        uav.Buffer.StructureByteStride = stride;
        uav.Buffer.NumElements = count;
        titleDevice->CreateUnorderedAccessView(outBuffer.Get(), nullptr, &uav, slotHandle(kRewriteSlot));
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), pso.Get()))) return false;
        setRoot(list.Get(), root.Get());
        void* heaps[]{heap.Get()};
        setHeaps(list.Get(), 1u, heaps);
        setTable(list.Get(), 0u, gpuStart + UINT64{kRewriteSlot} * increment);
        list->Dispatch(1u, 1u, 1u);
        return list->Close() == E_NOTIMPL;
    };
    if (!check(rejectView(storeBufferBytes, 1) && rejectView(0, 1) && rejectView(0, 8),
               "reject wrong stride and truncated raw UAV before submission")) return false;
    std::puts("PASS: physical table remap with raw and structured UAV GPU writes");
    // The host root remains the PSO's synthesized root. Rebind a separate
    // guest root at the same physical slot and reject an SRV-only version.
    {
        auto original=root;
        D3D12_DESCRIPTOR_RANGE replacement{D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,15,3,0};
        rootParams[0].DescriptorTable={1,&replacement};
        const auto changeRoot=[&]() {
            return SUCCEEDED(s.api.serialize(&rootDesc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
                   SUCCEEDED(titleDevice->CreateRootSignature(0,rootBlob->GetBufferPointer(),
                       rootBlob->GetBufferSize(),IID_PPV_ARGS(root.ReleaseAndGetAddressOf()))) &&
                   root.Get()!=original.Get();
        };
        if (!check(SUCCEEDED(createStore(ReflectedStore(0x29bc5403,6,3,1,0,6))) && pso && changeRoot(),
                   "stage a different compatible guest root")) return false;
        uav.Buffer.NumElements=storeBufferBytes/4;
        titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&uav,slotHandle(kRewriteSlot));
        if (!runDispatch(kRewriteSlot,0x29bc5403,false)) return false;
        replacement.RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        if (!check(changeRoot() && SUCCEEDED(allocator->Reset()) &&
                   SUCCEEDED(list->Reset(allocator.Get(),pso.Get())),"stage incompatible guest root")) return false;
        setRoot(list.Get(),root.Get());
        void* heaps[]{heap.Get()};
        setHeaps(list.Get(),1,heaps);
        setTable(list.Get(),0,gpuStart+UINT64{kRewriteSlot}*increment);
        list->Dispatch(1,1,1);
        if (!check(list->Close()==E_FAIL,"reject an SRV slot supplying a UAV")) return false;
        root=original;
        rootParams[0].DescriptorTable={2,ranges};
    }
    std::puts("PASS: physical argument validation across guest roots");
    using namespace pc_compat::test_fixtures;
    if (!check(createStore(VolumeShader(2)) == DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(VolumeShader(4)) == DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(VolumeShader(1,2)) == DXGI_ERROR_UNSUPPORTED && !pso,
               "reject invalid jump targets and reflected image dimensions")) return false;
    const auto volumeStatus = createStore(VolumeShader());
    if (FAILED(volumeStatus) || !pso) {
        std::fprintf(stderr,"FAIL: volume pipeline status=0x%08lx\n",volumeStatus);
        return false;
    }
    // Use a native texture so the final copy can be consumed independently
    // of the guest texture layout and command-list ABI.
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    td.Width = td.Height = td.DepthOrArraySize = 4;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const auto props = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    ComPtr<ID3D12Resource> volume, pixels;
    if (!check(SUCCEEDED(desktop->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &td,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&volume))) &&
               SUCCEEDED(CreateCommittedBuffer(desktop,D3D12_HEAP_TYPE_READBACK,
                   D3D12_RESOURCE_STATE_COPY_DEST,4096,pixels)), "allocate native volume")) return false;
    D3D12_UNORDERED_ACCESS_VIEW_DESC image{};
    image.Format = td.Format;
    image.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
    image.Texture3D.WSize = 4;
    titleDevice->CreateUnorderedAccessView(volume.Get(), nullptr, &image, slotHandle(kRewriteSlot));
    if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), pso.Get()))) return false;
    setRoot(list.Get(), root.Get());
    void* tables[]{heap.Get()};
    setHeaps(list.Get(),1,tables);
    setTable(list.Get(),0,gpuStart+UINT64{kRewriteSlot}*increment);
    list->Dispatch(1,1,1);
    if (!check(SUCCEEDED(list->Close()) && submitAndWait(), "submit native image write")) return false;
    CommandQueueFixture copy;
    if (FAILED(copy.Initialize(desktop)) || FAILED(copy.BeginRecording())) return false;
    const auto barrier = TransitionBarrier(volume.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          D3D12_RESOURCE_STATE_COPY_SOURCE);
    copy.List()->ResourceBarrier(1,&barrier);
    D3D12_TEXTURE_COPY_LOCATION src{volume.Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION dst{pixels.Get(),D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint.Footprint = {td.Format,4,4,4,256};
    copy.List()->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    void* mapped = nullptr;
    if (FAILED(copy.SubmitAndWait()) || FAILED(pixels->Map(0,nullptr,&mapped))) return false;
    bool exact = true;
    for (UINT z=0; z<4; ++z) for (UINT y=0; y<4; ++y) for (UINT x=0; x<4; ++x) {
        const float expected[]{float(x),float(y),float(z),1.0f};
        const auto* observed = static_cast<const uint8_t*>(mapped)+1024*z+256*y+16*x;
        exact &= std::memcmp(observed,expected,sizeof(expected)) == 0;
    }
    pixels->Unmap(0,nullptr);
    if (!check(exact && rejectView(0,16), "volume texels and wrong-dimension rejection")) return false;
    std::puts("PASS: native 3D store and cross-wave conditional, all 64 RGBA texels");
    if (!check(createStore(MaskedLineShader(14)) == DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(MaskedLineShader(16,14)) == DXGI_ERROR_UNSUPPORTED && !pso &&
               SUCCEEDED(createStore(MaskedLineShader())) && pso,
               "structured stride, saved EXEC and 1D pipeline")) return false;
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
    td.Width = 128;
    td.Height = td.DepthOrArraySize = 1;
    ComPtr<ID3D12Resource> line;
    if (FAILED(desktop->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &td,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&line)))) return false;
    image = {};
    image.Format = td.Format;
    image.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
    titleDevice->CreateUnorderedAccessView(line.Get(), nullptr, &image, slotHandle(kRewriteSlot+1));
    const auto recordLine = [&](UINT stride) {
        auto desc = makePoolSrvDesc(0);
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.Buffer.StructureByteStride = stride;
        desc.Buffer.NumElements = 2;
        createSRV(titleDeviceVoid, pool.Get(), &desc, slotHandle(kRewriteSlot));
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), pso.Get()))) return E_FAIL;
        setRoot(list.Get(),root.Get());
        setHeaps(list.Get(),1,tables);
        setTable(list.Get(),0,gpuStart+UINT64{kRewriteSlot}*increment);
        list->Dispatch(1,1,1);
        return list->Close();
    };
    if (!check(recordLine(8)==E_NOTIMPL && SUCCEEDED(recordLine(16)) && submitAndWait(),
               "reject wrong structured stride and submit 1D store")) return false;
    if (FAILED(copy.BeginRecording())) return false;
    const auto lineBarrier = TransitionBarrier(line.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                              D3D12_RESOURCE_STATE_COPY_SOURCE);
    copy.List()->ResourceBarrier(1,&lineBarrier);
    src.pResource = line.Get();
    dst.PlacedFootprint.Footprint = {td.Format,128,1,1,2048};
    copy.List()->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    if (FAILED(copy.SubmitAndWait()) || FAILED(pixels->Map(0,nullptr,&mapped))) return false;
    for (UINT x=0; x<128; ++x) {
        const float red = x<32 ? std::bit_cast<float>(canaries[3]) : x<64 ? 2.0f : 1.0f;
        const float expected[]{red,float(x),1.0f,1.0f};
        const auto* observed = static_cast<const uint8_t*>(mapped)+16*x;
        exact &= std::memcmp(observed,expected,sizeof(expected)) == 0;
    }
    pixels->Unmap(0,nullptr);
    if (!check(exact, "two independent wave64 masks and structured SRV read")) return false;
    std::puts("PASS: native 1D store, independent wave64 votes and EXEC restore, all 128 texels");
    if (!check(createStore(TransposeShader(0x100))==DXGI_ERROR_UNSUPPORTED && !pso &&
               SUCCEEDED(createStore(TransposeShader())) && pso, "2D address operand bounds")) return false;
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = td.Height = 4;
    ComPtr<ID3D12Resource> input, output;
    if (FAILED(desktop->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&td,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_PPV_ARGS(&output)))) return false;
    td.Flags = D3D12_RESOURCE_FLAG_NONE;
    td.MipLevels = 2;
    if (FAILED(desktop->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&td,
            D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&input))) || FAILED(copy.BeginRecording())) return false;
    td.MipLevels = 1;
    // Use the existing canary upload at a 256-byte pitch. The 16 texels
    // have distinct bit patterns in each of their four channels.
    dst.PlacedFootprint.Footprint = {td.Format,4,4,1,256};
    src.pResource = input.Get();
    dst.pResource = uploadPool.Get();
    copy.List()->CopyTextureRegion(&src,0,0,0,&dst,nullptr);
    // Use distinct texels at mip 1. A gather accidentally sampling the
    // base level cannot produce the expected four neighboring values.
    auto mipSrc=src, mipDst=dst;
    mipSrc.SubresourceIndex=1;
    mipDst.PlacedFootprint.Offset=1024;
    mipDst.PlacedFootprint.Footprint={td.Format,2,2,1,256};
    copy.List()->CopyTextureRegion(&mipSrc,0,0,0,&mipDst,nullptr);
    const auto inputBarrier = TransitionBarrier(input.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    copy.List()->ResourceBarrier(1,&inputBarrier);
    if (FAILED(copy.SubmitAndWait())) return false;
    D3D12_SHADER_RESOURCE_VIEW_DESC readView{};
    readView.Format = td.Format;
    readView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    readView.Texture2D.MipLevels = 2;
    readView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    createSRV(titleDeviceVoid,input.Get(),&readView,slotHandle(kRewriteSlot));
    image.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    titleDevice->CreateUnorderedAccessView(output.Get(),nullptr,&image,slotHandle(kRewriteSlot+1));
    if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),pso.Get()))) return false;
    setRoot(list.Get(),root.Get());
    setHeaps(list.Get(),1,tables);
    setTable(list.Get(),0,gpuStart+UINT64{kRewriteSlot}*increment);
    list->Dispatch(1,1,1);
    if (!check(SUCCEEDED(list->Close()) && submitAndWait(), "submit native transpose")) return false;
    if (FAILED(copy.BeginRecording())) return false;
    const auto outputBarrier = TransitionBarrier(output.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                D3D12_RESOURCE_STATE_COPY_SOURCE);
    copy.List()->ResourceBarrier(1,&outputBarrier);
    src.pResource = output.Get();
    dst.pResource = pixels.Get();
    copy.List()->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    if (FAILED(copy.SubmitAndWait()) || FAILED(pixels->Map(0,nullptr,&mapped))) return false;
    for (UINT y=0; y<4; ++y) for (UINT x=0; x<4; ++x) {
        const auto* observed = static_cast<const uint8_t*>(mapped)+256*y+16*x;
        exact &= std::memcmp(observed,canaries.data()+64*x+4*y,16) == 0;
    }
    pixels->Unmap(0,nullptr);
    if (!check(exact,"non-sequential 2D coordinates")) return false;
    std::puts("PASS: native Texture2D load and transposed UAV store, all 16 RGBA texels");
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.MaxLOD = 1;
    sampler.ShaderRegister = sampler.RegisterSpace = 3;
    // The local ordinal is zero. Only the second static sampler matches
    // the reflected register and space, independent of root array order.
    D3D12_STATIC_SAMPLER_DESC samplers[]{sampler,sampler};
    samplers[0].RegisterSpace = 4;
    rootDesc.Desc_1_0.NumStaticSamplers = 2;
    rootDesc.Desc_1_0.pStaticSamplers = samplers;
    if (!check(createStore(SampleLaneShader())==DXGI_ERROR_UNSUPPORTED && !pso &&
               SUCCEEDED(s.api.serialize(&rootDesc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
               SUCCEEDED(titleDevice->CreateRootSignature(0,rootBlob->GetBufferPointer(),
                    rootBlob->GetBufferSize(),IID_PPV_ARGS(root.ReleaseAndGetAddressOf()))) &&
               createStore(SampleLaneShader(0x91))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(SampleLaneShader(0x92,0x04004000))==DXGI_ERROR_UNSUPPORTED && !pso &&
               SUCCEEDED(createStore(SampleLaneShader())) && pso, "validate native static sampler")) return false;
    td.Width = td.Height = 8;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12DescriptorHeap> liveSamplers;
    const auto recordSample = [&](UINT offset=0) -> HRESULT {
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),pso.Get()))) return E_FAIL;
        setRoot(list.Get(),root.Get());
        void* bound[]{heap.Get(),liveSamplers.Get()};
        setHeaps(list.Get(),liveSamplers ? 2u : 1u,bound);
        setTable(list.Get(),0,gpuStart+UINT64{kRewriteSlot+offset}*increment);
        list->Dispatch(1,1,1);
        return list->Close();
    };
    const auto sampleReadback = [&](UINT outputSlot) {
        if (FAILED(desktop->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&td,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_PPV_ARGS(output.ReleaseAndGetAddressOf())))) return false;
        image.Format=td.Format;
        titleDevice->CreateUnorderedAccessView(output.Get(),nullptr,&image,slotHandle(kRewriteSlot+outputSlot));
        if (FAILED(recordSample()) || !submitAndWait() || FAILED(copy.BeginRecording())) return false;
        const auto barrier = TransitionBarrier(output.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                               D3D12_RESOURCE_STATE_COPY_SOURCE);
        copy.List()->ResourceBarrier(1,&barrier);
        src.pResource = output.Get();
        dst.PlacedFootprint.Footprint = {td.Format,8,8,1,256};
        copy.List()->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        return SUCCEEDED(copy.SubmitAndWait()) && SUCCEEDED(pixels->Map(0,nullptr,&mapped));
    };
    const auto checkSampleLane=[&](UINT outputSlot=1) {
        if (!sampleReadback(outputSlot)) return false;
        bool matches=true;
        for (UINT y=0; y<8; ++y) for (UINT x=0; x<8; ++x) {
            const UINT row = 64*(std::min)(y,3u), col = 4*(std::min)(x,3u);
            const uint32_t expected[]{canaries[row+4*(std::min)(x^1u,3u)],canaries[3*64+3*4+1],
                                      canaries[row+col+2],canaries[row+col+3]};
            const auto* observed = static_cast<const uint8_t*>(mapped)+256*y+16*x;
            matches &= std::memcmp(observed,expected,sizeof(expected)) == 0;
        }
        pixels->Unmap(0,nullptr);
        return matches;
    };
    if (!check(checkSampleLane(),"sample address modes, swizzle and guest lane 63")) return false;
    {
        const auto savedPso=pso;
        for (auto mode:{UnusedInput::Fetched,UnusedInput::WrongRegister,UnusedInput::WrongSampler,UnusedInput::MissingDictionary})
            if (!check(createStore(NativeUnusedInput(mode))==DXGI_ERROR_UNSUPPORTED && !pso,
                       "unused input requires no load and identical dictionary and sampler")) return false;
        if (!check(SUCCEEDED(createStore(NativeUnusedInput())) && pso && sampleReadback(1),
                   "unused reflected input retains physical UAV ordinal")) return false;
        bool matches=true;
        for (UINT y=0;y<8;++y) for (UINT x=0;x<8;++x) {
            const float expected[]{float(x),float(y),0.f,1.f};
            matches&=!std::memcmp(static_cast<const uint8_t*>(mapped)+256*y+16*x,expected,sizeof(expected));
        }
        pixels->Unmap(0,nullptr);
        if (!check(matches,"all 64 texels after unused input reduction")) return false;
        pso=savedPso;
    }
    std::puts("PASS: native static sampler, swizzle and lane 63 broadcast, all 64 RGBA texels");
    {
        // The creation root moved t7 to ordinal 1 and omitted u6 and s3.
        // The shader still reads t7 at 0, writes u6 at 1 and supplies all
        // four sampler words. Verify the same physical handles and pixels.
        const auto savedRoot=root;
        const auto savedPso=pso;
        D3D12_DESCRIPTOR_RANGE moved[]{
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,7,3,1},
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,8,3,0}};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].DescriptorTable={2,moved};
        params[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants={5,0,1};
        const auto stage=[&](UINT parameterCount=1, std::span<const D3D12_STATIC_SAMPLER_DESC> states={},
                             bool shifted=true, bool collapsed=false,
                             D3D12_ROOT_SIGNATURE_FLAGS flags=D3D12_ROOT_SIGNATURE_FLAG_NONE) {
            auto desc=rootDesc;
            if (shifted) desc.Desc_1_0={parameterCount,params,0,nullptr,flags};
            D3D12_DESCRIPTOR_RANGE runs[]{
                {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,9,3,0},
                {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,8,3,1}};
            D3D12_ROOT_PARAMETER table{};
            table.DescriptorTable={2,runs};
            if (collapsed) desc.Desc_1_0.pParameters=&table;
            desc.Desc_1_0.NumStaticSamplers=static_cast<UINT>(states.size());
            desc.Desc_1_0.pStaticSamplers=states.data();
            return SUCCEEDED(s.api.serialize(&desc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
                   SUCCEEDED(titleDevice->CreateRootSignature(0,rootBlob->GetBufferPointer(),
                       rootBlob->GetBufferSize(),IID_PPV_ARGS(root.ReleaseAndGetAddressOf())));
        };
        const auto rejected=[&]() {
            return createStore(SampleLaneShader())==DXGI_ERROR_UNSUPPORTED && !pso;
        };
        if (!check(stage(2) && rejected(),"unmatched physical root parameter")) return false;
        moved[0].OffsetInDescriptorsFromTableStart=2;
        if (!check(stage() && rejected(),"incomplete table does not prove a sampler remap")) return false;
        moved[0].OffsetInDescriptorsFromTableStart=1;
        moved[0].BaseShaderRegister=9;
        if (!check(stage() && rejected(),"unrelated table does not prove a sampler remap")) return false;
        moved[0].BaseShaderRegister=7;
        if (!check(stage() && createStore(MultiSamplerShader())==DXGI_ERROR_UNSUPPORTED && !pso &&
                   createStore(SampleLaneShader(0x92,0x04004000))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   createStore(SampleLaneShader(0x92,0x04000000,0xc0000000))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   SUCCEEDED(createStore(SampleLaneShader())) && pso && checkSampleLane(),
                   "dense root remap, complete sampler ordinals and validated inline state")) return false;
        const auto readCompact=[&](UINT outputSlot=1) {
            if (outputSlot==2) createSRV(titleDeviceVoid,input.Get(),&readView,slotHandle(kRewriteSlot+1));
            return checkSampleLane(outputSlot);
        };
        if (!check(CheckNativeCompactSamplers(createStore,readCompact,pso,stage,sampler),
                   "remapped static sampler aliases and relocated states")) return false;
        D3D12_DESCRIPTOR_RANGE sparseRuns[]{
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,9,2,0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,8,2,2},
            {D3D12_DESCRIPTOR_RANGE_TYPE_CBV,1,7,2,1}};
        params[0].DescriptorTable={3,sparseRuns};
        if (!check(stage() && createStore(SparseTableImage())==DXGI_ERROR_UNSUPPORTED && !pso,
                   "reject a reordered resource class in another space")) return false;
        std::swap(sparseRuns[1].OffsetInDescriptorsFromTableStart,sparseRuns[2].OffsetInDescriptorsFromTableStart);
        if (!check(stage() && createStore(SparseTableImage(4))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   createStore(SparseTableImage(5,1))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   createStore(SparseTableImage(5,0,64))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   SUCCEEDED(createStore(SparseTableImage())) && pso && sampleReadback(3),
                   "sparse table requires the full dictionary and exact physical descriptor")) return false;
        bool sparseExact=true;
        for (UINT y=0;y<8;++y) for (UINT x=0;x<8;++x) {
            const float expected[]{float(x),float(y),0.f,1.f};
            sparseExact&=!std::memcmp(static_cast<const uint8_t*>(mapped)+256*y+16*x,expected,sizeof(expected));
        }
        pixels->Unmap(0,nullptr);
        createSRV(titleDeviceVoid,input.Get(),&readView,slotHandle(kRewriteSlot+3));
        if (!check(sparseExact && recordSample()==E_NOTIMPL,
                   "verify sparse physical output and reject a live SRV replacing it")) return false;
        D3D12_DESCRIPTOR_RANGE wider{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,4,6,1,0};
        params[0].DescriptorTable={1,&wider};
        const auto indexedRoot=[&] {
            return stage(2,{},true,false,D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED);
        };
        if (!check(indexedRoot() && createStore(RebasedSamplerTable())==DXGI_ERROR_UNSUPPORTED && !pso,
                   "a single moved SRV cannot identify a rebased table")) return false;
        wider.BaseShaderRegister=5;
        if (!check(indexedRoot() && createStore(RebasedSamplerTable(0x49))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   SUCCEEDED(createStore(RebasedSamplerTable())) && pso,
                   "rebased heap table requires both shifted SRVs and matching inline samplers")) return false;
        // The mixed physical table is t7,u6,u5. Only its dense t7,u6
        // prefix and compact s3 are used. b10 remains declared but dead.
        D3D12_DESCRIPTOR_RANGE outputs{D3D12_DESCRIPTOR_RANGE_TYPE_UAV,3,9,3,0};
        params[0].DescriptorTable={1,&outputs};
        const auto projected=[&](UINT offset=32, UINT address=0x92, uint8_t names=0xd4) {
            const uint8_t priv[]{
                0xdc,0xe2,2,0,0,9,0,1, 0x3c,0,0x10,0,0xe0,0x20,0,names,0,0,5,5,
                0,0,0x33,0x13,1,24,24,32,0xc3,0,0,0
            };
            return createStore(AttachComputePriv(SampleLaneShader(address,0x04000000,0,offset),priv));
        };
        params[1].Constants.ShaderRegister=10;
        if (!check(stage(2) && projected()==DXGI_ERROR_UNSUPPORTED && !pso,
                   "unused unchanged constants cannot establish a physical rename")) return false;
        params[1].Constants.ShaderRegister=5;
        if (!check(stage(2) && projected(64)==DXGI_ERROR_UNSUPPORTED && !pso &&
                   projected(32,0x91)==DXGI_ERROR_UNSUPPORTED && !pso &&
                   projected(32,0x92,0xd0)==DXGI_ERROR_UNSUPPORTED && !pso &&
                   SUCCEEDED(projected()) && pso && checkSampleLane(),
                   "mixed sampler table requires a declared and unused output suffix")) return false;
        root=savedRoot;
        pso=savedPso;
    }
    // The very same PSO must keep X as a raw word when the output
    // changes to R32_UINT. A signed integer view is still incompatible.
    td.Format=DXGI_FORMAT_R32_UINT;
    if (!check(sampleReadback(1),"submit scalar UINT sampler output")) return false;
    for (UINT y=0;y<8;++y) for (UINT x=0;x<8;++x) {
        const auto* observed=static_cast<const uint8_t*>(mapped)+256*y+4*x;
        const UINT expected=canaries[64*(std::min)(y,3u)+4*(std::min)(x^1u,3u)];
        exact &= std::memcmp(observed,&expected,sizeof(expected))==0;
    }
    pixels->Unmap(0,nullptr);
    if (!check(exact,"R32_UINT image store preserves all 64 sampled X words")) return false;
    td.Format=DXGI_FORMAT_R32_SINT;
    if (FAILED(desktop->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&td,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_PPV_ARGS(output.ReleaseAndGetAddressOf())))) return false;
    image.Format=td.Format;
    titleDevice->CreateUnorderedAccessView(output.Get(),nullptr,&image,slotHandle(kRewriteSlot+1));
    if (!check(recordSample()==E_NOTIMPL,"reject R32_SINT image store before submission")) return false;
    td.Format=DXGI_FORMAT_R32G32B32A32_FLOAT;
    std::puts("PASS: same PSO writes FLOAT4 and R32_UINT textures and rejects R32_SINT");
    // The rewritten table lives beyond the direct prefix. Publish the
    // same input independently in a direct slot for heap-indexed reads.
    constexpr UINT directImageSlot=20;
    createSRV(titleDeviceVoid,input.Get(),&readView,slotHandle(directImageSlot));
    if (!check(CheckNativeTexture(createStore,sampleReadback,pixels.Get(),mapped,canaries.data(),directImageSlot),
               "native 2D zero LOD, NSA and sparse DMASK")) return false;
    std::puts("PASS: zero LOD, packed half coordinates and sparse sample writes");
    {
        if (!check(createStore(HeapSamplerShader(4))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   createStore(HeapSamplerShader(32,0xbe9b0380))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   SUCCEEDED(createStore(HeapSamplerShader())) && pso && recordSample()==E_NOTIMPL,
                   "misaligned, overwritten and absent direct samplers")) return false;
        const auto type=D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        D3D12_DESCRIPTOR_HEAP_DESC desc{type,16,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        if (FAILED(createHeap(titleDeviceVoid,&desc,IID_PPV_ARGS(liveSamplers.GetAddressOf())))) return false;
        using CreateSamplerFn=void(STDMETHODCALLTYPE*)(void*,const D3D12_SAMPLER_DESC*,D3D12_CPU_DESCRIPTOR_HANDLE);
        const auto createSampler=std::bit_cast<CreateSamplerFn>(deviceVtable[22]);
        const auto base=cpuStartFn(liveSamplers.Get());
        D3D12_SAMPLER_DESC live{};
        live.Filter=D3D12_FILTER_MIN_MAG_MIP_POINT;
        live.AddressV=live.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        live.MaxAnisotropy=1;
        live.ComparisonFunc=D3D12_COMPARISON_FUNC_NEVER;
        live.MaxLOD=1.f;
        for (bool indirectSampler:{false,true}) {
          if (indirectSampler && !check(
                createStore(HeapSamplerShader(32,0xbe9b0380,0xf09c0708,true))==DXGI_ERROR_UNSUPPORTED && !pso &&
                SUCCEEDED(createStore(HeapSamplerShader(32,0xbf800000,0xf09c0708,true))) && pso,
                "SMEM dynamic sampler descriptor and overwritten word")) return false;
          for (auto mode:{D3D12_TEXTURE_ADDRESS_MODE_CLAMP,D3D12_TEXTURE_ADDRESS_MODE_WRAP}) {
            live.AddressU=mode;
            createSampler(titleDeviceVoid,&live,{base+2ull*getIncrement(titleDeviceVoid,type)});
            if (!check(sampleReadback(1),"submit live sampler rewrite")) return false;
            const UINT start=128+(mode==D3D12_TEXTURE_ADDRESS_MODE_CLAMP ? 12 : 4);
            const auto* words=static_cast<const UINT*>(mapped);
            const bool ok=words[0]==canaries[start] && words[1]==canaries[start+1] &&
                          words[2]==canaries[start+2] && words[3]==canaries[143];
            pixels->Unmap(0,nullptr);
            if (!check(ok,"sampler heap slot rewrite and independent inline sampler")) return false;
          }
        }
        std::puts("PASS: fixed and SMEM-indexed live sampler rewrite, overwritten descriptor rejection");
        if (!check(CheckJoinedSamplers(createStore,sampleReadback,recordSample,pixels.Get(),mapped,canaries.data(),
            [&](UINT slot,const D3D12_SAMPLER_DESC& value){
                createSampler(titleDeviceVoid,&value,{base+UINT64(slot)*getIncrement(titleDeviceVoid,type)});
            },live),"branch-selected sampler heap, both paths and slot validation")) return false;
        // Wrapped UV (1.375, 0.625) selects the 2x2 footprint starting
        // at (1,2). The inline alpha sample still clamps to (3,2).
        if (!check(SUCCEEDED(createStore(HeapSamplerShader(32,0xbf800000,0xf11c0108))) &&
                   pso && sampleReadback(1),"submit live red gather")) return false;
        const UINT expected[]{canaries[196],canaries[200],canaries[136],canaries[143]};
        const bool footprint=std::memcmp(mapped,expected,sizeof(expected))==0;
        pixels->Unmap(0,nullptr);
        if (!check(footprint,"live sampler gather ordering and inline alpha")) return false;
        live.MinLOD=1.f;
        createSampler(titleDeviceVoid,&live,{base+2ull*getIncrement(titleDeviceVoid,type)});
        if (!check(recordSample()==E_NOTIMPL,"reject gather with level zero excluded")) return false;
        live.MinLOD=0.f;
        live.Filter=D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
        createSampler(titleDeviceVoid,&live,{base+2ull*getIncrement(titleDeviceVoid,type)});
        if (!check(recordSample()==E_NOTIMPL,"reject comparison sampler for color gather")) return false;
        liveSamplers.Reset();
    }
    if (!check(CheckNativeMipGather(createStore,sampleReadback,pixels.Get(),mapped,canaries.data()),
               "native explicit mip gathers, clamp")) return false;
    if (!check(CheckNativeHeapGather(createStore,sampleReadback,pixels.Get(),mapped,canaries.data(),directImageSlot),
               "native direct heap explicit mip gathers, clamp")) return false;
    const auto recordLayered = [&](ID3D12Resource* source, const D3D12_SHADER_RESOURCE_VIEW_DESC& srv,
                                   ID3D12Resource* target, const D3D12_UNORDERED_ACCESS_VIEW_DESC& uavDesc) {
        // Leave an unrelated valid SRV between the two accessed slots.
        constexpr UINT table=kRewriteSlot+3;
        createSRV(titleDeviceVoid,source,&srv,slotHandle(table));
        createSRV(titleDeviceVoid,source,&srv,slotHandle(directImageSlot));
        titleDevice->CreateUnorderedAccessView(target,nullptr,&uavDesc,slotHandle(table+2));
        return recordSample(table-kRewriteSlot);
    };
    if (!check(CheckNativeLayeredTexture(desktop,copy,volume.Get(),pixels.Get(),
                                         createStore,recordLayered,submitAndWait,directImageSlot),
               "native volume loads and array sampling, slice and mip selection")) return false;
    std::puts("PASS: Texture3D load, Texture2DArray sample and store, mismatched leased views rejected");
    if (!check(createStore(GatherShader(128))==DXGI_ERROR_UNSUPPORTED && !pso,
               "reject nonterminating gather loop") ||
        !check(createStore(GatherShader(193,3))==DXGI_ERROR_UNSUPPORTED && !pso,
               "reject gather jump into operand") ||
        !check(createStore(GatherShader(193,7,32))==DXGI_ERROR_UNSUPPORTED && !pso,
               "reject gather access to a table hole") ||
        !check(SUCCEEDED(createStore(GatherShader())) && pso,
               "create indexed gather with four induction steps")) return false;
    titleDevice->CreateUnorderedAccessView(output.Get(),nullptr,&image,slotHandle(kRewriteSlot+2));
    createSRV(titleDeviceVoid,input.Get(),&readView,slotHandle(kRewriteSlot+1));
    if (!check(recordSample()==E_NOTIMPL,"reject packed stores into a floating-point view")) return false;
    td.Format=DXGI_FORMAT_R32G32B32A32_UINT;
    if (!check(sampleReadback(2),"submit gather and integer pack")) return false;
    for (int y=0; y<8; ++y) for (int x=0; x<8; ++x) {
        const auto green = [&](int i,int j) {
            return canaries[64*std::clamp(j,0,3)+4*std::clamp(i,0,3)+1];
        };
        const UINT g[]{green(x-1,y+2),green(x,y+2),green(x,y+1),green(x-1,y+1)};
        const UINT packed=(g[3]<<3)|(g[2]<<2)|(g[1]<<1)|g[0];
        const UINT expected[]{(g[2]>>2)&255u,packed,x ? UINT_MAX : 0u,x ? 0u : packed};
        const auto* observed=static_cast<const uint8_t*>(mapped)+256*y+16*x;
        exact &= std::memcmp(observed,expected,sizeof(expected))==0;
    }
    pixels->Unmap(0,nullptr);
    if (!check(exact,"offset gather order, carry, relative reads and integer stores")) return false;
    std::puts("PASS: native offset gather and bounded integer pack, all 64 UINT4 texels");
    td.Format=DXGI_FORMAT_R32G32B32A32_FLOAT;
    samplers[1].AddressU=samplers[1].AddressV=samplers[1].AddressW=D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    if (!check(SUCCEEDED(s.api.serialize(&rootDesc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
               SUCCEEDED(titleDevice->CreateRootSignature(0,rootBlob->GetBufferPointer(),
                    rootBlob->GetBufferSize(),IID_PPV_ARGS(root.ReleaseAndGetAddressOf()))) &&
               CheckNativeMipGather(createStore,sampleReadback,pixels.Get(),mapped,canaries.data(),true),
               "native explicit mip gathers, transparent border")) return false;
    std::puts("PASS: explicit mip, signed offset, NSA ordering, clamp and transparent border");
    if (!check(CheckNativeMultiSampler(createStore,sampleReadback,pso,pixels.Get(),mapped,canaries.data()),
               "native two static samplers, reversed reflection and SGPR reuse")) return false;
    D3D12_ROOT_PARAMETER multi[3]{};
    multi[0].DescriptorTable={1,&ranges[0]};
    multi[1].DescriptorTable={1,&ranges[1]};
    multi[2].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    multi[2].Constants={9,0,1};
    rootDesc.Desc_1_0={3,multi,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (!check(SUCCEEDED(s.api.serialize(&rootDesc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
               SUCCEEDED(titleDevice->CreateRootSignature(0,rootBlob->GetBufferPointer(),
                    rootBlob->GetBufferSize(),IID_PPV_ARGS(root.ReleaseAndGetAddressOf()))) &&
               createStore(TwoTableShader(10))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(TwoTableShader(9,0xbf800000))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(TwoTableShader(9,0xbf8cc07f,16))==DXGI_ERROR_UNSUPPORTED && !pso &&
               SUCCEEDED(createStore(TwoTableShader())) && pso,
               "two tables, root constant, wait and structured extent checks")) return false;
    {
        const auto savedRoot=root;
        const auto savedPso=pso;
        D3D12_DESCRIPTOR_RANGE shifted{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,2,6,3,0};
        multi[0].DescriptorTable={1,&shifted};
        // t7 occurs at ordinal 1 here and at ordinal 0 in the shader.
        // Reject an extra FSSM heap pointer or a gap in the user window.
        if (!check(SUCCEEDED(s.api.serialize(&rootDesc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
                   SUCCEEDED(titleDevice->CreateRootSignature(0,rootBlob->GetBufferPointer(),
                       rootBlob->GetBufferSize(),IID_PPV_ARGS(root.ReleaseAndGetAddressOf()))) &&
                   createStore(TwoTableShader(10,0xbf8cc07f,0,5))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   createStore(TwoTableShader(10,0xbf8cc07f,0,0,7))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   SUCCEEDED(createStore(TwoTableShader(10))) && pso,
                   "shifted table with remapped constants requires matching user words and heaps")) return false;
        root=savedRoot;
        pso=savedPso;
        multi[0].DescriptorTable={1,&ranges[0]};
    }
    auto inputDesc=makePoolSrvDesc(0);
    inputDesc.Format=DXGI_FORMAT_UNKNOWN;
    inputDesc.Buffer.StructureByteStride=16;
    inputDesc.Buffer.NumElements=2;
    createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(kRewriteSlot));
    uav.Format=DXGI_FORMAT_UNKNOWN;
    uav.Buffer.Flags=D3D12_BUFFER_UAV_FLAG_NONE;
    uav.Buffer.NumElements=1;
    uav.Buffer.StructureByteStride=16;
    titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&uav,slotHandle(kRewriteSlot+1));
    using SetConstant = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*,UINT,UINT,UINT);
    const auto setConstant=std::bit_cast<SetConstant>(listVtable[0x128 / sizeof(FARPROC)]);
    const auto recordMulti=[&](UINT value,bool reverse,bool omitFirst=false) -> HRESULT {
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),pso.Get()))) return E_UNEXPECTED;
        setRoot(list.Get(),root.Get());
        setHeaps(list.Get(),1,tables);
        const auto& desc=rootDesc.Desc_1_0;
        const UINT constants=desc.NumParameters-1;
        // A projected heap root can finish with a descriptor table.
        // Never interpret that union member as a constants block.
        if (desc.pParameters[constants].ParameterType==D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
            if (!omitFirst) setConstant(list.Get(),constants,value,0);
            for (UINT i=1;i<desc.pParameters[constants].Constants.Num32BitValues;++i)
                setConstant(list.Get(),constants,3u*i,i);
        }
        setTable(list.Get(),0,gpuStart+UINT64{kRewriteSlot+UINT(reverse)}*increment);
        if (constants==2)
            setTable(list.Get(),1,gpuStart+UINT64{kRewriteSlot+(reverse ? 0u : ranges[0].NumDescriptors)}*increment);
        list->Dispatch(1,1,1);
        if (!reverse) {
            transitionOut(D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
            // Capture one full structured element, including all four
            // results of an IMAGE_BVH_INTERSECT_RAY.
            list->CopyBufferRegion(readback.Get(),0,outBuffer.Get(),0,4*sizeof(UINT));
            transitionOut(D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        return list->Close();
    };
    if (!check(recordMulti(1,true)==E_NOTIMPL,"reject interchanged resource tables")) return false;
    for (UINT pass=0;pass<2;++pass) {
        const UINT value=pass ? 0x20fc53u : 7u;
        if (!check(SUCCEEDED(recordMulti(value,false)) && submitAndWait() &&
                   SUCCEEDED(readback->Map(0,nullptr,&mapped)), "submit two native tables")) return false;
        const UINT actual=*static_cast<const UINT*>(mapped);
        readback->Unmap(0,nullptr);
        if (!check(actual==canaries[3]+value,"two table inputs and changed root constant")) return false;
    }
    std::puts("PASS: distinct native tables, structured UAV and root constant rebinding");
    {
        // The stage consumes only word zero. Writing word one makes
        // TryGetPadded report two words but leaves the first unbound.
        const auto original=root;
        multi[2].Constants.Num32BitValues=2;
        if (!check(SUCCEEDED(s.api.serialize(&rootDesc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
                   SUCCEEDED(titleDevice->CreateRootSignature(0,rootBlob->GetBufferPointer(),
                       rootBlob->GetBufferSize(),IID_PPV_ARGS(root.ReleaseAndGetAddressOf()))) &&
                   root.Get()!=original.Get() && recordMulti(0,false,true)==E_FAIL,
                   "reject a hole below a staged DWORD on a rebound root")) return false;
        if (!check(SUCCEEDED(recordMulti(0,false)) && submitAndWait() &&
                   SUCCEEDED(readback->Map(0,nullptr,&mapped)),"submit an explicit zero root DWORD")) return false;
        const auto actual=*static_cast<const UINT*>(mapped);
        readback->Unmap(0,nullptr);
        if (!check(actual==canaries[3],"a written zero is a valid rebound argument")) return false;
        root=original;
        multi[2].Constants.Num32BitValues=1;
    }
    std::puts("PASS: distinguish absent and explicit zero DWORDs during physical root rebind");
    if (!check(createStore(IndexedBufferShader(0xbf800000))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(IndexedBufferShader(0xbf8c3f70,12))==DXGI_ERROR_UNSUPPORTED && !pso,
               "reject pending VMEM data and cross-element vector loads")) return false;
    const auto checkPair=[&](std::vector<uint8_t> shader, UINT first, UINT second) {
        const auto create=createStore(std::move(shader));
        const auto close=SUCCEEDED(create) && pso ? recordMulti(20,false) : E_ABORT;
        if (FAILED(create) || FAILED(close))
            std::fprintf(stderr,"buffer pair create=0x%08lx close=0x%08lx\n",create,close);
        if (!check(SUCCEEDED(close) && submitAndWait() &&
                   SUCCEEDED(readback->Map(0,nullptr,&mapped)), "submit indexed buffer operations")) return false;
        const auto* observed=static_cast<const UINT*>(mapped);
        const bool ok=observed[0]==first && observed[1]==second;
        if (!ok) std::fprintf(stderr,"buffer pair got %08x %08x expected %08x %08x\n",
                              observed[0],observed[1],first,second);
        readback->Unmap(0,nullptr);
        return ok;
    };
    {
        // The same t7 table is not a two-SGPR root argument. Also reject
        // an invalid RAW declaration and a changed assembled control word.
        if (!check(createStore(NativeComputeRootSrv())==DXGI_ERROR_UNSUPPORTED && !pso,
                   "reject descriptor table supplying a compute root SRV")) return false;
        const auto savedRoot=root;
        const auto savedParam=multi[0];
        multi[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_SRV;
        multi[0].Descriptor={7,3};
        if (!check(SUCCEEDED(s.api.serialize(&rootDesc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
                   SUCCEEDED(titleDevice->CreateRootSignature(0,rootBlob->GetBufferPointer(),
                       rootBlob->GetBufferSize(),IID_PPV_ARGS(root.ReleaseAndGetAddressOf()))) &&
                   createStore(NativeComputeRootSrv(4))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   createStore(NativeComputeRootSrv(1,0x11014fad))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   SUCCEEDED(createStore(NativeComputeRootSrv())) && pso,
                   "compute root SRV declaration and RAW control")) return false;
        using SetRootSrv = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*,UINT,UINT64);
        const auto setRootSrv=std::bit_cast<SetRootSrv>(listVtable[0x158 / sizeof(FARPROC)]);
        // The first VA needs a byte bias. The second leaves exactly the
        // four DWORDs required by the fixed load at byte offset twelve.
        for (const UINT first:{1u,kTableSlots-4u}) {
            if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),pso.Get()))) return false;
            setRoot(list.Get(),root.Get());
            setHeaps(list.Get(),1,tables);
            setRootSrv(list.Get(),0,pool->GetGPUVirtualAddress()+4ull*first);
            setTable(list.Get(),1,gpuStart+UINT64{kRewriteSlot+1}*increment);
            list->Dispatch(1,1,1);
            transitionOut(D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->CopyBufferRegion(readback.Get(),0,outBuffer.Get(),0,2*sizeof(UINT));
            transitionOut(D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            if (!check(SUCCEEDED(list->Close()) && submitAndWait() &&
                       SUCCEEDED(readback->Map(0,nullptr,&mapped)),"dispatch bounded root SRV")) return false;
            const auto* pair=static_cast<const UINT*>(mapped);
            const bool ok=pair[0]==canaries[first+3] && pair[1]==canaries[first+1];
            readback->Unmap(0,nullptr);
            if (!check(ok,"compute root SRV aligned bias and rebinding")) return false;
        }
        root=savedRoot;
        multi[0]=savedParam;
        std::puts("PASS: bounded compute root SRV, scalar and byte-indexed reads, VA rebinding");
    }
    {
        const auto savedRoot=root;
        D3D12_DESCRIPTOR_RANGE moved{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,8,3,0};
        multi[0].DescriptorTable={1,&moved};
        if (!check(SUCCEEDED(s.api.serialize(&rootDesc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
                   SUCCEEDED(titleDevice->CreateRootSignature(0,rootBlob->GetBufferPointer(),
                       rootBlob->GetBufferSize(),IID_PPV_ARGS(root.ReleaseAndGetAddressOf()))) &&
                   createStore(NativeUnusedAnchor(0x79))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   createStore(NativeUnusedAnchor(0x78,0x28))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   SUCCEEDED(createStore(NativeUnusedAnchor())) && pso &&
                   SUCCEEDED(recordMulti(20,false)) && submitAndWait() &&
                   SUCCEEDED(readback->Map(0,nullptr,&mapped)),
                   "unused table entry proves compact relocation only with matching PRIV")) return false;
        const UINT actual=*static_cast<const UINT*>(mapped);
        readback->Unmap(0,nullptr);
        if (!check(actual==canaries[3]+20,"relocated unused entry preserves the active ordinal")) return false;
        root=savedRoot;
        multi[0].DescriptorTable={1,&ranges[0]};
    }
    {
        const auto savedRoot=root;
        const auto original=rootDesc.Desc_1_0;
        D3D12_DESCRIPTOR_RANGE outputRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,9,2,0};
        D3D12_ROOT_PARAMETER params[]{multi[0],multi[2]};
        params[0].DescriptorTable={1,&outputRange};
        rootDesc.Desc_1_0={2,params,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_NONE};
        const auto makeRoot=[&] {
            return SUCCEEDED(s.api.serialize(&rootDesc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
                   SUCCEEDED(titleDevice->CreateRootSignature(0,rootBlob->GetBufferPointer(),
                       rootBlob->GetBufferSize(),IID_PPV_ARGS(root.ReleaseAndGetAddressOf())));
        };
        if (!check(makeRoot() && createStore(NativeProjectedOutput())==DXGI_ERROR_UNSUPPORTED && !pso,
                   "reject compact output in a different space")) return false;
        outputRange.RegisterSpace=3;
        if (!makeRoot()) return false;
        // Keep the first root live while crossing the old 4096-entry cliff.
        // Reuse it below for both rejection and a real dispatch/readback.
        const auto retainedRoot=root;
        for (UINT i=0;i<4097;++i) {
            outputRange.RegisterSpace=4+i;
            if (!makeRoot()) return false;
        }
        outputRange.RegisterSpace=3;
        root=retainedRoot;
        if (!check(createStore(NativeProjectedOutput(true))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   createStore(NativeProjectedOutput(false,0xa0))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   SUCCEEDED(createStore(NativeProjectedOutput())) && pso &&
                   recordMulti(21,true)==E_NOTIMPL && SUCCEEDED(recordMulti(21,false)) && submitAndWait() &&
                   SUCCEEDED(readback->Map(0,nullptr,&mapped)),
                   "unique compact output, reject ambiguity, PRIV mismatch and wrong live ordinal")) return false;
        const UINT value=*static_cast<const UINT*>(mapped);
        readback->Unmap(0,nullptr);
        if (!check(value==canaries[3]+21,"compact output preserves physical SRV and UAV ordinals")) return false;
        const auto typedProjection=[&](ProjectedFormat format) {
            return createStore(NativeProjectedOutput(true,0xc0,UINT_MAX,ProjectedGap::None,format));
        };
        if (!check(typedProjection(ProjectedFormat::WrongStride)==DXGI_ERROR_UNSUPPORTED && !pso &&
                   typedProjection(ProjectedFormat::WrongRegister)==DXGI_ERROR_UNSUPPORTED && !pso &&
                   typedProjection(ProjectedFormat::ReadOnlyOutput)==DXGI_ERROR_UNSUPPORTED && !pso &&
                   SUCCEEDED(typedProjection(ProjectedFormat::Typed)) && pso &&
                   recordMulti(20,false)==E_NOTIMPL,
                   "typed projection needs matching PSV and a FORMAT store to every physical UAV")) return false;
        auto typedInput=inputDesc;
        typedInput.Format=DXGI_FORMAT_R32_UINT;
        typedInput.Buffer.StructureByteStride=0;
        createSRV(titleDeviceVoid,pool.Get(),&typedInput,slotHandle(kRewriteSlot));
        auto typedOutput=uav;
        typedOutput.Format=DXGI_FORMAT_R32_UINT;
        typedOutput.Buffer.StructureByteStride=0;
        for (UINT i=0;i<2;++i) {
            typedOutput.Buffer.FirstElement=i;
            titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&typedOutput,slotHandle(kRewriteSlot+1+i));
        }
        if (!check(checkPair(NativeProjectedOutput(true,0xc0,UINT_MAX,ProjectedGap::None,ProjectedFormat::Typed),
                             canaries[0]+20u,canaries[0]+21u),
                   "typed output projection preserves both physical writes and their order")) return false;
        createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(kRewriteSlot));
        titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&uav,slotHandle(kRewriteSlot+1));
        // The input SRV and trailing CBV delimit two physical UAVs.
        // Changing the trailing descriptor to an SRV must fail Close,
        // even though the public creation table mentions only a UAV.
        auto secondOutput=uav;
        secondOutput.Buffer.FirstElement=1;
        titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&secondOutput,slotHandle(kRewriteSlot+2));
        createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(kRewriteSlot+3));
        if (!check(createStore(NativeProjectedOutput(true,0xa0,252))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   SUCCEEDED(createStore(NativeProjectedOutput(true,0x80,252))) && pso &&
                   recordMulti(22,false)==E_NOTIMPL,
                   "projected UAV interval requires the declared trailing CBV")) return false;
        D3D12_CONSTANT_BUFFER_VIEW_DESC tailCbv{pool->GetGPUVirtualAddress(),256};
        titleDevice->CreateConstantBufferView(&tailCbv,slotHandle(kRewriteSlot+3));
        if (!check(SUCCEEDED(recordMulti(22,false)) && submitAndWait() &&
                   SUCCEEDED(readback->Map(0,nullptr,&mapped)),
                   "submit projected UAV interval with both input descriptors")) return false;
        const UINT bounded=*static_cast<const UINT*>(mapped);
        readback->Unmap(0,nullptr);
        if (!check(bounded==canaries[3]+22+canaries[63],"projected table reads the last CBV word")) return false;
        // The underlying allocation is larger than this direct GPU-VA
        // descriptor. Its first out-of-view word must not be readable.
        if (!check(SUCCEEDED(createStore(NativeProjectedOutput(true,0x80,256))) && pso &&
                   recordMulti(22,false)==E_NOTIMPL,"reject a read past the direct CBV")) return false;
        // Unused t3 precedes the actual t7. Give both valid but distinct
        // contents so compacting the guest ordinal changes the readback.
        const auto sparse=[&](ProjectedGap gap) { return createStore(NativeProjectedOutput(true,0x80,252,gap)); };
        if (!check(sparse(ProjectedGap::ReadUnusedSrv)==DXGI_ERROR_UNSUPPORTED && !pso &&
                   sparse(ProjectedGap::BadDeclaration)==DXGI_ERROR_UNSUPPORTED && !pso &&
                   sparse(ProjectedGap::UnusedUav)==DXGI_ERROR_UNSUPPORTED && !pso &&
                   SUCCEEDED(sparse(ProjectedGap::UnusedSrv)) && pso,
                   "unused physical SRV requires matching declarations and no SMEM access")) return false;
        auto shiftedInput=inputDesc;
        shiftedInput.Buffer.FirstElement=1;
        createSRV(titleDeviceVoid,pool.Get(),&shiftedInput,slotHandle(kRewriteSlot+1));
        titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&uav,slotHandle(kRewriteSlot+2));
        titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&secondOutput,slotHandle(kRewriteSlot+3));
        titleDevice->CreateConstantBufferView(&tailCbv,slotHandle(kRewriteSlot+4));
        if (!check(SUCCEEDED(recordMulti(24,false)) && submitAndWait() &&
                   SUCCEEDED(readback->Map(0,nullptr,&mapped)),"submit sparse SRV projection")) return false;
        const UINT shiftedValue=*static_cast<const UINT*>(mapped);
        readback->Unmap(0,nullptr);
        if (!check(shiftedValue==canaries[7]+24+canaries[63],"unreflected SRV keeps its physical slot")) return false;
        titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&uav,slotHandle(kRewriteSlot+1));
        // The creation root reserves two UAVs. The shader still reads
        // its physical SRV at zero. An invalid live slot must fail Close.
        outputRange.NumDescriptors=2;
        if (!check(makeRoot() && createStore(NativeProjectedOutput(true))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   createStore(NativeProjectedOutput(false,0xa0))==DXGI_ERROR_UNSUPPORTED && !pso &&
                   SUCCEEDED(createStore(NativeProjectedOutput())) && pso &&
                   recordMulti(23,true)==E_NOTIMPL && SUCCEEDED(recordMulti(23,false)) && submitAndWait() &&
                   SUCCEEDED(readback->Map(0,nullptr,&mapped)),
                   "equal-width UAV root requires a complete mixed physical table")) return false;
        const UINT preserved=*static_cast<const UINT*>(mapped);
        readback->Unmap(0,nullptr);
        if (!check(preserved==canaries[3]+23,"mixed table under UAV-only root")) return false;
        root=savedRoot;
        rootDesc.Desc_1_0=original;
        std::puts("PASS: projected output, full physical table, wrong space and ambiguous output rejection");
    }
    if (!check(CheckNativeVectorRound(createStore,checkPair),"native vector floor and modifiers")) return false;
    const auto rejectNative=[&](std::vector<uint8_t> code) {
        return createStore(std::move(code))==DXGI_ERROR_UNSUPPORTED && !pso;
    };
    if (!check(rejectNative(NativeBufferCount(16,13)) && rejectNative(NativeBufferCount(16,15)) &&
               rejectNative(NativeBufferCount(16,14,0xbf800000)) &&
               checkPair(NativeBufferCount(16),2,2),
               "structured SRV count, address, format and pending descriptor rejection")) return false;
    {
        // The view spans three DWORDs at a nonzero offset. A stride-one
        // descriptor counts its twelve visible bytes, not the allocation.
        auto raw=makePoolSrvDesc(4);
        raw.Format=DXGI_FORMAT_R32_TYPELESS;
        raw.Buffer.Flags=D3D12_BUFFER_SRV_FLAG_RAW;
        raw.Buffer.NumElements=3;
        createSRV(titleDeviceVoid,pool.Get(),&raw,slotHandle(kRewriteSlot));
        if (!check(recordMulti(20,false)==E_NOTIMPL && checkPair(NativeBufferCount(1),12,12),
                   "RAW byte count and incompatible structured binding")) return false;
        createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(kRewriteSlot));
    }
    if (!check(checkPair(CheckedRelativeLoop(),canaries[0],canaries[0]+62u),
               "runtime M0 loop selects the last initialized VGPR")) return false;
    if (!check(rejectNative(CarriedRelativeLoop(false)) &&
               checkPair(CarriedRelativeLoop(),canaries[0],canaries[0]+62u),
               "runtime M0 loop reads a completed prior-iteration load")) return false;
    const auto expectFault=[&](UINT argument, UINT first, UINT second) {
        // Isolate the deliberately failed publication from subsequent
        // work. A signal queued before retirement must never land.
        ComPtr<ID3D12CommandQueue> faultQueue;
        ComPtr<ID3D12Fence> blocked;
        if (!check(SUCCEEDED(titleDevice->CreateCommandQueue(&queueDesc,IID_PPV_ARGS(&faultQueue))) &&
                   SUCCEEDED(desktop->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&blocked))) &&
                   SUCCEEDED(recordMulti(argument,false)),"record checked compute read")) return false;
        ID3D12CommandList* work[]{list.Get()};
        faultQueue->ExecuteCommandLists(1,work);
        const auto deadline=GetTickCount64()+3000;
        HRESULT hr=S_OK;
        while (SUCCEEDED(hr) && GetTickCount64()<deadline && !blocked->GetCompletedValue()) {
            Sleep(1);
            hr=signal(faultQueue.Get(),blocked.Get(),1);
        }
        if (hr!=DXGI_ERROR_UNSUPPORTED) std::fprintf(stderr,"compute fault publication hr=%08lx\n",hr);
        if (!check(hr==DXGI_ERROR_UNSUPPORTED && !blocked->GetCompletedValue() &&
                   SUCCEEDED(readback->Map(0,nullptr,&mapped)),"propagate compute read fault")) return false;
        const auto* words=static_cast<const UINT*>(mapped);
        const bool untouched=words[0]==first && words[1]==second;
        readback->Unmap(0,nullptr);
        return check(untouched,"faulted wave did not reach its store");
    };
    if (!expectFault(5,canaries[0],canaries[0]+62u) ||
        // A later write to v5 can participate on the second iteration.
        // The same binary must fault on root 3 before that first write,
        // including when another MOVRELD initialized a different VGPR.
        !check(checkPair(CheckedRelativeGap(0x7e0a0280),canaries[0],1u+2u*canaries[0]) &&
               expectFault(3,canaries[0],1u+2u*canaries[0]) &&
               checkPair(CheckedRelativeGap(),canaries[0],1u+2u*canaries[0]) &&
               expectFault(3,canaries[0],1u+2u*canaries[0]),"M0 interior gap and backedge definition") ||
        !check(rejectNative(CheckedRelativeGap(0xbf800000,12)) &&
               checkPair(CheckedRelativeGap(0xbf800000,20),canaries[0],2u+2u*canaries[0]) &&
               expectFault(4,canaries[0],2u+2u*canaries[0]),"M0 numeric lane and sparse fault")) return false;
    std::puts("PASS: dynamic M0, disjoint source ranges and GPU faults before undefined reads");
    if (!check(checkPair(CheckedBitfield(),canaries[0],0x12345668u) &&
               expectFault(4,canaries[0],0x12345668u),
               "masked BFI writes and GPU fault before an incomplete DWORD read")) return false;
    if (!check(rejectNative(CheckedLdsCodeTable(0x01a81680)) &&
               rejectNative(CheckedLdsCodeTable(0x01a81680,0xbf8cc07f,false,true)) &&
               rejectNative(CheckedLdsCodeTable(0x01aa060b,0xbf800000)) &&
               checkPair(CheckedLdsCodeTable(),canaries[0]+41u,42u) &&
               expectFault(21,canaries[0]+41u,42u) &&
               expectFault(1u<<29,canaries[0]+41u,42u),
               "LDS code index, straddling tuple and high address carry")) return false;
    if (!check(rejectNative(CheckedLdsCodeTable(0x01a81681,0xbf8cc07f,true)) &&
               checkPair(CheckedLdsCodeTable(0x01a81680,0xbf8cc07f,true,true),canaries[0]+41u,42u) &&
               checkPair(CheckedLdsCodeTable(0x01a81680,0xbf8cc07f,true),canaries[0]+41u,42u) &&
               expectFault(21,canaries[0]+41u,42u),
               "DWORD LDS code offset, nonzero high addend and straddling tuple")) return false;
    if (!check(rejectNative(ShortWaveExchange(1,false)) &&
               rejectNative(ShortWaveExchange(1,true,false)) &&
               checkPair(ShortWaveExchange(1),7u,canaries[0]+7u) &&
               checkPair(ShortWaveExchange(36),32u,canaries[0]+7u),
               "short Wave64 dormant lanes, guest local IDs and EXEC restore")) return false;
    if (!check(rejectNative(SignedIndexCodeTable(0x3006049e)) &&
               rejectNative(SignedIndexCodeTable(0x3006049f,0x7e040206)) &&
               rejectNative(SignedIndexCodeTable(0x3006049f,0x7e060206)) &&
               rejectNative(SignedIndexCodeTable(0x3006049f,0xbf800000,true,true)) &&
               rejectNative(SignedIndexCodeTable(0x3006049f,0xbf800000,false,true,true)) &&
               checkPair(SignedIndexCodeTable(0x3006049f,0xbf800000,false,false,true),9u,10u) &&
               checkPair(SignedIndexCodeTable(0x3006049f,0xbf800000,true),3u,4u) &&
               checkPair(SignedIndexCodeTable(),41u,42u) &&
               expectFault(UINT_MAX,41u,42u) && expectFault(1u<<29,41u,42u),
               "signed table index, stale sign word, negative and high-word faults")) return false;
    if (!check(rejectNative(PackedFieldCodeTable(70)) && rejectNative(PackedFieldCodeTable(71)) &&
               checkPair(PackedFieldCodeTable(),53u,54u),
               "packed field selects a complete record inside the counted code table")) return false;
    if (!check(rejectNative(LoopFieldCodeTable(true)) && checkPair(LoopFieldCodeTable(),3u,4u),
               "code offset retains only fields untouched by every backedge")) return false;
    if (!check(CheckNativeIntegerOps(rejectNative,checkPair,canaries[0]),
               "GFX10 wide predicates, SDWA, alignment, integer bounds and whole quad")) return false;
    if (!CheckNativePermutations(rejectNative,checkPair,check,canaries[0])) return false;
    if (!check(CheckNativeWaveOps(rejectNative,checkPair,canaries[0]),
               "wave32 scalar ballots, lane saves, prefix counts and odd registers")) return false;
    if (!check(CheckNativeDppBinary(rejectNative,checkPair,canaries[0]),
               "DPP8 floating and integer binary operations")) return false;
    if (!check(CheckNativeSdwaBinary(rejectNative,checkPair,canaries[0]),
               "SDWA binary forms")) return false;
    if (!check(CheckNativeDppFmac(rejectNative,checkPair,canaries[0]),
               "DPP FMAC accumulator snapshot")) return false;
    if (!check(CheckNativeBranchGap(rejectNative,checkPair,canaries[0]),
               "branch gap kinds remain rejected pending ISA evidence")) return false;
    if (!check(CheckNativeSdwaUnary(rejectNative,checkPair,canaries[0]),
               "SDWA unary forms")) return false;
    if (!check(CheckNativeSdwaCarry(rejectNative,checkPair,canaries[0]),
               "SDWA carry forms")) return false;
    if (!check(CheckNativeSdwaMulHi(rejectNative,checkPair,canaries[0]),
               "i24 high products and PKRTZ")) return false;
    if (!check(CheckNativeDppExtra(rejectNative,checkPair,canaries[0]),
               "DPP i24/FMAC/PKRTZ/FMAC_F16 forms")) return false;
    if (!check(CheckNativeBranchSoppGap(rejectNative,checkPair,canaries[0],expectFault),
               "SOPP fallthrough forms, canonical immediates and rejected kinds")) return false;
    if (!check(rejectNative(Wave32Predicates(false)) && rejectNative(Wave32Predicates(true,true)) &&
               checkPair(Wave32Predicates(),canaries[0],20),
               "single-word wave32 predicates and adjacent SGPR preservation")) return false;
    if (!check(checkPair(BitScanLoop(0x7e027500,0x7e000300),0xc0000000u,30) &&
               checkPair(BitScanLoop(0x7e027700,0x7e007300),0,2) &&
               checkPair(BitScanLoop(0x7e027280,0x7e0076c1),UINT_MAX,UINT_MAX) &&
               createStore(BitScanLoop(0x7e027500,0x7e000300,0x91028002))==DXGI_ERROR_UNSUPPORTED && !pso,
               "reverse bits, high and low scans, bounded scalar reduction")) return false;
    if (!check(CheckNativeRayNodes(desktop,readback.Get(),createStore,
            [&](ID3D12Resource* nodes,const D3D12_SHADER_RESOURCE_VIEW_DESC& view) {
                createSRV(titleDeviceVoid,nodes,&view,slotHandle(kRewriteSlot));
            },[&]{return recordMulti(20,false);},submitAndWait),
            "resource-relative BVH box ordering, triangle weights and descriptor bounds")) return false;
    createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(kRewriteSlot));
    std::puts("PASS: raw BVH, FP16/FP32 boxes, triangle winding, barycentric numerators and misses");
    if (!check(SUCCEEDED(s.api.serialize(&rootDesc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
               CheckNativePagedReads(copy,rootBlob.Get()),
               "paged BVH and SMEM/GLOBAL address packing, page carry and missing tail fault")) return false;
    std::puts("PASS: BVH E6/E7 dynamic bases, split FP32 node, SMEM, split GLOBAL pair and missing page");
    if (!check(createStore(NativeRawBufferRead(8))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(NativeRawBufferRead(4,0xe0102000u))==DXGI_ERROR_UNSUPPORTED && !pso &&
               SUCCEEDED(createStore(NativeRawBufferRead())) && pso && recordMulti(20,false)==E_NOTIMPL,
               "DWord SRV requires matching RAW stride and unformatted load")) return false;
    inputDesc.Buffer.StructureByteStride=4;
    createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(kRewriteSlot));
    if (!check(checkPair(NativeRawBufferRead(),canaries[1],1),"typed declaration with a RAW DWORD alias")) return false;
    // FORMAT_X cannot read through the RAW alias. The shader is valid,
    // but Close must reject the wrong view before any GPU work runs.
    const auto typedRead=NativeRawBufferRead(4,0xe0002000u);
    if (!check(SUCCEEDED(createStore(typedRead)) && pso && recordMulti(20,false)==E_NOTIMPL,
               "reject RAW alias for FORMAT_X")) return false;
    inputDesc.Buffer.StructureByteStride=0;
    inputDesc.Format=DXGI_FORMAT_R32_FLOAT;
    createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(kRewriteSlot));
    if (!check(recordMulti(20,false)==E_NOTIMPL,"reject float alias for UINT SRV")) return false;
    inputDesc.Format=DXGI_FORMAT_R32_UINT;
    createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(kRewriteSlot));
    if (!check(checkPair(typedRead,canaries[1],1),"R32_UINT formatted SRV")) return false;
    if (!check(SUCCEEDED(createStore(NativeMixedBufferView(false))) && pso &&
               SUCCEEDED(createStore(NativeMixedBufferView(true))) && pso,
               "mixed typed and RAW accesses on one DwordSrv (translation)")) return false;
    if (!check(CheckNativeMixedBufferView(createStore,checkPair,canaries[1],canaries[2]),
               "mixed typed and RAW accesses on one DwordSrv")) return false;
    // CAS compares against the first DWORD left by the R32_UINT read above.
    inputDesc.Format=DXGI_FORMAT_UNKNOWN;
    inputDesc.Buffer.StructureByteStride=16;
    createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(kRewriteSlot));
    if (!check(createStore(BufferCompareSwap(0xbf800000))==DXGI_ERROR_UNSUPPORTED && !pso &&
               checkPair(BufferCompareSwap(),20,canaries[1]) &&
               checkPair(BufferCompareSwap(),20,20),
               "buffer CAS success, mismatch, returned value and required wait")) return false;
    // The same low opcode bits describe FORMAT_XYZW and FORMAT_D16_XYZW.
    // Check both the descriptor class and all four half channels, including
    // subnormal low halves and a destination overlapping the address VGPR.
    const auto packedRead=NativeRawBufferRead(4,0xe20c2000u);
    inputDesc.Buffer.StructureByteStride=0;
    inputDesc.Format=DXGI_FORMAT_R32_UINT;
    createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(kRewriteSlot));
    if (!check(SUCCEEDED(createStore(packedRead)) && pso && recordMulti(20,false)==E_NOTIMPL,
               "reject R32_UINT alias for D16 float vector load")) return false;
    if (!check(SUCCEEDED(createStore(NativePrefixFloatRead())) && pso && recordMulti(20,false)==E_NOTIMPL,
               "reject R32_UINT alias for XY float SRV")) return false;
    {
        // Both packed source words must exist, even when the verified
        // output format stores only the first component.
        auto scalarOut=uav;
        scalarOut.Buffer.StructureByteStride=0;
        scalarOut.Buffer.NumElements=1;
        scalarOut.Format=DXGI_FORMAT_R32G32_FLOAT;
        titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&scalarOut,slotHandle(kRewriteSlot+1));
        if (!check(rejectNative(NativeD16StorePrefix(true)) && SUCCEEDED(createStore(NativeD16StorePrefix())) &&
                   pso && recordMulti(20,false)==E_NOTIMPL,"D16 high word and bound arity")) return false;
        scalarOut.Format=DXGI_FORMAT_R32_FLOAT;
        scalarOut.Buffer.NumElements=2;
        titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&scalarOut,slotHandle(kRewriteSlot+1));
        if (!check(checkPair(NativeD16StorePrefix(),0x3f800000u,0x3f000000u),
                   "D16 XYZW store into a validated scalar float UAV")) return false;
        // The preceding dispatch left 1.0 and 0.5 in this same allocation.
        if (!check(rejectNative(NativeUavPrefixRead(0xe0100000)) &&
                   rejectNative(NativeUavPrefixRead(0xe0c80000)) &&
                   SUCCEEDED(createStore(NativeUavPrefixRead())) && pso &&
                   recordMulti(20,false)==E_NOTIMPL,"UAV width locked by writes and checked at Close")) return false;
        scalarOut.Format=DXGI_FORMAT_R32G32_FLOAT;
        scalarOut.Buffer.NumElements=1;
        titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&scalarOut,slotHandle(kRewriteSlot+1));
        if (!check(checkPair(NativeUavPrefixRead(),0x3f000000u,0x3f800000u+(canaries[0]&0xffffu)),
                   "FORMAT_X followed by XY and a bit-preserving store to one float UAV")) return false;
        scalarOut.Format=DXGI_FORMAT_R32_UINT;
        scalarOut.Buffer.NumElements=2;
        titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&scalarOut,slotHandle(kRewriteSlot+1));
        if (!check(rejectNative(NativeMaskedTypedStore(true)) &&
                   checkPair(NativeMaskedTypedStore(),canaries[0],2u),
                   "masked FORMAT store verifies all source words")) return false;
        titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&uav,slotHandle(kRewriteSlot+1));
    }
    inputDesc.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;
    createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(kRewriteSlot));
    if (!check(checkPair(packedRead,canaries[2],canaries[3]),"D16 packed float buffer load")) return false;
    inputDesc.Format=DXGI_FORMAT_R32G32_FLOAT;
    createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(kRewriteSlot));
    if (!check(checkPair(NativePrefixFloatRead(),canaries[2],canaries[0]),
               "FORMAT_X followed by XY on one float SRV")) return false;
    inputDesc.Format=DXGI_FORMAT_R32G32B32A32_FLOAT;
    createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(kRewriteSlot));
    if (!check(checkPair(NativePrefixFloatRead(true),canaries[5],canaries[0]),
               "FORMAT_XY followed by XYZW on one float SRV")) return false;
    inputDesc.Format=DXGI_FORMAT_UNKNOWN;
    inputDesc.Buffer.StructureByteStride=16;
    createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(kRewriteSlot));
    // Use the same two descriptors with a packed SNORM load, an explicit
    // UINT format and a scalar base displacement across structure boundaries.
    const auto readPair=[](UINT op, UINT operands, UINT address=0) {
        return TwoTableProgram({0x7e0002ff,address,op,operands,0xbf8c3f70,0xe0740000,0x80040000});
    };
    if (!check(rejectNative(readPair(0xe8c31000,0x80030000)) &&
               rejectNative(readPair(0xe0340003,0x80030000)) &&
               rejectNative(readPair(0xe9e31003,0x80030000,1)) &&
               checkPair(readPair(0xe0341003,0x80030000,1),canaries[1],canaries[2]) &&
               checkPair(readPair(0xe0341003,0x80030000,0xfffffffdu),0,0) &&
               checkPair(readPair(0xe0341003,0x80030000,9),0,0) &&
               checkPair(readPair(0xe8c11000,0x80030000),0,std::bit_cast<UINT>(-24304.0f/32767.0f)) &&
               checkPair(readPair(0xe9e31004,0x80030000),1,0) &&
               checkPair(readPair(0xe0342000,0x06030000),canaries[5],canaries[6]),
               "MTBUF SNORM, UINT and structured SOFFSET byte addressing")) return false;
    const UINT sum=canaries[4]+canaries[5]+canaries[6];
    const UINT added=sum+canaries[0];
    if (!check(checkPair(IndexedBufferShader(0xbf8c3f70,4,0x10000000),canaries[4],0) &&
               checkPair(IndexedBufferShader(),sum,canaries[6]) &&
               checkPair(AtomicBufferShader(true),added,sum) &&
               checkPair(AtomicBufferShader(false),added+64u*canaries[1],sum),
               "indexed loads, stores, signed scalar offset, atomic add and wave64 broadcast")) return false;
    std::puts("PASS: native indexed buffers, overflowing index, atomic return and 64-lane accumulation");
    // s6 holds +20; s20 reads the negative canary. GLC replaces v1
    // with the old bits; without GLC it remains the signed operand.
    const auto extrema=[](UINT op, UINT source, UINT wait=0xbf8c3f70) {
        return TwoTableProgram({
            0xf4200506,0xfa000000,0xbf8cc07f,0x7e000280,source,
            op,0x80040100,wait,0xe0700004,0x80040100
        });
    };
    if (!check(rejectNative(extrema(0xe0d42001,0x7e020214)) &&
               rejectNative(extrema(0xe0dc2010,0x7e020206)) &&
               rejectNative(extrema(0xe0d46000,0x7e020214,0xbf800000)) &&
               checkPair(readPair(0xe0340000,0x80030000),canaries[0],canaries[1]) &&
               checkPair(extrema(0xe0dc6000,0x7e020206),20,canaries[0]) &&
               checkPair(extrema(0xe0d46000,0x7e020214),canaries[0],20) &&
               checkPair(extrema(0xe0dc2000,0x7e020206),20,20) &&
               checkPair(extrema(0xe0d42000,0x7e020214),canaries[0],canaries[0]),
               "signed structured min/max, return bits, wait and field bounds")) return false;
    if (!check(createStore(LocalPairShader(23))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(LocalPairShader(24,0xd8e22000))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(LocalPairShader(24,0xd8e03000))==DXGI_ERROR_UNSUPPORTED && !pso &&
               checkPair(LocalPairShader(),1023,canaries[1]+1023),
               "LDS allocation, GDS rejection, paired offsets and group barrier")) return false;
    std::puts("PASS: native 12 KiB LDS, paired ST64 operations and 1024-thread exchange");
    if (!check(rejectNative(LocalSubwordShader(0xd8f001ff)) &&
               rejectNative(LocalSubwordShader(0xd8e8003c,0xd8f001fe,0xd8780000,0xd87c0180,0xbf8c3f70)) &&
               rejectNative(LocalSubwordShader(0xd8e8003c,0xd8f001fe,0xd8780000,0xd87c0180,0xbf8cc17f,3)) &&
               rejectNative(LocalSubwordShader(0xd8e8003c,0xd8f001fe,0xd87a0000)) &&
               checkPair(LocalSubwordShader(),0xc0bfbebdu,0x80c080bfu) &&
               checkPair(LocalSubwordShader(0xd8e8003c,0xd8f001fe),0xbdu,0x80c0u) &&
               checkPair(LocalSubwordShader(0xd8e4003c,0xd8ec01fe),0xffffffbdu,0xffff80c0u) &&
               checkPair(LocalSubwordShader(0xda94003c,0xda9801fe),0xffbd0001u,0xa11080c0u) &&
               checkPair(LocalSubwordShader(0xd8d8003c,0xd8d801fc,0xda800000,0xda840180),
                         0x10101010u,0xa110a110u),
               "LDS byte and halfword lane packing, extension, D16 and range checks")) return false;
    std::puts("PASS: LDS subword exchange, concurrent updates and last aligned halfword");
    constexpr UINT nestedThird=160u*4u*28u+216u*25u;
    if (!check(rejectNative(RepeatedForwardArms(true)) &&
               rejectNative(RepeatedForwardArms(true,true)) &&
               checkPair(RepeatedForwardArms(),canaries[0]+1024u*(2u*13u+16u),20u) &&
               checkPair(RepeatedForwardArms(false,true),canaries[0]+nestedThird*2u,20u+nestedThird),
               "repeated forward blocks preserve Wave64 votes and validate the last arm")) return false;
    const UINT high=static_cast<UINT>((UINT64{canaries[0]}*canaries[0])>>32);
    const UINT permuted=(high&0xff000000u)|(canaries[0]&0x00ffffffu);
    constexpr UINT waveStarts=2u*64u*64u*(15u*16u/2u);
    if (!check(createStore(WaveLoopShader(13))==DXGI_ERROR_UNSUPPORTED && !pso &&
               rejectNative(WaveLoopShader(14,65)) &&
               checkPair(ScalarLoopShader(),2,permuted) &&
               checkPair(WaveLoopShader(),2+2050,permuted+waveStarts) &&
               checkPair(WaveLoopShader(14,64),2+2*2050,permuted+2*waveStarts),
               "scalar countdown, wave exits, first active lanes and accumulation")) return false;
    std::puts("PASS: native scalar and wave loops, 2050 visits across 16 guest waves");
    if (!check(createStore(BallotLoopShader(0xd8c00002))==DXGI_ERROR_UNSUPPORTED && !pso &&
               checkPair(BallotLoopShader(0xd8c00000,true),canaries[0]+1+63+62,canaries[0]+64+64+63) &&
               checkPair(BallotLoopShader(),canaries[0]+1+63+62,canaries[0]+64+64+63),
               "direct VCC loop, paired wave64 ballot, LDS CAS and returning add")) return false;
    std::puts("PASS: independent wave64 exits, ranks, lane 63 and LDS atomics");
    if (!check(createStore(RelativePackShader(0x00060b03))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(RelativePackShader(0x00060303,3))==DXGI_ERROR_UNSUPPORTED && !pso &&
               checkPair(RelativePackShader(),0x1f000000u,canaries[0]),
               "relative destinations, conditional unroll and subword padding")) return false;
    std::puts("PASS: M0-relative destinations, conditional loop and byte selection");
    if (!check(createStore(OutlinedLoads(0x4a0c0a06))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(OutlinedLoads(0x4a0c0806,0xbf82ffed))==DXGI_ERROR_UNSUPPORTED && !pso &&
               checkPair(OutlinedLoads(),canaries[0]+20,20),
               "ordered VM loads, invalid epilogue edge and wave exchange")) return false;
    std::puts("PASS: vmcnt(1) retires only the older load, shared epilogue reads lane zero");
    createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(20));
    if (!check(createStore(DirectStructuredLoad(1,6))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(DirectStructuredLoad(1,5,0xbf800000))==DXGI_ERROR_UNSUPPORTED && !pso &&
               checkPair(DirectStructuredLoad(),canaries[0]+canaries[5],canaries[6]) &&
               checkPair(DirectStructuredLoad(UINT_MAX),canaries[0],0),
               "direct SRV stride, overwritten operands, invalid element and sampler heap")) return false;
    if (!check(rejectNative(DirectBufferCount(21)) && rejectNative(DirectBufferCount(23)) &&
               rejectNative(DirectBufferCount(22,0xbf800000)) &&
               checkPair(DirectBufferCount(),canaries[0],inputDesc.Buffer.NumElements),
               "direct structured NUM_RECORDS, adjacent fields and pending descriptor")) return false;
    std::puts("PASS: direct heap SRV index and live stride");
    {
        auto shifted=inputDesc;
        shifted.Buffer.FirstElement=16;
        createSRV(titleDeviceVoid,pool.Get(),&shifted,slotHandle(20));
        const auto address=(pool->GetGPUVirtualAddress()+
            shifted.Buffer.FirstElement*shifted.Buffer.StructureByteStride)>>8;
        const UINT low=canaries[0]+UINT(address),addressHigh=UINT(address>>32);
        if (!check(rejectNative(DirectBufferAddress(0x1ffff)) &&
                   rejectNative(DirectBufferAddress(0xffff,0xbf800000)) &&
                   checkPair(DirectBufferAddress(),low,addressHigh) &&
                   expectFault(1u<<21,low,addressHigh),
                   "direct SRV address, shifted view, metadata bits, wait and heap bound")) return false;
        createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(20));
    }
    if (!check(createStore(DirectScalarLoad(0xba800241))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(DirectScalarLoad(0xba80f814,0xbf800000))==DXGI_ERROR_UNSUPPORTED && !pso &&
               checkPair(DirectScalarLoad(),canaries[0]+canaries[7],0) &&
               checkPair(DirectStructuredLoad(16,5,0xbf8cc07f,0xe0341004),canaries[0]+canaries[5],canaries[6]) &&
               checkPair(DirectStructuredLoad(0xfffffffcu,5,0xbf8cc07f,0xe0341004),canaries[0],0),
               "scratch setup, direct SMEM extent, byte offset and wrap")) return false;
    std::puts("PASS: direct scalar and byte-addressed vector heap reads");
    {
        auto typed=uav;
        typed.Buffer.StructureByteStride=0;
        typed.Buffer.NumElements=1;
        if (!check(rejectNative(DirectFormattedStore(0,0xbf800000)),
                   "direct typed store requires a completed descriptor load")) return false;
        for (auto fmt:{DXGI_FORMAT_R32G32_UINT,DXGI_FORMAT_R32G32_SINT,DXGI_FORMAT_R32G32_FLOAT}) {
            typed.Format=fmt;
            titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&typed,slotHandle(20));
            if (!check(checkPair(DirectFormattedStore(),canaries[0],0x3f800000u) &&
                       checkPair(DirectFormattedStore(1),canaries[0],0x3f800000u),
                       "direct typed UAV store, numeric class and adjacent element rejection")) return false;
        }
        std::puts("PASS: direct typed UAV store, live UINT/SINT/FLOAT rewrites and element bound");
        if (!check(CheckDirectTextureStore(desktop,copy,pixels.Get(),canaries[0],rejectNative,
                [&](ID3D12Resource* texture,const D3D12_UNORDERED_ACCESS_VIEW_DESC& view) {
                    titleDevice->CreateUnorderedAccessView(texture,nullptr,&view,slotHandle(20));
                },checkPair),"direct Texture2D UAV stores, descriptor integrity and texel bounds")) return false;
        titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&typed,slotHandle(20));
        // The same heap now holds a buffer. A texture handle must never
        // be formed, and the later control write must not reach the GPU.
        if (!check(SUCCEEDED(createStore(DirectTextureStore(0xf40c0504,0xbf8cc07f,0xbe9c0380))) &&
                   expectFault(20,canaries[0],20u),
                   "direct texture write through a buffer descriptor")) return false;
        std::puts("PASS: direct Texture2D FLOAT/UINT/SINT, packed A16/D16, XY bounds and invalid descriptor");
        const auto savedRoot=root;
        const auto original=rootDesc.Desc_1_0;
        D3D12_DESCRIPTOR_RANGE sole{D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,9,3,0};
        D3D12_ROOT_PARAMETER params[]{multi[0],multi[2]};
        params[0].DescriptorTable={1,&sole};
        rootDesc.Desc_1_0={2,params,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_NONE};
        const auto makeRoot=[&] {
            return SUCCEEDED(s.api.serialize(&rootDesc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
                   SUCCEEDED(titleDevice->CreateRootSignature(0,rootBlob->GetBufferPointer(),
                       rootBlob->GetBufferSize(),IID_PPV_ARGS(root.ReleaseAndGetAddressOf())));
        };
        // Renaming a constant in isolation must still fail. The two
        // independently renamed arguments retain identical physical slots.
        sole.BaseShaderRegister=6;
        if (!check(makeRoot() && rejectNative(NativeSoleOutput(false)),
                   "isolated constant rename is insufficient")) return false;
        sole.BaseShaderRegister=9;
        titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&uav,slotHandle(kRewriteSlot));
        if (!check(makeRoot() && rejectNative(NativeSoleOutput(false,0xe0)) &&
                   checkPair(NativeSoleOutput(false),20,0x3f400000u),
                   "renamed UAV and root word must agree with both physical records")) return false;
        // The registered table can have an unused suffix, but its class
        // and physical ordinals must match the projected UAV prefix.
        sole.NumDescriptors=2;
        if (!check(makeRoot() && rejectNative(NativeSoleOutput(false,0xe0)) &&
                   checkPair(NativeSoleOutput(false),20,0x3f400000u),
                   "renamed UAV prefix in wider registered table, PRIV agreement")) return false;
        D3D12_DESCRIPTOR_RANGE tail[]{{D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,9,3,0},
                                     {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,7,3,1}};
        params[0].DescriptorTable={2,tail};
        if (!check(makeRoot() && rejectNative(NativeSoleOutput(false)),
                   "incompatible public suffix")) return false;
        params[0].DescriptorTable={1,&sole};
        createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(kRewriteSlot));
        sole={D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,7,3,0};
        if (!check(makeRoot() && rejectNative(NativeSoleOutput(true,0xe0)),
                   "direct output requires the resource heap flag")) return false;
        rootDesc.Desc_1_0.Flags=D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
        typed.Format=DXGI_FORMAT_R32G32_UINT;
        titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&typed,slotHandle(20));
        if (!check(makeRoot() && rejectNative(NativeSoleOutput(true,0xe0,SoleAccess::Store,false)) &&
                   rejectNative(NativeSoleOutput(true,0xc0)) &&
                   rejectNative(NativeSoleOutput(true,0xe0,SoleAccess::DescriptorOnly)) &&
                   checkPair(NativeSoleOutput(true,0xe0),20,0x3f000000u),
                   "direct-only output requires SFI0, matching unused ordinal and actual store")) return false;
        // Preserve the preceding write as a canary. Rebind a single heap
        // slot under the same read-only PSO to exercise its live D16 check.
        createSRV(titleDeviceVoid,input.Get(),&readView,slotHandle(20));
        if (!check(rejectNative(NativeSoleOutput(true,0xc0,SoleAccess::ImageRead)) &&
                   rejectNative(NativeSoleOutput(true,0xe0,SoleAccess::ImageRead,false)) &&
                   checkPair(NativeSoleOutput(true,0xe0,SoleAccess::ImageRead),20,0x3f000000u),
                   "checked read-only image retains the root contract and leaves the output intact")) return false;
        ComPtr<ID3D12Resource> integerInput;
        const auto integerDesc=Texture2DDesc(4,4,DXGI_FORMAT_R32_UINT);
        if (FAILED(desktop->CreateCommittedResource(&props,D3D12_HEAP_FLAG_NONE,&integerDesc,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,nullptr,IID_PPV_ARGS(&integerInput)))) return false;
        auto integerView=readView;
        integerView.Format=integerDesc.Format;
        integerView.Texture2D.MipLevels=1;
        createSRV(titleDeviceVoid,integerInput.Get(),&integerView,slotHandle(20));
        if (!check(expectFault(20,20,0x3f000000u),"read-only image rejects an integer SRV for D16")) return false;
        titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&typed,slotHandle(20));
        D3D12_DESCRIPTOR_RANGE projected[]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,8,3,0},
                                          {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,2,6,0,0}};
        params[0].DescriptorTable={1,projected};
        params[1]=params[0];
        params[1].DescriptorTable={1,projected+1};
        if (!check(makeRoot() && rejectNative(NativeProjectedHeap(0xdcu)) &&
                   checkPair(NativeProjectedHeap(),canaries[0],0x3f000000u),
                   "direct heap projection requires two independent shifted anchors")) return false;
        projected[1].NumDescriptors=1;
        if (!check(makeRoot() && rejectNative(NativeProjectedHeap()),
                   "one shared name cannot project a heap root")) return false;
        projected[1].NumDescriptors=2;
        projected[1].RegisterSpace=1;
        if (!check(makeRoot() && rejectNative(NativeProjectedHeap()),
                   "reject projected table in a different register space")) return false;
        root=savedRoot;
        rootDesc.Desc_1_0=original;
        std::puts("PASS: physical UAV prefix and direct-only typed heap write without static UAV");
    }
    auto formatted=inputDesc;
    formatted.Buffer.StructureByteStride=0;
    for (const auto format:{DXGI_FORMAT_R32G32_UINT,DXGI_FORMAT_R32G32_FLOAT,DXGI_FORMAT_R32G32_SINT}) {
        formatted.Format=format;
        createSRV(titleDeviceVoid,pool.Get(),&formatted,slotHandle(20));
        if (!check(checkPair(DirectFormattedLoad(),canaries[0]+canaries[2],canaries[3]) &&
                   checkPair(DirectFormattedLoad(2),canaries[0],0) &&
                   checkPair(DirectBufferCount(),canaries[0],formatted.Buffer.NumElements),
                   "direct typed SRV component bits, numeric class and extent")) return false;
    }
    createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(20));
    if (!check(checkPair(DirectStructuredLoad(),canaries[0]+canaries[5],canaries[6]),
               "typed direct slot replaced by structured RAW view")) return false;
    if (!check(createStore(DirectImageLoad(0xbf800000))==DXGI_ERROR_UNSUPPORTED && !pso &&
               checkPair(DirectImageLoad(),canaries[0]+1,0),
               "reject pending descriptor and guard non-image slots")) return false;
    if (!check(CheckNativeIntegerTexture(desktop,copy,uploadPool.Get(),canaries.data(),
            [&](ID3D12Resource* texture,const D3D12_SHADER_RESOURCE_VIEW_DESC& view,UINT expected) {
                createSRV(titleDeviceVoid,texture,&view,slotHandle(20));
                return checkPair(DirectImageLoad(),canaries[0]+8,expected);
            }),"direct UINT/SINT texture extension, swizzle and dimensions")) return false;
    createSRV(titleDeviceVoid,input.Get(),&readView,slotHandle(20));
    if (!check(createStore(DirectImageLoad(0xbf8cc07f,0x8f148506,true,true))==DXGI_ERROR_UNSUPPORTED && !pso &&
               rejectNative(DirectImageLoad(0xbf800000,0x8f148506,false,false,true)) &&
               rejectNative(DirectImageLoad(0xbf8cc07f,0x8f148506,false,true,true)) &&
               rejectNative(DirectImageLoad(0xbf800000,0x8f148506,false,false,false,0x7dc41014)) &&
               rejectNative(DirectImageLoad(0xbf8cc07f,0x8f148506,false,true,false,0x7dc41014)) &&
               rejectNative(DirectImageLoad(0xbf8cc07f,0x8f148506,false,false,false,0x7dc41c1a)) &&
               rejectNative(DirectImageLoad(0xbf8cc07f,0x8f148506,false,false,false,0xbe940380)) &&
               rejectNative(DirectImageLoad(0xbf8cc07f,0x8f148506,false,false,false,0x7dc41215)) &&
               rejectNative(DirectImageLoad(0xbf8cc07f,0x8f148506,false,false,false,0x7dc41014,0xbf8c3f71)) &&
               checkPair(DirectImageLoad(0xbf8cc07f,0x8f148506,false,false,false,0x7dc41014,0xbf8c3f70),
                         canaries[0]+8,canaries[132]) &&
               checkPair(DirectImageLoad(0xbf8cc07f,0x8f148506,false,false,false,0x7dc41014),
                         canaries[0]+8,canaries[132]) &&
               checkPair(DirectImageLoad(0xbf8cc07f,0x8f148506,false,false,true),canaries[0]+8,canaries[132]) &&
               checkPair(DirectImageLoad(0xbf8cc07f,0x8f148506,true),canaries[0]+8,canaries[132]) &&
               checkPair(DirectImageLoad(),canaries[0]+8,canaries[132]) &&
               checkPair(DirectImageLoad(0xbf8cc07f,0x8f149406),canaries[0]+1,0),
               "dynamic 2D descriptor dimensions, texel, and heap limit")) return false;
    std::puts("PASS: direct 2D UINT/SINT/FLOAT SRV, live swizzle, dimension fields and mip query");
    if (!check(createStore(MultiLatchLoop(0xbf82fff1))==DXGI_ERROR_UNSUPPORTED && !pso &&
               checkPair(MultiLatchLoop(),canaries[0]+7,4) &&
               checkPair(MultiLatchLoop(0xbf84fff6),canaries[0]+7,4) &&
               checkPair(RowExchange(),canaries[0]+33,65),
               "two loop backedges, invalid literal target, DPP8 and cross-row reads")) return false;
    std::puts("PASS: multi-latch loop, eight-lane and cross-row permutations");
    if (!check(createStore(SplitEntryTable(0xbf850004,2))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(SplitEntryTable(0xbf850016))==DXGI_ERROR_UNSUPPORTED && !pso &&
               checkPair(SplitEntryTable(),0xabcdef01u,5) &&
               checkPair(SplitEntryTable(0xbf840004),0xabcdef01u,4),
               "two-entry loop, PC-relative data, invalid count and branch into trailer")) return false;
    if (!check(createStore(VectorTable(4))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(VectorTable(3,0x01a81681))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(VectorTable(3,0x01a81680,0xbf8c3f71))==DXGI_ERROR_UNSUPPORTED && !pso &&
               checkPair(VectorTable(),canaries[0]&1 ? 0x31578423u : 0x12345678u,
                                       canaries[0]&1 ? 0xfcba8213u : 0x89abcdefu),
               "bounded global code load, high address, range and vmcnt")) return false;
    const auto checkTable=[&](const auto& shader) {
        return checkPair(shader,canaries[0]&1 ? 0x31578423u : 0x12345678u,
                               canaries[0]&1 ? 0xfcba8213u : 0x89abcdefu);
    };
    if (!check(rejectNative(NarrowCodeTable(false,1)) &&
               rejectNative(NarrowCodeTable(false,2)) && rejectNative(NarrowCodeTable(true,1)) &&
               rejectNative(NarrowCodeTable(false,0,0xbf8c3f71)) &&
               checkPair(NarrowCodeTable(),0x89abu,0xffff89abu) &&
               checkPair(NarrowCodeTable(true),0x89u,0xffffff89u),
               "scalar loop code address, signed and unsigned subwords, alignment, bounds and vmcnt")) return false;
    if (!check(rejectNative(NativeBufferVcc(false,0xbf8cc17f)) &&
               rejectNative(NativeBufferVcc(true,0xbf8cc07f,0x7d840080)) &&
               rejectNative(NativeBufferVcc(false,0xbf8cc07f,0xbf800000,63)) &&
               checkPair(NativeBufferVcc(true),canaries[0],20) &&
               checkPair(NativeBufferVcc(false),canaries[0],canaries[1]),
               "VCC buffer result, inactive lanes, LGKM dependency and incomplete wave")) return false;
    const UINT unsignedIndex=(std::min)(canaries[0],2u);
    const UINT signedIndex=(canaries[0]>>31) ? 0 : unsignedIndex;
    if (!check(rejectNative(ChainedCodeTable(0)) && rejectNative(ChainedCodeTable(7)) &&
               rejectNative(ChainedCodeTable(2,193)) && rejectNative(ChainedCodeTable(2,128,131)) &&
               rejectNative(ChainedCodeTable(2,128,130,true,0xbf8c3f71)) &&
               rejectNative(ChainedCodeTable(2,128,130,true,0xbf8c3f70,true)) &&
               checkPair(ChainedCodeTable(),13u-signedIndex,canaries[0]) &&
               checkPair(ChainedCodeTable(2,128,130,false),13u-unsignedIndex,canaries[0]),
               "MED3 table lookup, underflow, upper bound, pending index and restored EXEC")) return false;
    if (!check(rejectNative(FractionCodeTable(0x40800000)) &&
               rejectNative(FractionCodeTable(0x40400000,0x7e040218)) &&
               checkPair(FractionCodeTable(),43u,canaries[0]),
               "bounded fractional index, stale definition and overrun")) return false;
    if (!check(rejectNative(RemainderCodeTable(0xaaaaaaaau)) &&
               rejectNative(RemainderCodeTable(0xaaaaaaacu)) &&
               rejectNative(RemainderCodeTable(0xaaaaaaabu,0x7e020280)) &&
               checkPair(RemainderCodeTable(),41u+canaries[0]%3u,canaries[0]),
               "unsigned quotient bound, invalid reciprocal and clobbered dividend")) return false;
    if (!check(rejectNative(MaskedCodeTable(3)) && rejectNative(MaskedCodeTable(1,3)) &&
               rejectNative(MaskedCodeTable(1,2,0xbe9b0380)) &&
               rejectNative(MaskedCodeTable(1,2,0xbefe03c1)) &&
               rejectNative(MaskedCodeTable(2,2,0xbf800000,true)) &&
               rejectNative(MaskedCodeTable(1,2,0x7e040218,true)) &&
               checkPair(MaskedCodeTable(1,2,0xbf800000,true),43,42) &&
               checkPair(MaskedCodeTable(),43,42),
               "masked table indices, inactive lanes, clobbered mask and widened loop EXEC")) return false;
    if (!check(rejectNative(FullLdsWaveLoop(65,65)) &&
               checkPair(FullLdsWaveLoop(96),canaries[0],3u) &&
               checkPair(FullLdsWaveLoop(),canaries[0],3u),
               "full LDS wave32 loop, preserved guest word, partial final wave and allocation limit")) return false;
    if (!check(rejectNative(ScalarPcJump(2)) && rejectNative(ScalarPcJump(4)) &&
               rejectNative(ScalarPcJump(0,129)) &&
               checkPair(ScalarPcJump(),11u,0x13579bdfu) &&
               checkPair(ScalarPcJump(0,128,true),33u,0x13579bdfu),
               "SETPC long branch, SCC, target alignment, instruction boundary and high word")) return false;
    if (!check(rejectNative(SpilledCodeTable(1)) && rejectNative(SpilledCodeTable(0,1)) &&
               checkPair(SpilledCodeTable(),0x12345678u,0x89abcdefu),
               "wave64 split code pointer, mismatched definitions and unaligned pair")) return false;
    if (!check(rejectNative(FirstLaneCodeTable(0x01a81681)) &&
               rejectNative(FirstLaneCodeTable(0x01a81680,0xbf800000)) &&
               rejectNative(PrefixCodeTable(10)) && checkTable(FirstLaneCodeTable()) &&
               checkPair(PrefixCodeTable(),19,20),
               "first-active code pointer, paired carry, scalar wait and exact prefix bound")) return false;
    if (!check(createStore(JoinedVectorTable(8))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(SelectedVectorTable(0x04860619))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(LoopVectorTable(8))==DXGI_ERROR_UNSUPPORTED && !pso &&
               checkTable(JoinedVectorTable()) && checkTable(SelectedVectorTable()) &&
               checkTable(LoopVectorTable()),
               "global code table address joins, loop-carried bases and pre-GETPC SDWA")) return false;
    if (!check(createStore(JoinedVectorAddress(0xbf850006,16))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(JoinedVectorAddress(0xbf850006,8,0x01a81681))==DXGI_ERROR_UNSUPPORTED && !pso &&
               checkPair(JoinedVectorAddress(),0x12345678u,0x89abcdefu) &&
               checkPair(JoinedVectorAddress(0xbf840006),0x31578423u,0xfcba8213u),
               "merged vector table addresses validate both offsets and high words")) return false;
    if (!check(rejectNative(FloatVectorTable(1,0x41800000)) &&
               rejectNative(FloatVectorTable(1,0x7fc00000)) &&
               rejectNative(FloatVectorTable(1,0x41000000,0x87fe7e04)) &&
               rejectNative(FloatVectorTable(1,0x41000000,0x8afe7e04,0x03c02d02)) &&
               checkPair(FloatVectorTable(1),0x22u,0x44u) &&
               checkPair(FloatVectorTable(3),0x33u,0x55u),
               "bounded affine code indices, EXEC complement and three-word readback")) return false;
    std::puts("PASS: split loop entries and bounded global loads retain the original PC-relative constant table");
    if (!check(createStore(WriteInactiveLane(0x00018018))==DXGI_ERROR_UNSUPPORTED && !pso &&
               checkPair(WriteInactiveLane(),canaries[0],63) &&
               checkPair(RestoreLaneMask(),canaries[0]+63,canaries[0]) &&
               checkPair(RestoreLaneMask(0xbf840008),canaries[0]+63,canaries[0]) &&
               checkPair(SelectedBytes(),0x4711a000u,0x43110000u),
               "inactive lane write, invalid lane, high half and byte conversion")) return false;
    std::puts("PASS: buffer compare-exchange, guest lane 63 and SDWA conversions");
    if (!check(createStore(DynamicBitField(0xbf800000))==DXGI_ERROR_UNSUPPORTED && !pso &&
               checkPair(DynamicBitField(),(canaries[0]>>20)&255,0xffffffbc),
               "signed and unsigned dynamic bitfield extraction")) return false;
    // Rebind the same static store through a RAW alias. Indexed stores
    // still need a structure stride even when element zero would fit.
    uav.Format=DXGI_FORMAT_R32_TYPELESS;
    uav.Buffer.Flags=D3D12_BUFFER_UAV_FLAG_RAW;
    uav.Buffer.StructureByteStride=0;
    uav.Buffer.NumElements=1;
    titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&uav,slotHandle(kRewriteSlot+1));
    if (!check(SUCCEEDED(createStore(RelativePackShader())) && pso &&
               recordMulti(20,false)==E_NOTIMPL,"reject a truncated RAW alias")) return false;
    uav.Buffer.NumElements=8;
    titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&uav,slotHandle(kRewriteSlot+1));
    if (!check(SUCCEEDED(createStore(IndexedBufferShader())) && pso &&
               recordMulti(20,false)==E_NOTIMPL &&
               checkPair(RelativePackShader(),0x1f000000u,canaries[0]),
               "reject indexed RAW aliases and verify fixed byte stores")) return false;
    std::puts("PASS: RAW alias for fixed buffer addresses with stride and size checks");
    if (!check(checkPair(ScalarBitSet(),canaries[0]&0x7fffffffu,22),
               "scalar clear sign bit and wrap bit index")) return false;
    if (!check(CheckNativeScalarGap(rejectNative,checkPair,canaries[0]),
               "scalar unsigned subtract and borrow chain")) return false;
    if (!check(CheckNativeScalarSop1Gap(rejectNative,checkPair,canaries[0]),
               "SOP1 bcnt0, not64, brev64, flbit64, sext and abs")) return false;
    if (!check(CheckNativeScalarSop1bGap(rejectNative,checkPair,canaries[0]),
               "SOP1 cmov, ff0, quadmask, bitset64 and flbit i64")) return false;
    multi[2].Constants.Num32BitValues=4;
    if (!check(SUCCEEDED(s.api.serialize(&rootDesc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
               SUCCEEDED(titleDevice->CreateRootSignature(0,rootBlob->GetBufferPointer(),
                   rootBlob->GetBufferSize(),IID_PPV_ARGS(root.ReleaseAndGetAddressOf()))) &&
               createStore(NativeRootWords(3))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(NativeRootWords(4,5))==DXGI_ERROR_UNSUPPORTED && !pso &&
               checkPair(NativeRootWords(),canaries[0]+29,9),
               "multi-DWORD SGPR range, overlap and root count")) return false;
    // Place the output after all 32 input slots. The last view has index
    // 32, beyond the user SGPR window but inside the reflected resource list.
    ranges[0].NumDescriptors=32;
    for (UINT i=0;i<32;++i) createSRV(titleDeviceVoid,pool.Get(),&inputDesc,slotHandle(kRewriteSlot+i));
    titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&uav,slotHandle(kRewriteSlot+32));
    if (!check(SUCCEEDED(s.api.serialize(&rootDesc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
               SUCCEEDED(titleDevice->CreateRootSignature(0,rootBlob->GetBufferPointer(),
                   rootBlob->GetBufferSize(),IID_PPV_ARGS(root.ReleaseAndGetAddressOf()))) &&
               createStore(NativeWideViews(32,30))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(NativeWideViews(32,31,7))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(NativeWideViews(31))==DXGI_ERROR_UNSUPPORTED && !pso &&
               createStore(NativeWideViews(32,31,38,10))==DXGI_ERROR_UNSUPPORTED && !pso &&
               checkPair(NativeWideViews(),32u*canaries[0],9u) &&
               checkPair(NativeWideViews(32,31,42,10),32u*canaries[0],9u),
               "33 views, duplicate slot, isolated mismatch and physical root remap")) return false;
    std::puts("PASS: four root constants and 33 views with distinct table addresses");
    // The serialized table names just t8. Its physical position in the
    // full FSSM table is one. Require all 32 views at dispatch nonetheless.
    D3D12_DESCRIPTOR_RANGE subset{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,8,3,0};
    multi[0].DescriptorTable={1,&subset};
    if (!check(SUCCEEDED(s.api.serialize(&rootDesc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
               SUCCEEDED(titleDevice->CreateRootSignature(0,rootBlob->GetBufferPointer(),
                    rootBlob->GetBufferSize(),IID_PPV_ARGS(root.ReleaseAndGetAddressOf()))) &&
               checkPair(NativeWideViews(32,31,38,10),32u*canaries[0],9u),
               "compact registered root with full reflected table")) return false;
    // Two t37 records cannot supply the t37 and t38 required by the root.
    subset={D3D12_DESCRIPTOR_RANGE_TYPE_SRV,2,37,3,0};
    const auto createSubsetRoot=[&]() {
        return SUCCEEDED(s.api.serialize(&rootDesc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
               SUCCEEDED(titleDevice->CreateRootSignature(0,rootBlob->GetBufferPointer(),
                    rootBlob->GetBufferSize(),IID_PPV_ARGS(root.ReleaseAndGetAddressOf())));
    };
    if (!check(createSubsetRoot() &&
               createStore(NativeWideViews(32,31,37,10))==DXGI_ERROR_UNSUPPORTED && !pso &&
               checkPair(NativeWideViews(32,31,38,10),32u*canaries[0],9u),
               "distinct reflected registers for every compact range element")) return false;
    // Explicit D3D12 offsets may appear out of order. A physical hole
    // cannot prove a remap. A complete cyclic permutation can.
    D3D12_DESCRIPTOR_RANGE splitSubset[]{
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,9,3,1},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,8,3,0}};
    multi[0].DescriptorTable={2,splitSubset};
    if (!check(createSubsetRoot() && checkPair(NativeWideViews(32,31,38,10),32u*canaries[0],9u),
               "compact table with reversed range declaration order")) return false;
    splitSubset[0].OffsetInDescriptorsFromTableStart=2;
    if (!check(createSubsetRoot() &&
               createStore(NativeWideViews(32,31,38,10))==DXGI_ERROR_UNSUPPORTED && !pso,
               "sparse registered offsets cannot establish a compact remap")) return false;
    splitSubset[0]={D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,7,3,31};
    splitSubset[1].NumDescriptors=31;
    if (!check(createSubsetRoot() && checkPair(NativeWideViews(32,31,38,10),32u*canaries[0],9u),
               "full register permutation without a fixed point")) return false;
    multi[0].DescriptorTable={1,&subset};
    subset.NumDescriptors=1;
    subset.BaseShaderRegister=80;
    if (!check(SUCCEEDED(s.api.serialize(&rootDesc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
               SUCCEEDED(titleDevice->CreateRootSignature(0,rootBlob->GetBufferPointer(),
                    rootBlob->GetBufferSize(),IID_PPV_ARGS(root.ReleaseAndGetAddressOf()))) &&
               createStore(NativeWideViews(32,31,38,10))==DXGI_ERROR_UNSUPPORTED && !pso,
               "reject unrelated compact register")) return false;
    ranges[0].NumDescriptors=1;
    rootDesc.Desc_1_0={1,rootParams.data(),0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const UINT typedValue=0x81234abcu;
    const auto typed=[&](StoreMode mode) {
        return WithComputeReflection(NativeStoreShader(typedValue,6,false,4,0,mode),3,6,6,10);
    };
    if (!check(SUCCEEDED(s.api.serialize(&rootDesc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
               SUCCEEDED(titleDevice->CreateRootSignature(0,rootBlob->GetBufferPointer(),
                    rootBlob->GetBufferSize(),IID_PPV_ARGS(root.ReleaseAndGetAddressOf()))) &&
               SUCCEEDED(createStore(typed(StoreMode::TypedIndexed))) && pso && rejectView(0,4),
               "indexed single-channel store rejects a raw view")) return false;
    uav.Format=DXGI_FORMAT_R32_UINT;
    uav.Buffer.Flags=D3D12_BUFFER_UAV_FLAG_NONE;
    titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&uav,slotHandle(kRewriteSlot));
    if (!runDispatch(kRewriteSlot,typedValue,false,4)) return false;
    ComPtr<ID3D12PipelineState> indirectPso;
    // Store different kinds of data under the same GUID on two proxies.
    // Publication must neither merge the values nor replace either name.
    constexpr GUID kProxyData{0x36cd23e9,0x3958,0x4625,{0x98,0x84,0xcc,0xe9,0x8a,0x67,0xa8,0x26}};
    const auto checkProxyData = [&]() {
        const auto named = [](ID3D12PipelineState* object, const wchar_t* name) {
            constexpr GUID debugName{0x429b8c22,0x9188,0x4b0c,{0x87,0x42,0xac,0xb0,0xbf,0x85,0xc2,0x00}};
            wchar_t value[16]{};
            UINT size = sizeof(value) - sizeof(wchar_t);
            return SUCCEEDED(object->GetPrivateData(debugName, &size, value)) &&
                   size == sizeof(wchar_t) * std::wcslen(name) && std::wcscmp(value, name) == 0;
        };
        UINT value = 0, bytes = sizeof(value), ifaceBytes = sizeof(IUnknown*);
        ComPtr<IUnknown> iface;
        return named(pso.Get(), L"direct") && named(indirectPso.Get(), L"indirect") &&
               SUCCEEDED(pso->GetPrivateData(kProxyData, &bytes, &value)) &&
               bytes == sizeof(value) && value == typedValue &&
               SUCCEEDED(indirectPso->GetPrivateData(kProxyData, &ifaceBytes, iface.GetAddressOf())) &&
               ifaceBytes == sizeof(IUnknown*) && iface.Get() == root.Get();
    };
    {
        // Three guest identities share a cold key. Drop the original requester
        // before any wait, then overwrite caller storage while both users live.
        const auto expected = typed(StoreMode::Typed);
        auto callerBytes = expected;
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root.Get();
        desc.CS = {callerBytes.data(), callerBytes.size()};
        const std::array<UINT, 7> defaults{};
        const auto createPeer = [&](ComPtr<ID3D12PipelineState>& target, bool explicitDefaults) {
            desc.NodeMask = explicitDefaults ? 1u : 0u;
            return SUCCEEDED(createComputeX(titleDevice, &desc, explicitDefaults ? 1u : 0u,
                explicitDefaults ? defaults.data() : nullptr, IID_PPV_ARGS(target.ReleaseAndGetAddressOf()))) && target;
        };
        ComPtr<ID3D12PipelineState> first;
        if (!check(createPeer(first, false) && createPeer(pso, true) && createPeer(indirectPso, false) &&
                   first.Get() != pso.Get() && first.Get() != indirectPso.Get() && pso.Get() != indirectPso.Get(),
                   "create distinct native compute proxies for the same key")) return false;
        UINT missing = 0;
        if (!check(SUCCEEDED(pso->SetName(L"direct")) && SUCCEEDED(indirectPso->SetName(L"indirect")) &&
                   SUCCEEDED(pso->SetPrivateData(kProxyData, sizeof(typedValue), &typedValue)) &&
                   SUCCEEDED(indirectPso->SetPrivateDataInterface(kProxyData, root.Get())) &&
                   first->GetPrivateData(kProxyData, &missing, nullptr) == DXGI_ERROR_NOT_FOUND &&
                   checkProxyData(), "isolate names and private data on same-key compute proxies")) return false;
        first.Reset();
        std::fill(callerBytes.begin(), callerBytes.end(), uint8_t{});
        ComPtr<ID3D12Device> owner, nativeOwner;
        if (!check(CheckDefaultComputeDesc(pso.Get(), root.Get(), expected, 1u) &&
                   CheckDefaultComputeDesc(indirectPso.Get(), root.Get(), expected) &&
                   SUCCEEDED(indirectPso->GetDevice(IID_PPV_ARGS(&owner))) && owner &&
                   pc_compat::UnwrapScarlettNativeDevice(owner.Get(), nativeOwner) && nativeOwner.Get() == desktop,
                   "surviving compute proxies retain guest bytecode, defaults and device")) return false;
    }
    // A different destination for each dispatch detects stale data and
    // verifies that RAW byte zero is relative to the view's first element.
    uav.Format=DXGI_FORMAT_R32_TYPELESS;
    uav.Buffer.Flags=D3D12_BUFFER_UAV_FLAG_RAW;
    uav.Buffer.StructureByteStride=0;
    uav.Buffer.FirstElement=4;
    titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&uav,slotHandle(kRewriteSlot));
    if (!runDispatch(kRewriteSlot,typedValue,false,16)) return false;
    if (!check(checkProxyData(), "retain separate compute metadata after first use")) return false;
    uav.Buffer.FirstElement=0;
    if (!check(rejectView(4,4), "fixed single-channel store rejects a structured view")) return false;
    uav.Format=DXGI_FORMAT_R32_UINT;
    uav.Buffer.Flags=D3D12_BUFFER_UAV_FLAG_NONE;
    uav.Buffer.StructureByteStride=0;
    uav.Buffer.NumElements=storeBufferBytes/4;
    titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&uav,slotHandle(kRewriteSlot));
    if (!runDispatch(kRewriteSlot,typedValue,false)) return false;
    std::puts("PASS: fixed R32_UINT and RAW stores, indexed RAW and structured view rejection");

    // Consume the other proxy through ExecuteIndirect after the direct owner
    // is released. Its first dispatch writes a different DWORD for readback.
    pso = std::move(indirectPso);
    // The command signature carries just a dispatch. Changing the guest
    // root cannot implicitly provide a missing table or change its class.
    D3D12_INDIRECT_ARGUMENT_DESC dispatchArg{};
    dispatchArg.Type=D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    const D3D12_DISPATCH_ARGUMENTS groups{1,1,1};
    const D3D12_COMMAND_SIGNATURE_DESC signatureDesc{sizeof(groups),1,&dispatchArg,0};
    ComPtr<ID3D12CommandSignature> signature;
    ComPtr<ID3D12Resource> arguments;
    if (!check(SUCCEEDED(titleDevice->CreateCommandSignature(&signatureDesc,nullptr,IID_PPV_ARGS(&signature))) &&
               SUCCEEDED(CreateSeededUploadBuffer(desktop,std::as_bytes(std::span(&groups,1)),arguments)),
               "create indirect root-rebind arguments")) return false;
    using ExecuteIndirectX=void (STDMETHODCALLTYPE*)(void*,void*,UINT,void*,UINT64,void*,UINT64);
    const auto indirect=std::bit_cast<ExecuteIndirectX>(listVtable[0x1E8/sizeof(FARPROC)]);
    auto psoRoot=root;
    D3D12_DESCRIPTOR_RANGE rebound{D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,15,3,0};
    rootParams[0].DescriptorTable={1,&rebound};
    const auto bindRoot=[&]() {
        return SUCCEEDED(s.api.serialize(&rootDesc,rootBlob.ReleaseAndGetAddressOf(),nullptr)) &&
               SUCCEEDED(titleDevice->CreateRootSignature(0,rootBlob->GetBufferPointer(),
                   rootBlob->GetBufferSize(),IID_PPV_ARGS(root.ReleaseAndGetAddressOf()))) &&
               root.Get()!=psoRoot.Get();
    };
    const auto recordIndirect=[&](bool stageTable,bool copyResult,UINT64 argumentOffset=0) -> HRESULT {
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),pso.Get()))) return E_UNEXPECTED;
        setRoot(list.Get(),root.Get());
        setHeaps(list.Get(),1,tables);
        if (stageTable) setTable(list.Get(),0,gpuStart+UINT64{kRewriteSlot}*increment);
        indirect(list.Get(),signature.Get(),1,arguments.Get(),argumentOffset,nullptr,0);
        if (copyResult) {
            transitionOut(D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->CopyBufferRegion(readback.Get(),0,outBuffer.Get(),48,sizeof(UINT));
            transitionOut(D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        return list->Close();
    };
    // Read a fresh destination relative to a RAW view's first element.
    uav.Format=DXGI_FORMAT_R32_TYPELESS;
    uav.Buffer.Flags=D3D12_BUFFER_UAV_FLAG_RAW;
    uav.Buffer.FirstElement=12;
    uav.Buffer.NumElements=4;
    titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&uav,slotHandle(kRewriteSlot));
    if (!check(bindRoot() && SUCCEEDED(recordIndirect(true,true)) && submitAndWait() &&
               SUCCEEDED(readback->Map(0,nullptr,&mapped)),"submit indirect physical root rebind")) return false;
    exact=std::memcmp(mapped,&typedValue,sizeof(typedValue))==0;
    readback->Unmap(0,nullptr);
    if (!check(exact && recordIndirect(false,false)==E_FAIL,
               "indirect RAW readback and missing table rejection")) return false;
    // End-of-buffer arguments fail before the descriptor binder runs.
    if (!check(recordIndirect(true,false,arguments->GetDesc().Width)==E_NOTIMPL,
               "reject out-of-range native indirect arguments at Close")) return false;
    uav.Format=DXGI_FORMAT_UNKNOWN;
    uav.Buffer.Flags=D3D12_BUFFER_UAV_FLAG_NONE;
    uav.Buffer.StructureByteStride=4;
    titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&uav,slotHandle(kRewriteSlot));
    if (!check(recordIndirect(true,false)==E_NOTIMPL,"indirect structured view rejection")) return false;
    rebound.RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    if (!check(bindRoot() && recordIndirect(true,false)==E_FAIL,
               "reject an indirect UAV declared as SRV")) return false;
    std::puts("PASS: indirect physical root rebind, missing argument, view and descriptor class rejection");
    std::puts("PASS: same-key compute proxies survive early release and direct/indirect GPU readback");

    // Keep the two UAV handles fixed. Only the root DWORD changes at
    // runtime, so specialization at PSO creation cannot select the output.
    D3D12_DESCRIPTOR_RANGE joinOutputs{D3D12_DESCRIPTOR_RANGE_TYPE_UAV,2,6,3,0};
    rootParams[0].DescriptorTable={1,&joinOutputs};
    rootParams[1]={};
    rootParams[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rootParams[1].Constants={9,0,1};
    rootDesc.Desc_1_0={2,rootParams.data(),0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const auto bindJoin=[&](UINT i,ID3D12Resource* resource,DXGI_FORMAT format) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
        view.Format=format;
        view.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
        titleDevice->CreateUnorderedAccessView(resource,nullptr,&view,slotHandle(kRewriteSlot+i));
    };
    const auto recordJoin=[&](UINT selector, bool buffer=false) -> HRESULT {
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),pso.Get()))) return E_FAIL;
        setRoot(list.Get(),root.Get());
        setHeaps(list.Get(),1,tables);
        setTable(list.Get(),0,gpuStart+UINT64{kRewriteSlot}*increment);
        setConstant(list.Get(),1,selector,0);
        list->Dispatch(1,1,1);
        if (buffer) {
            transitionOut(D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->CopyBufferRegion(pixels.Get(),0,outBuffer.Get(),0,storeBufferBytes);
            transitionOut(D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        return list->Close();
    };
    if (!check(bindRoot(),"bind joined UAV table")) return false;
    for (const auto kind:{JoinView::Raw,JoinView::Typed}) {
        for (UINT i=0;i<2;++i) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
            view.Format=kind==JoinView::Raw ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R32_UINT;
            view.ViewDimension=D3D12_UAV_DIMENSION_BUFFER;
            view.Buffer.FirstElement=i*8;
            view.Buffer.NumElements=8;
            view.Buffer.Flags=kind==JoinView::Raw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
            titleDevice->CreateUnorderedAccessView(outBuffer.Get(),nullptr,&view,slotHandle(kRewriteSlot+i));
        }
        if (!check(CheckNativeBufferJoin(pixels.Get(),createStore,rejectNative,recordJoin,submitAndWait,kind),
                   "runtime buffer choice, partial descriptor, wait and per-view store bounds")) return false;
    }
    if (!check(CheckNativeImageJoin(desktop,copy,pixels.Get(),createStore,rejectNative,
                                                  bindJoin,recordJoin,submitAndWait),
               "runtime image choice, pending and partial descriptors, dimension mismatch")) return false;
    std::puts("PASS: one joined image store updates only the selected UAV on four alternating dispatches");
    if (!check(CheckNativeImageJoin(desktop,copy,pixels.Get(),createStore,rejectNative,
                                    bindJoin,recordJoin,submitAndWait,true),
               "CS image UMAX64, GLC pair, missing PSV/SFI features and missing vmcnt")) return false;
    return true;
}

pc_compat::test_runner::CaseResult RunScarlettNativeNv12Planes(const LoadedExports& api, bool copyReadback)
{
    using pc_compat::test_runner::CaseResult;
    using namespace pc_compat::test_fixtures;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = D3D12XBOX_SCARLETT_CREATE_VERSION;
    params.ProcessDebugFlags = D3D12XBOX_PROCESS_DEBUG_FLAG_DEBUG;
    params.GraphicsCommandQueueRingSizeBytes = 1024u * 1024u;
    ComPtr<ID3D12Device> shim, desktop;
    bool wrapped = false;
    if (FAILED(api.createDevice(nullptr, &params, __uuidof(ID3D12Device11),
                   reinterpret_cast<void**>(shim.GetAddressOf()))) ||
        !pc_compat::UnwrapScarlettNativeDevice(shim.Get(), desktop, &wrapped) || !wrapped) {
        return CaseResult::Blocked("cannot create and unwrap the Scarlett device");
    }

    const HMODULE dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dxgi) return CaseResult::Blocked("DXGI adapter identity unavailable");
    const auto releaseDxgi = MakeScopeExit([dxgi] { FreeLibrary(dxgi); });
    const auto factoryFn = std::bit_cast<decltype(&CreateDXGIFactory1)>(
        GetProcAddress(dxgi, "CreateDXGIFactory1"));
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 adapterDesc{};
    const LUID luid = desktop->GetAdapterLuid();
    if (!factoryFn || FAILED(factoryFn(IID_PPV_ARGS(&factory))) ||
        FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))) ||
        FAILED(adapter->GetDesc1(&adapterDesc)) || (adapterDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
        return CaseResult::Blocked("no identified hardware DXGI adapter (WARP is not accepted)");
    }
    std::printf("NV12 adapter=%ls LUID=%08lX:%08lX\n", adapterDesc.Description,
        static_cast<unsigned long>(luid.HighPart), static_cast<unsigned long>(luid.LowPart));
    const auto supports = [&](DXGI_FORMAT fmt, D3D12_FORMAT_SUPPORT1 flag) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT data{fmt, {}, {}};
        return SUCCEEDED(desktop->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &data, sizeof(data))) &&
            (data.Support1 & flag) != 0;
    };
    D3D12_FEATURE_DATA_FORMAT_INFO planes{DXGI_FORMAT_NV12, 0u};
    if (FAILED(desktop->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &planes, sizeof(planes))) ||
        planes.PlaneCount != 2u || !supports(DXGI_FORMAT_NV12, D3D12_FORMAT_SUPPORT1_TEXTURE2D)) {
        return CaseResult::Blocked("hardware does not support native two-plane NV12 textures");
    }
    if (!copyReadback && (!supports(DXGI_FORMAT_R8_UNORM, D3D12_FORMAT_SUPPORT1_SHADER_LOAD) ||
        !supports(DXGI_FORMAT_R8G8_UNORM, D3D12_FORMAT_SUPPORT1_SHADER_LOAD))) {
        return CaseResult::Blocked("hardware cannot load both native NV12 planes as UNORM SRVs");
    }
    ComPtr<ID3D12InfoQueue> info;
    if (FAILED(desktop.As(&info))) return CaseResult::Blocked("D3D12 Debug Layer unavailable");
    const auto noErrors = [&] {
        const UINT64 count = info->GetNumStoredMessagesAllowedByRetrievalFilter();
        for (UINT64 i = 0; i < count; ++i) {
            SIZE_T bytes = 0u;
            if (FAILED(info->GetMessage(i, nullptr, &bytes)) || bytes < sizeof(D3D12_MESSAGE)) return false;
            std::vector<uint8_t> storage(bytes);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            if (FAILED(info->GetMessage(i, msg, &bytes))) return false;
            if (msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
                msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
                std::fprintf(stderr, "NV12 Debug Layer id=%d: %s\n", static_cast<int>(msg->ID), msg->pDescription);
                return false;
            }
        }
        info->ClearStoredMessages();
        return true;
    };
    info->ClearStoredMessages();

    const auto desc = Texture2DDesc(4u, 4u, DXGI_FORMAT_NV12);
    const auto heapProps = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    ComPtr<ID3D12Resource> texture, upload, output, readback;
    if (FAILED(desktop->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc,
                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)))) {
        return CaseResult::Blocked("cannot allocate a native NV12 Texture2D");
    }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[2]{};
    UINT rows[2]{};
    UINT64 rowBytes[2]{}, total = 0u;
    desktop->GetCopyableFootprints(&desc, 0u, 2u, 0u, fp, rows, rowBytes, &total);
    if (rows[0] != 4u || rows[1] != 2u || rowBytes[0] != 4u || rowBytes[1] != 4u ||
        total == 0u || total > 4096u) return CaseResult::Blocked("unexpected native NV12 footprints");
    std::vector<uint8_t> seed(static_cast<size_t>(total));
    for (UINT i = 0u; i < 2u; ++i) {
        const UINT64 lastEnd = fp[i].Offset + UINT64{rows[i] - 1u} * fp[i].Footprint.RowPitch + rowBytes[i];
        if (lastEnd > total) return CaseResult::Blocked("invalid NV12 upload extent");
    }
    seed[fp[0].Offset] = 13u;
    seed[fp[0].Offset + 3u * fp[0].Footprint.RowPitch + 3u] = 73u;
    seed[fp[1].Offset] = 199u;
    seed[fp[1].Offset + 1u] = 83u;
    seed[fp[1].Offset + fp[1].Footprint.RowPitch + 2u] = 151u;
    seed[fp[1].Offset + fp[1].Footprint.RowPitch + 3u] = 127u;
    constexpr UINT kPlaneReadbackBytes = 8192u;
    if (copyReadback) seed.resize(kPlaneReadbackBytes, 0xA5u);
    if (FAILED(CreateSeededUploadBuffer(desktop.Get(), seed.data(), seed.size(), upload))) {
        return CaseResult::Fail("cannot create the NV12 seed upload");
    }

    const auto* devVt = *reinterpret_cast<const FARPROC* const*>(shim.Get());
    using CreateListX = HRESULT (STDMETHODCALLTYPE*)(ID3D12Device*, const ScarlettCommandListDesc*,
        ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    const auto createListX = std::bit_cast<CreateListX>(devVt[0x248 / sizeof(FARPROC)]);
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    const auto openPoolList = [&](D3D12_COMMAND_LIST_TYPE type, ID3D12PipelineState* initialPso) {
        const D3D12_COMMAND_QUEUE_DESC queueDesc{type};
        const ScarlettCommandListDesc listDesc{type, 6u, 0u, 0u};
        if (FAILED(shim->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
            FAILED(shim->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator))) ||
            FAILED(createListX(shim.Get(), &listDesc, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
            FAILED(desktop->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
        const HRESULT hr = list->Close();
        const bool clean = noErrors();
        if (FAILED(hr) || !clean) {
            std::printf("NV12 shim initial Close hr=0x%08lX, debugClean=%u\n",
                static_cast<unsigned long>(hr), clean ? 1u : 0u);
            return false;
        }
        return SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(), initialPso));
    };
    const auto submitPoolList = [&] {
        ID3D12CommandList* batch[]{list.Get()};
        queue->ExecuteCommandLists(1u, batch);
        const auto* queueVt = *reinterpret_cast<const FARPROC* const*>(queue.Get());
        using Signal = HRESULT (STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
        const auto signal = std::bit_cast<Signal>(queueVt[0x80 / sizeof(FARPROC)]);
        return SUCCEEDED(signal(queue.Get(), fence.Get(), 1u)) &&
            SUCCEEDED(WaitForNativeFence(fence.Get(), 1u, 10000u, nullptr, desktop.Get())) && noErrors();
    };

    if (copyReadback) {
        std::vector<uint8_t> expected = seed;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed[2]{fp[0], fp[1]};
        placed[0].Offset = 4096u;
        placed[1].Offset = 6144u;
        placed[1].Footprint.RowPitch += D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
        for (UINT p = 0u; p < 2u; ++p) {
            const auto& dst = placed[p];
            if (UINT64{rows[p] - 1u} * dst.Footprint.RowPitch + rowBytes[p] > 2048u) {
                return CaseResult::Blocked("NV12 test output footprints do not fit the fixture");
            }
            for (UINT y = 0u; y < rows[p]; ++y) {
                std::memcpy(expected.data() + dst.Offset + UINT64{y} * dst.Footprint.RowPitch,
                    seed.data() + fp[p].Offset + UINT64{y} * fp[p].Footprint.RowPitch, rowBytes[p]);
            }
        }
        CommandQueueFixture native;
        ComPtr<ID3D12Resource> buffers[2];
        if (FAILED(native.Initialize(desktop.Get())) || FAILED(native.BeginRecording())) {
            return CaseResult::Fail("cannot open the native NV12 copy control list");
        }
        for (auto& buffer : buffers) {
            if (FAILED(CreateCommittedBuffer(desktop.Get(), D3D12_HEAP_TYPE_READBACK,
                D3D12_RESOURCE_STATE_COPY_DEST, kPlaneReadbackBytes, buffer))) {
                return CaseResult::Fail("cannot allocate native NV12 plane readback buffers");
            }
            native.List()->CopyBufferRegion(buffer.Get(), 0u, upload.Get(), 0u, kPlaneReadbackBytes);
        }
        for (UINT p = 0u; p < 2u; ++p) {
            D3D12_TEXTURE_COPY_LOCATION dst{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            dst.SubresourceIndex = p;
            D3D12_TEXTURE_COPY_LOCATION src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            src.PlacedFootprint = fp[p];
            native.List()->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        const auto toCopy = TransitionBarrier(texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        native.List()->ResourceBarrier(1u, &toCopy);
        if (FAILED(native.SubmitAndWait()) || !noErrors() || FAILED(native.BeginRecording())) {
            return CaseResult::Fail("cannot initialize NV12 texture and readback canaries");
        }

        const auto recordPlanes = [&](ID3D12Resource* target, const auto& record) {
            for (UINT p = 0u; p < 2u; ++p) {
                D3D12_TEXTURE_COPY_LOCATION src{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                src.SubresourceIndex = p;
                D3D12_TEXTURE_COPY_LOCATION dst{target, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                dst.PlacedFootprint = placed[p];
                record(&dst, &src);
            }
        };
        recordPlanes(buffers[0].Get(), [&](const auto* dst, const auto* src) {
            native.List()->CopyTextureRegion(dst, 0u, 0u, 0u, src, nullptr);
        });
        std::vector<uint8_t> actual(kPlaneReadbackBytes);
        if (FAILED(native.SubmitAndWait()) || !noErrors() ||
            FAILED(ReadbackBufferBytes(buffers[0].Get(), 0u, actual.data(), actual.size())) || actual != expected) {
            return CaseResult::Fail("native Y/UV plane readback did not preserve expected bytes");
        }
        if (!openPoolList(D3D12_COMMAND_LIST_TYPE_DIRECT, nullptr)) {
            return CaseResult::Fail("cannot open a fresh Scarlett NV12 copy list");
        }
        const auto* listVt = *reinterpret_cast<const FARPROC* const*>(list.Get());
        using CopyTexX = void (STDMETHODCALLTYPE*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
            const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
        const auto copyX = std::bit_cast<CopyTexX>(listVt[0x80 / sizeof(FARPROC)]);
        recordPlanes(buffers[1].Get(), [&](const auto* dst, const auto* src) {
            copyX(list.Get(), dst, 0u, 0u, 0u, src, nullptr);
        });
        const HRESULT closeHr = list->Close();
        std::printf("NV12 CopyTextureRegionX Close=0x%08lX\n", static_cast<unsigned long>(closeHr));
        if (FAILED(closeHr) || !noErrors()) return CaseResult::Fail("Scarlett NV12 plane copy rejected");
        if (!submitPoolList() || FAILED(ReadbackBufferBytes(buffers[1].Get(), 0u, actual.data(), actual.size())) ||
            actual != expected) {
            return CaseResult::Fail("Scarlett Y/UV plane readback differs from native control");
        }
        return CaseResult::Pass("NV12 Y/UV copied via public slot 0x80 with padded pitch and aligned offsets");
    }

    constexpr std::array<uint32_t, 3> expected{0x0053C70Du, 0x007F9749u, 0x4E563132u};
    constexpr UINT kReadbackBytes = 4u * sizeof(uint32_t);
    constexpr UINT kNativeCanary = 0x12345678u, kShimCanary = 0xA1B2C3D4u;
    constexpr auto srvState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto uavState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (FAILED(CreateCommittedBuffer(desktop.Get(), D3D12_HEAP_TYPE_DEFAULT, uavState,
            kReadbackBytes, output, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) ||
        FAILED(CreateCommittedBuffer(desktop.Get(), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
            kReadbackBytes, readback))) return CaseResult::Fail("cannot create NV12 scratch buffers");

    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2u, 0u, 0u, 0u};
    D3D12_ROOT_PARAMETER bindings[3]{};
    bindings[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    bindings[0].DescriptorTable = {1u, &range};
    bindings[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    bindings[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    bindings[2].Constants = {0u, 0u, 1u};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    rootDesc.Desc_1_0 = {3u, bindings, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    constexpr char shader[] = R"(
        Texture2D<float> yPlane : register(t0);
        Texture2D<float2> uvPlane : register(t1);
        RWByteAddressBuffer result : register(u0);
        cbuffer control : register(b0) { uint canary; };
        uint loadBytes(int2 y, int2 uv) {
            uint3 v = (uint3)(float3(yPlane.Load(int3(y, 0)), uvPlane.Load(int3(uv, 0))) * 255.0 + 0.5);
            return v.x | (v.y << 8) | (v.z << 16);
        }
        [numthreads(1, 1, 1)] void main() {
            result.Store4(0, uint4(loadBytes(int2(0, 0), int2(0, 0)), loadBytes(int2(3, 3), int2(1, 1)),
                                   0x4E563132, canary));
        }
    )";
    ComPtr<ID3DBlob> rootBlob;
    ComPtr<ID3D12RootSignature> root;
    std::vector<uint8_t> cs;
    if (FAILED(api.serialize(&rootDesc, rootBlob.GetAddressOf(), nullptr)) ||
        FAILED(desktop->CreateRootSignature(0u, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(),
            IID_PPV_ARGS(&root))) || !CompileHlslShaderDxbc(shader, "main", "cs_5_0", 0u, cs)) {
        return CaseResult::Fail("cannot create NV12 readback shader or root signature");
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS = {cs.data(), cs.size()};
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(desktop->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso)))) {
        return CaseResult::Fail("cannot create the one-dispatch NV12 readback PSO");
    }
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    const auto makeView = [](UINT plane) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = plane ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R8_UNORM;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D = {0u, 1u, plane, 0.0f};
        return srv;
    };
    const auto dispatchNative = [&](ID3D12GraphicsCommandList* list, ID3D12DescriptorHeap* heap,
                              D3D12_GPU_DESCRIPTOR_HANDLE table, UINT canary) {
        list->SetPipelineState(pso.Get());
        list->SetComputeRootSignature(root.Get());
        list->SetDescriptorHeaps(1u, &heap);
        list->SetComputeRootDescriptorTable(0u, table);
        list->SetComputeRootUnorderedAccessView(1u, output->GetGPUVirtualAddress());
        list->SetComputeRoot32BitConstant(2u, canary, 0u);
        list->Dispatch(1u, 1u, 1u);
    };
    const auto recordReadback = [&](ID3D12GraphicsCommandList* list, ID3D12Resource* source) {
        auto b = TransitionBarrier(source, uavState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1u, &b);
        list->CopyBufferRegion(readback.Get(), 0u, source, 0u, kReadbackBytes);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        list->ResourceBarrier(1u, &b);
    };
    const auto checkPixels = [&](const char* label, uint32_t canary) {
        std::array<uint32_t, 4> words{};
        if (FAILED(ReadbackBufferBytes(readback.Get(), 0u, words.data(), sizeof(words)))) return false;
        std::printf("NV12 %s readback=%08X/%08X/%08X/%08X\n", label, words[0], words[1], words[2], words[3]);
        return words[0] == expected[0] && words[1] == expected[1] &&
            words[2] == expected[2] && words[3] == canary;
    };

    CommandQueueFixture native;
    ComPtr<ID3D12DescriptorHeap> reference;
    if (FAILED(native.Initialize(desktop.Get())) || FAILED(native.BeginRecording()) ||
        FAILED(desktop->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&reference)))) {
        return CaseResult::Fail("cannot create native NV12 reference queue or heap");
    }
    auto refCpu = reference->GetCPUDescriptorHandleForHeapStart();
    const UINT nativeInc = desktop->GetDescriptorHandleIncrementSize(heapDesc.Type);
    for (UINT plane = 0u; plane < 2u; ++plane, refCpu.ptr += nativeInc) {
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = upload.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = fp[plane];
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = texture.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = plane; // Single mip and slice.
        native.List()->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        const auto srv = makeView(plane);
        desktop->CreateShaderResourceView(texture.Get(), &srv, refCpu);
    }
    if (!noErrors()) return CaseResult::Fail("Debug Layer rejected the native reference");
    const auto toSrv = TransitionBarrier(texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, srvState);
    native.List()->ResourceBarrier(1u, &toSrv);
    dispatchNative(native.List(), reference.Get(), reference->GetGPUDescriptorHandleForHeapStart(), kNativeCanary);
    recordReadback(native.List(), output.Get());
    if (FAILED(native.SubmitAndWait()) || !noErrors() || !checkPixels("native-control", kNativeCanary)) {
        return CaseResult::Fail("native NV12 reference did not produce both plane canaries");
    }

    // A failed void CreateSRV can silently invalidate a slot. Require publication
    // to a known CPU mirror and no Debug Layer rejection before recording it.
    const UINT shimInc = shim->GetDescriptorHandleIncrementSize(heapDesc.Type);
    const auto freeMirror = [](void* p) { VirtualFree(p, 0u, MEM_RELEASE); };
    const std::unique_ptr<void, decltype(freeMirror)> mirror(
        VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), freeMirror);
    if (!mirror || shimInc == 0u || shimInc > 2048u) return CaseResult::Fail("cannot allocate a two-slot CPU mirror");
    const struct {
        D3D12_DESCRIPTOR_HEAP_DESC desc;
        SIZE_T cpu;
        SIZE_T bytes;
    } placed{heapDesc, reinterpret_cast<SIZE_T>(mirror.get()), 2u * SIZE_T{shimInc}};
    ComPtr<ID3D12DescriptorHeap> authored;
    if (FAILED(shim->CreateDescriptorHeap(&placed.desc, IID_PPV_ARGS(&authored)))) {
        return CaseResult::Fail("cannot create the shim descriptor heap");
    }
    const auto* heapVt = *reinterpret_cast<const FARPROC* const*>(authored.Get());
    using HandleStart = UINT64 (STDMETHODCALLTYPE*)(void*);
    const UINT64 cpu = std::bit_cast<HandleStart>(heapVt[0x48 / sizeof(FARPROC)])(authored.Get());
    const UINT64 gpu = std::bit_cast<HandleStart>(heapVt[0x50 / sizeof(FARPROC)])(authored.Get());
    if (cpu != placed.cpu || !gpu) return CaseResult::Fail("shim heap is not backed by the private CPU mirror");
    for (UINT plane = 0u; plane < 2u; ++plane) {
        const auto srv = makeView(plane);
        shim->CreateShaderResourceView(texture.Get(), &srv, {static_cast<SIZE_T>(cpu) + SIZE_T{plane} * shimInc});
        const auto* bytes = static_cast<const uint8_t*>(mirror.get()) + SIZE_T{plane} * shimInc;
        bool published = false;
        for (UINT i = 0u; i < shimInc; ++i) published = published || bytes[i] != 0u;
        if (!noErrors() || !published) {
            std::printf("NV12 shim rejected authored plane %u before dispatch\n", plane);
            return CaseResult::Fail("shim did not publish the explicit NV12 SRV");
        }
    }

    // Register the same shader and root with the Scarlett device. Its list
    // consumes title objects and Xbox slots, not the desktop command-list ABI.
    using CreateComputeX = HRESULT (STDMETHODCALLTYPE*)(ID3D12Device*,
        const D3D12_COMPUTE_PIPELINE_STATE_DESC*, UINT, const void*, REFIID, void**);
    const auto createComputeX = std::bit_cast<CreateComputeX>(devVt[0x1F0 / sizeof(FARPROC)]);
    ComPtr<ID3D12RootSignature> shimRoot;
    ComPtr<ID3D12PipelineState> shimPso;
    ComPtr<ID3D12Resource> shimOutput, nativeShimOutput;
    if (FAILED(shim->CreateRootSignature(0u, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(),
                   IID_PPV_ARGS(&shimRoot))) ||
        FAILED(CreateCommittedBuffer(shim.Get(), D3D12_HEAP_TYPE_DEFAULT, uavState,
                   kReadbackBytes, shimOutput, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) ||
        !pc_compat::UnwrapScarlettNativeResource(shimOutput.Get(), nativeShimOutput)) {
        return CaseResult::Fail("cannot create the registered shim root or output");
    }
    psoDesc.pRootSignature = shimRoot.Get();
    const UINT64 shimOutputVa = shimOutput->GetGPUVirtualAddress();
    if (!shimOutputVa || FAILED(createComputeX(shim.Get(), &psoDesc, 0u, nullptr, IID_PPV_ARGS(&shimPso)))) {
        return CaseResult::Fail("cannot register the shim PSO or address the output");
    }

    // Explicit title pool list; the standard list view is not an oracle for
    // binding the title output VA through SetComputeRootUavX.
    if (!openPoolList(D3D12_COMMAND_LIST_TYPE_COMPUTE, shimPso.Get())) {
        return CaseResult::Fail("cannot open the shim dispatch queue and title pool list");
    }
    const auto* listVt = *reinterpret_cast<const FARPROC* const*>(list.Get());
    using SetObject = void (STDMETHODCALLTYPE*)(void*, const void*);
    using SetHeaps = void (STDMETHODCALLTYPE*)(void*, UINT, void* const*);
    using SetRootAddress = void (STDMETHODCALLTYPE*)(void*, UINT, UINT64);
    using SetRootConstant = void (STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT);
    void* heaps[]{authored.Get()};
    std::bit_cast<SetObject>(listVt[0x108 / sizeof(FARPROC)])(list.Get(), shimRoot.Get());
    std::bit_cast<SetHeaps>(listVt[0x100 / sizeof(FARPROC)])(list.Get(), 1u, heaps);
    std::bit_cast<SetRootAddress>(listVt[0x118 / sizeof(FARPROC)])(list.Get(), 0u, gpu);
    std::bit_cast<SetRootAddress>(listVt[0x168 / sizeof(FARPROC)])(list.Get(), 1u, shimOutputVa);
    std::bit_cast<SetRootConstant>(listVt[0x128 / sizeof(FARPROC)])(list.Get(), 2u, kShimCanary, 0u);
    list->Dispatch(1u, 1u, 1u); // Dispatch and Close have the same PC and Xbox slots.
    const HRESULT closeHr = list->Close();
    const bool recordingClean = noErrors();
    if (FAILED(closeHr) || !recordingClean) {
        std::printf("NV12 shim Close hr=0x%08lX, debugClean=%u\n",
            static_cast<unsigned long>(closeHr), recordingClean ? 1u : 0u);
        return CaseResult::Fail("shim dispatch recording was rejected");
    }
    if (!submitPoolList() || FAILED(native.BeginRecording())) {
        return CaseResult::Fail("shim NV12 execution did not complete cleanly");
    }
    recordReadback(native.List(), nativeShimOutput.Get());
    if (FAILED(native.SubmitAndWait()) || !noErrors() || !checkPixels("shim-typed", kShimCanary)) {
        return CaseResult::Fail("shim-created NV12 SRVs did not return the Y/U/V canaries");
    }
    return CaseResult::Pass("native control and shim typed SRVs matched both NV12 plane canaries");
}

bool UsesScarlettQueueFixture(const char* caseId) noexcept
{
    if (!caseId) return false;
    return std::strcmp(caseId, "scarlett_command_objects") == 0 ||
           std::strcmp(caseId, "scarlett_fence_held_recording") == 0 ||
           std::strcmp(caseId, "scarlett_future_fence_producer") == 0 ||
           std::strcmp(caseId, "scarlett_delayed_value_producer") == 0 ||
           std::strcmp(caseId, "scarlett_interleaved_value_compute_direct") == 0 ||
           std::strcmp(caseId, "scarlett_interleaved_value_direct_compute") == 0 ||
           std::strcmp(caseId, "scarlett_unwrapped_private_data_value_split") == 0 ||
           std::strcmp(caseId, "scarlett_lazy_object_metadata") == 0 ||
           std::strcmp(caseId, "scarlett_gpu_only_ibv") == 0 ||
           std::strcmp(caseId, "scarlett_pipeline_stream") == 0 ||
           std::strcmp(caseId, "scarlett_raw_sampler_range_copy") == 0 ||
           std::strcmp(caseId, "wide_table_gpu_readback") == 0;
}

pc_compat::test_runner::CaseResult BoolResult(bool ok, const char* failReason = "test case failed")
{
    return ok ? pc_compat::test_runner::CaseResult::Pass()
              : pc_compat::test_runner::CaseResult::Fail(failReason);
}

} // namespace

int main(int argc, char** argv)
{
    using namespace pc_compat::test_runner;

    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);

    TestRunState state{};
    RunnerConfig cfg{};
    cfg.suiteName = "d3d12_xs_test";
    cfg.legacyFlags = {
        {"--copy-state-only", "scarlett_debug_layer_copy_state", nullptr,
         true, false, false, false, "Run D3D12 Debug Layer copy-state regression only"},
    };
    cfg.beforeRun = [&](const RunOptions&, uint32_t, const std::vector<size_t>&) -> CaseResult {
        if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)) {
            std::fprintf(stderr, "FAIL: SetDefaultDllDirectories failed (Win32 error %lu)\n",
                         GetLastError());
            return CaseResult::Blocked("SetDefaultDllDirectories failed");
        }
        state.dll = LoadLibraryExW(
            L"d3d12_xs.dll",
            nullptr,
            LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!state.dll) {
            std::fprintf(stderr, "FAIL: could not load d3d12_xs.dll (Win32 error %lu)\n",
                         GetLastError());
            return CaseResult::Blocked("could not load d3d12_xs.dll");
        }
        state.exportsReady = LoadAllExports(state.dll, state.api);
        if (!state.exportsReady) {
            FreeLibrary(state.dll);
            state.dll = nullptr;
            return CaseResult::Fail("d3d12_xs.dll Xbox export validation failed");
        }
        return CaseResult::Pass();
    };
    cfg.beforeEachCase = [&](const CaseSpec& spec, const RunOptions&) -> CaseResult {
        if (!UsesScarlettQueueFixture(spec.id) && state.queueFixture.Active()) {
            if (!state.queueFixture.Teardown()) {
                return CaseResult::Fail("scarlett_queue_fixture COM refcount leak");
            }
        }
        return CaseResult::Pass();
    };
    cfg.afterRun = [&](const RunOptions&) -> CaseResult {
        bool clean = true;
        if (state.queueFixture.Active()) {
            clean = state.queueFixture.Teardown();
        }
        state.sanitizedRootSigBlob.Reset();
        return clean ? CaseResult::Pass()
                     : CaseResult::Fail("scarlett_queue_fixture COM refcount leak on teardown");
    };

    const std::vector<CaseSpec> cases = {
        {"exports_and_host_services", "abi", nullptr, kDepDll, true, true, false,
         "Xbox exports and supported host services",
         [&](const CaseContext&) { return BoolResult(RunExportSurface(state)); }},
        {"virtual_memory_config", "abi", nullptr, kDepDll, true, true, false,
         "D3D12ConfigureVirtualMemoryX validation and state persistence",
         [&](const CaseContext&) { return BoolResult(RunVirtualMemoryConfig(state)); }},
        {"root_signatures", "abi", nullptr, kDepDll, true, true, false,
         "Versioned root signature sanitization and roundtrip",
         [&](const CaseContext&) { return BoolResult(RunRootSignatures(state)); }},
        {"xbox_create_device", "device", nullptr, kDepGpu | kDepDll, true, true, false,
         "D3D12XboxCreateDevice Desktop + compat proxy validation and leak checks",
         [&](const CaseContext&) { return BoolResult(RunXboxCreateDevice(state)); }},
        {"scarlett_device_abi", "device", nullptr, kDepGpu | kDepDll, true, true, false,
         "Scarlett ID3D12Device11 heap properties and 17 tiled allocation ABI checks",
         [&](const CaseContext&) { return BoolResult(RunScarlettDeviceAbi(state)); }},
        {"scarlett_child_device_and_mirror", "device", nullptr, kDepGpu | kDepDll, true, true, false,
         "Scarlett child device identity and CPU descriptor mirror lifetime",
         [&](const CaseContext&) { return BoolResult(TestScarlettChildDeviceAndMirror(state.api)); }},
        {"scarlett_command_objects", "command", nullptr, kDepGpu | kDepDll, true, true, false,
         "Scarlett queue vtable, timestamps, Signal2X/WaitX, multi-fence, list/DispatchMeshX ABI",
         [&](const CaseContext&) { return BoolResult(RunScarlettCommandObjects(state)); }},
        {"scarlett_fence_held_recording", "queue", nullptr, kDepGpu | kDepDll, true, true, false,
         "Scarlett fence-held recording generation ordering",
         [&](const CaseContext&) { return BoolResult(RunScarlettFenceHeldRecording(state)); }},
        {"scarlett_future_fence_producer", "queue", nullptr, kDepGpu | kDepDll, true, true, false,
         "Scarlett future fence producer cross-queue completion",
         [&](const CaseContext&) { return BoolResult(RunScarlettFutureFenceProducer(state)); }},
        {"scarlett_delayed_value_producer", "queue", nullptr, kDepGpu | kDepDll, true, true, false,
         "Scarlett delayed value producer queue wait and signal",
         [&](const CaseContext&) { return BoolResult(RunScarlettDelayedValueProducer(state)); }},
        {"scarlett_interleaved_value_compute_direct", "queue", nullptr, kDepGpu | kDepDll, true, true, false,
         "Scarlett interleaved value segments (Compute -> Direct)",
         [&](const CaseContext&) { return BoolResult(RunScarlettInterleavedComputeDirect(state)); }},
        {"scarlett_interleaved_value_direct_compute", "queue", nullptr, kDepGpu | kDepDll, true, true, false,
         "Scarlett interleaved value segments (Direct -> Compute)",
         [&](const CaseContext&) { return BoolResult(RunScarlettInterleavedDirectCompute(state)); }},
        {"scarlett_unwrapped_private_data_value_split", "queue", nullptr, kDepGpu | kDepDll, true, true, false,
         "Scarlett unwrapped and private-data value split",
         [&](const CaseContext&) { return BoolResult(RunScarlettUnwrappedPrivateDataValueSplit(state)); }},
        {"scarlett_lazy_object_metadata", "resource", nullptr, kDepGpu | kDepDll, true, true, false,
         "Scarlett deferred-resource and CPU descriptor-heap metadata",
         [&](const CaseContext&) { return BoolResult(RunScarlettLazyObjectMetadata(state)); }},
        {"scarlett_gpu_only_ibv", "queue", nullptr, kDepGpu | kDepDll, true, true, false,
         "Scarlett GPU-only index buffer view draw and readback",
         [&](const CaseContext&) { return BoolResult(RunScarlettGpuOnlyIbv(state)); }},
        {"scarlett_pipeline_stream", "pipeline", nullptr, kDepGpu | kDepDll, true, true, false,
         "Scarlett pipeline stream creation and subobject validation",
         [&](const CaseContext&) { return BoolResult(RunScarlettPipelineStream(state)); }},
        {"scarlett_raw_sampler_range_copy", "device", nullptr, kDepGpu | kDepDll, true, true, false,
         "Scarlett sampler range and simple copies from title mirror bytes",
         [&](const CaseContext&) { return BoolResult(RunScarlettRawSamplerRangeCopy(state)); }},
        {"scarlett_debug_layer", "debug", nullptr, kDepGpu | kDepDll, true, true, false,
         "D3D12 Debug Layer copy-state and standard/extended command lists",
         [&](const CaseContext&) { return BoolResult(RunScarlettDebugLayer(state)); }},
        {"scarlett_debug_layer_copy_state", "debug", nullptr, kDepGpu | kDepDll, false, true, true,
         "D3D12 Debug Layer copy-state regression only (--copy-state-only)",
         [&](const CaseContext&) { return BoolResult(RunScarlettDebugLayerCopyState(state)); }},
        {"scarlett_committed_clear_readback", "readback", nullptr, kDepGpu | kDepDll, true, true, false,
         "Scarlett committed resource clear and GPU readback",
         [&](const CaseContext&) { return BoolResult(RunScarlettCommittedClearReadback(state)); }},
        {"graphics_root_dictionary", "cpu", nullptr, kDepCpu, true, true, false,
         "Graphics PRIV and FSSM table, root VA, IA flags and static sampler identity",
         [&](const CaseContext&) { return BoolResult(RunGraphicsRootDictionaryChecks()); }},
        {"root_indexed_base_prepare_coverage", "cpu", nullptr, kDepCpu, true, true, false,
         "Root-indexed base-table prepare coverage boundaries (255/256, 511/512, 1023/1024/1025, 700-slot)",
         [&](const CaseContext&) { return BoolResult(RunRootIndexedBasePrepareCoverage()); }},
        {"root_indexed_gap_coverage", "cpu", nullptr, kDepCpu, true, true, false,
         "Root-indexed gap coverage: unwritten constant, masked sub-index, wrapped shift-add, out-of-range target",
         [&](const CaseContext&) { return BoolResult(pc_compat::test_fixtures::RunNativeRootIndexGapChecks()); }},
        {"wide_table_gpu_readback", "readback", nullptr, kDepGpu | kDepDll, true, true, false,
         "Wide (1024-slot) title descriptor table GPU dispatch readback incl. slot rewrite",
         [&](const CaseContext&) { return BoolResult(RunWideTableGpuReadback(state)); }},
        {"scarlett_native_nv12_plane_srv", "readback", nullptr, kDepGpu | kDepDll, false, true, false,
         "Explicit shim NV12 Y and UV SRVs sampled on the same native device as the reference",
         [&](const CaseContext&) { return RunScarlettNativeNv12Planes(state.api, false); }},
        {"scarlett_native_nv12_plane_copy", "readback", nullptr, kDepGpu | kDepDll, false, true, false,
         "Public Scarlett whole-plane NV12 Y and UV readback with aligned offset and padded pitch",
         [&](const CaseContext&) { return RunScarlettNativeNv12Planes(state.api, true); }},
        {"barrier_origin_callback_registration", "debug", nullptr, kDepGpu | kDepDll, true, true, false,
         "Native device lifetime and exactly-once barrier-origin callback registration",
         [&](const CaseContext&) { return BoolResult(TestBarrierOriginCallbackRegistration(state.api)); }},
    };

    const int rc = RunSuite(cfg, cases, argc, argv);
    if (rc != 0 && state.dll) {
        // Do not explicitly FreeLibrary(d3d12_xs.dll) after a passing Scarlett/debug-layer run:
        // process-lifetime singletons tear down safely on process exit.
        FreeLibrary(state.dll);
    } else if (rc == 0 && state.dll) {
        std::puts("ALL TESTS PASSED: Xbox ABI and host entry verified with 0 leaks");
    }
    return rc;
}
