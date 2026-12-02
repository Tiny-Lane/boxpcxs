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
    // The reconciled descriptor has the requested format and needs a typed twin.
    bool requiresCrossFormatSrvBacking = false;
    // The reconciled descriptor uses Relaxed Format Casting directly on the source resource.
    bool usesDirectCrossFormatCast = false;
};

namespace view_reconcile_detail {

// GDKX 261000 gen9/d3d12_xs.h: D3D12XBOX_BUFFER_SRV_FLAG_STRIDED_TYPED /
// D3D12XBOX_BUFFER_UAV_FLAG_STRIDED_TYPED = 0x2.
inline constexpr UINT kScarlettBufferFlagStridedTyped = 0x2u;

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

inline bool CopyBytesSafeSeh(void* dst, const void* src, SIZE_T bytes) noexcept
{
    return scarlett_format_policy_detail::CopyBytesSafeSehPolicy(dst, src, bytes);
}

template <typename T>
inline bool ReadDescSafe(const T* src, T& out) noexcept
{
    return scarlett_format_policy_detail::ReadStructSafePolicy(src, out);
}

inline bool QueryFormatSupport(ID3D12Device& device, DXGI_FORMAT fmt,
                               D3D12_FEATURE_DATA_FORMAT_SUPPORT& outSupport) noexcept
{
    return scarlett_format_policy_detail::QueryFormatSupport(device, fmt, outSupport);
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
                                             DXGI_FORMAT& inOutOriginalScarlettFormat,
                                             bool* outPackedHdrCastable = nullptr) noexcept
{
    outNative = resource;
    if (outPackedHdrCastable) {
        *outPackedHdrCastable = false;
    }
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
        if (outPackedHdrCastable) {
            *outPackedHdrCastable = proxy->IsPackedHdrCastable();
        }
        return;
    }
    if (outPackedHdrCastable) {
        *outPackedHdrCastable = IsResourcePackedHdrCastable(resource);
    }
}

} // namespace view_reconcile_detail

using view_reconcile_detail::IsValidShader4ComponentMapping;
using view_reconcile_detail::SanitizeShader4ComponentMapping;

} // namespace pc_compat
