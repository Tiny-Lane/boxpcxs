#include "scarlett_command_allocator.h"
#include "scarlett_command_submission.h"
#include "core/queue_state/queue_value_index.h"
#include <atomic>
#include <bit>
#include <cstdio>
#include <thread>

using Microsoft::WRL::ComPtr;

int main() {
    const HMODULE d3d = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto create = d3d ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> dev;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(dev.GetAddressOf()))))
        return 1;

    ComPtr<ID3D12CommandAllocator> native, wrapper;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(native.GetAddressOf()))) ||
        FAILED(pc_compat::ScarlettCommandAllocator::Wrap(native.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT,
            IID_PPV_ARGS(wrapper.GetAddressOf())))) return 1;
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queues[2];
    ComPtr<ID3D12Fence> gates[2], done[2];
    ComPtr<ID3D12GraphicsCommandList> lists[2];
    for (unsigned i = 0; i < 2; ++i) {
        if (FAILED(dev->CreateCommandQueue(&desc, IID_PPV_ARGS(queues[i].GetAddressOf()))) ||
            FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gates[i].GetAddressOf()))) ||
            FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(done[i].GetAddressOf()))) ||
            FAILED(dev->CreateCommandList(0, desc.Type, native.Get(), nullptr, IID_PPV_ARGS(lists[i].GetAddressOf()))) ||
            FAILED(lists[i]->Close())) return 1;
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (FAILED(queues[i]->Wait(gates[i].Get(), 1))) {
            for (auto& gate : gates) gate->Signal(1);
            return 1;
        }
        ID3D12CommandList* submitted[]{lists[i].Get()};
        queues[i]->ExecuteCommandLists(1, submitted);
        if (FAILED(queues[i]->Signal(done[i].Get(), 1))) {
            for (auto& gate : gates) gate->Signal(1);
            return 1;
        }
        pc_compat::ScarlettCommandAllocator::TrackSubmissionFence(wrapper.Get(), done[i].Get(), 1);
    }
    const auto before = pc_compat::ScarlettCommandAllocator::GetRebuildStats().deferredFenceSkips;
    std::atomic<bool> finished{false};
    HRESULT resetHr = E_FAIL;
    std::thread resetter([&] {
        resetHr = wrapper->Reset();
        finished.store(true, std::memory_order_release);
    });
    const ULONGLONG start = GetTickCount64();
    while (!finished.load(std::memory_order_acquire) &&
           pc_compat::ScarlettCommandAllocator::GetRebuildStats().deferredFenceSkips == before &&
           GetTickCount64() - start < 2000) Sleep(1);
    bool ok = !finished.load(std::memory_order_acquire) &&
              pc_compat::ScarlettCommandAllocator::GetRebuildStats().deferredFenceSkips > before;
    // Retire the most recently tracked queue first. The older queue is still blocked.
    ok &= SUCCEEDED(gates[1]->Signal(1));
    const ULONGLONG waitStart = GetTickCount64();
    while (done[1]->GetCompletedValue() < 1 && GetTickCount64() - waitStart < 2000) Sleep(1);
    Sleep(30);
    ok &= done[1]->GetCompletedValue() == 1 && done[0]->GetCompletedValue() == 0 &&
          !finished.load(std::memory_order_acquire);
    ok &= SUCCEEDED(gates[0]->Signal(1));
    resetter.join();
    ok &= resetHr == S_OK && done[0]->GetCompletedValue() == 1 &&
          done[1]->GetCompletedValue() == 1 && SUCCEEDED(wrapper->Reset());
    std::puts(ok ? "PASS: allocator Reset waits for both real queue fences, including older queue"
                 : "FAIL: allocator reset or multi-queue retirement");
    // Real GPU retirement: a callback failure must not publish its fence.
    ComPtr<ID3D12CommandAllocator> publicationAllocator;
    ComPtr<ID3D12GraphicsCommandList> publicationList;
    ComPtr<ID3D12Fence> publicationFence;
    if (FAILED(dev->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(publicationAllocator.GetAddressOf()))) ||
        FAILED(dev->CreateCommandList(0, desc.Type, publicationAllocator.Get(), nullptr,
            IID_PPV_ARGS(publicationList.GetAddressOf()))) ||
        FAILED(publicationList->Close()) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(publicationFence.GetAddressOf()))))
        return 1;
    pc_compat::ScarlettCommandSubmission submission(queues[0].Get());
    auto status = std::make_shared<std::atomic<HRESULT>>(S_OK);
    std::atomic<bool> published{false};
    ID3D12CommandList* submitted[]{publicationList.Get()};
    pc_compat::DeferredCompletionOptions first{};
    first.publication = {publicationFence, 1, status};
    first.onGpuComplete = pc_compat::CompletionCallback::Create([&](HRESULT hr) noexcept -> HRESULT {
        if (SUCCEEDED(hr)) published.store(true, std::memory_order_release);
        return hr;
    });
    first.waitForCpuVisibility = true;
    const HRESULT firstHr = submission.ExecuteWithCompletion(1, submitted, std::move(first));
    bool publicationOk = SUCCEEDED(firstHr) &&
        published.load(std::memory_order_acquire) && publicationFence->GetCompletedValue() == 1 &&
        status->load(std::memory_order_acquire) == S_OK;
    pc_compat::DeferredCompletionOptions second{};
    second.publication = {publicationFence, 2, status};
    second.onGpuComplete = pc_compat::CompletionCallback::Create([](HRESULT hr) noexcept -> HRESULT {
        return FAILED(hr) ? hr : HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
    });
    second.waitForCpuVisibility = true;
    const HRESULT secondHr = submission.ExecuteWithCompletion(1, submitted, std::move(second));
    publicationOk &= secondHr == HRESULT_FROM_WIN32(ERROR_WRITE_FAULT) &&
        status->load(std::memory_order_acquire) == HRESULT_FROM_WIN32(ERROR_WRITE_FAULT) &&
        publicationFence->GetCompletedValue() == 1;
    std::puts(publicationOk ? "PASS: GPU retirement publishes success and preserves failed publication"
                            : "FAIL: deferred publication fence/status");
    // A pending retirement point remains available independently of CPU
    // publication. Exercise it with real blocked native GPU work.
    ComPtr<ID3D12Fence> retirementGate;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(retirementGate.GetAddressOf()))) ||
        FAILED(queues[0]->Wait(retirementGate.Get(), 1))) return 1;
    UINT64 marker = 0, pendingMarker = 0;
    bool nativeExecuted = false;
    const HRESULT submitHr = submission.Execute(1, submitted, &marker, {}, false, false, nullptr, &nativeExecuted);
    auto pendingFence = submission.ReferencePendingListRetirement(publicationList.Get(), pendingMarker);
    bool retirementOk = SUCCEEDED(submitHr) && nativeExecuted && marker != 0 && pendingMarker == marker &&
        pendingFence && pendingFence->GetCompletedValue() < marker;
    retirementOk &= SUCCEEDED(retirementGate->Signal(1));
    if (marker) retirementOk &= SUCCEEDED(submission.Wait(marker));
    pendingFence = submission.ReferencePendingListRetirement(publicationList.Get(), pendingMarker);
    retirementOk &= !pendingFence && pendingMarker == 0;
    std::puts(retirementOk ? "PASS: native retirement point survives until GPU completion"
                           : "FAIL: native retirement point tracking");
    using pc_compat::d3d12_internal::queue_state_detail::QueueValueIndex;
    QueueValueIndex<unsigned> index;
    index.Record(0x1000, 0x1122334455667788ull, true, 1u);
    // More writes than the old 512-entry ring could preserve.
    for (unsigned i = 0; i < 2048; ++i)
        index.Record(0x2000ull + i * 4ull, i, false, 2u);
    const auto* low = index.Find(0x1000);
    const auto* high = index.Find(0x1004);
    bool indexOk = low && high && low->value == 0x55667788u && high->value == 0x11223344u;
    index.Record(0x1004, 0xaabbccddu, false, 3u);
    low = index.Find(0x1000);
    high = index.Find(0x1004);
    indexOk &= low && high && low->producer == 1u && high->producer == 3u &&
        high->value == 0xaabbccddu;
    index.Invalidate(0x1005, 0x1006);
    indexOk &= index.Find(0x1000) != nullptr && index.Find(0x1004) == nullptr;
    // Incremental sweeps must preserve pending entries and tolerate mapping
    // invalidation or replacement between passes without skipping the tail.
    index.Sweep(2, [](unsigned producer) { return producer == 2u; });
    indexOk &= index.Find(0x2000) == nullptr && index.Find(0x2004) != nullptr;
    index.Invalidate(0x2004, 0x2008);
    index.Record(0x2008, 7, false, 3u);
    for (unsigned i = 0; i < 40; ++i)
        index.Sweep(64, [](unsigned producer) { return producer == 2u; });
    indexOk &= index.Find(0x2008) != nullptr && index.Find(0x2008)->producer == 3u &&
        index.Find(0x1000) != nullptr && index.Find(0x3ffc) == nullptr;
    index.EraseIf([](unsigned producer) { return producer == 3u; });
    indexOk &= index.Find(0x2008) == nullptr && index.Find(0x1000) != nullptr;
    std::puts(indexOk ? "PASS: value producer index retains pending writes, incrementally reclaims retired cells and handles invalidation"
                      : "FAIL: value producer index");
    return ok && publicationOk && retirementOk && indexOk ? 0 : 1;
}
