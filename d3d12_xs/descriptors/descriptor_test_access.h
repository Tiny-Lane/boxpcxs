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
