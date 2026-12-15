#pragma once

#include "c03_p05_barriers_state_oracles.h"
#include "../../memory/scarlett_texture_readback.h"
#include "../fixtures/environment_process_fixture.h"

namespace pc_compat::tests {

inline constexpr std::string_view kMappedTextureDmaChild = "--internal-mapped-texture-dma-child";

inline test_runner::CaseResult RunMappedTextureDmaReadback(const test_runner::CaseContext&)
{
    using namespace d3d12_internal;
    using namespace c03_p05_oracles::detail;
    using test_runner::CaseResult;

    DebugGpuContext gpu;
    std::string error;
    wchar_t gbvFlag[2]{};
    const bool gpuValidation = GetEnvironmentVariableW(L"BOXPCXS_TEST_DMA_GBV", gbvFlag, 2u) == 1u &&
        gbvFlag[0] == L'1';
    if (!gpu.Init(error, gpuValidation, /*allowWarp=*/false)) return CaseResult::Blocked(error);
    InstallMappedTextureReadbackHooks();
    auto& hub = MappedTextureReadbackHub::Instance();

    struct MappedTarget {
        std::array<std::byte, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT> titleMemory{};
        ComPtr<ID3D12Resource> native, proxy;
        void* ptr = nullptr;
    };
    MappedTarget target, dormant;
    ComPtr<ID3D12Resource> upload, bufferReadback;
    ResourceCleanupGuard cleanup;
    const D3D12_RANGE noWrite{};
    const auto enroll = [&](MappedTarget& out, const wchar_t* name) {
        if (FAILED(gpu.CreateTexture2D(1u, 1u, DXGI_FORMAT_R32G32B32A32_FLOAT,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                nullptr, out.native, cleanup))) return false;
        static_cast<void>(out.native->SetName(name));
        auto titleDesc = out.native->GetDesc();
        titleDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(ScarlettResource::Wrap(out.native.Get(),
                reinterpret_cast<UINT64>(out.titleMemory.data()), out.titleMemory.size(),
                true, IID_PPV_ARGS(&out.proxy), nullptr, &titleDesc)) ||
            FAILED(out.proxy->Map(0u, nullptr, &out.ptr))) return false;
        out.proxy->Unmap(0u, &noWrite);
        return out.ptr && out.ptr != out.titleMemory.data() && hub.IsEnrolledFast(out.native.Get());
    };
    using Pixel = std::array<float, 4>;
    const auto matches = [&](const MappedTarget& source, const Pixel& expected) {
        void* ptr = nullptr;
        if (FAILED(source.proxy->Map(0u, nullptr, &ptr)) || !ptr) return false;
        const bool ok = ptr == source.ptr && std::memcmp(ptr, expected.data(), sizeof(expected)) == 0;
        source.proxy->Unmap(0u, &noWrite);
        return ok;
    };
    if (!enroll(target, L"DMA oracle mapped target")) {
        return CaseResult::Fail("DMA texture did not enroll through title Map");
    }

    constexpr Pixel first{1.25f, 2.5f, 3.75f, 4.0f};
    constexpr Pixel second{5.5f, 6.75f, 7.25f, 8.0f};
    constexpr UINT64 secondOffset = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    const auto desc = target.native->GetDesc();
    D3D12_TEXTURE_COPY_LOCATION from{};
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    UINT64 footprintBytes = 0ull;
    gpu.device->GetCopyableFootprints(&desc, 0u, 1u, 0u, &from.PlacedFootprint,
                                     nullptr, nullptr, &footprintBytes);
    if (FAILED(gpu.CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, secondOffset + footprintBytes,
            D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, upload, cleanup)) ||
        FAILED(gpu.CreateBuffer(D3D12_HEAP_TYPE_READBACK, sizeof(Pixel), D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_FLAG_NONE, bufferReadback, cleanup)) ||
        !gpu.UploadBytes(upload.Get(), 0u, first.data(), sizeof(first)) ||
        !gpu.UploadBytes(upload.Get(), secondOffset, second.data(), sizeof(second))) {
        return CaseResult::Fail("DMA upload setup failed");
    }
    static_cast<void>(upload->SetName(L"DMA oracle pixel upload"));
    static_cast<void>(bufferReadback->SetName(L"DMA oracle unrelated buffer readback"));
    from.pResource = upload.Get();
    D3D12_TEXTURE_COPY_LOCATION to{};
    to.pResource = target.proxy.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

    using TitleQueue = std::unique_ptr<ScarlettCommandQueue, decltype(&ScarlettCommandQueue::Release)>;
    const auto makeQueue = [](D3D12_COMMAND_LIST_TYPE type, const ComPtr<ID3D12CommandQueue>& queue) {
        return TitleQueue(new ScarlettCommandQueue{GetScarlettCommandQueueVTable(),
            0u, 1u, type, queue, {}}, &ScarlettCommandQueue::Release);
    };
    const auto submit = [&](ScarlettCommandQueue& queue, ScarlettCommandList& list, const char* stage) {
        const auto check = [&](const char* phase) {
            std::string debug;
            if (gpu.CheckNoDebugErrors(debug)) return true;
            error = std::string(stage) + " " + phase + ": " + debug;
            return false;
        };
        // Errors here belong to title recording, before any readback
        // epilogue is acquired or any native queue receives this list.
        if (!check("recording")) return false;
        const HRESULT close = ScarlettCommandList::Close(&list);
        if (!check("close")) return false;
        if (FAILED(close)) {
            error = std::string(stage) + " Close failed";
            return false;
        }
        const auto prior = queue.submission.LastSignaledValueSnapshot();
        void* const lists[]{&list};
        ScarlettCommandQueue::ExecuteCommandListsX(&queue, 1u, lists, 0ull, 0u);
        DrainOrderedAsyncSubmitLaneForGlobalSync();
        const auto fence = queue.submission.LastSignaledValueSnapshot();
        const HRESULT waited = fence > prior ? queue.submission.Wait(fence) : E_FAIL;
        if (!check("submission")) return false;
        if (FAILED(waited) || FAILED(gpu.device->GetDeviceRemovedReason())) {
            error = std::string(stage) + " submission did not retire";
            return false;
        }
        return true;
    };

    auto direct = makeQueue(D3D12_COMMAND_LIST_TYPE_DIRECT, gpu.queue);
    auto firstList = gpu.CreateScarlettList();
    if (!firstList) return CaseResult::Fail("DIRECT list creation failed");
    static_cast<void>(firstList->desktop->SetName(L"DMA oracle DIRECT title writer"));
    ScarlettCommandList::CopyTextureRegionX(firstList.get(), &to, 0u, 0u, 0u, &from, nullptr);
    if (!submit(*direct, *firstList, "DIRECT title writer")) return CaseResult::Fail(error);
    if (!matches(target, first)) return CaseResult::Fail("DIRECT baseline texel mismatch");

    // This second enrolled target has no work on the COPY queue. Even its
    // initial-copy flag must not make the DMA submit sample it.
    if (!enroll(dormant, L"DMA oracle unassociated mapped target")) {
        return CaseResult::Fail("unrelated texture did not enroll through title Map");
    }
    const auto before = hub.SnapshotStats().copiesRecorded;
    ComPtr<ID3D12CommandQueue> copyQueue;
    ComPtr<ID3D12CommandAllocator> copyAlloc;
    constexpr auto copyType = D3D12_COMMAND_LIST_TYPE_COPY;
    const D3D12_COMMAND_QUEUE_DESC queueDesc{copyType, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    if (FAILED(gpu.device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&copyQueue))) ||
        FAILED(gpu.device->CreateCommandAllocator(copyType, IID_PPV_ARGS(&copyAlloc)))) {
        return CaseResult::Fail("DMA queue or allocator creation failed");
    }
    auto dma = makeQueue(copyType, copyQueue);
    const auto makeCopyList = [&]() -> DebugGpuContext::ScarlettListPtr {
        ComPtr<ID3D12GraphicsCommandList> native;
        if (FAILED(gpu.device->CreateCommandList(0u, copyType, copyAlloc.Get(), nullptr, IID_PPV_ARGS(&native)))) {
            return DebugGpuContext::ScarlettListPtr(nullptr, &ScarlettCommandList::Release);
        }
        DebugGpuContext::ScarlettListPtr list(
            new ScarlettCommandList(std::move(native), copyAlloc.Get(), false, nullptr), &ScarlettCommandList::Release);
        list->titleListType = copyType;
        if (!list->stream.Initialize(GetScarlettCommandListVTable(false, false, false), 64u)) list.reset();
        return list;
    };
    auto writer = makeCopyList();
    if (!writer) return CaseResult::Fail("DMA texture writer list creation failed");
    static_cast<void>(writer->desktop->SetName(L"DMA oracle COPY title writer"));
    from.PlacedFootprint.Offset = secondOffset;
    ScarlettCommandList::CopyTextureRegionX(writer.get(), &to, 0u, 0u, 0u, &from, nullptr);
    if (!submit(*dma, *writer, "COPY title writer")) return CaseResult::Fail(error);
    // No subsequent DIRECT work or explicit hub record. The COPY fence itself
    // must cover publication to the pointer the title obtained before the write.
    if (!matches(target, second) || hub.SnapshotStats().copiesRecorded != before + 1ull) {
        return CaseResult::Fail("DMA texture write did not publish exactly its mapped texel");
    }

    if (FAILED(copyAlloc->Reset())) return CaseResult::Fail("DMA allocator Reset failed");
    auto unrelated = makeCopyList();
    if (!unrelated) return CaseResult::Fail("DMA unrelated list creation failed");
    static_cast<void>(unrelated->desktop->SetName(L"DMA oracle unrelated COPY list"));
    ScarlettCommandList::CopyBufferRegionX(
        unrelated.get(), bufferReadback.Get(), 0ull, upload.Get(), secondOffset, sizeof(second));
    if (!submit(*dma, *unrelated, "unrelated COPY list")) return CaseResult::Fail(error);
    Pixel copied{};
    if (!gpu.ReadbackBytes(bufferReadback.Get(), 0u, copied.data(), sizeof(copied)) || copied != second ||
        hub.SnapshotStats().copiesRecorded != before + 1ull) {
        return CaseResult::Fail("unrelated valid DMA copy disturbed mapped texture readback");
    }
    return CaseResult::Pass(gpuValidation
        ? "GPU-based validation: mapped texel and unrelated COPY verified with no debug errors"
        : "Hardware COPY: mapped texel visible after COPY fence; unrelated COPY records no texture snapshots");
}

inline int RunMappedTextureDmaReadbackChild()
{
    const auto result = RunMappedTextureDmaReadback(test_runner::CaseContext{});
    const bool passed = result.outcome == test_runner::CaseOutcome::Pass;
    std::printf("[mapped-texture-dma-child] %s: %s\n", passed ? "PASS" : "FAIL", result.reason.c_str());
    return passed ? 0 : 1;
}

inline void RegisterMappedTextureDmaReadbackCase(std::vector<test_runner::CaseSpec>& cases)
{
    using namespace test_runner;
    cases.push_back(CaseSpec{
        "mapped-texture-dma-readback", "rendering", "copy,readback,submission", kDepGpu, true, true, false,
        "Title Map reflects DMA writes after the COPY fence, without extra DIRECT work",
        [](const CaseContext&) {
            // Enable the Debug Layer before the first device in this process,
            // not after another case has already created a hardware device.
            const std::wstring probe(kMappedTextureDmaChild.begin(), kMappedTextureDmaChild.end());
            return test_fixtures::RunSelfWithEnvironment(nullptr, nullptr, probe, 60000u)
                ? CaseResult::Pass("Mapped readback verified in a fresh hardware debug process")
                : CaseResult::Fail("Isolated mapped COPY readback failed; see child diagnostics");
        },
    });
}

} // namespace pc_compat::tests
