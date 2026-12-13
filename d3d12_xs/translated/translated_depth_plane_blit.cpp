#include "translated_depth_plane_blit.h"
#include "translated_runtime_helpers.h"
#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_BLIT_IR) || defined(PC_COMPAT_ENABLE_OWNED_DEPTH_SEED_IR)
#include "compute_shader_compiler.h"
#endif
#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_BLIT_IR)
#include "depth_blit_shader_ir.h"
#endif
#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_SEED_IR)
#include "depth_seed_shader_ir.h"
#endif

#include <algorithm>
#include <mutex>
#include <string_view>
#include <unordered_map>

namespace pc_compat {
namespace {

using Microsoft::WRL::ComPtr;

#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_BLIT_IR)
namespace owned_depth = translated_shader_cache::owned_depth_blit;
namespace owned_sdk = translated_shader_cache::owned_cpp_compute;

std::atomic<std::uint32_t> g_ownedDepthBlitPsoBuilds{0};

bool IsUnavailableDevice(HRESULT hr) noexcept
{
    return hr == E_OUTOFMEMORY || hr == DXGI_ERROR_DEVICE_REMOVED ||
        hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG ||
        hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

// S_FALSE is an optional decline, before any recording. Leave the original
// descriptor untouched so the caller can use exactly its legacy shader pair.
HRESULT TryCreateOwnedFloatD24Blit(ID3D12Device& device,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& legacy, ComPtr<ID3D12PipelineState>& pso) noexcept
{
    D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_0};
    HRESULT hr = device.CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model));
    if (IsUnavailableDevice(hr)) return hr;
    if (hr != S_OK || model.HighestShaderModel < D3D_SHADER_MODEL_6_0) return S_FALSE;

    owned_depth::DepthBlitShaderText text;
    switch (owned_depth::LowerD24FloatDepthBlit(text)) {
    case owned_depth::DepthBlitLowerStatus::Success: break;
    case owned_depth::DepthBlitLowerStatus::OutOfMemory: return E_OUTOFMEMORY;
    default: return S_FALSE;
    }
    owned_sdk::SignedDepthBlitStages stages;
    hr = owned_sdk::CompileDepthBlitStages(text.vertex, text.pixel, stages);
    if (IsUnavailableDevice(hr)) return hr;
    if (hr != S_OK || stages.vertex.empty() || stages.pixel.empty()) return S_FALSE;

    auto desc = legacy;
    desc.VS = {stages.vertex.data(), stages.vertex.size()};
    desc.PS = {stages.pixel.data(), stages.pixel.size()};
    hr = device.CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf()));
    if (hr == S_OK && pso) return S_OK;
    pso.Reset();
    if (hr == E_INVALIDARG || hr == DXGI_ERROR_UNSUPPORTED) return S_FALSE;
    return FAILED(hr) ? hr : E_FAIL;
}
#endif

#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_SEED_IR)
namespace owned_seed = translated_shader_cache::owned_cpp_compute;
std::atomic<std::uint32_t> g_ownedDepthSeedFloat32Dispatches{0};
#endif

constexpr GUID kDepthTwinViewsGuid{
    0xa3433ab7, 0x775c, 0x4e75, {0xbe, 0xab, 0xe2, 0x77, 0x88, 0x93, 0x12, 0xf4}};
constexpr UINT kSeedGroupSize = 8u;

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

constexpr char kD24SeedHlsl[] = R"hlsl(
ByteAddressBuffer g_footprint : register(t0);
RWTexture2DArray<uint> g_seedUint : register(u0);
RWTexture2DArray<unorm float> g_seedUnorm : register(u0);
RWTexture2DArray<float> g_seedFloat : register(u0);

cbuffer SeedConstants : register(b0)
{
    uint g_width;
    uint g_height;
    uint g_pitch;
};

uint LoadD24(uint2 pos)
{
    // D24X8 places the depth in bits 0-23.
    return g_footprint.Load(pos.y * g_pitch + pos.x * 4u) & 0x00ffffffu;
}

uint RoundD24ToU16(uint depth)
{
    // 65535/16777215 = 257/65793. Splitting off the low byte keeps the
    // exact numerator in range and leaves a rounding adjustment of at most one.
    int high = int(depth >> 8u);
    int remainder = int((depth & 255u) * 257u) - high;
    return uint(high + int(remainder >= 32897) - int(remainder <= -32897));
}

[numthreads(8, 8, 1)]
void SeedU16(uint3 id : SV_DispatchThreadID)
{
    if (id.x < g_width && id.y < g_height)
        g_seedUint[id] = RoundD24ToU16(LoadD24(id.xy));
}

[numthreads(8, 8, 1)]
void SeedUnorm16(uint3 id : SV_DispatchThreadID)
{
    if (id.x < g_width && id.y < g_height)
        g_seedUnorm[id] = float(RoundD24ToU16(LoadD24(id.xy))) * (1.0f / 65535.0f);
}

[numthreads(8, 8, 1)]
void SeedFloat16(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= g_width || id.y >= g_height)
        return;
    uint depth = LoadD24(id.xy);
    uint halfBits = depth;
    if (depth >= 2048u)
    {
        // The exact UNORM value is slightly greater than depth/2^24.
        // Round in integer space so ties go up and float double rounding is avoided.
        uint shift = uint(firstbithigh(depth)) - 10u;
        halfBits = (shift << 10u) + ((depth + (1u << (shift - 1u))) >> shift);
    }
    g_seedFloat[id] = f16tof32(halfBits);
}

[numthreads(8, 8, 1)]
void SeedFloat32(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= g_width || id.y >= g_height)
        return;
    uint depth = LoadD24(id.xy);
    // For positive inputs the exact UNORM value is more than half an ULP
    // above the exactly representable depth/2^24, and at most one ULP above it.
    uint scaledBits = asuint(float(depth) * (1.0f / 16777216.0f));
    g_seedFloat[id] = asfloat(scaledBits + uint(depth != 0u));
}
)hlsl";

constexpr char kD24PackHlsl[] = R"hlsl(
Texture2DArray<float> g_srcFloat : register(t0);
Texture2DArray<uint> g_srcU16 : register(t0);
RWByteAddressBuffer g_footprint : register(u0);

cbuffer PackConstants : register(b0)
{
    uint g_width;
    uint g_height;
    uint g_pitch;
};

uint EncodeD24(float depth)
{
    uint bits = asuint(saturate(depth)) & 0x7fffffffu;
    if (bits >= 0x3f800000u)
        return 0x00ffffffu;
    uint exponent = bits >> 23u;
    if (exponent < 102u)
        return 0u;
    uint significand = (bits & 0x007fffffu) | 0x00800000u;
    uint shift = 126u - exponent;
    // Multiplying by 2^24 - 1 subtracts significand / 2^24 before the shift.
    // Keep that half-to-one correction in integer space to avoid double rounding.
    if (shift == 0u)
        return significand - uint(significand != 0x00800000u);
    uint remainder = significand & ((1u << shift) - 1u);
    return (significand >> shift) + uint(remainder > (1u << (shift - 1u)));
}

[numthreads(8, 8, 1)]
void PackFloat(uint3 id : SV_DispatchThreadID)
{
    if (id.x < g_width && id.y < g_height)
        g_footprint.Store(id.y * g_pitch + id.x * 4u, EncodeD24(g_srcFloat.Load(int4(id.xy, 0, 0))));
}

[numthreads(8, 8, 1)]
void PackU16(uint3 id : SV_DispatchThreadID)
{
    if (id.x < g_width && id.y < g_height)
    {
        float depth = float(g_srcU16.Load(int4(id.xy, 0, 0))) * (1.0f / 65535.0f);
        g_footprint.Store(id.y * g_pitch + id.x * 4u, EncodeD24(depth));
    }
}
)hlsl";

HRESULT CompileHlslShader(std::string_view source, const char* entry, const char* target,
                          std::vector<uint8_t>& outBytecode) noexcept
{
    return translated_detail::CompileOrLoadCachedDxbc(
               "depth_plane_blit",
               source.data(),
               source.size(),
               entry,
               target,
               D3DCOMPILE_OPTIMIZATION_LEVEL3,
               nullptr,
               outBytecode)
        ? S_OK
        : E_FAIL;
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

struct DepthTwinFormat {
    DXGI_FORMAT typed;
    DXGI_FORMAT typeless;
    const char* seedEntry;
};

constexpr DepthTwinFormat kDepthTwinFormats[]{
    {DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R16_TYPELESS, "SeedU16"},
    {DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_TYPELESS, "SeedUnorm16"},
    {DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_TYPELESS, "SeedFloat16"},
    {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_TYPELESS, "SeedFloat32"},
};

const DepthTwinFormat* FindDepthTwinFormat(DXGI_FORMAT typed) noexcept
{
    for (const auto& format : kDepthTwinFormats) {
        if (format.typed == typed) {
            return &format;
        }
    }
    return nullptr;
}

bool SupportsTwinView(ID3D12Device& device, DXGI_FORMAT format, bool unorderedAccess) noexcept
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
    support.Format = format;
    if (FAILED(device.CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)))) {
        return false;
    }
    if (unorderedAccess) {
        return (support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) != 0u &&
            (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0u;
    }
    return (support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD) != 0u;
}

struct BarrierBatch {
    D3D12_RESOURCE_BARRIER items[4]{};
    UINT count = 0u;

    void AddTransition(ID3D12Resource& resource, UINT subresource,
                       D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept
    {
        if (before == after || count >= 4u) {
            return;
        }
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {&resource, subresource, before, after};
        items[count++] = barrier;
    }

    void AddUav(ID3D12Resource* resource) noexcept
    {
        if (count >= 4u) {
            return;
        }
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = resource;
        items[count++] = barrier;
    }

    void Flush(ID3D12GraphicsCommandList& list) noexcept
    {
        if (count > 0u) {
            list.ResourceBarrier(count, items);
            count = 0u;
        }
    }
};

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

bool GetD24TransferFootprint(ID3D12Device& device, const D3D12_RESOURCE_DESC& desc, UINT subresource,
                             UINT64 width, UINT height, D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint,
                             UINT64& totalBytes) noexcept
{
    device.GetCopyableFootprints(&desc, subresource, 1u, 0u, &footprint, nullptr, nullptr, &totalBytes);
    return footprint.Offset == 0u && footprint.Footprint.Format == DXGI_FORMAT_R32_TYPELESS &&
        footprint.Footprint.Width == width && footprint.Footprint.Height == height &&
        footprint.Footprint.Depth == 1u && footprint.Footprint.RowPitch >= width * sizeof(UINT) &&
        width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION && height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
        totalBytes > 0u && totalBytes <= UINT_MAX;
}

ComPtr<ID3D12Resource> CreateD24TransferBuffer(
    ID3D12Device& device, UINT64 bytes, D3D12_RESOURCE_FLAGS flags) noexcept
{
    const D3D12_HEAP_PROPERTIES heapProps{
        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, bytes, 1u, 1u, 1u,
        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
    ComPtr<ID3D12Resource> buffer;
    if (FAILED(device.CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(buffer.GetAddressOf())))) {
        return {};
    }
    return buffer;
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

#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_BLIT_IR)
std::uint32_t OwnedDepthBlitIrPsoBuildsForTests() noexcept
{
    return g_ownedDepthBlitPsoBuilds.load(std::memory_order_acquire);
}
#endif

#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_SEED_IR)
std::uint32_t OwnedDepthSeedFloat32DispatchesForTests() noexcept
{
    return g_ownedDepthSeedFloat32Dispatches.load(std::memory_order_relaxed);
}
#endif

ScarlettDepthPlaneBlitPass::ScarlettDepthPlaneBlitPass(ID3D12Device* device) noexcept
    : device_(device)
    , viewStep_(device ? device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) : 0u)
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

void ScarlettDepthPlaneBlitPass::RecordBlitFailureTelemetry() noexcept
{
    GlobalTelemetry().blitFailures.fetch_add(1ull, std::memory_order_relaxed);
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

    const auto& ser = translated_detail::GetSystemD3D12Serialize();
    if (FAILED(ser.status) || !ser.serializeV1) {
        baseInitStatus_ = FAILED(ser.status) ? ser.status : E_FAIL;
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
    HRESULT hr = ser.serializeV1(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, rsBlob.GetAddressOf(), rsErr.GetAddressOf());
    if (SUCCEEDED(hr)) {
        hr = device_->CreateRootSignature(
            0u, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
            IID_PPV_ARGS(rootSig_.ReleaseAndGetAddressOf()));
    }
    if (SUCCEEDED(hr)) {
        hr = CompileHlslShader(kDepthBlitHlsl, "VsFullscreenDepthBlit", "vs_5_1", vsBytecode_);
    }
    if (SUCCEEDED(hr)) {
        hr = CompileHlslShader(kDepthBlitHlsl, "PsDepthBlitFloat", "ps_5_1", psFloatBytecode_);
    }
    if (SUCCEEDED(hr)) {
        hr = CompileHlslShader(kDepthBlitHlsl, "PsDepthBlitU16", "ps_5_1", psU16Bytecode_);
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
        D3D12_FEATURE_DATA_D3D12_OPTIONS6 opts6{};
        vrsSupported_ = SUCCEEDED(device_->CheckFeatureSupport(
                            D3D12_FEATURE_D3D12_OPTIONS6, &opts6, sizeof(opts6))) &&
                        opts6.VariableShadingRateTier != D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED;
    }
    if (FAILED(hr)) {
        rootSig_.Reset();
        vsBytecode_.clear();
        psFloatBytecode_.clear();
        psU16Bytecode_.clear();
        dsvHeap_.Reset();
        // No initialization was published; a later request may recover from OOM.
        if (hr == E_OUTOFMEMORY) {
            baseInitAttempted_ = false;
        }
    }
    baseInitStatus_ = hr;
    return baseInitStatus_;
}

ID3D12PipelineState* ScarlettDepthPlaneBlitPass::GetOrCreatePso(
    DXGI_FORMAT twinUavFormat, DXGI_FORMAT dsvFormat) noexcept
{
    const bool useU16Steps = twinUavFormat == DXGI_FORMAT_R16_UINT;
    auto kind = useU16Steps ? BlitPsoKind::U16 : BlitPsoKind::Float;
#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_BLIT_IR)
    if (twinUavFormat == DXGI_FORMAT_R32_FLOAT && dsvFormat == DXGI_FORMAT_D24_UNORM_S8_UINT)
        kind = BlitPsoKind::OwnedD24Float;
#endif
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : cachedPsos_) {
        if (entry.kind == kind && entry.dsvFormat == dsvFormat) {
            return entry.pso.Get();
        }
    }
    if (!device_ || !rootSig_ || vsBytecode_.empty()) {
        return nullptr;
    }
    const auto& psBytecode = useU16Steps ? psU16Bytecode_ : psFloatBytecode_;
    if (psBytecode.empty()) {
        return nullptr;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = rootSig_.Get();
    desc.VS = {vsBytecode_.data(), vsBytecode_.size()};
    desc.PS = {psBytecode.data(), psBytecode.size()};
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
#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_BLIT_IR)
    // Keep the existing bounds, state and query checks in RecordBlit and its
    // caller. Only the exact D24/float PSO uses the new signed pair.
    HRESULT hr = kind == BlitPsoKind::OwnedD24Float
        ? TryCreateOwnedFloatD24Blit(*device_.Get(), desc, pso) : S_FALSE;
    const bool fromOwnedIr = hr == S_OK;
    if (IsUnavailableDevice(hr)) return nullptr;
    if (hr == S_FALSE) {
        hr = device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf()));
    } else if (!fromOwnedIr) {
        return nullptr; // Do not hide an unexpected native error in the opt-in path.
    }
#else
    const HRESULT hr = device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf()));
#endif
    if (hr == E_OUTOFMEMORY) {
        return nullptr; // Do not keep a negative cache entry for a transient failure.
    }
    try {
        cachedPsos_.push_back(CachedPso{kind, dsvFormat, SUCCEEDED(hr) ? pso : nullptr});
    } catch (...) {
        return nullptr;
    }
#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_BLIT_IR)
    if (fromOwnedIr) g_ownedDepthBlitPsoBuilds.fetch_add(1u, std::memory_order_release);
#endif
    return SUCCEEDED(hr) ? pso.Get() : nullptr;
}

ID3D12PipelineState* ScarlettDepthPlaneBlitPass::GetOrCreateSeedPso(DXGI_FORMAT twinUavFormat) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : seedPsos_) {
        if (entry.format == twinUavFormat) {
            return entry.pso.Get();
        }
    }
    const auto* format = FindDepthTwinFormat(twinUavFormat);
    if (!device_ || !format) {
        return nullptr;
    }
    if (!seedRootSig_) {
        const auto& ser = translated_detail::GetSystemD3D12Serialize();
        if (FAILED(ser.status) || !ser.serializeV1) {
            return nullptr;
        }
        D3D12_DESCRIPTOR_RANGE uavRange{};
        uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uavRange.NumDescriptors = 1u;

        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {1u, &uavRange};
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[2].Constants = {0u, 0u, 3u};

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = 3u;
        rsDesc.pParameters = params;
        ComPtr<ID3DBlob> rsBlob;
        ComPtr<ID3DBlob> rsError;
        if (FAILED(ser.serializeV1(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1,
                                  rsBlob.GetAddressOf(), rsError.GetAddressOf())) ||
            FAILED(device_->CreateRootSignature(
                0u, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                IID_PPV_ARGS(seedRootSig_.GetAddressOf())))) {
            return nullptr;
        }
    }
    std::vector<uint8_t> shader;
#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_SEED_IR)
    if (twinUavFormat == DXGI_FORMAT_R32_FLOAT) {
        // Fail before recording if the owned shader cannot be built. A legacy
        // shader must not satisfy this proof-only route.
        std::string source;
        if (owned_seed::LowerDepthSeedFloat32(source) != owned_seed::DepthSeedIrStatus::Success ||
            owned_seed::CompileDepthSeedFloat32(source, shader) != S_OK || shader.empty()) {
            return nullptr;
        }
    } else
#endif
    if (FAILED(CompileHlslShader(kD24SeedHlsl, format->seedEntry, "cs_5_1", shader)) || shader.empty()) {
        return nullptr;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = seedRootSig_.Get();
    desc.CS = {shader.data(), shader.size()};
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(device_->CreateComputePipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf())))) {
        return nullptr;
    }
    try {
        seedPsos_.push_back({twinUavFormat, pso});
    } catch (...) {
        return nullptr;
    }
    return pso.Get();
}

ID3D12PipelineState* ScarlettDepthPlaneBlitPass::GetOrCreatePackPso(bool useU16Steps) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto& pso = packPsos_[useU16Steps ? 1u : 0u];
    if (pso || !device_) {
        return pso.Get();
    }
    if (!packRootSig_) {
        const auto& ser = translated_detail::GetSystemD3D12Serialize();
        if (FAILED(ser.status) || !ser.serializeV1) {
            return nullptr;
        }
        const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1u, 0u, 0u, 0u};
        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = {1u, &range};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[1].Descriptor = {0u, 0u};
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[2].Constants = {0u, 0u, 3u};
        const D3D12_ROOT_SIGNATURE_DESC desc{3u, params, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> blob;
        if (FAILED(ser.serializeV1(&desc, D3D_ROOT_SIGNATURE_VERSION_1, blob.GetAddressOf(), nullptr)) ||
            FAILED(device_->CreateRootSignature(0u, blob->GetBufferPointer(), blob->GetBufferSize(),
                IID_PPV_ARGS(packRootSig_.GetAddressOf())))) {
            return nullptr;
        }
    }
    const char* const entry = useU16Steps ? "PackU16" : "PackFloat";
    std::vector<uint8_t> shader;
    if (FAILED(CompileHlslShader(kD24PackHlsl, entry, "cs_5_1", shader)) || shader.empty()) {
        return nullptr;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = packRootSig_.Get();
    desc.CS = {shader.data(), shader.size()};
    if (FAILED(device_->CreateComputePipelineState(&desc, IID_PPV_ARGS(pso.GetAddressOf())))) {
        return nullptr;
    }
    return pso.Get();
}

ComPtr<ID3D12DescriptorHeap> ScarlettDepthPlaneBlitPass::GetOrCreateTwinViews(
    ID3D12Resource& twin, DXGI_FORMAT format, UINT mips, UINT slices, bool unorderedAccess) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    // A typeless twin can be used with several typed encodings. Keep separate
    // immutable heaps so an in-flight descriptor always keeps its original type.
    GUID viewsGuid = kDepthTwinViewsGuid;
    viewsGuid.Data1 ^= (static_cast<UINT>(format) << 1u) | (unorderedAccess ? 1u : 0u);
    ComPtr<ID3D12DescriptorHeap> heap;
    ID3D12DescriptorHeap* existing = nullptr;
    UINT bytes = sizeof(existing);
    if (SUCCEEDED(twin.GetPrivateData(viewsGuid, &bytes, &existing))) {
        heap.Attach(existing);
        return heap;
    }
    if (viewStep_ == 0u || !SupportsTwinView(*device_.Get(), format, unorderedAccess)) {
        return nullptr;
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
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = format;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    uav.Texture2DArray.ArraySize = 1u;
    auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
    for (UINT slice = 0u; slice < slices; ++slice) {
        srv.Texture2DArray.FirstArraySlice = slice;
        uav.Texture2DArray.FirstArraySlice = slice;
        for (UINT mip = 0u; mip < mips; ++mip) {
            if (unorderedAccess) {
                uav.Texture2DArray.MipSlice = mip;
                device_->CreateUnorderedAccessView(&twin, nullptr, &uav, cpu);
            } else {
                srv.Texture2DArray.MostDetailedMip = mip;
                device_->CreateShaderResourceView(&twin, &srv, cpu);
            }
            cpu.ptr += viewStep_;
        }
    }
    if (FAILED(twin.SetPrivateDataInterface(viewsGuid, heap.Get()))) {
        return nullptr;
    }
    return heap;
}

bool ScarlettDepthPlaneBlitPass::RecordD24Seed(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource* depthSrc,
    ID3D12Resource* colourTwinDst,
    UINT srcSubresource,
    UINT dstSubresource,
    DXGI_FORMAT twinUavFormat,
    D3D12_RESOURCE_STATES srcCurrentState,
    D3D12_RESOURCE_STATES dstCurrentState,
    std::vector<ComPtr<ID3D12Resource>>* outKeepAlive,
    bool* outClobberedComputeAndHeaps) noexcept
{
    if (!cmdList || !depthSrc || !colourTwinDst || !device_ ||
        !outKeepAlive || !outClobberedComputeAndHeaps) {
        return false;
    }
    if (cmdList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        GlobalTelemetry().blitFailures.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    const auto srcDesc = depthSrc->GetDesc();
    const auto dstDesc = colourTwinDst->GetDesc();
    const auto* format = FindDepthTwinFormat(twinUavFormat);
    if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        srcDesc.SampleDesc.Count != 1u || dstDesc.SampleDesc.Count != 1u ||
        (srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0u ||
        (dstDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0u ||
        (srcDesc.Format != DXGI_FORMAT_R24G8_TYPELESS && srcDesc.Format != DXGI_FORMAT_D24_UNORM_S8_UINT) ||
        !format || (dstDesc.Format != format->typed && dstDesc.Format != format->typeless)) {
        GlobalTelemetry().blitFailures.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    const UINT srcMips = srcDesc.MipLevels ? static_cast<UINT>(srcDesc.MipLevels) : 1u;
    const UINT srcSlices = srcDesc.DepthOrArraySize ? static_cast<UINT>(srcDesc.DepthOrArraySize) : 1u;
    const UINT dstMips = dstDesc.MipLevels ? static_cast<UINT>(dstDesc.MipLevels) : 1u;
    const UINT dstSlices = dstDesc.DepthOrArraySize ? static_cast<UINT>(dstDesc.DepthOrArraySize) : 1u;
    // Plane 0 occupies the first mip-count times array-size subresources.
    if (srcSubresource >= srcMips * srcSlices ||
        dstSubresource >= dstMips * dstSlices) {
        return false;
    }
    const UINT dstMip = dstSubresource % dstMips;
    const UINT64 width = (std::max)(UINT64{1}, dstDesc.Width >> dstMip);
    const UINT height = (std::max)(UINT{1}, dstDesc.Height >> dstMip);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 totalBytes = 0u;
    if (!GetD24TransferFootprint(*device_.Get(), srcDesc, srcSubresource, width, height, footprint, totalBytes)) {
        return false;
    }

    auto* const pso = GetOrCreateSeedPso(twinUavFormat);
    const auto uavHeap = GetOrCreateTwinViews(*colourTwinDst, twinUavFormat, dstMips, dstSlices, true);
    if (!pso || !uavHeap) {
        return false;
    }
    auto staging = CreateD24TransferBuffer(*device_.Get(), totalBytes, D3D12_RESOURCE_FLAG_NONE);
    if (!staging) {
        return false;
    }
    // The twin owns the descriptor heap. Retain all command resources before
    // recording so allocation failure cannot strand a recorded copy or dispatch.
    try {
        outKeepAlive->reserve(outKeepAlive->size() + 3u);
        outKeepAlive->emplace_back(depthSrc);
        outKeepAlive->emplace_back(colourTwinDst);
        outKeepAlive->push_back(staging);
    } catch (...) {
        return false;
    }

    D3D12_TEXTURE_COPY_LOCATION srcLocation{};
    srcLocation.pResource = depthSrc;
    srcLocation.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    srcLocation.SubresourceIndex = srcSubresource;
    D3D12_TEXTURE_COPY_LOCATION bufferLocation{};
    bufferLocation.pResource = staging.Get();
    bufferLocation.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    bufferLocation.PlacedFootprint = footprint;

    BarrierBatch batch{};
    batch.AddTransition(*depthSrc, srcSubresource, srcCurrentState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    batch.AddTransition(*staging.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    batch.Flush(*cmdList);
    cmdList->CopyTextureRegion(&bufferLocation, 0u, 0u, 0u, &srcLocation, nullptr);

    constexpr auto uavState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    batch.AddTransition(*depthSrc, srcSubresource, D3D12_RESOURCE_STATE_COPY_SOURCE, srcCurrentState);
    batch.AddTransition(*staging.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (dstCurrentState == uavState) {
        batch.AddUav(colourTwinDst);
    } else {
        batch.AddTransition(*colourTwinDst, dstSubresource, dstCurrentState, uavState);
    }
    batch.Flush(*cmdList);
    ID3D12DescriptorHeap* heaps[]{uavHeap.Get()};
    auto uavGpu = uavHeap->GetGPUDescriptorHandleForHeapStart();
    uavGpu.ptr += static_cast<UINT64>(dstSubresource) * viewStep_;
    const UINT constants[]{static_cast<UINT>(width), height, footprint.Footprint.RowPitch};
    cmdList->SetDescriptorHeaps(1u, heaps);
    cmdList->SetPipelineState(pso);
    cmdList->SetComputeRootSignature(seedRootSig_.Get());
    cmdList->SetComputeRootShaderResourceView(0u, staging->GetGPUVirtualAddress());
    cmdList->SetComputeRootDescriptorTable(1u, uavGpu);
    cmdList->SetComputeRoot32BitConstants(2u, 3u, constants, 0u);
    cmdList->Dispatch((constants[0] + kSeedGroupSize - 1u) / kSeedGroupSize,
                      (height + kSeedGroupSize - 1u) / kSeedGroupSize, 1u);
#if defined(PC_COMPAT_ENABLE_OWNED_DEPTH_SEED_IR)
    if (twinUavFormat == DXGI_FORMAT_R32_FLOAT) {
        g_ownedDepthSeedFloat32Dispatches.fetch_add(1u, std::memory_order_relaxed);
    }
#endif
    if (dstCurrentState == uavState) {
        batch.AddUav(colourTwinDst);
    } else {
        batch.AddTransition(*colourTwinDst, dstSubresource, uavState, dstCurrentState);
    }
    batch.Flush(*cmdList);
    *outClobberedComputeAndHeaps = true;
    return true;
}

bool ScarlettDepthPlaneBlitPass::RecordD24Copy(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource* depthDst,
    ID3D12Resource* colourTwinSrc,
    UINT dstSubresource,
    UINT srcSubresource,
    DXGI_FORMAT twinUavFormat,
    D3D12_RESOURCE_STATES dstCurrentState,
    D3D12_RESOURCE_STATES srcCurrentState,
    std::vector<ComPtr<ID3D12Resource>>* outKeepAlive) noexcept
{
    const auto fail = []() noexcept {
        RecordBlitFailureTelemetry();
        return false;
    };
    if (!cmdList || !depthDst || !colourTwinSrc || !device_ || !outKeepAlive ||
        cmdList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return fail();
    }
    const auto srcDesc = colourTwinSrc->GetDesc();
    const auto dstDesc = depthDst->GetDesc();
    const auto* format = FindDepthTwinFormat(twinUavFormat);
    if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        srcDesc.SampleDesc.Count != 1u || dstDesc.SampleDesc.Count != 1u ||
        (dstDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0u ||
        (dstDesc.Format != DXGI_FORMAT_R24G8_TYPELESS && dstDesc.Format != DXGI_FORMAT_D24_UNORM_S8_UINT) ||
        !format || (srcDesc.Format != format->typed && srcDesc.Format != format->typeless)) {
        return fail();
    }

    const UINT srcMips = (std::max)(1u, static_cast<UINT>(srcDesc.MipLevels));
    const UINT srcSlices = (std::max)(1u, static_cast<UINT>(srcDesc.DepthOrArraySize));
    const UINT dstMips = (std::max)(1u, static_cast<UINT>(dstDesc.MipLevels));
    const UINT dstSlices = (std::max)(1u, static_cast<UINT>(dstDesc.DepthOrArraySize));
    if (srcSubresource >= srcMips * srcSlices || dstSubresource >= dstMips * dstSlices) {
        return fail();
    }
    const UINT srcMip = srcSubresource % srcMips;
    const UINT64 width = (std::max)(UINT64{1}, srcDesc.Width >> srcMip);
    const UINT height = (std::max)(1u, srcDesc.Height >> srcMip);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 totalBytes = 0u;
    if (!GetD24TransferFootprint(*device_.Get(), dstDesc, dstSubresource, width, height, footprint, totalBytes)) {
        return fail();
    }

    auto* const pso = GetOrCreatePackPso(twinUavFormat == DXGI_FORMAT_R16_UINT);
    const auto heap = GetOrCreateTwinViews(*colourTwinSrc, twinUavFormat, srcMips, srcSlices, false);
    if (!pso || !heap) {
        return fail();
    }
    auto staging = CreateD24TransferBuffer(*device_.Get(), totalBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (!staging) {
        return fail();
    }
    // The source owns its SRV heap. Keep all three resources alive through the copy.
    try {
        outKeepAlive->reserve(outKeepAlive->size() + 3u);
        outKeepAlive->emplace_back(colourTwinSrc);
        outKeepAlive->emplace_back(depthDst);
        outKeepAlive->push_back(staging);
    } catch (...) {
        return fail();
    }

    BarrierBatch batch{};
    batch.AddTransition(*colourTwinSrc, srcSubresource, srcCurrentState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    batch.AddTransition(*staging.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    batch.Flush(*cmdList);
    ID3D12DescriptorHeap* heaps[]{heap.Get()};
    auto srvGpu = heap->GetGPUDescriptorHandleForHeapStart();
    srvGpu.ptr += static_cast<UINT64>(srcSubresource) * viewStep_;
    const UINT constants[]{static_cast<UINT>(width), height, footprint.Footprint.RowPitch};
    cmdList->SetDescriptorHeaps(1u, heaps);
    cmdList->SetPipelineState(pso);
    cmdList->SetComputeRootSignature(packRootSig_.Get());
    cmdList->SetComputeRootDescriptorTable(0u, srvGpu);
    cmdList->SetComputeRootUnorderedAccessView(1u, staging->GetGPUVirtualAddress());
    cmdList->SetComputeRoot32BitConstants(2u, 3u, constants, 0u);
    cmdList->Dispatch((constants[0] + kSeedGroupSize - 1u) / kSeedGroupSize,
        (height + kSeedGroupSize - 1u) / kSeedGroupSize, 1u);

    batch.AddTransition(*colourTwinSrc, srcSubresource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, srcCurrentState);
    batch.AddTransition(*staging.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    batch.AddTransition(*depthDst, dstSubresource, dstCurrentState, D3D12_RESOURCE_STATE_COPY_DEST);
    batch.Flush(*cmdList);
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = staging.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = depthDst;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = dstSubresource;
    // A depth copy requires the entire subresource with no source box or destination offset.
    cmdList->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
    batch.AddTransition(*depthDst, dstSubresource, D3D12_RESOURCE_STATE_COPY_DEST, dstCurrentState);
    batch.AddTransition(*staging.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    batch.Flush(*cmdList);
    RecordSinglePlaneCopyTelemetry();
    return true;
}

bool ScarlettDepthPlaneBlitPass::RecordBlit(
    ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource* depthDst,
    ID3D12Resource* colourTwinSrc,
    UINT dstSubresource,
    UINT srcSubresource,
    DXGI_FORMAT twinUavFormat,
    D3D12_RESOURCE_STATES dstCurrentState,
    D3D12_RESOURCE_STATES srcCurrentState,
    std::vector<ComPtr<ID3D12Resource>>* outKeepAlive,
    D3D12_RESOURCE_STATES dstStencilCurrentState) noexcept
{
    if (!cmdList || !depthDst || !colourTwinSrc || !device_ || !outKeepAlive) {
        return false;
    }
    if (cmdList->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        GlobalTelemetry().blitFailures.fetch_add(1ull, std::memory_order_relaxed);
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
    const auto* format = FindDepthTwinFormat(twinUavFormat);
    if (dsvFormat == DXGI_FORMAT_UNKNOWN || !format ||
        (srcDesc.Format != format->typed && srcDesc.Format != format->typeless)) {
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
    ID3D12PipelineState* const pso = GetOrCreatePso(twinUavFormat, dsvFormat);
    const auto srvHeap = GetOrCreateTwinViews(*colourTwinSrc, twinUavFormat, srcMips, srcArray, false);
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
    srvGpu.ptr += static_cast<UINT64>(srcSubresource) * viewStep_;

    const bool hasStencil = (dstPlanes == 2u);
    const UINT dstStencilSubresource = dstSubresource + dstMips * dstArray;
    const D3D12_RESOURCE_STATES effectiveStencilState =
        (dstStencilCurrentState == kInheritDepthPlaneState) ? dstCurrentState : dstStencilCurrentState;

    D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
    dsvDesc.Format = dsvFormat;
    dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
    dsvDesc.Flags = hasStencil ? D3D12_DSV_FLAG_READ_ONLY_STENCIL : D3D12_DSV_FLAG_NONE;
    dsvDesc.Texture2DArray.MipSlice = dstMip;
    dsvDesc.Texture2DArray.FirstArraySlice = dstSlice;
    dsvDesc.Texture2DArray.ArraySize = 1u;

    BarrierBatch batch{};
    batch.AddTransition(*colourTwinSrc, srcSubresource, srcCurrentState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    batch.AddTransition(*depthDst, dstSubresource, dstCurrentState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    if (hasStencil) {
        batch.AddTransition(*depthDst, dstStencilSubresource, effectiveStencilState, D3D12_RESOURCE_STATE_DEPTH_READ);
    }
    batch.Flush(*cmdList);

    if (vrsSupported_) {
        // Reset dynamic VRS to 1x1 so coarse shading rates cannot corrupt per-pixel SV_Depth writes.
        ComPtr<ID3D12GraphicsCommandList5> list5;
        if (SUCCEEDED(cmdList->QueryInterface(IID_PPV_ARGS(list5.GetAddressOf()))) && list5) {
            list5->RSSetShadingRate(D3D12_SHADING_RATE_1X1, nullptr);
        }
    }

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

    batch.AddTransition(*colourTwinSrc, srcSubresource, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, srcCurrentState);
    batch.AddTransition(*depthDst, dstSubresource, D3D12_RESOURCE_STATE_DEPTH_WRITE, dstCurrentState);
    if (hasStencil) {
        batch.AddTransition(*depthDst, dstStencilSubresource, D3D12_RESOURCE_STATE_DEPTH_READ, effectiveStencilState);
    }
    batch.Flush(*cmdList);

    GlobalTelemetry().depthBlits.fetch_add(1ull, std::memory_order_relaxed);
    return true;
}

} // namespace pc_compat
