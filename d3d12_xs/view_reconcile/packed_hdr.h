#pragma once

#include "common.h"

namespace pc_compat::view_reconcile_detail {

// Prefer R16G16B16A16_FLOAT over R11G11B10_FLOAT for R9G9B9E5_SHAREDEXP stand-ins:
// RGB9E5 carries 9-bit mantissa across all 3 channels (including blue) and a 5-bit shared
// exponent reaching 2^-24, whereas R11G11B10_FLOAT truncates blue to 5-bit mantissa and
// flushes low-light values below 2^-14 to zero (causing dusk/sky/GI banding & black crush).
inline constexpr DXGI_FORMAT kRgb9e5PreferredStandIn = DXGI_FORMAT_R16G16B16A16_FLOAT;
inline constexpr DXGI_FORMAT kRgb9e5FallbackStandIn = DXGI_FORMAT_R11G11B10_FLOAT;

[[nodiscard]] inline constexpr bool IsRgb9e5StandInResourceFormat(
    DXGI_FORMAT nativeFormat) noexcept
{
    return nativeFormat == kRgb9e5PreferredStandIn ||
           nativeFormat == kRgb9e5FallbackStandIn ||
           nativeFormat == DXGI_FORMAT_R16G16B16A16_TYPELESS;
}

[[nodiscard]] inline constexpr DXGI_FORMAT ResolveRgb9e5StandInResourceFormat(
    DXGI_FORMAT nativeFormat) noexcept
{
    return nativeFormat == DXGI_FORMAT_R11G11B10_FLOAT
        ? DXGI_FORMAT_R11G11B10_FLOAT
        : DXGI_FORMAT_R16G16B16A16_FLOAT;
}

enum class PackedHdrSrvMode {
    Default,
    BitCopy,
    ColorStandIn,
    Unsupported,
    DirectCast,
};

[[nodiscard]] inline constexpr PackedHdrSrvMode ClassifyPackedHdrSrv(
    DXGI_FORMAT nativeFormat, DXGI_FORMAT titleFormat, DXGI_FORMAT viewFormat,
    bool supportsDirectCast = false) noexcept
{
    constexpr DXGI_FORMAT rgb9e5 = DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    const bool nativeWord = nativeFormat == DXGI_FORMAT_R32_UINT ||
                            nativeFormat == DXGI_FORMAT_R32_TYPELESS;
    if (viewFormat == rgb9e5) {
        if (nativeWord) {
            // A typeless depth/float allocation is not evidence of packed UINT data.
            if (nativeFormat == DXGI_FORMAT_R32_TYPELESS &&
                titleFormat != DXGI_FORMAT_UNKNOWN &&
                titleFormat != DXGI_FORMAT_R32_UINT &&
                titleFormat != DXGI_FORMAT_R32_TYPELESS) {
                return PackedHdrSrvMode::Unsupported;
            }
            return supportsDirectCast ? PackedHdrSrvMode::DirectCast : PackedHdrSrvMode::BitCopy;
        }
        if (IsRgb9e5StandInResourceFormat(nativeFormat)) {
            return titleFormat == rgb9e5
                ? PackedHdrSrvMode::ColorStandIn
                : PackedHdrSrvMode::Unsupported;
        }
    }
    if (viewFormat == DXGI_FORMAT_R32_UINT) {
        if (nativeFormat == rgb9e5) {
            return supportsDirectCast ? PackedHdrSrvMode::DirectCast : PackedHdrSrvMode::BitCopy;
        }
        if (titleFormat == rgb9e5 && !nativeWord) {
            return PackedHdrSrvMode::Unsupported;
        }
    }
    return PackedHdrSrvMode::Default;
}

// Returns true for packed HDR format pairs that D3D12 permits in direct
// texture-to-texture CopyTextureRegion without an intermediate staging buffer
// (fallback path when Relaxed Format Casting is unavailable).
[[nodiscard]] inline constexpr bool IsDirectTextureCopyPackedHdrPair(
    DXGI_FORMAT srcFormat, DXGI_FORMAT dstFormat) noexcept
{
    const bool srcWord = srcFormat == DXGI_FORMAT_R32_UINT ||
                         srcFormat == DXGI_FORMAT_R32_SINT;
    const bool dstWord = dstFormat == DXGI_FORMAT_R32_UINT ||
                         dstFormat == DXGI_FORMAT_R32_SINT;
    const bool srcRgb9e5 = srcFormat == DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    const bool dstRgb9e5 = dstFormat == DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    return (srcWord && dstRgb9e5) || (srcRgb9e5 && dstWord);
}

[[nodiscard]] inline constexpr UINT MapRgb9e5StandInComponents(UINT mapping) noexcept
{
    mapping = SanitizeShader4ComponentMapping(mapping);
    // The title's implicit alpha is one even when the swizzle reads it into RGB.
    for (UINT lane = 0u; lane < 4u; ++lane) {
        const UINT shift = lane * D3D12_SHADER_COMPONENT_MAPPING_SHIFT;
        if (D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(lane, mapping) ==
            D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3) {
            mapping = (mapping & ~(D3D12_SHADER_COMPONENT_MAPPING_MASK << shift)) |
                (static_cast<UINT>(D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1) << shift);
        }
    }
    return mapping;
}

[[nodiscard]] inline bool CanCopyPackedHdrSrv(
    const D3D12_RESOURCE_DESC& nativeDesc) noexcept
{
    return nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
           nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_UNKNOWN &&
           nativeDesc.SampleDesc.Count == 1u &&
           (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0;
}

} // namespace pc_compat::view_reconcile_detail
