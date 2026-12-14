#pragma once

#include "common.h"
#include "format_tables.h"
#include "half_views_types.h"
#include "../srv_backing/srv_backing_formats.h"

namespace pc_compat {

enum class HalfViewFormatKind : uint8_t {
    NotApplicable = 0u,
    ReinterpretedToUint = 1u,
    AlreadyExactUnsigned = 2u,
    InexactConversion = 3u,
};

struct HalfViewReinterpretInfo {
    UINT encodedStride = 0u;
};

// Maps 16-bit float or signed integer typed-buffer formats to the same-layout
// unsigned integer twin so 16-bit bit patterns round-trip through unsigned
// DXIL buffer handles without FP16 denormal flushing or signed conversion.
[[nodiscard]] inline constexpr DXGI_FORMAT ResolveHalfViewUnsignedTwinFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_SINT:
        return DXGI_FORMAT_R16G16B16A16_UINT;
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_SINT:
        return DXGI_FORMAT_R16G16_UINT;
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_SINT:
        return DXGI_FORMAT_R16_UINT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

// Formats whose raw bit patterns are already delivered unconverted through an
// unsigned integer typed-buffer handle without needing a twin descriptor.
[[nodiscard]] inline constexpr bool IsExactHalfViewUnsignedFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8_UINT:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] inline constexpr HalfViewFormatKind ClassifyHalfViewTypedBufferFormat(DXGI_FORMAT fmt) noexcept
{
    if (fmt == DXGI_FORMAT_UNKNOWN) {
        return HalfViewFormatKind::NotApplicable;
    }
    if (ResolveHalfViewUnsignedTwinFormat(fmt) != DXGI_FORMAT_UNKNOWN) {
        return HalfViewFormatKind::ReinterpretedToUint;
    }
    if (IsExactHalfViewUnsignedFormat(fmt)) {
        return HalfViewFormatKind::AlreadyExactUnsigned;
    }
    return HalfViewFormatKind::InexactConversion;
}

// Encoded stride entry (element byte width | UINT kind bits) for a
// half-view unsigned typed buffer format, composed by the srv_backing
// core. Only the whitelisted unsigned formats below are encodable here.
[[nodiscard]] inline constexpr UINT EncodeHalfViewUnsignedBufferStride(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R16G16B16A16_UINT:
        return srv_backing::EncodeBufferStride(srv_backing::IntegerFormatKind::Uint, 8u);
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT:
        return srv_backing::EncodeBufferStride(srv_backing::IntegerFormatKind::Uint, 4u);
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R8G8_UINT:
        return srv_backing::EncodeBufferStride(srv_backing::IntegerFormatKind::Uint, 2u);
    case DXGI_FORMAT_R8_UINT:
        return srv_backing::EncodeBufferStride(srv_backing::IntegerFormatKind::Uint, 1u);
    default:
        return 0u;
    }
}

[[nodiscard]] inline constexpr bool IsTypedBufferSrvDesc(const D3D12_SHADER_RESOURCE_VIEW_DESC& desc) noexcept
{
    return desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
           (desc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) == 0u &&
           desc.Buffer.StructureByteStride == 0u &&
           desc.Format != DXGI_FORMAT_UNKNOWN;
}

[[nodiscard]] inline constexpr bool IsTypedBufferUavDesc(const D3D12_UNORDERED_ACCESS_VIEW_DESC& desc) noexcept
{
    return desc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER &&
           (desc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) == 0u &&
           desc.Buffer.StructureByteStride == 0u &&
           desc.Format != DXGI_FORMAT_UNKNOWN;
}

// Reinterprets a typed-buffer SRV in-place to its unsigned 16-bit twin when
// its format is one of the 6 16-bit FLOAT/SINT formats. Non-buffer, raw,
// structured, RTAS, already-unsigned, and inexact formats are left unchanged.
inline bool TryReinterpretBufferSrvForHalfView(
    D3D12_SHADER_RESOURCE_VIEW_DESC& inOutDesc,
    HalfViewReinterpretInfo* outInfo = nullptr) noexcept
{
    HalfViewReinterpretInfo info{};
    auto finish = [&](bool changed) noexcept {
        if (outInfo) {
            *outInfo = info;
        }
        return changed;
    };

    if (!IsTypedBufferSrvDesc(inOutDesc)) {
        return finish(false);
    }

    const DXGI_FORMAT srcFmt = TranslateScarlettFormatToDesktop(
        inOutDesc.Format, ScarlettFormatUse::ShaderResource);
    const HalfViewFormatKind kind = ClassifyHalfViewTypedBufferFormat(srcFmt);

    if (kind == HalfViewFormatKind::ReinterpretedToUint) {
        const DXGI_FORMAT twin = ResolveHalfViewUnsignedTwinFormat(srcFmt);
        inOutDesc.Format = twin;
        inOutDesc.Shader4ComponentMapping =
            SanitizeShader4ComponentMapping(inOutDesc.Shader4ComponentMapping);
        info.encodedStride = EncodeHalfViewUnsignedBufferStride(twin);
        return finish(true);
    }

    if (kind == HalfViewFormatKind::AlreadyExactUnsigned) {
        info.encodedStride = EncodeHalfViewUnsignedBufferStride(srcFmt);
        return finish(false);
    }

    return finish(false);
}

// Reinterprets a typed-buffer UAV in-place to its unsigned 16-bit twin when
// its format is one of the 6 16-bit FLOAT/SINT formats. Non-buffer, raw,
// structured, already-unsigned, and inexact formats are left unchanged.
inline bool TryReinterpretBufferUavForHalfView(
    D3D12_UNORDERED_ACCESS_VIEW_DESC& inOutDesc,
    HalfViewReinterpretInfo* outInfo = nullptr) noexcept
{
    HalfViewReinterpretInfo info{};
    auto finish = [&](bool changed) noexcept {
        if (outInfo) {
            *outInfo = info;
        }
        return changed;
    };

    if (!IsTypedBufferUavDesc(inOutDesc)) {
        return finish(false);
    }

    const DXGI_FORMAT srcFmt = view_reconcile_detail::StripSrgbDxgiFormat(
        TranslateScarlettFormatToDesktop(inOutDesc.Format, ScarlettFormatUse::UnorderedAccess));
    const HalfViewFormatKind kind = ClassifyHalfViewTypedBufferFormat(srcFmt);

    if (kind == HalfViewFormatKind::ReinterpretedToUint) {
        const DXGI_FORMAT twin = ResolveHalfViewUnsignedTwinFormat(srcFmt);
        inOutDesc.Format = twin;
        info.encodedStride = EncodeHalfViewUnsignedBufferStride(twin);
        return finish(true);
    }

    if (kind == HalfViewFormatKind::AlreadyExactUnsigned) {
        info.encodedStride = EncodeHalfViewUnsignedBufferStride(srcFmt);
        return finish(false);
    }

    return finish(false);
}

} // namespace pc_compat
