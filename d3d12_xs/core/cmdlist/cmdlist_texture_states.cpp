#include "cmdlist_texture_states.h"

#include <array>

namespace pc_compat::d3d12_internal {
namespace {

constexpr UINT kAll = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

// Fixed storage bounds each native call, and never bounds the texture set.
struct BarrierBatch {
    ID3D12GraphicsCommandList& list;
    std::array<D3D12_RESOURCE_BARRIER, 32> barriers{};
    UINT count = 0;
    bool changed = false;

    void Flush() noexcept
    {
        if (count) {
            list.ResourceBarrier(count, barriers.data());
            count = 0;
        }
    }

    void Transition(ID3D12Resource* texture, UINT subresource,
                    D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept
    {
        if (before == after) return;
        auto& barrier = barriers[count++];
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        barrier.Transition = {texture, subresource, before, after};
        changed = true;
        if (count == barriers.size()) Flush();
    }
};

UINT SubresourceCount(ID3D12Device& device, const D3D12_RESOURCE_DESC& desc) noexcept
{
    D3D12_FEATURE_DATA_FORMAT_INFO formatInfo{desc.Format, 0};
    if (FAILED(device.CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &formatInfo, sizeof(formatInfo)))) {
        return 0;
    }
    const UINT slices = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : desc.DepthOrArraySize;
    return desc.MipLevels * slices * formatInfo.PlaneCount;
}

} // namespace

HRESULT CommandListTextureStates::Ensure(
    ID3D12GraphicsCommandList& list, ID3D12Device& device, ID3D12Resource& texture,
    UINT subresource, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_STATES resting) noexcept
{
    BarrierBatch batch{list};
    try {
        auto it = entries_.find(&texture);
        if (it == entries_.end()) {
            if (state == resting) return S_OK;
            if (texture.GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return E_INVALIDARG;
            it = entries_.try_emplace(&texture).first;
            it->second.texture = &texture;
            it->second.resting = resting;
            it->second.uniform = resting;
        }
        auto& entry = it->second;
        if (entry.resting != resting) return E_INVALIDARG;
        if (subresource == kAll) {
            if (entry.subresources.empty()) {
                batch.Transition(&texture, kAll, entry.uniform, state);
            } else {
                for (UINT i = 0; i < entry.subresources.size(); ++i) {
                    batch.Transition(&texture, i, entry.subresources[i], state);
                }
                entry.subresources.clear();
            }
            entry.uniform = state;
        } else {
            if (entry.subresources.empty()) {
                const UINT count = SubresourceCount(device, texture.GetDesc());
                if (subresource >= count) return E_INVALIDARG;
                if (count == 1u) {
                    batch.Transition(&texture, kAll, entry.uniform, state);
                    entry.uniform = state;
                    batch.Flush();
                    if (batch.changed) ++epoch_;
                    return S_OK;
                }
                if (entry.uniform == state) return S_OK;
                entry.subresources.resize(count, entry.uniform);
            }
            if (subresource >= entry.subresources.size()) return E_INVALIDARG;
            auto& before = entry.subresources[subresource];
            batch.Transition(&texture, subresource, before, state);
            before = state;
        }
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    batch.Flush();
    if (batch.changed) ++epoch_;
    return S_OK;
}

D3D12_RESOURCE_STATES CommandListTextureStates::Lookup(
    ID3D12Resource* texture, UINT subresource, D3D12_RESOURCE_STATES resting) const noexcept
{
    const auto it = entries_.find(texture);
    if (it == entries_.end()) return resting;
    const auto& entry = it->second;
    if (subresource < entry.subresources.size()) return entry.subresources[subresource];
    if (entry.subresources.empty()) return entry.uniform;
    const auto first = entry.subresources.front();
    for (const auto state : entry.subresources) {
        if (state != first) return static_cast<D3D12_RESOURCE_STATES>(UINT_MAX);
    }
    return first;
}

void CommandListTextureStates::Restore(
    ID3D12GraphicsCommandList& list, std::span<ID3D12Resource* const> keep) noexcept
{
    if (entries_.empty()) return;
    BarrierBatch batch{list};
    for (auto it = entries_.begin(); it != entries_.end();) {
        const auto& [texture, entry] = *it;
        bool retained = false;
        for (auto* resource : keep) retained |= resource == texture;
        if (retained) {
            ++it;
            continue;
        }
        if (entry.subresources.empty()) {
            batch.Transition(texture, kAll, entry.uniform, entry.resting);
        } else {
            for (UINT i = 0; i < entry.subresources.size(); ++i) {
                batch.Transition(texture, i, entry.subresources[i], entry.resting);
            }
        }
        // Keep the entry alive until the native list has consumed the barrier.
        // The recording itself separately retains the attachment/copy resource.
        batch.Flush();
        it = entries_.erase(it);
    }
    batch.Flush();
    if (batch.changed) ++epoch_;
}

} // namespace pc_compat::d3d12_internal
