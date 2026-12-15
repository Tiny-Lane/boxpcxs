#pragma once

#include "../../scarlett_translated_shader_cache.h"

namespace pc_compat::d3d12_internal::binding_detail {

// A checked table range and its synchronization flags must describe the
// same physical view. Root VAs and unspecialized DWORDs have no table kind.
struct NativeTableAccess {
    D3D12_DESCRIPTOR_RANGE_TYPE type;
    uint8_t flags;
};

// A RAW title SRV uses the byte stride sentinel. Only a program proven
// independent of descriptor indexing can interpret it as whole records.
// Require the complete static byte range even on a direct heap without a lease.
constexpr bool MatchesNativeBufferStride(const translated_shader_cache::NativeView& view,
                                         UINT encodedStride, UINT elements) noexcept
{
    using Kind=translated_shader_cache::NativeView::Kind;
    const UINT64 bytes=UINT64{elements}*4;
    if (!view.stride || !elements || bytes%view.stride) return false;
    if (encodedStride==view.stride) return true;
    return encodedStride==1 && view.kind==Kind::Structured && view.fixedScalarBytes &&
           !view.variableAddress && !view.guestAddress && !(view.stride&3) && view.bytes &&
           !(view.bytes&3) && bytes>=view.bytes;
}

// Typed image atomics require one fixed scalar width. A packed image,
// alternate view or typed buffer must never satisfy the atomic contract.
constexpr bool ValidNativeAtomicView(const translated_shader_cache::NativeView& view) noexcept
{
    using Kind=translated_shader_cache::NativeView::Kind;
    if (!view.scalarUintUav && !view.atomic64) return true;
    if (view.scalarUintUav==view.atomic64 || view.uint4 || view.alternateUav || view.floatChannels) return false;
    // Typed 64-bit image support currently proves a two-DWORD 2D texel.
    // R32_UINT atomics additionally accept the other reflected UAV shapes.
    if (view.atomic64) return view.kind==Kind::Surface;
    return view.kind==Kind::Line || view.kind==Kind::Surface ||
           view.kind==Kind::SurfaceArray || view.kind==Kind::Volume;
}

constexpr NativeTableAccess ClassifyNativeTableView(translated_shader_cache::NativeView::Kind kind) noexcept
{
    using Kind=translated_shader_cache::NativeView::Kind;
    switch (kind) {
    case Kind::Constants:
        return {D3D12_DESCRIPTOR_RANGE_TYPE_CBV,kShaderTableAccessCbv};
    case Kind::Structured: case Kind::UintSrv: case Kind::Bvh:
        return {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,kShaderTableAccessBufferSrv};
    case Kind::Texture1D: case Kind::Texture2D: case Kind::Texture2DArray:
    case Kind::Texture3D: case Kind::TextureCube:
        return {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,kShaderTableAccessTextureSrv};
    case Kind::BufferUav: case Kind::UintUav:
        return {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,kShaderTableAccessBufferUav};
    case Kind::Line: case Kind::Surface: case Kind::SurfaceArray: case Kind::Volume:
        return {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,kShaderTableAccessTextureUav};
    default:
        return {};
    }
}

} // namespace pc_compat::d3d12_internal::binding_detail
