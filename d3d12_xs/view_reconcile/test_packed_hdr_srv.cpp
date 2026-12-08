#include "rtv.h"
#include "srv.h"
#include "packed_hdr_backing.h"
#include "uav.h"
#include "../memory/resource_alias_manager.h"
#include "../tests/fixtures/buffer_readback_fixture.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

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

    auto& registry = srv_backing::CrossFormatAliasTwinRegistry::Instance();
    ComPtr<ID3D12Resource> twin;
    D3D12_RESOURCE_DESC twinDesc{};
    auto staleGeometry = source->GetDesc();
    ++staleGeometry.Width;
    CHECK(!registry.GetOrCreateTwin(&device, source.Get(), staleGeometry, viewFormat, twin, twinDesc));
    bool direct = false;
    CHECK(view_reconcile_detail::TryResolvePackedHdrSrvBacking(device, source.Get(), viewFormat, twin, direct));
    CHECK(!direct && twin.Get() != source.Get());
    twinDesc = twin->GetDesc();
    CHECK(twinDesc.Format == viewFormat && twinDesc.MipLevels == 3u && twinDesc.DepthOrArraySize == 2u);
    registry.OnSourceDestroyed(source.Get());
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

        // Reject R32_UINT RTV on an RGB9E5 stand-in rather than rewriting to float.
        rtv.Format = kUint;
        CHECK(ReconcileDesktopRtvDesc(device, source.Get(), &rtv, desktopRtv, kRgb9e5, &diag));
        CHECK(diag.unsupportedOnDevice && desktopRtv.Format == kUint);
    }

    if (canUav) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = kRgb9e5;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        uav.Texture2DArray.ArraySize = 2u;
        D3D12_UNORDERED_ACCESS_VIEW_DESC desktopUav{};
        CHECK(ReconcileDesktopUavDesc(device, source.Get(), &uav, desktopUav, kRgb9e5, &diag));
        CHECK(!diag.unsupportedOnDevice && desktopUav.Format == expectedFormat);

        // Reject R32_UINT packed-word UAV on an RGB9E5 stand-in BOTH when originalScarlettFormat
        // is RGB9E5 AND when it is UNKNOWN (PrepareUavShadow re-reconciliation path).
        uav.Format = kUint;
        CHECK(ReconcileDesktopUavDesc(device, source.Get(), &uav, desktopUav, kRgb9e5, &diag));
        CHECK(diag.unsupportedOnDevice && desktopUav.Format == kUint);
        CHECK(ReconcileDesktopUavDesc(device, source.Get(), &uav, desktopUav, DXGI_FORMAT_UNKNOWN, &diag));
        CHECK(diag.unsupportedOnDevice && desktopUav.Format == kUint);

        // Reject RGB9E5 UAV on a genuine non-RGB9E5 float texture.
        uav.Format = kRgb9e5;
        CHECK(ReconcileDesktopUavDesc(device, source.Get(), &uav, desktopUav, expectedFormat, &diag));
        CHECK(diag.unsupportedOnDevice && desktopUav.Format == kRgb9e5);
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
    CHECK(MapShadowUavViewFormat(nullptr, kRgb9e5) == kR11G11B10);
    CHECK(MapShadowUavResourceFormat(device, kRgb9e5) == expectedShadowUav);

    // Same-family cross-format UAV shadow uses typeless twin; cross-family R11G11B10+R32_UINT must NOT bridge.
    CHECK(MapShadowUavResourceFormat(device, DXGI_FORMAT_R32_FLOAT, kUint) == DXGI_FORMAT_R32_TYPELESS);
    CHECK(MapShadowUavResourceFormat(device, kR11G11B10, kUint) == kR11G11B10);

    // Reject RGB9E5 UAV on R32_UINT / R32_TYPELESS resources.
    const auto r32Tex = MakeTexture(device, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    D3D12_UNORDERED_ACCESS_VIEW_DESC badE5Uav{};
    badE5Uav.Format = kRgb9e5;
    badE5Uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    badE5Uav.Texture2DArray.ArraySize = 2u;
    CHECK(ReconcileDesktopUavDesc(device, r32Tex.Get(), &badE5Uav, desktopUav, kUint, &diag));
    CHECK(diag.unsupportedOnDevice && desktopUav.Format == kRgb9e5);

    // Verify forbidden raw bit-copy matrix blocking R9G9B9E5/R32_* <-> float stand-ins.
    CHECK(view_reconcile_detail::IsForbiddenPackedHdrBitCopyPair(kUint, kR11G11B10));
    CHECK(view_reconcile_detail::IsForbiddenPackedHdrBitCopyPair(kR11G11B10, kUint));
    CHECK(view_reconcile_detail::IsForbiddenPackedHdrBitCopyPair(DXGI_FORMAT_R32_TYPELESS, kR11G11B10));
    CHECK(view_reconcile_detail::IsForbiddenPackedHdrBitCopyPair(kRgb9e5, kR11G11B10));
    CHECK(view_reconcile_detail::IsForbiddenPackedHdrBitCopyPair(kUint, kFloat));
    CHECK(view_reconcile_detail::IsForbiddenPackedHdrBitCopyPair(kRgb9e5, kFloat));
    CHECK(view_reconcile_detail::IsForbiddenPackedHdrBitCopyPair(kUint, kFloatTypeless));
    CHECK(!view_reconcile_detail::IsForbiddenPackedHdrBitCopyPair(kUint, kRgb9e5));
    CHECK(!view_reconcile_detail::IsForbiddenPackedHdrBitCopyPair(kRgb9e5, kUint));
    CHECK(!view_reconcile_detail::IsForbiddenPackedHdrBitCopyPair(kR11G11B10, kR11G11B10));
    CHECK(!view_reconcile_detail::IsForbiddenPackedHdrBitCopyPair(kFloat, kFloat));

    // Verify MapRgb9e5StandInComponents forces alpha=1 on every lane reading memory component 3.
    CHECK(view_reconcile_detail::MapRgb9e5StandInComponents(D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING) ==
          D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 1, 2, 5));
    CHECK(view_reconcile_detail::MapRgb9e5StandInComponents(
              D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(3, 3, 2, 3)) ==
          D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(5, 5, 2, 5));
}

bool HasDebugErrors(ID3D12InfoQueue* iq, const char* context)
{
    if (!iq) {
        return false;
    }
    bool hasError = false;
    const UINT64 count = iq->GetNumStoredMessages();
    for (UINT64 i = 0u; i < count; ++i) {
        SIZE_T len = 0u;
        iq->GetMessage(i, nullptr, &len);
        if (len == 0u) {
            continue;
        }
        auto* msg = static_cast<D3D12_MESSAGE*>(std::malloc(len));
        if (msg && SUCCEEDED(iq->GetMessage(i, msg, &len))) {
            if (msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
                std::fprintf(stderr, "[%s] D3D12 error #%d: %s\n",
                             context, static_cast<int>(msg->ID), msg->pDescription);
                hasError = true;
            }
        }
        std::free(msg);
    }
    iq->ClearStoredMessages();
    return hasError;
}

void ExecuteAndWait(ID3D12Device& device, ID3D12CommandQueue& queue, ID3D12GraphicsCommandList& cmdList)
{
    ID3D12CommandList* lists[] = {&cmdList};
    queue.ExecuteCommandLists(1u, lists);
    ComPtr<ID3D12Fence> fence;
    CHECK(SUCCEEDED(device.CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()))));
    CHECK(SUCCEEDED(queue.Signal(fence.Get(), 1ull)));
    CHECK(SUCCEEDED(test_fixtures::WaitForNativeFence(fence.Get(), 1ull, 30000u, nullptr, &device)));
}

void CheckRelaxedFormatCasting(ID3D12Device& device, ID3D12InfoQueue* iq)
{
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 opts12{};
    const bool queried12 = SUCCEEDED(
        device.CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &opts12, sizeof(opts12)));
    const bool rfcSupported = SupportsRelaxedFormatCasting(device);
    std::printf("INFO: RelaxedFormatCasting=%d EnhancedBarriers=%d\n",
                rfcSupported ? 1 : 0,
                (queried12 && opts12.EnhancedBarriersSupported) ? 1 : 0);

    // Depth resources and pure R32_FLOAT title allocations must never opt into packed HDR casting.
    D3D12_RESOURCE_DESC depthDesc{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 16ull, 16u, 1u, 1u, DXGI_FORMAT_R32_TYPELESS,
        {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    CHECK(!CanUseRelaxedPackedHdrCasting(depthDesc, DXGI_FORMAT_D32_FLOAT));
    depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    CHECK(!CanUseRelaxedPackedHdrCasting(depthDesc, DXGI_FORMAT_D32_FLOAT));
    CHECK(!CanUseRelaxedPackedHdrCasting(depthDesc, DXGI_FORMAT_R32_FLOAT));
    CHECK(CanUseRelaxedPackedHdrCasting(depthDesc, DXGI_FORMAT_R32_UINT));
    CHECK(CanUseRelaxedPackedHdrCasting(depthDesc, DXGI_FORMAT_R32_TYPELESS));

    if (!rfcSupported) {
        return;
    }

    const D3D12_HEAP_PROPERTIES defaultHeap{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};

    ComPtr<ID3D12DescriptorHeap> descHeap;
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 32u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    CHECK(SUCCEEDED(device.CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(descHeap.GetAddressOf()))));
    ComPtr<ID3D12DescriptorHeap> gpuHeap;
    const D3D12_DESCRIPTOR_HEAP_DESC gpuHeapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    CHECK(SUCCEEDED(device.CreateDescriptorHeap(&gpuHeapDesc, IID_PPV_ARGS(gpuHeap.GetAddressOf()))));
    const UINT inc = device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto cpuAt = [&](UINT idx) noexcept {
        D3D12_CPU_DESCRIPTOR_HANDLE h = descHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(idx) * inc;
        return h;
    };

    struct CastVariant {
        DXGI_FORMAT nativeFmt;
        DXGI_FORMAT origFmt;
        D3D12_RESOURCE_FLAGS flags;
        DXGI_FORMAT viewFmt;
        bool expectUav;
    };
    const CastVariant variants[] = {
        {DXGI_FORMAT_R32_TYPELESS, kUint, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kRgb9e5, true},
        {DXGI_FORMAT_R32_TYPELESS, kUint,
         D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kRgb9e5, true},
        {kUint, kUint, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kRgb9e5, true},
        {kRgb9e5, kRgb9e5, D3D12_RESOURCE_FLAG_NONE, kUint, false},
    };

    ComPtr<ID3D12CommandQueue> queue;
    const D3D12_COMMAND_QUEUE_DESC qDesc{
        D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
        D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    CHECK(SUCCEEDED(device.CreateCommandQueue(&qDesc, IID_PPV_ARGS(queue.GetAddressOf()))));
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmdList;
    CHECK(SUCCEEDED(device.CreateCommandAllocator(
        D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))));
    CHECK(SUCCEEDED(device.CreateCommandList(
        0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(cmdList.GetAddressOf()))));
    std::vector<ComPtr<ID3D12Resource>> keptResources;
    keptResources.reserve(std::size(variants) + 1u);

    for (const auto& v : variants) {
        const D3D12_RESOURCE_DESC desc{
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 16ull, 16u, 2u, 3u, v.nativeFmt,
            {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, v.flags};
        D3D12_CLEAR_VALUE clearVal{};
        const D3D12_CLEAR_VALUE* clearPtr = nullptr;
        if ((v.flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0) {
            clearVal.Format = DXGI_FORMAT_R32_FLOAT;
            clearPtr = &clearVal;
        }
        ComPtr<ID3D12Resource> res;
        bool usedRelaxed = false;
        CHECK(SUCCEEDED(CreateCommittedResourcePreferPackedHdrCast(
            device, defaultHeap, D3D12_HEAP_FLAG_NONE, desc, D3D12_RESOURCE_STATE_COMMON,
            clearPtr, v.origFmt, IID_PPV_ARGS(res.GetAddressOf()), &usedRelaxed)));
        CHECK(usedRelaxed);
        CHECK(IsResourcePackedHdrCastable(res.Get()));

        // Direct cast must succeed even when allowCrossFormatSrvBacking == false.
        const auto input = MakeView(v.viewFmt);
        D3D12_SHADER_RESOURCE_VIEW_DESC output{};
        ScarlettViewReconcileResult diag{};
        CHECK(ReconcileDesktopSrvDesc(device, res.Get(), &input, output, v.origFmt, &diag, false));
        CHECK(diag.usesDirectCrossFormatCast && !diag.requiresCrossFormatSrvBacking && !diag.unsupportedOnDevice);
        CHECK(output.Format == v.viewFmt);

        // Resolve helper returns source directly with zero twin allocation.
        ComPtr<ID3D12Resource> backing;
        bool resolvedDirect = false;
        CHECK(view_reconcile_detail::TryResolvePackedHdrSrvBacking(
            device, res.Get(), v.viewFmt, backing, resolvedDirect));
        CHECK(resolvedDirect && backing.Get() == res.Get());

        // Create actual D3D12 SRV + UAV descriptors on the single castable resource.
        device.CreateShaderResourceView(res.Get(), &output, cpuAt(0u));
        if (v.expectUav) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = kUint;
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            uav.Texture2DArray = {0u, 0u, 2u, 0u};
            device.CreateUnorderedAccessView(res.Get(), nullptr, &uav, cpuAt(1u));
        }
        if ((v.flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0) {
            ComPtr<ID3D12DescriptorHeap> rtvHeap;
            const D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{
                D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
            CHECK(SUCCEEDED(device.CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(rtvHeap.GetAddressOf()))));
            D3D12_RENDER_TARGET_VIEW_DESC rtv{};
            rtv.Format = DXGI_FORMAT_R32_FLOAT;
            rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
            rtv.Texture2DArray = {0u, 0u, 2u, 0u};
            device.CreateRenderTargetView(res.Get(), &rtv, rtvHeap->GetCPUDescriptorHandleForHeapStart());
        }
        // Verify legacy ResourceBarrier transitions work on CreateCommittedResource3 textures.
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        if (v.expectUav) {
            b.Transition = {res.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            cmdList->ResourceBarrier(1u, &b);
            b.Transition = {res.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            cmdList->ResourceBarrier(1u, &b);
            b.Transition = {res.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON};
            cmdList->ResourceBarrier(1u, &b);
        }
        keptResources.push_back(std::move(res));
        CHECK(!HasDebugErrors(iq, "CheckRelaxedFormatCasting"));
    }

    // Also verify placed resource Relaxed Format Casting (CreatePlacedResource2) for UMA pools.
    const D3D12_RESOURCE_DESC placedDesc{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 16ull, 16u, 1u, 1u, DXGI_FORMAT_R32_UINT,
        {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    const D3D12_RESOURCE_ALLOCATION_INFO placedAlloc = device.GetResourceAllocationInfo(0u, 1u, &placedDesc);
    D3D12_HEAP_DESC placedHeapDesc{};
    placedHeapDesc.SizeInBytes = placedAlloc.SizeInBytes;
    placedHeapDesc.Properties = defaultHeap;
    placedHeapDesc.Alignment = placedAlloc.Alignment;
    placedHeapDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
    ComPtr<ID3D12Heap> placedHeap;
    CHECK(SUCCEEDED(device.CreateHeap(&placedHeapDesc, IID_PPV_ARGS(placedHeap.GetAddressOf()))));
    ComPtr<ID3D12Resource> placedRes;
    bool placedUsedRelaxed = false;
    CHECK(SUCCEEDED(CreatePlacedResourcePreferPackedHdrCast(
        device, *placedHeap.Get(), 0ull, placedDesc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, kUint, IID_PPV_ARGS(placedRes.GetAddressOf()), &placedUsedRelaxed)));
    CHECK(placedUsedRelaxed && IsResourcePackedHdrCastable(placedRes.Get()));
    D3D12_SHADER_RESOURCE_VIEW_DESC placedIn = MakeView(kRgb9e5);
    placedIn.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    placedIn.Texture2D = {0u, 1u, 0u, 0.0f};
    D3D12_SHADER_RESOURCE_VIEW_DESC placedOut{};
    ScarlettViewReconcileResult placedDiag{};
    CHECK(ReconcileDesktopSrvDesc(device, placedRes.Get(), &placedIn, placedOut, kUint, &placedDiag, false));
    CHECK(placedDiag.usesDirectCrossFormatCast && !placedDiag.requiresCrossFormatSrvBacking);
    device.CreateShaderResourceView(placedRes.Get(), &placedOut, cpuAt(2u));
    keptResources.push_back(std::move(placedRes));

    // Verify single-stage SRV initial states map cleanly to D3D12_BARRIER_LAYOUT_SHADER_RESOURCE
    // and retain Relaxed Format Casting for R32_UINT / R9G9B9E5_SHAREDEXP allocations.
    {
        D3D12_BARRIER_LAYOUT mappedLayout = D3D12_BARRIER_LAYOUT_COMMON;
        CHECK(TryMapLegacyStateToBarrierLayout(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, mappedLayout) &&
              mappedLayout == D3D12_BARRIER_LAYOUT_SHADER_RESOURCE);
        CHECK(TryMapLegacyStateToBarrierLayout(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, mappedLayout) &&
              mappedLayout == D3D12_BARRIER_LAYOUT_SHADER_RESOURCE);
        CHECK(TryMapLegacyStateToBarrierLayout(
                  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                  mappedLayout) &&
              mappedLayout == D3D12_BARRIER_LAYOUT_SHADER_RESOURCE);

        const D3D12_RESOURCE_STATES srvInitStates[] = {
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        };
        for (const D3D12_RESOURCE_STATES initState : srvInitStates) {
            const D3D12_RESOURCE_DESC srvDesc{
                D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 16ull, 16u, 1u, 1u, kRgb9e5,
                {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
            ComPtr<ID3D12Resource> srvRes;
            bool usedSrvRelaxed = false;
            CHECK(SUCCEEDED(CreateCommittedResourcePreferPackedHdrCast(
                device, defaultHeap, D3D12_HEAP_FLAG_NONE, srvDesc, initState,
                nullptr, kRgb9e5, IID_PPV_ARGS(srvRes.GetAddressOf()), &usedSrvRelaxed)));
            CHECK(usedSrvRelaxed && IsResourcePackedHdrCastable(srvRes.Get()));
            D3D12_SHADER_RESOURCE_VIEW_DESC u32View{};
            u32View.Format = kUint;
            u32View.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            u32View.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            u32View.Texture2D = {0u, 1u, 0u, 0.0f};
            D3D12_SHADER_RESOURCE_VIEW_DESC u32Out{};
            ScarlettViewReconcileResult u32Diag{};
            CHECK(ReconcileDesktopSrvDesc(device, srvRes.Get(), &u32View, u32Out, kRgb9e5, &u32Diag, false));
            CHECK(u32Diag.usesDirectCrossFormatCast && !u32Diag.unsupportedOnDevice);
            device.CreateShaderResourceView(srvRes.Get(), &u32Out, cpuAt(3u));
            keptResources.push_back(std::move(srvRes));
        }
        CHECK(!HasDebugErrors(iq, "CheckRelaxedFormatCasting.SingleStageSrv"));
    }

    // Verify multi-mip (4-level probe atlas), 6-layer 2DArray (sky-light cache), and 3D volume
    // (cloud/sky volume) R32_TYPELESS UAV <-> R9G9B9E5_SHAREDEXP SRV DirectCast + GPU UAV writes.
    {
        auto gpuCpuAt = [&](UINT idx) noexcept {
            D3D12_CPU_DESCRIPTOR_HANDLE h = gpuHeap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += static_cast<SIZE_T>(idx) * inc;
            return h;
        };
        auto gpuAt = [&](UINT idx) noexcept {
            D3D12_GPU_DESCRIPTOR_HANDLE h = gpuHeap->GetGPUDescriptorHandleForHeapStart();
            h.ptr += static_cast<UINT64>(idx) * inc;
            return h;
        };

        struct VolumeCase {
            D3D12_RESOURCE_DIMENSION dim;
            UINT64 width;
            UINT height;
            UINT16 depthOrArray;
            UINT16 mips;
        };
        const VolumeCase volumeCases[] = {
            {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 32ull, 32u, 1u, 4u}, // 4-level screen probe atlas
            {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 16ull, 16u, 6u, 4u}, // 6-layer sky-light cache
            {D3D12_RESOURCE_DIMENSION_TEXTURE3D, 16ull, 16u, 8u, 4u}, // 3D cloud/sky volume
        };
        ID3D12DescriptorHeap* heaps[] = {gpuHeap.Get()};
        cmdList->SetDescriptorHeaps(1u, heaps);
        // Packed R9G9B9E5 warm sunlight word (must survive as raw uint bits without R11G11B10 corruption).
        const UINT clearWord[4] = {0x8B35E700u, 0u, 0u, 0u};
        UINT slotIdx = 0u;
        for (const auto& vc : volumeCases) {
            const D3D12_RESOURCE_DESC volDesc{
                vc.dim, 0ull, vc.width, vc.height, vc.depthOrArray, vc.mips, DXGI_FORMAT_R32_TYPELESS,
                {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
            ComPtr<ID3D12Resource> volRes;
            bool usedVolRelaxed = false;
            CHECK(SUCCEEDED(CreateCommittedResourcePreferPackedHdrCast(
                device, defaultHeap, D3D12_HEAP_FLAG_NONE, volDesc, D3D12_RESOURCE_STATE_COMMON,
                nullptr, kUint, IID_PPV_ARGS(volRes.GetAddressOf()), &usedVolRelaxed)));
            CHECK(usedVolRelaxed && IsResourcePackedHdrCastable(volRes.Get()));

            D3D12_SHADER_RESOURCE_VIEW_DESC e5Srv{};
            e5Srv.Format = kRgb9e5;
            e5Srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            if (vc.dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
                e5Srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
                e5Srv.Texture3D = {0u, vc.mips, 0.0f};
            } else if (vc.depthOrArray > 1u) {
                e5Srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                e5Srv.Texture2DArray = {0u, vc.mips, 0u, vc.depthOrArray, 0u, 0.0f};
            } else {
                e5Srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                e5Srv.Texture2D = {0u, vc.mips, 0u, 0.0f};
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC e5Out{};
            ScarlettViewReconcileResult e5Diag{};
            CHECK(ReconcileDesktopSrvDesc(device, volRes.Get(), &e5Srv, e5Out, kUint, &e5Diag, false));
            CHECK(e5Diag.usesDirectCrossFormatCast && !e5Diag.requiresCrossFormatSrvBacking && !e5Diag.unsupportedOnDevice);
            device.CreateShaderResourceView(volRes.Get(), &e5Out, cpuAt(4u + slotIdx));

            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {volRes.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            cmdList->ResourceBarrier(1u, &b);

            for (UINT mip = 0u; mip < vc.mips; ++mip) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
                uav.Format = kUint;
                if (vc.dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
                    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
                    uav.Texture3D = {mip, 0u, (std::max)(1u, static_cast<UINT>(vc.depthOrArray) >> mip)};
                } else if (vc.depthOrArray > 1u) {
                    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
                    uav.Texture2DArray = {mip, 0u, vc.depthOrArray, 0u};
                } else {
                    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                    uav.Texture2D = {mip, 0u};
                }
                const UINT uSlot = slotIdx * 4u + mip;
                device.CreateUnorderedAccessView(volRes.Get(), nullptr, &uav, cpuAt(8u + uSlot));
                device.CreateUnorderedAccessView(volRes.Get(), nullptr, &uav, gpuCpuAt(uSlot));
                cmdList->ClearUnorderedAccessViewUint(gpuAt(uSlot), cpuAt(8u + uSlot), volRes.Get(), clearWord, 0u, nullptr);
            }

            b.Transition = {volRes.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            cmdList->ResourceBarrier(1u, &b);
            b.Transition = {volRes.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                            D3D12_RESOURCE_STATE_COMMON};
            cmdList->ResourceBarrier(1u, &b);
            keptResources.push_back(std::move(volRes));
            ++slotIdx;
        }
        CHECK(!HasDebugErrors(iq, "CheckRelaxedFormatCasting.MultiMipArray3D"));

        // Verify ResourceAliasManager::GetOrCreateShadowUavTwin preserves Relaxed Format Casting
        // for 6-layer / 4-mip and 3D R32_TYPELESS shadow UAV twins.
        auto lifeGuard = std::make_shared<int>(1);
        const auto dummySrc = MakeTexture(device, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE);
        const D3D12_RESOURCE_DESC twin6Desc{
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 16ull, 16u, 6u, 4u, DXGI_FORMAT_R32_TYPELESS,
            {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        auto twin6 = memory::ResourceAliasManager::Instance().GetOrCreateShadowUavTwin(
            &device, lifeGuard, nullptr, dummySrc.Get(), twin6Desc);
        CHECK(twin6 && IsResourcePackedHdrCastable(twin6.Get()));
        const D3D12_RESOURCE_DESC twin3dDesc{
            D3D12_RESOURCE_DIMENSION_TEXTURE3D, 0ull, 16ull, 16u, 8u, 4u, DXGI_FORMAT_R32_TYPELESS,
            {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        auto twin3d = memory::ResourceAliasManager::Instance().GetOrCreateShadowUavTwin(
            &device, lifeGuard, nullptr, dummySrc.Get(), twin3dDesc);
        CHECK(twin3d && IsResourcePackedHdrCastable(twin3d.Get()));
        memory::ResourceAliasManager::Instance().ReleaseForDevice(&device);
        CHECK(!HasDebugErrors(iq, "CheckRelaxedFormatCasting.ShadowUavTwin"));
    }

    CHECK(SUCCEEDED(cmdList->Close()));
    CHECK(!HasDebugErrors(iq, "CheckRelaxedFormatCasting.Close"));
    ExecuteAndWait(device, *queue.Get(), *cmdList.Get());
    CHECK(!HasDebugErrors(iq, "CheckRelaxedFormatCasting.Execute"));

    // Verify lazy ScarlettResource propagates plannedPackedHdrCastable without materializing.
    struct LazyCtx {
        ID3D12Device* dev = nullptr;
        bool materialized = false;
    } lazyCtx{&device, false};
    ScarlettResourceLazySpec lazySpec{};
    lazySpec.ctx = &lazyCtx;
    lazySpec.desktopDevice = &device;
    lazySpec.nativeDesc = {
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 16ull, 16u, 2u, 3u, DXGI_FORMAT_R32_TYPELESS,
        {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    lazySpec.plannedHeap = defaultHeap;
    lazySpec.estBytes = 65536ull;
    lazySpec.plannedPackedHdrCastable = true;
    lazySpec.fn = [](void* raw, ScarlettResource& self, ScarlettResourceMaterialization& result) noexcept -> HRESULT {
        auto* c = static_cast<LazyCtx*>(raw);
        c->materialized = true;
        const D3D12_HEAP_PROPERTIES h{
            D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        return CreateCommittedResourcePreferPackedHdrCast(
            *c->dev, h, D3D12_HEAP_FLAG_NONE, self.PlannedNativeDesc(),
            D3D12_RESOURCE_STATE_COMMON, nullptr, kUint, IID_PPV_ARGS(result.native.GetAddressOf()));
    };
    D3D12_RESOURCE_DESC titleDesc = lazySpec.nativeDesc;
    titleDesc.Format = kUint;
    ComPtr<ID3D12Resource> lazyProxyRes;
    CHECK(SUCCEEDED(ScarlettResource::CreateLazy(
        lazySpec, 0ull, 65536ull, true, IID_PPV_ARGS(lazyProxyRes.GetAddressOf()), nullptr, &titleDesc)));
    auto* lazyProxy = ScarlettResource::TryFromResource(lazyProxyRes.Get());
    CHECK(lazyProxy && !lazyProxy->IsMaterialized() && lazyProxy->IsPackedHdrCastable());
    const auto lazyView = MakeView(kRgb9e5);
    D3D12_SHADER_RESOURCE_VIEW_DESC lazyOut{};
    ScarlettViewReconcileResult lazyDiag{};
    CHECK(ReconcileDesktopSrvDesc(device, lazyProxyRes.Get(), &lazyView, lazyOut, DXGI_FORMAT_UNKNOWN, &lazyDiag, false));
    CHECK(!lazyProxy->IsMaterialized());
    CHECK(lazyDiag.usesDirectCrossFormatCast && !lazyDiag.requiresCrossFormatSrvBacking && !lazyDiag.unsupportedOnDevice);
    CHECK(!lazyCtx.materialized);
    CHECK(ScarlettResource::Unwrap(lazyProxyRes.Get()) != nullptr);
    CHECK(lazyCtx.materialized && lazyProxy->IsMaterialized() && lazyProxy->IsPackedHdrCastable());
}

// Complement gpu_hdr_alias (byte-level upload/twin/readback) with a real
// integer UAV producer and a shader consuming the packed lighting SRV. The
// last slice is deliberately beyond the staged-copy footprint limit.
void CheckGpuLightingView(ID3D12Device& device, ID3D12InfoQueue* iq, HMODULE d3d12)
{
    namespace fx = test_fixtures;
    constexpr UINT16 largeArray = 257u;
    static_assert(largeArray > srv_backing::CrossFormatAliasTwinRegistry::kMaxSubresources);
    static_assert(view_reconcile_detail::IsDirectTextureCopyPackedHdrPair(kUint, kRgb9e5));
    static_assert(view_reconcile_detail::IsDirectTextureCopyPackedHdrPair(kRgb9e5, kUint));
    static_assert(!view_reconcile_detail::IsDirectTextureCopyPackedHdrPair(DXGI_FORMAT_R32_TYPELESS, kRgb9e5));
    constexpr char shader[] = R"(
        cbuffer Args : register(b0) { uint arg; }
        RWTexture2DArray<uint> words : register(u0);
        Texture2DArray<float4> light : register(t0);
        RWByteAddressBuffer observed : register(u1);
        [numthreads(1,1,1)] void Produce() { words[uint3(0,0,0)] = arg; }
        [numthreads(1,1,1)] void Consume() { observed.Store4(arg, asuint(light.Load(int4(0,0,0,0)))); }
    )";
    const D3D12_DESCRIPTOR_RANGE ranges[] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 0u, 0u, 0u},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1u, 0u, 0u, 0u}};
    D3D12_ROOT_PARAMETER params[4]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0u, 0u, 1u};
    for (UINT i = 0u; i < 2u; ++i) {
        params[1u + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1u + i].DescriptorTable = {1u, &ranges[i]};
    }
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[3].Descriptor = {1u, 0u};
    const D3D12_ROOT_SIGNATURE_DESC rootDesc{4u, params, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const auto serialize = std::bit_cast<decltype(&D3D12SerializeRootSignature)>(
        GetProcAddress(d3d12, "D3D12SerializeRootSignature"));
    ComPtr<ID3DBlob> blob;
    CHECK(serialize && SUCCEEDED(serialize(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1,
        blob.GetAddressOf(), nullptr)));
    ComPtr<ID3D12RootSignature> root;
    CHECK(SUCCEEDED(device.CreateRootSignature(0u, blob->GetBufferPointer(), blob->GetBufferSize(),
        IID_PPV_ARGS(root.GetAddressOf()))));
    const auto makePso = [&](const char* entry) {
        std::vector<uint8_t> bytecode;
        CHECK(fx::CompileHlslShaderDxbc(shader, entry, "cs_5_0", D3DCOMPILE_ENABLE_STRICTNESS, bytecode));
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root.Get();
        desc.CS = {bytecode.data(), bytecode.size()};
        ComPtr<ID3D12PipelineState> pso;
        CHECK(SUCCEEDED(device.CreateComputePipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf()))));
        return pso;
    };
    const auto producer = makePso("Produce");
    const auto consumer = makePso("Consume");
    const UINT increment = device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    ComPtr<ID3D12DescriptorHeap> heap;
    CHECK(SUCCEEDED(device.CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(heap.GetAddressOf()))));
    auto cpuUav = heap->GetCPUDescriptorHandleForHeapStart(), cpuSrv = cpuUav;
    auto gpuUav = heap->GetGPUDescriptorHandleForHeapStart(), gpuSrv = gpuUav;
    cpuSrv.ptr += increment;
    gpuSrv.ptr += increment;

    constexpr UINT words[] = {(15u << 27) | (64u << 18) | (128u << 9) | 256u,
                              (16u << 27) | (16u << 18) | (336u << 9) | 448u};
    constexpr float expected[2][4] = {{0.5f, 0.25f, 0.125f, 1.0f}, {1.75f, 1.3125f, 0.0625f, 1.0f}};
    auto& registry = srv_backing::CrossFormatAliasTwinRegistry::Instance();
    enum class Path { TypedTwin, StagedTwin, Cast };
    for (const auto path : {Path::TypedTwin, Path::StagedTwin, Path::Cast}) {
        const bool cast = path == Path::Cast;
        if (cast && !SupportsRelaxedFormatCasting(device)) continue;
        const bool staged = path == Path::StagedTwin;
        const char* label = cast ? "cast" : staged ? "staged twin" : "typed twin";
        const UINT16 slices = staged ? 3u : largeArray;
        const auto props = fx::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
        const auto desc = fx::Texture2DDesc(4u, 4u, staged ? DXGI_FORMAT_R32_TYPELESS : kUint,
            1u, slices, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        ComPtr<ID3D12Resource> source, backing, output, readback;
        if (cast) {
            bool usedCast = false;
            CHECK(SUCCEEDED(CreateCommittedResourcePreferPackedHdrCast(device, props, D3D12_HEAP_FLAG_NONE,
                desc, D3D12_RESOURCE_STATE_COMMON, nullptr, kUint, IID_PPV_ARGS(source.GetAddressOf()),
                &usedCast)) && usedCast);
        } else {
            CHECK(SUCCEEDED(device.CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(source.GetAddressOf()))));
        }
        bool direct = false;
        CHECK(view_reconcile_detail::TryResolvePackedHdrSrvBacking(device, source.Get(), kRgb9e5, backing, direct));
        CHECK(direct == cast && (source.Get() == backing.Get()) == cast);
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = kUint;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        uav.Texture2DArray = {0u, slices - 1u, 1u, 0u};
        device.CreateUnorderedAccessView(source.Get(), nullptr, &uav, cpuUav);
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = kRgb9e5;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2DArray = {0u, 1u, slices - 1u, 1u, 0u, 0.0f};
        device.CreateShaderResourceView(backing.Get(), &srv, cpuSrv);
        CHECK(SUCCEEDED(fx::CreateCommittedBuffer(&device, D3D12_HEAP_TYPE_DEFAULT,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(expected), output, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)));
        CHECK(SUCCEEDED(fx::CreateCommittedBuffer(&device, D3D12_HEAP_TYPE_READBACK,
            D3D12_RESOURCE_STATE_COPY_DEST, sizeof(expected), readback)));
        fx::CommandQueueFixture commands;
        CHECK(SUCCEEDED(commands.Initialize(&device, D3D12_COMMAND_LIST_TYPE_COMPUTE, false)));
        auto* list = commands.List();
        const auto transition = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to,
                                    UINT sub = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
            const auto barrier = fx::TransitionBarrier(res, from, to, sub);
            list->ResourceBarrier(1u, &barrier);
        };
        ID3D12DescriptorHeap* heaps[]{heap.Get()};
        list->SetDescriptorHeaps(1u, heaps);
        list->SetComputeRootSignature(root.Get());
        list->SetComputeRootUnorderedAccessView(3u, output->GetGPUVirtualAddress());
        transition(source.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        std::vector<ComPtr<ID3D12Resource>> retained;
        for (UINT pass = 0u; pass < 2u; ++pass) {
            list->SetPipelineState(producer.Get());
            list->SetComputeRoot32BitConstant(0u, words[pass], 0u);
            list->SetComputeRootDescriptorTable(1u, gpuUav);
            list->Dispatch(1u, 1u, 1u);
            if (!cast) {
                registry.MarkSourceWritten(source.Get());
                ID3D12Resource* bound[]{backing.Get()};
                struct SourceStates {
                    D3D12_RESOURCE_STATES uniform;
                    std::span<const D3D12_RESOURCE_STATES> perSubresource;
                };
                const auto sync = [&](SourceStates query) {
                    return registry.SyncBoundTwins(&device, list, 1ull, bound, 1u, &retained, nullptr, 0u,
                        +[](void* ctx, ID3D12Resource*, std::span<const D3D12_RESOURCE_STATES>& states) noexcept {
                            const auto& q = *static_cast<SourceStates*>(ctx);
                            states = q.perSubresource;
                            return q.uniform;
                        }, &query);
                };
                constexpr auto uavState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                if (pass == 0u) {
                    CHECK(sync({uavState, {}}) == 1u && sync({uavState, {}}) == 0u);
                } else {
                    const auto readBits = D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                    transition(source.Get(), uavState, readBits, 0u);
                    transition(source.Get(), uavState, D3D12_RESOURCE_STATE_COMMON, 1u);
                    std::vector<D3D12_RESOURCE_STATES> actual(slices, uavState);
                    actual[0] = readBits;
                    actual[1] = D3D12_RESOURCE_STATE_COMMON;
                    const auto full = std::span<const D3D12_RESOURCE_STATES>(actual);
                    constexpr auto unknown = static_cast<D3D12_RESOURCE_STATES>(UINT_MAX);
                    const auto unsupported = registry.GetStats().skippedUnsupported;
                    CHECK(sync({unknown, {}}) == 0u && sync({unknown, full.first(slices - 1u)}) == 0u);
                    actual.back() = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE; // illegal on this compute list
                    CHECK(sync({unknown, full}) == 0u);
                    CHECK(registry.GetStats().skippedUnsupported == unsupported + 3u);
                    actual.back() = uavState;
                    CHECK(sync({unknown, full}) == 1u && sync({unknown, full}) == 0u);
                    // A guessed ALL_SUBRESOURCES barrier or failed restoration is a debug error.
                    transition(source.Get(), readBits, uavState, 0u);
                    transition(source.Get(), D3D12_RESOURCE_STATE_COMMON, uavState, 1u);
                }
            }
            const auto before = cast ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COMMON;
            transition(backing.Get(), before, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            list->SetPipelineState(consumer.Get());
            list->SetComputeRootDescriptorTable(2u, gpuSrv);
            list->SetComputeRoot32BitConstant(0u, pass * 16u, 0u);
            list->Dispatch(1u, 1u, 1u);
            transition(backing.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, before);
        }
        transition(source.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        transition(output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(readback.Get(), 0ull, output.Get(), 0ull, sizeof(expected));
        if (!cast) registry.OnCommandListClosing(list, 1ull);
        CHECK(SUCCEEDED(commands.SubmitAndWait(30000u)));
        CHECK(!HasDebugErrors(iq, "CheckGpuLightingView"));
        float seen[2][4]{};
        CHECK(SUCCEEDED(fx::ReadbackBufferBytes(readback.Get(), 0, seen, sizeof(seen))));
        for (UINT i = 0; i < 2; ++i) {
            if (!std::equal(std::begin(seen[i]), std::end(seen[i]), std::begin(expected[i]))) {
                std::fprintf(stderr, "GPU HDR %s pass %u: RGBA = %g %g %g %g\n", label,
                    i, seen[i][0], seen[i][1], seen[i][2], seen[i][3]);
                CHECK(false);
            }
        }
        if (!cast) registry.OnSourceDestroyed(source.Get());
        std::printf("PASS: GPU HDR %s, slice %u, two UAV writes sampled as expected RGBA%s.\n",
            label, unsigned(slices - 1u), cast ? "" : "; mixed states restored, incomplete/illegal metadata rejected");
    }
}

void CheckExpandedTypelessAndClear(ID3D12Device& device)
{
    struct PromoCase {
        DXGI_FORMAT input;
        DXGI_FORMAT expectedTypeless;
    };
    const PromoCase cases[] = {
        {DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_TYPELESS},
        {DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_TYPELESS},
        {DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32_TYPELESS},
        {DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_TYPELESS},
        {DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R8G8B8A8_TYPELESS},
        {DXGI_FORMAT_R10G10B10A2_UINT, DXGI_FORMAT_R10G10B10A2_TYPELESS},
        {DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_TYPELESS},
        {DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_TYPELESS},
        {DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R16_TYPELESS},
        {DXGI_FORMAT_R32_SINT, DXGI_FORMAT_R32_TYPELESS},
    };
    for (const auto& c : cases) {
        D3D12_RESOURCE_DESC req{
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 32ull, 32u, 1u, 1u, c.input,
            {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        ScarlettSanitizedResourceInfo info{};
        const D3D12_RESOURCE_DESC sanitized = SanitizeScarlettResourceDesc(device, req, &info);
        CHECK(sanitized.Format == c.expectedTypeless);
        CHECK(info.formatPromoted);

        // Cast-compatible clear value must survive SanitizeScarlettClearValue on typeless RT.
        D3D12_CLEAR_VALUE reqClear{};
        reqClear.Format = c.input;
        reqClear.Color[0] = 0.25f;
        D3D12_CLEAR_VALUE outClear{};
        const D3D12_CLEAR_VALUE* accepted = SanitizeScarlettClearValue(sanitized, &reqClear, outClear);
        CHECK(accepted != nullptr && accepted->Format == c.input && accepted->Color[0] == 0.25f);
    }

    // Depth typeless resource accepts matching D32_FLOAT clear and rejects color clear.
    D3D12_RESOURCE_DESC depthNative{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 32ull, 32u, 1u, 1u, DXGI_FORMAT_R32_TYPELESS,
        {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    D3D12_CLEAR_VALUE dsClear{};
    dsClear.Format = DXGI_FORMAT_D32_FLOAT;
    dsClear.DepthStencil.Depth = 0.0f;
    D3D12_CLEAR_VALUE outClear{};
    CHECK(SanitizeScarlettClearValue(depthNative, &dsClear, outClear) != nullptr);
    dsClear.Format = DXGI_FORMAT_R32_FLOAT;
    CHECK(SanitizeScarlettClearValue(depthNative, &dsClear, outClear) == nullptr);

    // Stand-in promoted RT formats (R9G9B9E5 -> R11G11B10_FLOAT / RGBA16F, B4G4R4A4 -> RGBA8)
    // must preserve title clear values with the desktop stand-in format.
    {
        D3D12_RESOURCE_DESC e5Rt{
            D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ull, 32ull, 32u, 1u, 1u, kR11G11B10,
            {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
        D3D12_CLEAR_VALUE e5Clear{};
        e5Clear.Format = kRgb9e5;
        e5Clear.Color[0] = 2.0f;
        e5Clear.Color[1] = 1.5f;
        e5Clear.Color[2] = 1.0f;
        e5Clear.Color[3] = 1.0f;
        const D3D12_CLEAR_VALUE* acceptedR11 = SanitizeScarlettClearValue(e5Rt, &e5Clear, outClear);
        CHECK(acceptedR11 != nullptr && acceptedR11->Format == kR11G11B10 &&
              acceptedR11->Color[0] == 2.0f && acceptedR11->Color[1] == 1.5f && acceptedR11->Color[2] == 1.0f);

        e5Rt.Format = kFloat;
        const D3D12_CLEAR_VALUE* acceptedF16 = SanitizeScarlettClearValue(e5Rt, &e5Clear, outClear);
        CHECK(acceptedF16 != nullptr && acceptedF16->Format == kFloat && acceptedF16->Color[0] == 2.0f);

        e5Rt.Format = kFloatTypeless;
        const D3D12_CLEAR_VALUE* acceptedF16Typeless = SanitizeScarlettClearValue(e5Rt, &e5Clear, outClear);
        CHECK(acceptedF16Typeless != nullptr && acceptedF16Typeless->Format == kFloat);

        D3D12_RESOURCE_DESC rgba8Rt = e5Rt;
        rgba8Rt.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        D3D12_CLEAR_VALUE b4Clear{};
        b4Clear.Format = DXGI_FORMAT_B4G4R4A4_UNORM;
        b4Clear.Color[0] = 0.5f;
        const D3D12_CLEAR_VALUE* acceptedB4 = SanitizeScarlettClearValue(rgba8Rt, &b4Clear, outClear);
        CHECK(acceptedB4 != nullptr && acceptedB4->Format == DXGI_FORMAT_R8G8B8A8_UNORM && acceptedB4->Color[0] == 0.5f);
    }
}

void CheckProxyBackingAndLazyMap(ID3D12Device& device)
{
    // 1. Verify demand-commit touch + Map() does not double-count sLazyBackingBytes.
    const auto tex = MakeTexture(device, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE);
    constexpr UINT64 kBackingBytes = 128ull * 1024ull;
    ComPtr<ID3D12Resource> wrapped;
    CHECK(SUCCEEDED(ScarlettResource::Wrap(
        tex.Get(), 0ull, kBackingBytes, true, IID_PPV_ARGS(wrapped.GetAddressOf()))));
    const UINT64 bytesBefore = ScarlettResource::SnapshotStats().lazyBackingBytes;
    const D3D12_GPU_VIRTUAL_ADDRESS va = wrapped->GetGPUVirtualAddress();
    CHECK(va != 0ull);
    // Touch first page via VEH demand commit (commits 64 KiB).
    *reinterpret_cast<volatile uint32_t*>(static_cast<uintptr_t>(va)) = 0x12345678u;
    const UINT64 bytesAfterTouch = ScarlettResource::SnapshotStats().lazyBackingBytes;
    CHECK(bytesAfterTouch == bytesBefore + 65536ull);
    // Map() commits the remaining 64 KiB without double-counting the first 64 KiB.
    void* mapped = nullptr;
    CHECK(SUCCEEDED(wrapped->Map(0u, nullptr, &mapped)) && mapped != nullptr);
    CHECK(*reinterpret_cast<const uint32_t*>(mapped) == 0x12345678u);
    const UINT64 bytesAfterMap = ScarlettResource::SnapshotStats().lazyBackingBytes;
    CHECK(bytesAfterMap == bytesBefore + kBackingBytes);
    wrapped->Unmap(0u, nullptr);

    // 2. Verify lazy non-default UPLOAD buffer materializes directly on Map() with 0 shadow RAM.
    struct UploadCtx {
        ID3D12Device* dev = nullptr;
    } upCtx{&device};
    ScarlettResourceLazySpec upSpec{};
    upSpec.ctx = &upCtx;
    upSpec.desktopDevice = &device;
    upSpec.nativeDesc = {
        D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, 4096ull, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN,
        {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    upSpec.plannedHeap = {
        D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    upSpec.initialState = D3D12_RESOURCE_STATE_GENERIC_READ;
    upSpec.estBytes = 4096ull;
    upSpec.fn = [](void* raw, ScarlettResource& self, ScarlettResourceMaterialization& result) noexcept -> HRESULT {
        auto* c = static_cast<UploadCtx*>(raw);
        const D3D12_HEAP_PROPERTIES h{
            D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        return c->dev->CreateCommittedResource(
            &h, D3D12_HEAP_FLAG_NONE, &self.PlannedNativeDesc(),
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(result.native.GetAddressOf()));
    };
    ComPtr<ID3D12Resource> lazyUp;
    CHECK(SUCCEEDED(ScarlettResource::CreateLazy(
        upSpec, 0ull, 4096ull, false, IID_PPV_ARGS(lazyUp.GetAddressOf()))));
    const UINT64 allocsBefore = ScarlettResource::SnapshotStats().lazyBackingAllocs;
    void* upPtr = nullptr;
    CHECK(SUCCEEDED(lazyUp->Map(0u, nullptr, &upPtr)) && upPtr != nullptr);
    auto* upProxy = ScarlettResource::TryFromResource(lazyUp.Get());
    CHECK(upProxy && upProxy->IsMaterialized());
    CHECK(ScarlettResource::SnapshotStats().lazyBackingAllocs == allocsBefore);
    lazyUp->Unmap(0u, nullptr);
}

} // namespace

int main()
{
    const HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    CHECK(d3d12);
    const auto getDebug = std::bit_cast<decltype(&D3D12GetDebugInterface)>(
        GetProcAddress(d3d12, "D3D12GetDebugInterface"));
    ComPtr<ID3D12Debug> debug;
    if (getDebug && SUCCEEDED(getDebug(IID_PPV_ARGS(debug.GetAddressOf()))) && debug) {
        debug->EnableDebugLayer();
    }
    const auto createDevice = std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d12, "D3D12CreateDevice"));
    CHECK(createDevice);
    ComPtr<ID3D12Device> device;
    CHECK(SUCCEEDED(createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))));
    ComPtr<ID3D12InfoQueue> iq;
    static_cast<void>(device.As(&iq));
    CheckCast(*device.Get(), kUint, kRgb9e5);
    CheckCast(*device.Get(), DXGI_FORMAT_R32_TYPELESS, kRgb9e5);
    CheckCast(*device.Get(), kRgb9e5, kUint);
    CheckStandIn(*device.Get());
    CheckRelaxedFormatCasting(*device.Get(), iq.Get());
    CheckGpuLightingView(*device.Get(), iq.Get(), d3d12);
    CheckExpandedTypelessAndClear(*device.Get());
    CheckProxyBackingAndLazyMap(*device.Get());
    iq.Reset();
    device.Reset();
    debug.Reset();
    FreeLibrary(d3d12);
    std::puts("PASS: packed HDR SRV backing, RelaxedFormatCasting, typeless promotion, and ScarlettResource proxy invariants.");
}
