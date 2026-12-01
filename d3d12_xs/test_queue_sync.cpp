#include "scarlett_command_submission.h"
#include "d3d12_xs_abi.h"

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

// The producer has submitted its GPU work, but CPU publication cannot occur
// until a later host action. Synchronous Execute must not block on that write.
enum class HeldBoundary { None, Suspend, ListReset, AllocatorReset };

static bool TestDeferredAddressProgress(ID3D12Device* desktop, bool directSignal,
                                        HeldBoundary boundary = HeldBoundary::None)
{
    SetEnvironmentVariableW(L"PC_COMPAT_D3D12_ASYNC_SUBMIT", L"0");
    const HMODULE dll = LoadLibraryW(L"d3d12_xs.dll");
    const auto createDevice = dll ? std::bit_cast<PFN_D3D12_XBOX_CREATE_DEVICE>(
        GetProcAddress(dll, "D3D12XboxCreateDevice")) : nullptr;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = D3D12XBOX_SCARLETT_CREATE_VERSION;
    params.GraphicsCommandQueueRingSizeBytes = 1024u * 1024u;
    ComPtr<IUnknown> device;
    if (!createDevice || FAILED(createDevice(nullptr, &params, __uuidof(ID3D12Device11),
        reinterpret_cast<void**>(device.GetAddressOf())))) return false;
    const auto* vt = *reinterpret_cast<const FARPROC* const*>(device.Get());
    using CreateQueue = HRESULT (STDMETHODCALLTYPE*)(void*, const ScarlettCommandQueueDesc*, REFIID, void**);
    using CreateDirectQueue = HRESULT (STDMETHODCALLTYPE*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
    using CreateList = HRESULT (STDMETHODCALLTYPE*)(void*, const ScarlettCommandListDesc*,
        ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    using Close = HRESULT (STDMETHODCALLTYPE*)(void*);
    using CreateAlloc = HRESULT (STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
    using Reset = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12CommandAllocator*, ID3D12PipelineState*, UINT);
    using Suspend = HRESULT (STDMETHODCALLTYPE*)(void*, UINT);
    using WaitValue = void (STDMETHODCALLTYPE*)(void*, UINT_PTR, UINT, UINT64, UINT);
    using WriteValue = void (STDMETHODCALLTYPE*)(void*, UINT_PTR, UINT64, UINT64, UINT);
    using Execute = void (STDMETHODCALLTYPE*)(void*, UINT, void* const*, UINT64, UINT);
    using FenceOp = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64);
    ComPtr<IUnknown> consumer, producer, lists[2];
    const D3D12_COMMAND_QUEUE_DESC direct{};
    const ScarlettCommandQueueDesc compute{D3D12_COMMAND_LIST_TYPE_COMPUTE,
        D3D12_COMMAND_QUEUE_FLAG_NONE, 3, 0};
    if (FAILED(std::bit_cast<CreateDirectQueue>(vt[0x40 / sizeof(FARPROC)])(device.Get(), &direct,
            __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(consumer.GetAddressOf()))) ||
        FAILED(std::bit_cast<CreateQueue>(vt[0x180 / sizeof(FARPROC)])(device.Get(), &compute,
            __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(producer.GetAddressOf())))) return false;
    ComPtr<ID3D12CommandAllocator> allocators[2];
    const D3D12_COMMAND_LIST_TYPE types[]{D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE};
    for (size_t i = 0; i < 2; ++i) {
        const ScarlettCommandListDesc desc{types[i], 6u, 1u, 0u};
        // Title compute lists can use a direct native backing to publish depth
        // planes. Allocate through the title device so the native types match.
        const HRESULT allocHr = boundary == HeldBoundary::AllocatorReset || i == 1u
            ? std::bit_cast<CreateAlloc>(vt[0x48 / sizeof(FARPROC)])(device.Get(), types[i],
                IID_PPV_ARGS(allocators[i].GetAddressOf()))
            : desktop->CreateCommandAllocator(types[i], IID_PPV_ARGS(allocators[i].GetAddressOf()));
        if (FAILED(allocHr) ||
            FAILED(std::bit_cast<CreateList>(vt[0x248 / sizeof(FARPROC)])(device.Get(), &desc,
                allocators[i].Get(), nullptr, __uuidof(ID3D12GraphicsCommandList),
                reinterpret_cast<void**>(lists[i].GetAddressOf())))) return false;
    }
    auto* values = static_cast<volatile UINT64*>(VirtualAlloc(nullptr, 8u * 1024u * 1024u,
        MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!values) return false;
    ComPtr<ID3D12Fence> gate, done;
    const auto* ct = *reinterpret_cast<const FARPROC* const*>(consumer.Get());
    const auto* pt = *reinterpret_cast<const FARPROC* const*>(producer.Get());
    const auto* cl = *reinterpret_cast<const FARPROC* const*>(lists[0].Get());
    const auto* pl = *reinterpret_cast<const FARPROC* const*>(lists[1].Get());
    bool ok = SUCCEEDED(desktop->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gate.GetAddressOf()))) &&
              SUCCEEDED(desktop->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(done.GetAddressOf())));
    if (ok) {
        std::bit_cast<WaitValue>(cl[0x250 / sizeof(FARPROC)])(lists[0].Get(),
            reinterpret_cast<UINT_PTR>(values), D3D12_COMPARISON_FUNC_EQUAL, 7, 0);
        std::bit_cast<WriteValue>(pl[0x240 / sizeof(FARPROC)])(lists[1].Get(),
            reinterpret_cast<UINT_PTR>(values), 7, 0, 0);
        ok = SUCCEEDED(std::bit_cast<Close>(cl[0x48 / sizeof(FARPROC)])(lists[0].Get())) &&
             SUCCEEDED(std::bit_cast<Close>(pl[0x48 / sizeof(FARPROC)])(lists[1].Get())) &&
             SUCCEEDED(std::bit_cast<FenceOp>(pt[0x88 / sizeof(FARPROC)])(producer.Get(), gate.Get(), 1));
    }
    if (ok) {
        void* p[]{lists[1].Get()};
        std::bit_cast<Execute>(pt[0x118 / sizeof(FARPROC)])(producer.Get(), 1, p, 0, 0);
        std::atomic<bool> returned{false};
        HRESULT signalHr = E_PENDING;
        std::thread submitter([&] {
            if (directSignal) {
                // No held address wait exists yet. Signal itself must be
                // retained, and the later consumer must not overtake it.
                signalHr = std::bit_cast<FenceOp>(pt[0x80 / sizeof(FARPROC)])(producer.Get(), done.Get(), 1);
                if (SUCCEEDED(signalHr))
                    signalHr = std::bit_cast<FenceOp>(pt[0x80 / sizeof(FARPROC)])(producer.Get(), done.Get(), 2);
            } else {
                void* c[]{lists[0].Get()};
                std::bit_cast<Execute>(ct[0x118 / sizeof(FARPROC)])(consumer.Get(), 1, c, 0, 0);
                signalHr = std::bit_cast<FenceOp>(ct[0x80 / sizeof(FARPROC)])(consumer.Get(), done.Get(), 1);
            }
            returned.store(true, std::memory_order_release);
        });
        const auto deadline = GetTickCount64() + 1500;
        while (!returned.load(std::memory_order_acquire) && GetTickCount64() < deadline) Sleep(1);
        ok = returned.load(std::memory_order_acquire) && done->GetCompletedValue() == 0 && *values == 0;
        if (ok && boundary != HeldBoundary::None) {
            HRESULT hr = E_FAIL;
            if (boundary == HeldBoundary::Suspend)
                hr = std::bit_cast<Suspend>(ct[0xB8 / sizeof(FARPROC)])(consumer.Get(), 0);
            else if (boundary == HeldBoundary::ListReset)
                hr = std::bit_cast<Reset>(cl[0x458 / sizeof(FARPROC)])(lists[0].Get(), allocators[0].Get(), nullptr, 0);
            else
                hr = allocators[0]->Reset();
            ok &= hr == HRESULT_FROM_WIN32(ERROR_TIMEOUT) && done->GetCompletedValue() == 0 && *values == 0;
        }
        const HRESULT releaseHr = gate->Signal(1);
        submitter.join();
        // No title queue API calls here: held work must progress on its own.
        const auto completeDeadline = GetTickCount64() + 3000;
        const UINT64 expected = directSignal ? 2u : 1u;
        while (done->GetCompletedValue() < expected && GetTickCount64() < completeDeadline) Sleep(1);
        ok &= SUCCEEDED(releaseHr) && SUCCEEDED(signalHr) && done->GetCompletedValue() == expected && *values == 7;
        if (ok && boundary == HeldBoundary::Suspend) {
            ok &= SUCCEEDED(std::bit_cast<Suspend>(ct[0xB8 / sizeof(FARPROC)])(consumer.Get(), 0));
            ok &= SUCCEEDED(std::bit_cast<Close>(ct[0xC0 / sizeof(FARPROC)])(consumer.Get()));
        } else if (ok && boundary == HeldBoundary::ListReset) {
            ok &= SUCCEEDED(std::bit_cast<Reset>(cl[0x458 / sizeof(FARPROC)])(lists[0].Get(), allocators[0].Get(), nullptr, 0));
            ok &= SUCCEEDED(std::bit_cast<Close>(cl[0x48 / sizeof(FARPROC)])(lists[0].Get()));
        } else if (ok && boundary == HeldBoundary::AllocatorReset) {
            ok &= SUCCEEDED(allocators[0]->Reset());
        }
    }
    lists[0].Reset();
    lists[1].Reset();
    if (ok) VirtualFree(const_cast<UINT64*>(values), 0, MEM_RELEASE);
    return ok;
}

static bool TestFenceWaitRecovery(ID3D12Device* device)
{
    ComPtr<ID3D12Fence> gate, done;
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(queue.GetAddressOf()))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gate.GetAddressOf()))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(done.GetAddressOf()))) ||
        FAILED(queue->Wait(gate.Get(), 1)) || FAILED(queue->Signal(done.Get(), 1))) return false;

    const auto timeout = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    bool ok = pc_compat::CheckFenceProgress(done.Get(), 1, device) == S_FALSE;
    ok &= pc_compat::WaitForFenceProgress(done.Get(), 1, 30, device) == timeout;
    ok &= done->GetCompletedValue() == 0 && device->GetDeviceRemovedReason() == S_OK;

    // A timed-out registration can wake the next wait. That event must
    // not be mistaken for completion of its new target.
    ok &= SUCCEEDED(gate->Signal(1));
    ok &= pc_compat::WaitForFenceProgress(done.Get(), 1, 3000, device) == S_OK;
    ok &= pc_compat::WaitForFenceProgress(done.Get(), 2, 30, device) == timeout;
    std::atomic<HRESULT> publication{HRESULT_FROM_WIN32(ERROR_WRITE_FAULT)};
    ok &= pc_compat::WaitForFenceProgress(done.Get(), 2, 30, device, &publication) ==
        HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
    ok &= SUCCEEDED(queue->Signal(done.Get(), 2));
    ok &= pc_compat::WaitForFenceProgress(done.Get(), 2, 3000, device) == S_OK;
    return ok && done->GetCompletedValue() == 2 && device->GetDeviceRemovedReason() == S_OK;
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
    const bool publication = TestDeferredAddressProgress(device.Get(), false);
    std::puts(publication ? "PASS: deferred address wait releases submission and progresses without title calls"
                          : "FAIL: deferred address wait blocked or did not progress");
    const bool signal = TestDeferredAddressProgress(device.Get(), true);
    std::puts(signal ? "PASS: deferred title signals return promptly and preserve publication order"
                     : "FAIL: title signal blocked or overtook publication");
    const bool recovery = TestFenceWaitRecovery(device.Get());
    std::puts(recovery ? "PASS: timeout and publication failure remain distinct; native fence wait recovers"
                       : "FAIL: fence timeout classification or recovery");
    const bool suspendTimeout = TestDeferredAddressProgress(device.Get(), false, HeldBoundary::Suspend);
    std::puts(suspendTimeout ? "PASS: suspend timeout retains work and can be retried" : "FAIL: suspend timeout recovery");
    const bool listTimeout = TestDeferredAddressProgress(device.Get(), false, HeldBoundary::ListReset);
    std::puts(listTimeout ? "PASS: list reset timeout preserves recording and can be retried" : "FAIL: list reset timeout recovery");
    const bool allocTimeout = TestDeferredAddressProgress(device.Get(), false, HeldBoundary::AllocatorReset);
    std::puts(allocTimeout ? "PASS: allocator reset timeout preserves recording and can be retried" : "FAIL: allocator reset timeout recovery");
    return compute && copy && publication && signal && recovery && suspendTimeout && listTimeout && allocTimeout ? 0 : 1;
}
