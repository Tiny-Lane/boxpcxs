#include "scarlett_command_allocator.h"
#include "scarlett_srv_backing.h"
#include "scarlett_descriptor_bridge.h"
#include "scarlett_command_submission.h"
#include "scarlett_timestamp_readback.h"
#include "scarlett_vertex_binding.h"
#include "memory/scarlett_resource_pool_core.h"
#include "core/gpu_pass_profiler.h"
#include "core/queue_state/queue_value_index.h"
#include "test_common_runner.h"
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

bool TestConfigCachingAndOverrides() {
    wchar_t prevVal[16]{};
    const DWORD prevLen = ::GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_GPU_PASS_PROFILE", prevVal, static_cast<DWORD>(std::size(prevVal)));
    const bool hadPrev = (prevLen > 0u && prevLen < std::size(prevVal));

    // Query once to latch startup env cache (must NOT bypass cache based on exe name).
    const bool initial = pc_compat::gpu_pass_profiler::IsEnabled();
    ::SetEnvironmentVariableW(L"PC_COMPAT_D3D12_GPU_PASS_PROFILE", initial ? L"0" : L"1");
    bool ok = (pc_compat::gpu_pass_profiler::IsEnabled() == initial);

    // Explicit programmatic override must toggle cleanly without touching exe-name checks.
    pc_compat::gpu_pass_profiler::SetEnabledOverride(true);
    ok &= pc_compat::gpu_pass_profiler::IsEnabled();
    pc_compat::gpu_pass_profiler::SetEnabledOverride(false);
    ok &= !pc_compat::gpu_pass_profiler::IsEnabled();
    pc_compat::gpu_pass_profiler::SetEnabledOverride(std::nullopt);
    ok &= (pc_compat::gpu_pass_profiler::IsEnabled() == initial);

    ::SetEnvironmentVariableW(L"PC_COMPAT_D3D12_GPU_PASS_PROFILE", hadPrev ? prevVal : nullptr);
    std::puts(ok ? "PASS: runtime config caching is uniform across processes and honors explicit overrides"
                 : "FAIL: runtime config caching or explicit overrides");
    return ok;
}

bool TestReclaimTokenDetachRace() {
    struct ReclaimRaceState {
        std::atomic<UINT> calls{0u};
    } state;
    bool reclaimTokenOk = true;
    for (UINT iteration = 0u; iteration < 256u && reclaimTokenOk; ++iteration) {
        auto token = std::make_shared<pc_compat::ScarlettAllocatorReclaimToken>();
        token->list = &state;
        token->active = true;
        token->swapAndReleaseFn.store(+[](SRWLOCK* lock, bool* active, void** list,
            void** side, std::uint64_t, std::uint64_t* outCount) noexcept {
            AcquireSRWLockExclusive(lock);
            if (*active && *list) {
                auto* const raceState = static_cast<ReclaimRaceState*>(*list);
                raceState->calls.fetch_add(1u, std::memory_order_relaxed);
                *outCount = 1u;
                *active = false;
                *list = nullptr;
                *side = nullptr;
            }
            ReleaseSRWLockExclusive(lock);
        }, std::memory_order_release);
        std::atomic<bool> start{false};
        std::thread reclaimer([&] {
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            std::uint64_t released = 0u;
            static_cast<void>(token->ReclaimIfActive(released));
        });
        std::thread detacher([&] {
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            token->Detach();
        });
        start.store(true, std::memory_order_release);
        reclaimer.join();
        detacher.join();
        reclaimTokenOk &= !token->active && token->list == nullptr && token->side == nullptr &&
            state.calls.load(std::memory_order_relaxed) <= iteration + 1u;
    }
    std::puts(reclaimTokenOk
        ? "PASS: allocator reclaim token detach races with callback safely"
        : "FAIL: allocator reclaim token detach race");
    return reclaimTokenOk;
}

bool TestQueueValueIndex() {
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
    return indexOk;
}

bool TestNativeTimestampGpuReplay(ID3D12Device* dev, pc_compat::ScarlettCommandSubmission& submission) {
    // A closed native GPU timestamp query recording can execute twice without Reset,
    // and passing allowHostMonotonicFastPath=true must NEVER substitute host ticks
    // for a recorded native ID3D12QueryHeap query.
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (!dev ||
        FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf()))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
            IID_PPV_ARGS(list.GetAddressOf())))) {
        std::puts("FAIL: native timestamp replay setup");
        return false;
    }
    pc_compat::ScarlettTimestampReadback recording;
    alignas(8) UINT64 ticks = 0;
    if (FAILED(recording.Record(list.Get(), reinterpret_cast<UINT_PTR>(&ticks), 0, 0, 1, 0, false)) ||
        FAILED(list->Close())) {
        std::puts("FAIL: native timestamp record");
        return false;
    }
    ID3D12CommandList* lists[]{list.Get()};
    pc_compat::ScarlettTimestampReadback* batches[]{&recording};
    std::vector<IUnknown*> keepAlive;
    const HRESULT firstHr = pc_compat::ScarlettTimestampReadback::SubmitAndPublish(
        submission, lists, batches, keepAlive, /*allowHostMonotonicFastPath=*/false);
    const UINT64 firstTicks = ticks;
    keepAlive.clear();
    const HRESULT secondHr = pc_compat::ScarlettTimestampReadback::SubmitAndPublish(
        submission, lists, batches, keepAlive, /*allowHostMonotonicFastPath=*/true);
    const bool ok = SUCCEEDED(firstHr) && SUCCEEDED(secondHr) &&
        firstTicks != 0 && ticks >= firstTicks && SUCCEEDED(submission.Drain());
    std::puts(ok ? "PASS: closed native GPU timestamp recording replays and republishes GPU query data"
                 : "FAIL: native GPU timestamp replay");
    return ok;
}

bool TestHostMonotonicTimestampReplay(ID3D12Device* dev, pc_compat::ScarlettCommandSubmission& submission) {
    // Separate contract for production WriteTimestampX non-blocking host-monotonic
    // submission-boundary publication (avoids per-submission GPU fence stalls).
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (!dev ||
        FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf()))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
            IID_PPV_ARGS(list.GetAddressOf())))) {
        std::puts("FAIL: host-monotonic timestamp replay setup");
        return false;
    }
    pc_compat::ScarlettTimestampReadback recording;
    alignas(8) UINT64 ticks = 0;
    if (FAILED(recording.Record(list.Get(), reinterpret_cast<UINT_PTR>(&ticks), 0, 0, 1, 0, true)) ||
        FAILED(list->Close())) {
        std::puts("FAIL: host-monotonic timestamp record");
        return false;
    }
    ID3D12CommandList* lists[]{list.Get()};
    pc_compat::ScarlettTimestampReadback* batches[]{&recording};
    std::vector<IUnknown*> keepAlive;
    const HRESULT firstHr = pc_compat::ScarlettTimestampReadback::SubmitAndPublish(
        submission, lists, batches, keepAlive, /*allowHostMonotonicFastPath=*/true);
    const UINT64 firstTicks = ticks;
    keepAlive.clear();
    const HRESULT secondHr = pc_compat::ScarlettTimestampReadback::SubmitAndPublish(
        submission, lists, batches, keepAlive, /*allowHostMonotonicFastPath=*/true);
    const bool ok = SUCCEEDED(firstHr) && SUCCEEDED(secondHr) &&
        firstTicks != 0 && ticks > firstTicks && SUCCEEDED(submission.Drain());
    std::puts(ok ? "PASS: host-monotonic submission-boundary timestamp recording replays"
                 : "FAIL: host-monotonic timestamp replay");
    return ok;
}

bool TestTimestampWriteFaultPropagation(ID3D12Device* dev, pc_compat::ScarlettCommandSubmission& submission) {
    // A title destination may lose write access between recording and publication.
    // Verify BOTH the host-monotonic fast path (post-execute ERROR_WRITE_FAULT preserving
    // execution marker) and the native GPU query path (pre-execute E_POINTER fail-closed).
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (!dev ||
        FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf()))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
            IID_PPV_ARGS(list.GetAddressOf())))) {
        std::puts("FAIL: timestamp write-fault setup");
        return false;
    }
    void* protectedTarget = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!protectedTarget) return false;
    DWORD oldProtection = 0;

    // 1. Host-monotonic fast path: submits native list, then faults cleanly on write.
    pc_compat::ScarlettTimestampReadback recording;
    const bool fastReady = SUCCEEDED(recording.Record(list.Get(),
        reinterpret_cast<UINT_PTR>(protectedTarget), 0, 0, 1, 0, true)) &&
        SUCCEEDED(list->Close()) && VirtualProtect(protectedTarget, 4096, PAGE_READONLY, &oldProtection);
    ID3D12CommandList* lists[]{list.Get()};
    pc_compat::ScarlettTimestampReadback* batches[]{&recording};
    std::vector<IUnknown*> keepAlive;
    UINT64 failedMarker = 0;
    bool failedExecuted = false;
    const HRESULT fastWriteHr = fastReady ? pc_compat::ScarlettTimestampReadback::SubmitAndPublish(
        submission, lists, batches, keepAlive, /*allowHostMonotonicFastPath=*/true,
        false, false, nullptr, &failedMarker, &failedExecuted) : E_FAIL;
    bool ok = fastWriteHr == HRESULT_FROM_WIN32(ERROR_WRITE_FAULT) &&
        failedExecuted && failedMarker != 0 && SUCCEEDED(submission.Drain());

    // 2. Native GPU query path: pre-submission snapshot rejects read-only destination before Execute.
    if (ok) {
        VirtualProtect(protectedTarget, 4096, PAGE_READWRITE, &oldProtection);
        recording.Reset();
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr))) {
            ok = false;
        } else {
            const bool nativeReady = SUCCEEDED(recording.Record(list.Get(),
                reinterpret_cast<UINT_PTR>(protectedTarget), 0, 0, 1, 0, false)) &&
                SUCCEEDED(list->Close()) && VirtualProtect(protectedTarget, 4096, PAGE_READONLY, &oldProtection);
            keepAlive.clear();
            UINT64 nativeMarker = 0;
            bool nativeExecuted = false;
            const HRESULT nativeHr = nativeReady ? pc_compat::ScarlettTimestampReadback::SubmitAndPublish(
                submission, lists, batches, keepAlive, /*allowHostMonotonicFastPath=*/false,
                false, false, nullptr, &nativeMarker, &nativeExecuted) : E_FAIL;
            ok &= (nativeHr == E_POINTER && !nativeExecuted && nativeMarker == 0 && SUCCEEDED(submission.Drain()));
        }
    }
    VirtualFree(protectedTarget, 0, MEM_RELEASE);
    std::puts(ok ? "PASS: timestamp publication failure preserves native execution marker and native query fails closed"
                 : "FAIL: timestamp publication error propagation");
    return ok;
}

bool TestAllocatorFencesAndDescriptorsSuite(ID3D12Device* dev, ID3D12CommandQueue* sharedQueue,
                                            pc_compat::ScarlettCommandSubmission& submission) {
    if (!dev || !sharedQueue) return false;

    // Use actual mapped upload resources, not a synthetic allocator.
    {
        using namespace pc_compat::scarlett_pipeline;
        ComPtr<ID3D12CommandAllocator> iaAllocator;
        ComPtr<ID3D12GraphicsCommandList> iaList;
        if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(iaAllocator.GetAddressOf()))) ||
            FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                iaAllocator.Get(), nullptr, IID_PPV_ARGS(iaList.GetAddressOf())))) return false;
        VertexBufferStagingPool pool;
        const uint32_t vertices[]{11u, 22u, 33u, 44u};
        const D3D12_VERTEX_BUFFER_VIEW title{
            reinterpret_cast<UINT64>(vertices), sizeof(vertices), sizeof(uint32_t)};
        D3D12_VERTEX_BUFFER_VIEW nativeView{};
        bool reused = false;
        if (pool.StageSingleView(iaList.Get(), title, nativeView, reused) != S_OK ||
            reused || pool.activeMappedChunks.size() != 1u) return false;
        const auto* mapped = pool.activeMappedChunks.front().mapped;
        if (std::memcmp(mapped, vertices, sizeof(vertices)) != 0) return false;
        D3D12_INDEX_BUFFER_VIEW first{}, smallerView{}, grown{}, afterReset{};
        if (FAILED(pool.StageQuadListIndices(iaList.Get(), 2u, first)) ||
            FAILED(pool.StageQuadListIndices(iaList.Get(), 1u, smallerView)) ||
            first.BufferLocation != smallerView.BufferLocation || smallerView.SizeInBytes != 24u ||
            FAILED(pool.StageQuadListIndices(iaList.Get(), 300u, grown)) ||
            grown.BufferLocation == first.BufferLocation ||
            pool.activeMappedChunks.size() != 1u) return false;
        const UINT64 base = pool.uploads.front()->GetGPUVirtualAddress();
        const uint32_t expected[]{0u,1u,2u,0u,2u,3u,4u,5u,6u,4u,6u,7u};
        if (std::memcmp(mapped + (first.BufferLocation - base), expected, sizeof(expected)) != 0 ||
            std::memcmp(mapped + (grown.BufferLocation - base), expected, sizeof(expected)) != 0 ||
            std::memcmp(mapped, vertices, sizeof(vertices)) != 0) return false;
        ComPtr<ID3D12Resource> retained = pool.uploads.front();
        pool.Reset();
        if (pool.quadListIndexView.BufferLocation ||
            FAILED(pool.StageQuadListIndices(iaList.Get(), 2u, afterReset)) ||
            pool.uploads.front().Get() == retained.Get() ||
            std::memcmp(mapped + (first.BufferLocation - base), expected, sizeof(expected)) != 0 ||
            SUCCEEDED(pool.StageQuadListIndices(iaList.Get(), 0u, afterReset)) ||
            FAILED(iaList->Close())) return false;
        std::puts("PASS: shared IA upload slices, quad growth, and retained recording isolation");
    }

    ComPtr<ID3D12CommandAllocator> native, wrapper;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(native.GetAddressOf()))) ||
        FAILED(pc_compat::ScarlettCommandAllocator::Wrap(native.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT,
            IID_PPV_ARGS(wrapper.GetAddressOf())))) return false;
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queues[2];
    queues[0] = sharedQueue;
    ComPtr<ID3D12Fence> gates[2], done[2];
    ComPtr<ID3D12GraphicsCommandList> lists[2];
    if (FAILED(dev->CreateCommandQueue(&desc, IID_PPV_ARGS(queues[1].GetAddressOf())))) return false;
    for (unsigned i = 0; i < 2; ++i) {
        if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gates[i].GetAddressOf()))) ||
            FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(done[i].GetAddressOf()))) ||
            FAILED(dev->CreateCommandList(0, desc.Type, native.Get(), nullptr, IID_PPV_ARGS(lists[i].GetAddressOf()))) ||
            FAILED(lists[i]->Close())) return false;
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (FAILED(queues[i]->Wait(gates[i].Get(), 1))) {
            for (auto& gate : gates) gate->Signal(1);
            return false;
        }
        ID3D12CommandList* submitted[]{lists[i].Get()};
        queues[i]->ExecuteCommandLists(1, submitted);
        if (FAILED(queues[i]->Signal(done[i].Get(), 1))) {
            for (auto& gate : gates) gate->Signal(1);
            return false;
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
    // Reuse two native recordings over many frames, crossing the default
    // allocator rebuild threshold. A newer queue finishing cannot retire the
    // other queue's memory; each iteration checks both actual GPU markers.
    bool multiFrameOk = ok;
    for (UINT64 frame = 2; multiFrameOk && frame <= 640; ++frame) {
        auto* activeAllocator = pc_compat::ScarlettCommandAllocator::Unwrap(wrapper.Get());
        if (!activeAllocator) {
            multiFrameOk = false;
            break;
        }
        for (unsigned i = 0; i < 2; ++i) {
            if (FAILED(lists[i]->Reset(activeAllocator, nullptr)) || FAILED(lists[i]->Close())) {
                multiFrameOk = false;
                break;
            }
            ID3D12CommandList* batch[]{lists[i].Get()};
            queues[i]->ExecuteCommandLists(1, batch);
            if (FAILED(queues[i]->Signal(done[i].Get(), frame))) {
                multiFrameOk = false;
                break;
            }
            pc_compat::ScarlettCommandAllocator::TrackSubmissionFence(wrapper.Get(), done[i].Get(), frame);
        }
        if (multiFrameOk) {
            multiFrameOk = SUCCEEDED(wrapper->Reset()) &&
                done[0]->GetCompletedValue() == frame && done[1]->GetCompletedValue() == frame;
        }
    }
    std::puts(multiFrameOk ? "PASS: 639 multi-queue allocator reuse cycles"
                           : "FAIL: multi-frame allocator reuse");
    // Use the production slot allocator, including non-FIFO retirement,
    // exact release validation and coalescing of neighboring free runs.
    using DescriptorPool = pc_compat::ScarlettDescriptorBridge::DynamicTablePool;
    DescriptorPool slots;
    slots.Init(500, 130);
    UINT a = 0, b = 0, c = 0, d = 0, e = 0;
    bool slotsOk = slots.AllocateDynamicSlice(63, a) && a == 500 &&
        slots.AllocateDynamicSlice(65, b) && b == 563 &&
        slots.AllocateDynamicSlice(2, c) && c == 628;
    DescriptorPool::AllocationFailure exhausted{};
    slotsOk &= !slots.AllocateDynamicSlice(1, d, false, false, &exhausted) && slots.freeCount.load() == 0 &&
        exhausted.requested == 1u && exhausted.capacity == 130u && exhausted.freeSlots == 0u &&
        exhausted.largestFreeRun == 0u && exhausted.liveLeases == 3u;
    slots.ReleaseDynamicSlice(a + 1u, 62); // Interior release must not free live slots.
    slots.ReleaseDynamicSlice(a, 128); // Adjacent live allocations are not one lease.
    slotsOk &= slots.freeCount.load() == 0;
    slots.ReleaseDynamicSlice(b, 65);
    slots.ReleaseDynamicSlice(b, 65); // Must not inflate freeCount.
    slotsOk &= slots.freeCount.load() == 65;
    slots.ReleaseDynamicSlice(a, 63);
    slotsOk &= slots.AllocateDynamicSlice(100, d) && d == 500;
    slots.ReleaseDynamicSlice(c, 2);
    slotsOk &= slots.AllocateDynamicSlice(30, e) && e == 600;
    slotsOk &= !slots.AllocateDynamicSlice(1, a);
    struct PressureContext { DescriptorPool* pool; UINT base; bool unlocked; };
    PressureContext pressure{&slots, d, false};
    DescriptorPool::s_pressureDrainCtx.store(&pressure);
    DescriptorPool::s_pressureDrainFn.store(+[](void* ctx, UINT, DescriptorPool::CanSatisfyFn, void*) noexcept {
        auto& p = *static_cast<PressureContext*>(ctx);
        p.unlocked = p.pool->mutex.try_lock();
        if (p.unlocked) {
            p.pool->mutex.unlock();
            p.pool->ReleaseDynamicSlice(p.base, 100);
        }
    });
    slotsOk &= slots.AllocateDynamicSlice(64, a) && a == 500 && pressure.unlocked;
    DescriptorPool::s_pressureDrainFn.store(nullptr);
    DescriptorPool::s_pressureDrainCtx.store(nullptr);
    slots.ReleaseDynamicSlice(a, 64);
    slots.ReleaseDynamicSlice(e, 30);
    slotsOk &= slots.freeCount.load() == 130;
    for (unsigned i = 0; i < 1024 && slotsOk; ++i) {
        slotsOk &= slots.AllocateDynamicSlice(67, a) &&
            slots.AllocateDynamicSlice(63, b) &&
            !slots.AllocateDynamicSlice(1, c);
        slots.ReleaseDynamicSlice(b, 63);
        slots.ReleaseDynamicSlice(a, 67);
        slotsOk &= slots.freeCount.load() == 130;
    }
    std::puts(slotsOk ? "PASS: descriptor exhaustion, coalescing, pressure retry and 1024 reuse cycles"
                      : "FAIL: descriptor pool reuse or accounting");
    // Reproduce an uneven, nearly-full descriptor pool. Best fit must keep
    // the large contiguous interval intact while smaller holes are available.
    DescriptorPool fragmented;
    fragmented.Init(0, 262144);
    std::vector<std::pair<UINT, UINT>> held;
    for (UINT i = 0; i < 1024u && slotsOk; ++i) {
        UINT offset = 0;
        const UINT count = (i % 2u == 0) ? 179u : 65u;
        slotsOk &= fragmented.AllocateDynamicSlice(count, offset);
        held.emplace_back(offset, count);
    }
    UINT filler = 0;
    const UINT fillerCount = fragmented.freeCount.load() - 512u;
    slotsOk &= fragmented.AllocateDynamicSlice(fillerCount, filler);
    // Keep the filler live so the last freed short table does not merge
    // with the remaining wide run.
    for (size_t i = 1; i < held.size(); i += 2)
        fragmented.ReleaseDynamicSlice(held[i].first, held[i].second);
    const UINT beforeLarge = fragmented.LargestFreeRunLocked();
    slotsOk &= beforeLarge == 512u;
    // Capture a real fragmented allocation under the allocator lock. Later retirement
    // must not rewrite the evidence or classify this as capacity exhaustion.
    DescriptorPool::AllocationFailure fragmentFailure{};
    UINT failedBase = 0u;
    slotsOk &= !fragmented.AllocateDynamicSlice(513u, failedBase, false, false, &fragmentFailure) &&
        fragmentFailure.requested == 513u && fragmentFailure.capacity == 262144u &&
        fragmentFailure.freeSlots >= 513u && fragmentFailure.largestFreeRun == 512u &&
        fragmentFailure.liveLeases > 0u && fragmentFailure.freeRuns > 1u;
    for (UINT i = 0; i < 512u && slotsOk; ++i) {
        UINT offset = 0;
        slotsOk &= fragmented.AllocateDynamicSlice(64u, offset);
        held[i * 2 + 1] = {offset, 64u};
    }
    slotsOk &= fragmented.LargestFreeRunLocked() == beforeLarge;
    UINT wide = 0;
    slotsOk &= fragmented.AllocateDynamicSlice(258u, wide);
    fragmented.ReleaseDynamicSlice(wide, 258u);
    // Non-FIFO releases must coalesce to the original single range.
    for (const auto& [offset, count] : held) fragmented.ReleaseDynamicSlice(offset, count);
    fragmented.ReleaseDynamicSlice(filler, fillerCount);
    slotsOk &= fragmented.freeCount.load() == fragmented.capacity &&
        fragmented.LargestFreeRunLocked() == fragmented.capacity;

    // High-end isolation for permanent tail runs and 1-slot raw views must keep
    // low-end wide tables coalescing into one contiguous range with zero nails.
    {
        DescriptorPool isolated;
        isolated.Init(1000u, 262144u);
        UINT tailRun = 0u;
        slotsOk &= isolated.AllocateDynamicSlice(32u, tailRun, /*allowPressureDrain=*/false, /*fromHighEnd=*/true) &&
            tailRun == 1000u + 262144u - 32u;
        std::vector<std::pair<UINT, UINT>> wideLeases;
        std::vector<UINT> singleLeases;
        for (UINT i = 0u; i < 512u && slotsOk; ++i) {
            UINT wBase = 0u;
            UINT sBase = 0u;
            slotsOk &= isolated.AllocateDynamicSlice(185u, wBase, /*allowPressureDrain=*/false, /*fromHighEnd=*/false);
            slotsOk &= isolated.AllocateDynamicSlice(1u, sBase, /*allowPressureDrain=*/false, /*fromHighEnd=*/true);
            wideLeases.emplace_back(wBase, 185u);
            singleLeases.push_back(sBase);
        }
        // Release all wide tables while 1-slot raw views and permanent tail stay live.
        for (const auto& [wBase, wCount] : wideLeases) {
            isolated.ReleaseDynamicSlice(wBase, wCount);
        }
        const UINT expectedContig = 262144u - 32u - 512u;
        slotsOk &= isolated.LargestFreeRunLocked() == expectedContig;
        // allowPressureDrain=false must never invoke the pressure drain callback.
        std::atomic<UINT> drainCalls{0u};
        DescriptorPool::s_pressureDrainCtx.store(&drainCalls);
        DescriptorPool::s_pressureDrainFn.store(+[](void* ctx, UINT, DescriptorPool::CanSatisfyFn, void*) noexcept {
            static_cast<std::atomic<UINT>*>(ctx)->fetch_add(1u, std::memory_order_relaxed);
        });
        UINT tooBig = 0u;
        slotsOk &= !isolated.AllocateDynamicSlice(expectedContig + 1u, tooBig, /*allowPressureDrain=*/false) &&
            drainCalls.load() == 0u;
        slotsOk &= !isolated.AllocateDynamicSlice(expectedContig + 1u, tooBig) &&
            drainCalls.load() == 1u;
        const auto drainStats = isolated.SnapshotTelemetry();
        slotsOk &= drainStats.pressureDrainCalls == 1ull &&
            drainStats.pressureDrainFailed == 1ull && drainStats.pressureDrainSucceeded == 0ull;
        DescriptorPool::s_pressureDrainFn.store(nullptr);
        DescriptorPool::s_pressureDrainCtx.store(nullptr);
        for (UINT sBase : singleLeases) {
            isolated.ReleaseDynamicSlice(sBase, 1u);
        }
        isolated.ReleaseDynamicSlice(tailRun, 32u);
        slotsOk &= isolated.freeCount.load() == isolated.capacity &&
            isolated.LargestFreeRunLocked() == isolated.capacity;
    }
    {
        DescriptorPool isolated;
        isolated.Init(1000u, 32u);
        UINT gap = 0u, divider = 0u, tail = 0u, view = 0u, reusedSrv = 0u;
        slotsOk &= isolated.AllocateDynamicSlice(1u, gap);
        slotsOk &= isolated.AllocateDynamicSlice(7u, divider);
        slotsOk &= isolated.AllocateDynamicSlice(4u, tail, false, true) && tail == 1028u;
        isolated.ReleaseDynamicSlice(gap, 1u);
        // High-end address ordering keeps small leases packed against the top
        // of the pool rather than invading low-end gaps.
        slotsOk &= isolated.AllocateDynamicSlice(1u, view, false, true) && view == 1027u;
        slotsOk &= isolated.AllocateDynamicSlice(5u, reusedSrv, false, true) && reusedSrv == 1022u;
        const auto fragmentedStats = isolated.SnapshotTelemetry();
        slotsOk &= fragmentedStats.capacity == 32u && fragmentedStats.usedSlots == 17u &&
            fragmentedStats.peakUsedSlots == 17u && fragmentedStats.freeSlots == 15u &&
            fragmentedStats.minFreeSlots == 15u && fragmentedStats.freeRunCount == 2u &&
            fragmentedStats.largestFreeRun == 14u && fragmentedStats.liveLeaseCount == 4u &&
            fragmentedStats.peakLiveLeaseCount == 4u && fragmentedStats.totalAllocCount == 5ull &&
            fragmentedStats.totalReleaseCount == 1ull && fragmentedStats.highEndAllocCount == 3ull &&
            fragmentedStats.lowEndAllocCount == 2ull;
        isolated.ReleaseDynamicSlice(divider, 7u);
        const auto coalescedStats = isolated.SnapshotTelemetry();
        slotsOk &= coalescedStats.usedSlots == 10u && coalescedStats.freeSlots == 22u &&
            coalescedStats.freeRunCount == 1u && coalescedStats.largestFreeRun == 22u &&
            coalescedStats.liveLeaseCount == 3u && coalescedStats.peakLiveLeaseCount == 4u &&
            coalescedStats.peakUsedSlots == 17u;
        isolated.ReleaseDynamicSlice(tail, 4u);
        // A fitting tail wins even when there is a larger free run below it.
        UINT tailView = 0u;
        slotsOk &= isolated.AllocateDynamicSlice(1u, tailView, false, true) && tailView == 1031u;
        isolated.ReleaseDynamicSlice(tailView, 1u);
        isolated.ReleaseDynamicSlice(view, 1u);
        isolated.ReleaseDynamicSlice(reusedSrv, 5u);
    }
    {
        DescriptorPool pressured;
        pressured.Init(2000u, 512u);
        UINT largeA = 0u;
        UINT dividerA = 0u;
        UINT shortRun = 0u;
        UINT dividerB = 0u;
        UINT largeB = 0u;
        UINT tail = 0u;
        slotsOk &= pressured.AllocateDynamicSlice(181u, largeA, false, false) &&
            pressured.AllocateDynamicSlice(1u, dividerA, false, false) &&
            pressured.AllocateDynamicSlice(4u, shortRun, false, false) &&
            pressured.AllocateDynamicSlice(1u, dividerB, false, false) &&
            pressured.AllocateDynamicSlice(181u, largeB, false, false) &&
            pressured.AllocateDynamicSlice(144u, tail, false, false);
        pressured.ReleaseDynamicSlice(largeA, 181u);
        pressured.ReleaseDynamicSlice(shortRun, 4u);
        UINT smallLease = 0u;
        UINT restoredLarge = 0u;
        slotsOk &= pressured.AllocateDynamicSlice(4u, smallLease, false, true) &&
            smallLease == shortRun &&
            pressured.AllocateDynamicSlice(181u, restoredLarge, false, false) &&
            restoredLarge == largeA;
        pressured.ReleaseDynamicSlice(smallLease, 4u);
        pressured.ReleaseDynamicSlice(restoredLarge, 181u);
        pressured.ReleaseDynamicSlice(dividerA, 1u);
        pressured.ReleaseDynamicSlice(dividerB, 1u);
        pressured.ReleaseDynamicSlice(largeB, 181u);
        pressured.ReleaseDynamicSlice(tail, 144u);
        slotsOk &= pressured.freeCount.load() == pressured.capacity &&
            pressured.LargestFreeRunLocked() == pressured.capacity;
    }
    {
        // Low-end wide allocations (>128) prefer a run leaving 0 or >=129 remainder
        // inside the same bucket rather than carving a 256-slot run into a 71-slot hole.
        DescriptorPool noOrphan;
        noOrphan.Init(3000u, 1024u);
        UINT run256 = 0u, guardA = 0u, run185 = 0u, guardB = 0u;
        slotsOk &= noOrphan.AllocateDynamicSlice(256u, run256, false, false) &&
            noOrphan.AllocateDynamicSlice(16u, guardA, false, false) &&
            noOrphan.AllocateDynamicSlice(185u, run185, false, false) &&
            noOrphan.AllocateDynamicSlice(16u, guardB, false, false);
        noOrphan.ReleaseDynamicSlice(run256, 256u);
        noOrphan.ReleaseDynamicSlice(run185, 185u);
        UINT picked = 0u;
        slotsOk &= noOrphan.AllocateDynamicSlice(185u, picked, false, false) &&
            picked == run185;
        noOrphan.ReleaseDynamicSlice(picked, 185u);
        noOrphan.ReleaseDynamicSlice(guardA, 16u);
        noOrphan.ReleaseDynamicSlice(guardB, 16u);
        slotsOk &= noOrphan.freeCount.load() == noOrphan.capacity &&
            noOrphan.LargestFreeRunLocked() == noOrphan.capacity;
    }
    {
        // Low-end wide allocations (>128) must prefer a run leaving rem >= count
        // (can still hold another same-width table) over leaving a 169-slot hole.
        DescriptorPool sameWidthPref;
        sameWidthPref.Init(3000u, 2048u);
        UINT run350 = 0u, guardA = 0u, run400 = 0u, guardB = 0u;
        slotsOk &= sameWidthPref.AllocateDynamicSlice(350u, run350, false, false) &&
            sameWidthPref.AllocateDynamicSlice(16u, guardA, false, false) &&
            sameWidthPref.AllocateDynamicSlice(400u, run400, false, false) &&
            sameWidthPref.AllocateDynamicSlice(16u, guardB, false, false);
        sameWidthPref.ReleaseDynamicSlice(run350, 350u);
        sameWidthPref.ReleaseDynamicSlice(run400, 400u);
        UINT picked = 0u;
        slotsOk &= sameWidthPref.AllocateDynamicSlice(181u, picked, false, false) &&
            picked == run400;
        sameWidthPref.ReleaseDynamicSlice(picked, 181u);
        sameWidthPref.ReleaseDynamicSlice(guardA, 16u);
        sameWidthPref.ReleaseDynamicSlice(guardB, 16u);
        slotsOk &= sameWidthPref.freeCount.load() == sameWidthPref.capacity &&
            sameWidthPref.LargestFreeRunLocked() == sameWidthPref.capacity;
    }
    {
        // Regression: once a permanent reservation pins capacity-1, high-end
        // small leases (1..16 slots) must NOT chew into freed 181-slot low-end
        // wide-table holes when a larger bulk free run is available.
        DescriptorPool pinnedTail;
        pinnedTail.Init(3000u, 2048u);
        UINT permanentTail = 0u;
        slotsOk &= pinnedTail.AllocateDynamicSlice(32u, permanentTail, false, true) &&
            permanentTail == 3000u + 2048u - 32u;
        std::vector<UINT> wideBases;
        for (int i = 0; i < 6; ++i) {
            UINT wb = 0u;
            slotsOk &= pinnedTail.AllocateDynamicSlice(181u, wb, false, false);
            wideBases.push_back(wb);
        }
        // Release alternating 181-slot tables to create isolated 181-slot holes.
        pinnedTail.ReleaseDynamicSlice(wideBases[0], 181u);
        pinnedTail.ReleaseDynamicSlice(wideBases[2], 181u);
        pinnedTail.ReleaseDynamicSlice(wideBases[4], 181u);
        // Allocate 64 small high-end leases (1..8 slots); they must carve from
        // the right edge of the bulk run rather than shrinking any 181-slot hole.
        std::vector<std::pair<UINT, UINT>> smallLeases;
        for (UINT i = 0; i < 64u; ++i) {
            const UINT sz = (i & 3u) == 0u ? 1u : ((i & 3u) == 1u ? 4u : 8u);
            UINT sb = 0u;
            slotsOk &= pinnedTail.AllocateDynamicSlice(sz, sb, false, true);
            smallLeases.emplace_back(sb, sz);
        }
        // All 3 freed 181-slot holes must still accept 181-slot allocations!
        UINT reA = 0u, reB = 0u, reC = 0u;
        slotsOk &= pinnedTail.AllocateDynamicSlice(181u, reA, false, false) &&
            pinnedTail.AllocateDynamicSlice(181u, reB, false, false) &&
            pinnedTail.AllocateDynamicSlice(181u, reC, false, false);
        const auto isOneOfFreed = [&](UINT b) {
            return b == wideBases[0] || b == wideBases[2] || b == wideBases[4];
        };
        slotsOk &= isOneOfFreed(reA) && isOneOfFreed(reB) && isOneOfFreed(reC);
        pinnedTail.ReleaseDynamicSlice(reA, 181u);
        pinnedTail.ReleaseDynamicSlice(reB, 181u);
        pinnedTail.ReleaseDynamicSlice(reC, 181u);
        pinnedTail.ReleaseDynamicSlice(wideBases[1], 181u);
        pinnedTail.ReleaseDynamicSlice(wideBases[3], 181u);
        pinnedTail.ReleaseDynamicSlice(wideBases[5], 181u);
        for (const auto& [sb, sz] : smallLeases) {
            pinnedTail.ReleaseDynamicSlice(sb, sz);
        }
        pinnedTail.ReleaseDynamicSlice(permanentTail, 32u);
        slotsOk &= pinnedTail.freeCount.load() == pinnedTail.capacity &&
            pinnedTail.LargestFreeRunLocked() == pinnedTail.capacity;
    }
    // Stress spatial segregation at high utilization (~85% full) with a pinned
    // permanent tail, thousands of churned small high-end leases (1..16), and
    // wide low-end tables (130..185): high-end leases must stay glued near the
    // top of the pool so wide low-end allocations never OOM on fragmentation.
    {
        DescriptorPool stress;
        stress.Init(10000u, 65536u);
        UINT pinned = 0u;
        slotsOk &= stress.AllocateDynamicSlice(64u, pinned, false, true) &&
            pinned == 10000u + 65536u - 64u;
        std::vector<std::pair<UINT, UINT>> smallRing;
        std::vector<std::pair<UINT, UINT>> wideRing;
        smallRing.reserve(3000u);
        wideRing.reserve(200u);
        for (UINT i = 0u; i < 2400u; ++i) {
            const UINT sz = 1u + (i % 16u);
            UINT slotBase = 0u;
            slotsOk &= stress.AllocateDynamicSlice(sz, slotBase, false, true);
            smallRing.emplace_back(slotBase, sz);
        }
        for (UINT i = 0u; i < 160u; ++i) {
            const UINT sz = (i & 1u) ? 185u : 181u;
            UINT slotBase = 0u;
            slotsOk &= stress.AllocateDynamicSlice(sz, slotBase, false, false);
            wideRing.emplace_back(slotBase, sz);
        }
        for (UINT wave = 0u; wave < 24u; ++wave) {
            for (size_t i = wave % 3u; i < smallRing.size(); i += 3u) {
                stress.ReleaseDynamicSlice(smallRing[i].first, smallRing[i].second);
                const UINT newSz = 1u + ((wave * 7u + static_cast<UINT>(i)) % 16u);
                UINT slotBase = 0u;
                slotsOk &= stress.AllocateDynamicSlice(newSz, slotBase, false, true);
                // High-end small leases must remain strictly above low-end wide tables.
                slotsOk &= (slotBase >= 10000u + 32000u);
                smallRing[i] = {slotBase, newSz};
            }
            for (size_t i = wave % 2u; i < wideRing.size(); i += 2u) {
                stress.ReleaseDynamicSlice(wideRing[i].first, wideRing[i].second);
                const UINT newSz = ((wave + static_cast<UINT>(i)) % 3u == 0u) ? 185u : 181u;
                UINT slotBase = 0u;
                slotsOk &= stress.AllocateDynamicSlice(newSz, slotBase, false, false);
                wideRing[i] = {slotBase, newSz};
            }
        }
        for (const auto& [slotBase, sz] : smallRing) stress.ReleaseDynamicSlice(slotBase, sz);
        for (const auto& [slotBase, sz] : wideRing) stress.ReleaseDynamicSlice(slotBase, sz);
        stress.ReleaseDynamicSlice(pinned, 64u);
        slotsOk &= stress.freeCount.load() == stress.capacity &&
            stress.LargestFreeRunLocked() == stress.capacity;
    }
    std::puts(slotsOk ? "PASS: mixed-width descriptor leases preserve wide ranges and coalesce"
                      : "FAIL: mixed-width descriptor best-fit allocator");
    // Exercise TextureContentStore with real native resources:
    // live sharing keeps resources resident while activeBindings > 0, kept LRU
    // promotes unreferenced resources on reload, and ownerB cap pressure never
    // debits ownerA's kept cache.
    using pc_compat::srv_backing::TextureContentStore;
    using pc_compat::srv_backing::TextureContentKey;
    using pc_compat::srv_backing::HostedUmaTexture;
    auto& contentStore = TextureContentStore::Instance();
    int ownerA = 0, ownerB = 0;
    D3D12_HEAP_PROPERTIES textureHeap{};
    textureHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    textureHeap.CreationNodeMask = textureHeap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC textureDesc{};
    textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    textureDesc.Width = textureDesc.Height = 64;
    textureDesc.DepthOrArraySize = textureDesc.MipLevels = 1;
    textureDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    textureDesc.SampleDesc.Count = 1;
    const UINT64 textureBytes = dev->GetResourceAllocationInfo(0, 1, &textureDesc).SizeInBytes;
    std::vector<ComPtr<ID3D12Resource>> dropped;
    UINT64 droppedBytes = 0;
    auto makeKey = [&](void* owner, uint64_t digestLo) noexcept {
        TextureContentKey k{};
        k.owner = owner;
        k.dimension = static_cast<UINT>(textureDesc.Dimension);
        k.width = static_cast<UINT>(textureDesc.Width);
        k.height = textureDesc.Height;
        k.depthOrArray = textureDesc.DepthOrArraySize;
        k.fullMipLevels = textureDesc.MipLevels;
        k.createFormat = static_cast<UINT>(textureDesc.Format);
        k.scarlettFormat = static_cast<UINT>(textureDesc.Format);
        k.digestLo = digestLo;
        k.digestHi = digestLo ^ 0xA5A5A5A55A5A5A5Aull;
        return k;
    };
    auto createAndPark = [&](void* owner, uint64_t digestLo, UINT64 keptCap, ComPtr<ID3D12Resource>& outRaw) {
        ComPtr<ID3D12Resource> res;
        if (FAILED(dev->CreateCommittedResource(&textureHeap, D3D12_HEAP_FLAG_NONE, &textureDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(res.GetAddressOf())))) return false;
        outRaw = res;
        const TextureContentKey ck = makeKey(owner, digestLo);
        auto hosted = contentStore.RegisterNewHosted(
            owner, dev, res, textureBytes, 0u, 1u, &ck, 10ull, dropped, droppedBytes);
        if (!hosted) return false;
        bool unref = false, enteredKept = false;
        contentStore.ReleaseBinding(hosted, 10ull, keptCap, true, dropped, droppedBytes, unref, enteredKept);
        return unref && enteredKept;
    };
    ComPtr<ID3D12Resource> rawA, rawB, rawC;
    bool texturePoolOk = createAndPark(&ownerA, 0x1001ull, textureBytes, rawA);
    texturePoolOk &= createAndPark(&ownerB, 0x2001ull, textureBytes, rawB);
    texturePoolOk &= createAndPark(&ownerB, 0x2002ull, textureBytes, rawC);
    // ownerB's second kept texture must evict ONLY ownerB's older kept texture (rawB), leaving ownerA intact.
    texturePoolOk &= droppedBytes == textureBytes && dropped.size() == 1u && dropped[0].Get() == rawB.Get();
    std::shared_ptr<HostedUmaTexture> promotedA, promotedC;
    bool wasKeptA = false, wasKeptC = false;
    texturePoolOk &= contentStore.AcquireByContentKey(makeKey(&ownerA, 0x1001ull), 11ull, promotedA, wasKeptA) &&
        wasKeptA && promotedA && promotedA->resource.Get() == rawA.Get();
    texturePoolOk &= contentStore.AcquireByContentKey(makeKey(&ownerB, 0x2002ull), 11ull, promotedC, wasKeptC) &&
        wasKeptC && promotedC && promotedC->resource.Get() == rawC.Get();
    promotedA.reset();
    promotedC.reset();
    contentStore.RemoveOwner(&ownerA);
    contentStore.RemoveOwner(&ownerB);
    dropped.clear();
    std::puts(texturePoolOk ? "PASS: TextureContentStore promotes kept textures and isolates owner pressure"
                            : "FAIL: TextureContentStore kept cache ownership or budget");
    // Real GPU retirement: a callback failure must not publish its fence.
    ComPtr<ID3D12CommandAllocator> publicationAllocator;
    ComPtr<ID3D12GraphicsCommandList> publicationList;
    ComPtr<ID3D12Fence> publicationFence;
    if (FAILED(dev->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(publicationAllocator.GetAddressOf()))) ||
        FAILED(dev->CreateCommandList(0, desc.Type, publicationAllocator.Get(), nullptr,
            IID_PPV_ARGS(publicationList.GetAddressOf()))) ||
        FAILED(publicationList->Close()) ||
        FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(publicationFence.GetAddressOf()))))
        return false;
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
        FAILED(queues[0]->Wait(retirementGate.Get(), 1))) return false;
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
    // Verify DrainAllForDescriptorPoolPressure releases keepAlive objects strictly
    // outside LiveRegistry::mutex: a keepAlive destructor that tears down another
    // ScarlettCommandSubmission (UnregisterLiveInstance) must not AB-BA deadlock.
    bool pressureDrainOk = false;
    {
        struct QueueReleaser final : IUnknown {
            std::atomic<ULONG> refs{1};
            std::unique_ptr<pc_compat::ScarlettCommandSubmission> nested;
            std::atomic<bool>* destroyed = nullptr;
            std::shared_ptr<DescriptorPool> pool;
            UINT baseSlot = 0u;
            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
                if (!out) return E_POINTER;
                *out = nullptr;
                if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
                *out = static_cast<IUnknown*>(this);
                AddRef();
                return S_OK;
            }
            ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
            ULONG STDMETHODCALLTYPE Release() override {
                const ULONG rem = --refs;
                if (rem == 0u) {
                    nested.reset();
                    if (destroyed) destroyed->store(true, std::memory_order_release);
                    if (pool) pool->ReleaseDynamicSlice(baseSlot, 4u);
                    delete this;
                }
                return rem;
            }
        };
        std::atomic<bool> destroyed{false};
        auto nestedSub = std::make_unique<pc_compat::ScarlettCommandSubmission>(queues[0].Get());
        auto* releaser = new QueueReleaser();
        releaser->nested = std::move(nestedSub);
        releaser->destroyed = &destroyed;
        IUnknown* ka[]{releaser};
        UINT64 drainVal = 0ull;
        const HRESULT execHr = submission.Execute(1u, submitted, &drainVal, ka);
        releaser->Release();
        if (SUCCEEDED(execHr)) {
            pc_compat::ScarlettCommandSubmission::DrainAllForDescriptorPoolPressure(2000u);
            pressureDrainOk = destroyed.load(std::memory_order_acquire);
        }

        const auto pressurePool = std::make_shared<DescriptorPool>();
        pressurePool->Init(0u, 12u);
        ComPtr<ID3D12Fence> stageGate, firstBatchDone;
        if (FAILED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(stageGate.GetAddressOf()))) ||
            FAILED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(firstBatchDone.GetAddressOf())))) {
            return false;
        }
        // The first batch completes before the drain. The predicate opens each
        // subsequent fence only after the previous run has actually been reclaimed.
        bool staged = true;
        for (UINT i = 0u; i < 3u && staged; ++i) {
            ComPtr<ID3D12GraphicsCommandList> list;
            staged = SUCCEEDED(dev->CreateCommandList(0u, desc.Type,
                pc_compat::ScarlettCommandAllocator::Unwrap(wrapper.Get()), nullptr,
                IID_PPV_ARGS(list.GetAddressOf()))) && SUCCEEDED(list->Close());
            if (!staged) break;
            auto* lease = new QueueReleaser();
            staged = pressurePool->AllocateDynamicSlice(4u, lease->baseSlot, false);
            if (staged) {
                lease->pool = pressurePool;
                ID3D12CommandList* batch[]{list.Get()};
                IUnknown* keepAlive[]{lease};
                staged = (i == 0u || SUCCEEDED(queues[0]->Wait(stageGate.Get(), i))) &&
                    SUCCEEDED(submission.Execute(1u, batch, nullptr, keepAlive));
                if (staged && i == 0u) {
                    staged = SUCCEEDED(queues[0]->Signal(firstBatchDone.Get(), 1ull));
                }
            }
            lease->Release();
        }
        const UINT64 firstWait = GetTickCount64();
        while (staged && firstBatchDone->GetCompletedValue() == 0ull &&
               GetTickCount64() - firstWait < 2000ull) {
            Sleep(1u);
        }
        staged &= firstBatchDone->GetCompletedValue() == 1ull;
        struct PressureRequest {
            DescriptorPool& pool;
            ID3D12Fence* gate;
            bool satisfied = false;
        } request{*pressurePool, stageGate.Get()};
        if (staged) {
            pc_compat::ScarlettCommandSubmission::DrainAllForDescriptorPoolPressure(
                2000ull, +[](void* ctx) noexcept {
                    auto& req = *static_cast<PressureRequest*>(ctx);
                    const auto stats = req.pool.SnapshotTelemetry();
                    const UINT64 retired = stats.totalReleaseCount;
                    if (retired > req.gate->GetCompletedValue() && retired < 3ull) {
                        (void)req.gate->Signal(retired);
                    }
                    req.satisfied = stats.largestFreeRun == 12u;
                    return req.satisfied;
                }, &request);
        }
        UINT recoveredBase = 0u;
        const bool recovered = staged && request.satisfied &&
            pressurePool->SnapshotTelemetry().freeRunCount == 1u &&
            pressurePool->AllocateDynamicSlice(12u, recoveredBase, false);
        pressureDrainOk &= recovered && recoveredBase == 0u;
        if (recovered) pressurePool->ReleaseDynamicSlice(recoveredBase, 12u);
        // Open all gates even on a failed assertion before the keepAlive pool dies.
        (void)stageGate->Signal(2ull);
        pressureDrainOk &= SUCCEEDED(submission.Drain());
    }
    std::puts(pressureDrainOk ? "PASS: descriptor pressure drain retires outside registry lock and continues to contiguous fit"
                              : "FAIL: descriptor pressure drain retirement");
    return ok && multiFrameOk && slotsOk && texturePoolOk && publicationOk && retirementOk && pressureDrainOk;
}

bool TestResourcePoolCoreSuite(ID3D12Device* dev, pc_compat::ScarlettCommandSubmission& submission) {
    if (!dev) return false;
    // Unified resource pool core: lease token fence/keepAlive retirement,
    // CommandRecorderPool reuse & unclosed-list discard, PooledBufferRecycler
    // best-fit reuse / LRU eviction / trim, and VertexBufferStagingPool trim.
    bool resourcePoolCoreOk = true;
    {
        using namespace pc_compat::pool_core;

        // 1. ResourcePoolLeaseToken enforces both sole ownership and explicit GPU fence completion.
        ComPtr<ResourcePoolLeaseToken> lease;
        lease.Attach(new ResourcePoolLeaseToken());
        ComPtr<ID3D12Fence> leaseFence;
        if (FAILED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(leaseFence.GetAddressOf())))) {
            resourcePoolCoreOk = false;
        } else {
            resourcePoolCoreOk &= lease->IsIdle();
            {
                ComPtr<IUnknown> heldRef = lease;
                resourcePoolCoreOk &= !lease->IsIdle();
            }
            resourcePoolCoreOk &= lease->IsIdle();
            lease->AttachFence(leaseFence.Get(), 1ull);
            resourcePoolCoreOk &= !lease->IsIdle();
            resourcePoolCoreOk &= SUCCEEDED(leaseFence->Signal(1ull));
            resourcePoolCoreOk &= lease->IsIdle();
            lease->ClearFence();
        }

        // 2. CommandRecorderPool reuses retired recorders, isolates in-flight leases,
        //    discards unclosed error-path lists, and trims idle slots safely.
        CommandRecorderPool recorderPool(4u);
        ComPtr<ID3D12CommandAllocator> recAllocA, recAllocB, recAllocC;
        ComPtr<ID3D12GraphicsCommandList> recListA, recListB, recListC;
        ComPtr<ResourcePoolLeaseToken> recLeaseA, recLeaseB, recLeaseC;
        bool reusedA = true, reusedB = true, reusedC = false;
        resourcePoolCoreOk &= SUCCEEDED(recorderPool.Acquire(
            dev, D3D12_COMMAND_LIST_TYPE_DIRECT, recAllocA, recListA, recLeaseA, &reusedA));
        resourcePoolCoreOk &= !reusedA && recAllocA && recListA && recLeaseA;
        resourcePoolCoreOk &= SUCCEEDED(recListA->Close());
        recLeaseA->MarkClosed(true);

        // Submit recListA through real ScarlettCommandSubmission with recLeaseA in keepAlive.
        {
            ID3D12CommandList* subLists[]{recListA.Get()};
            IUnknown* subKeepAlive[]{recAllocA.Get(), recLeaseA.Get()};
            UINT64 fenceVal = 0ull;
            resourcePoolCoreOk &= SUCCEEDED(submission.Execute(1u, subLists, &fenceVal, subKeepAlive));
        }
        // While recLeaseA is still held locally, a second Acquire MUST allocate a distinct recorder.
        resourcePoolCoreOk &= SUCCEEDED(recorderPool.Acquire(
            dev, D3D12_COMMAND_LIST_TYPE_DIRECT, recAllocB, recListB, recLeaseB, &reusedB));
        resourcePoolCoreOk &= !reusedB && recAllocB.Get() != recAllocA.Get() && recListB.Get() != recListA.Get();
        // Leave recListB intentionally UNCLOSED (MarkClosed remains false) and drop it -> must be discarded!
        recAllocB.Reset();
        recListB.Reset();
        recLeaseB.Reset();

        // Drop local refs on A and drain GPU fence so keepAlive releases recLeaseA.
        ID3D12CommandAllocator* const savedAllocA = recAllocA.Get();
        ID3D12GraphicsCommandList* const savedListA = recListA.Get();
        recAllocA.Reset();
        recListA.Reset();
        recLeaseA.Reset();
        resourcePoolCoreOk &= SUCCEEDED(submission.Drain());

        // Next Acquire must discard unclosed B and reuse retired A cleanly!
        resourcePoolCoreOk &= SUCCEEDED(recorderPool.Acquire(
            dev, D3D12_COMMAND_LIST_TYPE_DIRECT, recAllocC, recListC, recLeaseC, &reusedC));
        resourcePoolCoreOk &= reusedC && recAllocC.Get() == savedAllocA && recListC.Get() == savedListA;
        resourcePoolCoreOk &= SUCCEEDED(recListC->Close());
        recLeaseC->MarkClosed(true);
        // TrimIdle(0) while C is checked out must NOT drop C, then after drop must trim to 0.
        resourcePoolCoreOk &= recorderPool.TrimIdle(0u) == 0u;
        recAllocC.Reset();
        recListC.Reset();
        recLeaseC.Reset();
        resourcePoolCoreOk &= recorderPool.TrimIdle(0u) == 1u && recorderPool.Metrics().liveEntries == 0u;

        // 3. PooledBufferRecycler: best-fit reuse, fence gating, LRU budget cap, and TrimToBytes.
        PooledBufferRecycler::Config cfg{};
        cfg.heapType = D3D12_HEAP_TYPE_UPLOAD;
        cfg.initialState = D3D12_RESOURCE_STATE_GENERIC_READ;
        cfg.persistentMap = true;
        cfg.policy.maxEntries = 4u;
        cfg.policy.maxTotalBytes = 256ull * 1024ull;
        cfg.policy.maxEntryBytes = 128ull * 1024ull;
        cfg.policy.bucketAlignBytes = 64ull * 1024ull;
        cfg.policy.maxReuseMultiplier = 2u;
        cfg.policy.budgetKind = PoolBudgetKind::Staging;
        PooledBufferRecycler recycler(cfg);

        PooledBufferRecycler::AcquiredBuffer buf1{}, buf2{}, buf3{}, buf4{};
        resourcePoolCoreOk &= SUCCEEDED(recycler.Acquire(dev, 4096ull, buf1));
        resourcePoolCoreOk &= buf1.resource && buf1.mapped && buf1.pooled && !buf1.reused &&
                              buf1.capacityBytes == 64ull * 1024ull;
        ID3D12Resource* const firstPtr = buf1.resource.Get();
        // Attach unsignaled fence and release local handles -> must NOT reuse until fence signals!
        ComPtr<ID3D12Fence> bufFence;
        resourcePoolCoreOk &= SUCCEEDED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(bufFence.GetAddressOf())));
        buf1.lease->AttachFence(bufFence.Get(), 1ull);
        buf1 = {};
        resourcePoolCoreOk &= SUCCEEDED(recycler.Acquire(dev, 4096ull, buf2));
        resourcePoolCoreOk &= !buf2.reused && buf2.resource.Get() != firstPtr;
        // Signal fence -> buf1 becomes reusable!
        resourcePoolCoreOk &= SUCCEEDED(bufFence->Signal(1ull));
        resourcePoolCoreOk &= SUCCEEDED(recycler.Acquire(dev, 16384ull, buf3));
        resourcePoolCoreOk &= buf3.reused && buf3.resource.Get() == firstPtr;
        // TrimToBytes(0) while buf2 & buf3 are active frees 0; after release frees all 128 KiB.
        resourcePoolCoreOk &= recycler.TrimToBytes(0ull) == 0ull;
        buf2 = {};
        buf3 = {};
        const UINT64 trimmedBytes = recycler.TrimToBytes(0ull);
        resourcePoolCoreOk &= trimmedBytes == 128ull * 1024ull &&
                              recycler.Metrics().liveEntries == 0ull &&
                              recycler.Metrics().liveBytes == 0ull;
        // Oversized one-shot allocation (> maxEntryBytes) succeeds without polluting the pool.
        resourcePoolCoreOk &= SUCCEEDED(recycler.Acquire(dev, 256ull * 1024ull, buf4));
        resourcePoolCoreOk &= buf4.resource && buf4.mapped && !buf4.pooled &&
                              recycler.Metrics().liveEntries == 0ull;
        buf4 = {};

        // 4. VertexBufferStagingPool::TrimRecycledChunks releases idle recycled upload chunks.
        {
            using namespace pc_compat::scarlett_pipeline;
            ComPtr<ID3D12CommandAllocator> vAlloc;
            ComPtr<ID3D12GraphicsCommandList> vList;
            if (SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(vAlloc.GetAddressOf()))) &&
                SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, vAlloc.Get(), nullptr, IID_PPV_ARGS(vList.GetAddressOf())))) {
                VertexBufferStagingPool vPool;
                D3D12_INDEX_BUFFER_VIEW ib{};
                resourcePoolCoreOk &= SUCCEEDED(vPool.StageQuadListIndices(vList.Get(), 4u, ib));
                vPool.Reset(true);
                resourcePoolCoreOk &= vPool.recycledChunks.size() == 1u;
                resourcePoolCoreOk &= vPool.TrimRecycledChunks(0u) >= 256ull * 1024ull &&
                                      vPool.recycledChunks.empty();
                static_cast<void>(vList->Close());
            } else {
                resourcePoolCoreOk = false;
            }
        }
    }
    std::puts(resourcePoolCoreOk
                  ? "PASS: unified resource pool core (lease fence gating, recorder reuse, buffer recycler trim, vertex trim)"
                  : "FAIL: unified resource pool core");
    return resourcePoolCoreOk;
}

} // namespace

int main(int argc, char** argv) {
    namespace tr = pc_compat::test_runner;

    HMODULE d3d = nullptr;
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> sharedQueue;
    std::unique_ptr<pc_compat::ScarlettCommandSubmission> submission;

    auto wrap = [](bool ok, const char* failReason) -> tr::CaseResult {
        return ok ? tr::CaseResult::Pass() : tr::CaseResult::Fail(failReason);
    };

    const std::vector<tr::CaseSpec> cases = {
        {"config_caching_overrides", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Uniform runtime config caching and explicit programmatic overrides (T03)",
         [&](const tr::CaseContext&) {
             return wrap(TestConfigCachingAndOverrides(), "config caching or overrides failed");
         }},
        {"reclaim_token_race", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Concurrent reclaim token detach race safety",
         [&](const tr::CaseContext&) {
             return wrap(TestReclaimTokenDetachRace(), "reclaim token detach race failed");
         }},
        {"queue_value_index", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "Per-queue monotonic value index lookup and ordering",
         [&](const tr::CaseContext&) {
             return wrap(TestQueueValueIndex(), "queue value index failed");
         }},
        {"allocator_fences_and_descriptors", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Scarlett command allocator fences, reset pacing, and descriptor bridge",
         [&](const tr::CaseContext&) {
             return wrap(TestAllocatorFencesAndDescriptorsSuite(dev.Get(), sharedQueue.Get(), *submission),
                         "allocator fences and descriptors suite failed");
         }},
        {"native_timestamp_gpu_replay", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Native GPU timestamp readback replay parity",
         [&](const tr::CaseContext&) {
             return wrap(TestNativeTimestampGpuReplay(dev.Get(), *submission),
                         "native timestamp GPU replay failed");
         }},
        {"host_monotonic_timestamp_replay", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Host monotonic fallback timestamp replay parity",
         [&](const tr::CaseContext&) {
             return wrap(TestHostMonotonicTimestampReplay(dev.Get(), *submission),
                         "host monotonic timestamp replay failed");
         }},
        {"timestamp_write_fault", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Timestamp readback write fault propagation",
         [&](const tr::CaseContext&) {
             return wrap(TestTimestampWriteFaultPropagation(dev.Get(), *submission),
                         "timestamp write fault propagation failed");
         }},
        {"resource_pool_core", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Unified resource pool core lease gating, recycler trim, and vertex staging trim",
         [&](const tr::CaseContext&) {
             return wrap(TestResourcePoolCoreSuite(dev.Get(), *submission),
                         "resource pool core suite failed");
         }},
    };

    tr::RunnerConfig cfg{};
    cfg.suiteName = "d3d12_xs_allocator_fences_test";
    cfg.beforeRun = [&](const tr::RunOptions&, uint32_t selectedDepsMask, const std::vector<size_t>&) -> tr::CaseResult {
        if ((selectedDepsMask & tr::kDepGpu) == 0u) {
            return tr::CaseResult::Pass();
        }
        d3d = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto create = d3d ? std::bit_cast<decltype(&D3D12CreateDevice)>(
            GetProcAddress(d3d, "D3D12CreateDevice")) : nullptr;
        if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(dev.GetAddressOf()))) || !dev) {
            dev.Reset();
            if (d3d) {
                FreeLibrary(d3d);
                d3d = nullptr;
            }
            return tr::CaseResult::Blocked("D3D12CreateDevice failed for GPU fixture");
        }
        D3D12_COMMAND_QUEUE_DESC qDesc{};
        qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(dev->CreateCommandQueue(&qDesc, IID_PPV_ARGS(sharedQueue.GetAddressOf()))) || !sharedQueue) {
            sharedQueue.Reset();
            dev.Reset();
            if (d3d) {
                FreeLibrary(d3d);
                d3d = nullptr;
            }
            return tr::CaseResult::Blocked("CreateCommandQueue failed for GPU fixture");
        }
        submission = std::make_unique<pc_compat::ScarlettCommandSubmission>(sharedQueue.Get());
        return tr::CaseResult::Pass();
    };
    cfg.afterRun = [&](const tr::RunOptions&) -> tr::CaseResult {
        submission.reset();
        sharedQueue.Reset();
        dev.Reset();
        if (d3d) {
            FreeLibrary(d3d);
            d3d = nullptr;
        }
        return tr::CaseResult::Pass();
    };

    return tr::RunSuite(cfg, cases, argc, argv);
}
