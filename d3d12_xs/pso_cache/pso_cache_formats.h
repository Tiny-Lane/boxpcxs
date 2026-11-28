#pragma once

#include <d3d12.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <cstdint>

namespace pc_compat {

// ---------------------------------------------------------------------------
// Debug Layer #646 Helper: Guarded GetDescriptorHandleIncrementSize
// ---------------------------------------------------------------------------
// Evidence (game_scarlett_master.exe+0x2478E3D..0x2478E9A):
//   Startup queries ID3D12Device::GetDescriptorHandleIncrementSize (vtable +0x78)
//   for edx = 0, 1, 2, 3, and 4 (D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES), discarding
//   the return value for 1..4. Forwarding type >= NUM_TYPES directly to Desktop
//   D3D12 returns 0 after emitting D3D12 ERROR #646 (INVALID_DESCRIPTOR_HANDLE).

inline constexpr bool IsValidDesktopDescriptorHeapType(D3D12_DESCRIPTOR_HEAP_TYPE type) noexcept
{
    return static_cast<UINT>(type) < static_cast<UINT>(D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES);
}

inline UINT GetDesktopDescriptorHandleIncrementSizeSafe(
    ID3D12Device* device,
    D3D12_DESCRIPTOR_HEAP_TYPE type,
    bool* outInvalidType = nullptr) noexcept
{
    const bool valid = IsValidDesktopDescriptorHeapType(type);
    if (outInvalidType) {
        *outInvalidType = !valid;
    }
    if (!device || !valid) {
        return 0u;
    }
    return device->GetDescriptorHandleIncrementSize(type);
}

// ---------------------------------------------------------------------------
// Debug Layer #1477 Helper: Unused DSVFormat Normalization (Diagnostic Generic Only)
// ---------------------------------------------------------------------------
// Evidence (startup_d3d12_debug_20261124_073844.txt):
//   All 31,671 #1477 warnings come 1:1 from CreateGraphicsStreamX (0x2B0) generic
//   diagnostic PSOs with DepthEnable=FALSE, StencilEnable=FALSE, dummy PS (never
//   writes SV_Depth), and DSVFormat=DXGI_FORMAT_D32_FLOAT_S8X24_UINT (20).
//   Only known concrete depth-stencil formats are cleared so invalid/corrupt
//   formats still fail closed inside D3D12 validation.

inline constexpr bool IsKnownDesktopDepthStencilFormat(DXGI_FORMAT format) noexcept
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

inline constexpr bool IsValidDesktopPsoDsvFormat(DXGI_FORMAT format) noexcept
{
    return format == DXGI_FORMAT_UNKNOWN || IsKnownDesktopDepthStencilFormat(format);
}

inline bool NormalizeUnusedDiagnosticDsvFormat(D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept
{
    if (desc.DepthStencilState.DepthEnable == FALSE &&
        desc.DepthStencilState.StencilEnable == FALSE &&
        IsKnownDesktopDepthStencilFormat(desc.DSVFormat)) {
        desc.DSVFormat = DXGI_FORMAT_UNKNOWN;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Debug Layer #679 & #677 Helpers: RTV Component Class & PS Output Signature
// ---------------------------------------------------------------------------
// Evidence (verify_20261126_post_full_dbg/report.txt):
//   - 30x WARNING #679 (CREATEGRAPHICSPIPELINESTATE_RENDERTARGETVIEW_NOT_SET):
//     depth-only / shadow / occlusion PSOs (NumRenderTargets == 0 or all-UNKNOWN)
//     bound a generic placeholder PS writing SV_Target0.
//   - 16x WARNING #677 (CREATEGRAPHICSPIPELINESTATE_PS_OUTPUT_TYPE_MISMATCH):
//     integer RTVs (R32_UINT, R16_UINT, R8_UINT, R32G32_UINT, R32G32B32A32_UINT,
//     and SINT equivalents) bound a float4 SV_Target0 placeholder PS.

enum class DiagnosticRtvComponentClass : uint8_t {
    None = 0u,  // Unbound / DXGI_FORMAT_UNKNOWN or slot >= NumRenderTargets
    Float = 1u, // UNORM / SNORM / FLOAT / SRGB
    Uint = 2u,  // DXGI_FORMAT_*_UINT
    Sint = 3u,  // DXGI_FORMAT_*_SINT
};

inline constexpr DiagnosticRtvComponentClass ClassifyDiagnosticRtvComponentClass(
    DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_UNKNOWN:
        return DiagnosticRtvComponentClass::None;
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R8_UINT:
        return DiagnosticRtvComponentClass::Uint;
    case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8_SINT:
        return DiagnosticRtvComponentClass::Sint;
    default:
        return DiagnosticRtvComponentClass::Float;
    }
}

inline constexpr bool IsIntegerDxgiRtvFormat(DXGI_FORMAT format) noexcept
{
    const DiagnosticRtvComponentClass cls = ClassifyDiagnosticRtvComponentClass(format);
    return cls == DiagnosticRtvComponentClass::Uint || cls == DiagnosticRtvComponentClass::Sint;
}

// Packs each active RTV slot [0..7] component class into 2 bits (16-bit mask).
// Returns 0 when PS is absent, NumRenderTargets == 0, or all active RTV slots
// are DXGI_FORMAT_UNKNOWN (in which case placeholder PS must be null to avoid #679).
inline uint16_t ComputeDiagnosticPsOutputSignatureMask(
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept
{
    if (desc.PS.BytecodeLength == 0u || desc.NumRenderTargets == 0u) {
        return 0u;
    }
    uint16_t mask = 0u;
    const UINT count = std::min<UINT>(desc.NumRenderTargets, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
    for (UINT i = 0u; i < count; ++i) {
        const uint16_t cls = static_cast<uint16_t>(ClassifyDiagnosticRtvComponentClass(desc.RTVFormats[i]));
        mask = static_cast<uint16_t>(mask | static_cast<uint16_t>(cls << (i * 2u)));
    }
    return mask;
}

// ---------------------------------------------------------------------------
// Debug Layer #676 & Scarlett Format Helpers: RTV & Scarlett-DSV Normalization
// ---------------------------------------------------------------------------
// Live 0x2B0 streams can pass DXGI_FORMAT_R9G9B9E5_SHAREDEXP (67), Scarlett-only
// HDR formats (116/117/118), Scarlett-only D16_UNORM_S8_UINT (118/119), or
// non-render-target formats (typeless/BC) in diagnostic PSO descriptors.
// Normalizing unsupported RTV/DSV formats before PSO creation prevents D3D12
// ERROR #676 without mutating title-owned buffers or breaking key deduplication.

namespace diagnostic_pso_detail {

inline constexpr UINT kScarlettDxgiFormatR10G10B10_7E3_A2_FLOAT_116 = 116u;
inline constexpr UINT kScarlettDxgiFormatR10G10B10_HDR_117 = 117u;
inline constexpr UINT kScarlettDxgiFormatR10G10B10_HDR_118 = 118u;
inline constexpr UINT kScarlettDxgiFormatD16_UNORM_S8_UINT_118 = 118u;
inline constexpr UINT kScarlettDxgiFormatD16_UNORM_S8_UINT_119 = 119u;

inline constexpr bool IsKnownDesktopDxgiFormatValue(UINT raw) noexcept
{
    return raw <= 115u ||
           (raw >= 130u && raw <= 132u) ||
           (raw >= 189u && raw <= 191u);
}

inline bool QueryDesktopRtvFormatSupport(ID3D12Device* device, DXGI_FORMAT format) noexcept
{
    const UINT raw = static_cast<UINT>(format);
    if (raw == 0u || !IsKnownDesktopDxgiFormatValue(raw) || !device) {
        return false;
    }
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
    support.Format = format;
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)))) {
        return false;
    }
    return (support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0;
}

template <typename SupportPredicate>
inline bool NormalizeDiagnosticRtvFormatsWithPredicate(
    D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    SupportPredicate&& isRtvSupported) noexcept
{
    bool normalized = false;
    const UINT count = std::min<UINT>(desc.NumRenderTargets, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT);
    for (UINT i = 0u; i < count; ++i) {
        const DXGI_FORMAT fmt = desc.RTVFormats[i];
        const UINT raw = static_cast<UINT>(fmt);
        if (raw == kScarlettDxgiFormatR10G10B10_7E3_A2_FLOAT_116 ||
            raw == kScarlettDxgiFormatR10G10B10_HDR_117 ||
            raw == kScarlettDxgiFormatR10G10B10_HDR_118) {
            desc.RTVFormats[i] = DXGI_FORMAT_R10G10B10A2_UNORM;
            normalized = true;
        } else if (fmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP) {
            if (isRtvSupported(DXGI_FORMAT_R11G11B10_FLOAT)) {
                desc.RTVFormats[i] = DXGI_FORMAT_R11G11B10_FLOAT;
            } else if (isRtvSupported(DXGI_FORMAT_R16G16B16A16_FLOAT)) {
                desc.RTVFormats[i] = DXGI_FORMAT_R16G16B16A16_FLOAT;
            } else {
                desc.RTVFormats[i] = DXGI_FORMAT_R8G8B8A8_UNORM;
            }
            normalized = true;
        } else if (fmt != DXGI_FORMAT_UNKNOWN) {
            if (!isRtvSupported(fmt) && fmt != DXGI_FORMAT_R8G8B8A8_UNORM) {
                desc.RTVFormats[i] = DXGI_FORMAT_R8G8B8A8_UNORM;
                normalized = true;
            }
        }
    }
    for (UINT i = count; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (desc.RTVFormats[i] != DXGI_FORMAT_UNKNOWN) {
            desc.RTVFormats[i] = DXGI_FORMAT_UNKNOWN;
            normalized = true;
        }
    }
    if (count > 0u) {
        bool anyConcrete = false;
        for (UINT i = 0u; i < count; ++i) {
            if (desc.RTVFormats[i] != DXGI_FORMAT_UNKNOWN) {
                anyConcrete = true;
                break;
            }
        }
        if (!anyConcrete) {
            desc.NumRenderTargets = 0u;
            normalized = true;
        }
    }
    return normalized;
}

} // namespace diagnostic_pso_detail

inline bool NormalizeScarlettDiagnosticDsvFormat(D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept
{
    const UINT raw = static_cast<UINT>(desc.DSVFormat);
    if (raw == diagnostic_pso_detail::kScarlettDxgiFormatD16_UNORM_S8_UINT_118 ||
        raw == diagnostic_pso_detail::kScarlettDxgiFormatD16_UNORM_S8_UINT_119) {
        desc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
        return true;
    }
    return false;
}

// Standalone fallback helper for callers when ScarlettDiagnosticPsoCache is null.
inline bool NormalizeDiagnosticPsoFormats(
    ID3D12Device* device,
    D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    bool* outDsvNormalized = nullptr,
    bool* outRtvNormalized = nullptr) noexcept
{
    const bool scarlettDsv = NormalizeScarlettDiagnosticDsvFormat(desc);
    const bool unusedDsv = NormalizeUnusedDiagnosticDsvFormat(desc);
    const bool dsvNormalized = scarlettDsv || unusedDsv;
    const bool rtvNormalized = diagnostic_pso_detail::NormalizeDiagnosticRtvFormatsWithPredicate(
        desc,
        [device](DXGI_FORMAT fmt) noexcept -> bool {
            if (!device) {
                return fmt != DXGI_FORMAT_R16G16B16A16_FLOAT &&
                       diagnostic_pso_detail::IsKnownDesktopDxgiFormatValue(static_cast<UINT>(fmt));
            }
            return diagnostic_pso_detail::QueryDesktopRtvFormatSupport(device, fmt);
        });
    if (outDsvNormalized) {
        *outDsvNormalized = dsvNormalized;
    }
    if (outRtvNormalized) {
        *outRtvNormalized = rtvNormalized;
    }
    return dsvNormalized || rtvNormalized;
}

inline bool IsSupportedDiagnosticPipelineIid(REFIID iid) noexcept
{
    return IsEqualIID(iid, __uuidof(ID3D12PipelineState)) ||
           IsEqualIID(iid, __uuidof(ID3D12Pageable)) ||
           IsEqualIID(iid, __uuidof(ID3D12DeviceChild)) ||
           IsEqualIID(iid, __uuidof(ID3D12Object)) ||
           IsEqualIID(iid, __uuidof(IUnknown));
}

} // namespace pc_compat
