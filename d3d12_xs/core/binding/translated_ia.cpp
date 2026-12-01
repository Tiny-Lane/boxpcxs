#include "translated_ia.h"

namespace pc_compat::d3d12_internal::translated_ia {
namespace cache = pc_compat::translated_shader_cache;
namespace {
thread_local std::vector<std::byte> g_quadScratch;
constexpr UINT kScarlettQuadListTopology19 = 19u;
constexpr UINT kScarlettQuadListTopology32 = 32u;

bool SlotHasPerVertexElements(const cache::TranslatedGraphicsPlan& plan, UINT slot) noexcept
{
    if (plan.inputElements.empty()) {
        return true;
    }
    return std::any_of(plan.inputElements.begin(), plan.inputElements.end(),
        [slot](const cache::TranslatedGraphicsPlan::InputElement& e) {
            return e.inputSlot == slot && e.slotClass == D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        });
}

void ExpandQuadListVertices(
    const std::byte* src,
    std::byte* dst,
    UINT quadCount,
    UINT stride) noexcept
{
    const size_t s = static_cast<size_t>(stride);
    const size_t inStride = s * 4u;
    const size_t outStride = s * 6u;
    for (UINT q = 0u; q < quadCount; ++q) {
        const std::byte* inBase = src + static_cast<size_t>(q) * inStride;
        std::byte* outBase = dst + static_cast<size_t>(q) * outStride;
        std::memcpy(outBase + s * 0u, inBase + s * 0u, s);
        std::memcpy(outBase + s * 1u, inBase + s * 1u, s);
        std::memcpy(outBase + s * 2u, inBase + s * 2u, s);
        std::memcpy(outBase + s * 3u, inBase + s * 0u, s);
        std::memcpy(outBase + s * 4u, inBase + s * 2u, s);
        std::memcpy(outBase + s * 5u, inBase + s * 3u, s);
    }
}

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

bool TryExpandQuadListVertexBuffers(
    ScarlettCommandList& list,
    const cache::TranslatedGraphicsPlan& plan,
    UINT vertexCount,
    UINT startVertex,
    std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT>& ioVbViews,
    UINT& ioFirstSlot,
    UINT& ioVbCount,
    UINT& outExpandedVertexCount,
    UINT& outExpandedStartVertex) noexcept
try
{
    outExpandedVertexCount = vertexCount;
    outExpandedStartVertex = startVertex;
    if (ioVbCount == 0u || !HasPerVertexInputElements(plan)) {
        // The vertex-ID-only quad path stages its indices separately.
        return true;
    }
    if (vertexCount < 4u || (vertexCount % 4u) != 0u) {
        return false;
    }
    const UINT primCount = vertexCount / 4u;
    const UINT64 expandedVerts64 = static_cast<UINT64>(primCount) * 6ull;
    if (expandedVerts64 == 0ull || expandedVerts64 > 0x00FFFFFFull) {
        return false;
    }
    const uint32_t mask = list.vertexBufferStaging.pendingVbValidMask;
    bool expandedAny = false;
    const UINT slotEnd = (std::min)(
        ioFirstSlot + ioVbCount, static_cast<UINT>(D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT));
    for (UINT slot = ioFirstSlot; slot < slotEnd; ++slot) {
        if (!ioVbViews[slot].BufferLocation || !ioVbViews[slot].SizeInBytes) {
            continue;
        }
        if (!SlotHasPerVertexElements(plan, slot)) {
            continue;
        }
        D3D12_VERTEX_BUFFER_VIEW titleView{};
        if (mask != 0u) {
            if ((mask & (1u << slot)) == 0u) {
                continue;
            }
            titleView = list.vertexBufferStaging.pendingTitleVbViews[slot];
        } else if (slot == 0u && list.lastStagedVbVa != 0ull && list.lastStagedVbBytes != 0u) {
            titleView.BufferLocation = list.lastStagedVbVa;
            titleView.SizeInBytes = list.lastStagedVbBytes;
            titleView.StrideInBytes = list.lastStagedVbStride;
        } else {
            return false;
        }
        const UINT stride = titleView.StrideInBytes;
        if (!titleView.BufferLocation || stride == 0u) {
            return false;
        }
        const UINT64 srcOffset = static_cast<UINT64>(startVertex) * stride;
        const UINT64 srcBytes = static_cast<UINT64>(vertexCount) * stride;
        const UINT64 dstBytes = expandedVerts64 * stride;
        constexpr UINT64 kMaxExpandedBytes = 64ull * 1024ull * 1024ull;
        if (srcOffset > titleView.SizeInBytes || srcBytes > titleView.SizeInBytes - srcOffset ||
            titleView.BufferLocation > UINT64_MAX - srcOffset ||
            dstBytes == 0ull || dstBytes > kMaxExpandedBytes) {
            return false;
        }
        g_quadScratch.resize(static_cast<size_t>(srcBytes));
        const UINT64 srcAddr = titleView.BufferLocation + srcOffset;
        if (!FastSehCopyCurrentProcessMemory(
                g_quadScratch.data(),
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(srcAddr)),
                static_cast<SIZE_T>(srcBytes))) {
            return false;
        }
        pipeline_binding::VertexUploadSlice slice{};
        if (FAILED(list.vertexBufferStaging.ReserveUploadSlice(list.desktop.Get(), dstBytes, slice))) {
            return false;
        }
        ExpandQuadListVertices(g_quadScratch.data(), slice.mapped, primCount, stride);
        ioVbViews[slot].BufferLocation = slice.gpuVa;
        ioVbViews[slot].SizeInBytes = static_cast<UINT>(dstBytes);
        ioVbViews[slot].StrideInBytes = stride;
        expandedAny = true;
    }
    if (expandedAny) {
        outExpandedVertexCount = static_cast<UINT>(expandedVerts64);
        outExpandedStartVertex = 0u;
    }
    return true;
}
catch (...) {
    return false;
}

} // namespace pc_compat::d3d12_internal::translated_ia
