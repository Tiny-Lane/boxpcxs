#pragma once

#include "common.h"
#include "format_tables.h"
#include "half_views_types.h"

namespace pc_compat {

// Matches ScarlettDescriptorBridge::EncodeBufferStride ABI kind bits.
inline constexpr UINT kHalfViewStrideUnsignedIntFlag = 1u << 31u;
inline constexpr UINT kHalfViewStrideSignedIntFlag = kHalfViewStrideUnsignedIntFlag | (1u << 30u);

enum class HalfViewFormatKind : uint8_t {
    NotApplicable = 0u,
    ReinterpretedToUint = 1u,
    AlreadyExactUnsigned = 2u,
    InexactConversion = 3u,
};

struct HalfViewReinterpretInfo {
    HalfViewFormatKind kind = HalfViewFormatKind::NotApplicable;
    DXGI_FORMAT originalFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT effectiveFormat = DXGI_FORMAT_UNKNOWN;
    UINT encodedStride = 0u;
    bool reinterpreted = false;
    bool inexact = false;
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

// Encoded stride entry (element byte width | VIEW_INTEGER unsigned flag) for a
// half-view unsigned typed buffer format.
[[nodiscard]] inline constexpr UINT EncodeHalfViewUnsignedBufferStride(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R16G16B16A16_UINT:
        return 8u | kHalfViewStrideUnsignedIntFlag;
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT:
        return 4u | kHalfViewStrideUnsignedIntFlag;
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R8G8_UINT:
        return 2u | kHalfViewStrideUnsignedIntFlag;
    case DXGI_FORMAT_R8_UINT:
        return 1u | kHalfViewStrideUnsignedIntFlag;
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
    info.originalFormat = srcFmt;
    info.effectiveFormat = srcFmt;
    info.kind = ClassifyHalfViewTypedBufferFormat(srcFmt);

    if (info.kind == HalfViewFormatKind::ReinterpretedToUint) {
        const DXGI_FORMAT twin = ResolveHalfViewUnsignedTwinFormat(srcFmt);
        inOutDesc.Format = twin;
        inOutDesc.Shader4ComponentMapping =
            view_reconcile_detail::SanitizeShader4ComponentMapping(inOutDesc.Shader4ComponentMapping);
        info.effectiveFormat = twin;
        info.encodedStride = EncodeHalfViewUnsignedBufferStride(twin);
        info.reinterpreted = true;
        return finish(true);
    }

    if (info.kind == HalfViewFormatKind::AlreadyExactUnsigned) {
        info.encodedStride = EncodeHalfViewUnsignedBufferStride(srcFmt);
        return finish(false);
    }

    if (info.kind == HalfViewFormatKind::InexactConversion) {
        info.inexact = true;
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
    info.originalFormat = srcFmt;
    info.effectiveFormat = srcFmt;
    info.kind = ClassifyHalfViewTypedBufferFormat(srcFmt);

    if (info.kind == HalfViewFormatKind::ReinterpretedToUint) {
        const DXGI_FORMAT twin = ResolveHalfViewUnsignedTwinFormat(srcFmt);
        inOutDesc.Format = twin;
        info.effectiveFormat = twin;
        info.encodedStride = EncodeHalfViewUnsignedBufferStride(twin);
        info.reinterpreted = true;
        return finish(true);
    }

    if (info.kind == HalfViewFormatKind::AlreadyExactUnsigned) {
        info.encodedStride = EncodeHalfViewUnsignedBufferStride(srcFmt);
        return finish(false);
    }

    if (info.kind == HalfViewFormatKind::InexactConversion) {
        info.inexact = true;
    }
    return finish(false);
}

} // namespace pc_compat
