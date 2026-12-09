#include "scarlett_command_allocator.h"
#include "scarlett_srv_backing.h"
#include "scarlett_descriptor_bridge.h"
#include "scarlett_command_submission.h"
#include "scarlett_timestamp_readback.h"
#include "scarlett_vertex_binding.h"
#include "scarlett_vram_budget.h"
#include "memory/scarlett_resource_pool_core.h"
#include "core/gpu_pass_profiler.h"
#include "core/queue_state/queue_value_index.h"
#include "test_common_runner.h"
#include "tests/fixtures/device_fixture.h"
#include "tests/fixtures/environment_process_fixture.h"
#include "tests/fixtures/guard_clock_fixture.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <semaphore>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t kGpuPassProfileEnv[] = L"PC_COMPAT_D3D12_GPU_PASS_PROFILE";
constexpr std::string_view kGpuPassProfileProbe = "--gpu-pass-profile-config-probe=";

int RunGpuPassProfileConfigProbe(std::string_view mode) {
    const bool enabled = mode == "on";
    if (!enabled && mode != "off" && mode != "unset") return 2;

    wchar_t value[4]{};
    ::SetLastError(ERROR_SUCCESS);
    const DWORD length = ::GetEnvironmentVariableW(kGpuPassProfileEnv, value, ARRAYSIZE(value));
    const bool expectedStartupEnvironment = mode == "unset"
        ? length == 0u && ::GetLastError() == ERROR_ENVVAR_NOT_FOUND
        : length == 1u && value[0] == (enabled ? L'1' : L'0');
    if (!expectedStartupEnvironment) return 3;

    using pc_compat::gpu_pass_profiler::IsEnabled;
    if (IsEnabled() != enabled) return 4;
    if (!::SetEnvironmentVariableW(kGpuPassProfileEnv, enabled ? L"0" : L"1")) return 5;
    return IsEnabled() == enabled ? 0 : 6;
}

bool TestGpuPassProfileStartupConfig() {
    using pc_compat::test_fixtures::RunSelfWithEnvironment;
    // A fresh process tests each initial value without modifying the parent.
    struct Mode {
        const char* label;
        const wchar_t* environmentValue;
    };
    for (const auto mode : {Mode{"unset", nullptr}, Mode{"off", L"0"}, Mode{"on", L"1"}}) {
        const auto probe = pc_compat::test_runner::Utf8ToWide(kGpuPassProfileProbe) +
            pc_compat::test_runner::Utf8ToWide(mode.label);
        if (!RunSelfWithEnvironment(kGpuPassProfileEnv, mode.environmentValue, probe, 15000u)) return false;
    }
    std::puts("PASS: GPU pass profile startup unset/0/1 and first-read caching");
    return true;
}

bool TestDxgiPollEpoch() {
    using pc_compat::ScarlettVramBudget;
    constexpr UINT64 kMiB = ScarlettVramBudget::kMiB;
    constexpr UINT64 kGiB = ScarlettVramBudget::kGiB;
    constexpr UINT64 kBudget = 8ull * kGiB;
    constexpr UINT64 kLimit = (kBudget / 10ull) * 8ull;
    constexpr auto kGateTimeout = std::chrono::seconds(2);

    const auto run = [&](bool reinitialize) {
        struct Provider {
            std::atomic<UINT> calls{0u};
            std::binary_semaphore started{0};
            std::binary_semaphore finish{0};
        } provider;
        ScarlettVramBudget::AdapterMemoryConfig config{};
        config.memoryProvider = {
            +[](void* opaque, bool isUma, ScarlettVramBudget::DxgiVideoMemorySample& sample) noexcept {
                auto& provider = *static_cast<Provider*>(opaque);
                const UINT call = provider.calls.fetch_add(1u, std::memory_order_relaxed) + 1u;
                sample.localValid = true;
                sample.localBudgetBytes = kBudget;
                sample.localUsageBytes = isUma ? 7ull * kGiB : 5ull * kGiB;
                if (call == 2u) {
                    sample.localUsageBytes = kLimit - 64ull * kMiB;
                    provider.started.release();
                    provider.finish.acquire();
                }
                return true;
            },
            &provider};
        ScarlettVramBudget budget;
        budget.Initialize(config);
        const UINT64 initialLooks = pc_compat::ScarlettVramBudgetTestAccess::SnapshotEventCounters(budget, false).looks;
        if (!reinitialize && !budget.MayPlaceInL1(32ull * kMiB)) return false;
        budget.BeginFrame(1ull);
        bool firstPublished = false;
        bool nextTooLarge = true;
        bool nextFits = false;
        std::jthread first([&] {
            firstPublished = budget.RefreshMemoryInfo(false);
            if (!reinitialize && firstPublished) {
                // From 64 MiB of actual room, 48 MiB was booked during the
                // query. The 32 MiB from before the query should be retired.
                nextTooLarge = budget.MayPlaceInL1(32ull * kMiB);
                nextFits = budget.MayPlaceInL1(16ull * kMiB);
            }
        });
        if (!provider.started.try_acquire_for(kGateTimeout)) {
            provider.finish.release();
            return false;
        }
        std::binary_semaphore otherDone{0};
        bool duplicatePublished = false;
        bool forcedDuplicatePublished = false;
        bool grantedWhilePending = false;
        std::jthread other([&] {
            if (reinitialize) {
                // Same queryFn and ctx, but a new adapter configuration.
                config.isUma = true;
                budget.Initialize(config);
            } else {
                duplicatePublished = budget.RefreshMemoryInfo(false);
                forcedDuplicatePublished = budget.RefreshMemoryInfo(true);
                grantedWhilePending = budget.MayPlaceInL1(48ull * kMiB);
            }
            otherDone.release();
        });
        const bool otherCompletedWhilePending = otherDone.try_acquire_for(kGateTimeout);
        provider.finish.release();
        first.join();
        other.join();

        const auto calls = provider.calls.load(std::memory_order_relaxed);
        const auto newLooks = pc_compat::ScarlettVramBudgetTestAccess::SnapshotEventCounters(budget, false).looks - initialLooks;
        if (!otherCompletedWhilePending || newLooks != 1ull) return false;
        if (reinitialize) {
            return calls == 3u && !firstPublished && budget.QueryCardFigures(false).usedBytes == 7ull * kGiB;
        }
        return calls == 2u && firstPublished && !duplicatePublished && !forcedDuplicatePublished &&
            grantedWhilePending && !nextTooLarge && nextFits;
    };

    const bool coalesced = run(false);
    const bool replaced = run(true);
    std::puts(coalesced
        ? "[H06] one ordinary DXGI sample; 48 MiB granted in flight retained, stale 32 MiB retired"
        : "[H06] duplicate poll or incorrect placement reservations");
    std::puts(replaced
        ? "[H06] old sample from reused provider context discarded after Initialize"
        : "[H06] old sample could publish after reinitialization");
    return coalesced && replaced;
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

bool TestEnabledGpuPassProfileSampling(ID3D12Device* dev, ID3D12CommandQueue* queue,
                                       pc_compat::ScarlettCommandSubmission& submission) {
    namespace profile = pc_compat::gpu_pass_profiler;
    if (!profile::IsEnabled()) return true;

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (!dev || !queue ||
        FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.GetAddressOf()))) ||
        FAILED(dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
            IID_PPV_ARGS(list.GetAddressOf())))) return false;

    // The native replay case is the only user of this profiler in the test process.
    constexpr auto kind = profile::PassKind::Other;
    constexpr auto category = static_cast<size_t>(kind);
    auto& samples = profile::Aggregator::Instance();
    const auto listsBefore = samples.totalLists;
    const auto scopesBefore = samples.totalScopes;
    const auto callsBefore = samples.catCalls[category];
    for (unsigned i = 0u; i < 2u; ++i) {
        if (i != 0u && (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr)))) return false;
        auto lease = profile::AcquireRecordingLease(dev, list.Get());
        if (!lease) return false;
        profile::NoteScope(lease.Get(), list.Get(), kind);
        profile::NoteScope(lease.Get(), list.Get(), kind);
        profile::ResolveLease(lease.Get(), list.Get());
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* lists[]{list.Get()};
        // Keep the profile lease local until Wait completes so its sample is published on this thread.
        IUnknown* keepAlive[]{allocator.Get(), list.Get()};
        UINT64 marker = 0u;
        if (FAILED(submission.Execute(1u, lists, &marker, keepAlive)) || marker == 0u) return false;
        auto fence = submission.ReferenceCompletionFence();
        profile::NoteQueueTimestampFrequency(lease.Get(), queue);
        profile::StampLeaseFence(lease.Get(), fence.Get(), marker);
        if (FAILED(submission.Wait(marker))) return false;
        lease.Reset();
        if (FAILED(submission.Drain())) return false;
    }
    const bool ok = samples.freqHz != 0u && samples.totalLists == listsBefore + 2u &&
        samples.totalScopes == scopesBefore + 2u && samples.catCalls[category] == callsBefore + 4u;
    std::puts(ok ? "PASS: enabled GPU pass profiler collected two retired native timestamp recordings"
                 : "FAIL: enabled GPU pass profiler did not collect both native timestamp recordings");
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

// Decomposed from TestAllocatorFencesAndDescriptorsSuite: shared IA upload slices,
// quad-list index growth, and retained recording isolation across pool resets.
bool TestIaVertexStagingPool(ID3D12Device* dev) {
    if (!dev) return false;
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
    return true;
}

// Decomposed from TestAllocatorFencesAndDescriptorsSuite: physical allocator multi-queue
// fence waiting on Reset (including older queue) and 639 multi-queue reuse cycles.
bool TestAllocatorMultiQueueFencesAndReuse(ID3D12Device* dev, ID3D12CommandQueue* sharedQueue) {
    if (!dev || !sharedQueue) return false;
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

    // Reuse two native recordings over many frames, crossing the default allocator rebuild threshold.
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
    return ok && multiFrameOk;
}

// Decomposed from TestAllocatorFencesAndDescriptorsSuite (D01): descriptor slot allocator
// exhaustion diagnostics, exact release validation, coalescing, pressure retry, and 1024 reuse cycles.
bool TestDescriptorPoolExhaustionCoalescingAndPressure() {
    using DescriptorPool = pc_compat::ScarlettDescriptorBridge::DynamicTablePool;
    DescriptorPool slots;
    slots.Init(500, 130);
    UINT a = 0, b = 0, c = 0, d = 0, e = 0;
    bool slotsOk = slots.AllocateDynamicSlice(63, a) && a == 500 &&
        slots.AllocateDynamicSlice(65, b) && b == 563 &&
        slots.AllocateDynamicSlice(2, c) && c == 628;
    DescriptorPool::AllocationFailure exhausted{};
    slotsOk &= !slots.AllocateDynamicSlice(1, d, false, &exhausted) && slots.freeCount.load() == 0 &&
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
    auto clearPressureHook = pc_compat::test_fixtures::MakeScopeExit([]() noexcept {
        DescriptorPool::s_pressureDrainFn.store(nullptr);
        DescriptorPool::s_pressureDrainCtx.store(nullptr);
    });
    DescriptorPool::s_pressureDrainCtx.store(&pressure);
    DescriptorPool::s_pressureDrainFn.store(+[](void* ctx, UINT, DescriptorPool::CanSatisfyFn, void*) noexcept {
        auto& p = *static_cast<PressureContext*>(ctx);
        p.unlocked = p.pool->mutex.try_lock();
        if (p.unlocked) {
            p.pool->mutex.unlock();
            p.pool->ReleaseDynamicSlice(p.base, 100);
        }
    });
    slotsOk &= !slots.AllocateDynamicSlice(64, a);
    {
        const bool drained = DescriptorPool::TriggerPressureDrain(64, &slots, false);
        const bool retryOk = slots.AllocateDynamicSlice(64, a);
        if (drained) slots.RecordPressureDrainResult(retryOk);
        slotsOk &= retryOk && a == 500 && pressure.unlocked;
    }
    DescriptorPool::s_pressureDrainFn.store(nullptr);
    DescriptorPool::s_pressureDrainCtx.store(nullptr);
    clearPressureHook.Dismiss();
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
    return slotsOk;
}

// Decomposed from TestAllocatorFencesAndDescriptorsSuite (D01): fragmented 262k best-fit preservation
// and parameterized wide-run remainder preference cases.
bool TestDescriptorPoolFragmentationAndBestFit() {
    using DescriptorPool = pc_compat::ScarlettDescriptorBridge::DynamicTablePool;
    const auto fullyCoalesced = [](const DescriptorPool& pool) noexcept {
        return pool.freeCount.load() == pool.capacity && pool.LargestFreeRunLocked() == pool.capacity;
    };
    bool slotsOk = true;

    // 1. Reproduce an uneven, nearly-full 262,144-slot descriptor pool: best fit preserves
    //    the large contiguous interval while smaller holes satisfy 64-slot requests.
    {
        DescriptorPool fragmented;
        fragmented.Init(0u, 262144u);
        std::vector<std::pair<UINT, UINT>> held;
        for (UINT i = 0u; i < 1024u && slotsOk; ++i) {
            UINT offset = 0u;
            const UINT count = (i % 2u == 0u) ? 179u : 65u;
            slotsOk &= fragmented.AllocateDynamicSlice(count, offset);
            held.emplace_back(offset, count);
        }
        UINT filler = 0u;
        const UINT fillerCount = fragmented.freeCount.load() - 512u;
        slotsOk &= fragmented.AllocateDynamicSlice(fillerCount, filler);
        for (size_t i = 1u; i < held.size(); i += 2u) {
            fragmented.ReleaseDynamicSlice(held[i].first, held[i].second);
        }
        const UINT beforeLarge = fragmented.LargestFreeRunLocked();
        slotsOk &= beforeLarge == 512u;
        DescriptorPool::AllocationFailure fragmentFailure{};
        UINT failedBase = 0u;
        slotsOk &= !fragmented.AllocateDynamicSlice(513u, failedBase, false, &fragmentFailure) &&
            fragmentFailure.requested == 513u && fragmentFailure.capacity == 262144u &&
            fragmentFailure.freeSlots >= 513u && fragmentFailure.largestFreeRun == 512u &&
            fragmentFailure.liveLeases > 0u && fragmentFailure.freeRuns > 1u;
        for (UINT i = 0u; i < 512u && slotsOk; ++i) {
            UINT offset = 0u;
            slotsOk &= fragmented.AllocateDynamicSlice(64u, offset);
            held[i * 2u + 1u] = {offset, 64u};
        }
        slotsOk &= fragmented.LargestFreeRunLocked() == beforeLarge;
        UINT wide = 0u;
        slotsOk &= fragmented.AllocateDynamicSlice(258u, wide);
        fragmented.ReleaseDynamicSlice(wide, 258u);
        for (const auto& [offset, count] : held) fragmented.ReleaseDynamicSlice(offset, count);
        fragmented.ReleaseDynamicSlice(filler, fillerCount);
        slotsOk &= fullyCoalesced(fragmented);
    }

    // 2. Small high-end lease chooses exact-fitting short hole over larger low-end wide hole.
    {
        DescriptorPool pressured;
        pressured.Init(2000u, 512u);
        UINT largeA = 0u, dividerA = 0u, shortRun = 0u, dividerB = 0u, largeB = 0u, tail = 0u;
        slotsOk &= pressured.AllocateDynamicSlice(181u, largeA) &&
            pressured.AllocateDynamicSlice(1u, dividerA) &&
            pressured.AllocateDynamicSlice(4u, shortRun) &&
            pressured.AllocateDynamicSlice(1u, dividerB) &&
            pressured.AllocateDynamicSlice(181u, largeB) &&
            pressured.AllocateDynamicSlice(144u, tail);
        pressured.ReleaseDynamicSlice(largeA, 181u);
        pressured.ReleaseDynamicSlice(shortRun, 4u);
        UINT smallLease = 0u, restoredLarge = 0u;
        slotsOk &= pressured.AllocateDynamicSlice(4u, smallLease, true) &&
            smallLease == shortRun &&
            pressured.AllocateDynamicSlice(181u, restoredLarge) &&
            restoredLarge == largeA;
        pressured.ReleaseDynamicSlice(smallLease, 4u);
        pressured.ReleaseDynamicSlice(restoredLarge, 181u);
        pressured.ReleaseDynamicSlice(dividerA, 1u);
        pressured.ReleaseDynamicSlice(dividerB, 1u);
        pressured.ReleaseDynamicSlice(largeB, 181u);
        pressured.ReleaseDynamicSlice(tail, 144u);
        slotsOk &= fullyCoalesced(pressured);
    }

    // 3. Parameterized low-end wide allocation (>128) remainder preference:
    //    (a) prefer exact fit (rem == 0) over carving 256 into a 71-slot orphan hole;
    //    (b) prefer rem >= count (400 -> 219) over leaving a 169-slot hole (350 -> 169).
    struct WidePrefSpec {
        UINT baseOffset;
        UINT capacity;
        UINT holeASize;
        UINT holeBSize;
        UINT requestSize;
        bool expectHoleB;
    };
    static constexpr WidePrefSpec kWidePrefSpecs[] = {
        {3000u, 1024u, 256u, 185u, 185u, true},
        {3000u, 2048u, 350u, 400u, 181u, true},
    };
    for (const auto& spec : kWidePrefSpecs) {
        DescriptorPool pool;
        pool.Init(spec.baseOffset, spec.capacity);
        UINT holeA = 0u, guardA = 0u, holeB = 0u, guardB = 0u;
        slotsOk &= pool.AllocateDynamicSlice(spec.holeASize, holeA) &&
            pool.AllocateDynamicSlice(16u, guardA) &&
            pool.AllocateDynamicSlice(spec.holeBSize, holeB) &&
            pool.AllocateDynamicSlice(16u, guardB);
        pool.ReleaseDynamicSlice(holeA, spec.holeASize);
        pool.ReleaseDynamicSlice(holeB, spec.holeBSize);
        UINT picked = 0u;
        slotsOk &= pool.AllocateDynamicSlice(spec.requestSize, picked) &&
            picked == (spec.expectHoleB ? holeB : holeA);
        pool.ReleaseDynamicSlice(picked, spec.requestSize);
        pool.ReleaseDynamicSlice(guardA, 16u);
        pool.ReleaseDynamicSlice(guardB, 16u);
        slotsOk &= fullyCoalesced(pool);
    }
    std::puts(slotsOk ? "PASS: descriptor pool fragmentation and parameterized best-fit remainder preference"
                      : "FAIL: descriptor pool fragmentation or best-fit allocator");
    return slotsOk;
}

// Decomposed from TestAllocatorFencesAndDescriptorsSuite (D01): high-end spatial isolation,
// telemetry snapshots, pinned-tail 181-slot hole preservation, and 65,536-slot 85% utilization stress.
bool TestDescriptorPoolHighEndIsolationAnd65kStress() {
    using DescriptorPool = pc_compat::ScarlettDescriptorBridge::DynamicTablePool;
    bool slotsOk = true;

    // 1. High-end isolation for permanent tail runs and 1-slot raw views in 262k pool,
    //    plus outer TriggerPressureDrain callback & telemetry accounting.
    {
        DescriptorPool isolated;
        isolated.Init(1000u, 262144u);
        UINT tailRun = 0u;
        slotsOk &= isolated.AllocateDynamicSlice(32u, tailRun, /*fromHighEnd=*/true) &&
            tailRun == 1000u + 262144u - 32u;
        std::vector<std::pair<UINT, UINT>> wideLeases;
        std::vector<UINT> singleLeases;
        for (UINT i = 0u; i < 512u && slotsOk; ++i) {
            UINT wBase = 0u;
            UINT sBase = 0u;
            slotsOk &= isolated.AllocateDynamicSlice(185u, wBase);
            slotsOk &= isolated.AllocateDynamicSlice(1u, sBase, /*fromHighEnd=*/true);
            wideLeases.emplace_back(wBase, 185u);
            singleLeases.push_back(sBase);
        }
        for (const auto& [wBase, wCount] : wideLeases) {
            isolated.ReleaseDynamicSlice(wBase, wCount);
        }
        const UINT expectedContig = 262144u - 32u - 512u;
        slotsOk &= isolated.LargestFreeRunLocked() == expectedContig;

        std::atomic<UINT> drainCalls{0u};
        auto clearDrainHook = pc_compat::test_fixtures::MakeScopeExit([]() noexcept {
            DescriptorPool::s_pressureDrainFn.store(nullptr);
            DescriptorPool::s_pressureDrainCtx.store(nullptr);
        });
        DescriptorPool::s_pressureDrainCtx.store(&drainCalls);
        DescriptorPool::s_pressureDrainFn.store(+[](void* ctx, UINT, DescriptorPool::CanSatisfyFn, void*) noexcept {
            static_cast<std::atomic<UINT>*>(ctx)->fetch_add(1u, std::memory_order_relaxed);
        });
        UINT tooBig = 0u;
        slotsOk &= !isolated.AllocateDynamicSlice(expectedContig + 1u, tooBig) &&
            drainCalls.load() == 0u;
        {
            const bool drained = DescriptorPool::TriggerPressureDrain(
                expectedContig + 1u, &isolated, false);
            const bool retryOk = isolated.AllocateDynamicSlice(expectedContig + 1u, tooBig);
            if (drained) isolated.RecordPressureDrainResult(retryOk);
            slotsOk &= !retryOk && drainCalls.load() == 1u;
        }
        const auto drainStats = isolated.SnapshotTelemetry();
        slotsOk &= drainStats.pressureDrainCalls == 1ull &&
            drainStats.pressureDrainFailed == 1ull && drainStats.pressureDrainSucceeded == 0ull;
        DescriptorPool::s_pressureDrainFn.store(nullptr);
        DescriptorPool::s_pressureDrainCtx.store(nullptr);
        clearDrainHook.Dismiss();
        for (UINT sBase : singleLeases) {
            isolated.ReleaseDynamicSlice(sBase, 1u);
        }
        isolated.ReleaseDynamicSlice(tailRun, 32u);
        slotsOk &= isolated.freeCount.load() == isolated.capacity &&
            isolated.LargestFreeRunLocked() == isolated.capacity;
    }

    // 2. High-end address ordering & telemetry counters in a 32-slot pool.
    {
        DescriptorPool isolated;
        isolated.Init(1000u, 32u);
        UINT gap = 0u, divider = 0u, tail = 0u, view = 0u, reusedSrv = 0u;
        slotsOk &= isolated.AllocateDynamicSlice(1u, gap);
        slotsOk &= isolated.AllocateDynamicSlice(7u, divider);
        slotsOk &= isolated.AllocateDynamicSlice(4u, tail, true) && tail == 1028u;
        isolated.ReleaseDynamicSlice(gap, 1u);
        slotsOk &= isolated.AllocateDynamicSlice(1u, view, true) && view == 1027u;
        slotsOk &= isolated.AllocateDynamicSlice(5u, reusedSrv, true) && reusedSrv == 1022u;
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
        UINT tailView = 0u;
        slotsOk &= isolated.AllocateDynamicSlice(1u, tailView, true) && tailView == 1031u;
        isolated.ReleaseDynamicSlice(tailView, 1u);
        isolated.ReleaseDynamicSlice(view, 1u);
        isolated.ReleaseDynamicSlice(reusedSrv, 5u);
    }

    // 3. Pinned permanent tail with alternating freed 181-slot low-end holes: small high-end leases
    //    must carve from the right edge of the bulk run rather than shrinking 181-slot holes.
    {
        DescriptorPool pinnedTail;
        pinnedTail.Init(3000u, 2048u);
        UINT permanentTail = 0u;
        slotsOk &= pinnedTail.AllocateDynamicSlice(32u, permanentTail, true) &&
            permanentTail == 3000u + 2048u - 32u;
        std::vector<UINT> wideBases;
        for (int i = 0; i < 6; ++i) {
            UINT wb = 0u;
            slotsOk &= pinnedTail.AllocateDynamicSlice(181u, wb);
            wideBases.push_back(wb);
        }
        pinnedTail.ReleaseDynamicSlice(wideBases[0], 181u);
        pinnedTail.ReleaseDynamicSlice(wideBases[2], 181u);
        pinnedTail.ReleaseDynamicSlice(wideBases[4], 181u);
        std::vector<std::pair<UINT, UINT>> smallLeases;
        for (UINT i = 0u; i < 64u; ++i) {
            const UINT sz = (i & 3u) == 0u ? 1u : ((i & 3u) == 1u ? 4u : 8u);
            UINT sb = 0u;
            slotsOk &= pinnedTail.AllocateDynamicSlice(sz, sb, true);
            smallLeases.emplace_back(sb, sz);
        }
        UINT reA = 0u, reB = 0u, reC = 0u;
        slotsOk &= pinnedTail.AllocateDynamicSlice(181u, reA) &&
            pinnedTail.AllocateDynamicSlice(181u, reB) &&
            pinnedTail.AllocateDynamicSlice(181u, reC);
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

    // 4. Spatial segregation stress at ~85% utilization in a 65,536-slot pool (24 churn waves).
    {
        DescriptorPool stress;
        stress.Init(10000u, 65536u);
        UINT pinned = 0u;
        slotsOk &= stress.AllocateDynamicSlice(64u, pinned, true) &&
            pinned == 10000u + 65536u - 64u;
        std::vector<std::pair<UINT, UINT>> smallRing;
        std::vector<std::pair<UINT, UINT>> wideRing;
        smallRing.reserve(3000u);
        wideRing.reserve(200u);
        for (UINT i = 0u; i < 2400u; ++i) {
            const UINT sz = 1u + (i % 16u);
            UINT slotBase = 0u;
            slotsOk &= stress.AllocateDynamicSlice(sz, slotBase, true);
            smallRing.emplace_back(slotBase, sz);
        }
        for (UINT i = 0u; i < 160u; ++i) {
            const UINT sz = (i & 1u) ? 185u : 181u;
            UINT slotBase = 0u;
            slotsOk &= stress.AllocateDynamicSlice(sz, slotBase);
            wideRing.emplace_back(slotBase, sz);
        }
        for (UINT wave = 0u; wave < 24u; ++wave) {
            for (size_t i = wave % 3u; i < smallRing.size(); i += 3u) {
                stress.ReleaseDynamicSlice(smallRing[i].first, smallRing[i].second);
                const UINT newSz = 1u + ((wave * 7u + static_cast<UINT>(i)) % 16u);
                UINT slotBase = 0u;
                slotsOk &= stress.AllocateDynamicSlice(newSz, slotBase, true);
                slotsOk &= (slotBase >= 10000u + 32000u);
                smallRing[i] = {slotBase, newSz};
            }
            for (size_t i = wave % 2u; i < wideRing.size(); i += 2u) {
                stress.ReleaseDynamicSlice(wideRing[i].first, wideRing[i].second);
                const UINT newSz = ((wave + static_cast<UINT>(i)) % 3u == 0u) ? 185u : 181u;
                UINT slotBase = 0u;
                slotsOk &= stress.AllocateDynamicSlice(newSz, slotBase);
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
    return slotsOk;
}

// Note (D07): TextureContentStore owner isolation and kept-cache promotion assertions moved to
// test_texture_layout.cpp (texture_content_store_owner_isolation_gpu).

// Decomposed from TestAllocatorFencesAndDescriptorsSuite: deferred GPU publication fence/status
// error propagation and native pending retirement point tracking.
bool TestDeferredPublicationAndPendingRetirement(
    ID3D12Device* dev, ID3D12CommandQueue* sharedQueue, pc_compat::ScarlettCommandSubmission& submission) {
    if (!dev || !sharedQueue) return false;
    ComPtr<ID3D12CommandAllocator> publicationAllocator;
    ComPtr<ID3D12GraphicsCommandList> publicationList;
    ComPtr<ID3D12Fence> publicationFence;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(publicationAllocator.GetAddressOf()))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, publicationAllocator.Get(), nullptr,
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

    // A pending retirement point remains available independently of CPU publication.
    ComPtr<ID3D12Fence> retirementGate;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(retirementGate.GetAddressOf()))) ||
        FAILED(sharedQueue->Wait(retirementGate.Get(), 1))) return false;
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
    return publicationOk && retirementOk;
}

bool TestOrderedMixedDeferredWrites(ID3D12Device* device,
                                    pc_compat::ScarlettCommandSubmission& submission)
{
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> visible;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
            IID_PPV_ARGS(&list))) ||
        FAILED(list->Close()) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&visible)))) {
        return false;
    }

    constexpr UINT64 kWide = 0x1020304050607080ull;
    constexpr UINT32 kNarrow = 0xAABBCCDDu;
    constexpr UINT64 kReadback = 0xFEEDFACECAFEBEEFull;
    UINT64 destination = 0;
    const auto address = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(&destination));
    const auto status = std::make_shared<std::atomic<HRESULT>>(S_OK);
    IUnknown* keepAlive[]{allocator.Get()};
    ID3D12CommandList* native[]{list.Get()};

    const auto check = [&](UINT64 marker, bool narrowFirst, bool waitForCpuVisibility, bool failReadback) {
        destination = 0;
        status->store(S_OK, std::memory_order_release);
        pc_compat::DeferredCompletionWrite writes[]{{address, kWide}, {address, kNarrow, true}};
        if (narrowFirst) {
            std::swap(writes[0], writes[1]);
        }
        pc_compat::DeferredCompletionOptions options{};
        options.writes = writes;
        options.publishWrite = +[](UINT64 addr, UINT64 value) noexcept {
            std::memcpy(reinterpret_cast<void*>(static_cast<UINT_PTR>(addr)), &value, sizeof(value));
            return true;
        };
        options.publishDword = +[](UINT64 addr, UINT32 value) noexcept {
            std::memcpy(reinterpret_cast<void*>(static_cast<UINT_PTR>(addr)), &value, sizeof(value));
            return true;
        };
        options.onGpuComplete = pc_compat::CompletionCallback::Create([&, failReadback](HRESULT hr) noexcept {
            if (FAILED(hr)) return hr;
            destination = kReadback;
            return failReadback ? HRESULT_FROM_WIN32(ERROR_READ_FAULT) : S_OK;
        });
        options.publication = {visible, marker, status};
        options.waitForCpuVisibility = waitForCpuVisibility;

        const HRESULT hr = submission.ExecuteWithCompletion(1, native, std::move(options), nullptr, keepAlive);
        if (!waitForCpuVisibility) {
            pc_compat::ScarlettCommandSubmission::DrainAllForDescriptorPoolPressure();
        }
        const HRESULT drained = submission.Drain();
        if (failReadback) {
            const HRESULT expected = HRESULT_FROM_WIN32(ERROR_READ_FAULT);
            return hr == expected && drained == S_OK && visible->GetCompletedValue() == marker - 1 &&
                   status->load(std::memory_order_acquire) == expected && destination == kReadback;
        }
        const UINT64 expected = narrowFirst ? kWide : ((kWide & ~0xFFFFFFFFull) | kNarrow);
        return hr == S_OK && drained == S_OK && visible->GetCompletedValue() == marker &&
               status->load(std::memory_order_acquire) == S_OK && destination == expected;
    };

    const bool ok = check(1, false, false, false) && check(2, true, false, false) &&
                    check(3, false, true, false) && check(4, true, true, false) &&
                    check(5, false, true, true);
    std::puts(ok ? "PASS: readback precedes ordered mixed-width writes and their publication fence"
                 : "FAIL: mixed-width deferred write publication order");
    return ok;
}

// Decomposed from TestAllocatorFencesAndDescriptorsSuite: DrainAllForDescriptorPoolPressure
// releases keepAlive objects strictly outside LiveRegistry::mutex (anti-AB-BA deadlock) and
// progressively reclaims gated batches until a contiguous descriptor slice fits.
bool TestDescriptorPressureDrainRetirement(
    ID3D12Device* dev, ID3D12CommandQueue* sharedQueue, pc_compat::ScarlettCommandSubmission& submission) {
    if (!dev || !sharedQueue) return false;
    using DescriptorPool = pc_compat::ScarlettDescriptorBridge::DynamicTablePool;
    ComPtr<ID3D12CommandAllocator> nativeAlloc, wrapper;
    ComPtr<ID3D12GraphicsCommandList> seedList;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(nativeAlloc.GetAddressOf()))) ||
        FAILED(pc_compat::ScarlettCommandAllocator::Wrap(nativeAlloc.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT,
            IID_PPV_ARGS(wrapper.GetAddressOf()))) ||
        FAILED(dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, nativeAlloc.Get(), nullptr,
            IID_PPV_ARGS(seedList.GetAddressOf()))) ||
        FAILED(seedList->Close())) return false;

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

    bool pressureDrainOk = false;
    std::atomic<bool> destroyed{false};
    auto nestedSub = std::make_unique<pc_compat::ScarlettCommandSubmission>(sharedQueue);
    auto* releaser = new QueueReleaser();
    releaser->nested = std::move(nestedSub);
    releaser->destroyed = &destroyed;
    ID3D12CommandList* submitted[]{seedList.Get()};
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
    bool staged = true;
    for (UINT i = 0u; i < 3u && staged; ++i) {
        ComPtr<ID3D12GraphicsCommandList> list;
        staged = SUCCEEDED(dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT,
            pc_compat::ScarlettCommandAllocator::Unwrap(wrapper.Get()), nullptr,
            IID_PPV_ARGS(list.GetAddressOf()))) && SUCCEEDED(list->Close());
        if (!staged) break;
        auto* lease = new QueueReleaser();
        staged = pressurePool->AllocateDynamicSlice(4u, lease->baseSlot);
        if (staged) {
            lease->pool = pressurePool;
            ID3D12CommandList* batch[]{list.Get()};
            IUnknown* keepAlive[]{lease};
            staged = (i == 0u || SUCCEEDED(sharedQueue->Wait(stageGate.Get(), i))) &&
                SUCCEEDED(submission.Execute(1u, batch, nullptr, keepAlive));
            if (staged && i == 0u) {
                staged = SUCCEEDED(sharedQueue->Signal(firstBatchDone.Get(), 1ull));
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
        pressurePool->AllocateDynamicSlice(12u, recoveredBase);
    pressureDrainOk &= recovered && recoveredBase == 0u;
    if (recovered) pressurePool->ReleaseDynamicSlice(recoveredBase, 12u);
    (void)stageGate->Signal(2ull);
    pressureDrainOk &= SUCCEEDED(submission.Drain());
    std::puts(pressureDrainOk ? "PASS: descriptor pressure drain retires outside registry lock and continues to contiguous fit"
                              : "FAIL: descriptor pressure drain retirement");
    return pressureDrainOk;
}

bool TestResourcePoolCoreSuite(ID3D12Device* dev, ID3D12CommandQueue* sharedQueue,
                               pc_compat::ScarlettCommandSubmission& submission) {
    if (!dev) return false;
    // Unified resource pool core: lease token keepAlive retirement behind real
    // queue fences, CommandRecorderPool reuse & unclosed-list discard,
    // PooledBufferRecycler best-fit reuse / LRU eviction / trim, and
    // VertexBufferStagingPool trim.
    bool resourcePoolCoreOk = true;
    {
        using namespace pc_compat::pool_core;

        // 1. ResourcePoolLeaseToken is idle only while the pool-side sole
        // reference remains. The first queue submission holding the lease in
        // keepAlive is gated behind a real unsignaled fence; the same lease is
        // shared with a second queue submission. It stays non-idle until the
        // gate passes and both submissions have retired their batches.
        ComPtr<ResourcePoolLeaseToken> lease;
        lease.Attach(new ResourcePoolLeaseToken());
        resourcePoolCoreOk &= lease && lease->IsIdle();
        {
            ComPtr<IUnknown> heldRef = lease;
            resourcePoolCoreOk &= lease && !lease->IsIdle();
        }
        resourcePoolCoreOk &= lease && lease->IsIdle();
        ComPtr<ResourcePoolLeaseToken> poolHolder = lease;
        ComPtr<ID3D12Fence> gate;
        ComPtr<ID3D12CommandQueue> secondQueue;
        std::unique_ptr<pc_compat::ScarlettCommandSubmission> secondSubmission;
        ComPtr<ID3D12CommandAllocator> leaseAllocA, leaseAllocB;
        ComPtr<ID3D12GraphicsCommandList> leaseListA, leaseListB;
        D3D12_COMMAND_QUEUE_DESC secondQueueDesc{};
        secondQueueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        bool leaseGateOk = sharedQueue && lease &&
            SUCCEEDED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gate.GetAddressOf()))) &&
            SUCCEEDED(dev->CreateCommandQueue(&secondQueueDesc, IID_PPV_ARGS(secondQueue.GetAddressOf()))) &&
            secondQueue &&
            SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(leaseAllocA.GetAddressOf()))) &&
            SUCCEEDED(dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, leaseAllocA.Get(), nullptr,
                IID_PPV_ARGS(leaseListA.GetAddressOf()))) &&
            SUCCEEDED(leaseListA->Close()) &&
            SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(leaseAllocB.GetAddressOf()))) &&
            SUCCEEDED(dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, leaseAllocB.Get(), nullptr,
                IID_PPV_ARGS(leaseListB.GetAddressOf()))) &&
            SUCCEEDED(leaseListB->Close());
        if (leaseGateOk) {
            secondSubmission = std::make_unique<pc_compat::ScarlettCommandSubmission>(secondQueue.Get());
            leaseGateOk = secondSubmission != nullptr && SUCCEEDED(sharedQueue->Wait(gate.Get(), 1ull));
        }
        UINT64 markerA = 0ull, markerB = 0ull;
        if (leaseGateOk) {
            ID3D12CommandList* batchA[]{leaseListA.Get()};
            IUnknown* keepAliveA[]{lease.Get()};
            leaseGateOk &= SUCCEEDED(submission.Execute(1u, batchA, &markerA, keepAliveA));
        }
        if (leaseGateOk) {
            ID3D12CommandList* batchB[]{leaseListB.Get()};
            IUnknown* keepAliveB[]{lease.Get()};
            leaseGateOk &= SUCCEEDED(secondSubmission->Execute(1u, batchB, &markerB, keepAliveB));
        }
        lease.Reset();
        leaseAllocA.Reset();
        leaseListA.Reset();
        leaseAllocB.Reset();
        leaseListB.Reset();
        resourcePoolCoreOk &= leaseGateOk && markerA != 0ull && markerB != 0ull;
        if (gate) {
            if (leaseGateOk) {
                const auto completionA = submission.ReferenceCompletionFence();
                resourcePoolCoreOk &= gate->GetCompletedValue() == 0ull && completionA &&
                    completionA->GetCompletedValue() < markerA && poolHolder && !poolHolder->IsIdle();
                resourcePoolCoreOk &= SUCCEEDED(gate->Signal(1ull));
                resourcePoolCoreOk &= SUCCEEDED(submission.Wait(markerA));
                // The second submission still holds the shared lease.
                resourcePoolCoreOk &= poolHolder && !poolHolder->IsIdle();
                resourcePoolCoreOk &= secondSubmission && SUCCEEDED(secondSubmission->Drain());
                const UINT64 waitStart = GetTickCount64();
                while (poolHolder && !poolHolder->IsIdle() && GetTickCount64() - waitStart < 2000ull) {
                    Sleep(1u);
                }
                resourcePoolCoreOk &= poolHolder && poolHolder->IsIdle();
            } else {
                static_cast<void>(gate->Signal(1ull));
            }
        } else {
            resourcePoolCoreOk = false;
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

        // 3. PooledBufferRecycler: best-fit reuse behind a real queue fence,
        //    LRU budget cap, and TrimToBytes.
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
        ResourcePoolLeaseToken* const firstLease = buf1.lease.Get();
        // Submit the first buffer through the real queue behind an
        // unsignaled gate fence, holding its lease and resource in keepAlive.
        // Releasing the local checkout must not make the entry reusable until
        // the gate passes and the submission batch retires.
        ComPtr<ID3D12Fence> bufGate;
        ComPtr<ID3D12CommandAllocator> bufAlloc;
        ComPtr<ID3D12GraphicsCommandList> bufList;
        UINT64 bufMarker = 0ull;
        bool bufGated = sharedQueue && buf1.lease && buf1.resource &&
            SUCCEEDED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(bufGate.GetAddressOf()))) &&
            SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(bufAlloc.GetAddressOf()))) &&
            SUCCEEDED(dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, bufAlloc.Get(), nullptr,
                IID_PPV_ARGS(bufList.GetAddressOf()))) &&
            SUCCEEDED(bufList->Close()) &&
            SUCCEEDED(sharedQueue->Wait(bufGate.Get(), 1ull));
        if (bufGated) {
            ID3D12CommandList* batch[]{bufList.Get()};
            IUnknown* keepAlive[]{bufAlloc.Get(), buf1.lease.Get(), buf1.resource.Get()};
            bufGated &= SUCCEEDED(submission.Execute(1u, batch, &bufMarker, keepAlive));
        }
        resourcePoolCoreOk &= bufGated && bufMarker != 0ull;
        buf1 = {};
        bufAlloc.Reset();
        bufList.Reset();
        resourcePoolCoreOk &= bufGate && bufGate->GetCompletedValue() == 0ull &&
            firstLease && !firstLease->IsIdle();
        resourcePoolCoreOk &= SUCCEEDED(recycler.Acquire(dev, 4096ull, buf2));
        resourcePoolCoreOk &= !buf2.reused && buf2.resource.Get() != firstPtr;
        if (bufGate) {
            resourcePoolCoreOk &= SUCCEEDED(bufGate->Signal(1ull));
        } else {
            resourcePoolCoreOk = false;
        }
        if (bufGated && bufMarker != 0ull) {
            resourcePoolCoreOk &= SUCCEEDED(submission.Wait(bufMarker));
        }
        {
            const UINT64 waitStart = GetTickCount64();
            while (GetTickCount64() - waitStart < 2000ull &&
                   !(firstLease && firstLease->IsIdle() && firstPtr && IsComExclusivelyOwned(firstPtr))) {
                Sleep(1u);
            }
        }
        resourcePoolCoreOk &= firstLease && firstLease->IsIdle() &&
            firstPtr && IsComExclusivelyOwned(firstPtr);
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
                  ? "PASS: unified resource pool core (lease keepAlive gating, recorder reuse, buffer recycler trim, vertex trim)"
                  : "FAIL: unified resource pool core");
    return resourcePoolCoreOk;
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2) {
        const std::string_view arg(argv[1]);
        if (arg.starts_with(kGpuPassProfileProbe)) {
            return RunGpuPassProfileConfigProbe(arg.substr(kGpuPassProfileProbe.size()));
        }
    }
    namespace tr = pc_compat::test_runner;

    pc_compat::test_fixtures::NativeDeviceFixture deviceFixture;
    ComPtr<ID3D12CommandQueue> sharedQueue;
    std::unique_ptr<pc_compat::ScarlettCommandSubmission> submission;

    auto wrap = [](bool ok, const char* failReason) -> tr::CaseResult {
        return ok ? tr::CaseResult::Pass() : tr::CaseResult::Fail(failReason);
    };

    const std::vector<tr::CaseSpec> cases = {
        {"config_caching_overrides", "cpu", nullptr, tr::kDepCpu, true, true, false,
         "GPU pass profile startup unset/0/1 and first-read caching (T03)",
         [&](const tr::CaseContext&) {
             return wrap(TestGpuPassProfileStartupConfig(), "isolated GPU pass profile startup config failed");
         }},
        {"h06-dxgi-poll-epoch-cpu", "cpu", "h06,budget", tr::kDepCpu, true, true, false,
         "Concurrent DXGI budget polls publish once and preserve allocations booked during a sample",
         [&](const tr::CaseContext&) {
             return wrap(TestDxgiPollEpoch(), "DXGI budget epoch or placement reservations failed");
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
        {"descriptor_pool_exhaustion_coalescing_pressure", "cpu", "descriptors,allocator_fences_and_descriptors",
         tr::kDepCpu, true, true, false,
         "Descriptor slot exhaustion diagnostics, release validation, coalescing, pressure retry & 1024 cycles (D01)",
         [&](const tr::CaseContext&) {
             return wrap(TestDescriptorPoolExhaustionCoalescingAndPressure(),
                         "descriptor pool exhaustion or coalescing failed");
         }},
        {"descriptor_pool_fragmentation_and_best_fit", "cpu", "descriptors,allocator_fences_and_descriptors",
         tr::kDepCpu, true, true, false,
         "Fragmented 262k descriptor pool best-fit preservation and parameterized remainder preference (D01)",
         [&](const tr::CaseContext&) {
             return wrap(TestDescriptorPoolFragmentationAndBestFit(),
                         "descriptor pool fragmentation or best-fit failed");
         }},
        {"descriptor_pool_high_end_isolation_and_65k_stress", "cpu", "descriptors,allocator_fences_and_descriptors",
         tr::kDepCpu, true, true, false,
         "High-end tail isolation, telemetry accounting, pinned-tail preservation & 65k 85%-full stress (D01)",
         [&](const tr::CaseContext&) {
             return wrap(TestDescriptorPoolHighEndIsolationAnd65kStress(),
                         "descriptor pool high-end isolation or 65k stress failed");
         }},
        {"ia_vertex_staging_pool", "gpu", "allocator_fences_and_descriptors",
         tr::kDepGpu, true, true, false,
         "Shared IA upload staging slices, quad index growth, and retained recording isolation",
         [&](const tr::CaseContext&) {
             return wrap(TestIaVertexStagingPool(deviceFixture.Device()),
                         "IA vertex staging pool failed");
         }},
        {"allocator_multiqueue_fences_and_reuse", "gpu", "submission,allocator_fences_and_descriptors",
         tr::kDepGpu, true, true, false,
         "Scarlett command allocator multi-queue fence Reset wait and 639 reuse cycles",
         [&](const tr::CaseContext&) {
             return wrap(TestAllocatorMultiQueueFencesAndReuse(deviceFixture.Device(), sharedQueue.Get()),
                         "allocator multi-queue fences or reuse failed");
         }},
        {"deferred_publication_and_pending_retirement", "gpu", "submission,allocator_fences_and_descriptors",
         tr::kDepGpu, true, true, false,
         "Deferred GPU completion fence publication error preservation and pending retirement points",
         [&](const tr::CaseContext&) {
             return wrap(TestDeferredPublicationAndPendingRetirement(deviceFixture.Device(), sharedQueue.Get(), *submission),
                         "deferred publication or pending retirement failed");
         }},
        {"ordered_mixed_deferred_writes", "gpu", "submission,allocator_fences_and_descriptors",
         tr::kDepGpu, true, true, false,
         "Asynchronous and synchronous mixed-width deferred writes follow recording order after readback",
         [&](const tr::CaseContext&) {
             return wrap(TestOrderedMixedDeferredWrites(deviceFixture.Device(), *submission),
                         "mixed-width readback / deferred writes / fence order failed");
         }},
        {"descriptor_pressure_drain_retirement", "gpu", "submission,descriptors,allocator_fences_and_descriptors",
         tr::kDepGpu, true, true, false,
         "Descriptor pressure drain anti-AB-BA deadlock retirement and progressive contiguous fit recovery",
         [&](const tr::CaseContext&) {
             return wrap(TestDescriptorPressureDrainRetirement(deviceFixture.Device(), sharedQueue.Get(), *submission),
                         "descriptor pressure drain retirement failed");
         }},
        {"native_timestamp_gpu_replay", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Native GPU timestamp replay and opt-in pass profiler samples",
         [&](const tr::CaseContext&) {
             return wrap(TestNativeTimestampGpuReplay(deviceFixture.Device(), *submission) &&
                         TestEnabledGpuPassProfileSampling(deviceFixture.Device(), sharedQueue.Get(), *submission),
                         "native timestamp GPU replay or enabled GPU pass profiling failed");
         }},
        {"host_monotonic_timestamp_replay", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Host monotonic fallback timestamp replay parity",
         [&](const tr::CaseContext&) {
             return wrap(TestHostMonotonicTimestampReplay(deviceFixture.Device(), *submission),
                         "host monotonic timestamp replay failed");
         }},
        {"timestamp_write_fault", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Timestamp readback write fault propagation",
         [&](const tr::CaseContext&) {
             return wrap(TestTimestampWriteFaultPropagation(deviceFixture.Device(), *submission),
                         "timestamp write fault propagation failed");
         }},
        {"resource_pool_core", "gpu", nullptr, tr::kDepGpu, true, true, false,
         "Unified resource pool core lease gating, recycler trim, and vertex staging trim",
         [&](const tr::CaseContext&) {
             return wrap(TestResourcePoolCoreSuite(deviceFixture.Device(), sharedQueue.Get(), *submission),
                         "resource pool core suite failed");
         }},
    };

    tr::RunnerConfig cfg{};
    cfg.suiteName = "d3d12_xs_allocator_fences_test";
    cfg.beforeRun = [&](const tr::RunOptions&, uint32_t selectedDepsMask, const std::vector<size_t>&) -> tr::CaseResult {
        if ((selectedDepsMask & tr::kDepGpu) == 0u) {
            return tr::CaseResult::Pass();
        }
        if (FAILED(deviceFixture.Initialize(D3D_FEATURE_LEVEL_11_0, /*keepDllPinned=*/false))) {
            return tr::CaseResult::Blocked("D3D12CreateDevice failed for GPU fixture");
        }
        D3D12_COMMAND_QUEUE_DESC qDesc{};
        qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(deviceFixture.Device()->CreateCommandQueue(&qDesc, IID_PPV_ARGS(sharedQueue.GetAddressOf()))) || !sharedQueue) {
            sharedQueue.Reset();
            deviceFixture.Reset();
            return tr::CaseResult::Blocked("CreateCommandQueue failed for GPU fixture");
        }
        submission = std::make_unique<pc_compat::ScarlettCommandSubmission>(sharedQueue.Get());
        return tr::CaseResult::Pass();
    };
    cfg.afterRun = [&](const tr::RunOptions&) -> tr::CaseResult {
        submission.reset();
        sharedQueue.Reset();
        deviceFixture.Reset();
        return tr::CaseResult::Pass();
    };

    return tr::RunSuite(cfg, cases, argc, argv);
}
