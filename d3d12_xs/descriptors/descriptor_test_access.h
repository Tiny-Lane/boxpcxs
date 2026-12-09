#pragma once

#include "../scarlett_descriptor_bridge.h"

namespace pc_compat {

// Test-only accessors for internal descriptor bridge and heap operations that
// should not be exposed on the public production API.
struct DescriptorBridgeTestAccess {
    struct DirectSlotInspection {
        static constexpr uint8_t kSlotStateUninitialized = ScarlettDescriptorBridge::Heap::kSlotStateUninitialized;
        static constexpr uint8_t kSlotStateNative = ScarlettDescriptorBridge::Heap::kSlotStateNative;
        static constexpr uint8_t kSlotStateLazyPlaceholder = ScarlettDescriptorBridge::Heap::kSlotStateLazyPlaceholder;
        static constexpr uint8_t kSlotStatePendingRaw = ScarlettDescriptorBridge::Heap::kSlotStatePendingRaw;
        static constexpr uint8_t kSlotStateDeferredPlaceholder = ScarlettDescriptorBridge::Heap::kSlotStateDeferredPlaceholder;

        uint8_t slotState = kSlotStateUninitialized;
        bool hasLazySrv = false;
        bool hasLazyUav = false;
        bool hasPendingRaw = false;
        bool pendingRawDirty = false;
        bool unordered = false;
        UINT encodedStride = 0u;
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        ScarlettDescriptorBridge::CpuMirrorToken mirrorToken{};
    };

    [[nodiscard]] static bool InspectDirectVisibleSlot(
        const ScarlettDescriptorBridge& bridge,
        ID3D12DescriptorHeap* visibleHeap,
        UINT slot,
        DirectSlotInspection& out) noexcept
    try
    {
        out = {};
        if (!visibleHeap) return false;
        using Bridge = ScarlettDescriptorBridge;
        using Heap = Bridge::Heap;
        Bridge::BridgeSharedLockGuard lock(bridge);
        const auto& heaps = bridge.heapsByType_[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV];
        const auto found = std::find_if(heaps.begin(), heaps.end(), [visibleHeap](const Heap* heap) {
            return heap && heap->NativeVisibleHeap() == visibleHeap;
        });
        const Heap* const boundHeap = found == heaps.end() ? nullptr : *found;
        if (!boundHeap || slot >= boundHeap->DirectVisibleCount()) return false;
        std::unique_lock<std::recursive_mutex> viewLock;
        if (boundHeap->viewStripes_) {
            viewLock = std::unique_lock(boundHeap->ViewStripe(slot).mutex);
        }
        if (boundHeap->initialized_ && slot < boundHeap->initializedCount_) {
            out.slotState = boundHeap->initialized_[slot].load(std::memory_order_acquire);
        }
        if (slot < boundHeap->slotEncodedStrides_.size()) {
            out.encodedStride = boundHeap->slotEncodedStrides_[slot].load(std::memory_order_acquire);
        }
        if (boundHeap->viewStripes_) {
            const auto& views = boundHeap->ViewStripe(slot).views;
            if (const auto it = views.find(slot); it != views.end() && it->second) {
                out.unordered = it->second->unordered;
                out.resource = it->second->resource;
                out.srv = it->second->srv;
                out.uav = it->second->uav;
            }
        }
        if (boundHeap->mirrorXboxCpu_ && boundHeap->cpuRanges_[0].increment >= sizeof(Bridge::CpuMirrorToken)) {
            (void)Bridge::ReadCpuMirrorSlotToken(*boundHeap, slot, out.mirrorToken);
        }
        out.pendingRawDirty = boundHeap->IsPendingRawDirty(slot);
        if (boundHeap->pendingRawStripes_) {
            std::shared_lock pendingLock(boundHeap->PendingRawStripe(slot).lock);
            const Heap::PendingRawSlot* const ps = boundHeap->GetPendingRawSlot(slot);
            out.hasPendingRaw = (ps != nullptr && ps->state != Heap::kPendingStateEmpty);
        }
        {
            std::shared_lock heapLock(boundHeap->heapMutex_);
            out.hasLazySrv = !boundHeap->lazySrvSlots_.empty() &&
                boundHeap->lazySrvSlots_.find(slot) != boundHeap->lazySrvSlots_.end();
            out.hasLazyUav = !boundHeap->lazyUavSlots_.empty() &&
                boundHeap->lazyUavSlots_.find(slot) != boundHeap->lazyUavSlots_.end();
        }
        return true;
    }
    catch (...) {
        out = {};
        return false;
    }

    [[nodiscard]] static size_t CpuMirrorRecordSlotCapacity(
        const ScarlettDescriptorBridge& bridge) noexcept
    {
        const auto* const store = bridge.cpuMirrorStorePtr_.load(std::memory_order_acquire);
        if (!store) return 0u;
        size_t capacity = 0u;
        for (const auto& shard : store->shards_) {
            std::shared_lock lock(shard.lock);
            capacity += shard.slots.capacity();
        }
        return capacity;
    }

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

    static UINT DrainDeferredTextures(
        const ScarlettDescriptorBridge& bridge, ScarlettDescriptorBridge::Heap& heap,
        UINT maxCreates) noexcept
    {
        ScarlettDescriptorBridge::BridgeSharedLockGuard lock(bridge);
        return bridge.DrainDeferredTexPendingLocked(heap, maxCreates, 0LL);
    }

    static UINT PromoteReadableDeferredTextures(
        const ScarlettDescriptorBridge& bridge, ScarlettDescriptorBridge::Heap& heap,
        UINT maxPromotes) noexcept
    {
        ScarlettDescriptorBridge::BridgeSharedLockGuard lock(bridge);
        return bridge.PromoteReadableNoAccessDeferredTexLocked(heap, maxPromotes, 0LL);
    }

    static void QueueDeferredTexture(const ScarlettDescriptorBridge::Heap& heap, UINT slot) noexcept
    {
        heap.SetDeferredTexPending(slot);
    }

    static void QueueUnavailableDeferredTexture(const ScarlettDescriptorBridge::Heap& heap, UINT slot) noexcept
    {
        heap.SetDeferredTexNoAccess(slot);
    }

    static bool TakeDeferredTexture(const ScarlettDescriptorBridge::Heap& heap, UINT slot) noexcept
    {
        const uint64_t slotBit = uint64_t{1} << (slot & 63u);
        return heap.ClaimDeferredTexPendingWord(slot >> 6u, slotBit) != 0ull;
    }

    static constexpr uint32_t CpuMirrorShardCount() noexcept
    {
        return ScarlettDescriptorBridge::CpuMirrorRecordStore::kShardCount;
    }

    static constexpr uint32_t CpuMirrorShardSoftCapacity() noexcept
    {
        return ScarlettDescriptorBridge::CpuMirrorRecordStore::kShardSoftCapacity;
    }

    // Select pressure inputs for the no-counter, no-projection UAV fixture.
    // Tests still intern each selected descriptor through the production path.
    [[nodiscard]] static uint64_t PredictPendingRawCacheUavHash(
        ID3D12Resource* resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC& desc) noexcept
    {
        using Bridge = ScarlettDescriptorBridge;
        Bridge::MirrorViewKey key{Bridge::kCpuMirrorKindUav, false,
                                  reinterpret_cast<uintptr_t>(resource), 0u};
        const auto norm = Bridge::NormalizeUavDesc(desc);
        key.descLen = static_cast<uint32_t>(sizeof(norm));
        std::memcpy(key.descBytes.data(), &norm, sizeof(norm));
        return Bridge::HashMirrorViewKey(key);
    }

    [[nodiscard]] static uint64_t PendingRawCacheEvictionEpoch(
        const ScarlettDescriptorBridge& bridge) noexcept
    {
        return bridge.pendingRawCacheEvictionEpoch_.load(std::memory_order_acquire);
    }

    [[nodiscard]] static bool IsCpuMirrorTokenLive(
        const ScarlettDescriptorBridge& bridge,
        const ScarlettDescriptorBridge::CpuMirrorToken& token) noexcept
    {
        return bridge.IsCpuMirrorTokenLive(token);
    }

    [[nodiscard]] static bool InternTitleSrvToken(
        const ScarlettDescriptorBridge& bridge,
        ID3D12Resource* resource,
        const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
        UINT encodedStride,
        ScarlettDescriptorBridge::CpuMirrorToken& outToken) noexcept
    {
        return bridge.InternSrvMirrorToken(
            resource, desc, encodedStride, outToken, nullptr,
            ScarlettDescriptorBridge::SrvMirrorTokenUsage::Title);
    }

    [[nodiscard]] static bool InternPendingRawCacheSrvToken(
        const ScarlettDescriptorBridge& bridge,
        ID3D12Resource* resource,
        const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
        UINT encodedStride,
        ScarlettDescriptorBridge::CpuMirrorToken& outToken) noexcept
    {
        return bridge.InternSrvMirrorToken(
            resource, desc, encodedStride, outToken, nullptr,
            ScarlettDescriptorBridge::SrvMirrorTokenUsage::PendingRawCache);
    }

    [[nodiscard]] static bool InternTitleUavToken(
        const ScarlettDescriptorBridge& bridge,
        ID3D12Resource* resource,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
        UINT encodedStride,
        ScarlettDescriptorBridge::CpuMirrorToken& outToken) noexcept
    {
        return bridge.InternUavMirrorToken(
            resource, nullptr, desc, encodedStride, outToken, nullptr,
            /*referencedByPendingRaw=*/false, 0ull, 0ull, 0ull,
            /*protectFromCapacityEviction=*/true);
    }

    [[nodiscard]] static bool InternPendingRawCacheUavToken(
        const ScarlettDescriptorBridge& bridge,
        ID3D12Resource* resource,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
        UINT encodedStride,
        ScarlettDescriptorBridge::CpuMirrorToken& outToken) noexcept
    {
        return bridge.InternUavMirrorToken(
            resource, nullptr, desc, encodedStride, outToken, nullptr,
            /*referencedByPendingRaw=*/true, 0ull, 0ull, 0ull,
            /*protectFromCapacityEviction=*/false);
    }

    [[nodiscard]] static bool InternTitleLazySrvToken(
        const ScarlettDescriptorBridge& bridge,
        const std::shared_ptr<ScarlettResourceLazyHandle>& lazyHandle,
        const D3D12_SHADER_RESOURCE_VIEW_DESC* rawDesc,
        UINT encodedStride,
        ScarlettDescriptorBridge::CpuMirrorToken& outToken) noexcept
    {
        return bridge.InternLazySrvMirrorToken(
            lazyHandle, rawDesc, encodedStride, outToken, /*protectFromCapacityEviction=*/true);
    }

    [[nodiscard]] static bool InternTitleLazyUavToken(
        const ScarlettDescriptorBridge& bridge,
        const std::shared_ptr<ScarlettResourceLazyHandle>& lazyHandle,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* rawDesc,
        UINT encodedStride,
        ScarlettDescriptorBridge::CpuMirrorToken& outToken) noexcept
    {
        return bridge.InternLazyUavMirrorToken(
            lazyHandle, {}, nullptr, rawDesc, encodedStride, outToken,
            /*protectFromCapacityEviction=*/true);
    }

    [[nodiscard]] static bool InternTitleDeferredUmaTexToken(
        const ScarlettDescriptorBridge& bridge,
        const ScarlettDescriptorBridge::DeferredUmaTexMirrorDesc& deferredDesc,
        ScarlettDescriptorBridge::CpuMirrorToken& outToken) noexcept
    {
        return bridge.InternDeferredUmaTexMirrorToken(
            deferredDesc, outToken, /*protectFromCapacityEviction=*/true);
    }

    [[nodiscard]] static bool ProtectTitleRecord(
        const ScarlettDescriptorBridge& bridge,
        const ScarlettDescriptorBridge::CpuMirrorToken& token) noexcept
    {
        auto* const store = bridge.cpuMirrorStorePtr_.load(std::memory_order_acquire);
        return store != nullptr && store->ProtectTitleRecord(token);
    }
};

} // namespace pc_compat
