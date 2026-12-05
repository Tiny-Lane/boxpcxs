#include "cmdlist_texture_states.h"
#include "../../scarlett_render_binding.h"

#include <algorithm>
#include <array>
#include <climits>
#include <utility>

namespace pc_compat::d3d12_internal {
namespace {

constexpr UINT kAll = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

} // namespace

// Fixed storage bounds each native call, and never bounds the texture set.
struct CommandListTextureStates::BarrierBatch {
    ID3D12GraphicsCommandList& list;
    std::array<D3D12_RESOURCE_BARRIER, 32> barriers{};
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>, 32> restored{};
    UINT count = 0;
    UINT restoredCount = 0;
    bool changed = false;

    void Flush() noexcept
    {
        if (count) {
            list.ResourceBarrier(count, barriers.data());
            count = 0;
            for (UINT i = 0; i < restoredCount; ++i) restored[i].Reset();
            restoredCount = 0;
        }
    }

    void Transition(ID3D12Resource* texture, UINT subresource,
                    D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept
    {
        if (before == after) return;
        for (UINT i = 0; i < count; ++i) {
            const auto& pending = barriers[i].Transition;
            if (pending.pResource == texture &&
                (pending.Subresource == kAll || subresource == kAll || pending.Subresource == subresource)) {
                Flush();
                break;
            }
        }
        auto& barrier = barriers[count++];
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        barrier.Transition = {texture, subresource, before, after};
        changed = true;
        if (count == barriers.size()) Flush();
    }
};

static UINT SubresourceCount(ID3D12Device& device, const D3D12_RESOURCE_DESC& desc) noexcept
{
    D3D12_FEATURE_DATA_FORMAT_INFO formatInfo{desc.Format, 0};
    if (FAILED(device.CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &formatInfo, sizeof(formatInfo)))) {
        return 0;
    }
    const UINT slices = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : desc.DepthOrArraySize;
    return desc.MipLevels * slices * formatInfo.PlaneCount;
}

HRESULT CommandListTextureStates::AttachmentRange::FromView(
    const ScarlettClearView& view, const D3D12_RESOURCE_DESC& desc, UINT plane,
    D3D12_RESOURCE_STATES state, AttachmentRange& out) noexcept
{
    const UINT mips = desc.MipLevels;
    const UINT slices = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
        ? 1u : desc.DepthOrArraySize;
    if (view.mipSlice >= mips || view.firstArraySlice >= slices) return E_INVALIDARG;
    const UINT remaining = slices - view.firstArraySlice;
    const UINT count = view.arraySize == UINT_MAX ? remaining : view.arraySize;
    if (count == 0u || count > remaining) return E_INVALIDARG;
    const UINT subresource = view.mipSlice + (view.firstArraySlice + plane * slices) * mips;
    out = {view.resource.Get(), subresource, count, mips, state};
    return S_OK;
}

HRESULT CommandListTextureStates::Ensure(
    ID3D12GraphicsCommandList& list, ID3D12Device& device, ID3D12Resource& texture,
    UINT subresource, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_STATES resting) noexcept
{
    const StateRequest request{&texture, subresource, state, resting};
    return EnsureBatch(list, device, std::span(&request, 1u));
}

HRESULT CommandListTextureStates::EnsureBatch(
    ID3D12GraphicsCommandList& list, ID3D12Device& device,
    std::span<const StateRequest> requests) noexcept
{
    BarrierBatch batch{list};
    HRESULT hr = S_OK;
    try {
        for (const auto& request : requests) {
            hr = EnsureOne(batch, device, request);
            if (FAILED(hr)) break;
        }
    } catch (...) {
        hr = E_OUTOFMEMORY;
    }
    // Earlier requests remain recorded and tracked if a later one fails.
    batch.Flush();
    if (batch.changed) ++epoch_;
    for (const auto& request : requests) {
        const auto it = entries_.find(request.resource);
        if (it != entries_.end() && it->second.subresources.empty() &&
            it->second.resting == D3D12_RESOURCE_STATE_COMMON &&
            it->second.uniform == D3D12_RESOURCE_STATE_COMMON) {
            entries_.erase(it);
        }
    }
    return hr;
}

HRESULT CommandListTextureStates::EnsureAttachments(
    ID3D12GraphicsCommandList& list, ID3D12Device& device,
    std::span<const AttachmentRange> ranges) noexcept
{
    BarrierBatch batch{list};
    HRESULT hr = S_OK;
    try {
        for (const auto& range : ranges) {
            for (UINT slice = 0; slice < range.sliceCount; ++slice) {
                const UINT subresource = range.firstSubresource + slice * range.mipLevels;
                hr = EnsureOne(batch, device, {range.resource, subresource, range.state});
                if (FAILED(hr)) break;
            }
            if (FAILED(hr)) break;
        }
    } catch (...) {
        hr = E_OUTOFMEMORY;
    }
    batch.Flush();
    if (batch.changed) ++epoch_;
    return hr;
}

HRESULT CommandListTextureStates::EnsureOne(
    BarrierBatch& batch, ID3D12Device& device, const StateRequest& request)
{
    const auto [texture, subresource, state, resting] = request;
    if (!texture) return E_INVALIDARG;
    auto it = entries_.find(texture);
    if (it == entries_.end()) {
        const auto desc = texture->GetDesc();
        if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return E_INVALIDARG;
        const UINT count = subresource == kAll ? 0u : SubresourceCount(device, desc);
        if (subresource != kAll && subresource >= count) return E_INVALIDARG;
        if (state == resting) return S_OK;
        it = entries_.try_emplace(texture).first;
        it->second.texture = texture;
        it->second.resting = resting;
        it->second.uniform = resting;
        it->second.subresourceCount = count;
    }
    auto& entry = it->second;
    if (entry.resting != resting) return E_INVALIDARG;
    if (subresource == kAll) {
        if (entry.subresources.empty()) {
            batch.Transition(texture, kAll, entry.uniform, state);
        } else {
            for (UINT i = 0; i < entry.subresources.size(); ++i) {
                batch.Transition(texture, i, entry.subresources[i], state);
            }
            entry.subresources.clear();
        }
        entry.uniform = state;
        return S_OK;
    }
    if (!entry.subresourceCount) entry.subresourceCount = SubresourceCount(device, texture->GetDesc());
    if (subresource >= entry.subresourceCount) return E_INVALIDARG;
    if (entry.subresources.empty()) {
        if (entry.subresourceCount == 1u) {
            batch.Transition(texture, kAll, entry.uniform, state);
            entry.uniform = state;
            return S_OK;
        }
        if (entry.uniform == state) return S_OK;
        entry.subresources.resize(entry.subresourceCount, entry.uniform);
    }
    auto& before = entry.subresources[subresource];
    if (before != state) {
        batch.Transition(texture, subresource, before, state);
        before = state;
        if (std::all_of(entry.subresources.begin(), entry.subresources.end(),
                [state](auto current) { return current == state; })) {
            entry.uniform = state;
            entry.subresources.clear();
        }
    }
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
    return static_cast<D3D12_RESOURCE_STATES>(UINT_MAX);
}

CommandListTextureStates::StateView CommandListTextureStates::LookupStates(
    ID3D12Resource* texture) const noexcept
{
    const auto it = entries_.find(texture);
    if (it == entries_.end()) return {D3D12_RESOURCE_STATE_COMMON, {}};
    return {it->second.uniform, it->second.subresources};
}

bool CommandListTextureStates::HasMixedState(ID3D12Resource* texture) const noexcept
{
    const auto it = entries_.find(texture);
    return it != entries_.end() && !it->second.subresources.empty();
}

void CommandListTextureStates::RestoreEntry(BarrierBatch& batch, Entry& entry) noexcept
{
    auto* const texture = entry.texture.Get();
    if (entry.subresources.empty()) {
        batch.Transition(texture, kAll, entry.uniform, entry.resting);
    } else {
        for (UINT i = 0; i < entry.subresources.size(); ++i) {
            batch.Transition(texture, i, entry.subresources[i], entry.resting);
        }
    }
    // Retain operands through Flush. Recording callers retain them through execution.
    if (batch.count && batch.barriers[batch.count - 1u].Transition.pResource == texture) {
        batch.restored[batch.restoredCount++] = std::move(entry.texture);
    }
}

void CommandListTextureStates::RestoreResource(
    ID3D12GraphicsCommandList& list, ID3D12Resource* texture) noexcept
{
    const auto it = entries_.find(texture);
    if (it == entries_.end()) return;
    BarrierBatch batch{list};
    RestoreEntry(batch, it->second);
    entries_.erase(it);
    batch.Flush();
    if (batch.changed) ++epoch_;
}

void CommandListTextureStates::Restore(
    ID3D12GraphicsCommandList& list, std::span<const AttachmentRange> keep) noexcept
{
    if (entries_.empty()) return;
    BarrierBatch batch{list};
    for (auto it = entries_.begin(); it != entries_.end();) {
        auto& [texture, entry] = *it;
        const bool selected = std::any_of(keep.begin(), keep.end(),
            [texture](const AttachmentRange& range) { return range.resource == texture; });
        const auto keepsSubresource = [&](UINT subresource) {
            return std::any_of(keep.begin(), keep.end(), [&](const AttachmentRange& range) {
                if (range.resource != texture || subresource < range.firstSubresource) return false;
                const UINT relative = subresource - range.firstSubresource;
                return relative % range.mipLevels == 0u && relative / range.mipLevels < range.sliceCount;
            });
        };
        bool retained = false;
        if (selected && !entry.subresources.empty()) {
            for (UINT subresource = 0; subresource < entry.subresources.size(); ++subresource) {
                auto& state = entry.subresources[subresource];
                if (state == entry.resting) continue;
                if (keepsSubresource(subresource)) {
                    retained = true;
                } else {
                    batch.Transition(texture, subresource, state, entry.resting);
                    state = entry.resting;
                }
            }
        } else if (selected) {
            // A uniform entry can cheaply stay in place if the next
            // attachments still cover it. Otherwise restore without allocating
            // a subresource array and let EnsureOne reacquire the new range.
            retained = entry.subresourceCount != 0u;
            for (UINT subresource = 0; retained && subresource < entry.subresourceCount; ++subresource) {
                retained = keepsSubresource(subresource);
            }
        }
        if (retained) {
            ++it;
            continue;
        }
        RestoreEntry(batch, entry);
        it = entries_.erase(it);
    }
    batch.Flush();
    if (batch.changed) ++epoch_;
}

} // namespace pc_compat::d3d12_internal
