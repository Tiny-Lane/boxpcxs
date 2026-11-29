#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <d3d12.h>
#include <wrl/client.h>

#include <span>

namespace pc_compat {

class ScarlettResource;

// A GPU copy into a CPU-backed title buffer, published after queue completion.
// The recorded resources also survive command-list replay until Reset.
struct PlacedBufferReadback {
    Microsoft::WRL::ComPtr<ID3D12Resource> source;
    Microsoft::WRL::ComPtr<ID3D12Resource> destination;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;
    Microsoft::WRL::ComPtr<ID3D12Resource> scratch;
    Microsoft::WRL::ComPtr<ID3D12Resource> titleBuffer;
    void* titleBacking = nullptr;
    UINT64 destinationOffset = 0;
    UINT titlePitch = 0;
    UINT rowBytes = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT hostFootprint{};
    D3D12_BOX sourceBox{};

    void CaptureMappingGeneration() noexcept;
    UINT64 DestinationSpan() const noexcept;
    UINT64 HostSpan() const noexcept;
    HRESULT Publish() const noexcept;

private:
    UINT64 mappingGeneration_ = 0;
    UINT64 initialResolvedCpuVa_ = 0;
};

struct PlacedBufferReadbackStats {
    UINT64 queued = 0ull;
    UINT64 published = 0ull;
    UINT64 publishedBytes = 0ull;
    UINT64 droppedRemap = 0ull;
    UINT64 failed = 0ull;
    UINT64 rejectedTooLarge = 0ull;
};

void NotePlacedBufferReadbackQueued() noexcept;
void NotePlacedBufferReadbackRejectedTooLarge() noexcept;
PlacedBufferReadbackStats SnapshotPlacedBufferReadbackStats() noexcept;

// S_FALSE selects the existing native copy path. A successful prepare records
// no commands. The title must keep address-backed allocations live through
// queue completion, as required for the original copy.
HRESULT PreparePlacedBufferReadback(
    ID3D12Device& device,
    ScarlettResource& titleBuffer,
    ID3D12Resource& nativeDestination,
    ID3D12Resource& nativeSource,
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& destination,
    UINT dstX, UINT dstY, UINT dstZ,
    UINT sourceSubresource, const D3D12_BOX* sourceBox,
    PlacedBufferReadback& out) noexcept;

void RecordPlacedBufferReadback(
    ID3D12GraphicsCommandList& list,
    const PlacedBufferReadback& readback,
    const D3D12_TEXTURE_COPY_LOCATION& destination,
    UINT dstX, UINT dstY, UINT sourceSubresource) noexcept;

namespace d3d12_internal {
struct ScarlettCommandList;
std::span<const PlacedBufferReadback> RecordedPlacedBufferReadbacks(
    const ScarlettCommandList* list) noexcept;
} // namespace d3d12_internal

} // namespace pc_compat
