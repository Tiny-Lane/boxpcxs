#pragma once

#include "common.h"

#include <initializer_list>

namespace pc_compat {

namespace view_reconcile_detail {

inline bool IsDepthSrvViewFormat(DXGI_FORMAT fmt) noexcept
{
    return fmt == DXGI_FORMAT_R24_UNORM_X8_TYPELESS ||
           fmt == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
}

inline DXGI_FORMAT StripSrgbDxgiFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_BC1_UNORM_SRGB:
        return DXGI_FORMAT_BC1_UNORM;
    case DXGI_FORMAT_BC2_UNORM_SRGB:
        return DXGI_FORMAT_BC2_UNORM;
    case DXGI_FORMAT_BC3_UNORM_SRGB:
        return DXGI_FORMAT_BC3_UNORM;
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        return DXGI_FORMAT_BC7_UNORM;
    default:
        return fmt;
    }
}

inline bool IsSrgbDxgiFormat(DXGI_FORMAT fmt) noexcept
{
    return StripSrgbDxgiFormat(fmt) != fmt;
}

[[nodiscard]] inline bool IsStencilBearingDepthFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        return true;
    default:
        return false;
    }
}

inline bool HasStencilChannel(DXGI_FORMAT fmt) noexcept
{
    return IsStencilBearingDepthFormat(fmt) || IsStencilSrvViewFormat(fmt);
}

inline DXGI_FORMAT MapStencilFormatToTypelessFamily(DXGI_FORMAT typelessFmt) noexcept
{
    switch (typelessFmt) {
    case DXGI_FORMAT_R24G8_TYPELESS:
        return DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        return DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

inline DXGI_FORMAT DefaultRtvFormatForTypeless(DXGI_FORMAT typelessFmt, bool preferSrgbWhenUavPromoted) noexcept
{
    switch (typelessFmt) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return preferSrgbWhenUavPromoted ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return preferSrgbWhenUavPromoted ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16_TYPELESS:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R24G8_TYPELESS:
        return DXGI_FORMAT_UNKNOWN;
    default:
        return IsBlockCompressedDxgiFormat(typelessFmt)
            ? DXGI_FORMAT_UNKNOWN
            : DefaultTypedFormatForTypeless(typelessFmt);
    }
}

inline DXGI_FORMAT DefaultSrvFormatForTypeless(DXGI_FORMAT typelessFmt) noexcept
{
    // View reconciliation keeps R16_UNORM as the default SRV interpretation for R16_TYPELESS.
    if (typelessFmt == DXGI_FORMAT_R16_TYPELESS) {
        return DXGI_FORMAT_R16_UNORM;
    }
    return DefaultTypedFormatForTypeless(typelessFmt);
}

inline DXGI_FORMAT DefaultUavFormatForTypeless(DXGI_FORMAT typelessFmt) noexcept
{
    switch (typelessFmt) {
    case DXGI_FORMAT_R32_TYPELESS:
        return DXGI_FORMAT_R32_UINT;
    case DXGI_FORMAT_R16_TYPELESS:
        return DXGI_FORMAT_R16_UINT;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R24G8_TYPELESS:
        return DXGI_FORMAT_UNKNOWN;
    default:
        return IsBlockCompressedDxgiFormat(typelessFmt)
            ? DXGI_FORMAT_UNKNOWN
            : DefaultTypedFormatForTypeless(typelessFmt);
    }
}

inline DXGI_FORMAT FallbackUavFormatInFamily(ID3D12Device& device, DXGI_FORMAT typelessFamily,
                                             DXGI_FORMAT preferred) noexcept
{
    if (preferred != DXGI_FORMAT_UNKNOWN && SupportsTypedUavStore(device, preferred)) {
        return preferred;
    }

    auto tryList = [&](std::initializer_list<DXGI_FORMAT> candidates) noexcept -> DXGI_FORMAT {
        for (const DXGI_FORMAT c : candidates) {
            if (SupportsTypedUavStore(device, c)) {
                return c;
            }
        }
        return DXGI_FORMAT_UNKNOWN;
    };

    switch (typelessFamily) {
    case DXGI_FORMAT_R16_TYPELESS:
        return tryList({DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_SINT,
                        DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_SNORM});
    case DXGI_FORMAT_R32_TYPELESS:
        return tryList({DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_SINT});
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return tryList({DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UINT,
                        DXGI_FORMAT_R8G8B8A8_SINT, DXGI_FORMAT_R8G8B8A8_SNORM});
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return tryList({DXGI_FORMAT_B8G8R8A8_UNORM});
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return tryList({DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_UINT,
                        DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_SNORM,
                        DXGI_FORMAT_R16G16B16A16_SINT});
    case DXGI_FORMAT_R16G16_TYPELESS:
        return tryList({DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_UINT,
                        DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16G16_SNORM, DXGI_FORMAT_R16G16_SINT});
    case DXGI_FORMAT_R8G8_TYPELESS:
        return tryList({DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_UINT,
                        DXGI_FORMAT_R8G8_SNORM, DXGI_FORMAT_R8G8_SINT});
    case DXGI_FORMAT_R8_TYPELESS:
        return tryList({DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UINT,
                        DXGI_FORMAT_R8_SNORM, DXGI_FORMAT_R8_SINT});
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return tryList({DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UINT});
    case DXGI_FORMAT_R32G32_TYPELESS:
        return tryList({DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32_SINT});
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return tryList({DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_SINT});
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

// Clamp a requested array/3D view slice count against the backing resource slice count.
[[nodiscard]] inline UINT ResolveConcreteViewSliceCount(
    UINT firstSlice, UINT requestedCount, UINT totalSlices) noexcept
{
    const UINT safeTotal = totalSlices ? totalSlices : 1u;
    const UINT clampedFirst = (firstSlice < safeTotal) ? firstSlice : (safeTotal - 1u);
    const UINT remaining = safeTotal - clampedFirst;
    if (requestedCount == 0u || requestedCount == UINT_MAX) {
        return remaining;
    }
    return (std::min)(requestedCount, remaining);
}

[[nodiscard]] inline bool Is16BitShadowUavFormat(DXGI_FORMAT fmt) noexcept
{
    return GetDxgiTypelessFamily(fmt) == DXGI_FORMAT_R16_TYPELESS;
}

[[nodiscard]] inline bool Is8BitStencilShadowUavFormat(DXGI_FORMAT fmt) noexcept
{
    return IsStencilSrvViewFormat(fmt) || GetDxgiTypelessFamily(fmt) == DXGI_FORMAT_R8_TYPELESS;
}

} // namespace view_reconcile_detail

} // namespace pc_compat
