#pragma once

#include "../../scarlett_descriptor_bridge.h"

#include <cstdint>
#include <vector>

namespace pc_compat::binding_common {

struct BindingCacheVersion {
    uint64_t heap = 0ull;
    uint64_t mirror = 0ull;
    uint64_t registry = 0ull;
    uint64_t copies = 0ull;
    uint64_t recording = 0ull;
    bool operator==(const BindingCacheVersion&) const noexcept = default;
};

struct BufferShadowCopyPlan {
    UINT64 bytes = 0ull;
    bool uploadSource = false;
};

constexpr BufferShadowCopyPlan PlanBufferShadowCopy(
    UINT64 sourceWidth, UINT64 shadowWidth, UINT64 offset, UINT64 requested,
    D3D12_HEAP_TYPE heapType, bool readOnly) noexcept
{
    const bool upload = heapType == D3D12_HEAP_TYPE_UPLOAD || heapType == D3D12_HEAP_TYPE_GPU_UPLOAD;
    if (offset >= sourceWidth || heapType == D3D12_HEAP_TYPE_READBACK || (upload && !readOnly)) {
        return {};
    }
    const UINT64 available = (std::min)(shadowWidth, sourceWidth - offset);
    return {requested ? (std::min)(available, requested) : available, upload};
}

inline BufferShadowCopyPlan PlanBufferShadowCopy(
    const ScarlettDescriptorBridge::UavShadowEntry& entry,
    const D3D12_RESOURCE_DESC& shadowDesc) noexcept
{
    const auto sourceDesc = entry.sourceNativeResource->GetDesc();
    if (sourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        return {};
    }
    D3D12_HEAP_PROPERTIES heap{};
    const auto type = SUCCEEDED(entry.sourceNativeResource->GetHeapProperties(&heap, nullptr))
        ? heap.Type : D3D12_HEAP_TYPE_DEFAULT;
    return PlanBufferShadowCopy(sourceDesc.Width, shadowDesc.Width, entry.srcByteOffset,
        entry.copyByteSize, type, entry.readOnly);
}

// A shadow copy is identified by its complete source range and usage.
[[nodiscard]] inline bool IsSameShadowCopy(
    const ScarlettDescriptorBridge::UavShadowEntry& lhs,
    const ScarlettDescriptorBridge::UavShadowEntry& rhs) noexcept
{
    return lhs.shadowResource.Get() == rhs.shadowResource.Get() &&
           lhs.sourceNativeResource.Get() == rhs.sourceNativeResource.Get() &&
           lhs.subresource == rhs.subresource &&
           lhs.shadowSubresource == rhs.shadowSubresource &&
           lhs.arraySliceCount == rhs.arraySliceCount &&
           lhs.srcByteOffset == rhs.srcByteOffset &&
           lhs.copyByteSize == rhs.copyByteSize &&
           lhs.readOnly == rhs.readOnly;
}

// Graphics and compute choose their own shader-use state. Both copies obey
// the same source state and restore the original state at the copy boundary.
inline void RecordBufferShadowCopy(
    ID3D12GraphicsCommandList* desktop,
    const ScarlettDescriptorBridge::UavShadowEntry& entry,
    D3D12_RESOURCE_STATES sourceState,
    D3D12_RESOURCE_STATES useState,
    UINT64 copyBytes,
    bool copyBack) noexcept
{
    auto* const source = entry.sourceNativeResource.Get();
    auto* const shadow = entry.shadowResource.Get();
    const auto sourceCopyState = copyBack ? D3D12_RESOURCE_STATE_COPY_DEST
                                        : D3D12_RESOURCE_STATE_COPY_SOURCE;
    const auto shadowCopyState = copyBack ? D3D12_RESOURCE_STATE_COPY_SOURCE
                                        : D3D12_RESOURCE_STATE_COPY_DEST;
    const auto shadowBefore = copyBack ? useState : D3D12_RESOURCE_STATE_COMMON;
    const auto shadowAfter = copyBack ? D3D12_RESOURCE_STATE_COMMON : useState;
    // GENERIC_READ and other valid combined read states already permit COPY_SOURCE.
    const bool transitionSource = copyBack ? sourceState != sourceCopyState
                                          : (sourceState & sourceCopyState) == 0;
    auto transition = [](ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                         D3D12_RESOURCE_STATES after) noexcept {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        return barrier;
    };
    D3D12_RESOURCE_BARRIER barriers[2]{transition(shadow, shadowBefore, shadowCopyState)};
    if (transitionSource) barriers[1] = transition(source, sourceState, sourceCopyState);
    const UINT count = transitionSource ? 2u : 1u;
    desktop->ResourceBarrier(count, barriers);
    if (copyBack) {
        desktop->CopyBufferRegion(source, entry.srcByteOffset, shadow, 0u, copyBytes);
    } else {
        desktop->CopyBufferRegion(shadow, 0u, source, entry.srcByteOffset, copyBytes);
    }
    barriers[0] = transition(shadow, shadowCopyState, shadowAfter);
    if (transitionSource) barriers[1] = transition(source, sourceCopyState, sourceState);
    desktop->ResourceBarrier(count, barriers);
}

struct PendingReadOnlyBufferShadowCopy {
    ID3D12Resource* shadow = nullptr;
    ID3D12Resource* source = nullptr;
    UINT64 srcOffset = 0ull;
    UINT64 bytes = 0ull;
    D3D12_RESOURCE_STATES sourceState = D3D12_RESOURCE_STATE_COMMON;
    // Published to the direct-bindless cache only after recording the copy.
    uint64_t sourceEpoch = 0ull;
    bool umaRefreshed = false;
};

// Records a batch of read-only buffer shadow copies (source -> shadow) with:
// - At most one global UAV barrier before copies when any source may have
//   pending UAV writes (flushing deferred compute/graphics UAV visibility).
// - Deduplicated source and shadow transitions packed into one pre-copy and
//   one post-copy ResourceBarrier call, avoiding duplicate transition hazards
//   when multiple shadows alias slices of the same source arena.
[[nodiscard]] inline HRESULT RecordBatchedReadOnlyBufferShadowCopies(
    ID3D12GraphicsCommandList* desktop,
    const PendingReadOnlyBufferShadowCopy* copies,
    size_t count,
    bool needUavBarrier,
    std::vector<D3D12_RESOURCE_BARRIER>& preBarriers,
    std::vector<D3D12_RESOURCE_BARRIER>& postBarriers) noexcept
{
    preBarriers.clear();
    postBarriers.clear();
    if (count == 0u) return S_OK;
    if (!desktop || !copies) return E_INVALIDARG;

    const auto hasTransitionFor = [](const std::vector<D3D12_RESOURCE_BARRIER>& barriers,
                                     ID3D12Resource* res) noexcept -> bool {
        for (const auto& b : barriers) {
            if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
                b.Transition.pResource == res) {
                return true;
            }
        }
        return false;
    };
    const auto makeTransition = [](ID3D12Resource* res, D3D12_RESOURCE_STATES before,
                                   D3D12_RESOURCE_STATES after) noexcept {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        return b;
    };

    try {
        preBarriers.reserve(count * 2u + (needUavBarrier ? 1u : 0u));
        postBarriers.reserve(count * 2u);
        if (needUavBarrier) {
            D3D12_RESOURCE_BARRIER uav{};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uav.UAV.pResource = nullptr;
            preBarriers.push_back(uav);
        }
        for (size_t i = 0u; i < count; ++i) {
            const auto& c = copies[i];
            if (!c.shadow || !c.source || c.shadow == c.source || c.bytes == 0ull) {
                return E_INVALIDARG;
            }
            if (!hasTransitionFor(preBarriers, c.shadow)) {
                preBarriers.push_back(makeTransition(
                    c.shadow, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST));
                postBarriers.push_back(makeTransition(
                    c.shadow, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON));
            }
            if ((c.sourceState & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0 &&
                !hasTransitionFor(preBarriers, c.source)) {
                preBarriers.push_back(makeTransition(
                    c.source, c.sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE));
                postBarriers.push_back(makeTransition(
                    c.source, D3D12_RESOURCE_STATE_COPY_SOURCE, c.sourceState));
            }
        }
    } catch (...) {
        preBarriers.clear();
        postBarriers.clear();
        return E_OUTOFMEMORY;
    }

    if (!preBarriers.empty()) {
        desktop->ResourceBarrier(static_cast<UINT>(preBarriers.size()), preBarriers.data());
    }
    for (size_t i = 0u; i < count; ++i) {
        const auto& c = copies[i];
        desktop->CopyBufferRegion(c.shadow, 0ull, c.source, c.srcOffset, c.bytes);
    }
    if (!postBarriers.empty()) {
        desktop->ResourceBarrier(static_cast<UINT>(postBarriers.size()), postBarriers.data());
    }
    return S_OK;
}

} // namespace pc_compat::binding_common
