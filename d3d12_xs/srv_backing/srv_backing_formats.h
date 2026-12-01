#pragma once

#include "../scarlett_resource_format_policy.h"

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

namespace pc_compat::srv_backing {

inline __declspec(noinline) bool SafeSehCopyMemory(void* dest, const void* src, SIZE_T byteCount) noexcept
{
    if (!dest || !src || byteCount == 0u) {
        return false;
    }
    __try {
        std::memcpy(dest, src, byteCount);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool SafeSehReadAddress(UINT64 address, void* dest, SIZE_T byteCount) noexcept
{
    if (address == 0u || !dest || byteCount == 0u) {
        return false;
    }
    const UINT64 maxAddress = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    if constexpr (sizeof(uintptr_t) < sizeof(UINT64)) {
        if (address > maxAddress) {
            return false;
        }
    }
    if (static_cast<UINT64>(byteCount - 1u) > maxAddress - address) {
        return false;
    }
    return SafeSehCopyMemory(
        dest,
        reinterpret_cast<const void*>(static_cast<uintptr_t>(address)),
        byteCount);
}

inline UINT32 ReadU32(const std::byte* p, size_t off) noexcept
{
    UINT32 v = 0;
    std::memcpy(&v, p + off, sizeof(v));
    return v;
}

inline UINT16 ReadU16(const std::byte* p, size_t off) noexcept
{
    UINT16 v = 0;
    std::memcpy(&v, p + off, sizeof(v));
    return v;
}

inline UINT64 ReadU64(const std::byte* p, size_t off) noexcept
{
    UINT64 v = 0;
    std::memcpy(&v, p + off, sizeof(v));
    return v;
}

inline float ReadF32(const std::byte* p, size_t off) noexcept
{
    float v = 0.0f;
    std::memcpy(&v, p + off, sizeof(v));
    return v;
}

inline UINT64 AlignUp256(UINT64 bytes) noexcept
{
    if (bytes == 0ull) {
        return 256ull;
    }
    if (bytes > UINT64_MAX - 255ull) {
        return bytes;
    }
    return (bytes + 255ull) & ~255ull;
}

inline UINT SanitizeComponentMapping(UINT mapping) noexcept
{
    if ((mapping & ~0x1FFFu) != 0u || (mapping & 0x1000u) == 0u) {
        return D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    }
    for (UINT i = 0; i < 4u; ++i) {
        if (((mapping >> (i * 3u)) & 0x7u) > 5u) {
            return D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        }
    }
    return mapping;
}

inline float SanitizeMinLod(float value) noexcept
{
    return (std::isfinite(value) && value >= 0.0f && value <= 16.0f) ? value : 0.0f;
}

inline DXGI_FORMAT TranslateScarlettSrvFormat(DXGI_FORMAT format) noexcept
{
    const DXGI_FORMAT desktop =
        TranslateScarlettFormatToDesktop(format, ScarlettFormatUse::ShaderResource);
    switch (desktop) {
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    default:
        return desktop;
    }
}

inline bool IsPlanarDepthStencilSrvFormat(DXGI_FORMAT fmt) noexcept
{
    return fmt == DXGI_FORMAT_R24_UNORM_X8_TYPELESS ||
           fmt == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
           fmt == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS ||
           fmt == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
}

inline DXGI_FORMAT ResolvePlaceholderCreateFormat(D3D12_RESOURCE_DIMENSION dim, DXGI_FORMAT& viewFmt) noexcept
{
    if (viewFmt == DXGI_FORMAT_R24_UNORM_X8_TYPELESS || viewFmt == DXGI_FORMAT_X24_TYPELESS_G8_UINT) {
        if (dim == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
            return DXGI_FORMAT_R24G8_TYPELESS;
        }
        viewFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        return viewFmt;
    }
    if (viewFmt == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS || viewFmt == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) {
        if (dim == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
            return DXGI_FORMAT_R32G8X24_TYPELESS;
        }
        viewFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        return viewFmt;
    }
    return viewFmt;
}

inline DXGI_FORMAT DefaultTypedSrvForTypeless(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R32G32B32_TYPELESS:    return DXGI_FORMAT_R32G32B32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:       return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R32G8X24_TYPELESS:     return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS:       return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS:          return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS:        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R8G8_TYPELESS:         return DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R16_TYPELESS:          return DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R8_TYPELESS:           return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_BC1_TYPELESS:          return DXGI_FORMAT_BC1_UNORM;
    case DXGI_FORMAT_BC2_TYPELESS:          return DXGI_FORMAT_BC2_UNORM;
    case DXGI_FORMAT_BC3_TYPELESS:          return DXGI_FORMAT_BC3_UNORM;
    case DXGI_FORMAT_BC4_TYPELESS:          return DXGI_FORMAT_BC4_UNORM;
    case DXGI_FORMAT_BC5_TYPELESS:          return DXGI_FORMAT_BC5_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:     return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_BC6H_TYPELESS:         return DXGI_FORMAT_BC6H_UF16;
    case DXGI_FORMAT_BC7_TYPELESS:          return DXGI_FORMAT_BC7_UNORM;
    default:                                return fmt;
    }
}

inline bool IsTypelessFormat(DXGI_FORMAT fmt) noexcept
{
    return DefaultTypedSrvForTypeless(fmt) != fmt;
}

inline bool IsCompatibleWithTypeless(DXGI_FORMAT typeless, DXGI_FORMAT viewFmt) noexcept
{
    switch (typeless) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return viewFmt == DXGI_FORMAT_R32G32B32A32_FLOAT || viewFmt == DXGI_FORMAT_R32G32B32A32_UINT ||
               viewFmt == DXGI_FORMAT_R32G32B32A32_SINT;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
        return viewFmt == DXGI_FORMAT_R32G32B32_FLOAT || viewFmt == DXGI_FORMAT_R32G32B32_UINT ||
               viewFmt == DXGI_FORMAT_R32G32B32_SINT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return viewFmt == DXGI_FORMAT_R16G16B16A16_FLOAT || viewFmt == DXGI_FORMAT_R16G16B16A16_UNORM ||
               viewFmt == DXGI_FORMAT_R16G16B16A16_UINT || viewFmt == DXGI_FORMAT_R16G16B16A16_SNORM ||
               viewFmt == DXGI_FORMAT_R16G16B16A16_SINT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return viewFmt == DXGI_FORMAT_R32G32_FLOAT || viewFmt == DXGI_FORMAT_R32G32_UINT ||
               viewFmt == DXGI_FORMAT_R32G32_SINT;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        return viewFmt == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS || viewFmt == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return viewFmt == DXGI_FORMAT_R10G10B10A2_UNORM || viewFmt == DXGI_FORMAT_R10G10B10A2_UINT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return viewFmt == DXGI_FORMAT_R8G8B8A8_UNORM || viewFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
               viewFmt == DXGI_FORMAT_R8G8B8A8_UINT || viewFmt == DXGI_FORMAT_R8G8B8A8_SNORM ||
               viewFmt == DXGI_FORMAT_R8G8B8A8_SINT;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return viewFmt == DXGI_FORMAT_R16G16_FLOAT || viewFmt == DXGI_FORMAT_R16G16_UNORM ||
               viewFmt == DXGI_FORMAT_R16G16_UINT || viewFmt == DXGI_FORMAT_R16G16_SNORM ||
               viewFmt == DXGI_FORMAT_R16G16_SINT;
    case DXGI_FORMAT_R32_TYPELESS:
        return viewFmt == DXGI_FORMAT_R32_FLOAT || viewFmt == DXGI_FORMAT_R32_UINT ||
               viewFmt == DXGI_FORMAT_R32_SINT;
    case DXGI_FORMAT_R24G8_TYPELESS:
        return viewFmt == DXGI_FORMAT_R24_UNORM_X8_TYPELESS || viewFmt == DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    case DXGI_FORMAT_R8G8_TYPELESS:
        return viewFmt == DXGI_FORMAT_R8G8_UNORM || viewFmt == DXGI_FORMAT_R8G8_UINT ||
               viewFmt == DXGI_FORMAT_R8G8_SNORM || viewFmt == DXGI_FORMAT_R8G8_SINT;
    case DXGI_FORMAT_R16_TYPELESS:
        return viewFmt == DXGI_FORMAT_R16_FLOAT || viewFmt == DXGI_FORMAT_R16_UNORM ||
               viewFmt == DXGI_FORMAT_R16_UINT || viewFmt == DXGI_FORMAT_R16_SNORM ||
               viewFmt == DXGI_FORMAT_R16_SINT;
    case DXGI_FORMAT_R8_TYPELESS:
        return viewFmt == DXGI_FORMAT_R8_UNORM || viewFmt == DXGI_FORMAT_R8_UINT ||
               viewFmt == DXGI_FORMAT_R8_SNORM || viewFmt == DXGI_FORMAT_R8_SINT;
    case DXGI_FORMAT_BC1_TYPELESS:
        return viewFmt == DXGI_FORMAT_BC1_UNORM || viewFmt == DXGI_FORMAT_BC1_UNORM_SRGB;
    case DXGI_FORMAT_BC2_TYPELESS:
        return viewFmt == DXGI_FORMAT_BC2_UNORM || viewFmt == DXGI_FORMAT_BC2_UNORM_SRGB;
    case DXGI_FORMAT_BC3_TYPELESS:
        return viewFmt == DXGI_FORMAT_BC3_UNORM || viewFmt == DXGI_FORMAT_BC3_UNORM_SRGB;
    case DXGI_FORMAT_BC4_TYPELESS:
        return viewFmt == DXGI_FORMAT_BC4_UNORM || viewFmt == DXGI_FORMAT_BC4_SNORM;
    case DXGI_FORMAT_BC5_TYPELESS:
        return viewFmt == DXGI_FORMAT_BC5_UNORM || viewFmt == DXGI_FORMAT_BC5_SNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return viewFmt == DXGI_FORMAT_B8G8R8A8_UNORM || viewFmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        return viewFmt == DXGI_FORMAT_B8G8R8X8_UNORM || viewFmt == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
    case DXGI_FORMAT_BC6H_TYPELESS:
        return viewFmt == DXGI_FORMAT_BC6H_UF16 || viewFmt == DXGI_FORMAT_BC6H_SF16;
    case DXGI_FORMAT_BC7_TYPELESS:
        return viewFmt == DXGI_FORMAT_BC7_UNORM || viewFmt == DXGI_FORMAT_BC7_UNORM_SRGB;
    default:
        return false;
    }
}

inline DXGI_FORMAT ReconcileTextureSrvFormat(DXGI_FORMAT nativeFmt, DXGI_FORMAT desiredSrvFmt) noexcept
{
    const bool wantStencil =
        desiredSrvFmt == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
        desiredSrvFmt == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT ||
        static_cast<UINT>(desiredSrvFmt) == 120u; // kScarlettDxgiFormatX16_TYPELESS_G8_UINT
    if (nativeFmt == DXGI_FORMAT_D24_UNORM_S8_UINT || nativeFmt == DXGI_FORMAT_R24G8_TYPELESS) {
        return wantStencil ? DXGI_FORMAT_X24_TYPELESS_G8_UINT : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    }
    if (nativeFmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || nativeFmt == DXGI_FORMAT_R32G8X24_TYPELESS) {
        return wantStencil ? DXGI_FORMAT_X32_TYPELESS_G8X24_UINT : DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    }
    if (nativeFmt == DXGI_FORMAT_D32_FLOAT) {
        return DXGI_FORMAT_R32_FLOAT;
    }
    if (nativeFmt == DXGI_FORMAT_D16_UNORM) {
        return DXGI_FORMAT_R16_UNORM;
    }
    if (IsTypelessFormat(nativeFmt)) {
        if (IsCompatibleWithTypeless(nativeFmt, desiredSrvFmt)) {
            return desiredSrvFmt;
        }
        return DefaultTypedSrvForTypeless(nativeFmt);
    }
    // Stand-in RT/UAV formats promoted by F3:
    // - B4G4R4A4_UNORM (115) / B5G5R5A1_UNORM (86) -> R8G8B8A8_UNORM (28)
    // - R9G9B9E5_SHAREDEXP (67) -> R11G11B10_FLOAT (26) / R16G16B16A16_FLOAT (10)
    if ((desiredSrvFmt == DXGI_FORMAT_B4G4R4A4_UNORM ||
         desiredSrvFmt == DXGI_FORMAT_B5G5R5A1_UNORM) &&
        (nativeFmt == DXGI_FORMAT_R8G8B8A8_UNORM ||
         nativeFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) {
        return nativeFmt;
    }
    if (desiredSrvFmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
        (nativeFmt == DXGI_FORMAT_R11G11B10_FLOAT ||
         nativeFmt == DXGI_FORMAT_R16G16B16A16_FLOAT)) {
        return nativeFmt;
    }
    // Desktop D3D12 requires a non-typeless texture's SRV format to match
    // the resource's exact typed format (except depth formats mapped to R*).
    return nativeFmt;
}

inline bool IsStandInFormatAlias(DXGI_FORMAT nativeFmt, DXGI_FORMAT desiredSrvFmt) noexcept
{
    if ((desiredSrvFmt == DXGI_FORMAT_B4G4R4A4_UNORM ||
         desiredSrvFmt == DXGI_FORMAT_B5G5R5A1_UNORM) &&
        (nativeFmt == DXGI_FORMAT_R8G8B8A8_UNORM ||
         nativeFmt == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
         nativeFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) {
        return true;
    }
    if (desiredSrvFmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
        (nativeFmt == DXGI_FORMAT_R11G11B10_FLOAT ||
         nativeFmt == DXGI_FORMAT_R16G16B16A16_FLOAT ||
         nativeFmt == DXGI_FORMAT_R16G16B16A16_TYPELESS)) {
        return true;
    }
    return false;
}

inline UINT TextureFormatBytesPerPixel(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_A8_UNORM:
        return 1u;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        return 2u;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        return 4u;
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
        return 8u;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
        return 12u;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return 16u;
    default:
        return 0u;
    }
}

inline bool IsDepthOrStencilResourceFormat(DXGI_FORMAT fmt) noexcept
{
    return fmt == DXGI_FORMAT_D16_UNORM ||
           fmt == DXGI_FORMAT_D24_UNORM_S8_UINT ||
           fmt == DXGI_FORMAT_R24G8_TYPELESS ||
           fmt == DXGI_FORMAT_D32_FLOAT ||
           fmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
           fmt == DXGI_FORMAT_R32G8X24_TYPELESS;
}

// Maps uncompressed GPU-target formats to their canonical DXGI typeless family
// (or self-family for packed HDR formats R11G11B10_FLOAT / R9G9B9E5_SHAREDEXP).
// Formats that are never genuine cross-family GPU bit-cast targets (A8_UNORM,
// 16-bit packed UI formats, depth/stencil, BC) return DXGI_FORMAT_UNKNOWN.
inline DXGI_FORMAT CrossFormatAliasFamily(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return DXGI_FORMAT_R32G32B32A32_TYPELESS;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
        return DXGI_FORMAT_R32G32B32_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
        return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
        return DXGI_FORMAT_R32G32_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
        return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8X8_TYPELESS;
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
        return DXGI_FORMAT_R16G16_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
        return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
        return DXGI_FORMAT_R8G8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
        return DXGI_FORMAT_R16_TYPELESS;
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
        return DXGI_FORMAT_R8_TYPELESS;
    case DXGI_FORMAT_R11G11B10_FLOAT:
        return DXGI_FORMAT_R11G11B10_FLOAT;
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        return DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

// Returns true when a live native texture and a requested SRV format have identical
// uncompressed texel size but belong to incompatible DXGI format families (e.g.
// R32_UINT/R32_TYPELESS UAV sampled as R9G9B9E5_SHAREDEXP SRV), requiring a
// buffer-mediated GPU bit-copy to a typed alias twin texture.
// Strictly requires a genuine GPU-written target (not ordinary CPU-uploaded/UI
// textures) and genuinely distinct DXGI format families.
inline bool NeedsCrossFormatGpuAliasTwin(
    DXGI_FORMAT nativeFmt,
    DXGI_FORMAT desiredSrvFmt,
    DXGI_FORMAT scarlettFmt = DXGI_FORMAT_UNKNOWN,
    UINT sampleCount = 1u,
    bool isGpuWrittenTarget = false) noexcept
{
    if (!isGpuWrittenTarget ||
        sampleCount > 1u ||
        nativeFmt == DXGI_FORMAT_UNKNOWN ||
        desiredSrvFmt == DXGI_FORMAT_UNKNOWN ||
        nativeFmt == desiredSrvFmt) {
        return false;
    }
    if (IsTypelessFormat(desiredSrvFmt) ||
        IsDepthOrStencilResourceFormat(nativeFmt) ||
        IsPlanarDepthStencilSrvFormat(desiredSrvFmt) ||
        IsDepthOrStencilResourceFormat(desiredSrvFmt)) {
        return false;
    }
    if (IsTypelessFormat(nativeFmt) && IsCompatibleWithTypeless(nativeFmt, desiredSrvFmt)) {
        return false;
    }
    // Never bit-copy a host stand-in target (e.g., R9G9B9E5 promoted to R11G11B10/RGBA16F,
    // or B5G5R5A1/B4G4R4A4 promoted to RGBA8): its texels are not laid out in the title format.
    if (scarlettFmt != DXGI_FORMAT_UNKNOWN && IsStandInFormatAlias(nativeFmt, scarlettFmt)) {
        return false;
    }
    // Never bit-copy R11G11B10_FLOAT into R9G9B9E5_SHAREDEXP or RGBA8 into 16-bit BGRA stand-ins.
    if (IsStandInFormatAlias(nativeFmt, desiredSrvFmt)) {
        return false;
    }
    const DXGI_FORMAT srcFamily = CrossFormatAliasFamily(nativeFmt);
    const DXGI_FORMAT dstFamily = CrossFormatAliasFamily(desiredSrvFmt);
    if (srcFamily == DXGI_FORMAT_UNKNOWN ||
        dstFamily == DXGI_FORMAT_UNKNOWN ||
        srcFamily == dstFamily) {
        return false;
    }
    const bool srcBgra = (srcFamily == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
                          srcFamily == DXGI_FORMAT_B8G8R8X8_TYPELESS);
    const bool dstBgra = (dstFamily == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
                          dstFamily == DXGI_FORMAT_B8G8R8X8_TYPELESS);
    const bool srcRgba = (srcFamily == DXGI_FORMAT_R8G8B8A8_TYPELESS);
    const bool dstRgba = (dstFamily == DXGI_FORMAT_R8G8B8A8_TYPELESS);
    if ((srcBgra && dstRgba) || (srcRgba && dstBgra) || (srcBgra && dstBgra)) {
        return false;
    }
    const UINT srcBpp = TextureFormatBytesPerPixel(nativeFmt);
    const UINT dstBpp = TextureFormatBytesPerPixel(desiredSrvFmt);
    if (srcBpp == 0u || srcBpp != dstBpp) {
        return false;
    }
    return ReconcileTextureSrvFormat(nativeFmt, desiredSrvFmt) != desiredSrvFmt;
}

inline bool IsBlockCompressedFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        return true;
    default:
        return false;
    }
}

inline UINT TypedBufferElementBytes(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_A8_UNORM:
        return 1u;
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        return 2u;
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        return 4u;
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
        return 8u;
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
        return 12u;
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return 16u;
    default:
        return 0u;
    }
}

inline bool IsPinnedUmaTextureFormat(DXGI_FORMAT createFmt, DXGI_FORMAT scarlettFmt) noexcept
{
    return createFmt == DXGI_FORMAT_A8_UNORM || scarlettFmt == DXGI_FORMAT_A8_UNORM;
}

inline D3D12_RESOURCE_DIMENSION ExpectedResourceDim(D3D12_SRV_DIMENSION viewDim) noexcept
{
    switch (viewDim) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
        return D3D12_RESOURCE_DIMENSION_TEXTURE1D;
    case D3D12_SRV_DIMENSION_TEXTURE2D:
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
    case D3D12_SRV_DIMENSION_TEXTURE2DMS:
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
        return D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    case D3D12_SRV_DIMENSION_TEXTURE3D:
        return D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    default:
        return D3D12_RESOURCE_DIMENSION_UNKNOWN;
    }
}

inline UINT StencilPlaneSlice(DXGI_FORMAT fmt) noexcept
{
    return (fmt == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT || fmt == DXGI_FORMAT_X24_TYPELESS_G8_UINT) ? 1u : 0u;
}

void BuildTextureSrvDesc(const D3D12_RESOURCE_DESC& nativeDesc, DXGI_FORMAT fmt,
                         D3D12_SRV_DIMENSION reqDim, UINT mapping,
                         UINT reqMostDetailedMip, UINT reqMipLevels,
                         UINT reqField18, UINT reqField1C,
                         const std::byte* rawViewBuf,
                         D3D12_SHADER_RESOURCE_VIEW_DESC& outDesc,
                         DXGI_FORMAT originalDesiredFmt = DXGI_FORMAT_UNKNOWN) noexcept;

struct CrossFormatAliasTwinPairSample {
    UINT32 srcFmt = 0u;
    UINT32 dstFmt = 0u;
    UINT32 width = 0u;
    UINT32 height = 0u;
    UINT32 count = 0u;
};

struct CrossFormatAliasTwinStats {
    UINT64 created = 0ull;
    UINT64 copied = 0ull;
    UINT64 skippedClean = 0ull;
    UINT64 skippedUnsupported = 0ull;
    UINT32 pairSampleCount = 0u;
    std::array<CrossFormatAliasTwinPairSample, 16u> pairSamples{};
};

// Thread-safe registry of GPU cross-format alias twins (e.g., R32_UINT / R32_TYPELESS
// UAV textures sampled via R9G9B9E5_SHAREDEXP SRV at the exact same Xbox GPU address).
// Copies bits purely in VRAM via a reusable DEFAULT-heap staging buffer using
// CopyTextureRegion across all mips and slices / 3D volume depth.
#pragma warning(push)
#pragma warning(disable : 4324) // Intentional 64-byte cache-line alignment for per-list sync shards.
class CrossFormatAliasTwinRegistry final {
public:
    static constexpr UINT kMaxSubresources = 256u;
    static constexpr UINT64 kMaxStagingBytes = 64ull * 1024ull * 1024ull;
    static constexpr size_t kListShardCount = 64u;

    // Invalid as a legacy transition state. Return this when the tracker cannot
    // establish one state for every subresource, including a pending split barrier.
    static constexpr auto kUnknownSourceState = static_cast<D3D12_RESOURCE_STATES>(
        D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_COPY_DEST);

    using StateLookupFn = D3D12_RESOURCE_STATES (*)(void* ctx, ID3D12Resource* res) noexcept;
    using RetainExtraFn = void (*)(void* ctx, IUnknown* obj) noexcept;

    static CrossFormatAliasTwinRegistry& Instance() noexcept;

    bool HasActiveTwins() const noexcept
    {
        return twinBloomMask_.load(std::memory_order_acquire) != 0ull;
    }

    UINT64 CreationEpoch() const noexcept
    {
        return creationEpoch_.load(std::memory_order_acquire);
    }

    UINT64 WriteEpoch() const noexcept
    {
        return writeEpoch_.load(std::memory_order_acquire);
    }

    bool MayBeTrackedTwin(const ID3D12Resource* res) const noexcept
    {
        if (!res) {
            return false;
        }
        const uint64_t bits = PointerBloomBits(res);
        return (twinBloomMask_.load(std::memory_order_acquire) & bits) == bits;
    }

    bool MayBeTrackedSource(const ID3D12Resource* res) const noexcept
    {
        if (!res) {
            return false;
        }
        const uint64_t bits = PointerBloomBits(res);
        return (sourceBloomMask_.load(std::memory_order_acquire) & bits) == bits;
    }

    bool IsTrackedTwin(const ID3D12Resource* res) const noexcept;
    bool IsTrackedSource(const ID3D12Resource* res) const noexcept;
    CrossFormatAliasTwinStats GetStats() const noexcept;

    // Keep the source owner alive across publication. The owner must call
    // OnSourceDestroyed after it becomes unavailable to new resolutions.
    bool GetOrCreateTwin(
        ID3D12Device* device,
        ID3D12Resource* srcNative,
        const D3D12_RESOURCE_DESC& srcDesc,
        DXGI_FORMAT desiredFmt,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outTwin,
        D3D12_RESOURCE_DESC& outTwinDesc) noexcept;

    // From the source wrapper's destruction hook, before releasing its native
    // resource. Drops cache ownership; twin bindings can still sync through
    // SyncPinnedTwins until their last native twin reference is released.
    void OnSourceDestroyed(ID3D12Resource* srcNative) noexcept;

    void MarkSourceWritten(ID3D12Resource* srcNative) noexcept;

    // Marks all active tracked alias sources as potentially written. Used when a
    // compute dispatch writes via untracked/bindless/indirect UAVs (global UAV
    // barrier) so subsequent same-list reads of R9G9B9E5 twins do not clean-skip.
    void MarkAllActiveSourcesWritten() noexcept;

    // Also call when abandoning a recording on reset or release.
    void OnCommandListClosing(ID3D12GraphicsCommandList* desktopList, UINT64 recGen) noexcept;

    // Syncs ONLY the exact twin resources referenced as SRVs by the upcoming draw/dispatch,
    // deduplicated per open command list recording generation (and re-synced within the same
    // list if MarkSourceWritten advances writeEpoch). Cross-list skipping is intentionally
    // avoided because Close() order does not match GPU execution order and some GPU writers
    // (e.g. bindless UAVs / ClearUAV) may not advance writeEpoch. Callers must
    // serialize recording and closing of each native command list.
    // A null state lookup requires known COMMON sources. A lookup must return a
    // uniform legacy state or kUnknownSourceState. Exclusions apply with the
    // lookup for active attachments. Pass no exclusions for compute UAVs.
    // Raw bindings only sync cache-owned twins. Use SyncPinnedTwins when
    // bindings can outlive the source wrapper.
    // If no transfer vector is supplied, the caller must retain the copy
    // operands through GPU completion.
    UINT SyncBoundTwins(
        ID3D12Device* expectedDevice,
        ID3D12GraphicsCommandList* desktopList,
        UINT64 recGen,
        ID3D12Resource* const* boundTwinResources,
        UINT boundTwinCount,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* outTransferResources,
        ID3D12Resource* const* excludedResources = nullptr,
        UINT excludedCount = 0u,
        StateLookupFn stateLookupFn = nullptr,
        void* stateLookupCtx = nullptr,
        RetainExtraFn retainExtraFn = nullptr,
        void* retainExtraCtx = nullptr) noexcept;

    // Use references obtained from the descriptor records or table lease.
    // The recording's transfer resources keep the copy operands alive.
    UINT SyncPinnedTwins(
        ID3D12Device* expectedDevice,
        ID3D12GraphicsCommandList* desktopList,
        UINT64 recGen,
        std::span<const Microsoft::WRL::ComPtr<ID3D12Resource>> boundTwins,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& transferResources,
        ID3D12Resource* const* excludedResources = nullptr,
        UINT excludedCount = 0u,
        StateLookupFn stateLookupFn = nullptr,
        void* stateLookupCtx = nullptr,
        RetainExtraFn retainExtraFn = nullptr,
        void* retainExtraCtx = nullptr) noexcept;

private:
    static uint64_t PointerBloomBits(const ID3D12Resource* ptr) noexcept
    {
        uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr)) >> 4u;
        x ^= x >> 33u;
        x *= 0xFF51AFD7ED558CCDull;
        x ^= x >> 33u;
        const uint32_t b0 = static_cast<uint32_t>(x & 63u);
        const uint32_t b1 = static_cast<uint32_t>((x >> 11u) & 63u);
        return (1ull << b0) | (1ull << b1);
    }

    struct TwinEntry {
        ID3D12Device* device = nullptr;
        Microsoft::WRL::ComPtr<ID3D12Resource> sourceNative;
        D3D12_RESOURCE_DESC srcDesc{};
        D3D12_RESOURCE_DESC twinDesc{};
        UINT64 totalStagingBytes = 0ull;
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> sourceFootprints;
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> twinFootprints;
        SRWLOCK stagingInitLock = SRWLOCK_INIT;
        Microsoft::WRL::ComPtr<ID3D12Resource> stagingBufferDirect;
        Microsoft::WRL::ComPtr<ID3D12Resource> stagingBufferCompute;
        std::atomic<bool> stagingReadyDirect{false};
        std::atomic<bool> stagingReadyCompute{false};
        std::atomic<UINT64> writeEpoch{1ull};
        UINT64 identity = 0ull;
        bool cacheOwned = false; // Guarded by lock_.
    };

    class TwinLifetimeTag;

    struct CachedTwin {
        TwinEntry* entry = nullptr;
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    };

    struct SourceTwins {
        std::vector<CachedTwin> cached;
        std::vector<TwinEntry*> live;
    };

    struct SyncedTwinRecord {
        UINT64 identity = 0ull;
        UINT64 syncedEpoch = 0ull;
    };

    struct OpenListSyncState {
        UINT64 recGen = 0ull;
        std::unordered_map<const ID3D12Resource*, SyncedTwinRecord> synced;
    };

    struct alignas(64) ListSyncShard {
        mutable SRWLOCK lock = SRWLOCK_INIT;
        std::unordered_map<const ID3D12GraphicsCommandList*, OpenListSyncState> lists;
    };

    const CachedTwin* FindCachedTwinLocked(
        ID3D12Device* device, ID3D12Resource* source, DXGI_FORMAT format) const noexcept;
    void OnTwinDestroyed(const ID3D12Resource* twin, const TwinEntry& entry) noexcept;
    UINT SyncTwins(
        ID3D12Device* expectedDevice,
        ID3D12GraphicsCommandList* desktopList,
        UINT64 recGen,
        std::span<ID3D12Resource* const> rawTwins,
        std::span<const Microsoft::WRL::ComPtr<ID3D12Resource>> pinnedTwins,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* outTransferResources,
        ID3D12Resource* const* excludedResources,
        UINT excludedCount,
        StateLookupFn stateLookupFn,
        void* stateLookupCtx,
        RetainExtraFn retainExtraFn,
        void* retainExtraCtx) noexcept;

    mutable SRWLOCK lock_ = SRWLOCK_INIT;
    std::unordered_map<const ID3D12Resource*, SourceTwins> sourceToTwins_;
    // The native twin owns its entry through private data. The cache owns the
    // twin only until OnSourceDestroyed. The reverse index never owns either.
    std::unordered_map<const ID3D12Resource*, TwinEntry*> twinToEntry_;
    std::array<ListSyncShard, kListShardCount> listShards_{};
    std::atomic<UINT64> creationEpoch_{0ull};
    std::atomic<UINT64> writeEpoch_{0ull};
    std::atomic<uint64_t> twinBloomMask_{0ull};
    std::atomic<uint64_t> sourceBloomMask_{0ull};
    std::atomic<UINT64> aliasTwinCreated_{0ull};
    std::atomic<UINT64> aliasTwinCopied_{0ull};
    std::atomic<UINT64> aliasTwinSkippedClean_{0ull};
    std::atomic<UINT64> aliasTwinSkippedUnsupported_{0ull};
    UINT32 pairSampleCount_ = 0u;
    std::array<CrossFormatAliasTwinPairSample, 16u> pairSamples_{};
};
#pragma warning(pop)

} // namespace pc_compat::srv_backing
