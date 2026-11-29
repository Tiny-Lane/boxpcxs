#pragma once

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
    switch (static_cast<UINT>(format)) {
    case 116u: // kScarlettDxgiFormatR10G10B10_7E3_A2_FLOAT
    case 117u: // kScarlettDxgiFormatR10G10B10_6E4_A2_FLOAT
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case 118u: // kScarlettDxgiFormatD16_UNORM_S8_UINT
    case 119u: // kScarlettDxgiFormatR16_UNORM_X8_TYPELESS
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case 120u: // kScarlettDxgiFormatX16_TYPELESS_G8_UINT
        return DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    default:
        return format;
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

inline void BuildTextureSrvDesc(const D3D12_RESOURCE_DESC& nativeDesc, DXGI_FORMAT fmt,
                                D3D12_SRV_DIMENSION reqDim, UINT mapping,
                                UINT reqMostDetailedMip, UINT reqMipLevels,
                                UINT reqField18, UINT reqField1C,
                                const std::byte* rawViewBuf,
                                D3D12_SHADER_RESOURCE_VIEW_DESC& outDesc,
                                DXGI_FORMAT originalDesiredFmt = DXGI_FORMAT_UNKNOWN) noexcept
{
    outDesc = {};
    outDesc.Format = fmt;
    // R9G9B9E5 has no alpha channel on console (reads 1.0); force W=1 when backed by RGBA16F.
    if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT &&
        originalDesiredFmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
        ((mapping >> 9u) & 0x7u) == D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3) {
        mapping = (mapping & ~(0x7u << 9u)) |
            (static_cast<UINT>(D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1) << 9u);
    }
    outDesc.Shader4ComponentMapping = mapping;

    const UINT nativeMips = nativeDesc.MipLevels ? static_cast<UINT>(nativeDesc.MipLevels) : 1u;
    const UINT nativeArray = nativeDesc.DepthOrArraySize ? static_cast<UINT>(nativeDesc.DepthOrArraySize) : 1u;
    const UINT mostDetailedMip = reqMostDetailedMip < nativeMips ? reqMostDetailedMip : 0u;
    const UINT remainingMips = nativeMips - mostDetailedMip;
    const UINT mipLevels = (reqMipLevels == UINT(-1) || reqMipLevels == 0u || reqMipLevels > remainingMips)
        ? remainingMips
        : reqMipLevels;
    const UINT planeSlice = StencilPlaneSlice(fmt);

    // Normalize view dimension against native sample count & array capacity.
    D3D12_SRV_DIMENSION dim = reqDim;
    const bool isMsaa = nativeDesc.SampleDesc.Count > 1u;
    if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        dim = (reqDim == D3D12_SRV_DIMENSION_TEXTURE1DARRAY)
            ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY
            : D3D12_SRV_DIMENSION_TEXTURE1D;
    } else if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        dim = D3D12_SRV_DIMENSION_TEXTURE3D;
    } else {
        if (isMsaa) {
            dim = (reqDim == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY || reqDim == D3D12_SRV_DIMENSION_TEXTURE2DARRAY)
                ? D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY
                : D3D12_SRV_DIMENSION_TEXTURE2DMS;
        } else {
            if (reqDim == D3D12_SRV_DIMENSION_TEXTURE2DMS) {
                dim = D3D12_SRV_DIMENSION_TEXTURE2D;
            } else if (reqDim == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY) {
                dim = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            } else if ((reqDim == D3D12_SRV_DIMENSION_TEXTURECUBE ||
                        reqDim == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY) &&
                       (nativeArray < 6u || nativeDesc.Width != nativeDesc.Height)) {
                dim = (nativeArray > 1u) ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
            }
        }
    }

    outDesc.ViewDimension = dim;
    switch (dim) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
        outDesc.Texture1D.MostDetailedMip = mostDetailedMip;
        outDesc.Texture1D.MipLevels = mipLevels;
        outDesc.Texture1D.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x18)) : 0.0f;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
        const UINT firstSlice = reqField18 < nativeArray ? reqField18 : 0u;
        const UINT maxSlices = nativeArray - firstSlice;
        const UINT arraySize = (reqField1C == 0u || reqField1C > maxSlices) ? maxSlices : reqField1C;
        outDesc.Texture1DArray.MostDetailedMip = mostDetailedMip;
        outDesc.Texture1DArray.MipLevels = mipLevels;
        outDesc.Texture1DArray.FirstArraySlice = firstSlice;
        outDesc.Texture1DArray.ArraySize = arraySize;
        outDesc.Texture1DArray.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x20)) : 0.0f;
        break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2D:
        outDesc.Texture2D.MostDetailedMip = mostDetailedMip;
        outDesc.Texture2D.MipLevels = mipLevels;
        outDesc.Texture2D.PlaneSlice = planeSlice;
        outDesc.Texture2D.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x1C)) : 0.0f;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
        const UINT firstSlice = reqField18 < nativeArray ? reqField18 : 0u;
        const UINT maxSlices = nativeArray - firstSlice;
        const UINT arraySize = (reqField1C == 0u || reqField1C > maxSlices) ? maxSlices : reqField1C;
        outDesc.Texture2DArray.MostDetailedMip = mostDetailedMip;
        outDesc.Texture2DArray.MipLevels = mipLevels;
        outDesc.Texture2DArray.FirstArraySlice = firstSlice;
        outDesc.Texture2DArray.ArraySize = arraySize;
        outDesc.Texture2DArray.PlaneSlice = planeSlice;
        outDesc.Texture2DArray.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x24)) : 0.0f;
        break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DMS:
        outDesc.Texture2DMS.UnusedField_NothingToDefine = 0u;
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: {
        const UINT firstSlice = reqMostDetailedMip < nativeArray ? reqMostDetailedMip : 0u;
        const UINT maxSlices = nativeArray - firstSlice;
        const UINT arraySize = (reqMipLevels == 0u || reqMipLevels > maxSlices) ? maxSlices : reqMipLevels;
        outDesc.Texture2DMSArray.FirstArraySlice = firstSlice;
        outDesc.Texture2DMSArray.ArraySize = arraySize;
        break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE3D:
        outDesc.Texture3D.MostDetailedMip = mostDetailedMip;
        outDesc.Texture3D.MipLevels = mipLevels;
        outDesc.Texture3D.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x18)) : 0.0f;
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
        outDesc.TextureCube.MostDetailedMip = mostDetailedMip;
        outDesc.TextureCube.MipLevels = mipLevels;
        outDesc.TextureCube.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x18)) : 0.0f;
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
        const UINT firstFace = (reqField18 + 6u <= nativeArray) ? reqField18 : 0u;
        const UINT maxCubes = (nativeArray - firstFace) / 6u;
        const UINT numCubes = (reqField1C == 0u || reqField1C > maxCubes) ? (std::max)(1u, maxCubes) : reqField1C;
        outDesc.TextureCubeArray.MostDetailedMip = mostDetailedMip;
        outDesc.TextureCubeArray.MipLevels = mipLevels;
        outDesc.TextureCubeArray.First2DArrayFace = firstFace;
        outDesc.TextureCubeArray.NumCubes = numCubes;
        outDesc.TextureCubeArray.ResourceMinLODClamp = rawViewBuf ? SanitizeMinLod(ReadF32(rawViewBuf, 0x20)) : 0.0f;
        break;
    }
    default:
        break;
    }
}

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
    UINT32 pairSampleCount = 0u;
    std::array<CrossFormatAliasTwinPairSample, 16u> pairSamples{};
};

// Thread-safe registry of GPU cross-format alias twins (e.g., R32_UINT / R32_TYPELESS
// UAV textures sampled via R9G9B9E5_SHAREDEXP SRV at the exact same Xbox GPU address).
// Copies bits purely in VRAM via a reusable DEFAULT-heap staging buffer using
// CopyTextureRegion across all mips and slices / 3D volume depth (0 Debug Layer errors).
#pragma warning(push)
#pragma warning(disable : 4324) // Intentional 64-byte cache-line alignment for per-list sync shards.
class CrossFormatAliasTwinRegistry final {
public:
    static constexpr size_t kMaxTwins = 256u;
    static constexpr UINT kMaxSubresources = 256u;
    static constexpr UINT64 kMaxStagingBytes = 64ull * 1024ull * 1024ull;
    static constexpr size_t kListShardCount = 64u;
    static constexpr size_t kMaxListsPerShard = 128u;

    static CrossFormatAliasTwinRegistry& Instance() noexcept
    {
        static auto* s_inst = new CrossFormatAliasTwinRegistry();
        return *s_inst;
    }

    bool HasActiveTwins() const noexcept
    {
        return activeTwinCount_.load(std::memory_order_relaxed) != 0u;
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
        if (!res || activeTwinCount_.load(std::memory_order_relaxed) == 0u) {
            return false;
        }
        const uint64_t bits = PointerBloomBits(res);
        return (twinBloomMask_.load(std::memory_order_acquire) & bits) == bits;
    }

    bool MayBeTrackedSource(const ID3D12Resource* res) const noexcept
    {
        if (!res || activeTwinCount_.load(std::memory_order_relaxed) == 0u) {
            return false;
        }
        const uint64_t bits = PointerBloomBits(res);
        return (sourceBloomMask_.load(std::memory_order_acquire) & bits) == bits;
    }

    bool IsTrackedTwin(const ID3D12Resource* res) const noexcept
    {
        if (!MayBeTrackedTwin(res)) {
            return false;
        }
        AcquireSRWLockShared(&lock_);
        const bool found = (twinToEntry_.find(res) != twinToEntry_.end());
        ReleaseSRWLockShared(&lock_);
        return found;
    }

    bool IsTrackedSource(const ID3D12Resource* res) const noexcept
    {
        if (!MayBeTrackedSource(res)) {
            return false;
        }
        AcquireSRWLockShared(&lock_);
        const auto it = sourceToTwins_.find(res);
        const bool found = (it != sourceToTwins_.end() && !it->second.empty());
        ReleaseSRWLockShared(&lock_);
        return found;
    }

    CrossFormatAliasTwinStats GetStats() const noexcept
    {
        CrossFormatAliasTwinStats s{};
        s.created = aliasTwinCreated_.load(std::memory_order_relaxed);
        s.copied = aliasTwinCopied_.load(std::memory_order_relaxed);
        s.skippedClean = aliasTwinSkippedClean_.load(std::memory_order_relaxed);
        AcquireSRWLockShared(&lock_);
        s.pairSampleCount = pairSampleCount_;
        for (UINT32 i = 0u; i < pairSampleCount_ && i < s.pairSamples.size(); ++i) {
            s.pairSamples[i] = pairSamples_[i];
        }
        ReleaseSRWLockShared(&lock_);
        return s;
    }

    bool GetOrCreateTwin(
        ID3D12Device* device,
        ID3D12Resource* srcNative,
        const D3D12_RESOURCE_DESC& srcDesc,
        DXGI_FORMAT desiredFmt,
        Microsoft::WRL::ComPtr<ID3D12Resource>& outTwin,
        D3D12_RESOURCE_DESC& outTwinDesc) noexcept
    {
        outTwin.Reset();
        outTwinDesc = {};
        if (!device || !srcNative || desiredFmt == DXGI_FORMAT_UNKNOWN) {
            return false;
        }
        if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
            srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
            srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
            return false;
        }
        if (srcDesc.SampleDesc.Count > 1u || srcDesc.Width == 0ull || srcDesc.Height == 0u) {
            return false;
        }
        const TwinKey key{device, srcNative, desiredFmt};
        {
            AcquireSRWLockShared(&lock_);
            const auto it = twins_.find(key);
            if (it != twins_.end() && it->second &&
                DescMatchesGeometry(it->second->srcDesc, srcDesc)) {
                it->second->lastUsedSeq.store(
                    useSeq_.fetch_add(1ull, std::memory_order_relaxed) + 1ull,
                    std::memory_order_relaxed);
                outTwin = it->second->twinResource;
                outTwinDesc = it->second->twinDesc;
                ReleaseSRWLockShared(&lock_);
                return outTwin != nullptr;
            }
            ReleaseSRWLockShared(&lock_);
        }

        D3D12_HEAP_PROPERTIES srcHeap{};
        if (SUCCEEDED(srcNative->GetHeapProperties(&srcHeap, nullptr)) &&
            (srcHeap.Type == D3D12_HEAP_TYPE_UPLOAD || srcHeap.Type == D3D12_HEAP_TYPE_READBACK)) {
            return false;
        }

        // Prefer bit-exact unsigned integer footprint formats for typeless sources
        // (e.g. R32_TYPELESS -> R32_UINT instead of R32_FLOAT) so packed R9G9B9E5
        // bit patterns whose upper bits resemble float sNaNs are copied verbatim.
        auto selectBitExactTypelessCopyFmt = [](DXGI_FORMAT fmt) noexcept -> DXGI_FORMAT {
            switch (fmt) {
            case DXGI_FORMAT_R32_TYPELESS:            return DXGI_FORMAT_R32_UINT;
            case DXGI_FORMAT_R32G32_TYPELESS:         return DXGI_FORMAT_R32G32_UINT;
            case DXGI_FORMAT_R32G32B32A32_TYPELESS:   return DXGI_FORMAT_R32G32B32A32_UINT;
            case DXGI_FORMAT_R16_TYPELESS:            return DXGI_FORMAT_R16_UINT;
            case DXGI_FORMAT_R16G16_TYPELESS:         return DXGI_FORMAT_R16G16_UINT;
            case DXGI_FORMAT_R16G16B16A16_TYPELESS:   return DXGI_FORMAT_R16G16B16A16_UINT;
            case DXGI_FORMAT_R8_TYPELESS:             return DXGI_FORMAT_R8_UINT;
            case DXGI_FORMAT_R8G8_TYPELESS:           return DXGI_FORMAT_R8G8_UINT;
            case DXGI_FORMAT_R8G8B8A8_TYPELESS:       return DXGI_FORMAT_R8G8B8A8_UINT;
            default:                                  return DefaultTypedSrvForTypeless(fmt);
            }
        };
        const DXGI_FORMAT srcCopyFmt = IsTypelessFormat(srcDesc.Format)
            ? selectBitExactTypelessCopyFmt(srcDesc.Format)
            : srcDesc.Format;
        if (srcCopyFmt == DXGI_FORMAT_UNKNOWN || IsTypelessFormat(srcCopyFmt) ||
            IsTypelessFormat(desiredFmt)) {
            return false;
        }
        const UINT mipLevels = srcDesc.MipLevels ? static_cast<UINT>(srcDesc.MipLevels) : 1u;
        const UINT depthOrArray = srcDesc.DepthOrArraySize ? static_cast<UINT>(srcDesc.DepthOrArraySize) : 1u;
        const UINT totalSubresources = (srcDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
            ? mipLevels
            : (mipLevels * depthOrArray);
        if (totalSubresources == 0u || totalSubresources > kMaxSubresources) {
            return false;
        }

        D3D12_RESOURCE_DESC twinDesc = srcDesc;
        twinDesc.Alignment = 0ull;
        twinDesc.Format = desiredFmt;
        twinDesc.SampleDesc = {1u, 0u};
        twinDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        twinDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

        D3D12_RESOURCE_DESC srcCopyDesc = srcDesc;
        srcCopyDesc.Alignment = 0ull;
        srcCopyDesc.Format = srcCopyFmt;
        srcCopyDesc.SampleDesc = {1u, 0u};
        srcCopyDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        srcCopyDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> srcFootprints;
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
        try {
            srcFootprints.resize(totalSubresources);
            footprints.resize(totalSubresources);
        } catch (...) {
            return false;
        }
        UINT64 srcTotalBytes = 0ull;
        UINT64 totalBytes = 0ull;
        device->GetCopyableFootprints(
            &srcCopyDesc, 0u, totalSubresources, 0ull, srcFootprints.data(), nullptr, nullptr, &srcTotalBytes);
        device->GetCopyableFootprints(
            &twinDesc, 0u, totalSubresources, 0ull, footprints.data(), nullptr, nullptr, &totalBytes);
        if (totalBytes == 0ull || totalBytes == UINT64_MAX || totalBytes > kMaxStagingBytes ||
            srcTotalBytes != totalBytes) {
            return false;
        }
        for (UINT sub = 0u; sub < totalSubresources; ++sub) {
            const auto& a = srcFootprints[sub];
            const auto& b = footprints[sub];
            if (a.Offset != b.Offset ||
                a.Footprint.Width != b.Footprint.Width ||
                a.Footprint.Height != b.Footprint.Height ||
                a.Footprint.Depth != b.Footprint.Depth ||
                a.Footprint.RowPitch != b.Footprint.RowPitch) {
                return false;
            }
        }
        const D3D12_HEAP_PROPERTIES defaultHeap{
            D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        Microsoft::WRL::ComPtr<ID3D12Resource> createdTwin;
        if (FAILED(device->CreateCommittedResource(
                &defaultHeap, D3D12_HEAP_FLAG_NONE, &twinDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(createdTwin.GetAddressOf()))) ||
            !createdTwin) {
            return false;
        }

        std::shared_ptr<TwinEntry> entry;
        try {
            entry = std::make_shared<TwinEntry>();
            entry->device = device;
            entry->sourceNative = srcNative;
            entry->twinResource = createdTwin;
            entry->srcDesc = srcDesc;
            entry->twinDesc = createdTwin->GetDesc();
            entry->srcCopyFmt = srcCopyFmt;
            entry->dstCopyFmt = desiredFmt;
            entry->totalSubresources = totalSubresources;
            entry->totalStagingBytes = totalBytes;
            entry->footprints = std::move(footprints);
            entry->lastUsedSeq.store(
                useSeq_.fetch_add(1ull, std::memory_order_relaxed) + 1ull,
                std::memory_order_relaxed);
        } catch (...) {
            return false;
        }

        std::shared_ptr<TwinEntry> evicted;
        AcquireSRWLockExclusive(&lock_);
        const auto it = twins_.find(key);
        if (it != twins_.end() && it->second &&
            DescMatchesGeometry(it->second->srcDesc, srcDesc)) {
            outTwin = it->second->twinResource;
            outTwinDesc = it->second->twinDesc;
            ReleaseSRWLockExclusive(&lock_);
            return outTwin != nullptr;
        }
        bool insertedTwin = false;
        bool insertedList = false;
        bool insertedSource = false;
        bool insertedTwinMap = false;
        try {
            if (it != twins_.end()) {
                evicted = std::move(it->second);
                RemoveEntryFromIndicesLocked(evicted.get());
                twins_.erase(it);
            } else if (twins_.size() >= kMaxTwins) {
                evicted = EvictOldestLocked();
            }
            twins_.emplace(key, entry);
            insertedTwin = true;
            twinList_.push_back(entry);
            insertedList = true;
            sourceToTwins_[srcNative].push_back(entry.get());
            insertedSource = true;
            twinToEntry_.emplace(entry->twinResource.Get(), entry);
            insertedTwinMap = true;
            RebuildBloomMasksLocked();
            activeTwinCount_.store(static_cast<UINT32>(twinList_.size()), std::memory_order_release);
            creationEpoch_.fetch_add(1ull, std::memory_order_release);
            aliasTwinCreated_.fetch_add(1ull, std::memory_order_relaxed);
            const UINT32 sf = static_cast<UINT32>(srcCopyFmt);
            const UINT32 df = static_cast<UINT32>(desiredFmt);
            const UINT32 sw = static_cast<UINT32>((std::min)(srcDesc.Width, UINT64{UINT32_MAX}));
            const UINT32 sh = srcDesc.Height;
            bool recordedPair = false;
            for (UINT32 pi = 0u; pi < pairSampleCount_; ++pi) {
                if (pairSamples_[pi].srcFmt == sf && pairSamples_[pi].dstFmt == df &&
                    pairSamples_[pi].width == sw && pairSamples_[pi].height == sh) {
                    ++pairSamples_[pi].count;
                    recordedPair = true;
                    break;
                }
            }
            if (!recordedPair && pairSampleCount_ < pairSamples_.size()) {
                pairSamples_[pairSampleCount_++] =
                    CrossFormatAliasTwinPairSample{sf, df, sw, sh, 1u};
            }
            outTwin = entry->twinResource;
            outTwinDesc = entry->twinDesc;
        } catch (...) {
            if (insertedTwinMap) {
                twinToEntry_.erase(entry->twinResource.Get());
            }
            if (insertedSource) {
                auto sIt = sourceToTwins_.find(srcNative);
                if (sIt != sourceToTwins_.end()) {
                    auto& vec = sIt->second;
                    vec.erase(std::remove(vec.begin(), vec.end(), entry.get()), vec.end());
                    if (vec.empty()) {
                        sourceToTwins_.erase(sIt);
                    }
                }
            }
            if (insertedList && !twinList_.empty() && twinList_.back().get() == entry.get()) {
                twinList_.pop_back();
            }
            if (insertedTwin) {
                twins_.erase(key);
            }
            RebuildBloomMasksLocked();
            activeTwinCount_.store(static_cast<UINT32>(twinList_.size()), std::memory_order_release);
            creationEpoch_.fetch_add(1ull, std::memory_order_release);
            ReleaseSRWLockExclusive(&lock_);
            return false;
        }
        ReleaseSRWLockExclusive(&lock_);
        return outTwin != nullptr;
    }

    void MarkSourceWritten(ID3D12Resource* srcNative) noexcept
    {
        if (!MayBeTrackedSource(srcNative)) {
            return;
        }
        AcquireSRWLockShared(&lock_);
        const auto it = sourceToTwins_.find(srcNative);
        if (it != sourceToTwins_.end() && !it->second.empty()) {
            for (TwinEntry* e : it->second) {
                if (e) {
                    e->writeEpoch.fetch_add(1ull, std::memory_order_release);
                }
            }
            writeEpoch_.fetch_add(1ull, std::memory_order_release);
        }
        ReleaseSRWLockShared(&lock_);
    }

    // Marks all active tracked alias sources as potentially written. Used when a
    // compute dispatch writes via untracked/bindless/indirect UAVs (global UAV
    // barrier) so subsequent same-list reads of R9G9B9E5 twins do not clean-skip.
    void MarkAllActiveSourcesWritten() noexcept
    {
        if (activeTwinCount_.load(std::memory_order_relaxed) == 0u) {
            return;
        }
        AcquireSRWLockShared(&lock_);
        if (!twinList_.empty()) {
            for (const auto& entry : twinList_) {
                if (entry) {
                    entry->writeEpoch.fetch_add(1ull, std::memory_order_release);
                }
            }
            writeEpoch_.fetch_add(1ull, std::memory_order_release);
        }
        ReleaseSRWLockShared(&lock_);
    }

    void OnCommandListClosing(ID3D12GraphicsCommandList* desktopList, UINT64 recGen) noexcept
    {
        if (!desktopList || openListCount_.load(std::memory_order_acquire) == 0u) {
            return;
        }
        auto& shard = listShards_[ListShardIndex(desktopList)];
        if (shard.count.load(std::memory_order_acquire) == 0u) {
            return;
        }
        std::vector<SyncedTwinRecord> releasedSynced;
        {
            SrwExclusiveGuard shardGuard(shard.lock);
            for (size_t i = 0u; i < shard.lists.size(); ++i) {
                if (shard.lists[i].list == desktopList && shard.lists[i].recGen == recGen) {
                    releasedSynced = std::move(shard.lists[i].synced);
                    if (i + 1u < shard.lists.size()) {
                        shard.lists[i] = std::move(shard.lists.back());
                    }
                    shard.lists.pop_back();
                    shard.count.store(static_cast<UINT32>(shard.lists.size()), std::memory_order_release);
                    openListCount_.fetch_sub(1u, std::memory_order_relaxed);
                    break;
                }
            }
        }
    }

    using StateLookupFn = D3D12_RESOURCE_STATES (*)(void* ctx, ID3D12Resource* res) noexcept;
    using RetainExtraFn = void (*)(void* ctx, IUnknown* obj) noexcept;

    // Syncs ONLY the exact twin resources referenced as SRVs by the upcoming draw/dispatch,
    // deduplicated per open command list recording generation (and re-synced within the same
    // list if MarkSourceWritten advances writeEpoch). Cross-list skipping is intentionally
    // avoided because Close() order does not match GPU execution order and some GPU writers
    // (e.g. bindless UAVs / ClearUAV) may not advance writeEpoch.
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
        void* retainExtraCtx = nullptr) noexcept
    {
        if (!desktopList || !boundTwinResources || boundTwinCount == 0u ||
            activeTwinCount_.load(std::memory_order_relaxed) == 0u) {
            return 0u;
        }
        const D3D12_COMMAND_LIST_TYPE listType = desktopList->GetType();
        if (listType == D3D12_COMMAND_LIST_TYPE_COPY) {
            return 0u;
        }
        const bool isComputeQueue = (listType == D3D12_COMMAND_LIST_TYPE_COMPUTE);
        constexpr size_t kMaxSyncBatch = 64u;
        std::array<ID3D12Resource*, kMaxSyncBatch> uniqueTwins{};
        UINT uniqueCount = 0u;
        for (UINT i = 0u; i < boundTwinCount; ++i) {
            ID3D12Resource* const cand = boundTwinResources[i];
            if (!MayBeTrackedTwin(cand)) {
                continue;
            }
            bool dup = false;
            for (UINT u = 0u; u < uniqueCount; ++u) {
                if (uniqueTwins[u] == cand) {
                    dup = true;
                    break;
                }
            }
            if (!dup && uniqueCount < uniqueTwins.size()) {
                uniqueTwins[uniqueCount++] = cand;
            }
        }
        if (uniqueCount == 0u) {
            return 0u;
        }

        // For Compute dispatches (stateLookupFn == nullptr), excludedResources lists
        // UAVs bound to the upcoming dispatch. Self-aliased compute passes (e.g.
        // reading mip k via R9G9B9E5 SRV while writing mip k+1 via R32_UINT UAV)
        // MUST still copy srcRes -> twinRes BEFORE Dispatch() and restore srcRes to
        // COMMON; srcRes and twinRes are distinct D3D12 resources. Only exclude
        // active Graphics RTV/DSV targets (stateLookupFn != nullptr).
        const bool applySourceExclusion =
            (stateLookupFn != nullptr && excludedResources != nullptr && excludedCount > 0u);
        const auto isExcludedSource = [&](ID3D12Resource* srcPtr) noexcept -> bool {
            if (!applySourceExclusion) {
                return false;
            }
            for (UINT xi = 0u; xi < excludedCount; ++xi) {
                if (excludedResources[xi] == srcPtr) {
                    return true;
                }
            }
            return false;
        };

        const size_t shardIdx = ListShardIndex(desktopList);
        auto& shard = listShards_[shardIdx];
        uint64_t resolvedMask = 0ull;
        UINT64 skippedCleanLocal = 0ull;

        // Fast path: check this open command list's synced twins under only its
        // 1-of-64 shard shared lock (no global lock_, no hash maps, no shared_ptr
        // refcount churn, and no COM calls on clean-skip hits).
        if (shard.count.load(std::memory_order_acquire) != 0u) {
            SrwSharedGuard shardGuard(shard.lock);
            for (const auto& openList : shard.lists) {
                if (openList.list != desktopList || openList.recGen != recGen) {
                    continue;
                }
                for (UINT ui = 0u; ui < uniqueCount; ++ui) {
                    ID3D12Resource* const cand = uniqueTwins[ui];
                    for (const auto& rec : openList.synced) {
                        if (rec.twinKey != cand || !rec.entry ||
                            rec.entry->evicted.load(std::memory_order_acquire)) {
                            continue;
                        }
                        if (isExcludedSource(rec.entry->sourceNative.Get())) {
                            resolvedMask |= (1ull << ui);
                        } else if ((!expectedDevice || rec.entry->device == expectedDevice) &&
                                   rec.entry->writeEpoch.load(std::memory_order_acquire) <= rec.syncedEpoch) {
                            resolvedMask |= (1ull << ui);
                            ++skippedCleanLocal;
                        }
                        break;
                    }
                }
                break;
            }
        }
        const uint64_t allMask = (uniqueCount == kMaxSyncBatch) ? UINT64_MAX : ((1ull << uniqueCount) - 1ull);
        if (resolvedMask == allMask) {
            if (skippedCleanLocal > 0ull) {
                aliasTwinSkippedClean_.fetch_add(skippedCleanLocal, std::memory_order_relaxed);
            }
            return 0u;
        }

        Microsoft::WRL::ComPtr<ID3D12Device> devHold;
        ID3D12Device* dev = expectedDevice;
        if (!dev && SUCCEEDED(desktopList->GetDevice(IID_PPV_ARGS(devHold.GetAddressOf())))) {
            dev = devHold.Get();
        }
        if (!dev) {
            if (skippedCleanLocal > 0ull) {
                aliasTwinSkippedClean_.fetch_add(skippedCleanLocal, std::memory_order_relaxed);
            }
            return 0u;
        }

        struct PendingCopy {
            std::shared_ptr<TwinEntry> entry;
            UINT64 targetWriteEpoch = 0ull;
        };
        std::array<PendingCopy, kMaxSyncBatch> pending{};
        UINT pendingCount = 0u;

        AcquireSRWLockShared(&lock_);
        for (UINT ui = 0u; ui < uniqueCount; ++ui) {
            if ((resolvedMask & (1ull << ui)) != 0ull) {
                continue;
            }
            const auto mapIt = twinToEntry_.find(uniqueTwins[ui]);
            if (mapIt == twinToEntry_.end() || !mapIt->second) {
                continue;
            }
            const std::shared_ptr<TwinEntry>& ownedEntry = mapIt->second;
            TwinEntry* const rawEntry = ownedEntry.get();
            if (rawEntry->device != dev || !rawEntry->sourceNative || !rawEntry->twinResource) {
                continue;
            }
            if (isComputeQueue &&
                ((rawEntry->srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
                 rawEntry->srcDesc.SampleDesc.Count > 1u)) {
                continue;
            }
            if (isExcludedSource(rawEntry->sourceNative.Get())) {
                continue;
            }
            const UINT64 neededEpoch = rawEntry->writeEpoch.load(std::memory_order_acquire);
            if (pendingCount < pending.size()) {
                pending[pendingCount++] = PendingCopy{ownedEntry, neededEpoch};
            }
        }
        ReleaseSRWLockShared(&lock_);

        struct CommittedSync {
            ID3D12Resource* twinKey = nullptr;
            std::shared_ptr<TwinEntry> entry;
            UINT64 epoch = 0ull;
        };
        std::array<CommittedSync, kMaxSyncBatch> committed{};
        UINT copiedCount = 0u;
        for (UINT pi = 0u; pi < pendingCount; ++pi) {
            auto& item = pending[pi];
            TwinEntry* const e = item.entry.get();
            if (!e) {
                continue;
            }
            const UINT64 latestNeeded = e->writeEpoch.load(std::memory_order_acquire);
            const UINT64 targetEpoch = (latestNeeded > item.targetWriteEpoch)
                ? latestNeeded
                : item.targetWriteEpoch;

            // Use dedicated per-queue-type staging buffers so concurrent Direct and
            // Async Compute reads of the same alias twin never corrupt each other.
            auto& stagingReadyFlag = isComputeQueue ? e->stagingReadyCompute : e->stagingReadyDirect;
            auto& stagingBufRef = isComputeQueue ? e->stagingBufferCompute : e->stagingBufferDirect;
            if (!stagingReadyFlag.load(std::memory_order_acquire)) {
                SrwExclusiveGuard initGuard(e->stagingInitLock);
                if (!stagingBufRef) {
                    const D3D12_HEAP_PROPERTIES defaultHeap{
                        D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                    D3D12_RESOURCE_DESC bufDesc{};
                    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                    bufDesc.Alignment = 0ull;
                    bufDesc.Width = e->totalStagingBytes;
                    bufDesc.Height = 1u;
                    bufDesc.DepthOrArraySize = 1u;
                    bufDesc.MipLevels = 1u;
                    bufDesc.Format = DXGI_FORMAT_UNKNOWN;
                    bufDesc.SampleDesc = {1u, 0u};
                    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                    bufDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
                    Microsoft::WRL::ComPtr<ID3D12Resource> createdStaging;
                    if (SUCCEEDED(dev->CreateCommittedResource(
                            &defaultHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                            D3D12_RESOURCE_STATE_COMMON, nullptr,
                            IID_PPV_ARGS(createdStaging.GetAddressOf()))) &&
                        createdStaging) {
                        stagingBufRef = std::move(createdStaging);
                        stagingReadyFlag.store(true, std::memory_order_release);
                    }
                }
            }
            if (!stagingReadyFlag.load(std::memory_order_acquire)) {
                continue;
            }
            ID3D12Resource* const srcRes = e->sourceNative.Get();
            ID3D12Resource* const twinRes = e->twinResource.Get();
            ID3D12Resource* const stagingRes = stagingBufRef.Get();
            const D3D12_RESOURCE_STATES srcState = stateLookupFn
                ? stateLookupFn(stateLookupCtx, srcRes)
                : D3D12_RESOURCE_STATE_COMMON;
            if (outTransferResources) {
                if (!RetainTransferResourceUnique(*outTransferResources, e->sourceNative) ||
                    !RetainTransferResourceUnique(*outTransferResources, e->twinResource) ||
                    !RetainTransferResourceUnique(*outTransferResources, stagingBufRef)) {
                    continue;
                }
            }
            if (retainExtraFn) {
                retainExtraFn(retainExtraCtx, srcRes);
                retainExtraFn(retainExtraCtx, twinRes);
                retainExtraFn(retainExtraCtx, stagingRes);
            }

            // Flush any prior in-flight compute/pixel UAV writes to srcRes before copying
            // when srcState is COMMON (implicit decay/promotion). When srcState is
            // UNORDERED_ACCESS, the transition to COPY_SOURCE below flushes UAV writes.
            if ((e->srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0 &&
                srcState == D3D12_RESOURCE_STATE_COMMON) {
                D3D12_RESOURCE_BARRIER uavFlush{};
                uavFlush.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                uavFlush.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                uavFlush.UAV.pResource = srcRes;
                desktopList->ResourceBarrier(1u, &uavFlush);
            }
            D3D12_RESOURCE_BARRIER b1[2]{};
            UINT b1Count = 0u;
            if (srcState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                b1[b1Count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b1[b1Count].Transition = {
                    srcRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    srcState, D3D12_RESOURCE_STATE_COPY_SOURCE};
                ++b1Count;
            }
            b1[b1Count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b1[b1Count].Transition = {
                stagingRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
            ++b1Count;
            desktopList->ResourceBarrier(b1Count, b1);

            const UINT safeSubs = static_cast<UINT>((std::min)(
                static_cast<size_t>(e->totalSubresources), e->footprints.size()));
            for (UINT sub = 0u; sub < safeSubs; ++sub) {
                D3D12_TEXTURE_COPY_LOCATION srcLoc{};
                srcLoc.pResource = srcRes;
                srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                srcLoc.SubresourceIndex = sub;

                D3D12_TEXTURE_COPY_LOCATION dstLoc{};
                dstLoc.pResource = stagingRes;
                dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                dstLoc.PlacedFootprint = e->footprints[sub];
                dstLoc.PlacedFootprint.Footprint.Format = e->srcCopyFmt;

                desktopList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
            }

            D3D12_RESOURCE_BARRIER b2[3]{};
            UINT b2Count = 0u;
            b2[b2Count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b2[b2Count].Transition = {
                stagingRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
            ++b2Count;
            if (srcState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
                b2[b2Count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b2[b2Count].Transition = {
                    srcRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_COPY_SOURCE, srcState};
                ++b2Count;
            }
            b2[b2Count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b2[b2Count].Transition = {
                twinRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
            ++b2Count;
            desktopList->ResourceBarrier(b2Count, b2);

            for (UINT sub = 0u; sub < safeSubs; ++sub) {
                D3D12_TEXTURE_COPY_LOCATION srcLoc{};
                srcLoc.pResource = stagingRes;
                srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                srcLoc.PlacedFootprint = e->footprints[sub];

                D3D12_TEXTURE_COPY_LOCATION dstLoc{};
                dstLoc.pResource = twinRes;
                dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dstLoc.SubresourceIndex = sub;

                desktopList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
            }

            D3D12_RESOURCE_BARRIER b3[2]{};
            b3[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            // Restore a common state across independently recorded lists. SRV reads
            // implicitly promote from COMMON and can use COMMON as their next StateBefore.
            b3[0].Transition = {
                twinRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
            b3[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b3[1].Transition = {
                stagingRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON};
            desktopList->ResourceBarrier(2u, b3);

            e->lastUsedSeq.store(
                useSeq_.fetch_add(1ull, std::memory_order_relaxed) + 1ull,
                std::memory_order_relaxed);
            committed[copiedCount] = CommittedSync{twinRes, std::move(item.entry), targetEpoch};
            ++copiedCount;
        }

        if (copiedCount > 0u) {
            std::vector<SyncedTwinRecord> releasedListSynced;
            std::array<std::shared_ptr<TwinEntry>, kMaxSyncBatch> releasedEntries{};
            UINT releasedEntryCount = 0u;
            const UINT64 touchSeq = listTouchSeq_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            {
                SrwExclusiveGuard shardGuard(shard.lock);
                OpenListSyncState* targetState = nullptr;
                for (auto& openList : shard.lists) {
                    if (openList.list == desktopList) {
                        targetState = &openList;
                        if (openList.recGen != recGen) {
                            releasedListSynced = std::move(openList.synced);
                            openList.synced.clear();
                            openList.recGen = recGen;
                        }
                        openList.lastTouchSeq = touchSeq;
                        break;
                    }
                }
                if (!targetState) {
                    if (shard.lists.size() >= kMaxListsPerShard) {
                        size_t victimIdx = 0u;
                        UINT64 oldestTouch = shard.lists[0].lastTouchSeq;
                        for (size_t i = 1u; i < shard.lists.size(); ++i) {
                            if (shard.lists[i].lastTouchSeq < oldestTouch) {
                                oldestTouch = shard.lists[i].lastTouchSeq;
                                victimIdx = i;
                            }
                        }
                        releasedListSynced = std::move(shard.lists[victimIdx].synced);
                        shard.lists[victimIdx] = OpenListSyncState{desktopList, recGen, touchSeq, {}};
                        targetState = &shard.lists[victimIdx];
                    } else {
                        try {
                            shard.lists.push_back(OpenListSyncState{desktopList, recGen, touchSeq, {}});
                            targetState = &shard.lists.back();
                            shard.count.store(static_cast<UINT32>(shard.lists.size()), std::memory_order_release);
                            openListCount_.fetch_add(1u, std::memory_order_release);
                        } catch (...) {
                            targetState = nullptr;
                        }
                    }
                }
                if (targetState) {
                    for (UINT ci = 0u; ci < copiedCount; ++ci) {
                        bool updated = false;
                        for (auto& rec : targetState->synced) {
                            if (rec.twinKey == committed[ci].twinKey) {
                                if (rec.entry.get() != committed[ci].entry.get()) {
                                    if (releasedEntryCount < releasedEntries.size()) {
                                        releasedEntries[releasedEntryCount++] = std::move(rec.entry);
                                    }
                                    rec.entry = std::move(committed[ci].entry);
                                    rec.syncedEpoch = committed[ci].epoch;
                                } else if (committed[ci].epoch > rec.syncedEpoch) {
                                    rec.syncedEpoch = committed[ci].epoch;
                                }
                                updated = true;
                                break;
                            }
                        }
                        if (!updated) {
                            try {
                                targetState->synced.push_back(SyncedTwinRecord{
                                    committed[ci].twinKey, std::move(committed[ci].entry),
                                    committed[ci].epoch});
                            } catch (...) {
                            }
                        }
                    }
                }
            }
        }

        if (skippedCleanLocal > 0ull) {
            aliasTwinSkippedClean_.fetch_add(skippedCleanLocal, std::memory_order_relaxed);
        }
        if (copiedCount > 0u) {
            aliasTwinCopied_.fetch_add(copiedCount, std::memory_order_relaxed);
        }
        return copiedCount;
    }
private:
    struct SrwExclusiveGuard {
        SRWLOCK& lock;
        explicit SrwExclusiveGuard(SRWLOCK& l) noexcept : lock(l) { AcquireSRWLockExclusive(&lock); }
        ~SrwExclusiveGuard() noexcept { ReleaseSRWLockExclusive(&lock); }
        SrwExclusiveGuard(const SrwExclusiveGuard&) = delete;
        SrwExclusiveGuard& operator=(const SrwExclusiveGuard&) = delete;
    };

    struct SrwSharedGuard {
        SRWLOCK& lock;
        explicit SrwSharedGuard(SRWLOCK& l) noexcept : lock(l) { AcquireSRWLockShared(&lock); }
        ~SrwSharedGuard() noexcept { ReleaseSRWLockShared(&lock); }
        SrwSharedGuard(const SrwSharedGuard&) = delete;
        SrwSharedGuard& operator=(const SrwSharedGuard&) = delete;
    };

    static size_t ListShardIndex(const ID3D12GraphicsCommandList* ptr) noexcept
    {
        uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr)) >> 4u;
        x ^= x >> 33u;
        x *= 0xFF51AFD7ED558CCDull;
        x ^= x >> 33u;
        return static_cast<size_t>(x & (kListShardCount - 1u));
    }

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

    static bool RetainTransferResourceUnique(
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& vec,
        const Microsoft::WRL::ComPtr<ID3D12Resource>& res) noexcept
    {
        ID3D12Resource* const raw = res.Get();
        if (!raw) {
            return true;
        }
        const size_t n = vec.size();
        constexpr size_t kTailScanLimit = 128u;
        const size_t start = (n > kTailScanLimit) ? (n - kTailScanLimit) : 0u;
        for (size_t i = n; i > start; --i) {
            if (vec[i - 1u].Get() == raw) {
                return true;
            }
        }
        try {
            vec.push_back(res);
            return true;
        } catch (...) {
            return false;
        }
    }

    struct TwinKey {
        ID3D12Device* device = nullptr;
        ID3D12Resource* sourceNative = nullptr;
        DXGI_FORMAT desiredFmt = DXGI_FORMAT_UNKNOWN;
        bool operator==(const TwinKey& o) const noexcept = default;
    };

    struct TwinKeyHash {
        size_t operator()(const TwinKey& k) const noexcept
        {
            uint64_t h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(k.sourceNative)) * 0x9E3779B97F4A7C15ull;
            h ^= static_cast<uint64_t>(reinterpret_cast<uintptr_t>(k.device)) * 0xBF58476D1CE4E5B9ull;
            h ^= static_cast<uint64_t>(k.desiredFmt) * 0x94D049BB133111EBull;
            h ^= h >> 33u;
            return static_cast<size_t>(h);
        }
    };

    struct TwinEntry {
        ID3D12Device* device = nullptr;
        Microsoft::WRL::ComPtr<ID3D12Resource> sourceNative;
        Microsoft::WRL::ComPtr<ID3D12Resource> twinResource;
        D3D12_RESOURCE_DESC srcDesc{};
        D3D12_RESOURCE_DESC twinDesc{};
        DXGI_FORMAT srcCopyFmt = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT dstCopyFmt = DXGI_FORMAT_UNKNOWN;
        UINT totalSubresources = 0u;
        UINT64 totalStagingBytes = 0ull;
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
        SRWLOCK stagingInitLock = SRWLOCK_INIT;
        Microsoft::WRL::ComPtr<ID3D12Resource> stagingBufferDirect;
        Microsoft::WRL::ComPtr<ID3D12Resource> stagingBufferCompute;
        std::atomic<bool> stagingReadyDirect{false};
        std::atomic<bool> stagingReadyCompute{false};
        std::atomic<bool> evicted{false};
        std::atomic<UINT64> writeEpoch{1ull};
        std::atomic<UINT64> lastUsedSeq{0ull};
    };

    struct SyncedTwinRecord {
        ID3D12Resource* twinKey = nullptr;
        std::shared_ptr<TwinEntry> entry;
        UINT64 syncedEpoch = 0ull;
    };

    struct OpenListSyncState {
        const ID3D12GraphicsCommandList* list = nullptr;
        UINT64 recGen = 0ull;
        UINT64 lastTouchSeq = 0ull;
        std::vector<SyncedTwinRecord> synced;
    };

    struct alignas(64) ListSyncShard {
        mutable SRWLOCK lock = SRWLOCK_INIT;
        std::atomic<UINT32> count{0u};
        std::vector<OpenListSyncState> lists;
    };

    static bool DescMatchesGeometry(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) noexcept
    {
        return a.Dimension == b.Dimension &&
               a.Width == b.Width &&
               a.Height == b.Height &&
               a.DepthOrArraySize == b.DepthOrArraySize &&
               a.MipLevels == b.MipLevels &&
               a.Format == b.Format;
    }

    void RemoveEntryFromIndicesLocked(TwinEntry* target) noexcept
    {
        if (!target) {
            return;
        }
        target->evicted.store(true, std::memory_order_release);
        if (target->twinResource) {
            twinToEntry_.erase(target->twinResource.Get());
        }
        auto sIt = sourceToTwins_.find(target->sourceNative.Get());
        if (sIt != sourceToTwins_.end()) {
            auto& vec = sIt->second;
            vec.erase(std::remove(vec.begin(), vec.end(), target), vec.end());
            if (vec.empty()) {
                sourceToTwins_.erase(sIt);
            }
        }
        for (size_t i = 0u; i < twinList_.size(); ++i) {
            if (twinList_[i].get() == target) {
                twinList_[i] = std::move(twinList_.back());
                twinList_.pop_back();
                break;
            }
        }
    }

    void RebuildBloomMasksLocked() noexcept
    {
        uint64_t twinMask = 0ull;
        uint64_t srcMask = 0ull;
        for (const auto& e : twinList_) {
            if (!e) {
                continue;
            }
            if (e->twinResource) {
                twinMask |= PointerBloomBits(e->twinResource.Get());
            }
            if (e->sourceNative) {
                srcMask |= PointerBloomBits(e->sourceNative.Get());
            }
        }
        twinBloomMask_.store(twinMask, std::memory_order_release);
        sourceBloomMask_.store(srcMask, std::memory_order_release);
    }

    std::shared_ptr<TwinEntry> EvictOldestLocked() noexcept
    {
        if (twinList_.empty()) {
            return nullptr;
        }
        size_t oldestIdx = 0u;
        UINT64 oldestSeq = twinList_[0]->lastUsedSeq.load(std::memory_order_relaxed);
        for (size_t i = 1u; i < twinList_.size(); ++i) {
            const UINT64 s = twinList_[i]->lastUsedSeq.load(std::memory_order_relaxed);
            if (s < oldestSeq) {
                oldestSeq = s;
                oldestIdx = i;
            }
        }
        std::shared_ptr<TwinEntry> victim = twinList_[oldestIdx];
        if (victim) {
            const TwinKey k{victim->device, victim->sourceNative.Get(), victim->dstCopyFmt};
            RemoveEntryFromIndicesLocked(victim.get());
            twins_.erase(k);
        }
        return victim;
    }

    mutable SRWLOCK lock_ = SRWLOCK_INIT;
    std::unordered_map<TwinKey, std::shared_ptr<TwinEntry>, TwinKeyHash> twins_;
    std::vector<std::shared_ptr<TwinEntry>> twinList_;
    std::unordered_map<const ID3D12Resource*, std::vector<TwinEntry*>> sourceToTwins_;
    std::unordered_map<const ID3D12Resource*, std::shared_ptr<TwinEntry>> twinToEntry_;
    std::array<ListSyncShard, kListShardCount> listShards_{};
    std::atomic<UINT32> openListCount_{0u};
    std::atomic<UINT64> listTouchSeq_{0ull};
    std::atomic<UINT32> activeTwinCount_{0u};
    std::atomic<UINT64> creationEpoch_{0ull};
    std::atomic<UINT64> writeEpoch_{0ull};
    std::atomic<uint64_t> twinBloomMask_{0ull};
    std::atomic<uint64_t> sourceBloomMask_{0ull};
    std::atomic<UINT64> useSeq_{0ull};
    std::atomic<UINT64> aliasTwinCreated_{0ull};
    std::atomic<UINT64> aliasTwinCopied_{0ull};
    std::atomic<UINT64> aliasTwinSkippedClean_{0ull};
    UINT32 pairSampleCount_ = 0u;
    std::array<CrossFormatAliasTwinPairSample, 16u> pairSamples_{};
};
#pragma warning(pop)

} // namespace pc_compat::srv_backing
