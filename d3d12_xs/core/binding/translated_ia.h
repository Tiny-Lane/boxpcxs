#pragma once
#include "../d3d12_xs_internal.h"

namespace pc_compat::d3d12_internal::translated_ia {

bool IsConsoleQuadListTopology(D3D_PRIMITIVE_TOPOLOGY topo) noexcept;
bool HasPerVertexInputElements(const translated_shader_cache::TranslatedGraphicsPlan& plan) noexcept;

// 64-bit envelope for BaseVertexLocation + index values read from an index
// buffer: every accessed vertex must stay within [0, UINT32_MAX].
inline bool QuadListVertexRangeInBounds64(INT baseVertex, uint64_t minIndex, uint64_t maxIndex) noexcept
{
    const int64_t base = static_cast<int64_t>(baseVertex);
    return base + static_cast<int64_t>(minIndex) >= 0 &&
        base + static_cast<int64_t>(maxIndex) <= static_cast<int64_t>(UINT32_MAX);
}
bool TryBuildSvVertexIdQuadListIndexBuffer(
    ScarlettCommandList& list, UINT vertexCount, UINT startVertex,
    D3D12_INDEX_BUFFER_VIEW& outIbView, UINT& outIndexCount, INT& outBaseVertex) noexcept;
bool TryExpandQuadListIndices(
    ScarlettCommandList& list, UINT indexCount, UINT startIndex, INT baseVertex,
    D3D12_INDEX_BUFFER_VIEW& outIbView, UINT& outDrawX) noexcept;
} // namespace pc_compat::d3d12_internal::translated_ia
