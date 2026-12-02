#pragma once

#include "scarlett_resource_bridge.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

namespace pc_compat {

// Exact Scarlett / Desktop DXGI_FORMAT constants (115 is standard B4G4R4A4_UNORM;
// 116..120 are Xbox Scarlett-only formats mapped to 32-bit/texel Desktop equivalents).
inline constexpr UINT kScarlettDxgiFormatB4G4R4A4_UNORM = 115u;
inline constexpr UINT kScarlettDxgiFormatR10G10B10_7E3_A2_FLOAT = 116u;
inline constexpr UINT kScarlettDxgiFormatR10G10B10_6E4_A2_FLOAT = 117u;
inline constexpr UINT kScarlettDxgiFormatD16_UNORM_S8_UINT = 118u;
inline constexpr UINT kScarlettDxgiFormatR16_UNORM_X8_TYPELESS = 119u;
inline constexpr UINT kScarlettDxgiFormatX16_TYPELESS_G8_UINT = 120u;
// Tail Scarlett DXGI_FORMAT values (GDKX 261000 gen9/d3d12_xs.h:337-342):
// 187/188 are Sampler Feedback (Desktop 189/190); 189..191 are Xbox-only formats
// that collide with Desktop Sampler Feedback (189/190) and A4B4G4R4_UNORM (191).
inline constexpr UINT kScarlettDxgiFormatSamplerFeedbackMinMipOpaque = 187u;
inline constexpr UINT kScarlettDxgiFormatSamplerFeedbackMipRegionUsedOpaque = 188u;
inline constexpr UINT kScarlettDxgiFormatR10G10B10_SNORM_A2_UNORM = 189u;
inline constexpr UINT kScarlettDxgiFormatR4G4_UNORM = 190u;
inline constexpr UINT kScarlettDxgiFormatR24G8_UNORM = 191u;

static_assert(static_cast<UINT>(DXGI_FORMAT_B4G4R4A4_UNORM) == kScarlettDxgiFormatB4G4R4A4_UNORM);
static_assert(static_cast<UINT>(DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE) == 189u);
static_assert(static_cast<UINT>(DXGI_FORMAT_SAMPLER_FEEDBACK_MIP_REGION_USED_OPAQUE) == 190u);
static_assert(static_cast<UINT>(DXGI_FORMAT_A4B4G4R4_UNORM) == 191u);

// Verified GDKX 261000 Xbox vs Desktop D3D12 flag/state/layout constants.
inline constexpr UINT kScarlettResourceFlagRaytracingAccelerationStructure = 0x80u;
inline constexpr UINT kScarlettResourceFlagForceDccOrHtile = 0x100u;
inline constexpr UINT kScarlettHeapFlagAllowIndirectBuffers = 0x2u;
inline constexpr UINT kScarlettResourceStatePresent = 0x100000u;
inline constexpr UINT kScarlettResourceStatePreserveMask = 0x7E000000u;
inline constexpr UINT kScarlettBarrierLayoutVideoQueueCommon = 30u;
inline constexpr UINT kScarlettBarrierLayoutPresent = 31u;
inline constexpr UINT kScarlettBarrierLayoutDirectGenericReadComputeAccessible = 32u;

// Remap Xbox D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE (0x80) to Desktop (0x100)
// BEFORE stripping Xbox-only flags (including Xbox 0x100 FORCE_DCC/HTILE which collides with Desktop RTAS).
inline constexpr D3D12_RESOURCE_FLAGS TranslateScarlettResourceFlagsToDesktop(
    D3D12_RESOURCE_FLAGS scarlettFlags,
    D3D12_RESOURCE_DIMENSION dimension = D3D12_RESOURCE_DIMENSION_UNKNOWN) noexcept
{
    const UINT raw = static_cast<UINT>(scarlettFlags);
    const bool xboxRtas = (raw & kScarlettResourceFlagRaytracingAccelerationStructure) != 0u;
    constexpr UINT kCommonDesktopFlagsMask =
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_VIDEO_DECODE_REFERENCE_ONLY);
    UINT desktop = raw & kCommonDesktopFlagsMask;
    if (xboxRtas &&
        (dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
         dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN)) {
        desktop |= static_cast<UINT>(D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE);
    }
    return static_cast<D3D12_RESOURCE_FLAGS>(desktop);
}

// Sanitize Xbox D3D12_RESOURCE_STATES for Desktop resource creation:
// maps Xbox PRESENT (0x100000) -> COMMON (0) and strips Xbox PRESERVE_* (0x02000000..0x40000000).
inline constexpr D3D12_RESOURCE_STATES SanitizeScarlettInitialResourceState(
    D3D12_RESOURCE_STATES rawState) noexcept
{
    constexpr UINT kValidDesktopResourceStateMask =
        static_cast<UINT>(D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_INDEX_BUFFER) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_RENDER_TARGET) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_DEPTH_WRITE) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_DEPTH_READ) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_STREAM_OUT) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_COPY_DEST) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_COPY_SOURCE) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_RESOLVE_DEST) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_RESOLVE_SOURCE) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_VIDEO_DECODE_READ) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_VIDEO_DECODE_WRITE) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_VIDEO_PROCESS_READ) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_VIDEO_PROCESS_WRITE) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_VIDEO_ENCODE_READ) |
        static_cast<UINT>(D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE);
    return static_cast<D3D12_RESOURCE_STATES>(static_cast<UINT>(rawState) & kValidDesktopResourceStateMask);
}

// Strip Xbox-only D3D12XBOX_HEAP_FLAG_ALLOW_INDIRECT_BUFFERS (0x2).
inline constexpr D3D12_HEAP_FLAGS SanitizeScarlettHeapFlags(D3D12_HEAP_FLAGS rawFlags) noexcept
{
    return static_cast<D3D12_HEAP_FLAGS>(
        static_cast<UINT>(rawFlags) & ~kScarlettHeapFlagAllowIndirectBuffers);
}

// Map Xbox D3D12_BARRIER_LAYOUT tail entries (30->0, 31->0, 32->31) to Desktop values.
inline constexpr D3D12_BARRIER_LAYOUT TranslateScarlettBarrierLayoutToDesktop(
    D3D12_BARRIER_LAYOUT rawLayout) noexcept
{
    switch (static_cast<UINT>(rawLayout)) {
    case kScarlettBarrierLayoutVideoQueueCommon:
    case kScarlettBarrierLayoutPresent:
        return D3D12_BARRIER_LAYOUT_COMMON;
    case kScarlettBarrierLayoutDirectGenericReadComputeAccessible:
        return D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ_COMPUTE_QUEUE_ACCESSIBLE;
    default:
        return rawLayout;
    }
}

enum class ScarlettFormatUse {
    Resource,
    RenderTarget,
    DepthStencil,
    ShaderResource,
    UnorderedAccess,
};

struct ScarlettSanitizedResourceInfo {
    DXGI_FORMAT originalFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT nativeFormat = DXGI_FORMAT_UNKNOWN;
    D3D12_RESOURCE_FLAGS originalFlags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_RESOURCE_FLAGS nativeFlags = D3D12_RESOURCE_FLAG_NONE;
    UINT originalSampleCount = 1u;
    UINT nativeSampleCount = 1u;
    bool formatTranslated = false;
    bool formatPromoted = false;
    bool flagsAdjusted = false;
    bool sampleCountClamped = false;
};

inline bool IsTypelessDxgiFormat(DXGI_FORMAT format) noexcept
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

inline bool IsDepthStencilDxgiFormat(DXGI_FORMAT format) noexcept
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

inline DXGI_FORMAT TranslateScarlettFormatToDesktop(DXGI_FORMAT format, ScarlettFormatUse use) noexcept
{
    switch (static_cast<UINT>(format)) {
    case kScarlettDxgiFormatR10G10B10_7E3_A2_FLOAT:
    case kScarlettDxgiFormatR10G10B10_6E4_A2_FLOAT:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case kScarlettDxgiFormatD16_UNORM_S8_UINT:
        if (use == ScarlettFormatUse::DepthStencil) {
            return DXGI_FORMAT_D24_UNORM_S8_UINT;
        }
        if (use == ScarlettFormatUse::ShaderResource) {
            return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        }
        return DXGI_FORMAT_R24G8_TYPELESS;
    case kScarlettDxgiFormatR16_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case kScarlettDxgiFormatX16_TYPELESS_G8_UINT:
        return DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    case kScarlettDxgiFormatSamplerFeedbackMinMipOpaque:
        return DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE;
    case kScarlettDxgiFormatSamplerFeedbackMipRegionUsedOpaque:
        return DXGI_FORMAT_SAMPLER_FEEDBACK_MIP_REGION_USED_OPAQUE;
    case kScarlettDxgiFormatR10G10B10_SNORM_A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case kScarlettDxgiFormatR4G4_UNORM:
        return DXGI_FORMAT_R8_UNORM;
    case kScarlettDxgiFormatR24G8_UNORM:
        if (use == ScarlettFormatUse::DepthStencil) {
            return DXGI_FORMAT_D24_UNORM_S8_UINT;
        }
        if (use == ScarlettFormatUse::ShaderResource) {
            return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        }
        return DXGI_FORMAT_R24G8_TYPELESS;
    default:
        return format;
    }
}

inline DXGI_FORMAT ResolveScarlettQueryFormat(DXGI_FORMAT format, bool forDepthStencil, bool forUav) noexcept
{
    const DXGI_FORMAT desktop = TranslateScarlettFormatToDesktop(format, ScarlettFormatUse::Resource);
    switch (desktop) {
    case DXGI_FORMAT_R32G8X24_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_UNKNOWN;
    case DXGI_FORMAT_R24G8_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_D24_UNORM_S8_UINT : DXGI_FORMAT_UNKNOWN;
    case DXGI_FORMAT_R32_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_D32_FLOAT : (forUav ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R32_FLOAT);
    case DXGI_FORMAT_R16_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_D16_UNORM : (forUav ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R16_FLOAT);
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R32G32B32_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32G32B32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R8G8_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R8_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        return forDepthStencil ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC7_TYPELESS:
        return DXGI_FORMAT_UNKNOWN;
    default:
        return desktop;
    }
}

namespace scarlett_format_policy_detail {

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

inline bool SupportsTypedUavStore(const D3D12_FEATURE_DATA_FORMAT_SUPPORT& support) noexcept
{
    return (support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) != 0 &&
           (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
}

inline constexpr DXGI_FORMAT PromoteDepthFormatToTypeless(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
        return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS:
        return DXGI_FORMAT_R16_TYPELESS;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_R24G8_TYPELESS;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return DXGI_FORMAT_R32G8X24_TYPELESS;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

inline constexpr DXGI_FORMAT PromoteColorRtUavFormatToTypeless(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
        return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
        return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
        return DXGI_FORMAT_R16_TYPELESS;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

inline UINT ComputeEffectiveMipLevels(const D3D12_RESOURCE_DESC& desc) noexcept
{
    if (desc.MipLevels > 0u) {
        return desc.MipLevels;
    }
    UINT64 maxDim = desc.Width ? desc.Width : 1ull;
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        maxDim = (std::max)(maxDim, static_cast<UINT64>(desc.Height ? desc.Height : 1u));
    }
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        maxDim = (std::max)(maxDim, static_cast<UINT64>(desc.DepthOrArraySize ? desc.DepthOrArraySize : 1u));
    }
    UINT mips = 1u;
    while (maxDim > 1ull) {
        maxDim >>= 1u;
        ++mips;
    }
    return mips;
}

inline UINT QueryFormatPlaneCount(ID3D12Device& device, DXGI_FORMAT format) noexcept
{
    if (format == DXGI_FORMAT_UNKNOWN) {
        return 1u;
    }
    D3D12_FEATURE_DATA_FORMAT_INFO info{};
    info.Format = format;
    if (SUCCEEDED(device.CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof(info))) &&
        info.PlaneCount > 0u) {
        return info.PlaneCount;
    }
    return 1u;
}

inline UINT64 SafeMulU64(UINT64 a, UINT64 b) noexcept
{
    if (a == 0ull || b == 0ull) {
        return 0ull;
    }
    if (a > UINT64_MAX / b) {
        return UINT64_MAX;
    }
    return a * b;
}

} // namespace scarlett_format_policy_detail

inline D3D12_RESOURCE_DESC SanitizeScarlettResourceDesc(
    ID3D12Device& device, const D3D12_RESOURCE_DESC& desc,
    ScarlettSanitizedResourceInfo* outInfo = nullptr) noexcept
{
    using namespace scarlett_format_policy_detail;

    D3D12_RESOURCE_DESC native = desc;
    const UINT requestedSampleCount = desc.SampleDesc.Count ? desc.SampleDesc.Count : 1u;
    const DXGI_FORMAT translatedFormat = TranslateScarlettFormatToDesktop(desc.Format, ScarlettFormatUse::Resource);
    native.Format = translatedFormat;
    native.Alignment = 0;
    native.SampleDesc = {1u, 0u};

    const bool formatTranslated = (translatedFormat != desc.Format);
    bool formatPromoted = false;

    auto populateInfo = [&](const D3D12_RESOURCE_DESC& finalized) noexcept {
        if (!outInfo) {
            return;
        }
        outInfo->originalFormat = desc.Format;
        outInfo->nativeFormat = finalized.Format;
        outInfo->originalFlags = desc.Flags;
        outInfo->nativeFlags = finalized.Flags;
        outInfo->originalSampleCount = requestedSampleCount;
        outInfo->nativeSampleCount = finalized.SampleDesc.Count;
        outInfo->formatTranslated = formatTranslated;
        outInfo->formatPromoted = formatPromoted;
        outInfo->flagsAdjusted = (finalized.Flags != desc.Flags);
        outInfo->sampleCountClamped = (finalized.SampleDesc.Count != requestedSampleCount);
    };

    if (native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        native.Height = 1u;
        native.DepthOrArraySize = 1u;
        native.MipLevels = 1u;
        native.Format = DXGI_FORMAT_UNKNOWN;
        native.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const UINT translatedBufferFlags = static_cast<UINT>(
            TranslateScarlettResourceFlagsToDesktop(desc.Flags, D3D12_RESOURCE_DIMENSION_BUFFER));
        constexpr UINT kAllowedBufferFlagsMask =
            static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) |
            static_cast<UINT>(D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE);
        native.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            translatedBufferFlags & kAllowedBufferFlagsMask);
        populateInfo(native);
        return native;
    }

    native.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    constexpr UINT kDesktopResourceFlagsMask =
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    UINT flags = static_cast<UINT>(
        TranslateScarlettResourceFlagsToDesktop(desc.Flags, native.Dimension)) & kDesktopResourceFlagsMask;

    if (native.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                    D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    }
    if (flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
        flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        const DXGI_FORMAT dsTypeless = PromoteDepthFormatToTypeless(native.Format);
        if (dsTypeless != DXGI_FORMAT_UNKNOWN) {
            // Strip DENY_SHADER_RESOURCE and promote depth resources to typeless
            // so placed 0x230 SRVs at the same VA can sample depth/stencil cleanly.
            flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
            if (native.Format != dsTypeless) {
                native.Format = dsTypeless;
                formatPromoted = true;
            }
        }
    } else {
        flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    }

    // Promote unsupported RT/UAV formats to Desktop-supported stand-ins:
    // - B4G4R4A4_UNORM (115) and B5G5R5A1_UNORM (86) -> R8G8B8A8_UNORM (28)
    // - R9G9B9E5_SHAREDEXP (67) -> R11G11B10_FLOAT (26) (unsigned float clamps negative
    //   outputs to 0 like Xbox RGB9E5; falls back to R16G16B16A16_FLOAT if unsupported).
    bool standInPromoted = false;
    if ((native.Format == DXGI_FORMAT_B4G4R4A4_UNORM ||
         native.Format == DXGI_FORMAT_B5G5R5A1_UNORM) &&
        (flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fmtSupport{};
        const bool ok = QueryFormatSupport(device, native.Format, fmtSupport);
        const bool wantRt = (flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
        const bool wantUav = (flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
        const bool hasRt = ok && ((fmtSupport.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0);
        const bool hasUav = ok && SupportsTypedUavStore(fmtSupport);
        if ((wantRt && !hasRt) || (wantUav && !hasUav)) {
            native.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            formatPromoted = true;
            standInPromoted = true;
        }
    } else if (native.Format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
               (flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT r9Support{};
        const bool ok = QueryFormatSupport(device, DXGI_FORMAT_R9G9B9E5_SHAREDEXP, r9Support);
        const bool wantRt = (flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
        const bool wantUav = (flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
        const bool hasRt = ok && ((r9Support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0);
        const bool hasUav = ok && SupportsTypedUavStore(r9Support);
        if ((wantRt && !hasRt) || (wantUav && !hasUav)) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT r11Support{};
            const bool r11Ok = QueryFormatSupport(device, DXGI_FORMAT_R11G11B10_FLOAT, r11Support);
            const bool r11HasRt = r11Ok && ((r11Support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0);
            const bool r11HasUav = r11Ok && SupportsTypedUavStore(r11Support);
            native.Format = ((!wantRt || r11HasRt) && (!wantUav || r11HasUav))
                ? DXGI_FORMAT_R11G11B10_FLOAT
                : DXGI_FORMAT_R16G16B16A16_FLOAT;
            formatPromoted = true;
            standInPromoted = true;
        }
    }

    if (flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT dsSupport{};
        const DXGI_FORMAT dsFormat = ResolveScarlettQueryFormat(native.Format, /*forDepthStencil=*/true, /*forUav=*/false);
        if (!QueryFormatSupport(device, dsFormat, dsSupport) ||
            !(dsSupport.Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL)) {
            flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                        D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
        }
    }

    if (flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT rtSupport{};
        const DXGI_FORMAT rtFormat = ResolveScarlettQueryFormat(native.Format, /*forDepthStencil=*/false, /*forUav=*/false);
        if (!QueryFormatSupport(device, rtFormat, rtSupport) ||
            !(rtSupport.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET)) {
            flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        }
    }

    // Resolve MSAA before UAV typeless promotions since Desktop D3D12 forbids MSAA + UAV.
    if (native.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        requestedSampleCount > 1u &&
        (flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))) {
        const bool isDepth = (flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
        const DXGI_FORMAT msFormat = ResolveScarlettQueryFormat(native.Format, isDepth, /*forUav=*/false);
        if (msFormat != DXGI_FORMAT_UNKNOWN) {
            auto supportsSampleCount = [&](UINT count) noexcept -> bool {
                D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels{};
                levels.Format = msFormat;
                levels.SampleCount = count;
                return SUCCEEDED(device.CheckFeatureSupport(
                           D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof(levels))) &&
                       levels.NumQualityLevels > 0u;
            };
            UINT selectedCount = 1u;
            if (supportsSampleCount(requestedSampleCount)) {
                selectedCount = requestedSampleCount;
            } else {
                for (const UINT candidate : {16u, 8u, 4u, 2u}) {
                    if (candidate < requestedSampleCount && supportsSampleCount(candidate)) {
                        selectedCount = candidate;
                        break;
                    }
                }
            }
            if (selectedCount > 1u) {
                native.SampleDesc = {selectedCount, 0u};
                native.MipLevels = 1u;
                flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            }
        }
    }

    // Promote RT/UAV color formats with common SRV aliases to their _TYPELESS families
    // when safe so placed SRV/UAV/RTV view aliases share the same native resource.
    if (!standInPromoted &&
        !(flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
        (flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
        const DXGI_FORMAT typelessColor = PromoteColorRtUavFormatToTypeless(native.Format);
        if (typelessColor != DXGI_FORMAT_UNKNOWN) {
            const bool wantRt = (flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
            const bool wantUav = (flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
            bool rtOk = !wantRt;
            if (wantRt) {
                D3D12_FEATURE_DATA_FORMAT_SUPPORT rtSupport{};
                const DXGI_FORMAT qRt = ResolveScarlettQueryFormat(typelessColor, /*forDepthStencil=*/false, /*forUav=*/false);
                rtOk = QueryFormatSupport(device, qRt, rtSupport) &&
                       ((rtSupport.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0);
            }
            bool uavOk = !wantUav;
            if (wantUav) {
                D3D12_FEATURE_DATA_FORMAT_SUPPORT uavSupport{};
                const DXGI_FORMAT qUav = ResolveScarlettQueryFormat(typelessColor, /*forDepthStencil=*/false, /*forUav=*/true);
                uavOk = QueryFormatSupport(device, qUav, uavSupport) && SupportsTypedUavStore(uavSupport);
                if (!uavOk) {
                    D3D12_FEATURE_DATA_FORMAT_SUPPORT origUavSupport{};
                    const bool origHasUav = QueryFormatSupport(device, native.Format, origUavSupport) &&
                                            SupportsTypedUavStore(origUavSupport);
                    uavOk = !origHasUav;
                }
            }
            if (rtOk && uavOk) {
                native.Format = typelessColor;
                formatPromoted = true;
            }
        }
    }

    if (flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT uavSupport{};
        const DXGI_FORMAT uavFormat = ResolveScarlettQueryFormat(native.Format, /*forDepthStencil=*/false, /*forUav=*/true);
        if (!QueryFormatSupport(device, uavFormat, uavSupport) || !SupportsTypedUavStore(uavSupport)) {
            flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        }
    }

    native.Flags = static_cast<D3D12_RESOURCE_FLAGS>(flags);
    populateInfo(native);
    return native;
}

inline const D3D12_CLEAR_VALUE* SanitizeScarlettClearValue(
    const D3D12_RESOURCE_DESC& nativeDesc, const D3D12_CLEAR_VALUE* requested,
    D3D12_CLEAR_VALUE& outClear) noexcept
{
    outClear = {};
    if (!requested || nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return nullptr;
    }
    const bool hasRt = (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
    const bool hasDs = (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    if (!hasRt && !hasDs) {
        return nullptr;
    }
    if (nativeDesc.Format == DXGI_FORMAT_UNKNOWN || IsTypelessDxgiFormat(nativeDesc.Format)) {
        return nullptr;
    }

    D3D12_CLEAR_VALUE snapshot{};
    SIZE_T copied = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), requested, &snapshot, sizeof(snapshot), &copied) ||
        copied != sizeof(snapshot)) {
        return nullptr;
    }

    const DXGI_FORMAT translated = TranslateScarlettFormatToDesktop(
        snapshot.Format, hasDs ? ScarlettFormatUse::DepthStencil : ScarlettFormatUse::RenderTarget);
    if (translated == DXGI_FORMAT_UNKNOWN || IsTypelessDxgiFormat(translated)) {
        return nullptr;
    }
    if (translated != nativeDesc.Format) {
        return nullptr;
    }
    if (hasDs != IsDepthStencilDxgiFormat(translated)) {
        return nullptr;
    }

    outClear = snapshot;
    outClear.Format = translated;
    return &outClear;
}

inline void TranslateScarlettHeapProperties(
    const D3D12_HEAP_PROPERTIES* requested, const D3D12_RESOURCE_DESC& nativeDesc,
    D3D12_HEAP_PROPERTIES& outHeap, D3D12_RESOURCE_STATES& outInitialState,
    bool& outIsDefaultHeap) noexcept
{
    outHeap = {};
    outHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    outHeap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    outHeap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    outHeap.CreationNodeMask = 1u;
    outHeap.VisibleNodeMask = 1u;
    outInitialState = D3D12_RESOURCE_STATE_COMMON;
    outIsDefaultHeap = true;

    if (!requested) {
        return;
    }
    if (nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        nativeDesc.Flags != D3D12_RESOURCE_FLAG_NONE) {
        return;
    }

    D3D12_HEAP_PROPERTIES snapshot{};
    SIZE_T copied = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), requested, &snapshot, sizeof(snapshot), &copied) ||
        copied != sizeof(snapshot)) {
        return;
    }

    switch (snapshot.Type) {
    case D3D12_HEAP_TYPE_UPLOAD:
        outHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        outInitialState = D3D12_RESOURCE_STATE_GENERIC_READ;
        outIsDefaultHeap = false;
        break;
    case D3D12_HEAP_TYPE_READBACK:
        outHeap.Type = D3D12_HEAP_TYPE_READBACK;
        outInitialState = D3D12_RESOURCE_STATE_COPY_DEST;
        outIsDefaultHeap = false;
        break;
    case D3D12_HEAP_TYPE_CUSTOM:
        if (snapshot.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE) {
            outHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
            outInitialState = D3D12_RESOURCE_STATE_GENERIC_READ;
            outIsDefaultHeap = false;
        }
        // WRITE_BACK and other custom properties stay on DEFAULT + UMA proxy
        // so both CPU Map and GPU access remain valid without READBACK limits.
        break;
    case D3D12_HEAP_TYPE_DEFAULT:
    default:
        break;
    }
}

inline UINT64 ComputeScarlettBackingBytes(
    ID3D12Device& desktop, const D3D12_RESOURCE_DESC& requested,
    const D3D12_RESOURCE_DESC& native) noexcept
{
    using namespace scarlett_format_policy_detail;

    UINT64 bytes = 0;
    const auto info = desktop.GetResourceAllocationInfo(1u, 1u, &native);
    if (info.SizeInBytes != 0ull && info.SizeInBytes != UINT64_MAX) {
        bytes = info.SizeInBytes;
    }

    if (native.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        bytes = (std::max)(bytes, requested.Width);
        bytes = (std::max)(bytes, native.Width);
        return bytes;
    }

    if (bytes == 0ull) {
        const UINT64 width = requested.Width ? requested.Width : 1ull;
        const UINT64 height = requested.Height ? requested.Height : 1ull;
        const UINT64 depth = requested.DepthOrArraySize ? requested.DepthOrArraySize : 1ull;
        const UINT64 fallback = SafeMulU64(SafeMulU64(width, height), SafeMulU64(depth, 16ull));
        if (fallback != UINT64_MAX) {
            bytes = fallback;
        }
    }

    if (native.SampleDesc.Count <= 1u && native.Format != DXGI_FORMAT_UNKNOWN) {
        const UINT mipLevels = ComputeEffectiveMipLevels(native);
        const UINT arraySize = (native.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
            ? 1u
            : (native.DepthOrArraySize ? native.DepthOrArraySize : 1u);
        const UINT planeCount = QueryFormatPlaneCount(desktop, native.Format);
        const UINT64 subresourceCount64 = SafeMulU64(SafeMulU64(mipLevels, arraySize), planeCount);
        if (subresourceCount64 > 0ull && subresourceCount64 <= 65536ull) {
            const UINT numSubresources = static_cast<UINT>(subresourceCount64);
            UINT64 totalBytes = 0ull;
            desktop.GetCopyableFootprints(&native, 0u, numSubresources, 0ull, nullptr, nullptr, nullptr, &totalBytes);
            if (totalBytes != 0ull && totalBytes != UINT64_MAX) {
                UINT64 paddedTotal = totalBytes;
                D3D12_PLACED_SUBRESOURCE_FOOTPRINT lastFp{};
                UINT lastRows = 0u;
                UINT64 lastRowSize = 0ull;
                UINT64 lastTotal = 0ull;
                desktop.GetCopyableFootprints(
                    &native, numSubresources - 1u, 1u, 0ull, &lastFp, &lastRows, &lastRowSize, &lastTotal);
                if (lastTotal != UINT64_MAX && lastFp.Footprint.RowPitch > lastRowSize) {
                    const UINT64 tailPad = static_cast<UINT64>(lastFp.Footprint.RowPitch) - lastRowSize;
                    if (paddedTotal <= UINT64_MAX - tailPad) {
                        paddedTotal += tailPad;
                    }
                }
                bytes = (std::max)(bytes, paddedTotal);
            }

            // Also ensure subresource 0 linear 256B-aligned row pitch footprint is covered.
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp0{};
            UINT rows0 = 0u;
            UINT64 total0 = 0ull;
            desktop.GetCopyableFootprints(&native, 0u, 1u, 0ull, &fp0, &rows0, nullptr, &total0);
            if (total0 != UINT64_MAX) {
                const UINT64 linearRowPitch =
                    (static_cast<UINT64>(fp0.Footprint.RowPitch) + (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1ull)) &
                    ~static_cast<UINT64>(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1ull);
                const UINT64 linearSliceBytes = SafeMulU64(SafeMulU64(linearRowPitch, rows0), fp0.Footprint.Depth);
                const UINT64 linearAllSlices = SafeMulU64(linearSliceBytes, arraySize);
                if (linearAllSlices != UINT64_MAX) {
                    bytes = (std::max)(bytes, linearAllSlices);
                }
            }
        }
    }

    const UINT reqSamples = requested.SampleDesc.Count ? requested.SampleDesc.Count : 1u;
    const UINT natSamples = native.SampleDesc.Count ? native.SampleDesc.Count : 1u;
    if (reqSamples > natSamples) {
        const UINT64 scale = (static_cast<UINT64>(reqSamples) + natSamples - 1u) / natSamples;
        if (scale > 1u && bytes <= UINT64_MAX / scale) {
            bytes *= scale;
        }
    }

    return bytes;
}

// Thread-safe interval table tracking title virtual address ranges registered
// through Scarlett device slot 0x250 (RegisterAddressRangeX).
class ScarlettAddressRangeTable final {
public:
    struct Stats {
        UINT64 registeredRanges = 0;
        UINT64 totalPages = 0;
        UINT64 totalBytes = 0;
    };

    HRESULT Register(const void* address, UINT pages, const ScarlettAddressRange& validatedRange) noexcept
    {
        if (!address || pages == 0u) {
            return E_INVALIDARG;
        }
        const UINT64 begin = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(address));
        if ((begin % kScarlettAddressPageBytes) != 0ull) {
            return E_INVALIDARG;
        }
        const UINT64 rangeBytes = static_cast<UINT64>(pages) * static_cast<UINT64>(kScarlettAddressPageBytes);
        if (rangeBytes == 0ull || begin > UINT64_MAX - rangeBytes) {
            return E_INVALIDARG;
        }
        if (validatedRange.begin != 0u || validatedRange.bytes != 0u) {
            if (static_cast<UINT64>(validatedRange.begin) != begin ||
                static_cast<UINT64>(validatedRange.bytes) != rangeBytes) {
                return E_INVALIDARG;
            }
        }

        try {
            AcquireSRWLockExclusive(&lock_);
            struct UnlockGuard {
                SRWLOCK* l;
                ~UnlockGuard() noexcept { ReleaseSRWLockExclusive(l); }
            } guard{&lock_};
            const auto key = std::make_pair(begin, rangeBytes);
            const auto existing = entries_.find(key);
            if (existing != entries_.end()) {
                existing->second.validatedRange = validatedRange;
                return S_OK;
            }

            entries_.emplace(key, Entry{begin, rangeBytes, pages, validatedRange});
            MergeCoverageLocked(begin, begin + rangeBytes);
            ++stats_.registeredRanges;
            stats_.totalPages += pages;
            stats_.totalBytes += rangeBytes;
            return S_OK;
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }

    [[nodiscard]] bool Contains(UINT64 address, UINT64 bytes = 1ull) const noexcept
    {
        if (!address || !bytes || bytes > UINT64_MAX - address) {
            return false;
        }
        const UINT64 end = address + bytes;
        AcquireSRWLockShared(&lock_);
        struct SharedGuard {
            SRWLOCK* l;
            ~SharedGuard() noexcept { ReleaseSRWLockShared(l); }
        } guard{&lock_};
        if (mergedCoverage_.empty()) {
            return false;
        }
        auto it = mergedCoverage_.upper_bound(address);
        if (it == mergedCoverage_.begin()) {
            return false;
        }
        --it;
        return it->first <= address && end <= it->second;
    }

    // Returns the exclusive end of the merged registered range covering address.
    [[nodiscard]] bool QueryContainingRangeEnd(UINT64 address, UINT64& outEnd) const noexcept
    {
        outEnd = 0ull;
        if (!address) {
            return false;
        }
        AcquireSRWLockShared(&lock_);
        struct SharedGuard {
            SRWLOCK* l;
            ~SharedGuard() noexcept { ReleaseSRWLockShared(l); }
        } guard{&lock_};
        if (mergedCoverage_.empty()) {
            return false;
        }
        auto it = mergedCoverage_.upper_bound(address);
        if (it == mergedCoverage_.begin()) {
            return false;
        }
        --it;
        if (it->first <= address && address < it->second) {
            outEnd = it->second;
            return true;
        }
        return false;
    }

    [[nodiscard]] Stats SnapshotStats() const noexcept
    {
        AcquireSRWLockShared(&lock_);
        struct SharedGuard {
            SRWLOCK* l;
            ~SharedGuard() noexcept { ReleaseSRWLockShared(l); }
        } guard{&lock_};
        return stats_;
    }

    void Clear() noexcept
    {
        AcquireSRWLockExclusive(&lock_);
        entries_.clear();
        mergedCoverage_.clear();
        stats_ = {};
        ReleaseSRWLockExclusive(&lock_);
    }

private:
    struct Entry {
        UINT64 begin = 0;
        UINT64 bytes = 0;
        UINT pages = 0;
        ScarlettAddressRange validatedRange{};
    };

    void MergeCoverageLocked(UINT64 begin, UINT64 end)
    {
        auto it = mergedCoverage_.lower_bound(begin);
        if (it != mergedCoverage_.begin()) {
            auto prev = it;
            --prev;
            if (prev->second >= begin) {
                begin = prev->first;
                end = (std::max)(end, prev->second);
                mergedCoverage_.erase(prev);
            }
        }
        while (it != mergedCoverage_.end() && it->first <= end) {
            end = (std::max)(end, it->second);
            it = mergedCoverage_.erase(it);
        }
        mergedCoverage_.emplace(begin, end);
    }

    mutable SRWLOCK lock_ = SRWLOCK_INIT;
    std::map<std::pair<UINT64, UINT64>, Entry> entries_;
    std::map<UINT64, UINT64> mergedCoverage_;
    Stats stats_{};
};

} // namespace pc_compat
