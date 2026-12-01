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
constexpr DXGI_FORMAT kR11G11B10 = DXGI_FORMAT_R11G11B10_FLOAT;
constexpr DXGI_FORMAT kFloat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_FORMAT kFloatTypeless = DXGI_FORMAT_R16G16B16A16_TYPELESS;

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

void CheckStandInResource(
    ID3D12Device& device, DXGI_FORMAT resourceFormat, DXGI_FORMAT expectedFormat)
{
    const bool canRt = view_reconcile_detail::SupportsRenderTarget(device, expectedFormat);
    const bool canUav = view_reconcile_detail::SupportsTypedUavStore(device, expectedFormat);
    const D3D12_RESOURCE_FLAGS flags =
        (canRt ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE) |
        (canUav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE);
    const auto source = MakeTexture(device, resourceFormat, flags);
    auto input = MakeView(kRgb9e5);
    D3D12_SHADER_RESOURCE_VIEW_DESC output{};
    ScarlettViewReconcileResult diag{};
    CHECK(ReconcileDesktopSrvDesc(device, source.Get(), &input, output, kRgb9e5, &diag, true));
    CHECK(!diag.requiresCrossFormatSrvBacking && !diag.unsupportedOnDevice);
    CHECK(output.Format == expectedFormat);
    CHECK(output.Shader4ComponentMapping == D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(5, 1, 5, 0));

    CHECK(ReconcileDesktopSrvDesc(device, source.Get(), nullptr, output, kRgb9e5, &diag));
    CHECK(diag.synthesizedNullDesc && output.Format == expectedFormat);
    CHECK(output.Shader4ComponentMapping == D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 1, 2, 5));

    // Reject RGB9E5 stand-in when the title resource itself was not RGB9E5.
    CHECK(ReconcileDesktopSrvDesc(device, source.Get(), &input, output, expectedFormat, &diag, true));
    CHECK(diag.unsupportedOnDevice && output.Format == kRgb9e5);
    input.Format = kUint;
    CHECK(ReconcileDesktopSrvDesc(device, source.Get(), &input, output, kRgb9e5, &diag, true));
    CHECK(diag.unsupportedOnDevice && !diag.requiresCrossFormatSrvBacking && output.Format == kUint);

    if (canRt) {
        D3D12_RENDER_TARGET_VIEW_DESC rtv{};
        rtv.Format = kRgb9e5;
        rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        rtv.Texture2DArray.ArraySize = 2u;
        D3D12_RENDER_TARGET_VIEW_DESC desktopRtv{};
        CHECK(ReconcileDesktopRtvDesc(device, source.Get(), &rtv, desktopRtv, kRgb9e5, &diag));
        CHECK(!diag.unsupportedOnDevice && desktopRtv.Format == expectedFormat);
    }

    if (canUav) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = kRgb9e5;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        uav.Texture2DArray.ArraySize = 2u;
        D3D12_UNORDERED_ACCESS_VIEW_DESC desktopUav{};
        CHECK(ReconcileDesktopUavDesc(device, source.Get(), &uav, desktopUav, kRgb9e5, &diag));
        CHECK(!diag.unsupportedOnDevice && desktopUav.Format == expectedFormat);
    }
}

void CheckStandIn(ID3D12Device& device)
{
    // Verify helper classification and stand-in format resolution directly.
    CHECK(view_reconcile_detail::ResolveRgb9e5StandInResourceFormat(kR11G11B10) == kR11G11B10);
    CHECK(view_reconcile_detail::ResolveRgb9e5StandInResourceFormat(kFloat) == kFloat);
    CHECK(view_reconcile_detail::ResolveRgb9e5StandInResourceFormat(kFloatTypeless) == kFloat);
    CHECK(view_reconcile_detail::ClassifyPackedHdrSrv(kR11G11B10, kRgb9e5, kRgb9e5) ==
          view_reconcile_detail::PackedHdrSrvMode::ColorStandIn);
    CHECK(view_reconcile_detail::ClassifyPackedHdrSrv(kFloat, kRgb9e5, kRgb9e5) ==
          view_reconcile_detail::PackedHdrSrvMode::ColorStandIn);
    CHECK(view_reconcile_detail::ClassifyPackedHdrSrv(kFloatTypeless, kRgb9e5, kRgb9e5) ==
          view_reconcile_detail::PackedHdrSrvMode::ColorStandIn);
    CHECK(view_reconcile_detail::ClassifyPackedHdrSrv(kR11G11B10, kR11G11B10, kRgb9e5) ==
          view_reconcile_detail::PackedHdrSrvMode::Unsupported);
    CHECK(view_reconcile_detail::ClassifyPackedHdrSrv(kFloat, kFloat, kRgb9e5) ==
          view_reconcile_detail::PackedHdrSrvMode::Unsupported);

    // Verify both preferred unsigned R11G11B10F and fallback RGBA16F stand-ins.
    CheckStandInResource(device, kR11G11B10, kR11G11B10);
    CheckStandInResource(device, kFloat, kFloat);
    CheckStandInResource(device, kFloatTypeless, kFloat);

    // Verify null-resource RTV/UAV and shadow UAV stand-in selection.
    const DXGI_FORMAT expectedNullRtv =
        view_reconcile_detail::SupportsRenderTarget(device, kRgb9e5)
            ? kRgb9e5
            : (view_reconcile_detail::SupportsRenderTarget(device, kR11G11B10) ? kR11G11B10 : kFloat);
    D3D12_RENDER_TARGET_VIEW_DESC nullRtv{};
    nullRtv.Format = kRgb9e5;
    nullRtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
    nullRtv.Texture2DArray.ArraySize = 2u;
    D3D12_RENDER_TARGET_VIEW_DESC desktopRtv{};
    ScarlettViewReconcileResult diag{};
    CHECK(ReconcileDesktopRtvDesc(device, nullptr, &nullRtv, desktopRtv, kRgb9e5, &diag));
    CHECK(!diag.unsupportedOnDevice && desktopRtv.Format == expectedNullRtv);

    const DXGI_FORMAT expectedNullUav =
        view_reconcile_detail::SupportsTypedUavStore(device, kRgb9e5)
            ? kRgb9e5
            : (view_reconcile_detail::SupportsTypedUavStore(device, kR11G11B10) ? kR11G11B10 : kFloat);
    D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav{};
    nullUav.Format = kRgb9e5;
    nullUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    nullUav.Texture2DArray.ArraySize = 2u;
    D3D12_UNORDERED_ACCESS_VIEW_DESC desktopUav{};
    CHECK(ReconcileDesktopUavDesc(device, nullptr, &nullUav, desktopUav, kRgb9e5, &diag));
    CHECK(!diag.unsupportedOnDevice && desktopUav.Format == expectedNullUav);

    const DXGI_FORMAT expectedShadowUav =
        view_reconcile_detail::SupportsTypedUavStore(device, kR11G11B10) ? kR11G11B10 : kFloat;
    CHECK(MapShadowUavViewFormat(&device, kRgb9e5) == expectedShadowUav);
    CHECK(MapShadowUavViewFormat(nullptr, kRgb9e5) == kFloat);
    CHECK(MapShadowUavResourceFormat(device, kRgb9e5) == expectedShadowUav);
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
    std::puts("PASS: packed HDR SRV backing and R11G11B10F/RGBA16F view reconciliation.");
}
