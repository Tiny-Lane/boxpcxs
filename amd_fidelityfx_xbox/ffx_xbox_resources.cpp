#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <utility>

#include "ffx_xbox_resources.h"
#include "ffx_xbox_telemetry.h"

namespace pc_compat::ffx_xbox {

using Microsoft::WRL::ComPtr;

DXGI_FORMAT SanitizeScarlettDxgiFormat(DXGI_FORMAT fmt) noexcept
{
    switch (static_cast<uint32_t>(fmt)) {
    case kScarlettDxgiFormatR10G10B10_7E3_A2_FLOAT:
    case kScarlettDxgiFormatR10G10B10_6E4_A2_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case kScarlettDxgiFormatD16_UNORM_S8_UINT:
        return DXGI_FORMAT_D24_UNORM_S8_UINT;
    case kScarlettDxgiFormatR16_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case kScarlettDxgiFormatX16_TYPELESS_G8_UINT:
        return DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    default:
        return fmt;
    }
}

DXGI_FORMAT ResolveUavCompatibleFormat(DXGI_FORMAT fmt) noexcept
{
    fmt = SanitizeScarlettDxgiFormat(fmt);
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
        return DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R8_TYPELESS:
        return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_R8G8_TYPELESS:
        return DXGI_FORMAT_R8G8_UNORM;
    default:
        return fmt;
    }
}

DXGI_FORMAT ResolveSrvCompatibleFormat(DXGI_FORMAT fmt) noexcept
{
    fmt = SanitizeScarlettDxgiFormat(fmt);
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8_TYPELESS:
        return DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R8_TYPELESS:
        return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    default:
        return fmt;
    }
}

static bool IsCompatibleTypedFfxFormatForTypeless(
    DXGI_FORMAT typelessFmt,
    uint32_t ffxFmt,
    bool allowSrgb) noexcept
{
    switch (typelessFmt) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R32G32B32A32_FLOAT ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R32G32B32A32_UINT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R8G8B8A8_SNORM ||
               (allowSrgb && ffxFmt == FFX_API_SURFACE_FORMAT_R8G8B8A8_SRGB);
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM ||
               (allowSrgb && ffxFmt == FFX_API_SURFACE_FORMAT_B8G8R8A8_SRGB);
    case DXGI_FORMAT_R16G16_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R16G16_FLOAT ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R16G16_UINT ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R16G16_SINT;
    case DXGI_FORMAT_R32_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R32_FLOAT ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R32_UINT;
    case DXGI_FORMAT_R8G8_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R8G8_UNORM ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R8G8_UINT;
    case DXGI_FORMAT_R16_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R16_FLOAT ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R16_UNORM ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R16_SNORM ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R16_UINT;
    case DXGI_FORMAT_R8_TYPELESS:
        return ffxFmt == FFX_API_SURFACE_FORMAT_R8_UNORM ||
               ffxFmt == FFX_API_SURFACE_FORMAT_R8_UINT;
    default:
        return false;
    }
}

bool IsSrgbFormat(DXGI_FORMAT fmt) noexcept
{
    return fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}

D3D12_RESOURCE_STATES FfxStateToD3D12State(uint32_t ffxState) noexcept
{
    if (ffxState == 0u || ffxState == FFX_API_RESOURCE_STATE_COMMON) {
        return D3D12_RESOURCE_STATE_COMMON;
    }
    if (ffxState == FFX_API_RESOURCE_STATE_GENERIC_READ) {
        return D3D12_RESOURCE_STATE_GENERIC_READ;
    }
    D3D12_RESOURCE_STATES out = D3D12_RESOURCE_STATE_COMMON;
    if (ffxState & FFX_API_RESOURCE_STATE_UNORDERED_ACCESS) {
        out |= D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    if (ffxState & FFX_API_RESOURCE_STATE_COMPUTE_READ) {
        out |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }
    if (ffxState & FFX_API_RESOURCE_STATE_PIXEL_READ) {
        out |= D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }
    if (ffxState & FFX_API_RESOURCE_STATE_COPY_SRC) {
        out |= D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    if (ffxState & FFX_API_RESOURCE_STATE_COPY_DEST) {
        out |= D3D12_RESOURCE_STATE_COPY_DEST;
    }
    if (ffxState & FFX_API_RESOURCE_STATE_INDIRECT_ARGUMENT) {
        out |= D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    }
    if (ffxState & FFX_API_RESOURCE_STATE_PRESENT) {
        out |= D3D12_RESOURCE_STATE_PRESENT;
    }
    if (ffxState & FFX_API_RESOURCE_STATE_RENDER_TARGET) {
        out |= D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    return out;
}

bool IsD3D12StateComputeReadable(D3D12_RESOURCE_STATES st) noexcept
{
    constexpr D3D12_RESOURCE_STATES kWriteMask =
        D3D12_RESOURCE_STATE_RENDER_TARGET |
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
        D3D12_RESOURCE_STATE_DEPTH_WRITE |
        D3D12_RESOURCE_STATE_STREAM_OUT |
        D3D12_RESOURCE_STATE_COPY_DEST |
        D3D12_RESOURCE_STATE_RESOLVE_DEST;
    return (st & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) != 0 &&
           (st & kWriteMask) == 0;
}

uint32_t ScopedFfxResourceStates::PrepareInput(ID3D12Resource* res, uint32_t currentFfxState) noexcept
{
    if (!res) {
        return currentFfxState;
    }
    const D3D12_RESOURCE_STATES cur = FfxStateToD3D12State(currentFfxState);
    if (IsD3D12StateComputeReadable(cur)) {
        return currentFfxState;
    }
    for (UINT i = 0u; i < count; ++i) {
        if (transitions[i].resource == res) {
            return FFX_API_RESOURCE_STATE_COMPUTE_READ;
        }
    }
    if (count < transitions.size()) {
        transitions[count++] = {res, cur, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    }
    return FFX_API_RESOURCE_STATE_COMPUTE_READ;
}

uint32_t ScopedFfxResourceStates::PrepareUavOutput(ID3D12Resource* res, uint32_t currentFfxState, bool emitTrailingUavIfAlreadyUav) noexcept
{
    if (!res) {
        return currentFfxState;
    }
    const D3D12_RESOURCE_STATES cur = FfxStateToD3D12State(currentFfxState);
    if (cur == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        if (emitTrailingUavIfAlreadyUav) {
            trailingUavResource = res;
        }
        return FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    for (UINT i = 0u; i < count; ++i) {
        if (transitions[i].resource == res) {
            transitions[i].during = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            return FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
        }
    }
    if (count < transitions.size()) {
        transitions[count++] = {res, cur, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    }
    return FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
}

void ScopedFfxResourceStates::Enter(ID3D12GraphicsCommandList* cmdList) noexcept
{
    if (!cmdList || count == 0u) {
        return;
    }
    std::array<D3D12_RESOURCE_BARRIER, 8u> barriers{};
    for (UINT i = 0u; i < count; ++i) {
        barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[i].Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        barriers[i].Transition = {
            transitions[i].resource,
            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            transitions[i].before,
            transitions[i].during,
        };
    }
    cmdList->ResourceBarrier(count, barriers.data());
    enteredList = cmdList;
}

void ScopedFfxResourceStates::EmitTrailingUavIfNeeded(ID3D12GraphicsCommandList* cmdList) noexcept
{
    if (cmdList && trailingUavResource) {
        D3D12_RESOURCE_BARRIER uav{};
        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        uav.UAV.pResource = trailingUavResource;
        cmdList->ResourceBarrier(1u, &uav);
        trailingUavResource = nullptr;
    }
}

void ScopedFfxResourceStates::Exit() noexcept
{
    if (!enteredList || count == 0u) {
        enteredList = nullptr;
        return;
    }
    std::array<D3D12_RESOURCE_BARRIER, 8u> barriers{};
    for (UINT i = 0u; i < count; ++i) {
        barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[i].Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        barriers[i].Transition = {
            transitions[i].resource,
            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            transitions[i].during,
            transitions[i].before,
        };
    }
    enteredList->ResourceBarrier(count, barriers.data());
    enteredList = nullptr;
}

ScopedFfxResourceStates::~ScopedFfxResourceStates() noexcept { Exit(); }

FfxApiResource BuildRefreshedFfxResourceFromDesc(
    ID3D12Resource* nativeRes,
    const D3D12_RESOURCE_DESC& d,
    uint32_t ffxState,
    bool isDepth,
    bool isUavOutput,
    uint32_t callerFfxFormatHint) noexcept
{
    FfxApiResource out{};
    if (!nativeRes) {
        return out;
    }

    out.resource = nativeRes;
    out.state = ffxState;
    const DXGI_FORMAT sanitized = SanitizeScarlettDxgiFormat(d.Format);

    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        out.description.flags = FFX_API_RESOURCE_FLAGS_NONE;
        out.description.usage = FFX_API_RESOURCE_USAGE_UAV;
        out.description.size = static_cast<uint32_t>(d.Width);
        out.description.stride = static_cast<uint32_t>(d.Height);
        out.description.type = FFX_API_RESOURCE_TYPE_BUFFER;
    } else {
        out.description.flags = FFX_API_RESOURCE_FLAGS_NONE;
        if (sanitized == DXGI_FORMAT_D16_UNORM || sanitized == DXGI_FORMAT_D32_FLOAT) {
            out.description.usage = FFX_API_RESOURCE_USAGE_DEPTHTARGET;
        } else if (sanitized == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                   sanitized == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) {
            out.description.usage = FFX_API_RESOURCE_USAGE_DEPTHTARGET | FFX_API_RESOURCE_USAGE_STENCILTARGET;
        } else {
            out.description.usage = FFX_API_RESOURCE_USAGE_READ_ONLY;
        }
        if ((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
            out.description.usage |= FFX_API_RESOURCE_USAGE_UAV;
        }
        out.description.width = static_cast<uint32_t>(d.Width);
        out.description.height = static_cast<uint32_t>(d.Height);
        out.description.depth = static_cast<uint32_t>(d.DepthOrArraySize);
        out.description.mipCount = static_cast<uint32_t>(d.MipLevels);

        switch (d.Dimension) {
        case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
            out.description.type = FFX_API_RESOURCE_TYPE_TEXTURE1D;
            break;
        case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
            out.description.type = (d.DepthOrArraySize == 6u)
                ? FFX_API_RESOURCE_TYPE_TEXTURE_CUBE
                : FFX_API_RESOURCE_TYPE_TEXTURE2D;
            break;
        case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
            out.description.type = FFX_API_RESOURCE_TYPE_TEXTURE3D;
            break;
        default:
            out.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
            break;
        }
    }

    uint32_t ffxFmt = FFX_API_SURFACE_FORMAT_UNKNOWN;
    if (!isDepth &&
        IsCompatibleTypedFfxFormatForTypeless(sanitized, callerFfxFormatHint, !isUavOutput)) {
        ffxFmt = callerFfxFormatHint;
    } else {
        const DXGI_FORMAT typedForFfx = isDepth
            ? sanitized
            : (isUavOutput ? ResolveUavCompatibleFormat(sanitized) : ResolveSrvCompatibleFormat(sanitized));
        ffxFmt = ffxApiGetSurfaceFormatDX12(typedForFfx);
        if (ffxFmt == FFX_API_SURFACE_FORMAT_UNKNOWN && sanitized == DXGI_FORMAT_R16G16_SINT) {
            ffxFmt = FFX_API_SURFACE_FORMAT_R16G16_SINT;
        }
    }
    out.description.format = ffxFmt;

    if (isDepth) {
        switch (sanitized) {
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
            out.description.format = FFX_API_SURFACE_FORMAT_R32_FLOAT;
            out.description.usage |= FFX_API_RESOURCE_USAGE_DEPTHTARGET;
            break;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
            out.description.format = FFX_API_SURFACE_FORMAT_R32_FLOAT;
            out.description.usage |= FFX_API_RESOURCE_USAGE_DEPTHTARGET | FFX_API_RESOURCE_USAGE_STENCILTARGET;
            break;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
            // This format has no direct SDK SRV representation. The dispatch
            // path must first sample the depth plane into a standalone R32_FLOAT.
            out.description.format = FFX_API_SURFACE_FORMAT_UNKNOWN;
            break;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_UNORM:
            out.description.format = FFX_API_SURFACE_FORMAT_R16_UNORM;
            out.description.usage |= FFX_API_RESOURCE_USAGE_DEPTHTARGET;
            break;
        default:
            break;
        }
    }

    if ((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0) {
        out.description.usage |= FFX_API_RESOURCE_USAGE_RENDERTARGET;
    }
    return out;
}

FfxApiResource BuildRefreshedFfxResource(
    ID3D12Resource* nativeRes,
    uint32_t ffxState,
    bool isDepth,
    bool isUavOutput,
    uint32_t callerFfxFormatHint) noexcept
{
    if (!nativeRes) {
        return FfxApiResource{};
    }
    const D3D12_RESOURCE_DESC d = nativeRes->GetDesc();
    return BuildRefreshedFfxResourceFromDesc(nativeRes, d, ffxState, isDepth, isUavOutput, callerFfxFormatHint);
}

bool NeedsPackedHdrUnpack(DXGI_FORMAT storage, const FfxApiResource& input) noexcept
{
    if (storage != DXGI_FORMAT_R32_TYPELESS && storage != DXGI_FORMAT_R32_UINT) return false;
    const uint32_t formatHint = input.description.format;
    if (formatHint != FFX_API_SURFACE_FORMAT_UNKNOWN) {
        return formatHint == FFX_API_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP;
    }
    // Both packed HDR and ordinary R32 resources can use this storage. Only
    // the title view's format distinguishes them when FFX gets no hint.
    return QueryScarlettOriginalResourceFormat(input.resource) == DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
}

bool EnsureUpscalerTexture(
    ID3D12Device* nativeDevice, PfnBoxPcXsTagUpscalerResourceV1 tagUpscalerResource,
    ComPtr<ID3D12Resource>& scratch, D3D12_RESOURCE_DESC& desc,
    uint32_t width, uint32_t height, DXGI_FORMAT fmt,
    D3D12_RESOURCE_STATES initialState) noexcept
{
    if (scratch && desc.Width == width && desc.Height == height && desc.Format == fmt) {
        return true;
    }
    if (!nativeDevice || width == 0u || height == 0u || fmt == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = width;
    rd.Height = height;
    rd.DepthOrArraySize = 1u;
    rd.MipLevels = 1u;
    rd.Format = fmt;
    rd.SampleDesc.Count = 1u;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    ComPtr<ID3D12Resource> created;
    if (FAILED(nativeDevice->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &rd, initialState, nullptr, IID_PPV_ARGS(&created)))) {
        return false;
    }
    if (tagUpscalerResource) {
        const HRESULT tagHr = tagUpscalerResource(nativeDevice, created.Get());
        if (FAILED(tagHr)) {
            TracePrintf("[pc_compat][ffx_xbox] scratch accounting failed hr=0x%08X.\n",
                        static_cast<unsigned>(tagHr));
        }
    }
    scratch = std::move(created);
    desc = rd;
    return true;
}

} // namespace pc_compat::ffx_xbox
