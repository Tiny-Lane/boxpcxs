#pragma once

#include "scarlett_resource_bridge.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <type_traits>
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

inline __declspec(noinline) bool CopyBytesSafeSehPolicy(
    void* dst, const void* src, SIZE_T bytes) noexcept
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
inline bool ReadStructSafePolicy(const T* src, T& out) noexcept
{
    static_assert(std::is_trivially_copyable_v<T>);
    out = {};
    if (!src) {
        return false;
    }
    if (!CopyBytesSafeSehPolicy(&out, src, sizeof(T))) {
        out = {};
        return false;
    }
    return true;
}

inline UINT64 PointerBloomBitsPolicy(const void* ptr) noexcept
{
    UINT64 h = static_cast<UINT64>(reinterpret_cast<uintptr_t>(ptr)) >> 4u;
    h ^= h >> 30u;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 27u;
    h *= 0x94D049BB133111EBull;
    h ^= h >> 31u;
    const UINT b0 = static_cast<UINT>(h & 63u);
    const UINT b1 = static_cast<UINT>((h >> 6u) & 63u);
    return (1ull << b0) | (1ull << b1);
}

// Zero-overhead bloom gate for resources tagged with kScarlettPackedHdrCastableGuid.
// Avoids COM GetPrivateData calls on the 99%+ of resources that are not packed HDR castable.
inline std::atomic<UINT64>& PackedHdrCastableBloomMask() noexcept
{
    static std::atomic<UINT64> s_mask{0ull};
    return s_mask;
}

inline bool QueryFormatSupport(ID3D12Device& device, DXGI_FORMAT fmt,
                               D3D12_FEATURE_DATA_FORMAT_SUPPORT& outSupport) noexcept
{
    if (fmt == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    const UINT idx = static_cast<UINT>(fmt);
    if (idx < 256u) {
        // Trivially destructible per-thread cache keyed by adapter LUID so hot
        // descriptor reconciliation and resource sanitization avoid repeated
        // CheckFeatureSupport COM calls into d3d12core.dll.
        struct FormatSupportTlsCache {
            LUID luid;
            bool valid;
            uint8_t state[256]; // 0=uncached, 1=succeeded, 2=failed
            uint32_t support1[256];
            uint32_t support2[256];
        };
        static_assert(std::is_trivially_destructible_v<FormatSupportTlsCache>);
        static thread_local FormatSupportTlsCache tls{};
        const LUID luid = device.GetAdapterLuid();
        if (!tls.valid || tls.luid.LowPart != luid.LowPart || tls.luid.HighPart != luid.HighPart) {
            tls.luid = luid;
            tls.valid = true;
            std::memset(tls.state, 0, sizeof(tls.state));
        }
        const uint8_t entryState = tls.state[idx];
        if (entryState == 1u) {
            outSupport.Format = fmt;
            outSupport.Support1 = static_cast<D3D12_FORMAT_SUPPORT1>(tls.support1[idx]);
            outSupport.Support2 = static_cast<D3D12_FORMAT_SUPPORT2>(tls.support2[idx]);
            return true;
        }
        if (entryState == 2u) {
            outSupport = {};
            outSupport.Format = fmt;
            return false;
        }
        outSupport = {};
        outSupport.Format = fmt;
        const bool ok = SUCCEEDED(
            device.CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &outSupport, sizeof(outSupport)));
        if (ok) {
            tls.support1[idx] = static_cast<uint32_t>(outSupport.Support1);
            tls.support2[idx] = static_cast<uint32_t>(outSupport.Support2);
            tls.state[idx] = 1u;
        } else {
            tls.state[idx] = 2u;
        }
        return ok;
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
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return DXGI_FORMAT_R32G32B32A32_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
        return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
        return DXGI_FORMAT_R32G32_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
        return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8X8_TYPELESS;
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
        return DXGI_FORMAT_R16G16_TYPELESS;
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
        return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
        return DXGI_FORMAT_R8G8_TYPELESS;
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
        return DXGI_FORMAT_R16_TYPELESS;
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
        return DXGI_FORMAT_R8_TYPELESS;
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
    // Fast-path known 1-plane and 2-plane DXGI formats to avoid per-resource
    // CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO) COM dispatch overhead.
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
        return 2u;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_A8_UNORM:
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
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
        return 1u;
    default:
        break;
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
                    // Only promote when the typeless query format also supports typed UAV
                    // stores, or when the original format did not support them either, so
                    // the post-promotion UAV flag check never strips a valid UAV flag.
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
    using namespace scarlett_format_policy_detail;

    outClear = {};
    if (!requested || nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return nullptr;
    }
    const bool hasRt = (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
    const bool hasDs = (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    if (!hasRt && !hasDs) {
        return nullptr;
    }
    if (nativeDesc.Format == DXGI_FORMAT_UNKNOWN) {
        return nullptr;
    }

    D3D12_CLEAR_VALUE snapshot{};
    if (!ReadStructSafePolicy(requested, snapshot)) {
        return nullptr;
    }

    const DXGI_FORMAT translated = TranslateScarlettFormatToDesktop(
        snapshot.Format, hasDs ? ScarlettFormatUse::DepthStencil : ScarlettFormatUse::RenderTarget);
    if (translated == DXGI_FORMAT_UNKNOWN || IsTypelessDxgiFormat(translated)) {
        return nullptr;
    }
    if (hasDs != IsDepthStencilDxgiFormat(translated)) {
        return nullptr;
    }
    if (!scarlett_resource_detail::IsCastCompatibleClearFormat(nativeDesc.Format, translated, hasDs)) {
        return nullptr;
    }

    outClear = snapshot;
    outClear.Format = translated;
    return &outClear;
}

// Private-data tag attached to native ID3D12Resource objects created with
// ID3D12Device10::CreateCommittedResource3 / CreatePlacedResource2 naming both
// R32_UINT and R9G9B9E5_SHAREDEXP in pCastableFormats (Relaxed Format Casting).
inline constexpr GUID kScarlettPackedHdrCastableGuid = {
    0x4c9a16d2u, 0x7b83u, 0x45b1u, {0xa4u, 0x2du, 0x89u, 0x10u, 0x6fu, 0xc3u, 0x52u, 0x19u}
};

// Returns true when the adapter supports D3D12 Relaxed Format Casting
// (D3D12_FEATURE_DATA_D3D12_OPTIONS12::RelaxedFormatCastingSupported) and
// ID3D12Device10 is available. Respects PC_COMPAT_RELAXED_FORMAT_CASTING=0.
inline bool SupportsRelaxedFormatCasting(ID3D12Device& device) noexcept
{
    static const bool s_envEnabled = []() noexcept -> bool {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"PC_COMPAT_RELAXED_FORMAT_CASTING", value, 2u) != 1u ||
               value[0] != L'0';
    }();
    if (!s_envEnabled) {
        return false;
    }

    struct RelaxedCastTlsCache {
        LUID luid;
        bool valid;
        bool supported;
    };
    static_assert(std::is_trivially_destructible_v<RelaxedCastTlsCache>);
    static thread_local RelaxedCastTlsCache tls{};
    const LUID luid = device.GetAdapterLuid();
    if (tls.valid && tls.luid.LowPart == luid.LowPart && tls.luid.HighPart == luid.HighPart) {
        return tls.supported;
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS12 opts12{};
    bool supported = SUCCEEDED(
        device.CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &opts12, sizeof(opts12))) &&
        opts12.RelaxedFormatCastingSupported != FALSE;
    if (supported) {
        Microsoft::WRL::ComPtr<ID3D12Device10> dev10;
        supported = SUCCEEDED(device.QueryInterface(IID_PPV_ARGS(dev10.GetAddressOf()))) && dev10 != nullptr;
    }
    tls.luid = luid;
    tls.valid = true;
    tls.supported = supported;
    return supported;
}

// Returns true when a sanitized texture descriptor can legally share a single
// native resource between R32_UINT / R32_TYPELESS and R9G9B9E5_SHAREDEXP views
// via ID3D12Device10::CreateCommittedResource3 + pCastableFormats, eliminating
// Alias Twin textures and buffer-mediated CopyTextureRegion syncs.
inline constexpr bool CanUseRelaxedPackedHdrCasting(
    const D3D12_RESOURCE_DESC& nativeDesc,
    DXGI_FORMAT originalScarlettFormat = DXGI_FORMAT_UNKNOWN) noexcept
{
    if (nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
        nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        return false;
    }
    if (nativeDesc.SampleDesc.Count != 1u || nativeDesc.SampleDesc.Quality != 0u) {
        return false;
    }
    if ((nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) {
        return false;
    }
    if (nativeDesc.Format == DXGI_FORMAT_R32_UINT) {
        return true;
    }
    if (nativeDesc.Format == DXGI_FORMAT_R32_TYPELESS) {
        // Only opt in for R32_UINT / R32_TYPELESS / unknown title formats; skip
        // depth or pure float allocations that never hold packed RGB9E5 bits.
        const DXGI_FORMAT origDesktop =
            TranslateScarlettFormatToDesktop(originalScarlettFormat, ScarlettFormatUse::Resource);
        return origDesktop == DXGI_FORMAT_UNKNOWN ||
               origDesktop == DXGI_FORMAT_R32_UINT ||
               origDesktop == DXGI_FORMAT_R32_TYPELESS;
    }
    if (nativeDesc.Format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP) {
        return (nativeDesc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) == 0;
    }
    return false;
}

// Populates the D3D12 pCastableFormats list for a packed HDR castable resource.
// Returns the number of entries written (0 if nativeFormat is not eligible).
inline constexpr UINT BuildPackedHdrCastableFormatList(
    DXGI_FORMAT nativeFormat,
    std::array<DXGI_FORMAT, 4>& outFormats) noexcept
{
    outFormats = {};
    if (nativeFormat == DXGI_FORMAT_R32_TYPELESS || nativeFormat == DXGI_FORMAT_R32_UINT) {
        outFormats[0] = DXGI_FORMAT_R32_UINT;
        outFormats[1] = DXGI_FORMAT_R32_FLOAT;
        outFormats[2] = DXGI_FORMAT_R32_SINT;
        outFormats[3] = DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
        return 4u;
    }
    if (nativeFormat == DXGI_FORMAT_R9G9B9E5_SHAREDEXP) {
        outFormats[0] = DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
        outFormats[1] = DXGI_FORMAT_R32_UINT;
        return 2u;
    }
    return 0u;
}

inline bool MarkResourcePackedHdrCastable(ID3D12Resource* native) noexcept
{
    if (!native) {
        return false;
    }
    const uint8_t tag = 1u;
    if (FAILED(native->SetPrivateData(kScarlettPackedHdrCastableGuid, sizeof(tag), &tag))) {
        return false;
    }
    scarlett_format_policy_detail::PackedHdrCastableBloomMask().fetch_or(
        scarlett_format_policy_detail::PointerBloomBitsPolicy(native),
        std::memory_order_release);
    return true;
}

inline bool IsResourcePackedHdrCastable(ID3D12Resource* native) noexcept
{
    if (!native) {
        return false;
    }
    const UINT64 bits = scarlett_format_policy_detail::PointerBloomBitsPolicy(native);
    const UINT64 mask = scarlett_format_policy_detail::PackedHdrCastableBloomMask().load(
        std::memory_order_acquire);
    if ((mask & bits) != bits) {
        return false;
    }
    uint8_t tag = 0u;
    UINT size = sizeof(tag);
    return SUCCEEDED(native->GetPrivateData(kScarlettPackedHdrCastableGuid, &size, &tag)) &&
           size == sizeof(tag) && tag == 1u;
}

inline D3D12_RESOURCE_DESC1 ToResourceDesc1(const D3D12_RESOURCE_DESC& desc) noexcept
{
    D3D12_RESOURCE_DESC1 desc1{};
    desc1.Dimension = desc.Dimension;
    desc1.Alignment = desc.Alignment;
    desc1.Width = desc.Width;
    desc1.Height = desc.Height;
    desc1.DepthOrArraySize = desc.DepthOrArraySize;
    desc1.MipLevels = desc.MipLevels;
    desc1.Format = desc.Format;
    desc1.SampleDesc = desc.SampleDesc;
    desc1.Layout = desc.Layout;
    desc1.Flags = desc.Flags;
    return desc1;
}

// Maps queue-agnostic legacy initial states to matching D3D12_BARRIER_LAYOUT
// values for CreateCommittedResource3 / CreatePlacedResource2 interop with
// legacy ResourceBarrier transitions.
inline constexpr bool TryMapLegacyStateToBarrierLayout(
    D3D12_RESOURCE_STATES initialState,
    D3D12_BARRIER_LAYOUT& outLayout) noexcept
{
    switch (initialState) {
    case D3D12_RESOURCE_STATE_COMMON:
        outLayout = D3D12_BARRIER_LAYOUT_COMMON;
        return true;
    case D3D12_RESOURCE_STATE_UNORDERED_ACCESS:
        outLayout = D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS;
        return true;
    case D3D12_RESOURCE_STATE_RENDER_TARGET:
        outLayout = D3D12_BARRIER_LAYOUT_RENDER_TARGET;
        return true;
    case D3D12_RESOURCE_STATE_COPY_DEST:
        outLayout = D3D12_BARRIER_LAYOUT_COPY_DEST;
        return true;
    case D3D12_RESOURCE_STATE_COPY_SOURCE:
        outLayout = D3D12_BARRIER_LAYOUT_COPY_SOURCE;
        return true;
    case D3D12_RESOURCE_STATE_GENERIC_READ:
        outLayout = D3D12_BARRIER_LAYOUT_GENERIC_READ;
        return true;
    default:
        if (initialState == (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)) {
            outLayout = D3D12_BARRIER_LAYOUT_SHADER_RESOURCE;
            return true;
        }
        return false;
    }
}

// Attempts to create a committed texture via ID3D12Device10::CreateCommittedResource3
// with a packed-HDR castable format list ({R32_UINT, R32_FLOAT, R32_SINT, R9G9B9E5_SHAREDEXP})
// so R32_UINT UAVs and R9G9B9E5_SHAREDEXP SRVs share one native resource with zero copies.
// Returns:
//   S_OK    : created and tagged with kScarlettPackedHdrCastableGuid
//   S_FALSE : not applicable, unsupported on adapter, or non-COMMON initial state;
//             caller should proceed with standard CreateCommittedResource
//   FAILED  : CreateCommittedResource3 failed with a hard error (e.g. E_OUTOFMEMORY)
inline HRESULT TryCreatePackedHdrCastableCommittedResource(
    ID3D12Device& device,
    const D3D12_HEAP_PROPERTIES& heapProps,
    D3D12_HEAP_FLAGS heapFlags,
    const D3D12_RESOURCE_DESC& nativeDesc,
    D3D12_RESOURCE_STATES initialState,
    const D3D12_CLEAR_VALUE* clearValue,
    DXGI_FORMAT originalScarlettFormat,
    REFIID riid,
    void** ppvResource) noexcept
{
    if (!ppvResource) {
        return E_POINTER;
    }
    *ppvResource = nullptr;
    D3D12_BARRIER_LAYOUT initialLayout = D3D12_BARRIER_LAYOUT_COMMON;
    if (!TryMapLegacyStateToBarrierLayout(initialState, initialLayout) ||
        !CanUseRelaxedPackedHdrCasting(nativeDesc, originalScarlettFormat) ||
        !SupportsRelaxedFormatCasting(device)) {
        return S_FALSE;
    }
    Microsoft::WRL::ComPtr<ID3D12Device10> dev10;
    if (FAILED(device.QueryInterface(IID_PPV_ARGS(dev10.GetAddressOf()))) || !dev10) {
        return S_FALSE;
    }
    std::array<DXGI_FORMAT, 4> castable{};
    const UINT castCount = BuildPackedHdrCastableFormatList(nativeDesc.Format, castable);
    if (castCount == 0u) {
        return S_FALSE;
    }
    const D3D12_RESOURCE_DESC1 desc1 = ToResourceDesc1(nativeDesc);
    Microsoft::WRL::ComPtr<ID3D12Resource> created;
    const HRESULT hr = dev10->CreateCommittedResource3(
        &heapProps,
        heapFlags,
        &desc1,
        initialLayout,
        clearValue,
        nullptr,
        castCount,
        castable.data(),
        IID_PPV_ARGS(created.GetAddressOf()));
    if (FAILED(hr) || !created) {
        // Preserve E_OUTOFMEMORY for caller OOM recovery; fall back on validation/driver rejections.
        return (hr == E_OUTOFMEMORY) ? hr : S_FALSE;
    }
    if (!MarkResourcePackedHdrCastable(created.Get())) {
        return S_FALSE;
    }
    const HRESULT qiHr = created->QueryInterface(riid, ppvResource);
    return SUCCEEDED(qiHr) ? S_OK : qiHr;
}

// Drop-in committed resource creator that prefers Relaxed Format Casting for
// packed HDR textures and transparently falls back to CreateCommittedResource.
inline HRESULT CreateCommittedResourcePreferPackedHdrCast(
    ID3D12Device& device,
    const D3D12_HEAP_PROPERTIES& heapProps,
    D3D12_HEAP_FLAGS heapFlags,
    const D3D12_RESOURCE_DESC& nativeDesc,
    D3D12_RESOURCE_STATES initialState,
    const D3D12_CLEAR_VALUE* clearValue,
    DXGI_FORMAT originalScarlettFormat,
    REFIID riid,
    void** ppvResource,
    bool* outUsedRelaxedCast = nullptr) noexcept
{
    if (outUsedRelaxedCast) {
        *outUsedRelaxedCast = false;
    }
    const HRESULT castHr = TryCreatePackedHdrCastableCommittedResource(
        device, heapProps, heapFlags, nativeDesc, initialState, clearValue,
        originalScarlettFormat, riid, ppvResource);
    if (castHr == S_OK) {
        if (outUsedRelaxedCast) {
            *outUsedRelaxedCast = true;
        }
        return S_OK;
    }
    if (castHr == E_OUTOFMEMORY) {
        return castHr;
    }
    return device.CreateCommittedResource(
        &heapProps, heapFlags, &nativeDesc, initialState, clearValue, riid, ppvResource);
}

// Attempts to create a placed texture via ID3D12Device10::CreatePlacedResource2
// with a packed-HDR castable format list so pooled UMA textures can also share
// one native resource across R32_UINT / R32_TYPELESS and R9G9B9E5_SHAREDEXP views.
// Returns S_OK on castable creation, S_FALSE to fall back, or E_OUTOFMEMORY.
inline HRESULT TryCreatePackedHdrCastablePlacedResource(
    ID3D12Device& device,
    ID3D12Heap& heap,
    UINT64 heapOffset,
    const D3D12_RESOURCE_DESC& nativeDesc,
    D3D12_RESOURCE_STATES initialState,
    const D3D12_CLEAR_VALUE* clearValue,
    DXGI_FORMAT originalScarlettFormat,
    REFIID riid,
    void** ppvResource) noexcept
{
    if (!ppvResource) {
        return E_POINTER;
    }
    *ppvResource = nullptr;
    D3D12_BARRIER_LAYOUT initialLayout = D3D12_BARRIER_LAYOUT_COMMON;
    if (!TryMapLegacyStateToBarrierLayout(initialState, initialLayout) ||
        !CanUseRelaxedPackedHdrCasting(nativeDesc, originalScarlettFormat) ||
        !SupportsRelaxedFormatCasting(device)) {
        return S_FALSE;
    }
    Microsoft::WRL::ComPtr<ID3D12Device10> dev10;
    if (FAILED(device.QueryInterface(IID_PPV_ARGS(dev10.GetAddressOf()))) || !dev10) {
        return S_FALSE;
    }
    std::array<DXGI_FORMAT, 4> castable{};
    const UINT castCount = BuildPackedHdrCastableFormatList(nativeDesc.Format, castable);
    if (castCount == 0u) {
        return S_FALSE;
    }
    const D3D12_RESOURCE_DESC1 desc1 = ToResourceDesc1(nativeDesc);
    Microsoft::WRL::ComPtr<ID3D12Resource> created;
    const HRESULT hr = dev10->CreatePlacedResource2(
        &heap,
        heapOffset,
        &desc1,
        initialLayout,
        clearValue,
        castCount,
        castable.data(),
        IID_PPV_ARGS(created.GetAddressOf()));
    if (FAILED(hr) || !created) {
        return (hr == E_OUTOFMEMORY) ? hr : S_FALSE;
    }
    if (!MarkResourcePackedHdrCastable(created.Get())) {
        return S_FALSE;
    }
    const HRESULT qiHr = created->QueryInterface(riid, ppvResource);
    return SUCCEEDED(qiHr) ? S_OK : qiHr;
}

// Drop-in placed resource creator that prefers Relaxed Format Casting for
// packed HDR textures and transparently falls back to CreatePlacedResource.
inline HRESULT CreatePlacedResourcePreferPackedHdrCast(
    ID3D12Device& device,
    ID3D12Heap& heap,
    UINT64 heapOffset,
    const D3D12_RESOURCE_DESC& nativeDesc,
    D3D12_RESOURCE_STATES initialState,
    const D3D12_CLEAR_VALUE* clearValue,
    DXGI_FORMAT originalScarlettFormat,
    REFIID riid,
    void** ppvResource,
    bool* outUsedRelaxedCast = nullptr) noexcept
{
    if (outUsedRelaxedCast) {
        *outUsedRelaxedCast = false;
    }
    const HRESULT castHr = TryCreatePackedHdrCastablePlacedResource(
        device, heap, heapOffset, nativeDesc, initialState, clearValue,
        originalScarlettFormat, riid, ppvResource);
    if (castHr == S_OK) {
        if (outUsedRelaxedCast) {
            *outUsedRelaxedCast = true;
        }
        return S_OK;
    }
    if (castHr == E_OUTOFMEMORY) {
        return castHr;
    }
    return device.CreatePlacedResource(
        &heap, heapOffset, &nativeDesc, initialState, clearValue, riid, ppvResource);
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
    if (!scarlett_format_policy_detail::ReadStructSafePolicy(requested, snapshot)) {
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
