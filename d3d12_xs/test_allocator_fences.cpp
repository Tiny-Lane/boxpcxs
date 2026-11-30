#include "scarlett_command_allocator.h"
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
    return ok ? 0 : 1;
}
