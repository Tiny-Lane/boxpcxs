#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "srv.h"
#include "uav.h"
#include "../scarlett_translated_shader_cache.h"
#include "../scarlett_descriptor_bridge.h"

#include <dxgi1_4.h>
#include <wrl/client.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

int g_failures = 0;

void CheckImpl(bool cond, const char* expr, int line) noexcept
{
    if (!cond) {
        std::fprintf(stderr, "[FAIL] line %d: %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(expr) CheckImpl((expr), #expr, __LINE__)

void TestFormatClassificationAndReinterpretation()
{
    struct TwinCase {
        DXGI_FORMAT input;
        DXGI_FORMAT expectedTwin;
        UINT expectedStride;
    };
    constexpr std::array<TwinCase, 6u> kTwinCases{{
        {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_UINT, 8u | pc_compat::kHalfViewStrideUnsignedIntFlag},
        {DXGI_FORMAT_R16G16B16A16_SINT,  DXGI_FORMAT_R16G16B16A16_UINT, 8u | pc_compat::kHalfViewStrideUnsignedIntFlag},
        {DXGI_FORMAT_R16G16_FLOAT,       DXGI_FORMAT_R16G16_UINT,       4u | pc_compat::kHalfViewStrideUnsignedIntFlag},
        {DXGI_FORMAT_R16G16_SINT,        DXGI_FORMAT_R16G16_UINT,       4u | pc_compat::kHalfViewStrideUnsignedIntFlag},
        {DXGI_FORMAT_R16_FLOAT,          DXGI_FORMAT_R16_UINT,          2u | pc_compat::kHalfViewStrideUnsignedIntFlag},
        {DXGI_FORMAT_R16_SINT,           DXGI_FORMAT_R16_UINT,          2u | pc_compat::kHalfViewStrideUnsignedIntFlag},
    }};

    for (const auto& tc : kTwinCases) {
        CHECK(pc_compat::ResolveHalfViewUnsignedTwinFormat(tc.input) == tc.expectedTwin);
        CHECK(pc_compat::ClassifyHalfViewTypedBufferFormat(tc.input) ==
              pc_compat::HalfViewFormatKind::ReinterpretedToUint);

        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = tc.input;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.FirstElement = 17ull;
        srv.Buffer.NumElements = 256u;
        srv.Buffer.StructureByteStride = 0u;
        srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;

        pc_compat::HalfViewReinterpretInfo srvInfo{};
        CHECK(pc_compat::TryReinterpretBufferSrvForHalfView(srv, &srvInfo));
        CHECK(srv.Format == tc.expectedTwin);
        CHECK(srv.Buffer.FirstElement == 17ull);
        CHECK(srv.Buffer.NumElements == 256u);
        CHECK(srv.Buffer.StructureByteStride == 0u);
        CHECK(srv.Buffer.Flags == D3D12_BUFFER_SRV_FLAG_NONE);
        CHECK(srvInfo.kind == pc_compat::HalfViewFormatKind::ReinterpretedToUint);
        CHECK(srvInfo.originalFormat == tc.input);
        CHECK(srvInfo.effectiveFormat == tc.expectedTwin);
        CHECK(srvInfo.encodedStride == tc.expectedStride);
        CHECK((srvInfo.encodedStride & (1u << 30u)) == 0u);
        CHECK(srvInfo.reinterpreted);
        CHECK(!srvInfo.inexact);

        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = tc.input;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.FirstElement = 9ull;
        uav.Buffer.NumElements = 128u;
        uav.Buffer.StructureByteStride = 0u;
        uav.Buffer.CounterOffsetInBytes = 0ull;
        uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;

        pc_compat::HalfViewReinterpretInfo uavInfo{};
        CHECK(pc_compat::TryReinterpretBufferUavForHalfView(uav, &uavInfo));
        CHECK(uav.Format == tc.expectedTwin);
        CHECK(uav.Buffer.FirstElement == 9ull);
        CHECK(uav.Buffer.NumElements == 128u);
        CHECK(uavInfo.kind == pc_compat::HalfViewFormatKind::ReinterpretedToUint);
        CHECK(uavInfo.encodedStride == tc.expectedStride);
        CHECK(uavInfo.reinterpreted);
        CHECK(!uavInfo.inexact);
    }

    constexpr std::array<DXGI_FORMAT, 7u> kExactUnsigned{{
        DXGI_FORMAT_R16G16B16A16_UINT,
        DXGI_FORMAT_R16G16_UINT,
        DXGI_FORMAT_R16_UINT,
        DXGI_FORMAT_R10G10B10A2_UINT,
        DXGI_FORMAT_R8G8B8A8_UINT,
        DXGI_FORMAT_R8G8_UINT,
        DXGI_FORMAT_R8_UINT,
    }};
    for (const DXGI_FORMAT fmt : kExactUnsigned) {
        CHECK(pc_compat::IsExactHalfViewUnsignedFormat(fmt));
        CHECK(pc_compat::ClassifyHalfViewTypedBufferFormat(fmt) ==
              pc_compat::HalfViewFormatKind::AlreadyExactUnsigned);

        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = fmt;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.NumElements = 64u;
        pc_compat::HalfViewReinterpretInfo info{};
        CHECK(!pc_compat::TryReinterpretBufferSrvForHalfView(srv, &info));
        CHECK(srv.Format == fmt);
        CHECK(info.kind == pc_compat::HalfViewFormatKind::AlreadyExactUnsigned);
        CHECK(!info.reinterpreted);
        CHECK(!info.inexact);
        CHECK((info.encodedStride & pc_compat::kHalfViewStrideUnsignedIntFlag) != 0u);
    }

    constexpr std::array<DXGI_FORMAT, 6u> kInexact{{
        DXGI_FORMAT_R16_UNORM,
        DXGI_FORMAT_R16_SNORM,
        DXGI_FORMAT_R16G16B16A16_UNORM,
        DXGI_FORMAT_R8G8B8A8_UNORM,
        DXGI_FORMAT_R8_SINT,
        DXGI_FORMAT_R32_FLOAT,
    }};
    for (const DXGI_FORMAT fmt : kInexact) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = fmt;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.NumElements = 32u;
        pc_compat::HalfViewReinterpretInfo info{};
        CHECK(!pc_compat::TryReinterpretBufferSrvForHalfView(srv, &info));
        CHECK(srv.Format == fmt);
        CHECK(info.kind == pc_compat::HalfViewFormatKind::InexactConversion);
        CHECK(!info.reinterpreted);
        CHECK(info.inexact);
    }

    // Non-buffer, raw, structured, and RTAS views must remain NotApplicable.
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC texSrv{};
        texSrv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        texSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        texSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        texSrv.Texture2D.MipLevels = 1u;
        pc_compat::HalfViewReinterpretInfo info{};
        CHECK(!pc_compat::TryReinterpretBufferSrvForHalfView(texSrv, &info));
        CHECK(texSrv.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
        CHECK(info.kind == pc_compat::HalfViewFormatKind::NotApplicable);

        D3D12_SHADER_RESOURCE_VIEW_DESC rawSrv{};
        rawSrv.Format = DXGI_FORMAT_R32_TYPELESS;
        rawSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        rawSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        rawSrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        rawSrv.Buffer.NumElements = 16u;
        CHECK(!pc_compat::TryReinterpretBufferSrvForHalfView(rawSrv, &info));
        CHECK(info.kind == pc_compat::HalfViewFormatKind::NotApplicable);

        D3D12_SHADER_RESOURCE_VIEW_DESC structSrv{};
        structSrv.Format = DXGI_FORMAT_UNKNOWN;
        structSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        structSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        structSrv.Buffer.StructureByteStride = 16u;
        structSrv.Buffer.NumElements = 16u;
        CHECK(!pc_compat::TryReinterpretBufferSrvForHalfView(structSrv, &info));
        CHECK(info.kind == pc_compat::HalfViewFormatKind::NotApplicable);

        D3D12_UNORDERED_ACCESS_VIEW_DESC texUav{};
        texUav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        texUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        CHECK(!pc_compat::TryReinterpretBufferUavForHalfView(texUav, &info));
        CHECK(info.kind == pc_compat::HalfViewFormatKind::NotApplicable);
    }
}

void TestTableSlotPlanningAndSignatures()
{
    const std::array<pc_compat::HalfViewPlace, 6u> places{{
        {4u, 24u}, // slot 3
        {1u, 0u},  // slot 0
        {4u, 8u},  // slot 1
        {4u, 8u},  // duplicate slot 1
        {4u, 12u}, // unaligned (not multiple of 8 dwords)
        {4u, 80u}, // slot 10 (beyond limit=8)
    }};

    uint32_t relSlots[8]{};
    uint32_t count = 0u;
    uint32_t requiredSpan = 0u;
    uint32_t unalignedCount = 0u;
    CHECK(pc_compat::CollectHalfViewRelativeSlotsForTable(
        places, 4u, 8u, relSlots, 8u, count, &requiredSpan, &unalignedCount));
    CHECK(count == 2u);
    CHECK(relSlots[0] == 1u);
    CHECK(relSlots[1] == 3u);
    CHECK(requiredSpan == 11u);
    CHECK(unalignedCount == 1u);

    const std::span<const uint32_t> active(relSlots, count);
    CHECK(!pc_compat::IsRelativeSlotHalfView(active, 0u));
    CHECK(pc_compat::IsRelativeSlotHalfView(active, 1u));
    CHECK(!pc_compat::IsRelativeSlotHalfView(active, 2u));
    CHECK(pc_compat::IsRelativeSlotHalfView(active, 3u));
    CHECK(!pc_compat::IsRelativeSlotHalfView(active, 4u));

    const uint64_t sigA = pc_compat::ComputeHalfViewOverrideSignature(active);
    const std::array<uint32_t, 1u> other{1u};
    const uint64_t sigB = pc_compat::ComputeHalfViewOverrideSignature(other);
    CHECK(sigA != 0ull);
    CHECK(sigB != 0ull);
    CHECK(sigA != sigB);
    CHECK(pc_compat::ComputeHalfViewOverrideSignature({}) == 0ull);

    std::vector<pc_compat::HalfViewPlace> merged;
    const std::array<pc_compat::HalfViewPlace, 2u> stageA{{{2u, 16u}, {0u, 0u}}};
    const std::array<pc_compat::HalfViewPlace, 2u> stageB{{{2u, 16u}, {1u, 8u}}};
    CHECK(pc_compat::MergeStageHalfViewPlaces(stageA, stageB, merged));
    CHECK(merged.size() == 3u);
    CHECK(merged[0] == (pc_compat::HalfViewPlace{0u, 0u}));
    CHECK(merged[1] == (pc_compat::HalfViewPlace{1u, 8u}));
    CHECK(merged[2] == (pc_compat::HalfViewPlace{2u, 16u}));
}

void TestPcshV3TrailerCodecAndRustParity()
{
    const std::array<pc_compat::HalfViewPcshTableSpan, 2u> spans{{
        {1u, false, 4u},
        {4u, true, 16u},
    }};
    const std::array<pc_compat::HalfViewPlace, 3u> halfViews{{
        {1u, 0u},
        {4u, 8u},
        {4u, 24u},
    }};

    std::vector<uint8_t> encoded;
    CHECK(pc_compat::AppendPcshV3Trailer(spans, halfViews, encoded));
    CHECK(encoded.size() == 8u + (2u + 3u) * 8u);

    std::vector<pc_compat::HalfViewPcshTableSpan> decodedSpans;
    std::vector<pc_compat::HalfViewPlace> decodedHalfViews;
    CHECK(pc_compat::ParsePcshV3Trailer(encoded, decodedSpans, decodedHalfViews));
    CHECK(decodedSpans.size() == 2u);
    CHECK(decodedSpans[0].slot == 1u && !decodedSpans[0].hasCbv && decodedSpans[0].descriptors == 4u);
    CHECK(decodedSpans[1].slot == 4u && decodedSpans[1].hasCbv && decodedSpans[1].descriptors == 16u);
    CHECK(decodedHalfViews.size() == 3u);
    CHECK(decodedHalfViews[0] == halfViews[0]);
    CHECK(decodedHalfViews[1] == halfViews[1]);
    CHECK(decodedHalfViews[2] == halfViews[2]);

    // Exact byte-for-byte parity with shader_cache_transcoder Rust unit test vector:
    // 0 table spans, 3 half_views: (1, 0), (4, 8), (4, 24).
    const std::array<uint8_t, 32u> kRustParityBytes{{
        0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x04, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00,
        0x04, 0x00, 0x00, 0x00, 0x18, 0x00, 0x00, 0x00,
    }};
    std::vector<uint8_t> cppEncodedNoSpans;
    CHECK(pc_compat::AppendPcshV3Trailer({}, halfViews, cppEncodedNoSpans));
    CHECK(cppEncodedNoSpans.size() == kRustParityBytes.size());
    CHECK(std::memcmp(cppEncodedNoSpans.data(), kRustParityBytes.data(), kRustParityBytes.size()) == 0);

    CHECK(pc_compat::ParsePcshV3Trailer(kRustParityBytes, decodedSpans, decodedHalfViews));
    CHECK(decodedSpans.empty());
    CHECK(decodedHalfViews.size() == 3u);

    // Malformed cases must fail closed and clear outputs.
    {
        std::span<const uint8_t> truncated(kRustParityBytes.data(), kRustParityBytes.size() - 8u);
        CHECK(!pc_compat::ParsePcshV3Trailer(truncated, decodedSpans, decodedHalfViews));
        CHECK(decodedSpans.empty() && decodedHalfViews.empty());

        const std::array<uint8_t, 8u> zeroHv{{0, 0, 0, 0, 0, 0, 0, 0}};
        CHECK(!pc_compat::ParsePcshV3Trailer(zeroHv, decodedSpans, decodedHalfViews));

        auto badReserved = kRustParityBytes;
        badReserved[9] = 1u;
        CHECK(!pc_compat::ParsePcshV3Trailer(badReserved, decodedSpans, decodedHalfViews));

        auto badOrder = kRustParityBytes;
        badOrder[28] = 0x08;
        CHECK(!pc_compat::ParsePcshV3Trailer(badOrder, decodedSpans, decodedHalfViews));
    }
}

void TestWarpDeviceReconcileAndCreateViews()
{
    wchar_t sysDir[MAX_PATH]{};
    const UINT sysLen = GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir));
    CHECK(sysLen > 0u && sysLen < MAX_PATH - 16u);
    if (sysLen == 0u || sysLen >= MAX_PATH - 16u) {
        return;
    }

    wchar_t d3d12Path[MAX_PATH]{};
    wchar_t dxgiPath[MAX_PATH]{};
    std::swprintf(d3d12Path, ARRAYSIZE(d3d12Path), L"%ls\\d3d12.dll", sysDir);
    std::swprintf(dxgiPath, ARRAYSIZE(dxgiPath), L"%ls\\dxgi.dll", sysDir);

    HMODULE d3d12Mod = LoadLibraryW(d3d12Path);
    HMODULE dxgiMod = LoadLibraryW(dxgiPath);
    CHECK(d3d12Mod != nullptr);
    CHECK(dxgiMod != nullptr);
    if (!d3d12Mod || !dxgiMod) {
        return;
    }

    using PfnGetDebug = HRESULT(WINAPI*)(REFIID, void**);
    using PfnCreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    using PfnCreateFactory2 = HRESULT(WINAPI*)(UINT, REFIID, void**);

    const auto pGetDebug = reinterpret_cast<PfnGetDebug>(GetProcAddress(d3d12Mod, "D3D12GetDebugInterface"));
    const auto pCreateDevice = reinterpret_cast<PfnCreateDevice>(GetProcAddress(d3d12Mod, "D3D12CreateDevice"));
    const auto pCreateFactory2 = reinterpret_cast<PfnCreateFactory2>(GetProcAddress(dxgiMod, "CreateDXGIFactory2"));
    CHECK(pCreateDevice != nullptr && pCreateFactory2 != nullptr);
    if (!pCreateDevice || !pCreateFactory2) {
        return;
    }

    bool debugEnabled = false;
    if (pGetDebug) {
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(pGetDebug(IID_PPV_ARGS(debug.GetAddressOf()))) && debug) {
            debug->EnableDebugLayer();
            debugEnabled = true;
        }
    }

    ComPtr<IDXGIFactory4> factory;
    CHECK(SUCCEEDED(pCreateFactory2(0u, IID_PPV_ARGS(factory.GetAddressOf()))));
    ComPtr<IDXGIAdapter> warp;
    if (factory) {
        CHECK(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(warp.GetAddressOf()))));
    }

    ComPtr<ID3D12Device> device;
    CHECK(SUCCEEDED(pCreateDevice(warp.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.GetAddressOf()))));
    if (!device) {
        return;
    }

    ComPtr<ID3D12InfoQueue> infoQueue;
    if (debugEnabled) {
        (void)device.As(&infoQueue);
        if (infoQueue) {
            infoQueue->ClearStoredMessages();
        }
    }

    D3D12_HEAP_PROPERTIES heapProps{};
    heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bufDesc{};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = 4096ull;
    bufDesc.Height = 1u;
    bufDesc.DepthOrArraySize = 1u;
    bufDesc.MipLevels = 1u;
    bufDesc.Format = DXGI_FORMAT_UNKNOWN;
    bufDesc.SampleDesc.Count = 1u;
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bufDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    ComPtr<ID3D12Resource> buffer;
    CHECK(SUCCEEDED(device->CreateCommittedResource(
        &heapProps, D3D12_HEAP_FLAG_NONE, &bufDesc,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(buffer.GetAddressOf()))));

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.NumDescriptors = 32u;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    ComPtr<ID3D12DescriptorHeap> heap;
    CHECK(SUCCEEDED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(heap.GetAddressOf()))));
    if (!buffer || !heap) {
        return;
    }

    const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE heapStart = heap->GetCPUDescriptorHandleForHeapStart();
    UINT nextSlot = 0u;

    constexpr std::array<std::pair<DXGI_FORMAT, DXGI_FORMAT>, 6u> kPairs{{
        {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_UINT},
        {DXGI_FORMAT_R16G16B16A16_SINT,  DXGI_FORMAT_R16G16B16A16_UINT},
        {DXGI_FORMAT_R16G16_FLOAT,       DXGI_FORMAT_R16G16_UINT},
        {DXGI_FORMAT_R16G16_SINT,        DXGI_FORMAT_R16G16_UINT},
        {DXGI_FORMAT_R16_FLOAT,          DXGI_FORMAT_R16_UINT},
        {DXGI_FORMAT_R16_SINT,           DXGI_FORMAT_R16_UINT},
    }};

    for (const auto& [srcFmt, expectedTwin] : kPairs) {
        D3D12_SHADER_RESOURCE_VIEW_DESC inSrv{};
        inSrv.Format = srcFmt;
        inSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        inSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        inSrv.Buffer.FirstElement = 4ull;
        inSrv.Buffer.NumElements = 64u;
        D3D12_SHADER_RESOURCE_VIEW_DESC outSrv{};
        pc_compat::ScarlettViewReconcileResult srvDiag{};
        pc_compat::HalfViewReinterpretInfo srvHalf{};
        const auto* effSrv = pc_compat::ReconcileDesktopSrvDescForHalfView(
            *device.Get(), buffer.Get(), &inSrv, outSrv, DXGI_FORMAT_UNKNOWN, &srvDiag, &srvHalf);
        CHECK(effSrv != nullptr);
        CHECK(outSrv.Format == expectedTwin);
        CHECK(srvDiag.resolvedFormat == expectedTwin);
        CHECK(srvDiag.modified);
        CHECK(!srvDiag.unsupportedOnDevice);
        CHECK(srvHalf.reinterpreted);
        const D3D12_CPU_DESCRIPTOR_HANDLE srvCpu{heapStart.ptr + SIZE_T{nextSlot++} * inc};
        device->CreateShaderResourceView(buffer.Get(), effSrv, srvCpu);

        D3D12_UNORDERED_ACCESS_VIEW_DESC inUav{};
        inUav.Format = srcFmt;
        inUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        inUav.Buffer.FirstElement = 4ull;
        inUav.Buffer.NumElements = 64u;
        D3D12_UNORDERED_ACCESS_VIEW_DESC outUav{};
        pc_compat::ScarlettViewReconcileResult uavDiag{};
        pc_compat::HalfViewReinterpretInfo uavHalf{};
        const auto* effUav = pc_compat::ReconcileDesktopUavDescForHalfView(
            *device.Get(), buffer.Get(), &inUav, outUav, DXGI_FORMAT_UNKNOWN, &uavDiag, &uavHalf);
        CHECK(effUav != nullptr);
        CHECK(outUav.Format == expectedTwin);
        CHECK(uavDiag.resolvedFormat == expectedTwin);
        CHECK(uavDiag.modified);
        CHECK(!uavDiag.unsupportedOnDevice);
        CHECK(uavHalf.reinterpreted);
        const D3D12_CPU_DESCRIPTOR_HANDLE uavCpu{heapStart.ptr + SIZE_T{nextSlot++} * inc};
        device->CreateUnorderedAccessView(buffer.Get(), nullptr, effUav, uavCpu);
    }

    // Verify R16_UNORM buffer UAV preserves inexact diagnostic even if device
    // substitutes R16_UINT when R16_UNORM typed UAV store is unsupported.
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC inUav{};
        inUav.Format = DXGI_FORMAT_R16_UNORM;
        inUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        inUav.Buffer.FirstElement = 0ull;
        inUav.Buffer.NumElements = 64u;
        D3D12_UNORDERED_ACCESS_VIEW_DESC outUav{};
        pc_compat::HalfViewReinterpretInfo uavHalf{};
        const auto* effUav = pc_compat::ReconcileDesktopUavDescForHalfView(
            *device.Get(), buffer.Get(), &inUav, outUav, DXGI_FORMAT_UNKNOWN, nullptr, &uavHalf);
        CHECK(effUav != nullptr);
        CHECK(uavHalf.kind == pc_compat::HalfViewFormatKind::InexactConversion);
        CHECK(uavHalf.inexact);
        CHECK(!uavHalf.reinterpreted);
    }

    if (infoQueue) {
        const UINT64 msgCount = infoQueue->GetNumStoredMessagesAllowedByRetrievalFilter();
        UINT64 errorsOrWarnings = 0ull;
        for (UINT64 i = 0ull; i < msgCount; ++i) {
            SIZE_T bytes = 0u;
            (void)infoQueue->GetMessage(i, nullptr, &bytes);
            if (bytes == 0u) {
                continue;
            }
            std::vector<uint8_t> storage(bytes);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            if (SUCCEEDED(infoQueue->GetMessage(i, msg, &bytes)) &&
                (msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                 msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
                 (msg->Severity == D3D12_MESSAGE_SEVERITY_WARNING &&
                  static_cast<int>(msg->ID) != 989))) {
                ++errorsOrWarnings;
                std::fprintf(stderr, "[D3D12 DEBUG #%d] %s\n", static_cast<int>(msg->ID), msg->pDescription);
            }
        }
        CHECK(errorsOrWarnings == 0ull);
    }

    // Verify ScarlettDescriptorBridge::ResolveGpuTableForTranslated with
    // halfViewRelSlots on both non-mirrored and CPU-mirrored heaps.
    {
        // Small heap (no dynamicPool_): halfViewRelSlots with FLOAT/SINT must fail closed (E_OUTOFMEMORY).
        {
            pc_compat::ScarlettDescriptorBridge bridge(device.Get());
            bridge.SetCpuCopyMirrorEnabled(false);

            D3D12_DESCRIPTOR_HEAP_DESC visDesc{};
            visDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            visDesc.NumDescriptors = 64u;
            visDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            pc_compat::ScarlettDescriptorBridge::HeapOptions opts{};
            opts.xboxGpu = {0x10000000ull, 32u};
            opts.xboxCpu = {0x20000000ull, 32u};
            std::unique_ptr<pc_compat::ScarlettDescriptorBridge::Heap> bridgeHeap;
            CHECK(SUCCEEDED(bridge.CreateHeap(visDesc, opts, bridgeHeap)));
            if (bridgeHeap && bridgeHeap->NativeVisibleHeap()) {
                D3D12_SHADER_RESOURCE_VIEW_DESC d{};
                d.Format = DXGI_FORMAT_R16_FLOAT;
                d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                d.Buffer.NumElements = 32u;
                CHECK(SUCCEEDED(bridge.CreateShaderResourceView(
                    buffer.Get(), &d, {static_cast<SIZE_T>(opts.xboxCpu.base)})));
                const std::array<uint32_t, 1u> halfSlots{0u};
                D3D12_GPU_DESCRIPTOR_HANDLE outGpu{};
                ID3D12DescriptorHeap* outHeap = nullptr;
                UINT outIdx = 0u;
                D3D12_DESCRIPTOR_HEAP_TYPE outType{};
                ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease;
                CHECK(bridge.ResolveGpuTableForTranslated(
                    opts.xboxGpu.base, 1u, outGpu, &outHeap, &outIdx, &outType, &lease, true, false,
                    halfSlots) == E_OUTOFMEMORY);
                CHECK(lease == nullptr);
            }
        }

        auto verifyBridgeMode = [&](bool mirrorMode) {
            pc_compat::ScarlettDescriptorBridge bridge(device.Get());
            bridge.SetCpuCopyMirrorEnabled(mirrorMode);

            constexpr UINT kTranslatedHeapCount = 1000000u;
            D3D12_DESCRIPTOR_HEAP_DESC visDesc{};
            visDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            visDesc.NumDescriptors = kTranslatedHeapCount;
            visDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

            void* mirrorMem = nullptr;
            pc_compat::ScarlettDescriptorBridge::HeapOptions opts{};
            opts.xboxGpu = {0x10000000ull, 32u};
            opts.visiblePrefixOnFailure = 65536u;
            if (mirrorMode) {
                mirrorMem = VirtualAlloc(
                    nullptr, SIZE_T{kTranslatedHeapCount} * inc,
                    MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
                CHECK(mirrorMem != nullptr);
                if (!mirrorMem) {
                    return;
                }
                opts.xboxCpu = {reinterpret_cast<UINT64>(mirrorMem), inc};
                opts.mirrorXboxCpu = true;
            } else {
                opts.xboxCpu = {0x20000000ull, inc};
                opts.mirrorXboxCpu = false;
            }

            std::unique_ptr<pc_compat::ScarlettDescriptorBridge::Heap> bridgeHeap;
            CHECK(SUCCEEDED(bridge.CreateHeap(visDesc, opts, bridgeHeap)));
            ID3D12DescriptorHeap* visHeap = bridgeHeap ? bridgeHeap->NativeVisibleHeap() : nullptr;
            if (!visHeap) {
                if (mirrorMem) {
                    VirtualFree(mirrorMem, 0u, MEM_RELEASE);
                }
                return;
            }

            const auto writeSrv = [&](UINT slot, DXGI_FORMAT fmt) {
                D3D12_SHADER_RESOURCE_VIEW_DESC d{};
                d.Format = fmt;
                d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                d.Buffer.FirstElement = 0ull;
                d.Buffer.NumElements = 32u;
                const D3D12_CPU_DESCRIPTOR_HANDLE h{static_cast<SIZE_T>(opts.xboxCpu.base + UINT64{slot} * opts.xboxCpu.increment)};
                CHECK(SUCCEEDED(bridge.CreateShaderResourceView(buffer.Get(), &d, h)));
            };
            const auto writeUav = [&](UINT slot, DXGI_FORMAT fmt) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
                d.Format = fmt;
                d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                d.Buffer.FirstElement = 0ull;
                d.Buffer.NumElements = 32u;
                const D3D12_CPU_DESCRIPTOR_HANDLE h{static_cast<SIZE_T>(opts.xboxCpu.base + UINT64{slot} * opts.xboxCpu.increment)};
                CHECK(SUCCEEDED(bridge.CreateUnorderedAccessView(buffer.Get(), nullptr, &d, h)));
            };

            // Slot 0: R16G16B16A16_FLOAT SRV (needs UINT twin)
            // Slot 1: R16_SINT UAV (needs UINT twin, clearing signed bit 30)
            // Slot 2: R16_UINT SRV (already exact unsigned)
            writeSrv(0u, DXGI_FORMAT_R16G16B16A16_FLOAT);
            writeUav(1u, DXGI_FORMAT_R16_SINT);
            writeSrv(2u, DXGI_FORMAT_R16_UINT);

            // 1. Default call (no halfViewRelSlots): stays direct-visible.
            {
                D3D12_GPU_DESCRIPTOR_HANDLE outGpu{};
                ID3D12DescriptorHeap* outHeap = nullptr;
                UINT outIdx = 999u;
                D3D12_DESCRIPTOR_HEAP_TYPE outType{};
                ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease;
                CHECK(SUCCEEDED(bridge.ResolveGpuTableForTranslated(
                    opts.xboxGpu.base, 3u, outGpu, &outHeap, &outIdx, &outType, &lease, true, false)));
                CHECK(lease == nullptr);
                CHECK(outIdx == 0u);
                CHECK(outHeap == visHeap);
            }

            // 2. halfViewRelSlots targeting only already-exact R16_UINT slot 2: stays direct.
            {
                const std::array<uint32_t, 1u> exactOnly{2u};
                D3D12_GPU_DESCRIPTOR_HANDLE outGpu{};
                ID3D12DescriptorHeap* outHeap = nullptr;
                UINT outIdx = 999u;
                D3D12_DESCRIPTOR_HEAP_TYPE outType{};
                ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease;
                CHECK(SUCCEEDED(bridge.ResolveGpuTableForTranslated(
                    opts.xboxGpu.base, 3u, outGpu, &outHeap, &outIdx, &outType, &lease, true, false,
                    exactOnly)));
                CHECK(lease == nullptr);
                CHECK(outIdx == 0u);
            }

            // 3. halfViewRelSlots targeting FLOAT SRV (0) + SINT UAV (1): leases dynamic slice,
            // updates live stride table to unsigned VIEW_INTEGER, preserves title's direct slots.
            {
                const std::array<uint32_t, 2u> halfSlots{0u, 1u};
                D3D12_GPU_DESCRIPTOR_HANDLE outGpu{};
                ID3D12DescriptorHeap* outHeap = nullptr;
                UINT outIdx = 0u;
                D3D12_DESCRIPTOR_HEAP_TYPE outType{};
                ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease;
                CHECK(SUCCEEDED(bridge.ResolveGpuTableForTranslated(
                    opts.xboxGpu.base, 3u, outGpu, &outHeap, &outIdx, &outType, &lease, true, false,
                    halfSlots)));
                CHECK(lease != nullptr);
                CHECK(outIdx > 0u);
                CHECK(outHeap == visHeap);
                if (lease) {
                    CHECK(lease->Count() == 3u);
                }

                ID3D12Resource* strideRes = bridge.AcquireLiveStrideBufferForNativeHeap(visHeap);
                CHECK(strideRes != nullptr);
                if (strideRes != nullptr && lease != nullptr) {
                    void* mapped = nullptr;
                    const D3D12_RANGE readAll{0u, static_cast<SIZE_T>(strideRes->GetDesc().Width)};
                    if (SUCCEEDED(strideRes->Map(0u, &readAll, &mapped)) && mapped != nullptr) {
                        const auto* words = static_cast<const uint32_t*>(mapped);
                        // Leased slots carry unsigned twin strides (bit 31 set, bit 30 clear).
                        CHECK(words[outIdx + 0u] == (8u | pc_compat::kHalfViewStrideUnsignedIntFlag));
                        CHECK(words[outIdx + 1u] == (2u | pc_compat::kHalfViewStrideUnsignedIntFlag));
                        CHECK(words[outIdx + 2u] == (2u | pc_compat::kHalfViewStrideUnsignedIntFlag));
                        // Direct title slots keep their original non-reinterpreted strides.
                        CHECK(words[0u] == 8u);
                        CHECK(words[1u] == (2u | pc_compat::kHalfViewStrideSignedIntFlag));
                        strideRes->Unmap(0u, nullptr);
                    }
                }
            }
            bridgeHeap.reset();
            if (mirrorMem) {
                VirtualFree(mirrorMem, 0u, MEM_RELEASE);
            }
        };

        verifyBridgeMode(false);
        verifyBridgeMode(true);
    }

    if (infoQueue) {
        const UINT64 msgCount = infoQueue->GetNumStoredMessagesAllowedByRetrievalFilter();
        UINT64 errorsOrWarnings = 0ull;
        for (UINT64 i = 0ull; i < msgCount; ++i) {
            SIZE_T bytes = 0u;
            (void)infoQueue->GetMessage(i, nullptr, &bytes);
            if (bytes == 0u) {
                continue;
            }
            std::vector<uint8_t> storage(bytes);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            if (SUCCEEDED(infoQueue->GetMessage(i, msg, &bytes)) &&
                (msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                 msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
                 (msg->Severity == D3D12_MESSAGE_SEVERITY_WARNING &&
                  static_cast<int>(msg->ID) != 989))) {
                ++errorsOrWarnings;
                std::fprintf(stderr, "[D3D12 DEBUG #%d] %s\n", static_cast<int>(msg->ID), msg->pDescription);
            }
        }
        CHECK(errorsOrWarnings == 0ull);
    }
}

void TestShaderCachePcshV3ParserAndRejectionGate()
{
    namespace cache = pc_compat::translated_shader_cache;

    // Rejection gate must remain active in all default/stride/memory masks until callers wire runtime bind.
    CHECK((cache::kDefaultRejectFeatureMask & cache::kFeatHalfViews) != 0u);
    CHECK((cache::kRejectFeatureMaskWithStrides & cache::kFeatHalfViews) != 0u);
    CHECK((cache::kRejectFeatureMaskWithMemory & cache::kFeatHalfViews) != 0u);
    CHECK((cache::kRejectFeatureMaskWithRootIndexedViews & cache::kFeatHalfViews) != 0u);
    CHECK((cache::kRejectFeatureMaskWithMemoryAndRootIndexedViews & cache::kFeatHalfViews) != 0u);

    cache::PackHeader hdr{};
    CHECK(!hdr.HasHalfViews());
    hdr.targetFlags = pc_compat::kHalfViewsTargetFlag;
    CHECK(hdr.HasHalfViews());

    // Build a minimal valid DXBC container carrying a CS DXIL program header
    // (type=5 Compute, major=6, minor=6) so ValidateDxilContainerStage accepts it.
    auto makeMinimalCsDxil = []() {
        std::vector<uint8_t> dxil;
        auto pushU32 = [&](uint32_t v) {
            dxil.push_back(static_cast<uint8_t>(v & 0xFFu));
            dxil.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
            dxil.push_back(static_cast<uint8_t>((v >> 16u) & 0xFFu));
            dxil.push_back(static_cast<uint8_t>((v >> 24u) & 0xFFu));
        };
        // 32B DXBC header + 4B part offset table + 8B part header + 24B DXIL program header = 68B
        dxil.insert(dxil.end(), {'D', 'X', 'B', 'C'});
        for (int i = 0; i < 4; ++i) { pushU32(0u); } // hash
        pushU32(1u);  // version
        pushU32(68u); // total size
        pushU32(1u);  // part count
        pushU32(36u); // part[0] offset
        dxil.insert(dxil.end(), {'D', 'X', 'I', 'L'});
        pushU32(24u); // part size
        // DXIL ProgramHeader: version = (stage<<16)|(major<<4)|minor -> (5<<16)|(6<<4)|6
        pushU32((5u << 16u) | (6u << 4u) | 6u);
        pushU32(6u);  // size in dwords
        dxil.insert(dxil.end(), {'D', 'X', 'I', 'L'});
        pushU32(0x106u); // dxil version
        pushU32(16u);    // bitcode offset
        pushU32(0u);     // bitcode size
        return dxil;
    };

    const std::vector<uint8_t> csDxil = makeMinimalCsDxil();
    auto buildPcshRecord = [&](uint32_t version, uint32_t featureMask,
                               const std::vector<uint8_t>& trailer) {
        std::vector<uint8_t> rec;
        auto pushU32 = [&](uint32_t v) {
            rec.push_back(static_cast<uint8_t>(v & 0xFFu));
            rec.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
            rec.push_back(static_cast<uint8_t>((v >> 16u) & 0xFFu));
            rec.push_back(static_cast<uint8_t>((v >> 24u) & 0xFFu));
        };
        rec.insert(rec.end(), {'P', 'C', 'S', 'H'});
        pushU32(version);
        pushU32(static_cast<uint32_t>(cache::Stage::Compute));
        pushU32((32u << 8u) | 2u | pc_compat::kHalfViewsTargetFlag);
        pushU32(999999u);
        pushU32(0u);
        pushU32(4u); // userDataDwords
        pushU32(0u); // udCount
        pushU32(0u); // sampCount
        pushU32(0u); // cbvCount
        pushU32(0u); // srvCount
        pushU32(0u); // uavCount
        pushU32(0u); // rivCount
        pushU32(static_cast<uint32_t>(csDxil.size()));
        rec.insert(rec.end(), 32u, 0x5Au); // sha256
        rec.insert(rec.end(), 16u, 0xA5u); // dxbc hash
        pushU32(featureMask);
        rec.insert(rec.end(), csDxil.begin(), csDxil.end());
        rec.insert(rec.end(), trailer.begin(), trailer.end());
        return rec;
    };

    const std::array<pc_compat::HalfViewPcshTableSpan, 1u> spans{{{2u, false, 8u}}};
    const std::array<pc_compat::HalfViewPlace, 2u> places{{{2u, 8u}, {2u, 24u}}};
    std::vector<uint8_t> v3Trailer;
    CHECK(pc_compat::AppendPcshV3Trailer(spans, places, v3Trailer));

    // Valid PCSH v3 record parses and propagates halfViews into TranslatedStagePlan.
    {
        const auto recBytes = buildPcshRecord(cache::kHalfViewsRecordVersion, cache::kFeatHalfViews, v3Trailer);
        cache::TranslatedShaderRecord parsed{};
        CHECK(cache::detail::ParsePcshRecord(recBytes, cache::Stage::Compute, parsed));
        CHECK((parsed.featureMask & cache::kFeatHalfViews) != 0u);
        CHECK(parsed.tableSpans.size() == 1u);
        CHECK(parsed.tableSpans[0].slot == 2u && parsed.tableSpans[0].descriptors == 8u);
        CHECK(parsed.halfViews.size() == 2u);
        CHECK(parsed.halfViews[0] == places[0]);
        CHECK(parsed.halfViews[1] == places[1]);

        const cache::TranslatedStagePlan stagePlan = cache::MakeTranslatedStagePlan(parsed, 0u);
        CHECK(stagePlan.HasHalfViews());
        CHECK(stagePlan.halfViews.size() == 2u);
        CHECK(stagePlan.halfViews[1] == places[1]);
    }

    // Fail-closed: v2 claiming kFeatHalfViews must be rejected.
    {
        const auto badV2 = buildPcshRecord(cache::kTableSpanRecordVersion, cache::kFeatHalfViews, {});
        cache::TranslatedShaderRecord parsed{};
        CHECK(!cache::detail::ParsePcshRecord(badV2, cache::Stage::Compute, parsed));
    }

    // Fail-closed: v3 without kFeatHalfViews must be rejected.
    {
        const auto badV3 = buildPcshRecord(cache::kHalfViewsRecordVersion, 0u, v3Trailer);
        cache::TranslatedShaderRecord parsed{};
        CHECK(!cache::detail::ParsePcshRecord(badV3, cache::Stage::Compute, parsed));
    }
}

} // namespace

int main()
{
    TestFormatClassificationAndReinterpretation();
    TestTableSlotPlanningAndSignatures();
    TestPcshV3TrailerCodecAndRustParity();
    TestShaderCachePcshV3ParserAndRejectionGate();
    TestWarpDeviceReconcileAndCreateViews();
    if (g_failures != 0) {
        std::fprintf(stderr, "half_views_test FAILED (%d failures)\n", g_failures);
        return 1;
    }
    std::printf("half_views_test PASSED (WARP + Debug Layer verified)\n");
    return 0;
}

