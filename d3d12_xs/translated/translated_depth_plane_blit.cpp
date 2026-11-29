#include "translated_depth_plane_blit.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <bit>
#include <mutex>
#include <unordered_map>

namespace pc_compat {
namespace {

using Microsoft::WRL::ComPtr;

constexpr GUID kDepthTwinViewsGuid{
    0xa3433ab7, 0x775c, 0x4e75, {0xbe, 0xab, 0xe2, 0x77, 0x88, 0x93, 0x12, 0xf4}};

struct DepthBlitTelemetry {
    std::atomic<uint64_t> depthBlits{0ull};
    std::atomic<uint64_t> singlePlaneCopies{0ull};
    std::atomic<uint64_t> stencilCopies{0ull};
    std::atomic<uint64_t> blitFailures{0ull};
};

DepthBlitTelemetry& GlobalTelemetry() noexcept
{
    static auto* s_tel = new DepthBlitTelemetry();
    return *s_tel;
}

using D3DCompileFn = HRESULT(WINAPI*)(
    LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
    LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

using D3D12SerializeRootSignatureFn = HRESULT(WINAPI*)(
    const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION,
    ID3DBlob**, ID3DBlob**);

D3DCompileFn ResolveD3DCompile() noexcept
{
    static D3DCompileFn s_fn = []() noexcept -> D3DCompileFn {
        const HMODULE mod = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod) {
            return nullptr;
        }
        return std::bit_cast<D3DCompileFn>(GetProcAddress(mod, "D3DCompile"));
    }();
    return s_fn;
}

D3D12SerializeRootSignatureFn ResolveSerializeRootSignature() noexcept
{
    static D3D12SerializeRootSignatureFn s_fn = []() noexcept -> D3D12SerializeRootSignatureFn {
        const HMODULE mod = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod) {
            return nullptr;
        }
        return std::bit_cast<D3D12SerializeRootSignatureFn>(
            GetProcAddress(mod, "D3D12SerializeRootSignature"));
    }();
    return s_fn;
}

constexpr char kDepthBlitHlsl[] = R"hlsl(
Texture2DArray<float> g_srcFloat : register(t0);
Texture2DArray<uint>  g_srcU16   : register(t0);

float4 VsFullscreenDepthBlit(uint id : SV_VertexID) : SV_Position
{
    float x = (id == 1u) ? 3.0f : -1.0f;
    float y = (id == 2u) ? 3.0f : -1.0f;
    return float4(x, y, 0.0f, 1.0f);
}

float PsDepthBlitFloat(float4 pos : SV_Position) : SV_Depth
{
    return g_srcFloat.Load(int4(int2(pos.xy), 0, 0));
}

float PsDepthBlitU16(float4 pos : SV_Position) : SV_Depth
{
    uint step = g_srcU16.Load(int4(int2(pos.xy), 0, 0));
    return float(step) * (1.0f / 65535.0f);
}
)hlsl";

HRESULT CompileHlslShader(const char* entry, const char* target, ComPtr<ID3DBlob>& outBlob) noexcept
{
    const D3DCompileFn compileFn = ResolveD3DCompile();
    if (!compileFn) {
        return E_FAIL;
    }
    ComPtr<ID3DBlob> errors;
    return compileFn(
        kDepthBlitHlsl,
        sizeof(kDepthBlitHlsl) - 1u,
        "translated_depth_plane_blit.hlsl",
        nullptr,
        nullptr,
        entry,
        target,
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0u,
        outBlob.ReleaseAndGetAddressOf(),
        errors.GetAddressOf());
}

DXGI_FORMAT ResolveDsvFormatForDepthBlit(DXGI_FORMAT resFormat) noexcept
{
    switch (resFormat) {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return DXGI_FORMAT_D24_UNORM_S8_UINT;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_D32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_D16_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

bool ResolveTwinSrvFormat(DXGI_FORMAT twinFormat, DXGI_FORMAT& outSrvFormat, bool& outUseU16Steps) noexcept
{
    switch (twinFormat) {
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_UINT:
        outSrvFormat = DXGI_FORMAT_R16_UINT;
        outUseU16Steps = true;
        return true;
    case DXGI_FORMAT_R16_UNORM:
        outSrvFormat = DXGI_FORMAT_R16_UNORM;
        outUseU16Steps = false;
        return true;
    case DXGI_FORMAT_R16_FLOAT:
        outSrvFormat = DXGI_FORMAT_R16_FLOAT;
        outUseU16Steps = false;
        return true;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
        outSrvFormat = DXGI_FORMAT_R32_FLOAT;
        outUseU16Steps = false;
        return true;
    default:
        outSrvFormat = DXGI_FORMAT_UNKNOWN;
        outUseU16Steps = false;
        return false;
    }
}

bool HasStencilPlane(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return true;
    default:
        return false;
    }
}

std::mutex& DeviceCacheMutex() noexcept
{
    static auto* s_mtx = new std::mutex();
    return *s_mtx;
}

std::unordered_map<ID3D12Device*, std::shared_ptr<ScarlettDepthPlaneBlitPass>>& DeviceCache() noexcept
{
    static auto* s_map = new std::unordered_map<ID3D12Device*, std::shared_ptr<ScarlettDepthPlaneBlitPass>>();
    return *s_map;
}

} // namespace

ScarlettDepthPlaneBlitPass::ScarlettDepthPlaneBlitPass(ID3D12Device* device) noexcept
    : device_(device)
{
}

std::shared_ptr<ScarlettDepthPlaneBlitPass> ScarlettDepthPlaneBlitPass::AcquireForDevice(
    ID3D12Device* device) noexcept
{
    if (!device) {
        return nullptr;
    }
    try {
        std::lock_guard<std::mutex> lock(DeviceCacheMutex());
        auto& cache = DeviceCache();
        const auto it = cache.find(device);
        if (it != cache.end() && it->second) {
            return it->second;
        }
        auto created = std::make_shared<ScarlettDepthPlaneBlitPass>(device);
        cache[device] = created;
        return created;
    } catch (...) {
        return nullptr;
    }
}

void ScarlettDepthPlaneBlitPass::ReleaseForDevice(ID3D12Device* device) noexcept
{
    if (!device) {
        return;
    }
    std::shared_ptr<ScarlettDepthPlaneBlitPass> released;
    {
        std::lock_guard<std::mutex> lock(DeviceCacheMutex());
        auto& cache = DeviceCache();
        const auto it = cache.find(device);
        if (it != cache.end()) {
            released = std::move(it->second);
            cache.erase(it);
        }
    }
    released.reset();
}

ScarlettDepthPlaneBlitPass::TelemetrySnapshot ScarlettDepthPlaneBlitPass::SnapshotGlobalTelemetry() noexcept
{
    const auto& tel = GlobalTelemetry();
    TelemetrySnapshot snap{};
    snap.depthBlits = tel.depthBlits.load(std::memory_order_relaxed);
    snap.singlePlaneCopies = tel.singlePlaneCopies.load(std::memory_order_relaxed);
    snap.stencilCopies = tel.stencilCopies.load(std::memory_order_relaxed);
    snap.blitFailures = tel.blitFailures.load(std::memory_order_relaxed);
    return snap;
}

void ScarlettDepthPlaneBlitPass::RecordSinglePlaneCopyTelemetry() noexcept
{
    GlobalTelemetry().singlePlaneCopies.fetch_add(1ull, std::memory_order_relaxed);
}

void ScarlettDepthPlaneBlitPass::RecordStencilCopyTelemetry() noexcept
{
    GlobalTelemetry().stencilCopies.fetch_add(1ull, std::memory_order_relaxed);
}

HRESULT ScarlettDepthPlaneBlitPass::EnsureBaseInitialized() noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (baseInitAttempted_) {
        return baseInitStatus_;
    }
    baseInitAttempted_ = true;
    if (!device_) {
        baseInitStatus_ = E_INVALIDARG;
        return baseInitStatus_;
    }

    const D3D12SerializeRootSignatureFn serializeFn = ResolveSerializeRootSignature();
    if (!serializeFn) {
        baseInitStatus_ = E_FAIL;
        return baseInitStatus_;
    }

    D3D12_DESCRIPTOR_RANGE srvRange{};
    srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors = 1u;
    srvRange.BaseShaderRegister = 0u;
    srvRange.RegisterSpace = 0u;
    srvRange.OffsetInDescriptorsFromTableStart = 0u;

    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable.NumDescriptorRanges = 1u;
    param.DescriptorTable.pDescriptorRanges = &srvRange;
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 1u;
    rsDesc.pParameters = &param;
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3DBlob> rsBlob;
    ComPtr<ID3DBlob> rsErr;
    HRESULT hr = serializeFn(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, rsBlob.GetAddressOf(), rsErr.GetAddressOf());
    if (SUCCEEDED(hr)) {
        hr = device_->CreateRootSignature(
            0u, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
            IID_PPV_ARGS(rootSig_.ReleaseAndGetAddressOf()));
    }
    if (SUCCEEDED(hr)) {
        hr = CompileHlslShader("VsFullscreenDepthBlit", "vs_5_1", vsBlob_);
    }
    if (SUCCEEDED(hr)) {
        hr = CompileHlslShader("PsDepthBlitFloat", "ps_5_1", psFloatBlob_);
    }
    if (SUCCEEDED(hr)) {
        hr = CompileHlslShader("PsDepthBlitU16", "ps_5_1", psU16Blob_);
    }
    if (SUCCEEDED(hr)) {
        D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{};
        dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        dsvHeapDesc.NumDescriptors = 1u;
        dsvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        hr = device_->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(dsvHeap_.ReleaseAndGetAddressOf()));
    }
    if (SUCCEEDED(hr)) {
        dsvCpuBase_ = dsvHeap_->GetCPUDescriptorHandleForHeapStart();
        srvStep_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (srvStep_ == 0u) {
            hr = E_FAIL;
        }
    }
    if (FAILED(hr)) {
        rootSig_.Reset();
        vsBlob_.Reset();
        psFloatBlob_.Reset();
        psU16Blob_.Reset();
        dsvHeap_.Reset();
    }
    baseInitStatus_ = hr;
    return baseInitStatus_;
}

ID3D12PipelineState* ScarlettDepthPlaneBlitPass::GetOrCreatePso(
    bool useU16Steps, DXGI_FORMAT dsvFormat) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : cachedPsos_) {
        if (entry.useU16Steps == useU16Steps && entry.dsvFormat == dsvFormat) {
            return entry.pso.Get();
        }
    }
    if (!device_ || !rootSig_ || !vsBlob_) {
        return nullptr;
    }
    ID3DBlob* const psBlob = useU16Steps ? psU16Blob_.Get() : psFloatBlob_.Get();
    if (!psBlob) {
        return nullptr;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = rootSig_.Get();
    desc.VS = {vsBlob_->GetBufferPointer(), vsBlob_->GetBufferSize()};
    desc.PS = {psBlob->GetBufferPointer(), psBlob->GetBufferSize()};
    desc.BlendState.AlphaToCoverageEnable = FALSE;
    desc.BlendState.IndependentBlendEnable = FALSE;
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.DepthStencilState.DepthEnable = TRUE;
    desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    desc.DepthStencilState.StencilEnable = FALSE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 0u;
    desc.DSVFormat = dsvFormat;
    desc.SampleDesc = {1u, 0u};

    ComPtr<ID3D12PipelineState> pso;
    const HRESULT hr = device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf()));
    try {
        cachedPsos_.push_back(CachedPso{useU16Steps, dsvFormat, SUCCEEDED(hr) ? pso : nullptr});
    } catch (...) {
        return nullptr;
    }
    return SUCCEEDED(hr) ? pso.Get() : nullptr;
}

ComPtr<ID3D12DescriptorHeap> ScarlettDepthPlaneBlitPass::GetOrCreateTwinViews(
    ID3D12Resource& twin, DXGI_FORMAT format, UINT mips, UINT slices) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    ComPtr<ID3D12DescriptorHeap> heap;
    ID3D12DescriptorHeap* existing = nullptr;
    UINT bytes = sizeof(existing);
    if (SUCCEEDED(twin.GetPrivateData(kDepthTwinViewsGuid, &bytes, &existing))) {
        heap.Attach(existing);
        return heap;
    }

    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, mips * slices,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    if (FAILED(device_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(heap.GetAddressOf())))) {
        return nullptr;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = format;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2DArray.MipLevels = 1u;
    srv.Texture2DArray.ArraySize = 1u;
    auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
    for (UINT slice = 0u; slice < slices; ++slice) {
        srv.Texture2DArray.FirstArraySlice = slice;
        for (UINT mip = 0u; mip < mips; ++mip) {
            srv.Texture2DArray.MostDetailedMip = mip;
            device_->CreateShaderResourceView(&twin, &srv, cpu);
            cpu.ptr += srvStep_;
        }
    }
    // The twin retains its immutable SRV heap through submission completion.
    if (FAILED(twin.SetPrivateDataInterface(kDepthTwinViewsGuid, heap.Get()))) {
        return nullptr;
    }
    return heap;
}

bool ScarlettDepthPlaneBlitPass::RecordBlit(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource* depthDst,
    ID3D12Resource* colourTwinSrc,
    UINT dstSubresource,
    UINT srcSubresource,
    D3D12_RESOURCE_STATES dstCurrentState,
    D3D12_RESOURCE_STATES srcCurrentState,
    std::vector<ComPtr<ID3D12Resource>>* outKeepAlive) noexcept
{
    if (!cmdList || !depthDst || !colourTwinSrc || !device_ || !outKeepAlive) {
        return false;
    }
    if (cmdList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return false;
    }

    const D3D12_RESOURCE_DESC dstDesc = depthDst->GetDesc();
    const D3D12_RESOURCE_DESC srcDesc = colourTwinSrc->GetDesc();
    if (dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        dstDesc.SampleDesc.Count > 1u || srcDesc.SampleDesc.Count > 1u) {
        return false;
    }

    const DXGI_FORMAT dsvFormat = ResolveDsvFormatForDepthBlit(dstDesc.Format);
    DXGI_FORMAT srvFormat = DXGI_FORMAT_UNKNOWN;
    bool useU16Steps = false;
    if (dsvFormat == DXGI_FORMAT_UNKNOWN ||
        !ResolveTwinSrvFormat(srcDesc.Format, srvFormat, useU16Steps)) {
        GlobalTelemetry().blitFailures.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    const UINT dstMips = dstDesc.MipLevels ? static_cast<UINT>(dstDesc.MipLevels) : 1u;
    const UINT dstArray = dstDesc.DepthOrArraySize ? static_cast<UINT>(dstDesc.DepthOrArraySize) : 1u;
    const UINT dstPlanes = HasStencilPlane(dstDesc.Format) ? 2u : 1u;
    if (dstSubresource >= dstMips * dstArray * dstPlanes) {
        return false;
    }
    const UINT dstPlane = dstSubresource / (dstMips * dstArray);
    if (dstPlane != 0u) {
        return false;
    }
    const UINT dstMip = dstSubresource % dstMips;
    const UINT dstSlice = (dstSubresource / dstMips) % dstArray;

    const UINT srcMips = srcDesc.MipLevels ? static_cast<UINT>(srcDesc.MipLevels) : 1u;
    const UINT srcArray = srcDesc.DepthOrArraySize ? static_cast<UINT>(srcDesc.DepthOrArraySize) : 1u;
    if (srcSubresource >= srcMips * srcArray) {
        return false;
    }
    const UINT srcMip = srcSubresource % srcMips;
    const UINT64 mipW64 = (std::max)(UINT64{1u}, dstDesc.Width >> dstMip);
    const UINT mipH = (std::max)(UINT{1u}, dstDesc.Height >> dstMip);
    const UINT64 srcW64 = (std::max)(UINT64{1u}, srcDesc.Width >> srcMip);
    const UINT srcH = (std::max)(UINT{1u}, srcDesc.Height >> srcMip);
    if (mipW64 != srcW64 || mipH != srcH || mipW64 > 16384ull || mipH > 16384u) {
        return false;
    }

    if (FAILED(EnsureBaseInitialized())) {
        GlobalTelemetry().blitFailures.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    ID3D12PipelineState* const pso = GetOrCreatePso(useU16Steps, dsvFormat);
    const auto srvHeap = GetOrCreateTwinViews(*colourTwinSrc, srvFormat, srcMips, srcArray);
    if (!pso || !rootSig_ || !srvHeap || !dsvHeap_) {
        GlobalTelemetry().blitFailures.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    try {
        outKeepAlive->reserve(outKeepAlive->size() + 2u);
        outKeepAlive->emplace_back(colourTwinSrc);
        outKeepAlive->emplace_back(depthDst);
    } catch (...) {
        return false;
    }
    auto srvGpu = srvHeap->GetGPUDescriptorHandleForHeapStart();
    srvGpu.ptr += static_cast<UINT64>(srcSubresource) * srvStep_;

    D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
    dsvDesc.Format = dsvFormat;
    dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
    dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
    dsvDesc.Texture2DArray.MipSlice = dstMip;
    dsvDesc.Texture2DArray.FirstArraySlice = dstSlice;
    dsvDesc.Texture2DArray.ArraySize = 1u;

    auto emitTransition = [cmdList](ID3D12Resource* res, UINT subres,
                                    D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept {
        if (before == after) {
            return;
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.Subresource = subres;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
        cmdList->ResourceBarrier(1u, &b);
    };

    emitTransition(colourTwinSrc, srcSubresource, srcCurrentState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    emitTransition(depthDst, dstSubresource, dstCurrentState, D3D12_RESOURCE_STATE_DEPTH_WRITE);

    ID3D12DescriptorHeap* heaps[1]{srvHeap.Get()};
    cmdList->SetDescriptorHeaps(1u, heaps);
    cmdList->SetGraphicsRootSignature(rootSig_.Get());
    cmdList->SetPipelineState(pso);
    cmdList->SetGraphicsRootDescriptorTable(0u, srvGpu);
    {
        // OMSetRenderTargets snapshots this CPU descriptor while recording.
        std::lock_guard<std::mutex> lock(mutex_);
        device_->CreateDepthStencilView(depthDst, &dsvDesc, dsvCpuBase_);
        cmdList->OMSetRenderTargets(0u, nullptr, FALSE, &dsvCpuBase_);
    }

    D3D12_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(mipW64);
    vp.Height = static_cast<float>(mipH);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    cmdList->RSSetViewports(1u, &vp);

    D3D12_RECT sc{};
    sc.left = 0;
    sc.top = 0;
    sc.right = static_cast<LONG>(mipW64);
    sc.bottom = static_cast<LONG>(mipH);
    cmdList->RSSetScissorRects(1u, &sc);

    cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmdList->DrawInstanced(3u, 1u, 0u, 0u);

    emitTransition(colourTwinSrc, srcSubresource, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, srcCurrentState);
    emitTransition(depthDst, dstSubresource, D3D12_RESOURCE_STATE_DEPTH_WRITE, dstCurrentState);

    GlobalTelemetry().depthBlits.fetch_add(1ull, std::memory_order_relaxed);
    return true;
}

} // namespace pc_compat
