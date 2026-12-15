#pragma once

#include "c03_p05_barriers_state_oracles.h"

namespace pc_compat::tests {

inline test_runner::CaseResult RunSelfTextureCopyReplay(const test_runner::CaseContext&)
{
    using namespace d3d12_internal;
    using namespace c03_p05_oracles::detail;
    using test_runner::CaseResult;

    DebugGpuContext gpu;
    std::string error;
    if (!gpu.Init(error)) return CaseResult::Blocked(error);

    ComPtr<ID3D12Resource> texture, upload, readback;
    ResourceCleanupGuard cleanup;
    constexpr auto common = D3D12_RESOURCE_STATE_COMMON;
    constexpr auto copySource = D3D12_RESOURCE_STATE_COPY_SOURCE;
    constexpr auto copyDest = D3D12_RESOURCE_STATE_COPY_DEST;
    if (FAILED(gpu.CreateTexture2D(4u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, common,
            D3D12_RESOURCE_FLAG_NONE, nullptr, texture, cleanup, /*markCommonRest=*/false))) {
        return CaseResult::Fail("self-copy texture creation failed");
    }

    D3D12_TEXTURE_COPY_LOCATION tex{};
    tex.pResource = texture.Get();
    tex.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION memory{};
    memory.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    const auto desc = texture->GetDesc();
    UINT64 byteCount = 0u;
    gpu.device->GetCopyableFootprints(&desc, 0u, 1u, 0u, &memory.PlacedFootprint,
                                     nullptr, nullptr, &byteCount);
    constexpr std::array<uint32_t, 4> seed{0xff4c2301u, 0xff5d3402u, 0xff6e4503u, 0xff7f5604u};
    if (FAILED(gpu.CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, byteCount, D3D12_RESOURCE_STATE_GENERIC_READ,
            D3D12_RESOURCE_FLAG_NONE, upload, cleanup)) ||
        FAILED(gpu.CreateBuffer(D3D12_HEAP_TYPE_READBACK, byteCount, copyDest,
            D3D12_RESOURCE_FLAG_NONE, readback, cleanup)) ||
        !gpu.UploadBytes(upload.Get(), 0u, seed.data(), sizeof(seed))) {
        return CaseResult::Fail("self-copy staging buffer setup failed");
    }

    ComPtr<ID3D12GraphicsCommandList> init;
    if (FAILED(gpu.device->CreateCommandList(
            0u, D3D12_COMMAND_LIST_TYPE_DIRECT, gpu.allocator.Get(), nullptr, IID_PPV_ARGS(&init)))) {
        return CaseResult::Fail("self-copy initialization list creation failed");
    }
    memory.pResource = upload.Get();
    EmitNativeTransition(init.Get(), texture.Get(), 0u, common, copyDest);
    init->CopyTextureRegion(&tex, 0u, 0u, 0u, &memory, nullptr);
    EmitNativeTransition(init.Get(), texture.Get(), 0u, copyDest, common);
    if (FAILED(init->Close())) return CaseResult::Fail("self-copy initialization Close failed");
    ID3D12CommandList* initLists[]{init.Get()};
    if (!gpu.SubmitAndWait(initLists, 1u, error) || !gpu.CheckNoDebugErrors(error)) {
        return CaseResult::Fail(error);
    }
    if (FAILED(gpu.allocator->Reset())) return CaseResult::Fail("self-copy allocator Reset failed");

    auto list = gpu.CreateScarlettList();
    if (!list) return CaseResult::Fail("self-copy Scarlett list creation failed");
    const D3D12_BOX left{0u, 0u, 0u, 3u, 1u, 1u};
    ScarlettCommandList::CopyTextureRegionX(list.get(), &tex, 1u, 0u, 0u, &tex, &left);
    memory.pResource = readback.Get();
    auto* const native = list->desktop.Get();
    EmitNativeTransition(native, texture.Get(), 0u, common, copySource);
    native->CopyTextureRegion(&memory, 0u, 0u, 0u, &tex, nullptr);
    EmitNativeTransition(native, texture.Get(), 0u, copySource, common);
    if (FAILED(ScarlettCommandList::Close(list.get()))) return CaseResult::Fail("self-copy Close failed");

    std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)> titleQueue(
        new ScarlettCommandQueue{GetScarlettCommandQueueVTable(), 0u, 1u,
            D3D12_COMMAND_LIST_TYPE_DIRECT, gpu.queue, {}}, &ScarlettCommandQueue::Release);
    void* const lists[]{list.get()};
    const std::array<std::array<uint32_t, 4>, 2> expected{{
        {seed[0], seed[0], seed[1], seed[2]},
        {seed[0], seed[0], seed[0], seed[1]},
    }};
    // The overlapping copy shifts existing values on each execution. The
    // second pattern also proves that the original recording ran again.
    for (size_t pass = 0; pass < expected.size(); ++pass) {
        const auto prior = titleQueue->submission.LastSignaledValueSnapshot();
        ScarlettCommandQueue::ExecuteCommandListsX(titleQueue.get(), 1u, lists, 0ull, 0u);
        DrainOrderedAsyncSubmitLaneForGlobalSync();
        const auto signaled = titleQueue->submission.LastSignaledValueSnapshot();
        const HRESULT waited = signaled > prior ? titleQueue->submission.Wait(signaled) : E_FAIL;
        if (!gpu.CheckNoDebugErrors(error)) return CaseResult::Fail(error);
        if (FAILED(waited) || FAILED(gpu.device->GetDeviceRemovedReason())) {
            return CaseResult::Fail("self-copy execution did not retire");
        }

        std::array<uint32_t, 4> actual{};
        if (!gpu.ReadbackBytes(readback.Get(), 0u, actual.data(), sizeof(actual)) || actual != expected[pass]) {
            return CaseResult::Fail(pass ? "self-copy replay bytes mismatch" : "first self-copy bytes mismatch");
        }
    }
    return CaseResult::Pass("Closed DIRECT self-copy replay preserved exact bytes and scratch state");
}

inline void RegisterSelfTextureCopyReplayCase(std::vector<test_runner::CaseSpec>& cases)
{
    using namespace test_runner;
    cases.push_back(CaseSpec{
        "self-texture-copy-replay", "rendering", "copy,replay,barriers", kDepGpu, true, true, false,
        "Overlapping texture self-copy: live Debug Layer and exact GPU bytes on closed DIRECT replay",
        &RunSelfTextureCopyReplay,
    });
}

} // namespace pc_compat::tests
