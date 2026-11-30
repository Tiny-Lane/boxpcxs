#include "scarlett_command_submission.h"

#include <atomic>
#include <bit>
#include <cstdio>
#include <thread>

using Microsoft::WRL::ComPtr;

static bool TestDrainDependency(ID3D12Device* device, D3D12_COMMAND_LIST_TYPE producerType,
                                bool suspend)
{
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> consumer, producer;
    ComPtr<ID3D12Fence> startGate, completionGate;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(consumer.GetAddressOf()))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(startGate.GetAddressOf()))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(completionGate.GetAddressOf()))) ||
        FAILED(device->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(allocator.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0, desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf()))) ||
        FAILED(list->Close())) return false;
    desc.Type = producerType;
    if (FAILED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(producer.GetAddressOf())))) return false;

    pc_compat::ScarlettCommandSubmission consumerSubmission(consumer.Get());
    pc_compat::ScarlettCommandSubmission producerSubmission(producer.Get());
    std::atomic<HRESULT> callbackHr{E_PENDING};
    std::atomic<bool> entered{false}, finished{false};
    if (FAILED(consumerSubmission.WaitExternalFence(startGate.Get(), 1))) return false;
    pc_compat::DeferredCompletionOptions options{};
    options.onGpuComplete = pc_compat::CompletionCallback::Create([&](HRESULT hr) noexcept {
        // Publication needs the consumer's timeline lock before it can submit
        // the cross-queue signal. The drain must not hold that lock.
        if (SUCCEEDED(hr) && !consumerSubmission.ReferenceCompletionFence()) hr = E_FAIL;
        if (SUCCEEDED(hr)) hr = producerSubmission.SignalExternalFence(completionGate.Get(), 1);
        callbackHr.store(hr, std::memory_order_release);
        return hr;
    });
    ID3D12CommandList* submitted[]{list.Get()};
    if (FAILED(consumerSubmission.ExecuteWithCompletion(1, submitted, std::move(options))) ||
        FAILED(consumerSubmission.WaitExternalFence(completionGate.Get(), 1))) {
        startGate->Signal(1);
        completionGate->Signal(1);
        return false;
    }

    HRESULT drainHr = E_PENDING;
    std::thread drainer([&] {
        entered.store(true, std::memory_order_release);
        drainHr = suspend ? consumerSubmission.Suspend(0) : consumerSubmission.Drain();
        finished.store(true, std::memory_order_release);
    });
    while (!entered.load(std::memory_order_acquire)) Sleep(1);
    // Give the drain time to enqueue its marker behind the second gate.
    Sleep(100);
    bool ok = !finished.load(std::memory_order_acquire) && SUCCEEDED(startGate->Signal(1));
    const auto deadline = GetTickCount64() + 3000;
    while (!finished.load(std::memory_order_acquire) && GetTickCount64() < deadline) Sleep(1);
    const bool progressed = finished.load(std::memory_order_acquire);
    if (!progressed) {
        // Test cleanup only. A CPU signal here is a failure, never a pass.
        std::puts("FAIL: drain blocked completion producer; releasing test gate for cleanup");
        completionGate->Signal(1);
    }
    drainer.join();
    ok &= progressed && SUCCEEDED(drainHr) && callbackHr.load(std::memory_order_acquire) == S_OK &&
          completionGate->GetCompletedValue() == 1;
    if (suspend) {
        ok &= consumerSubmission.SignalExternalFence(completionGate.Get(), 2) == DXGI_ERROR_INVALID_CALL;
        ok &= SUCCEEDED(consumerSubmission.Resume());
    }
    ok &= SUCCEEDED(consumerSubmission.SignalExternalFence(completionGate.Get(), 2));
    ok &= SUCCEEDED(consumerSubmission.Drain()) && completionGate->GetCompletedValue() == 2;
    return ok;
}

int main()
{
    const HMODULE d3d = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto create = d3d ? std::bit_cast<decltype(&D3D12CreateDevice)>(
        GetProcAddress(d3d, "D3D12CreateDevice")) : nullptr;
    ComPtr<ID3D12Device> device;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf()))))
        return 1;
    const bool compute = TestDrainDependency(device.Get(), D3D12_COMMAND_LIST_TYPE_COMPUTE, false);
    std::puts(compute ? "PASS: graphics drain permits delayed compute producer"
                      : "FAIL: graphics drain / compute dependency");
    const bool copy = TestDrainDependency(device.Get(), D3D12_COMMAND_LIST_TYPE_COPY, true);
    std::puts(copy ? "PASS: graphics suspend permits delayed copy producer and resumes"
                   : "FAIL: graphics suspend / copy dependency");
    return compute && copy ? 0 : 1;
}
