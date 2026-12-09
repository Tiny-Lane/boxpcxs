#include "translated_ia.h"

namespace pc_compat::d3d12_internal::translated_ia {
namespace cache = pc_compat::translated_shader_cache;
namespace {
thread_local std::vector<std::byte> g_quadScratch;
constexpr UINT kScarlettQuadListTopology19 = 19u;
constexpr UINT kScarlettQuadListTopology32 = 32u;

} // namespace

bool IsConsoleQuadListTopology(D3D_PRIMITIVE_TOPOLOGY topo) noexcept
{
    const UINT v = static_cast<UINT>(topo);
    return v == kScarlettQuadListTopology19 || v == kScarlettQuadListTopology32;
}

bool HasPerVertexInputElements(const cache::TranslatedGraphicsPlan& plan) noexcept
{
    return std::any_of(plan.inputElements.begin(), plan.inputElements.end(),
        [](const cache::TranslatedGraphicsPlan::InputElement& e) {
            return e.slotClass == D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        });
}

bool TryBuildSvVertexIdQuadListIndexBuffer(
    ScarlettCommandList& list,
    UINT vertexCount,
    UINT startVertex,
    D3D12_INDEX_BUFFER_VIEW& outIbView,
    UINT& outIndexCount,
    INT& outBaseVertex) noexcept
try
{
    if (startVertex > static_cast<UINT>((std::numeric_limits<INT>::max)()) ||
        static_cast<uint64_t>(startVertex) + static_cast<uint64_t>(vertexCount) - 1ull >
            static_cast<uint64_t>((std::numeric_limits<INT>::max)()) ||
        vertexCount < 4u || (vertexCount % 4u) != 0u) {
        return false;
    }
    const UINT quadCount = vertexCount / 4u;
    if (FAILED(list.vertexBufferStaging.StageQuadListIndices(list.desktop.Get(), quadCount, outIbView))) {
        return false;
    }
    outIndexCount = quadCount * 6u;
    outBaseVertex = static_cast<INT>(startVertex);
    return true;
}
catch (...) {
    return false;
}

bool TryExpandQuadListIndices(
    ScarlettCommandList& list,
    UINT indexCount,
    UINT startIndex,
    INT baseVertex,
    D3D12_INDEX_BUFFER_VIEW& outIbView,
    UINT& outDrawX) noexcept
try
{
    outIbView = {};
    if (indexCount < 4u || (indexCount % 4u) != 0u) {
        return false;
    }
    const UINT primCount = indexCount / 4u;
    const UINT64 expandedCount64 = static_cast<UINT64>(primCount) * 6ull;
    if (expandedCount64 > 0x00FFFFFFull) {
        return false;
    }
    D3D12_INDEX_BUFFER_VIEW titleIb{};
    if (list.vertexBufferStaging.hasPendingIb) {
        titleIb = list.vertexBufferStaging.pendingTitleIbView;
    } else if (list.lastStagedIbVa != 0ull && list.lastStagedIbBytes != 0u) {
        titleIb.BufferLocation = list.lastStagedIbVa;
        titleIb.SizeInBytes = list.lastStagedIbBytes;
        titleIb.Format = list.lastNativeIbView.Format;
    }
    const UINT indexBytes = (titleIb.Format == DXGI_FORMAT_R16_UINT) ? 2u
        : ((titleIb.Format == DXGI_FORMAT_R32_UINT) ? 4u : 0u);
    if (!titleIb.BufferLocation || indexBytes == 0u) {
        return false;
    }
    const UINT64 ibSrcOffset = static_cast<UINT64>(startIndex) * indexBytes;
    const UINT64 ibSrcBytes = static_cast<UINT64>(indexCount) * indexBytes;
    constexpr UINT64 kMaxIndexedExpandBytes = 16ull * 1024ull * 1024ull;
    if (ibSrcOffset > titleIb.SizeInBytes ||
        ibSrcBytes > titleIb.SizeInBytes - ibSrcOffset ||
        titleIb.BufferLocation > UINT64_MAX - ibSrcOffset ||
        ibSrcBytes == 0ull ||
        ibSrcBytes > kMaxIndexedExpandBytes) {
        return false;
    }
    g_quadScratch.resize(static_cast<size_t>(ibSrcBytes));
    if (!FastSehCopyCurrentProcessMemory(
            g_quadScratch.data(),
            reinterpret_cast<const void*>(static_cast<UINT_PTR>(titleIb.BufferLocation + ibSrcOffset)),
            static_cast<SIZE_T>(ibSrcBytes))) {
        return false;
    }
    {
        uint64_t minIndex = UINT64_MAX, maxIndex = 0ull;
        if (indexBytes == 2u) {
            const auto* src16 = reinterpret_cast<const uint16_t*>(g_quadScratch.data());
            for (UINT i = 0u; i < indexCount; ++i) {
                minIndex = (std::min)(minIndex, static_cast<uint64_t>(src16[i]));
                maxIndex = (std::max)(maxIndex, static_cast<uint64_t>(src16[i]));
            }
        } else {
            const auto* src32 = reinterpret_cast<const uint32_t*>(g_quadScratch.data());
            for (UINT i = 0u; i < indexCount; ++i) {
                minIndex = (std::min)(minIndex, static_cast<uint64_t>(src32[i]));
                maxIndex = (std::max)(maxIndex, static_cast<uint64_t>(src32[i]));
            }
        }
        if (!QuadListVertexRangeInBounds64(baseVertex, minIndex, maxIndex)) {
            return false;
        }
    }
    const UINT64 dstIbBytes = expandedCount64 * indexBytes;
    pipeline_binding::VertexUploadSlice slice{};
    if (FAILED(list.vertexBufferStaging.ReserveUploadSlice(list.desktop.Get(), dstIbBytes, slice))) {
        return false;
    }
    if (indexBytes == 2u) {
        const auto* src16 = reinterpret_cast<const uint16_t*>(g_quadScratch.data());
        auto* dst16 = reinterpret_cast<uint16_t*>(slice.mapped);
        for (UINT q = 0u; q < primCount; ++q) {
            const uint16_t i0 = src16[q * 4u + 0u];
            const uint16_t i1 = src16[q * 4u + 1u];
            const uint16_t i2 = src16[q * 4u + 2u];
            const uint16_t i3 = src16[q * 4u + 3u];
            dst16[q * 6u + 0u] = i0;
            dst16[q * 6u + 1u] = i1;
            dst16[q * 6u + 2u] = i2;
            dst16[q * 6u + 3u] = i0;
            dst16[q * 6u + 4u] = i2;
            dst16[q * 6u + 5u] = i3;
        }
    } else {
        const auto* src32 = reinterpret_cast<const uint32_t*>(g_quadScratch.data());
        auto* dst32 = reinterpret_cast<uint32_t*>(slice.mapped);
        for (UINT q = 0u; q < primCount; ++q) {
            const uint32_t i0 = src32[q * 4u + 0u];
            const uint32_t i1 = src32[q * 4u + 1u];
            const uint32_t i2 = src32[q * 4u + 2u];
            const uint32_t i3 = src32[q * 4u + 3u];
            dst32[q * 6u + 0u] = i0;
            dst32[q * 6u + 1u] = i1;
            dst32[q * 6u + 2u] = i2;
            dst32[q * 6u + 3u] = i0;
            dst32[q * 6u + 4u] = i2;
            dst32[q * 6u + 5u] = i3;
        }
    }
    outIbView.BufferLocation = slice.gpuVa;
    outIbView.SizeInBytes = static_cast<UINT>(dstIbBytes);
    outIbView.Format = titleIb.Format;
    outDrawX = static_cast<UINT>(expandedCount64);
    return true;
}
catch (...) {
    outIbView = {};
    return false;
}

} // namespace pc_compat::d3d12_internal::translated_ia
