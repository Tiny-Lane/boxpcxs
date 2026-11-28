#pragma once

#include <cstddef>
#include <cstdint>

#pragma warning(push)
#pragma warning(disable : 4100 4201 4324 4458)
#include "../third_party/fidelityfx/include/ffx_api/ffx_api.h"
#include "../third_party/fidelityfx/include/ffx_api/ffx_api_types.h"
#include "../third_party/fidelityfx/include/ffx_api/ffx_upscale.h"
#include "../third_party/fidelityfx/include/ffx_api/dx12/ffx_api_dx12.h"
#pragma warning(pop)

namespace pc_compat::ffx_xbox {

// ---------------------------------------------------------------------------
// Xbox Scarlett FidelityFX API (ffx_api) ABI constants for:
//   - amd_fidelityfx_loader_xbox.dll
//   - amd_fidelityfx_upscaler_xbox.dll
// ---------------------------------------------------------------------------

// Xbox DX12 backend descriptor type (PC uses FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12 = 0x2).
// Layout is identical to ffxCreateBackendDX12Desc: { ffxApiHeader header; ID3D12Device* device; }.
inline constexpr uint64_t kFfxApiCreateContextDescTypeBackendDx12Xbox = 0x01000002ull;

// Xbox / FFX v2 general debug configuration descriptor (verified in loader @0x132e & upscaler @0x143d).
inline constexpr uint64_t kFfxApiConfigureDescTypeGlobalDebug2 = 0x00000007ull;
struct FfxConfigureDescGlobalDebug2 {
    ffxConfigureDescHeader header;
    uint64_t               effectId;   // +0x10: effect family mask (e.g. 0x10000 for upscale)
    ffxApiMessage          fpMessage;  // +0x18: callback
    uint32_t               debugLevel; // +0x20: FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_*
    uint32_t               reserved;
};

// Xbox null-context GPU memory usage query V2 (verified in upscaler @0x120d, @0x1659, @0x1909).
inline constexpr uint64_t kFfxApiQueryDescTypeUpscaleGetGpuMemoryUsageV2 = 0x00010009ull;
struct FfxQueryDescUpscaleGetGpuMemoryUsageV2 {
    ffxQueryDescHeader       header;
    void*                    device;                 // +0x10: ID3D12Device* (may be ScarlettDevice*)
    struct FfxApiDimensions2D maxRenderSize;         // +0x18
    struct FfxApiDimensions2D maxUpscaleSize;        // +0x20
    uint32_t                 flags;                  // +0x28
    uint32_t                 reserved;               // +0x2c
    FfxApiEffectMemoryUsage* gpuMemoryUsageUpscaler; // +0x30
};

// Xbox extended query 0x1000A (verified in upscaler @0x18ec & @0x1973; writes two uint64 outputs at +0x10/+0x18).
inline constexpr uint64_t kFfxApiQueryDescTypeUpscaleXboxExtendedA = 0x0001000Aull;
struct FfxQueryDescUpscaleXboxExtendedA {
    ffxQueryDescHeader header;
    uint64_t           value0; // +0x10
    uint64_t           value1; // +0x18
};

// Xbox upscale API version descriptor chained on ffxCreateContextDescUpscale::header.pNext
// (type=0x1000B, version=0x01001001).
// PC amd_fidelityfx_dx12.dll (FSR 3.1.4) does not recognize 0x1000B and rejects it with
// FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE, so the shim strips it before forwarding.
inline constexpr uint64_t kFfxApiCreateContextDescTypeUpscaleVersion = 0x0001000Bull;
struct FfxCreateContextDescUpscaleVersion {
    ffxCreateContextDescHeader header;
    uint32_t                   version;  // +0x10
    uint32_t                   reserved; // +0x14
};

// Supported PC FSR 3.1.4 flag masks.
inline constexpr uint32_t kFfxApiUpscaleCreateFlagsPcMask =
    FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE |
    FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS |
    FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION |
    FFX_UPSCALE_ENABLE_DEPTH_INVERTED |
    FFX_UPSCALE_ENABLE_DEPTH_INFINITE |
    FFX_UPSCALE_ENABLE_AUTO_EXPOSURE |
    FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION |
    FFX_UPSCALE_ENABLE_DEBUG_CHECKING |
    FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;

inline constexpr uint32_t kFfxApiUpscaleDispatchFlagsPcMask =
    FFX_UPSCALE_FLAG_DRAW_DEBUG_VIEW |
    FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB |
    FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_PQ;

// Scarlett-only DXGI formats that must be sanitized if seen before PC FFX format mapping.
inline constexpr uint32_t kScarlettDxgiFormatR10G10B10_7E3_A2_FLOAT = 116u;
inline constexpr uint32_t kScarlettDxgiFormatR10G10B10_6E4_A2_FLOAT = 117u;
inline constexpr uint32_t kScarlettDxgiFormatD16_UNORM_S8_UINT      = 118u;
inline constexpr uint32_t kScarlettDxgiFormatR16_UNORM_X8_TYPELESS  = 119u;
inline constexpr uint32_t kScarlettDxgiFormatX16_TYPELESS_G8_UINT   = 120u;

// ---------------------------------------------------------------------------
// Compile-time ABI layout verification for Scarlett ffx_api structs
// ---------------------------------------------------------------------------
static_assert(sizeof(ffxApiHeader) == 0x10, "ffxApiHeader size mismatch");
static_assert(sizeof(FfxApiResourceDescription) == 0x20, "FfxApiResourceDescription size mismatch");
static_assert(sizeof(FfxApiResource) == 0x30, "FfxApiResource size mismatch");
static_assert(offsetof(FfxApiResource, resource) == 0x00, "FfxApiResource::resource offset mismatch");
static_assert(offsetof(FfxApiResource, description) == 0x08, "FfxApiResource::description offset mismatch");
static_assert(offsetof(FfxApiResource, state) == 0x28, "FfxApiResource::state offset mismatch");

static_assert(sizeof(ffxCreateBackendDX12Desc) == 0x18, "ffxCreateBackendDX12Desc size mismatch");
static_assert(offsetof(ffxCreateBackendDX12Desc, device) == 0x10, "ffxCreateBackendDX12Desc::device offset mismatch");

static_assert(sizeof(ffxCreateContextDescUpscale) == 0x30, "ffxCreateContextDescUpscale size mismatch");
static_assert(offsetof(ffxCreateContextDescUpscale, flags) == 0x10, "flags offset mismatch");
static_assert(offsetof(ffxCreateContextDescUpscale, maxRenderSize) == 0x14, "maxRenderSize offset mismatch");
static_assert(offsetof(ffxCreateContextDescUpscale, maxUpscaleSize) == 0x1C, "maxUpscaleSize offset mismatch");
static_assert(offsetof(ffxCreateContextDescUpscale, fpMessage) == 0x28, "fpMessage offset mismatch");

static_assert(sizeof(ffxDispatchDescUpscale) == 0x1B0, "ffxDispatchDescUpscale size mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, commandList) == 0x10, "commandList offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, color) == 0x18, "color offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, depth) == 0x48, "depth offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, motionVectors) == 0x78, "motionVectors offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, exposure) == 0xA8, "exposure offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, reactive) == 0xD8, "reactive offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, transparencyAndComposition) == 0x108, "t&c offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, output) == 0x138, "output offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, jitterOffset) == 0x168, "jitterOffset offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, motionVectorScale) == 0x170, "motionVectorScale offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, renderSize) == 0x178, "renderSize offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, upscaleSize) == 0x180, "upscaleSize offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, enableSharpening) == 0x188, "enableSharpening offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, sharpness) == 0x18C, "sharpness offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, frameTimeDelta) == 0x190, "frameTimeDelta offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, preExposure) == 0x194, "preExposure offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, reset) == 0x198, "reset offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, cameraNear) == 0x19C, "cameraNear offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, cameraFar) == 0x1A0, "cameraFar offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, cameraFovAngleVertical) == 0x1A4, "cameraFovAngleVertical offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, viewSpaceToMetersFactor) == 0x1A8, "viewSpaceToMetersFactor offset mismatch");
static_assert(offsetof(ffxDispatchDescUpscale, flags) == 0x1AC, "flags offset mismatch");

static_assert(offsetof(FfxConfigureDescGlobalDebug2, effectId) == 0x10, "GlobalDebug2::effectId offset mismatch");
static_assert(offsetof(FfxConfigureDescGlobalDebug2, fpMessage) == 0x18, "GlobalDebug2::fpMessage offset mismatch");
static_assert(offsetof(FfxConfigureDescGlobalDebug2, debugLevel) == 0x20, "GlobalDebug2::debugLevel offset mismatch");
static_assert(offsetof(FfxQueryDescUpscaleGetGpuMemoryUsageV2, device) == 0x10, "GetGpuMemV2::device offset mismatch");
static_assert(offsetof(FfxQueryDescUpscaleGetGpuMemoryUsageV2, gpuMemoryUsageUpscaler) == 0x30, "GetGpuMemV2::out offset mismatch");

} // namespace pc_compat::ffx_xbox

