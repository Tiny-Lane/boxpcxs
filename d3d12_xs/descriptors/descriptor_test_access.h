#pragma once

#include "../scarlett_descriptor_bridge.h"

namespace pc_compat {

// Test-only accessors for internal descriptor bridge and heap operations that
// should not be exposed on the public production API.
struct DescriptorBridgeTestAccess {
    [[nodiscard]] static ID3D12Resource* ResolveNeutralDeferredTexResource(
        const ScarlettDescriptorBridge& bridge,
        D3D12_SRV_DIMENSION dim,
        DXGI_FORMAT srvFmt = DXGI_FORMAT_R8G8B8A8_UNORM) noexcept
    {
        return bridge.ResolveNeutralDeferredTexResource(dim, srvFmt);
    }

    static void MarkSlotDirty(
        ScarlettDescriptorBridge::Heap& heap,
        UINT slot) noexcept
    {
        if (slot < heap.LogicalCount() && !heap.dirtySlots_.empty()) {
            heap.SetDirty(slot, true);
        }
    }
};

} // namespace pc_compat
