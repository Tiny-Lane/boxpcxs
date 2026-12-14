#pragma once

#include "../../scarlett_translated_shader_cache.h"

namespace pc_compat::d3d12_internal::binding_detail {

// A checked table range and its synchronization flags must describe the
// same physical view. Root VAs and unspecialized DWORDs have no table kind.
struct NativeTableAccess {
    D3D12_DESCRIPTOR_RANGE_TYPE type;
    uint8_t flags;
};

// Typed image atomics require one fixed scalar width. A packed image,
// alternate view or typed buffer must never satisfy the atomic contract.
constexpr bool ValidNativeAtomicView(const translated_shader_cache::NativeView& view) noexcept
{
    return (!view.scalarUintUav && !view.atomic64) ||
           (view.scalarUintUav!=view.atomic64 && view.kind==translated_shader_cache::NativeView::Kind::Surface &&
            !view.uint4 && !view.alternateUav && !view.floatChannels);
}

constexpr NativeTableAccess ClassifyNativeTableView(translated_shader_cache::NativeView::Kind kind) noexcept
{
    using Kind=translated_shader_cache::NativeView::Kind;
    switch (kind) {
    case Kind::Constants:
        return {D3D12_DESCRIPTOR_RANGE_TYPE_CBV,kShaderTableAccessCbv};
    case Kind::Structured: case Kind::UintSrv:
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
