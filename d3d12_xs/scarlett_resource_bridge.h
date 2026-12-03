#pragma once

#include <windows.h>
#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>
#include "scarlett_gpu_shared_memory.h"
#include "scarlett_vram_budget.h"
#include <atomic>
#include <bit>
#include <cmath>
#include <memory>
#include <new>
#include <utility>

namespace pc_compat {

inline constexpr SIZE_T kScarlettAddressPageBytes = 64 * 1024;

// Canonical DXGI format classification and mapping helpers shared across
// Resource Bridge, Resource Format Policy, SRV Backing, and View Reconcile.
inline constexpr bool IsDepthStencilDxgiFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_D16_UNORM:
        return true;
    default:
        return false;
    }
}

inline constexpr bool IsDepthStencilSrvViewFormat(DXGI_FORMAT format) noexcept
{
    return format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS ||
           format == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
           format == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS ||
           format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
}

inline constexpr bool IsStencilSrvViewFormat(DXGI_FORMAT format) noexcept
{
    return format == DXGI_FORMAT_X24_TYPELESS_G8_UINT ||
           format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
}

inline constexpr bool IsTypelessDxgiFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC7_TYPELESS:
        return true;
    default:
        return false;
    }
}

// True for the 22 typeless resource formats (excludes the 4 planar depth/stencil SRV view formats).
inline constexpr bool IsTypelessResourceFormat(DXGI_FORMAT format) noexcept
{
    return IsTypelessDxgiFormat(format) && !IsDepthStencilSrvViewFormat(format);
}

inline constexpr bool IsBlockCompressedDxgiFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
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

[[nodiscard]] inline constexpr bool IsMultiPlaneDxgiFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_NV12:
    case DXGI_FORMAT_420_OPAQUE:
    case DXGI_FORMAT_P010:
    case DXGI_FORMAT_P016:
        return true;
    default:
        return false;
    }
}

inline constexpr DXGI_FORMAT GetDxgiTypelessFamily(DXGI_FORMAT format) noexcept
{
    switch (format) {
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
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        return DXGI_FORMAT_R32G8X24_TYPELESS;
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
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
        return DXGI_FORMAT_R16G16_TYPELESS;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
        return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        return DXGI_FORMAT_R24G8_TYPELESS;
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
        return DXGI_FORMAT_R8G8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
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
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8X8_TYPELESS;
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
        return DXGI_FORMAT_BC1_TYPELESS;
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
        return DXGI_FORMAT_BC2_TYPELESS;
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
        return DXGI_FORMAT_BC3_TYPELESS;
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
        return DXGI_FORMAT_BC4_TYPELESS;
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
        return DXGI_FORMAT_BC5_TYPELESS;
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
        return DXGI_FORMAT_BC6H_TYPELESS;
    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        return DXGI_FORMAT_BC7_TYPELESS;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

inline constexpr UINT GetUncompressedDxgiFormatBytes(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_A8_UNORM:
        return 1u;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_D16_UNORM:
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
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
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
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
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

inline constexpr DXGI_FORMAT DefaultDsvFormatForTypeless(DXGI_FORMAT typelessFmt) noexcept
{
    switch (typelessFmt) {
    case DXGI_FORMAT_R32_TYPELESS:      return DXGI_FORMAT_D32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:      return DXGI_FORMAT_D16_UNORM;
    case DXGI_FORMAT_R24G8_TYPELESS:    return DXGI_FORMAT_D24_UNORM_S8_UINT;
    case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    default:                            return DXGI_FORMAT_UNKNOWN;
    }
}

inline constexpr DXGI_FORMAT DefaultTypedFormatForTypeless(DXGI_FORMAT typelessFmt) noexcept
{
    switch (typelessFmt) {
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
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:     return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_BC1_TYPELESS:          return DXGI_FORMAT_BC1_UNORM;
    case DXGI_FORMAT_BC2_TYPELESS:          return DXGI_FORMAT_BC2_UNORM;
    case DXGI_FORMAT_BC3_TYPELESS:          return DXGI_FORMAT_BC3_UNORM;
    case DXGI_FORMAT_BC4_TYPELESS:          return DXGI_FORMAT_BC4_UNORM;
    case DXGI_FORMAT_BC5_TYPELESS:          return DXGI_FORMAT_BC5_UNORM;
    case DXGI_FORMAT_BC6H_TYPELESS:         return DXGI_FORMAT_BC6H_UF16;
    case DXGI_FORMAT_BC7_TYPELESS:          return DXGI_FORMAT_BC7_UNORM;
    default:                                return DXGI_FORMAT_UNKNOWN;
    }
}

inline constexpr DXGI_FORMAT MapDepthFormatToSrvFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_D32_FLOAT:            return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_D16_UNORM:            return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:    return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    default:                               return format;
    }
}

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

// Host-side bounds for a registered CPU view. The owner keeps the allocation
// alive and synchronizes writes and protection changes while it is being read.
struct ScarlettAddressRange {
    UINT_PTR begin{};
    SIZE_T bytes{};
    const void* allocationBase{};
    bool mappedViews{};
};

namespace scarlett_resource_detail {

inline HRESULT CheckAddressSpan(
    UINT_PTR begin, SIZE_T bytes, ScarlettAddressRange& range) noexcept
{
    if (!begin || !bytes || bytes > UINTPTR_MAX - begin) {
        return E_INVALIDARG;
    }
    const UINT_PTR end = begin + bytes;
    for (UINT_PTR cursor = begin; cursor < end;) {
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(reinterpret_cast<const void*>(cursor), &region, sizeof(region)) ||
            (region.State != MEM_COMMIT && region.State != MEM_RESERVE)) {
            return E_INVALIDARG;
        }
        if (!range.allocationBase) {
            range.allocationBase = region.AllocationBase;
            // XMemMapPhysicalPages can map each 64 KiB page as a separate
            // section view at the next address in the registered span.
            range.mappedViews = region.Type == MEM_MAPPED;
        }
        if (range.mappedViews ? region.Type != MEM_MAPPED : range.allocationBase != region.AllocationBase) {
            return E_INVALIDARG;
        }
        const auto regionBegin = reinterpret_cast<UINT_PTR>(region.BaseAddress);
        if (region.RegionSize > UINTPTR_MAX - regionBegin || regionBegin + region.RegionSize <= cursor) {
            return E_INVALIDARG;
        }
        cursor = regionBegin + region.RegionSize;
    }
    return S_OK;
}

inline constexpr D3D12_HEAP_PROPERTIES HeapProperties(D3D12_HEAP_TYPE type) noexcept
{
    return {type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
}

inline constexpr bool IsScarlettNonClearableFormat(DXGI_FORMAT format) noexcept
{
    if (IsBlockCompressedDxgiFormat(format)) {
        return true;
    }
    switch (format) {
    case DXGI_FORMAT_UNKNOWN:
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
    case DXGI_FORMAT_R8G8_B8G8_UNORM:
    case DXGI_FORMAT_G8R8_G8B8_UNORM:
    case DXGI_FORMAT_AYUV:
    case DXGI_FORMAT_Y410:
    case DXGI_FORMAT_Y416:
    case DXGI_FORMAT_NV12:
    case DXGI_FORMAT_P010:
    case DXGI_FORMAT_P016:
    case DXGI_FORMAT_420_OPAQUE:
    case DXGI_FORMAT_YUY2:
    case DXGI_FORMAT_Y210:
    case DXGI_FORMAT_Y216:
    case DXGI_FORMAT_NV11:
    case DXGI_FORMAT_AI44:
    case DXGI_FORMAT_IA44:
    case DXGI_FORMAT_P8:
    case DXGI_FORMAT_A8P8:
    case DXGI_FORMAT_P208:
    case DXGI_FORMAT_V208:
    case DXGI_FORMAT_V408:
        return true;
    default:
        return false;
    }
}

inline constexpr bool IsCastCompatibleClearFormat(
    DXGI_FORMAT resourceFormat, DXGI_FORMAT clearFormat, bool forDepthStencil) noexcept
{
    if (resourceFormat == DXGI_FORMAT_UNKNOWN || clearFormat == DXGI_FORMAT_UNKNOWN ||
        IsTypelessDxgiFormat(clearFormat) || IsScarlettNonClearableFormat(clearFormat)) {
        return false;
    }
    if (forDepthStencil != IsDepthStencilDxgiFormat(clearFormat)) {
        return false;
    }
    if (!IsTypelessResourceFormat(resourceFormat)) {
        return resourceFormat == clearFormat;
    }
    const DXGI_FORMAT resFamily = GetDxgiTypelessFamily(resourceFormat);
    const DXGI_FORMAT clrFamily = GetDxgiTypelessFamily(clearFormat);
    return resFamily != DXGI_FORMAT_UNKNOWN && resFamily == clrFamily;
}

inline constexpr DXGI_FORMAT DefaultTypedClearFormat(
    DXGI_FORMAT resourceFormat, bool forDepthStencil) noexcept
{
    if (resourceFormat == DXGI_FORMAT_UNKNOWN || IsScarlettNonClearableFormat(resourceFormat)) {
        return DXGI_FORMAT_UNKNOWN;
    }
    if (forDepthStencil) {
        return IsDepthStencilDxgiFormat(resourceFormat)
            ? resourceFormat
            : DefaultDsvFormatForTypeless(resourceFormat);
    }
    if (IsDepthStencilDxgiFormat(resourceFormat)) {
        return DXGI_FORMAT_UNKNOWN;
    }
    if (!IsTypelessDxgiFormat(resourceFormat)) {
        return resourceFormat;
    }
    if (resourceFormat == DXGI_FORMAT_R32G8X24_TYPELESS ||
        resourceFormat == DXGI_FORMAT_R24G8_TYPELESS) {
        return DXGI_FORMAT_UNKNOWN;
    }
    return DefaultTypedFormatForTypeless(resourceFormat);
}

} // namespace scarlett_resource_detail

// Resolves a valid Desktop D3D12 optimized clear value for RTV/DSV textures
// (both typed and typeless) so CreateCommittedResource never leaves pOptimizedClearValue
// null when a format-compatible optimized clear value can be safely supplied.
// Returns nullptr for buffers, non-RT/DS textures, or non-clearable formats so D3D12
// Debug Layer #816/#817 errors are never introduced.
inline const D3D12_CLEAR_VALUE* ResolveScarlettOptimizedClearValue(
    const D3D12_RESOURCE_DESC& nativeDesc,
    const D3D12_CLEAR_VALUE* requested,
    D3D12_CLEAR_VALUE& outClear,
    DXGI_FORMAT preferredViewFormat = DXGI_FORMAT_UNKNOWN) noexcept
{
    using namespace scarlett_resource_detail;
    outClear = {};
    if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return nullptr;
    }
    const bool hasRt = (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
    const bool hasDs = (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    if (hasRt == hasDs) {
        // Neither flag set, or invalid combined RTV+DSV flag pair.
        return nullptr;
    }

    D3D12_CLEAR_VALUE snapshot{};
    bool hasSnapshot = false;
    if (requested) {
        SIZE_T copied = 0;
        if (ReadProcessMemory(GetCurrentProcess(), requested, &snapshot, sizeof(snapshot), &copied) &&
            copied == sizeof(snapshot)) {
            hasSnapshot = true;
        }
    }

    DXGI_FORMAT chosenFormat = DXGI_FORMAT_UNKNOWN;
    if (hasSnapshot && IsCastCompatibleClearFormat(nativeDesc.Format, snapshot.Format, hasDs)) {
        chosenFormat = snapshot.Format;
    } else if (preferredViewFormat != DXGI_FORMAT_UNKNOWN &&
               IsCastCompatibleClearFormat(nativeDesc.Format, preferredViewFormat, hasDs)) {
        chosenFormat = preferredViewFormat;
    } else {
        chosenFormat = DefaultTypedClearFormat(nativeDesc.Format, hasDs);
    }
    if (chosenFormat == DXGI_FORMAT_UNKNOWN) {
        return nullptr;
    }

    outClear.Format = chosenFormat;
    if (hasDs) {
        if (hasSnapshot && std::isfinite(snapshot.DepthStencil.Depth) &&
            snapshot.DepthStencil.Depth >= 0.0f && snapshot.DepthStencil.Depth <= 1.0f) {
            outClear.DepthStencil = snapshot.DepthStencil;
        } else {
            // Default to Reverse-Z far plane (0.0f) when no valid clear depth is supplied.
            outClear.DepthStencil.Depth = 0.0f;
            outClear.DepthStencil.Stencil = 0u;
        }
    } else {
        if (hasSnapshot &&
            std::isfinite(snapshot.Color[0]) && std::isfinite(snapshot.Color[1]) &&
            std::isfinite(snapshot.Color[2]) && std::isfinite(snapshot.Color[3])) {
            for (int i = 0; i < 4; ++i) {
                outClear.Color[i] = snapshot.Color[i];
            }
        } else {
            outClear.Color[0] = 0.0f;
            outClear.Color[1] = 0.0f;
            outClear.Color[2] = 0.0f;
            outClear.Color[3] = 0.0f;
        }
    }
    return &outClear;
}

// Validates a 64 KiB page-aligned title address span registered via slot 0x250.
// An arena can have reserved pages here; readability is checked on upload.
inline HRESULT ValidateScarlettAddressRange(
    const void* address, UINT pages, ScarlettAddressRange* out) noexcept
{
    if (!out) {
        return E_POINTER;
    }
    *out = {};
    const auto begin = reinterpret_cast<UINT_PTR>(address);
    if (begin % kScarlettAddressPageBytes || !pages) {
        return E_INVALIDARG;
    }
    const UINT64 byteCount = static_cast<UINT64>(pages) * kScarlettAddressPageBytes;
    if (byteCount > SIZE_MAX) {
        return E_INVALIDARG;
    }
    const auto bytes = static_cast<SIZE_T>(byteCount);
    ScarlettAddressRange detected{begin, bytes};
    const HRESULT hr = scarlett_resource_detail::CheckAddressSpan(begin, bytes, detected);
    if (SUCCEEDED(hr)) {
        *out = detected;
    }
    return hr;
}

// Zero-copy in-place heap binding over committed CPU memory or a file mapping.
// The caller must keep the underlying heap/resource alive across pending GPU work.
struct ScarlettZeroCopyBufferBinding {
    std::unique_ptr<ScarlettInPlaceHeap> inPlaceHeap;
    ScarlettInPlaceHeapOpenDiagnostics diagnostics{};

    void Reset() noexcept {
        inPlaceHeap.reset();
        diagnostics = {};
    }
    [[nodiscard]] ID3D12Resource* Resource() const noexcept {
        return inPlaceHeap ? inPlaceHeap->Resource() : nullptr;
    }
    [[nodiscard]] SIZE_T ByteOffsetInResource() const noexcept {
        return inPlaceHeap ? inPlaceHeap->ByteOffsetInHeap() : 0u;
    }
    [[nodiscard]] const ScarlettInPlaceHeapOpenDiagnostics& Diagnostics() const noexcept {
        return diagnostics;
    }
    [[nodiscard]] ScarlettInPlaceHeapFailureReason FailureReason() const noexcept {
        return diagnostics.failureReason;
    }
    [[nodiscard]] ScarlettInPlaceHeapSource Source() const noexcept {
        return inPlaceHeap ? inPlaceHeap->Source() : diagnostics.source;
    }
    [[nodiscard]] bool IsUnsupportedHardware() const noexcept {
        return diagnostics.IsHardwareUnsupported();
    }
    [[nodiscard]] bool IsWriteCombined() const noexcept {
        return diagnostics.heapIsWriteCombined;
    }
    [[nodiscard]] bool IsCpuReadbackSafe() const noexcept {
        return diagnostics.cpuReadbackSafe;
    }
    [[nodiscard]] bool HasUav() const noexcept {
        return diagnostics.hasUav;
    }
};

// Experimental: only title allocations explicitly typed as stable 32-bit
// graphics memory. The title must not remap a live imported resource.
inline bool StaticGraphicsInPlaceEnabled() noexcept
{
    static const bool enabled = [] {
        wchar_t value[4]{};
        return GetEnvironmentVariableW(L"PC_COMPAT_INPLACE_STATIC_XMEM", value, 4) == 1 &&
            value[0] == L'1';
    }();
    return enabled;
}

class InPlaceBackingLease final : public IUnknown {
public:
    explicit InPlaceBackingLease(void* view = nullptr) noexcept : view_(view) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!IsEqualIID(iid, __uuidof(IUnknown))) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override {
        const ULONG left = --refs_;
        if (!left) delete this;
        return left;
    }
    void* View() const noexcept { return view_; }
    void Account(const std::shared_ptr<ScarlettVramBudget>& budget, UINT64 bytes) noexcept {
        if (budget && bytes) {
            budget_ = budget;
            bytes_ = bytes;
            budget->RecordInPlaceHeapAlloc(bytes);
        }
    }
private:
    ~InPlaceBackingLease() {
        if (view_) UnmapViewOfFile(view_);
        if (auto budget = budget_.lock()) budget->RecordInPlaceHeapFree(bytes_);
    }
    std::atomic<ULONG> refs_{1};
    void* view_;
    std::weak_ptr<ScarlettVramBudget> budget_;
    UINT64 bytes_ = 0;
};

inline Microsoft::WRL::ComPtr<InPlaceBackingLease> OpenStaticGraphicsView(
    const void* address, SIZE_T bytes) noexcept
{
    Microsoft::WRL::ComPtr<InPlaceBackingLease> lease;
    if (const HMODULE xmem = GetModuleHandleW(L"xmem.dll")) {
        using OpenFn = PVOID(WINAPI*)(UINT64, SIZE_T);
        if (const auto open = std::bit_cast<OpenFn>(GetProcAddress(xmem, "XMemCompatOpenStaticGraphicsView"))) {
            if (void* view = open(reinterpret_cast<UINT64>(address), bytes)) {
                if (auto* owner = new (std::nothrow) InPlaceBackingLease(view)) {
                    lease.Attach(owner);
                } else {
                    UnmapViewOfFile(view);
                }
            }
        }
    }
    return lease;
}

// Attempts to open a zero-copy in-place GPU buffer directly over a committed CPU
// pool (via OpenExistingHeapFromAddress1 / OpenExistingHeapFromAddress) or a Win32
// file mapping handle (via OpenExistingHeapFromFileMapping).
// Returns S_OK on zero-copy success; returns a failure HRESULT on fallback.
inline HRESULT TryOpenScarlettInPlaceBuffer(
    ID3D12Device& device,
    const void* address,
    const D3D12_RESOURCE_DESC& desc,
    ScarlettZeroCopyBufferBinding* out,
    HANDLE fileMappingHandle = nullptr,
    bool requireCpuReadbackSafe = false,
    std::shared_ptr<ScarlettVramBudget> budget = nullptr,
    const wchar_t* debugName = nullptr,
    bool staticGraphicsView = false) noexcept
{
    if (!out) {
        return E_POINTER;
    }
    out->Reset();
    const auto recordBridgeFailure =
        [&](ScarlettInPlaceHeapFailureReason reason, HRESULT failHr) noexcept -> HRESULT {
            out->diagnostics.failureReason = reason;
            out->diagnostics.hr = failHr;
            ScarlettInPlaceHeapTelemetry::Instance().RecordFallback(reason, failHr);
            return failHr;
        };
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        desc.Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR ||
        desc.Width == 0ull || desc.Width > SIZE_MAX ||
        desc.Height != 1u || desc.DepthOrArraySize != 1u || desc.MipLevels != 1u ||
        desc.Format != DXGI_FORMAT_UNKNOWN ||
        desc.SampleDesc.Count != 1u || desc.SampleDesc.Quality != 0u) {
        return recordBridgeFailure(
            ScarlettInPlaceHeapFailureReason::UnsupportedResourceDesc, DXGI_ERROR_UNSUPPORTED);
    }

    const bool wantsUav = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    const D3D12_RESOURCE_FLAGS allowedFlags = static_cast<D3D12_RESOURCE_FLAGS>(
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER);
    if ((static_cast<UINT>(desc.Flags) & ~static_cast<UINT>(allowedFlags)) != 0u) {
        return recordBridgeFailure(
            ScarlettInPlaceHeapFailureReason::UnsupportedResourceFlags, DXGI_ERROR_UNSUPPORTED);
    }

    ScarlettInPlaceHeapOpenOptions opts{};
    opts.allowUav = wantsUav;
    opts.requireUav = wantsUav;
    opts.requireCpuReadbackSafe = requireCpuReadbackSafe;
    opts.deferTelemetryCommit = true;
    opts.debugName = debugName;

    Microsoft::WRL::ComPtr<InPlaceBackingLease> backingLease;
    if (staticGraphicsView) {
        // Do not enable GPU-write paths until their synchronization and remap
        // contracts are validated. No writable/UAV or readback buffer import.
        if (wantsUav || requireCpuReadbackSafe) {
            out->diagnostics.uavRequested = wantsUav;
            out->diagnostics.uavRequired = wantsUav;
            return recordBridgeFailure(
                ScarlettInPlaceHeapFailureReason::StaticGraphicsPolicyRejected, DXGI_ERROR_UNSUPPORTED);
        }
        if (!StaticGraphicsInPlaceEnabled()) {
            return recordBridgeFailure(
                ScarlettInPlaceHeapFailureReason::StaticGraphicsDisabled, DXGI_ERROR_UNSUPPORTED);
        }
        backingLease = OpenStaticGraphicsView(address, static_cast<SIZE_T>(desc.Width));
        if (!backingLease) {
            return recordBridgeFailure(
                ScarlettInPlaceHeapFailureReason::StaticGraphicsViewUnavailable, DXGI_ERROR_UNSUPPORTED);
        }
        address = backingLease->View();
        opts.allowSubrangeRounding = false;
        opts.requireWritableCpuPages = true;
    }

    std::unique_ptr<ScarlettInPlaceHeap> heap(new (std::nothrow) ScarlettInPlaceHeap());
    if (!heap) {
        return recordBridgeFailure(ScarlettInPlaceHeapFailureReason::AllocationFailed, E_OUTOFMEMORY);
    }

    HRESULT hr = DXGI_ERROR_UNSUPPORTED;
    if (fileMappingHandle && fileMappingHandle != INVALID_HANDLE_VALUE) {
        hr = heap->OpenFromFileMapping(
            &device, fileMappingHandle, static_cast<SIZE_T>(desc.Width), address, opts);
    } else if (address != nullptr) {
        hr = heap->OpenFromAddress(&device, address, static_cast<SIZE_T>(desc.Width), opts);
    } else {
        return recordBridgeFailure(ScarlettInPlaceHeapFailureReason::InvalidArgument, E_INVALIDARG);
    }
    if (FAILED(hr) || !heap->IsOpen()) {
        out->diagnostics = heap->LastDiagnostics();
        const HRESULT resolvedHr = FAILED(hr) ? hr : DXGI_ERROR_UNSUPPORTED;
        out->diagnostics.hr = resolvedHr;
        if (out->diagnostics.failureReason == ScarlettInPlaceHeapFailureReason::None) {
            out->diagnostics.failureReason = ScarlettInPlaceHeapFailureReason::Unknown;
        }
        return resolvedHr;
    }

    if (!backingLease) {
        backingLease.Attach(new (std::nothrow) InPlaceBackingLease());
        if (!backingLease) {
            out->diagnostics = heap->LastDiagnostics();
            return recordBridgeFailure(ScarlettInPlaceHeapFailureReason::AllocationFailed, E_OUTOFMEMORY);
        }
    }
    // The backing view and budget accounting follow the native heap lifetime,
    // not the proxy lifetime. No reference from the lease to the heap.
    static constexpr GUID leaseGuid = {
        0x572e3d80u, 0xc753u, 0x45a5u, {0xbau, 0x43u, 0x32u, 0xe4u, 0x25u, 0x9bu, 0xf2u, 0x61u}};
    const HRESULT keepHr = heap->Heap()->SetPrivateDataInterface(leaseGuid, backingLease.Get());
    if (FAILED(keepHr)) {
        out->diagnostics = heap->LastDiagnostics();
        return recordBridgeFailure(ScarlettInPlaceHeapFailureReason::PrivateDataAttachFailed, keepHr);
    }
    // The resource may be retained by a submitted command list after its
    // proxy/binding dies. Attach the heap to the resource without a cycle.
    static constexpr GUID heapKeepAliveGuid = {
        0x7e2d90a4u, 0x5f3bu, 0x48c1u, {0xa2u, 0x19u, 0x6cu, 0x38u, 0xe9u, 0xb7u, 0xd1u, 0x04u}};
    const HRESULT retained = heap->Resource()->SetPrivateDataInterface(heapKeepAliveGuid, heap->Heap());
    if (FAILED(retained)) {
        out->diagnostics = heap->LastDiagnostics();
        return recordBridgeFailure(ScarlettInPlaceHeapFailureReason::PrivateDataAttachFailed, retained);
    }
    if (!budget) {
        budget = ScarlettVramBudget::GetPrimaryInstance();
    }
    backingLease->Account(budget, static_cast<UINT64>(heap->HeapSizeBytes()));
    // Commit Created/Live telemetry only after all private-data attachments
    // and backing lease setup succeed so fallback never inflates Created/Bytes.
    heap->CommitDeferredTelemetry();
    out->diagnostics = heap->LastDiagnostics();
    out->inPlaceHeap = std::move(heap);
    return S_OK;
}

using ScarlettReserveDisplayMemory = HRESULT (*)(SIZE_T bytes, void** memory) noexcept;

// Creates a startup 2D color render target for Scarlett committed display surfaces.
// The desktop resource starts in COMMON and the caller transitions it before use.
inline HRESULT CreateScarlettStartupRenderTarget(
    ID3D12Device& device, const D3D12_HEAP_PROPERTIES* heap, UINT flags,
    const D3D12_RESOURCE_DESC* desc, UINT state, const D3D12_CLEAR_VALUE* clear,
    const void* extra1, UINT extraCount, const void* extra2, REFIID iid, void** out,
    ScarlettReserveDisplayMemory reserve) noexcept
{
    using namespace scarlett_resource_detail;
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!heap || !desc || !reserve) {
        return E_INVALIDARG;
    }
    constexpr auto defaultHeap = HeapProperties(D3D12_HEAP_TYPE_DEFAULT);
    constexpr auto renderTarget = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    constexpr auto renderTargetUav = static_cast<D3D12_RESOURCE_FLAGS>(
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    constexpr UINT xboxTextureFlags = 0x00300000;
    const auto nativeFlags = static_cast<D3D12_RESOURCE_FLAGS>(static_cast<UINT>(desc->Flags) & ~xboxTextureFlags);
    const bool startupFlags = (state == 6 && nativeFlags == renderTarget) ||
                              (state == 3 && nativeFlags == renderTargetUav);
    if (flags != 8 || !startupFlags || extra1 || extraCount || extra2 ||
        heap->Type != defaultHeap.Type || heap->CPUPageProperty != defaultHeap.CPUPageProperty ||
        heap->MemoryPoolPreference != defaultHeap.MemoryPoolPreference ||
        heap->CreationNodeMask != 1 || heap->VisibleNodeMask != 1 ||
        desc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc->Alignment != 0 ||
        desc->DepthOrArraySize != 1 || desc->MipLevels != 1 ||
        desc->SampleDesc.Count != 1 || desc->SampleDesc.Quality != 0 ||
        desc->Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (!desc->Width || !desc->Height || (clear && clear->Format != desc->Format)) {
        return E_INVALIDARG;
    }
    // Limit this path to typed color resources whose views use the same format.
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{desc->Format, {}, {}};
    const HRESULT formatStatus = device.CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support));
    if (FAILED(formatStatus) || !(support.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) ||
        !(support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET)) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    auto native = *desc;
    native.Flags = nativeFlags;
    const auto info = device.GetResourceAllocationInfo(1, 1, &native);
    if (!info.SizeInBytes || info.SizeInBytes == UINT64_MAX || info.SizeInBytes > SIZE_MAX ||
        info.SizeInBytes % kScarlettAddressPageBytes) {
        return E_INVALIDARG;
    }
    D3D12_CLEAR_VALUE defaultClear{};
    const D3D12_CLEAR_VALUE* effectiveClear = clear;
    if (!effectiveClear) {
        effectiveClear = ResolveScarlettOptimizedClearValue(native, nullptr, defaultClear);
    }
    Microsoft::WRL::ComPtr<ID3D12Resource> target;
    const HRESULT created = device.CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &native,
        D3D12_RESOURCE_STATE_COMMON, effectiveClear, IID_PPV_ARGS(target.GetAddressOf()));
    if (FAILED(created)) {
        return created;
    }
    void* result = nullptr;
    const HRESULT queried = target->QueryInterface(iid, &result);
    if (FAILED(queried)) {
        return queried;
    }
    void* titleMemory = nullptr;
    const HRESULT reserved = reserve(static_cast<SIZE_T>(info.SizeInBytes), &titleMemory);
    if (FAILED(reserved) || !titleMemory) {
        static_cast<IUnknown*>(result)->Release();
        return FAILED(reserved) ? reserved : E_UNEXPECTED;
    }
    *out = result;
    return S_OK;
}

} // namespace pc_compat
