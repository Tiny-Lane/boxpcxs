#pragma once
#include "../d3d12_xs_internal.h"

namespace pc_compat::d3d12_internal::translated_ia {

bool IsConsoleQuadListTopology(D3D_PRIMITIVE_TOPOLOGY topo) noexcept;
bool HasPerVertexInputElements(const translated_shader_cache::TranslatedGraphicsPlan& plan) noexcept;
bool TryBuildSvVertexIdQuadListIndexBuffer(
    ScarlettCommandList& list, UINT vertexCount, UINT startVertex,
    D3D12_INDEX_BUFFER_VIEW& outIbView, UINT& outIndexCount, INT& outBaseVertex) noexcept;
bool TryExpandQuadListIndices(
    ScarlettCommandList& list, UINT indexCount, UINT startIndex,
    D3D12_INDEX_BUFFER_VIEW& outIbView, UINT& outDrawX) noexcept;
} // namespace pc_compat::d3d12_internal::translated_ia
