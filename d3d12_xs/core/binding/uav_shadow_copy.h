#pragma once

#include "../../scarlett_descriptor_bridge.h"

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

} // namespace pc_compat::binding_common
