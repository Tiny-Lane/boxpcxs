#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <unordered_map>
#include <span>
#include <vector>

namespace pc_compat::d3d12_internal {

// Texture state is local to a physical recording. Callers that temporarily
// hand a texture to a native helper must first restore its resting state.
class CommandListTextureStates {
public:
    [[nodiscard]] HRESULT Ensure(
        ID3D12GraphicsCommandList& list, ID3D12Device& device, ID3D12Resource& texture,
        UINT subresource, D3D12_RESOURCE_STATES state,
        D3D12_RESOURCE_STATES resting = D3D12_RESOURCE_STATE_COMMON) noexcept;
    [[nodiscard]] D3D12_RESOURCE_STATES Lookup(
        ID3D12Resource* texture, UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATES resting = D3D12_RESOURCE_STATE_COMMON) const noexcept;
    void Restore(ID3D12GraphicsCommandList& list, std::span<ID3D12Resource* const> keep = {}) noexcept;
    [[nodiscard]] UINT64 Epoch() const noexcept { return epoch_; }

private:
    struct Entry {
        Microsoft::WRL::ComPtr<ID3D12Resource> texture;
        D3D12_RESOURCE_STATES resting = D3D12_RESOURCE_STATE_COMMON;
        D3D12_RESOURCE_STATES uniform = D3D12_RESOURCE_STATE_COMMON;
        std::vector<D3D12_RESOURCE_STATES> subresources;
    };

    std::unordered_map<ID3D12Resource*, Entry> entries_;
    UINT64 epoch_ = 0;
};

} // namespace pc_compat::d3d12_internal
