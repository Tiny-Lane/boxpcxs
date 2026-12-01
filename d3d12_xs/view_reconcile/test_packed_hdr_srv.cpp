#include "rtv.h"
#include "srv.h"
#include "packed_hdr_backing.h"
#include "uav.h"

#include <bit>
#include <cstdio>
#include <cstdlib>

namespace {

using Microsoft::WRL::ComPtr;
using namespace pc_compat;

void Check(bool ok, const char* expression, int line)
{
    if (!ok) {
        std::fprintf(stderr, "Line %d: %s\n", line, expression);
        std::exit(1);
    }
}

#define CHECK(expression) Check((expression), #expression, __LINE__)

constexpr DXGI_FORMAT kRgb9e5 = DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
constexpr DXGI_FORMAT kUint = DXGI_FORMAT_R32_UINT;
constexpr DXGI_FORMAT kFloat = DXGI_FORMAT_R16G16B16A16_FLOAT;

ComPtr<ID3D12Resource> MakeTexture(
    ID3D12Device& device, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags)
{
    const D3D12_HEAP_PROPERTIES heap{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC desc{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 16ull, 16u, 2u, 3u, format,
        {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    ComPtr<ID3D12Resource> resource;
    CHECK(SUCCEEDED(device.CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(resource.GetAddressOf()))));
    return resource;
}

D3D12_SHADER_RESOURCE_VIEW_DESC MakeView(DXGI_FORMAT format)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.Format = format;
    desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    desc.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(3, 1, 5, 0);
    desc.Texture2DArray = {1u, 2u, 1u, 1u, 0u, 0.0f};
    return desc;
}

void CheckCast(ID3D12Device& device, DXGI_FORMAT sourceFormat, DXGI_FORMAT viewFormat)
{
    const auto source = MakeTexture(device, sourceFormat, D3D12_RESOURCE_FLAG_NONE);
    const auto input = MakeView(viewFormat);
    D3D12_SHADER_RESOURCE_VIEW_DESC output{};
    ScarlettViewReconcileResult diag{};

    CHECK(ReconcileDesktopSrvDesc(device, source.Get(), &input, output, sourceFormat, &diag));
    CHECK(diag.requiresCrossFormatSrvBacking && diag.unsupportedOnDevice);

    CHECK(ReconcileDesktopSrvDesc(device, source.Get(), &input, output, sourceFormat, &diag, true));
    CHECK(diag.requiresCrossFormatSrvBacking && !diag.unsupportedOnDevice);
    CHECK(output.Format == viewFormat && output.ViewDimension == input.ViewDimension);
    CHECK(output.Shader4ComponentMapping == input.Shader4ComponentMapping);
    CHECK(output.Texture2DArray.MostDetailedMip == 1u && output.Texture2DArray.MipLevels == 2u);
    CHECK(output.Texture2DArray.FirstArraySlice == 1u && output.Texture2DArray.ArraySize == 1u);

    ComPtr<ID3D12Resource> twin;
    CHECK(view_reconcile_detail::TryCreatePackedHdrSrvTwin(device, source.Get(), viewFormat, twin));
    const D3D12_RESOURCE_DESC twinDesc = twin->GetDesc();
    CHECK(twinDesc.Format == viewFormat && twinDesc.MipLevels == 3u && twinDesc.DepthOrArraySize == 2u);
}

void CheckStandIn(ID3D12Device& device)
{
    const auto source = MakeTexture(device, kFloat,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    auto input = MakeView(kRgb9e5);
    D3D12_SHADER_RESOURCE_VIEW_DESC output{};
    ScarlettViewReconcileResult diag{};
    CHECK(ReconcileDesktopSrvDesc(device, source.Get(), &input, output, kRgb9e5, &diag, true));
    CHECK(!diag.requiresCrossFormatSrvBacking && !diag.unsupportedOnDevice);
    CHECK(output.Format == kFloat);
    CHECK(output.Shader4ComponentMapping == D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(5, 1, 5, 0));

    CHECK(ReconcileDesktopSrvDesc(device, source.Get(), nullptr, output, kRgb9e5, &diag));
    CHECK(diag.synthesizedNullDesc && output.Format == kFloat);
    CHECK(output.Shader4ComponentMapping == D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 1, 2, 5));

    CHECK(ReconcileDesktopSrvDesc(device, source.Get(), &input, output, kFloat, &diag, true));
    CHECK(diag.unsupportedOnDevice && output.Format == kRgb9e5);
    input.Format = kUint;
    CHECK(ReconcileDesktopSrvDesc(device, source.Get(), &input, output, kRgb9e5, &diag, true));
    CHECK(diag.unsupportedOnDevice && !diag.requiresCrossFormatSrvBacking && output.Format == kUint);

    D3D12_RENDER_TARGET_VIEW_DESC rtv{};
    rtv.Format = kRgb9e5;
    rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
    rtv.Texture2DArray.ArraySize = 2u;
    D3D12_RENDER_TARGET_VIEW_DESC desktopRtv{};
    CHECK(ReconcileDesktopRtvDesc(device, source.Get(), &rtv, desktopRtv, kRgb9e5, &diag));
    CHECK(!diag.unsupportedOnDevice && desktopRtv.Format == kFloat);

    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = kRgb9e5;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    uav.Texture2DArray.ArraySize = 2u;
    D3D12_UNORDERED_ACCESS_VIEW_DESC desktopUav{};
    CHECK(ReconcileDesktopUavDesc(device, source.Get(), &uav, desktopUav, kRgb9e5, &diag));
    CHECK(!diag.unsupportedOnDevice && desktopUav.Format == kFloat);
    CHECK(MapShadowUavViewFormat(&device, kRgb9e5) == kFloat);
    CHECK(MapShadowUavResourceFormat(device, kRgb9e5) == kFloat);
}

} // namespace

int main()
{
    const HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    CHECK(d3d12);
    const auto createDevice = std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12, "D3D12CreateDevice"));
    CHECK(createDevice);
    ComPtr<ID3D12Device> device;
    CHECK(SUCCEEDED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))));
    CheckCast(*device.Get(), kUint, kRgb9e5);
    CheckCast(*device.Get(), DXGI_FORMAT_R32_TYPELESS, kRgb9e5);
    CheckCast(*device.Get(), kRgb9e5, kUint);
    CheckStandIn(*device.Get());
    device.Reset();
    FreeLibrary(d3d12);
    std::puts("PASS: packed HDR SRV backing and RGBA16F view reconciliation.");
}
