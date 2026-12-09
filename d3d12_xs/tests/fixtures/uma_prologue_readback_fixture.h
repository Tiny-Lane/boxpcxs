#pragma once

#include "../integration/uma_coherency_common.h"
#include "buffer_readback_fixture.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace pc_compat::test_fixtures {

// Executes one UMA prologue plus the given list, signals and waits on the
// fence, then reads the first DWORD from the readback buffer mapped over
// mapRangeBytes bytes (the callers use 4 or 12). When resetListAfterReadback
// is true, resets allocatorToReset and list after the readback.
inline bool SubmitUmaPrologueAndReadWord(
    ID3D12Device* device,
    ID3D12CommandQueue* queue,
    ID3D12Fence* fence,
    HANDLE fenceEvent,
    UINT64& fenceValue,
    ID3D12GraphicsCommandList* list,
    UINT64 listId,
    ID3D12Resource* readback,
    SIZE_T mapRangeBytes,
    ID3D12CommandAllocator* allocatorToReset,
    bool resetListAfterReadback,
    HRESULT& outPrologueHr,
    uint32_t& outWord) noexcept
{
    using namespace pc_compat::d3d12_internal;
    UmaBufferPrologueUpload prologue{};
    const UmaSubmittedListKey key{list, listId};
    outPrologueHr = pc_compat::uma_coherency_test::PrepareTestUmaPrologueForLists(
        device, D3D12_COMMAND_LIST_TYPE_DIRECT, std::span(&key, 1u), prologue);
    if (FAILED(outPrologueHr)) return false;
    ID3D12CommandList* batch[2]{};
    UINT n = 0u;
    if (prologue.list) batch[n++] = prologue.list.Get();
    batch[n++] = list;
    queue->ExecuteCommandLists(n, batch);
    FinishUmaBufferPrologueUpload(prologue, /*nativeExecuted=*/true);
    ++fenceValue;
    if (FAILED(queue->Signal(fence, fenceValue)) ||
        FAILED(WaitForNativeFence(fence, fenceValue, 10000u, fenceEvent))) {
        return false;
    }
    prologue = {};
    std::array<std::byte, 12> staged{};
    if (FAILED(ReadbackBufferBytes(readback, 0ull, staged.data(), mapRangeBytes))) {
        return false;
    }
    std::memcpy(&outWord, staged.data(), sizeof(uint32_t));
    if (!resetListAfterReadback) return true;
    return SUCCEEDED(allocatorToReset->Reset()) && SUCCEEDED(list->Reset(allocatorToReset, nullptr));
}

} // namespace pc_compat::test_fixtures
