#pragma once

#include "../scarlett_resource_format_policy.h"
#include "../scarlett_resource_proxy.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi.h>

#include <cmath>
#include <cstring>
#include <type_traits>

namespace pc_compat {

struct ScarlettViewReconcileResult {
    DXGI_FORMAT requestedFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT nativeResourceFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT resolvedFormat = DXGI_FORMAT_UNKNOWN;
    bool modified = false;
    bool synthesizedNullDesc = false;
    bool descReadFailed = false;
    bool unsupportedOnDevice = false;
    bool requiresTypelessResource = false;
    bool boundsClamped = false;
    bool dimensionReconciled = false;
    bool componentMappingSanitized = false;
};

namespace view_reconcile_detail {

// GDKX 261000 gen9/d3d12_xs.h: D3D12XBOX_BUFFER_SRV_FLAG_STRIDED_TYPED /
// D3D12XBOX_BUFFER_UAV_FLAG_STRIDED_TYPED = 0x2.
inline constexpr UINT kScarlettBufferFlagStridedTyped = 0x2u;

// AMD RDNA2 / GFX10 SQ_IMG_RSRC_WORD3 DST_SEL_* 3-bit channel selector values
// (bits [2:0]=X, [5:3]=Y, [8:6]=Z, [11:9]=W; bits [31:12] hold BASE_LEVEL,
// LAST_LEVEL, SW_MODE, BC_SWIZZLE, and TYPE and must be masked off).
inline constexpr UINT kRdna2SqSel0 = 0u;
inline constexpr UINT kRdna2SqSel1 = 1u;
inline constexpr UINT kRdna2SqSelX = 4u;
inline constexpr UINT kRdna2SqSelY = 5u;
inline constexpr UINT kRdna2SqSelZ = 6u;
inline constexpr UINT kRdna2SqSelW = 7u;

inline constexpr bool IsValidShader4ComponentMapping(UINT mapping) noexcept
{
    if ((mapping & ~0x1FFFu) != 0u) {
        return false;
    }
    if ((mapping & D3D12_SHADER_COMPONENT_MAPPING_ALWAYS_SET_BIT_AVOIDING_ZEROMEM_MISTAKES) == 0u) {
        return false;
    }
    for (UINT lane = 0u; lane < 4u; ++lane) {
        const UINT sel = (mapping >> (lane * 3u)) & 0x7u;
        if (sel > static_cast<UINT>(D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1)) {
            return false;
        }
    }
    return true;
}

inline constexpr UINT SanitizeShader4ComponentMapping(UINT mapping) noexcept
{
    return IsValidShader4ComponentMapping(mapping)
        ? mapping
        : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
}

inline constexpr UINT DecodeRdna2SqSelToD3d12Component(
    UINT sqSel, UINT fallbackChannel, bool* outUsedFallback = nullptr) noexcept
{
    switch (sqSel & 0x7u) {
    case kRdna2SqSel0:
        return D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
    case kRdna2SqSel1:
        return D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1;
    case kRdna2SqSelX:
        return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0;
    case kRdna2SqSelY:
        return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1;
    case kRdna2SqSelZ:
        return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2;
    case kRdna2SqSelW:
        return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3;
    default:
        if (outUsedFallback) {
            *outUsedFallback = true;
        }
        return fallbackChannel & 0x3u;
    }
}

inline constexpr UINT DecodeRdna2ImgWord3ComponentMapping(
    UINT sqImgRsrcWord3, bool* outUsedFallback = nullptr) noexcept
{
    bool usedFallback = false;
    const UINT c0 = DecodeRdna2SqSelToD3d12Component((sqImgRsrcWord3 >> 0u) & 0x7u, 0u, &usedFallback);
    const UINT c1 = DecodeRdna2SqSelToD3d12Component((sqImgRsrcWord3 >> 3u) & 0x7u, 1u, &usedFallback);
    const UINT c2 = DecodeRdna2SqSelToD3d12Component((sqImgRsrcWord3 >> 6u) & 0x7u, 2u, &usedFallback);
    const UINT c3 = DecodeRdna2SqSelToD3d12Component((sqImgRsrcWord3 >> 9u) & 0x7u, 3u, &usedFallback);
    if (outUsedFallback) {
        *outUsedFallback = usedFallback;
    }
    return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(c0, c1, c2, c3);
}

inline constexpr UINT EncodeD3d12ComponentToRdna2SqSel(UINT d3d12Comp, UINT fallbackChannel) noexcept
{
    switch (d3d12Comp & 0x7u) {
    case D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0:
        return kRdna2SqSelX;
    case D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1:
        return kRdna2SqSelY;
    case D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2:
        return kRdna2SqSelZ;
    case D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3:
        return kRdna2SqSelW;
    case D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0:
        return kRdna2SqSel0;
    case D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1:
        return kRdna2SqSel1;
    default:
        return kRdna2SqSelX + (fallbackChannel & 0x3u);
    }
}

inline constexpr UINT EncodeD3d12ComponentMappingToRdna2Word3Low12(UINT d3d12Mapping) noexcept
{
    const UINT valid = SanitizeShader4ComponentMapping(d3d12Mapping);
    const UINT s0 = EncodeD3d12ComponentToRdna2SqSel((valid >> 0u) & 0x7u, 0u);
    const UINT s1 = EncodeD3d12ComponentToRdna2SqSel((valid >> 3u) & 0x7u, 1u);
    const UINT s2 = EncodeD3d12ComponentToRdna2SqSel((valid >> 6u) & 0x7u, 2u);
    const UINT s3 = EncodeD3d12ComponentToRdna2SqSel((valid >> 9u) & 0x7u, 3u);
    return (s0 << 0u) | (s1 << 3u) | (s2 << 6u) | (s3 << 9u);
}

inline __declspec(noinline) bool CopyBytesSafeSeh(void* dst, const void* src, SIZE_T bytes) noexcept
{
    if (bytes == 0u) {
        return true;
    }
    if (!dst || !src) {
        return false;
    }
    const auto addr = reinterpret_cast<UINT_PTR>(src);
    constexpr UINT_PTR kMinValidPtr = static_cast<UINT_PTR>(0x10000u);
    constexpr UINT_PTR kMaxPtr = ~static_cast<UINT_PTR>(0);
    if (addr < kMinValidPtr || bytes > kMaxPtr - addr) {
        return false;
    }
    __try {
        std::memcpy(dst, src, bytes);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <typename T>
inline bool ReadDescSafe(const T* src, T& out) noexcept
{
    static_assert(std::is_trivially_copyable_v<T>);
    out = {};
    if (!src) {
        return false;
    }
    if (!CopyBytesSafeSeh(&out, src, sizeof(T))) {
        out = {};
        return false;
    }
    return true;
}

inline bool QueryFormatSupport(ID3D12Device& device, DXGI_FORMAT fmt,
                               D3D12_FEATURE_DATA_FORMAT_SUPPORT& outSupport) noexcept
{
    if (fmt == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    outSupport = {};
    outSupport.Format = fmt;
    return SUCCEEDED(device.CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &outSupport, sizeof(outSupport)));
}

inline bool SupportsRenderTarget(ID3D12Device& device, DXGI_FORMAT fmt) noexcept
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
    return QueryFormatSupport(device, fmt, support) &&
           (support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0;
}

inline bool SupportsDepthStencil(ID3D12Device& device, DXGI_FORMAT fmt) noexcept
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
    return QueryFormatSupport(device, fmt, support) &&
           (support.Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL) != 0;
}

inline bool SupportsShaderResource(ID3D12Device& device, DXGI_FORMAT fmt) noexcept
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
    return QueryFormatSupport(device, fmt, support) &&
           (support.Support1 & (D3D12_FORMAT_SUPPORT1_SHADER_LOAD | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE)) != 0;
}

inline bool SupportsTypedUavStore(ID3D12Device& device, DXGI_FORMAT fmt) noexcept
{
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
    return QueryFormatSupport(device, fmt, support) &&
           (support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) != 0 &&
           (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
}

inline void ResolveResourceAndOriginalFormat(ID3D12Resource* resource,
                                             ID3D12Resource*& outNative,
                                             DXGI_FORMAT& inOutOriginalScarlettFormat) noexcept
{
    outNative = resource;
    if (!resource) {
        return;
    }
    auto proxy = ScarlettResource::AcquireFromResource(resource);
    if (proxy) {
        // Never force lazy materialization during descriptor reconciliation:
        // when unmaterialized, keep the ScarlettResource* proxy so GetDesc()
        // returns PlannedNativeDesc() with zero GPU allocation.
        ID3D12Resource* materialized = proxy->NativeResourceIfMaterialized();
        outNative = materialized ? materialized : resource;
        if (inOutOriginalScarlettFormat == DXGI_FORMAT_UNKNOWN) {
            inOutOriginalScarlettFormat = proxy->ScarlettDesc().Format;
        }
    }
}

} // namespace view_reconcile_detail

// Public convenience wrappers for RDNA2 SQ_IMG_RSRC_WORD3 swizzle decoding.
using view_reconcile_detail::kRdna2SqSel0;
using view_reconcile_detail::kRdna2SqSel1;
using view_reconcile_detail::kRdna2SqSelX;
using view_reconcile_detail::kRdna2SqSelY;
using view_reconcile_detail::kRdna2SqSelZ;
using view_reconcile_detail::kRdna2SqSelW;
using view_reconcile_detail::IsValidShader4ComponentMapping;
using view_reconcile_detail::SanitizeShader4ComponentMapping;
using view_reconcile_detail::DecodeRdna2SqSelToD3d12Component;
using view_reconcile_detail::DecodeRdna2ImgWord3ComponentMapping;
using view_reconcile_detail::EncodeD3d12ComponentToRdna2SqSel;
using view_reconcile_detail::EncodeD3d12ComponentMappingToRdna2Word3Low12;

} // namespace pc_compat
