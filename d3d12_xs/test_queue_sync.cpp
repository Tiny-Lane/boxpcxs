#include "scarlett_command_submission.h"
#include "scarlett_fence.h"
#include "scarlett_timestamp_readback.h"
#include "d3d12_xs_abi.h"
#include "core/d3d12_xs_internal.h"
#include "memory/scarlett_mapped_identity.h"
#include "translated/compute_resource_access.h"
#include "test_common_runner.h"
#include "core/queue_state/queue_recorded_sync.h"
#include "tests/fixtures/buffer_readback_fixture.h"
#include "tests/fixtures/guard_clock_fixture.h"

// The queue-sync executable links only the submission object. Exercise the
// production recorders in this test TU without changing that build target.
#include "core/cmdlist/cmdlist_texture_states.cpp"
#include "srv_backing/cross_format_alias_twins.cpp"

#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

// Check the comparison used by both local prediction and queue dispatch
// without creating a queue or sending an unsatisfied wait to a device.
static_assert([] {
    using pc_compat::d3d12_internal::ScarlettRecordedValueWait;
    using pc_compat::d3d12_internal::queue_sync_detail::ValueWaitSatisfiedByValue;
    constexpr std::uint64_t word = 0x00000002ABCD0001ull;
    const auto cmp32 = [&](D3D12_COMPARISON_FUNC comparison, UINT ref, UINT mask) {
        return ValueWaitSatisfiedByValue(
            {0, ref, mask, static_cast<unsigned>(comparison), 0, false}, word);
    };
    const ScarlettRecordedValueWait equal64{
        0, word, ~0ull, D3D12_COMPARISON_FUNC_EQUAL, 0, true};
    return cmp32(D3D12_COMPARISON_FUNC_EQUAL, 1u, 0xFFFFu) &&
        !cmp32(D3D12_COMPARISON_FUNC_EQUAL, 0xABCD0001u, 0xFFFFu) &&
        cmp32(D3D12_COMPARISON_FUNC_EQUAL, 0u, 0u) &&
        !cmp32(D3D12_COMPARISON_FUNC_EQUAL, 1u, 0u) &&
        cmp32(D3D12_COMPARISON_FUNC_NOT_EQUAL, 0xABCD0001u, 0xFFFFu) &&
        cmp32(D3D12_COMPARISON_FUNC_LESS, 0x10001u, 0xFFFFu) &&
        !cmp32(D3D12_COMPARISON_FUNC_GREATER_EQUAL, 0x10001u, 0xFFFFu) &&
        ValueWaitSatisfiedByValue(equal64, word) &&
        !ValueWaitSatisfiedByValue(equal64, 0x00000001ABCD0001ull);
}());

static bool TestTextureStateAndAliasEpoch(ID3D12Device& device)
{
    using States = pc_compat::d3d12_internal::CommandListTextureStates;
    using pc_compat::srv_backing::CrossFormatAliasTwinRegistry;
    constexpr UINT all = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    constexpr auto common = D3D12_RESOURCE_STATE_COMMON;
    constexpr auto copyDest = D3D12_RESOURCE_STATE_COPY_DEST;
    constexpr auto copySource = D3D12_RESOURCE_STATE_COPY_SOURCE;
    constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const D3D12_RESOURCE_DESC desc = pc_compat::test_fixtures::Texture2DDesc(
        16u, 16u, DXGI_FORMAT_R32_UINT, 2u, 1u, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const D3D12_HEAP_PROPERTIES heap = pc_compat::test_fixtures::HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    ComPtr<ID3D12Resource> source, other, twin, otherTwin, buffer;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12CommandQueue> queue;
    const D3D12_COMMAND_QUEUE_DESC queueDesc{};
    if (FAILED(device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, common,
            nullptr, IID_PPV_ARGS(source.GetAddressOf()))) ||
        FAILED(device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, common,
            nullptr, IID_PPV_ARGS(other.GetAddressOf()))) ||
        FAILED(pc_compat::test_fixtures::CreateCommittedBuffer(
            &device, D3D12_HEAP_TYPE_DEFAULT, common, 256u, buffer)) ||
        FAILED(device.CreateCommandAllocator(queueDesc.Type, IID_PPV_ARGS(allocator.GetAddressOf()))) ||
        FAILED(device.CreateCommandList(0, queueDesc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf()))) ||
        FAILED(device.CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.GetAddressOf())))) return false;

    auto& aliases = CrossFormatAliasTwinRegistry::Instance();
    D3D12_RESOURCE_DESC twinDesc{};
    if (!aliases.GetOrCreateTwin(&device, source.Get(), desc, DXGI_FORMAT_R9G9B9E5_SHAREDEXP,
            twin, twinDesc)) return false;
    if (!aliases.GetOrCreateTwin(&device, other.Get(), desc, DXGI_FORMAT_R9G9B9E5_SHAREDEXP,
            otherTwin, twinDesc)) {
        aliases.OnSourceDestroyed(source.Get());
        return false;
    }
    States states;
    const States::StateRequest start[]{{source.Get(), all, uav}, {other.Get(), all, copyDest}};
    bool ok = SUCCEEDED(states.EnsureBatch(*list.Get(), device, start)) && states.Epoch() == 1;
    ok &= SUCCEEDED(states.EnsureBatch(*list.Get(), device, start)) && states.Epoch() == 1;

    // Split and then reunify the two mips by transitioning directly out of UAV.
    ok &= SUCCEEDED(states.Ensure(*list.Get(), device, *source.Get(), 0, copySource));
    ok &= states.Lookup(source.Get(), 0) == copySource && states.Lookup(source.Get(), 1) == uav;
    ok &= states.HasMixedState(source.Get()) && states.Lookup(source.Get()) != copySource;
    ok &= SUCCEEDED(states.Ensure(*list.Get(), device, *source.Get(), 1, copySource));
    ok &= !states.HasMixedState(source.Get()) && states.Lookup(source.Get()) == copySource && states.Epoch() == 3;
    const States::AttachmentRange keepBothMips[]{
        {source.Get(), 0u, 1u, 2u, copySource}, {source.Get(), 1u, 1u, 2u, copySource}};
    states.Restore(*list.Get(), keepBothMips);
    ok &= states.Lookup(other.Get()) == common && !states.IsTracked(other.Get()) && states.Epoch() == 4;

    std::vector<ComPtr<ID3D12Resource>> retained;
    ID3D12Resource* const boundSource[]{twin.Get(), twin.Get()};
    ID3D12Resource* const boundOther[]{otherTwin.Get(), otherTwin.Get()};
    ID3D12Resource* const boundBoth[]{twin.Get(), otherTwin.Get()};
    const auto sync = [&](ID3D12Resource* const (&bound)[2]) {
        return aliases.SyncBoundTwins(&device, list.Get(), 1, bound, 2, &retained,
            nullptr, 0, +[](void* ctx, ID3D12Resource* res, std::span<const D3D12_RESOURCE_STATES>& subs) noexcept {
                const auto view = static_cast<States*>(ctx)->LookupStates(res);
                subs = view.subresources;
                return view.uniform;
            }, &states);
    };
    auto& tracker = pc_compat::GpuWrittenResourceTracker::Instance();
    ok &= sync(boundSource) == 1 && sync(boundOther) == 1 && sync(boundBoth) == 0;
    const auto cleanSourceEpoch = tracker.QueryAliasWriteEpoch(source.Get());
    const auto cleanOtherEpoch = tracker.QueryAliasWriteEpoch(other.Get());
    pc_compat::translated_shader_cache::TranslatedComputePlan plan{};
    plan.featureMask = pc_compat::translated_shader_cache::kFeatDirectHeap;
    auto& psv = plan.cs.psv0;
    psv.parsed = psv.dxilOpsParsed = psv.hasDirectHeapOp = psv.hasBufferUavWriteOp = true;
    const auto access = pc_compat::scarlett_compute::ClassifyComputeResourceAccess(plan, psv);
    ok &= access.HasUnknownBufferWrites(false, false) && !access.HasUnknownTextureWrites(true, true);
    tracker.MarkWritten(buffer.Get(), 0ull, 16ull);
    ok &= tracker.QueryWriteEpoch(buffer.Get()) != 0ull;
    ok &= tracker.QueryAliasWriteEpoch(source.Get()) == cleanSourceEpoch &&
        tracker.QueryAliasWriteEpoch(other.Get()) == cleanOtherEpoch && sync(boundBoth) == 0;
    aliases.MarkSourceWritten(source.Get());
    const auto sourceOnlyEpoch = tracker.QueryWriteEpoch(source.Get());
    ok &= sourceOnlyEpoch > cleanSourceEpoch && tracker.QueryAliasWriteEpoch(source.Get()) == sourceOnlyEpoch &&
        tracker.QueryAliasWriteEpoch(other.Get()) == cleanOtherEpoch;
    ok &= tracker.QueryOwnership(source.Get()).ownership ==
        pc_compat::GpuWrittenResourceTracker::ResourceOwnership::CpuOwned;
    ok &= sync(boundOther) == 0 && sync(boundSource) == 1 && sync(boundBoth) == 0;
    aliases.MarkSourceWritten(other.Get());
    const auto otherOnlyEpoch = tracker.QueryWriteEpoch(other.Get());
    ok &= otherOnlyEpoch > sourceOnlyEpoch && tracker.QueryAliasWriteEpoch(other.Get()) == otherOnlyEpoch &&
        tracker.QueryAliasWriteEpoch(source.Get()) == sourceOnlyEpoch;
    ok &= sync(boundSource) == 0 && sync(boundOther) == 1 && sync(boundBoth) == 0;
    const auto before = tracker.GlobalWriteEpoch();
    ok &= SUCCEEDED(states.Ensure(*list.Get(), device, *source.Get(), all, copyDest));
    tracker.MarkWritten(source.Get());
    const auto sourceWriteEpoch = tracker.QueryWriteEpoch(source.Get());
    ok &= sourceWriteEpoch == before + 1 && tracker.QueryAliasWriteEpoch(source.Get()) == sourceWriteEpoch &&
        sync(boundOther) == 0 && sync(boundSource) == 1 && sync(boundBoth) == 0;
    const auto beforeUnknown = tracker.GlobalWriteEpoch();
    aliases.MarkAllActiveSourcesWritten();
    const auto unknownEpoch = tracker.QueryAliasWriteEpoch(source.Get());
    ok &= unknownEpoch == beforeUnknown + 1 && tracker.QueryAliasWriteEpoch(other.Get()) == unknownEpoch &&
        tracker.QueryWriteEpoch(source.Get()) == sourceWriteEpoch && tracker.QueryWriteEpoch(other.Get()) == otherOnlyEpoch &&
        sync(boundBoth) == 2 && sync(boundBoth) == 0;
    ok &= states.Lookup(source.Get()) == copyDest;

    // Rebinding one mip must leave its copy state intact and release the other mip.
    const States::AttachmentRange keepMipZero[]{ {source.Get(), 0u, 1u, 2u, copySource} };
    ok &= SUCCEEDED(states.EnsureAttachments(*list.Get(), device, keepMipZero));
    states.Restore(*list.Get(), keepMipZero);
    ok &= states.Lookup(source.Get(), 0u) == copySource && states.Lookup(source.Get(), 1u) == common;
    aliases.MarkSourceWritten(source.Get());
    // The next restore uses the tracker's original mixed states.
    ok &= sync(boundOther) == 0 && sync(boundSource) == 1 && sync(boundBoth) == 0;

    states.RestoreResource(*list.Get(), source.Get());
    states.Restore(*list.Get());
    ok &= states.Lookup(source.Get()) == common && !states.IsTracked(source.Get()) && states.Epoch() == 8;
    aliases.OnCommandListClosing(list.Get(), 1);
    const auto lastSourceEpoch = tracker.QueryWriteEpoch(source.Get());
    aliases.OnSourceDestroyed(source.Get());
    aliases.OnSourceDestroyed(other.Get());
    tracker.ForgetResource(source.Get());
    tracker.ForgetResource(buffer.Get());
    // The detached source still has a live twin and must retain its write epoch.
    ok &= lastSourceEpoch > unknownEpoch && tracker.QueryWriteEpoch(source.Get()) == lastSourceEpoch &&
        tracker.QueryAliasWriteEpoch(source.Get()) == lastSourceEpoch;
    if (FAILED(list->Close())) return false;
    pc_compat::ScarlettCommandSubmission submission(queue.Get());
    ID3D12CommandList* lists[]{list.Get()};
    UINT64 marker = 0;
    if (FAILED(submission.Execute(1, lists, &marker)) ||
        FAILED(submission.WaitForCompletion(marker)) || device.GetDeviceRemovedReason() != S_OK) return false;
    retained.clear();
    twin.Reset();
    otherTwin.Reset();
    // The last twin drops the forgotten source entry; retiring the other
    // native drops only its own epoch. Both still observe unknown-write invalidation.
    ok &= tracker.QueryWriteEpoch(source.Get()) == 0ull && tracker.QueryWriteEpoch(other.Get()) == otherOnlyEpoch &&
        tracker.QueryAliasWriteEpoch(source.Get()) == unknownEpoch;
    tracker.RetireNativeResource(other.Get());
    return ok && tracker.QueryWriteEpoch(other.Get()) == 0ull &&
        tracker.QueryAliasWriteEpoch(other.Get()) == unknownEpoch &&
        tracker.QueryAliasWriteEpoch(source.Get()) == unknownEpoch;
}

static bool TestGpuOwnership(ID3D12Device& device)
{
    using Tracker = pc_compat::GpuWrittenResourceTracker;
    ComPtr<ID3D12Resource> buffer;
    if (FAILED(pc_compat::test_fixtures::CreateCommittedBuffer(
            &device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, 4096u, buffer))) return false;
    auto& tracker = Tracker::Instance();
    bool ok = tracker.QueryOwnership(buffer.Get()).ownership == Tracker::ResourceOwnership::CpuOwned;
    tracker.MarkWritten(buffer.Get(), 1024, 2048);
    const auto firstWrite = tracker.QueryOwnership(buffer.Get(), 1024, 1024);
    ok &= firstWrite.ownership == Tracker::ResourceOwnership::GpuPartial && firstWrite.rangeWritten;
    ok &= !tracker.QueryOwnership(buffer.Get(), 0, 1024).rangeWritten;
    tracker.MarkWritten(buffer.Get());
    tracker.RecordReadbackPublished(buffer.Get(), firstWrite.writeEpoch);
    const auto pending = tracker.QueryOwnership(buffer.Get());
    ok &= pending.ownership == Tracker::ResourceOwnership::GpuWhole &&
        pending.readbackPublishEpoch == firstWrite.writeEpoch && pending.readbackPublishEpoch < pending.writeEpoch;
    tracker.RecordReadbackPublished(buffer.Get(), pending.writeEpoch);
    tracker.RecordReadbackPublished(buffer.Get(), firstWrite.writeEpoch);
    ok &= tracker.QueryOwnership(buffer.Get()).readbackPublishEpoch == pending.writeEpoch;
    tracker.ForgetResource(buffer.Get());
    return ok && tracker.QueryOwnership(buffer.Get()).ownership == Tracker::ResourceOwnership::CpuOwned;
}

static bool TestCrossQueuePublication(ID3D12Device& device)
{
    D3D12_COMMAND_QUEUE_DESC producerDesc{}, consumerDesc{};
    producerDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ComPtr<ID3D12CommandQueue> producer, consumer;
    ComPtr<ID3D12Fence> gate, published, done;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(device.CreateCommandQueue(&producerDesc, IID_PPV_ARGS(producer.GetAddressOf()))) ||
        FAILED(device.CreateCommandQueue(&consumerDesc, IID_PPV_ARGS(consumer.GetAddressOf()))) ||
        FAILED(device.CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gate.GetAddressOf()))) ||
        FAILED(device.CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(published.GetAddressOf()))) ||
        FAILED(device.CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(done.GetAddressOf()))) ||
        FAILED(device.CreateCommandAllocator(producerDesc.Type, IID_PPV_ARGS(allocator.GetAddressOf()))) ||
        FAILED(device.CreateCommandList(0, producerDesc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf()))) ||
        FAILED(list->Close())) return false;

    std::atomic<UINT64> cpuValue{0};
    const auto status = std::make_shared<std::atomic<HRESULT>>(S_OK);
    pc_compat::ScarlettCommandSubmission producerSubmission(producer.Get());
    pc_compat::ScarlettCommandSubmission consumerSubmission(consumer.Get());
    pc_compat::DeferredCompletionOptions options{};
    options.publication = {published, 1, status};
    options.onGpuComplete = pc_compat::CompletionCallback::Create([&](HRESULT hr) noexcept {
        if (SUCCEEDED(hr)) cpuValue.store(7, std::memory_order_release);
        return hr;
    });
    ID3D12CommandList* lists[]{list.Get()};
    UINT64 marker = 0;
    if (FAILED(producerSubmission.WaitExternalFence(gate.Get(), 1))) return false;
    bool ok = SUCCEEDED(producerSubmission.ExecuteWithCompletion(1, lists, std::move(options), &marker));
    if (ok) {
        ok = SUCCEEDED(consumerSubmission.WaitExternalFence(published.Get(), 1)) &&
             SUCCEEDED(consumerSubmission.SignalExternalFence(done.Get(), 1));
    }
    ok &= done->GetCompletedValue() == 0 && cpuValue.load(std::memory_order_acquire) == 0;
    ok &= SUCCEEDED(gate->Signal(1));
    ok &= pc_compat::WaitForFenceProgress(done.Get(), 1, 3000, &device, status.get()) == S_OK &&
        cpuValue.load(std::memory_order_acquire) == 7;
    if (published->GetCompletedValue() == 0) published->Signal(1); // Unblock failure-path cleanup.
    if (!ok) return false;

    pc_compat::DeferredCompletionOptions synchronous{};
    synchronous.publication = {published, 2, status};
    synchronous.waitForCpuVisibility = true;
    synchronous.onGpuComplete = pc_compat::CompletionCallback::Create([&](HRESULT hr) noexcept {
        if (SUCCEEDED(hr)) cpuValue.store(11, std::memory_order_release);
        return hr;
    });
    if (FAILED(producerSubmission.ExecuteWithCompletion(1, lists, std::move(synchronous), &marker)) ||
        published->GetCompletedValue() != 2 || cpuValue.load(std::memory_order_acquire) != 11) return false;

    // A synchronous attachment to an already completed GPU batch must return
    // a failed CPU publication and leave its publication fence unsignaled.
    pc_compat::DeferredCompletionOptions failedPublish{};
    failedPublish.publication = {published, 3, status};
    failedPublish.waitForCpuVisibility = true;
    const HRESULT error = HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
    failedPublish.onGpuComplete = pc_compat::CompletionCallback::Create(
        [error](HRESULT hr) noexcept { return FAILED(hr) ? hr : error; });
    return producerSubmission.AttachDeferredCompletion(marker, std::move(failedPublish)) == error &&
        published->GetCompletedValue() == 2 && device.GetDeviceRemovedReason() == S_OK;
}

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
enum class HeldBoundary { None, Suspend, ListReset, AllocatorReset, RevokeAddress, PausePublication, NativeAfterDeferred };

static bool TestDeferredAddressProgress(ID3D12Device* desktop, bool directSignal,
                                        HeldBoundary boundary = HeldBoundary::None)
{
    const bool revokeAddress = boundary == HeldBoundary::RevokeAddress;
    const bool pausePublication = boundary == HeldBoundary::PausePublication;
    const bool nativeAfterDeferred = boundary == HeldBoundary::NativeAfterDeferred;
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
    const D3D12_COMMAND_LIST_TYPE types[]{
        nativeAfterDeferred ? D3D12_COMMAND_LIST_TYPE_COMPUTE : D3D12_COMMAND_LIST_TYPE_DIRECT,
        D3D12_COMMAND_LIST_TYPE_COMPUTE};
    for (size_t i = 0; i < 2; ++i) {
        const ScarlettCommandListDesc desc{types[i], 6u, 1u, 0u};
        // Title compute lists can use a direct native backing to publish depth
        // planes. Allocate through the title device so the native types match.
        const HRESULT allocHr = boundary == HeldBoundary::AllocatorReset || types[i] == D3D12_COMMAND_LIST_TYPE_COMPUTE
            ? std::bit_cast<CreateAlloc>(vt[0x48 / sizeof(FARPROC)])(device.Get(), types[i],
                IID_PPV_ARGS(allocators[i].GetAddressOf()))
            : desktop->CreateCommandAllocator(types[i], IID_PPV_ARGS(allocators[i].GetAddressOf()));
        if (FAILED(allocHr) ||
            FAILED(std::bit_cast<CreateList>(vt[0x248 / sizeof(FARPROC)])(device.Get(), &desc,
                allocators[i].Get(), nullptr, __uuidof(ID3D12GraphicsCommandList),
                reinterpret_cast<void**>(lists[i].GetAddressOf())))) return false;
    }
    // The CPU cell is valid, but the hardware import granule contains
    // uncommitted pages, guaranteeing the real CPU publication path.
    const SIZE_T reservedBytes = nativeAfterDeferred ? 8u * 1024u * 1024u : 64u * 1024u;
    void* const reserved = VirtualAlloc(nullptr, reservedBytes, MEM_RESERVE, PAGE_READWRITE);
    if (!reserved) return false;
    auto* values = static_cast<volatile UINT64*>(VirtualAlloc(reserved, 4096u, MEM_COMMIT, PAGE_READWRITE));
    if (!values) {
        VirtualFree(reserved, 0u, MEM_RELEASE);
        return false;
    }
    ComPtr<ID3D12Fence> gate, done, published, publicationEntered;
    const auto* ct = *reinterpret_cast<const FARPROC* const*>(consumer.Get());
    const auto* pt = *reinterpret_cast<const FARPROC* const*>(producer.Get());
    const auto* cl = *reinterpret_cast<const FARPROC* const*>(lists[0].Get());
    const auto* pl = *reinterpret_cast<const FARPROC* const*>(lists[1].Get());
    bool ok = SUCCEEDED(desktop->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gate.GetAddressOf()))) &&
              SUCCEEDED(desktop->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(done.GetAddressOf())));
    const auto producerSignal = std::bit_cast<FenceOp>(pt[0x80 / sizeof(FARPROC)]);
    const auto consumerSignal = std::bit_cast<FenceOp>(ct[0x80 / sizeof(FARPROC)]);
    if (nativeAfterDeferred) {
        using WriteValue32 = void (STDMETHODCALLTYPE*)(void*, UINT_PTR, UINT32, UINT, UINT);
        constexpr UINT64 cpuValue = 0x1122334455667788ull;
        constexpr UINT32 gpuValue = 0xA1B2C3D4u;
        constexpr UINT64 expected = static_cast<UINT64>(gpuValue) << 32u | static_cast<UINT32>(cpuValue);
        std::bit_cast<WriteValue>(pl[0x240 / sizeof(FARPROC)])(lists[1].Get(),
            reinterpret_cast<UINT_PTR>(values), cpuValue, 0, 0);
        auto& earlier = *reinterpret_cast<pc_compat::d3d12_internal::ScarlettCommandList*>(lists[1].Get());
        // Committing the full allocation after recording the first write
        // admits the exact hardware page for the second recording only.
        const bool committed = VirtualAlloc(reserved, reservedBytes, MEM_COMMIT, PAGE_READWRITE) == reserved;
        const size_t earlierDeferred = earlier.deferredCompletionWrites.size();
        std::bit_cast<WriteValue32>(cl[0x238 / sizeof(FARPROC)])(lists[0].Get(),
            reinterpret_cast<UINT_PTR>(values) + sizeof(UINT32), gpuValue, 0, 0);
        auto& later = *reinterpret_cast<pc_compat::d3d12_internal::ScarlettCommandList*>(lists[0].Get());
        const size_t laterDeferred = later.deferredCompletionWrites.size();
        const size_t laterImports = later.transferResources.size();
        const HRESULT earlierClose = std::bit_cast<Close>(pl[0x48 / sizeof(FARPROC)])(lists[1].Get());
        const HRESULT laterClose = std::bit_cast<Close>(cl[0x48 / sizeof(FARPROC)])(lists[0].Get());
        ok &= committed && earlierDeferred == 1u && laterDeferred == 0u && laterImports != 0u &&
            SUCCEEDED(earlierClose) && SUCCEEDED(laterClose) && *values == 0ull;
        HRESULT signalResult = E_PENDING;
        HRESULT waitResult = E_PENDING;
        UINT64 actual = *values;
        if (ok) {
            void* batch[]{lists[1].Get(), lists[0].Get()};
            std::bit_cast<Execute>(pt[0x118 / sizeof(FARPROC)])(producer.Get(), 2u, batch, 0ull, 0u);
            signalResult = producerSignal(producer.Get(), done.Get(), 1ull);
            if (SUCCEEDED(signalResult)) waitResult = pc_compat::WaitForFenceProgress(done.Get(), 1ull, 5000u, desktop);
            actual = *values;
            ok = SUCCEEDED(signalResult) && waitResult == S_OK && actual == expected;
        }
        lists[0].Reset();
        lists[1].Reset();
        DWORD freeError = ERROR_SUCCESS;
        if (ok) {
            // Title-fence completion proves the bytes, but the native queue
            // can keep its imported heaps until retirement runs.
            producer.Reset();
            if (!VirtualFree(reserved, 0u, MEM_RELEASE)) {
                freeError = GetLastError();
                ok = false;
            }
        }
        if (!ok) {
            std::printf("Marker oracle committed=%u deferred=%zu/%zu imports=%zu close=%08lX/%08lX "
                "signal=%08lX wait=%08lX bytes=%016llX expected=%016llX freeError=%lu\n",
                committed ? 1u : 0u, earlierDeferred, laterDeferred, laterImports,
                static_cast<unsigned long>(earlierClose), static_cast<unsigned long>(laterClose),
                static_cast<unsigned long>(signalResult), static_cast<unsigned long>(waitResult),
                static_cast<unsigned long long>(actual), static_cast<unsigned long long>(expected), freeError);
        }
        return ok;
    }
    auto* producerQueue = reinterpret_cast<pc_compat::d3d12_internal::ScarlettCommandQueue*>(producer.Get());
    const auto* consumerQueue = reinterpret_cast<
        const pc_compat::d3d12_internal::ScarlettCommandQueue*>(consumer.Get());
    auto* const valueAddress = const_cast<UINT64*>(values);
    pc_compat::test_fixtures::ScopedVirtualProtect protection;
    if (ok) {
        std::bit_cast<WaitValue>(cl[0x250 / sizeof(FARPROC)])(lists[0].Get(),
            reinterpret_cast<UINT_PTR>(values), D3D12_COMPARISON_FUNC_EQUAL,
            revokeAddress ? 8ull : 7ull, 0);
        std::bit_cast<WriteValue>(pl[0x240 / sizeof(FARPROC)])(lists[1].Get(),
            reinterpret_cast<UINT_PTR>(values), 7, 0, 0);
        ok = SUCCEEDED(std::bit_cast<Close>(cl[0x48 / sizeof(FARPROC)])(lists[0].Get())) &&
             SUCCEEDED(std::bit_cast<Close>(pl[0x48 / sizeof(FARPROC)])(lists[1].Get()));
        if (ok && (revokeAddress || pausePublication)) {
            // Submit the native producer behind a GPU fence so the CPU index
            // knows its publication is pending before the consumer executes.
            auto& observed = revokeAddress ? published : publicationEntered;
            ok = SUCCEEDED(desktop->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(observed.GetAddressOf()))) &&
                SUCCEEDED(producerQueue->desktop->Wait(gate.Get(), 1));
        } else if (ok) {
            ok = SUCCEEDED(std::bit_cast<FenceOp>(pt[0x88 / sizeof(FARPROC)])(producer.Get(), gate.Get(), 1));
        }
    }
    if (ok) {
        void* p[]{lists[1].Get()};
        std::bit_cast<Execute>(pt[0x118 / sizeof(FARPROC)])(producer.Get(), 1, p, 0, 0);
        if (revokeAddress) {
            ok = producerSignal(producer.Get(), published.Get(), 1) == S_OK &&
                protection.Apply(valueAddress, sizeof(*valueAddress), PAGE_NOACCESS);
        } else if (pausePublication) {
            // Attach a latch to the exact native producer batch. Its callback
            // starts after GPU completion and precedes the recorded title write.
            auto& submission = producerQueue->submission;
            const UINT64 marker = submission.LastSignaledValueSnapshot();
            ID3D12Fence* const nativeFence = submission.CachedCompletionFenceRaw();
            pc_compat::DeferredCompletionOptions latch{};
            latch.onGpuComplete = pc_compat::CompletionCallback::Create(
                [gate, publicationEntered](HRESULT hr) noexcept {
                    if (SUCCEEDED(hr)) hr = publicationEntered->Signal(1);
                    return FAILED(hr) ? hr : pc_compat::WaitForFenceProgress(gate.Get(), 2, 8000u);
                });
            ok = nativeFence && marker != 0 &&
                submission.AttachDeferredCompletion(marker, std::move(latch)) == S_OK;
            ok = SUCCEEDED(gate->Signal(1)) && ok &&
                pc_compat::WaitForFenceProgress(nativeFence, marker, 3000u, desktop) == S_OK &&
                pc_compat::WaitForFenceProgress(publicationEntered.Get(), 1, 3000u, desktop) == S_OK;
        }
        std::atomic<bool> returned{false};
        HRESULT signalHr = E_PENDING;
        std::thread submitter([&] {
            if (directSignal) {
                // No held address wait exists yet. Signal itself must be
                // retained, and the later consumer must not overtake it.
                signalHr = producerSignal(producer.Get(), done.Get(), 1);
                if (SUCCEEDED(signalHr))
                    signalHr = producerSignal(producer.Get(), done.Get(), 2);
            } else {
                void* c[]{lists[0].Get()};
                std::bit_cast<Execute>(ct[0x118 / sizeof(FARPROC)])(consumer.Get(), 1, c, 0, 0);
                signalHr = consumerSignal(consumer.Get(), done.Get(), 1);
            }
            returned.store(true, std::memory_order_release);
        });
        const auto deadline = GetTickCount64() + 1500;
        while (!returned.load(std::memory_order_acquire) && GetTickCount64() < deadline) Sleep(1);
        ok &= returned.load(std::memory_order_acquire) && done->GetCompletedValue() == 0 &&
            (revokeAddress ? published->GetCompletedValue() == 0 : *values == 0);
        if (ok && boundary != HeldBoundary::None && !revokeAddress && !pausePublication) {
            HRESULT hr = E_FAIL;
            if (boundary == HeldBoundary::Suspend)
                hr = std::bit_cast<Suspend>(ct[0xB8 / sizeof(FARPROC)])(consumer.Get(), 0);
            else if (boundary == HeldBoundary::ListReset)
                hr = std::bit_cast<Reset>(cl[0x458 / sizeof(FARPROC)])(lists[0].Get(), allocators[0].Get(), nullptr, 0);
            else
                hr = allocators[0]->Reset();
            ok &= hr == HRESULT_FROM_WIN32(ERROR_TIMEOUT) && done->GetCompletedValue() == 0 && *values == 0;
        }
        // Let the deferred write succeed. Its value cannot satisfy this wait,
        // so the consumer stays parked when access is revoked a second time.
        if (revokeAddress) ok &= protection.Restore();
        if (ok && pausePublication) {
            constexpr HRESULT timeout = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            ok = pc_compat::WaitForFenceProgress(done.Get(), 1, 75u, desktop) == timeout && *values == 0;
        }
        const HRESULT releaseHr = gate->Signal(pausePublication ? 2u : 1u);
        submitter.join();
        // No title queue API calls here: held work must progress on its own.
        const auto completeDeadline = GetTickCount64() + 3000;
        const UINT64 expected = directSignal ? 2u : 1u;
        if (revokeAddress) {
            constexpr HRESULT unreadable = HRESULT_FROM_WIN32(ERROR_NOACCESS);
            const bool publicationCompleted = SUCCEEDED(releaseHr) &&
                pc_compat::WaitForFenceProgress(published.Get(), 1, 3000u, desktop) == S_OK;
            const bool recheck = ok && SUCCEEDED(signalHr) && publicationCompleted && *values == 7 &&
                consumerQueue->dependencyFailure.load(std::memory_order_acquire) == S_OK &&
                protection.Apply(valueAddress, sizeof(*valueAddress), PAGE_NOACCESS);
            const auto recheckDeadline = GetTickCount64() + 2500u;
            while (recheck && SUCCEEDED(consumerQueue->dependencyFailure.load(std::memory_order_acquire)) &&
                GetTickCount64() < recheckDeadline) Sleep(1);
            ok = recheck && consumerQueue->dependencyFailure.load(std::memory_order_acquire) == unreadable &&
                done->GetCompletedValue() == 0 && consumerSignal(consumer.Get(), done.Get(), 2) == unreadable;
            ok = protection.Restore() && ok;
            if (!ok && publicationCompleted &&
                SUCCEEDED(consumerQueue->dependencyFailure.load(std::memory_order_acquire))) {
                InterlockedExchange64(reinterpret_cast<LONG64*>(valueAddress), 8);
                (void)pc_compat::WaitForFenceProgress(done.Get(), 1, 3000u, desktop);
            }
        } else {
            while (done->GetCompletedValue() < expected && GetTickCount64() < completeDeadline) Sleep(1);
            ok &= SUCCEEDED(releaseHr) && SUCCEEDED(signalHr) && done->GetCompletedValue() == expected && *values == 7;
        }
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

// This checks the live title ABI recorder with ordinary bounded copies and
// already-satisfied conditions. It inspects the resulting segments but never
// submits a command list or calls a GPU wait.
static bool TestRecordedWaitPrefix(UINT creationFlags)
{
    using pc_compat::d3d12_internal::ScarlettCommandList;
    using namespace pc_compat::test_fixtures;
    using CreateAlloc = HRESULT (STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
    using CreateList = HRESULT (STDMETHODCALLTYPE*)(void*, const ScarlettCommandListDesc*,
        ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    using CreateCommitted = HRESULT (STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*,
        D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
        const D3D12_CLEAR_VALUE*, REFIID, void**);
    using Copy = void (STDMETHODCALLTYPE*)(void*, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT64);
    using Wait32 = void (STDMETHODCALLTYPE*)(void*, UINT_PTR, UINT, UINT, UINT, UINT);
    using Wait64 = void (STDMETHODCALLTYPE*)(void*, UINT_PTR, UINT, UINT64, UINT);
    using Close = HRESULT (STDMETHODCALLTYPE*)(void*);

    const HMODULE dll = LoadLibraryW(L"d3d12_xs.dll");
    const auto createDevice = dll ? std::bit_cast<PFN_D3D12_XBOX_CREATE_DEVICE>(
        GetProcAddress(dll, "D3D12XboxCreateDevice")) : nullptr;
    D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.Version = D3D12XBOX_SCARLETT_CREATE_VERSION;
    params.GraphicsCommandQueueRingSizeBytes = 1024u * 1024u;
    ComPtr<IUnknown> device, list;
    if (!createDevice || FAILED(createDevice(nullptr, &params, __uuidof(ID3D12Device11),
        reinterpret_cast<void**>(device.GetAddressOf())))) return false;

    const auto* vt = *reinterpret_cast<const FARPROC* const*>(device.Get());
    const ScarlettCommandListDesc listDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, creationFlags, 1u, 0u};
    const auto uploadHeap = HeapProps(D3D12_HEAP_TYPE_UPLOAD);
    const auto readbackHeap = HeapProps(D3D12_HEAP_TYPE_READBACK);
    const auto bufferDesc = BufferDesc(256u);
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12Resource> upload, readback;
    const auto createBuffer = std::bit_cast<CreateCommitted>(vt[0xD8 / sizeof(FARPROC)]);
    if (FAILED(std::bit_cast<CreateAlloc>(vt[0x48 / sizeof(FARPROC)])(device.Get(),
            listDesc.type, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
        FAILED(std::bit_cast<CreateList>(vt[0x248 / sizeof(FARPROC)])(device.Get(), &listDesc,
            alloc.Get(), nullptr, __uuidof(ID3D12GraphicsCommandList),
            reinterpret_cast<void**>(list.GetAddressOf()))) ||
        FAILED(createBuffer(device.Get(), &uploadHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(upload.GetAddressOf()))) ||
        FAILED(createBuffer(device.Get(), &readbackHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(readback.GetAddressOf())))) return false;

    auto* const recorded = reinterpret_cast<ScarlettCommandList*>(list.Get());
    if (recorded->standardView != (creationFlags == 0u) || !recorded->pipelineRegistry) return false;
    const auto* cl = *reinterpret_cast<const FARPROC* const*>(list.Get());
    const auto wait32 = std::bit_cast<Wait32>(cl[0x248 / sizeof(FARPROC)]);
    const auto wait64 = std::bit_cast<Wait64>(cl[0x250 / sizeof(FARPROC)]);
    const auto copy = std::bit_cast<Copy>(cl[0x78 / sizeof(FARPROC)]);
    alignas(8) const UINT64 condition = 7u;
    const auto addr = reinterpret_cast<UINT_PTR>(&condition);

    // Consecutive waits at the beginning or immediately after a cut share
    // the next segment. Work of the same kind after a cut re-arms it.
    auto* native = recorded->desktop.Get();
    wait64(list.Get(), addr, D3D12_COMPARISON_FUNC_EQUAL, condition, 0);
    wait32(list.Get(), addr, D3D12_COMPARISON_FUNC_EQUAL, 7, 0xFFFFu, 0);
    if (!recorded->recordingPrefixes.empty() || recorded->desktop.Get() != native) return false;
    for (UINT64 i = 0; i < 2; ++i) {
        copy(list.Get(), readback.Get(), i * sizeof(condition), upload.Get(), 0, sizeof(condition));
        wait32(list.Get(), addr, D3D12_COMPARISON_FUNC_EQUAL, 7, 0xFFFFu, 0);
        if (FAILED(recorded->recordingStatus) || recorded->recordingPrefixes.size() != i + 1 ||
            recorded->desktop.Get() == native || recorded->closed) return false;
        const auto* prefix = reinterpret_cast<const ScarlettCommandList*>(
            recorded->recordingPrefixes.back().Get());
        if (!prefix->closed || prefix->desktop.Get() != native || prefix->recordingOwner != recorded)
            return false;
        native = recorded->desktop.Get();
        wait64(list.Get(), addr, D3D12_COMPARISON_FUNC_EQUAL, condition, 0);
        if (recorded->recordingPrefixes.size() != i + 1 || recorded->desktop.Get() != native)
            return false;
    }
    if (FAILED(std::bit_cast<Close>(cl[0x48 / sizeof(FARPROC)])(list.Get()))) return false;

    // WAIT-01 recording-time matrix. Each case uses a fresh recording so a
    // latched recordingStatus cannot mask the next case. Validation order is
    // comparison range, then flags, then address; ALWAYS is only treated as
    // satisfied after the address has been validated.
    struct WaitCase {
        bool is64;
        UINT comparison;
        UINT_PTR address;
        UINT flags;
        HRESULT expected;
        bool external = false;
    };
    const WaitCase cases[] = {
        {true, 0u, addr, 0u, E_INVALIDARG},
        {true, 9u, addr, 0u, E_INVALIDARG},
        {true, static_cast<UINT>(D3D12_COMPARISON_FUNC_EQUAL), addr, 4u, E_NOTIMPL},
        {true, static_cast<UINT>(D3D12_COMPARISON_FUNC_EQUAL), addr, 0x80000000u, E_NOTIMPL},
        {true, static_cast<UINT>(D3D12_COMPARISON_FUNC_EQUAL), 0, 0u, E_INVALIDARG},
        {true, static_cast<UINT>(D3D12_COMPARISON_FUNC_EQUAL), addr + 4u, 0u, E_INVALIDARG},
        {false, static_cast<UINT>(D3D12_COMPARISON_FUNC_EQUAL), addr + 1u, 0u, E_INVALIDARG},
        {true, static_cast<UINT>(D3D12_COMPARISON_FUNC_ALWAYS), 0, 0u, E_INVALIDARG},
        {true, static_cast<UINT>(D3D12_COMPARISON_FUNC_ALWAYS), addr, 0u, S_OK},
        {true, static_cast<UINT>(D3D12_COMPARISON_FUNC_EQUAL), addr, 0u, DXGI_ERROR_UNSUPPORTED, true},
        {false, static_cast<UINT>(D3D12_COMPARISON_FUNC_ALWAYS), addr, 0u, S_OK, true},
    };
    for (const auto& current : cases) {
        ComPtr<IUnknown> caseList;
        ComPtr<ID3D12CommandAllocator> caseAlloc;
        if (FAILED(std::bit_cast<CreateAlloc>(vt[0x48 / sizeof(FARPROC)])(device.Get(),
                listDesc.type, IID_PPV_ARGS(caseAlloc.GetAddressOf()))) ||
            FAILED(std::bit_cast<CreateList>(vt[0x248 / sizeof(FARPROC)])(device.Get(), &listDesc,
                caseAlloc.Get(), nullptr, __uuidof(ID3D12GraphicsCommandList),
                reinterpret_cast<void**>(caseList.GetAddressOf())))) return false;
        ComPtr<ID3D12GraphicsCommandList> nativeView;
        if (current.external && FAILED(caseList->QueryInterface(
                pc_compat::kScarlettNativeCommandListUnwrapIid,
                reinterpret_cast<void**>(nativeView.GetAddressOf())))) return false;
        const auto* caseVtable = *reinterpret_cast<const FARPROC* const*>(caseList.Get());
        if (current.is64) {
            std::bit_cast<Wait64>(caseVtable[0x250 / sizeof(FARPROC)])(
                caseList.Get(), current.address, current.comparison, condition, current.flags);
        } else {
            std::bit_cast<Wait32>(caseVtable[0x248 / sizeof(FARPROC)])(
                caseList.Get(), current.address, current.comparison, 7u, 0xFFFFu, current.flags);
        }
        if (std::bit_cast<Close>(caseVtable[0x48 / sizeof(FARPROC)])(caseList.Get()) !=
            current.expected) return false;
        if (!reinterpret_cast<const ScarlettCommandList*>(caseList.Get())->recordingPrefixes.empty())
            return false;
    }
    return true;
}

static bool TestAddressWaitAndEmptyBatchAdmission(ID3D12Device& desktop)
{
    using namespace pc_compat::test_fixtures;
    using pc_compat::d3d12_internal::ScarlettCommandQueue;
    using CreateQueue = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
    using CreateAlloc = HRESULT(STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
    using CreateList = HRESULT(STDMETHODCALLTYPE*)(void*, const ScarlettCommandListDesc*,
        ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    using Execute = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
    using ExecuteX = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*, UINT64, UINT);
    using Signal = HRESULT(STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64);
    using Wait64 = void(STDMETHODCALLTYPE*)(void*, UINT_PTR, UINT, UINT64, UINT);
    using Close = HRESULT(STDMETHODCALLTYPE*)(void*);

    const ScopedEnvVar synchronous(L"PC_COMPAT_D3D12_ASYNC_SUBMIT", L"0");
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
    const auto createQueue = [&](ComPtr<IUnknown>& queue, ComPtr<ID3D12Fence>& fence) {
        const D3D12_COMMAND_QUEUE_DESC desc{};
        return SUCCEEDED(std::bit_cast<CreateQueue>(vt[0x40 / sizeof(FARPROC)])(device.Get(), &desc,
                   __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(queue.GetAddressOf()))) &&
            SUCCEEDED(desktop.CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())));
    };
    const ScarlettCommandListDesc desc{D3D12_COMMAND_LIST_TYPE_DIRECT, 6u, 1u, 0u};
    const auto createList = [&](ComPtr<ID3D12CommandAllocator>& alloc, ComPtr<IUnknown>& list) {
        return SUCCEEDED(std::bit_cast<CreateAlloc>(vt[0x48 / sizeof(FARPROC)])(
                   device.Get(), desc.type, IID_PPV_ARGS(alloc.GetAddressOf()))) &&
            SUCCEEDED(std::bit_cast<CreateList>(vt[0x248 / sizeof(FARPROC)])(device.Get(), &desc,
                alloc.Get(), nullptr, __uuidof(ID3D12GraphicsCommandList),
                reinterpret_cast<void**>(list.GetAddressOf())));
    };

    {
        ComPtr<IUnknown> queue;
        ComPtr<ID3D12Fence> fence;
        if (!createQueue(queue, fence)) return false;
        const auto* qt = *reinterpret_cast<const FARPROC* const*>(queue.Get());
        const auto execute = std::bit_cast<Execute>(qt[0x50 / sizeof(FARPROC)]);
        const auto executeX = std::bit_cast<ExecuteX>(qt[0x118 / sizeof(FARPROC)]);
        const auto signal = std::bit_cast<Signal>(qt[0x80 / sizeof(FARPROC)]);
        execute(queue.Get(), 0u, nullptr);
        executeX(queue.Get(), 0u, nullptr, 0ull, 0u);
        if (signal(queue.Get(), fence.Get(), 1ull) != S_OK ||
            pc_compat::WaitForFenceProgress(fence.Get(), 1ull, 3000u, &desktop) != S_OK) return false;
        // A nonempty null array is still an error and cannot publish completion.
        executeX(queue.Get(), 1u, nullptr, 0ull, 0u);
        if (signal(queue.Get(), fence.Get(), 2ull) != E_INVALIDARG ||
            fence->GetCompletedValue() != 1ull) return false;
    }

    // The storage remains reserved through the test so no unrelated mapping
    // can acquire the address before the blocked list has been discarded.
    auto* value = static_cast<LONG64*>(VirtualAlloc(nullptr, sizeof(LONG64),
        MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!value) return false;
    const auto freeValue = MakeScopeExit([&]() { VirtualFree(value, 0, MEM_RELEASE); });
    constexpr HRESULT unreadable = HRESULT_FROM_WIN32(ERROR_NOACCESS);
    const UINT_PTR address = reinterpret_cast<UINT_PTR>(value);
    for (const bool parkFirst : {false, true}) {
        InterlockedExchange64(value, 0);
        ComPtr<IUnknown> queue, list;
        ComPtr<ID3D12Fence> fence;
        ComPtr<ID3D12CommandAllocator> alloc;
        if (!createQueue(queue, fence) || !createList(alloc, list)) return false;
        const auto* qt = *reinterpret_cast<const FARPROC* const*>(queue.Get());
        const auto* lt = *reinterpret_cast<const FARPROC* const*>(list.Get());
        const auto executeX = std::bit_cast<ExecuteX>(qt[0x118 / sizeof(FARPROC)]);
        const auto signal = std::bit_cast<Signal>(qt[0x80 / sizeof(FARPROC)]);
        const auto wait64 = std::bit_cast<Wait64>(lt[0x250 / sizeof(FARPROC)]);
        const auto close = std::bit_cast<Close>(lt[0x48 / sizeof(FARPROC)]);
        wait64(list.Get(), address, D3D12_COMPARISON_FUNC_EQUAL, 7ull, 0u);
        if (FAILED(close(list.Get()))) return false;

        void* batch[]{list.Get()};
        bool parked = true;
        if (parkFirst) {
            executeX(queue.Get(), 1u, batch, 0ull, 0u);
            parked = signal(queue.Get(), fence.Get(), 1ull) == S_OK &&
                fence->GetCompletedValue() == 0ull;
        }
        ScopedVirtualProtect protection;
        const bool revoked = protection.Apply(value, sizeof(*value), PAGE_NOACCESS);
        if (revoked && !parkFirst) executeX(queue.Get(), 1u, batch, 0ull, 0u);
        const auto* wrap = reinterpret_cast<const ScarlettCommandQueue*>(queue.Get());
        const auto deadline = GetTickCount64() + 2500ull;
        while (revoked && SUCCEEDED(wrap->dependencyFailure.load(std::memory_order_acquire)) &&
               GetTickCount64() < deadline) Sleep(1);
        const bool rejected = wrap->dependencyFailure.load(std::memory_order_acquire) == unreadable &&
            signal(queue.Get(), fence.Get(), 2ull) == unreadable && fence->GetCompletedValue() == 0ull;
        if (!protection.Restore()) return false;
        if (!rejected && SUCCEEDED(wrap->dependencyFailure.load(std::memory_order_acquire))) {
            // Only clean up a regression. The recorded comparison is restored
            // before retirement so a broken baseline cannot hang the test.
            InterlockedExchange64(value, 7);
            if (SUCCEEDED(signal(queue.Get(), fence.Get(), 3ull))) {
                if (pc_compat::WaitForFenceProgress(fence.Get(), 3ull, 3000u, &desktop) != S_OK) {
                    return false;
                }
            }
        }
        if (!parked || !revoked || !rejected) return false;
    }
    return desktop.GetDeviceRemovedReason() == S_OK;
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

using pc_compat::test_fixtures::SpinMicroseconds;
using pc_compat::test_fixtures::TicksToMs;

// Regression for 15.6ms frame-time lock under cross-queue title fence Wait:
// Direct queue waits on a Compute queue title fence (entering HeldQueueHub),
// records a real GPU CopyBufferRegion, and signals a completion fence.
// Event-driven SetEventOnCompletion must wake the held queue without waiting
// for the next 15.625ms Windows system timer tick.
static bool TestHeldTitleFenceEventDrivenHandoff(ID3D12Device* desktop, bool callerPresent = false)
{
    if (!SetEnvironmentVariableW(L"PC_COMPAT_D3D12_ASYNC_SUBMIT", callerPresent ? L"1" : L"0") ||
        (callerPresent && !SetEnvironmentVariableW(L"PC_COMPAT_D3D12_ASYNC_PRESENT", L"1"))) return false;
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
    using CreateQueueX = HRESULT (STDMETHODCALLTYPE*)(void*, const ScarlettCommandQueueDesc*, REFIID, void**);
    using CreateDirectQueue = HRESULT (STDMETHODCALLTYPE*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
    using CreateAlloc = HRESULT (STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
    using CreateListX = HRESULT (STDMETHODCALLTYPE*)(void*, const ScarlettCommandListDesc*,
        ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
    using CreateCommitted = HRESULT (STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*,
        D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
        const D3D12_CLEAR_VALUE*, REFIID, void**);
    using CreateFenceFn = HRESULT (STDMETHODCALLTYPE*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
    using CloseFn = HRESULT (STDMETHODCALLTYPE*)(void*);
    using ResetFn = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12CommandAllocator*, ID3D12PipelineState*, UINT);
    using CopyBufFn = void (STDMETHODCALLTYPE*)(void*, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT64);
    using ExecuteFn = void (STDMETHODCALLTYPE*)(void*, UINT, void* const*, UINT64, UINT);
    using FenceOpFn = HRESULT (STDMETHODCALLTYPE*)(void*, ID3D12Fence*, UINT64);

    ComPtr<IUnknown> directQueue, computeQueue, directList;
    ComPtr<ID3D12CommandAllocator> directAlloc;
    ComPtr<ID3D12Resource> uploadBuf, readbackBuf;
    ComPtr<ID3D12Fence> computeFence, frameFence;
    const D3D12_COMMAND_QUEUE_DESC directDesc{};
    const ScarlettCommandQueueDesc computeDesc{D3D12_COMMAND_LIST_TYPE_COMPUTE,
        D3D12_COMMAND_QUEUE_FLAG_NONE, 3, 0};
    const ScarlettCommandListDesc listDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 6u, 1u, 0u};
    if (FAILED(std::bit_cast<CreateDirectQueue>(vt[0x40 / sizeof(FARPROC)])(device.Get(), &directDesc,
            __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(directQueue.GetAddressOf()))) ||
        FAILED(std::bit_cast<CreateQueueX>(vt[0x180 / sizeof(FARPROC)])(device.Get(), &computeDesc,
            __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(computeQueue.GetAddressOf()))) ||
        FAILED(std::bit_cast<CreateAlloc>(vt[0x48 / sizeof(FARPROC)])(device.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT,
            IID_PPV_ARGS(directAlloc.GetAddressOf()))) ||
        FAILED(std::bit_cast<CreateListX>(vt[0x248 / sizeof(FARPROC)])(device.Get(), &listDesc,
            directAlloc.Get(), nullptr, __uuidof(ID3D12GraphicsCommandList),
            reinterpret_cast<void**>(directList.GetAddressOf()))) ||
        FAILED(std::bit_cast<CreateFenceFn>(vt[0x120 / sizeof(FARPROC)])(device.Get(), 0ull, D3D12_FENCE_FLAG_NONE,
            IID_PPV_ARGS(computeFence.GetAddressOf()))) ||
        FAILED(std::bit_cast<CreateFenceFn>(vt[0x120 / sizeof(FARPROC)])(device.Get(), 0ull, D3D12_FENCE_FLAG_NONE,
            IID_PPV_ARGS(frameFence.GetAddressOf())))) return false;

    D3D12_RESOURCE_DESC bufDesc{};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = 256u;
    bufDesc.Height = 1u;
    bufDesc.DepthOrArraySize = 1u;
    bufDesc.MipLevels = 1u;
    bufDesc.SampleDesc.Count = 1u;
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const D3D12_HEAP_PROPERTIES uploadHeap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    const D3D12_HEAP_PROPERTIES readbackHeap{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    if (FAILED(std::bit_cast<CreateCommitted>(vt[0xD8 / sizeof(FARPROC)])(device.Get(), &uploadHeap,
            D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(uploadBuf.GetAddressOf()))) ||
        FAILED(std::bit_cast<CreateCommitted>(vt[0xD8 / sizeof(FARPROC)])(device.Get(), &readbackHeap,
            D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(readbackBuf.GetAddressOf())))) return false;

    const auto* dt = *reinterpret_cast<const FARPROC* const*>(directQueue.Get());
    const auto* ct = *reinterpret_cast<const FARPROC* const*>(computeQueue.Get());
    const auto* dl = *reinterpret_cast<const FARPROC* const*>(directList.Get());
    if (FAILED(std::bit_cast<CloseFn>(dl[0x48 / sizeof(FARPROC)])(directList.Get()))) return false;
    if (callerPresent) {
        using PresentFn = HRESULT (STDMETHODCALLTYPE*)(void*, UINT, const pc_compat::ScarlettPresentPlane*, const void*);
        const auto present = std::bit_cast<PresentFn>(dt[0x100 / sizeof(FARPROC)]);
        pc_compat::ScarlettPresentPlane invalid{};
        invalid.resourceCount = 1u;
        if (present(directQueue.Get(), 1u, &invalid, nullptr) != E_INVALIDARG) return false;

        ComPtr<IUnknown> producer;
        if (FAILED(std::bit_cast<CreateDirectQueue>(vt[0x40 / sizeof(FARPROC)])(device.Get(), &directDesc,
            __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(producer.GetAddressOf())))) return false;
        const auto* pt = *reinterpret_cast<const FARPROC* const*>(producer.Get());
        constexpr UINT64 payload = 0x51C010FE7924A63Dull;
        constexpr D3D12_RANGE noRead{};
        void* mapped = nullptr;
        if (FAILED(uploadBuf->Map(0u, &noRead, &mapped)) || !mapped) return false;
        std::memcpy(mapped, &payload, sizeof(payload));
        const D3D12_RANGE written{0u, sizeof(payload)};
        uploadBuf->Unmap(0u, &written);

        if (FAILED(directAlloc->Reset()) || FAILED(std::bit_cast<ResetFn>(dl[0x458 / sizeof(FARPROC)])(
            directList.Get(), directAlloc.Get(), nullptr, 0u))) return false;
        std::bit_cast<CopyBufFn>(dl[0x78 / sizeof(FARPROC)])(
            directList.Get(), readbackBuf.Get(), 0u, uploadBuf.Get(), 0u, sizeof(payload));
        if (FAILED(std::bit_cast<CloseFn>(dl[0x48 / sizeof(FARPROC)])(directList.Get()))) return false;
        void* batch[]{directList.Get()};
        // The wait has a submitted, independent producer. Check observable
        // behavior without ever wedging an ordered worker.
        std::bit_cast<ExecuteFn>(pt[0x118 / sizeof(FARPROC)])(producer.Get(), 1u, batch, 0u, 0u);
        if (FAILED(std::bit_cast<FenceOpFn>(pt[0x80 / sizeof(FARPROC)])(producer.Get(), computeFence.Get(), 1u)) ||
            FAILED(std::bit_cast<FenceOpFn>(dt[0x88 / sizeof(FARPROC)])(directQueue.Get(), computeFence.Get(), 1u)) ||
            present(directQueue.Get(), 0u, nullptr, nullptr) != S_OK ||
            pc_compat::WaitForFenceProgress(computeFence.Get(), 1u, 3000u, desktop) != S_OK) return false;

        mapped = nullptr;
        if (FAILED(readbackBuf->Map(0u, &written, &mapped)) || !mapped) return false;
        UINT64 observed = 0u;
        std::memcpy(&observed, mapped, sizeof(observed));
        readbackBuf->Unmap(0u, &noRead);
        return observed == payload;
    }
    using pc_compat::d3d12_internal::ScarlettCommandQueue;
    const auto* direct = reinterpret_cast<const ScarlettCommandQueue*>(directQueue.Get());
    const auto* compute = reinterpret_cast<const ScarlettCommandQueue*>(computeQueue.Get());
    const auto frameWrapper = pc_compat::ScarlettFence::WrapperReference(frameFence.Get());
    if (!frameWrapper) return false;
    // Native Signal(frameFence) precedes SignalMarker and RecordQueueSignal.
    // Its GPU event can fire before the worker publishes the CPU marker.
    // Wait for this exact frame, since the copy has its own earlier marker.
    const auto frameSubmitted = [&](UINT64 frame, UINT64 previousMarker) {
        const UINT64 deadline = GetTickCount64() + 2000ull;
        ComPtr<ID3D12Fence> marker;
        UINT64 value = 0ull;
        do {
            frameWrapper->GetSubmittedQueueSignal(frame, marker, value);
            if (marker) {
                return marker.Get() == direct->submission.CachedCompletionFenceRaw() &&
                    value > previousMarker && direct->submission.LastSignaledValueSnapshot() >= value;
            }
            std::this_thread::yield();
        } while (GetTickCount64() < deadline);
        return false;
    };
    ComPtr<ID3D12Device> gpuDevice;
    ComPtr<ID3D12Fence> gpuGate;
    if (FAILED(compute->desktop->GetDevice(IID_PPV_ARGS(gpuDevice.GetAddressOf()))) ||
        FAILED(gpuDevice->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gpuGate.GetAddressOf())))) {
        return false;
    }

    HANDLE doneEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!doneEvent) return false;

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    constexpr UINT64 kWarmupRounds = 1u;
    constexpr UINT64 kMeasuredRounds = 12u;
    constexpr UINT64 kTimedRounds = kWarmupRounds + kMeasuredRounds;
    constexpr UINT64 kRounds = kTimedRounds + 2u;
    double totalMs = 0.0;
    double maxMs = 0.0;
    bool ok = true;
    for (UINT64 round = 1u; round <= kRounds && ok; ++round) {
        const UINT64 payload = 0x51C0000000000000ull ^ (round * 0x9E3779B97F4A7C15ull);
        void* mappedUpload = nullptr;
        D3D12_RANGE zeroRange{0u, 0u};
        if (FAILED(uploadBuf->Map(0u, &zeroRange, &mappedUpload)) || !mappedUpload) {
            ok = false;
            break;
        }
        std::memcpy(mappedUpload, &payload, sizeof(payload));
        uploadBuf->Unmap(0u, nullptr);

        if (FAILED(directAlloc->Reset()) ||
            FAILED(std::bit_cast<ResetFn>(dl[0x458 / sizeof(FARPROC)])(
                directList.Get(), directAlloc.Get(), nullptr, 0u))) {
            ok = false;
            break;
        }
        std::bit_cast<CopyBufFn>(dl[0x78 / sizeof(FARPROC)])(
            directList.Get(), readbackBuf.Get(), 0ull, uploadBuf.Get(), 0ull, sizeof(payload));
        if (FAILED(std::bit_cast<CloseFn>(dl[0x48 / sizeof(FARPROC)])(directList.Get()))) {
            ok = false;
            break;
        }

        // On the final two rounds keep Compute pending on a native GPU gate.
        // Exercise both a pre-submitted Signal and a waiter parked before it.
        const bool gated = round > kTimedRounds;
        const bool producerFirst = round == kTimedRounds + 1u;
        const UINT64 previousMarker = direct->submission.LastSignaledValueSnapshot();
        if (gated && FAILED(compute->desktop->Wait(gpuGate.Get(), round))) {
            ok = false;
            break;
        }
        if (producerFirst) {
            ok &= SUCCEEDED(std::bit_cast<FenceOpFn>(ct[0x80 / sizeof(FARPROC)])(
                computeQueue.Get(), computeFence.Get(), round));
        }
        // The actual frame fence and copy must remain pending while the
        // native gate is closed, even if the Direct batch can already submit.
        void* listArg[]{directList.Get()};
        ok &= SUCCEEDED(std::bit_cast<FenceOpFn>(dt[0x88 / sizeof(FARPROC)])(
            directQueue.Get(), computeFence.Get(), round));
        std::bit_cast<ExecuteFn>(dt[0x118 / sizeof(FARPROC)])(directQueue.Get(), 1u, listArg, round, 0u);
        ok &= SUCCEEDED(std::bit_cast<FenceOpFn>(dt[0x80 / sizeof(FARPROC)])(
            directQueue.Get(), frameFence.Get(), round));
        // Stagger release off the 15.625ms timer boundary so the held worker must wake via event.
        SpinMicroseconds(250.0 + static_cast<double>(round % 4u) * 150.0, freq);
        ok &= frameFence->GetCompletedValue() < round;
        if (!producerFirst) {
            ok &= direct->submission.LastSignaledValueSnapshot() == previousMarker;
        }

        LARGE_INTEGER t0{}, t1{};
        QueryPerformanceCounter(&t0);
        if (!producerFirst) {
            ok &= SUCCEEDED(std::bit_cast<FenceOpFn>(ct[0x80 / sizeof(FARPROC)])(
                computeQueue.Get(), computeFence.Get(), round));
        }
        if (gated) {
            const UINT64 deadline = GetTickCount64() + 2000ull;
            while (ok && direct->submission.LastSignaledValueSnapshot() == previousMarker &&
                   GetTickCount64() < deadline) {
                Sleep(1);
            }
            ok &= direct->submission.LastSignaledValueSnapshot() > previousMarker &&
                computeFence->GetCompletedValue() < round && frameFence->GetCompletedValue() < round;
            // Always release the native gate, including on a failed assertion.
            ok &= SUCCEEDED(gpuGate->Signal(round));
        }
        ok &= SUCCEEDED(frameFence->SetEventOnCompletion(round, doneEvent));
        ok &= WaitForSingleObject(doneEvent, 3000u) == WAIT_OBJECT_0;
        QueryPerformanceCounter(&t1);
        ok &= frameFence->GetCompletedValue() == round;
        if (ok) ok = frameSubmitted(round, previousMarker);

        void* mappedReadback = nullptr;
        D3D12_RANGE readRange{0u, sizeof(payload)};
        if (ok && SUCCEEDED(readbackBuf->Map(0u, &readRange, &mappedReadback)) && mappedReadback) {
            UINT64 observed = 0ull;
            std::memcpy(&observed, mappedReadback, sizeof(observed));
            readbackBuf->Unmap(0u, &zeroRange);
            ok &= observed == payload;
        } else {
            ok = false;
        }
        if (round > kWarmupRounds && round <= kTimedRounds) {
            const double elapsedMs = TicksToMs(t0, t1, freq);
            totalMs += elapsedMs;
            if (elapsedMs > maxMs) maxMs = elapsedMs;
        }
    }
    constexpr UINT64 kFenceProofRounds = kRounds + 4ull;
    for (const bool repeatValue : {false, true}) {
        if (!ok) break;
        const UINT64 first = repeatValue ? kRounds + 3ull : kRounds + 1ull;
        const UINT64 second = first + 1ull;
        const auto signalCompute = std::bit_cast<FenceOpFn>(ct[0x80 / sizeof(FARPROC)]);
        const auto waitDirect = std::bit_cast<FenceOpFn>(dt[0x88 / sizeof(FARPROC)]);
        const auto signalDirect = std::bit_cast<FenceOpFn>(dt[0x80 / sizeof(FARPROC)]);

        // Keep the first Signal pending and put a second Signal behind a
        // separate gate. Waiting on the first value must not require that
        // later gate, whether the second Signal advances or repeats it.
        ok &= SUCCEEDED(compute->desktop->Wait(gpuGate.Get(), first));
        ok &= SUCCEEDED(signalCompute(computeQueue.Get(), computeFence.Get(), first));
        ok &= SUCCEEDED(compute->desktop->Wait(gpuGate.Get(), second));
        ok &= SUCCEEDED(signalCompute(computeQueue.Get(), computeFence.Get(), repeatValue ? first : second));
        const UINT64 previousMarker = direct->submission.LastSignaledValueSnapshot();
        ok &= SUCCEEDED(waitDirect(directQueue.Get(), computeFence.Get(), first));
        ok &= SUCCEEDED(signalDirect(directQueue.Get(), frameFence.Get(), first));
        // A successful Signal can be queued behind a still-draining worker.
        // Hold the gate closed while proving submission only in the positive case.
        const bool submittedBeforeFirstGate = repeatValue
            ? frameSubmitted(first, previousMarker)
            : direct->submission.LastSignaledValueSnapshot() > previousMarker;
        ok &= submittedBeforeFirstGate == repeatValue && frameFence->GetCompletedValue() < first;
        ok &= SUCCEEDED(frameFence->SetEventOnCompletion(first, doneEvent));
        ok &= SUCCEEDED(gpuGate->Signal(first));
        ok &= WaitForSingleObject(doneEvent, 3000u) == WAIT_OBJECT_0 &&
            frameFence->GetCompletedValue() == first && gpuGate->GetCompletedValue() < second;
        if (ok && !repeatValue) ok = frameSubmitted(first, previousMarker);
        // Both gates are released before test resources can retire, also on failure.
        ok &= SUCCEEDED(gpuGate->Signal(second));
    }
    if (ok) {
        // Rewind the title fence after the last marker has retired. The old
        // high watermark must not convince the next consumer to run early.
        const UINT64 following = kFenceProofRounds + 1ull;
        ok &= SUCCEEDED(std::bit_cast<FenceOpFn>(ct[0x80 / sizeof(FARPROC)])(
            computeQueue.Get(), computeFence.Get(), 0ull));
        const UINT64 rewindMarker = compute->submission.LastSignaledValueSnapshot();
        ok &= SUCCEEDED(compute->submission.CachedCompletionFenceRaw()->SetEventOnCompletion(rewindMarker, doneEvent));
        ok &= WaitForSingleObject(doneEvent, 3000u) == WAIT_OBJECT_0 &&
            computeFence->GetCompletedValue() == 0ull;
        const UINT64 previousMarker = direct->submission.LastSignaledValueSnapshot();
        ok &= SUCCEEDED(std::bit_cast<FenceOpFn>(dt[0x88 / sizeof(FARPROC)])(
            directQueue.Get(), computeFence.Get(), kFenceProofRounds - 1ull));
        ok &= SUCCEEDED(std::bit_cast<FenceOpFn>(dt[0x80 / sizeof(FARPROC)])(
            directQueue.Get(), frameFence.Get(), following));
        ok &= direct->submission.LastSignaledValueSnapshot() == previousMarker &&
            frameFence->GetCompletedValue() < following;
        ok &= SUCCEEDED(computeFence->Signal(kFenceProofRounds - 1ull));
        ok &= SUCCEEDED(frameFence->SetEventOnCompletion(following, doneEvent));
        ok &= WaitForSingleObject(doneEvent, 3000u) == WAIT_OBJECT_0;
    }
    CloseHandle(doneEvent);
    const double avgMs = totalMs / static_cast<double>(kMeasuredRounds);
    std::printf("INFO: held title fence handoff (%llu rounds): avg=%.3fms max=%.3fms\n",
        static_cast<unsigned long long>(kMeasuredRounds), avgMs, maxMs);
    ok &= avgMs < 5.0 && desktop->GetDeviceRemovedReason() == S_OK;
    return ok;
}

// Regression for DrainAllForDescriptorPoolPressure replacing Sleep(1) with
// D3D12 SetEventOnCompletion: an active queue's keep-alive must be retired
// promptly without serializing behind a separately blocked queue or waiting
// for a 15.625ms Windows timer tick.
static bool TestDescriptorPressureDrainEventWake(ID3D12Device* device)
{
    struct KeepAliveProbe final : public IUnknown {
        std::atomic<ULONG> refs{1u};
        std::atomic<bool>* released = nullptr;
        explicit KeepAliveProbe(std::atomic<bool>* flag) noexcept : released(flag) {}
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
        {
            if (!ppv) return E_POINTER;
            if (riid == __uuidof(IUnknown)) {
                *ppv = static_cast<IUnknown*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return refs.fetch_add(1u, std::memory_order_relaxed) + 1u; }
        ULONG STDMETHODCALLTYPE Release() override
        {
            const ULONG next = refs.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
            if (next == 0u) {
                if (released) released->store(true, std::memory_order_release);
                delete this;
            }
            return next;
        }
    };

    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> blockedQueue, activeQueue;
    ComPtr<ID3D12CommandAllocator> blockedAlloc, activeAlloc;
    ComPtr<ID3D12GraphicsCommandList> blockedList, activeList;
    ComPtr<ID3D12Fence> blockGate, releaseGate;
    if (FAILED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(blockedQueue.GetAddressOf()))) ||
        FAILED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(activeQueue.GetAddressOf()))) ||
        FAILED(device->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(blockedAlloc.GetAddressOf()))) ||
        FAILED(device->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(activeAlloc.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, desc.Type, blockedAlloc.Get(), nullptr, IID_PPV_ARGS(blockedList.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, desc.Type, activeAlloc.Get(), nullptr, IID_PPV_ARGS(activeList.GetAddressOf()))) ||
        FAILED(blockedList->Close()) || FAILED(activeList->Close()) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(blockGate.GetAddressOf()))) ||
        FAILED(device->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(releaseGate.GetAddressOf())))) return false;

    pc_compat::ScarlettCommandSubmission blockedSub(blockedQueue.Get());
    pc_compat::ScarlettCommandSubmission activeSub(activeQueue.Get());
    ID3D12CommandList* blockedLists[]{blockedList.Get()};
    if (FAILED(blockedSub.WaitExternalFence(blockGate.Get(), 1ull)) ||
        FAILED(blockedSub.Execute(1u, blockedLists))) {
        blockGate->Signal(1ull);
        return false;
    }

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    constexpr UINT64 kWarmupRounds = 1u;
    constexpr UINT64 kMeasuredRounds = 5u;
    double totalMs = 0.0;
    double maxMs = 0.0;
    bool ok = true;
    for (UINT64 round = 1u; round <= kWarmupRounds + kMeasuredRounds && ok; ++round) {
        std::atomic<bool> released{false};
        ComPtr<IUnknown> probe;
        probe.Attach(new KeepAliveProbe(&released));
        IUnknown* keepAlive[]{probe.Get()};
        ID3D12CommandList* activeLists[]{activeList.Get()};
        ok &= SUCCEEDED(activeSub.WaitExternalFence(releaseGate.Get(), round));
        ok &= SUCCEEDED(activeSub.ExecuteWithCompletion(
            1u, activeLists, {}, nullptr, std::span<IUnknown* const>(keepAlive, 1u)));
        probe.Reset();
        if (!ok || released.load(std::memory_order_acquire)) {
            releaseGate->Signal(round);
            ok = false;
            break;
        }
        std::atomic<bool> armedSignal{false};
        std::thread releaser([&, round] {
            while (!armedSignal.load(std::memory_order_acquire)) YieldProcessor();
            SpinMicroseconds(500.0, freq);
            releaseGate->Signal(round);
        });
        auto canSatisfy = [](void* ctx) noexcept -> bool {
            return static_cast<std::atomic<bool>*>(ctx)->load(std::memory_order_acquire);
        };
        LARGE_INTEGER t0{}, t1{};
        QueryPerformanceCounter(&t0);
        armedSignal.store(true, std::memory_order_release);
        pc_compat::ScarlettCommandSubmission::DrainAllForDescriptorPoolPressure(500u, canSatisfy, &released);
        QueryPerformanceCounter(&t1);
        releaser.join();

        ok &= released.load(std::memory_order_acquire);
        ok &= blockGate->GetCompletedValue() == 0ull;
        if (round > kWarmupRounds) {
            const double elapsedMs = TicksToMs(t0, t1, freq);
            totalMs += elapsedMs;
            if (elapsedMs > maxMs) maxMs = elapsedMs;
        }
    }
    blockGate->Signal(1ull);
    ok &= SUCCEEDED(blockedSub.Drain()) && SUCCEEDED(activeSub.Drain());
    const double avgMs = totalMs / static_cast<double>(kMeasuredRounds);
    std::printf("INFO: pressure drain event wake (%llu rounds): avg=%.3fms max=%.3fms\n",
        static_cast<unsigned long long>(kMeasuredRounds), avgMs, maxMs);
    ok &= avgMs < 6.0 && device->GetDeviceRemovedReason() == S_OK;
    return ok;
}

static bool TestPhysicalLayoutSubmission(ID3D12Device& device, HMODULE xmem)
{
    using pc_compat::mapped_identity::AcquireDirectPhysicalLayoutLease;
    using pc_compat::mapped_identity::PhysicalLayoutLease;
    using pc_compat::mapped_identity::TryGetStableMappingGeneration;
    using Allocate = BOOL(WINAPI*)(ULONGLONG, PULONG_PTR, PULONG_PTR);
    using Map = PVOID(WINAPI*)(PVOID, ULONG_PTR, PULONG_PTR);
    using Free = BOOL(WINAPI*)(ULONG_PTR, PULONG_PTR);
    using Reserve = PVOID(WINAPI*)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD);
    const auto allocate = std::bit_cast<Allocate>(GetProcAddress(xmem, "XMemAllocatePhysicalPages"));
    const auto map = std::bit_cast<Map>(GetProcAddress(xmem, "XMemMapPhysicalPages"));
    const auto free = std::bit_cast<Free>(GetProcAddress(xmem, "XMemFreePhysicalPages"));
    const auto reserve = std::bit_cast<Reserve>(GetProcAddress(xmem, "XMemVirtualAlloc"));
    const auto writeLeased = std::bit_cast<decltype(&XMemCompatWriteLeasedPhysicalRangeRuns)>(
        GetProcAddress(xmem, "XMemCompatWriteLeasedPhysicalRangeRuns"));
    constexpr SIZE_T kPage = 65536u;
    constexpr DWORD kXboxMem64K = 0x20400000u;
    ULONG_PTR count = 2u, pfns[2]{};
    if (!allocate || !map || !free || !reserve || !writeLeased ||
        !allocate(kXboxMem64K | PAGE_READWRITE, &count, pfns) || count != 2u) return false;
    void* const writer = reserve(nullptr, kPage, MEM_RESERVE | kXboxMem64K, 0x21u, PAGE_READWRITE);
    void* const alias = reserve(nullptr, kPage, MEM_RESERVE | kXboxMem64K, 0x21u, PAGE_READWRITE);
    if (!writer || !alias || map(writer, 1u, pfns) != writer || map(alias, 1u, pfns) != alias) return false;

    const XMemCompatPhysicalAliasQuery windows[]{
        {reinterpret_cast<UINT64>(writer), kPage},
        {reinterpret_cast<UINT64>(alias), kPage}};
    std::array<PhysicalLayoutLease, 1u> leases{};
    const auto capture = [&] {
        UINT64 generation = 0ull;
        return TryGetStableMappingGeneration(generation) &&
            AcquireDirectPhysicalLayoutLease(windows, generation, leases.front()) == S_OK;
    };
    if (!capture()) return false;

    constexpr UINT kSentinel = 0xF05C19ABu;
    std::memcpy(writer, &kSentinel, sizeof(kSentinel));
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = kPage;
    buffer.Height = 1u;
    buffer.DepthOrArraySize = buffer.MipLevels = 1u;
    buffer.SampleDesc.Count = 1u;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const auto make = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& resource) {
        const D3D12_HEAP_PROPERTIES props{
            type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        return SUCCEEDED(device.CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE,
            &buffer, state, nullptr, IID_PPV_ARGS(resource.GetAddressOf())));
    };
    ComPtr<ID3D12Resource> upload, readback;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> gate;
    constexpr D3D12_COMMAND_QUEUE_DESC queueDesc{D3D12_COMMAND_LIST_TYPE_COPY};
    if (!make(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, upload) ||
        !make(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, readback) ||
        FAILED(device.CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.GetAddressOf()))) ||
        FAILED(device.CreateCommandAllocator(queueDesc.Type, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
        FAILED(device.CreateCommandList(0u, queueDesc.Type, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf()))) ||
        FAILED(device.CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gate.GetAddressOf())))) return false;

    void* data = nullptr;
    const D3D12_RANGE none{}, word{0u, sizeof(UINT)};
    if (FAILED(upload->Map(0u, &none, &data)) || !data) return false;
    std::memcpy(data, alias, sizeof(UINT));
    upload->Unmap(0u, &word);
    list->CopyBufferRegion(readback.Get(), 0u, upload.Get(), 0u, sizeof(UINT));
    if (FAILED(list->Close())) return false;

    ID3D12CommandList* const lists[]{list.Get()};
    IUnknown* const keepAlive[]{alloc.Get(), upload.Get(), readback.Get()};
    std::weak_ptr<XMemCompatPhysicalLayoutLease> submittedLease;
    std::atomic<bool> observedLiveAtCompletion{false};
    const std::unique_ptr<void, decltype(&CloseHandle)> published(
        CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle);
    if (!published) return false;
    pc_compat::ScarlettCommandSubmission submission(queue.Get());
    pc_compat::DeferredCompletionOptions completion{};
    completion.onGpuComplete = pc_compat::CompletionCallback::Create([&](HRESULT status) noexcept {
        observedLiveAtCompletion.store(SUCCEEDED(status) && !submittedLease.expired(), std::memory_order_release);
        SetEvent(published.get());
        return status;
    });
    UINT64 fence = UINT64_MAX;
    bool executed = true;
    const auto enqueue = [&] {
        return submission.ExecuteWithCompletion(1u, lists, std::move(completion), &fence, keepAlive,
            false, false, nullptr, &executed, 0u, {}, leases);
    };
    // Restore the same PFN after a remap so only the view serial can detect
    // the stale physical observation. The rejected list can be resubmitted.
    if (map(alias, 1u, pfns + 1u) != alias || map(alias, 1u, pfns) != alias ||
        enqueue() != HRESULT_FROM_WIN32(ERROR_RETRY) || executed || fence != 0u ||
        !completion.onGpuComplete || !capture()) return false;
    submittedLease = leases.front();
    if (FAILED(queue->Wait(gate.Get(), 1ull))) return false;
    const HRESULT enqueued = enqueue();
    leases.front().reset();
    const bool heldWhileRemapped = SUCCEEDED(enqueued) && executed && fence != 0ull &&
        map(alias, 1u, pfns + 1u) == alias && map(writer, 1u, nullptr) == writer &&
        free(1u, pfns) && !submittedLease.expired();
    // Always release the native queue wait, including after a failed assertion.
    const HRESULT unblocked = gate->Signal(1ull);
    if (!heldWhileRemapped || FAILED(unblocked) || FAILED(submission.Wait(fence)) ||
        WaitForSingleObject(published.get(), 5000u) != WAIT_OBJECT_0 ||
        !observedLiveAtCompletion.load(std::memory_order_acquire) ||
        FAILED(readback->Map(0u, &word, &data)) || !data) return false;
    UINT actual = 0u;
    std::memcpy(&actual, data, sizeof(actual));
    readback->Unmap(0u, &none);
    if (actual != kSentinel || map(writer, 1u, pfns + 1u) != writer ||
        !capture() || FAILED(queue->Wait(gate.Get(), 2ull))) return false;

    // A small batch with no publication callback still needs to release
    // physical sections after its fence, even if the title submits no more work.
    submittedLease = leases.front();
    const HRESULT withoutCallback = submission.Execute(1u, lists, &fence, keepAlive,
        false, false, nullptr, &executed, 0u, {}, leases);
    leases.front().reset();
    const bool retained = SUCCEEDED(withoutCallback) && executed && !submittedLease.expired();
    const HRESULT signaled = gate->Signal(2ull);
    if (!retained || FAILED(signaled) || FAILED(submission.WaitForCompletion(fence))) return false;
    const UINT64 deadline = GetTickCount64() + 5000ull;
    while (!submittedLease.expired() && GetTickCount64() < deadline) Sleep(1u);
    if (!submittedLease.expired() || !capture()) return false;

    // The Direct timestamp submission has a GPU snapshot after its writer.
    // A stale layout must reject both lists, and a single accepted fence
    // must cover the native timestamp and the snapshot after buffer decay.
    ComPtr<ID3D12Resource> output;
    ComPtr<ID3D12CommandQueue> directQueue;
    ComPtr<ID3D12CommandAllocator> directAlloc;
    ComPtr<ID3D12GraphicsCommandList> writerList, snapshotList;
    constexpr D3D12_COMMAND_QUEUE_DESC directDesc{D3D12_COMMAND_LIST_TYPE_DIRECT};
    if (!make(D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, output) ||
        FAILED(device.CreateCommandQueue(&directDesc, IID_PPV_ARGS(directQueue.GetAddressOf()))) ||
        FAILED(device.CreateCommandAllocator(directDesc.Type, IID_PPV_ARGS(directAlloc.GetAddressOf()))) ||
        FAILED(device.CreateCommandList(0u, directDesc.Type, directAlloc.Get(), nullptr,
            IID_PPV_ARGS(writerList.GetAddressOf())))) return false;
    constexpr UINT kNewValue = 0x27C1AC49u;
    if (FAILED(upload->Map(0u, &none, &data)) || !data) return false;
    std::memcpy(data, &kNewValue, sizeof(kNewValue));
    upload->Unmap(0u, &word);
    writerList->CopyBufferRegion(output.Get(), 0u, upload.Get(), 0u, sizeof(UINT));
    alignas(8) UINT64 ticks = 0;
    pc_compat::ScarlettTimestampReadback timestamp;
    if (FAILED(timestamp.Record(writerList.Get(), reinterpret_cast<UINT_PTR>(&ticks), 0, 0, 1)) ||
        FAILED(writerList->Close()) ||
        FAILED(device.CreateCommandList(0u, directDesc.Type, directAlloc.Get(), nullptr,
            IID_PPV_ARGS(snapshotList.GetAddressOf())))) return false;
    snapshotList->CopyBufferRegion(readback.Get(), 0u, output.Get(), 0u, sizeof(UINT));
    if (FAILED(snapshotList->Close())) return false;
    const std::unique_ptr<void, decltype(&CloseHandle)> releaseCaller(
        CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle);
    if (!releaseCaller) return false;
    pc_compat::ScarlettCommandSubmission directSubmission(directQueue.Get(), true);
    ID3D12CommandList* const timestampLists[]{writerList.Get(), snapshotList.Get()};
    pc_compat::ScarlettTimestampReadback* const timestampBatches[]{&timestamp, nullptr};
    const auto submitTimestamp = [&] {
        std::vector<IUnknown*> keep{directAlloc.Get(), upload.Get(), output.Get(), readback.Get()};
        return pc_compat::ScarlettTimestampReadback::SubmitAndPublish(
            directSubmission, timestampLists, timestampBatches, keep, false, false,
            nullptr, &fence, &executed, 0u, nullptr, nullptr, leases);
    };
    if (map(alias, 1u, nullptr) != alias || map(alias, 1u, pfns + 1u) != alias ||
        submitTimestamp() != HRESULT_FROM_WIN32(ERROR_RETRY) || executed || fence || ticks ||
        !capture() || FAILED(submitTimestamp()) || !executed || !fence || !ticks ||
        FAILED(readback->Map(0u, &word, &data)) || !data) return false;
    std::memcpy(&actual, data, sizeof(actual));
    ULONG_PTR replacementCount = 1u, replacement = 0u;
    bool publishedToOldPage = false;
    if (allocate(kXboxMem64K | PAGE_READWRITE, &replacementCount, &replacement) &&
        replacementCount == 1u && map(writer, 1u, &replacement) == writer) {
        std::memcpy(writer, &kSentinel, sizeof(kSentinel));
        const XMemCompatLeasedPhysicalWriteRun run{0u, data, sizeof(UINT)};
        const HRESULT publish = writeLeased(leases.front().get(), windows[0].startTitleVa, 0u, sizeof(UINT), &run, 1u);
        publishedToOldPage = publish == S_OK && std::memcmp(alias, &kNewValue, sizeof(kNewValue)) == 0 &&
            std::memcmp(writer, &kSentinel, sizeof(kSentinel)) == 0;
    }
    readback->Unmap(0u, &none);
    if (FAILED(directSubmission.Drain()) || !ResetEvent(published.get())) return false;
    submittedLease = leases.front();
    observedLiveAtCompletion.store(false, std::memory_order_release);
    pc_compat::DeferredCompletionOptions lateCompletion{};
    lateCompletion.onGpuComplete = pc_compat::CompletionCallback::Create([&](HRESULT status) noexcept {
        const bool callerReleased = WaitForSingleObject(releaseCaller.get(), 5000u) == WAIT_OBJECT_0;
        observedLiveAtCompletion.store(SUCCEEDED(status) && callerReleased && !submittedLease.expired(),
            std::memory_order_release);
        SetEvent(published.get());
        return status;
    });
    const HRESULT attached = directSubmission.AttachDeferredCompletion(fence, std::move(lateCompletion), nullptr, leases);
    leases.front().reset();
    const bool released = SetEvent(releaseCaller.get()) != FALSE;
    const bool latePublished = WaitForSingleObject(published.get(), 5000u) == WAIT_OBJECT_0;
    return actual == kNewValue && publishedToOldPage && SUCCEEDED(attached) && released && latePublished &&
        observedLiveAtCompletion.load(std::memory_order_acquire) && map(alias, 1u, nullptr) == alias &&
        map(writer, 1u, nullptr) == writer && VirtualFree(alias, 0u, MEM_RELEASE) &&
        VirtualFree(writer, 0u, MEM_RELEASE) && free(1u, pfns + 1u) && free(1u, &replacement);
}

namespace {

using pc_compat::test_runner::CaseContext;
using pc_compat::test_runner::CaseResult;

ID3D12Device* FixtureDevice(const CaseContext& ctx) noexcept
{
    return static_cast<ID3D12Device*>(ctx.userData);
}

CaseResult RunBoolCase(bool ok, const char* passMsg, const char* failMsg)
{
    std::puts(ok ? passMsg : failMsg);
    return ok ? CaseResult::Pass() : CaseResult::Fail(failMsg);
}

CaseResult RunPhysicalLayoutSubmission(const CaseContext& ctx)
{
    const std::string& xmemUtf8 = ctx.options ? ctx.options->xmemPath : std::string{};
    const std::wstring xmemWide = pc_compat::test_runner::Utf8ToWide(xmemUtf8);
    HMODULE xmem = pc_compat::test_fixtures::TryLoadXMemModule(xmemWide);
    if (!xmem) {
        if (!xmemUtf8.empty()) {
            std::puts("FAIL: XMem alias admission or GPU fence retention (explicit xmem.dll failed)");
            return CaseResult::Fail("failed to load explicit xmem.dll: " + xmemUtf8);
        }
        return CaseResult::Skip("xmem.dll not found (pass --xmem <path> or --require-xmem)");
    }
    const bool ok = TestPhysicalLayoutSubmission(*FixtureDevice(ctx), xmem);
    // Keep xmem.dll loaded until process exit: mapped identity caches exported function pointers.
    return RunBoolCase(ok,
        "PASS: XMem alias admission, GPU fence retention, and timestamp batch snapshots",
        "FAIL: XMem alias admission or GPU fence retention");
}

} // namespace

int main(int argc, char** argv)
{
    using namespace pc_compat::test_runner;

    pc_compat::test_fixtures::NativeDeviceFixture deviceFixture;
    RunnerConfig cfg{};
    cfg.suiteName = "d3d12_xs_queue_sync_test";
    cfg.acceptXmemFlag = true;
    cfg.legacyFlags = {
        {"--physical-layout-submission", "physical_layout_submission", nullptr,
         false, true, false, false, "Run XMem physical layout submission gate"},
    };
    cfg.beforeRun = [&](const RunOptions&, uint32_t, const std::vector<size_t>&) -> CaseResult {
        if (FAILED(deviceFixture.Initialize(D3D_FEATURE_LEVEL_11_0, /*keepDllPinned=*/true))) {
            return CaseResult::Blocked("failed to create D3D12 device");
        }
        cfg.userData = deviceFixture.Device();
        return CaseResult::Pass();
    };

    const std::vector<CaseSpec> cases = {
        {"texture_state_alias_epoch", "sync", nullptr, kDepGpu, true, false, false,
         "Texture transitions and cross-format alias epoch reuse",
         [](const CaseContext& ctx) {
             return RunBoolCase(TestTextureStateAndAliasEpoch(*FixtureDevice(ctx)),
                 "PASS: texture transitions and alias epoch reuse",
                 "FAIL: texture state or alias epoch");
         }},
        {"gpu_ownership", "sync", nullptr, kDepGpu, true, false, false,
         "GPU ownership and bounded publication epoch",
         [](const CaseContext& ctx) {
             return RunBoolCase(TestGpuOwnership(*FixtureDevice(ctx)),
                 "PASS: GPU ownership and bounded publication epoch",
                 "FAIL: GPU ownership or publication epoch");
         }},
        {"cross_queue_publication", "sync", nullptr, kDepGpu, true, false, false,
         "Cross-queue CPU publication ordering and failure",
         [](const CaseContext& ctx) {
             return RunBoolCase(TestCrossQueuePublication(*FixtureDevice(ctx)),
                 "PASS: cross-queue CPU publication ordering and failure",
                 "FAIL: cross-queue publication");
         }},
        {"drain_compute_dependency", "drain", nullptr, kDepGpu, true, false, false,
         "Graphics drain permits delayed compute producer",
         [](const CaseContext& ctx) {
             return RunBoolCase(TestDrainDependency(FixtureDevice(ctx), D3D12_COMMAND_LIST_TYPE_COMPUTE, false),
                 "PASS: graphics drain permits delayed compute producer",
                 "FAIL: graphics drain / compute dependency");
         }},
        {"suspend_copy_dependency", "drain", nullptr, kDepGpu, true, false, false,
         "Graphics suspend permits delayed copy producer and resumes",
         [](const CaseContext& ctx) {
             return RunBoolCase(TestDrainDependency(FixtureDevice(ctx), D3D12_COMMAND_LIST_TYPE_COPY, true),
                 "PASS: graphics suspend permits delayed copy producer and resumes",
                 "FAIL: graphics suspend / copy dependency");
         }},
        {"deferred_address_publication", "fence", nullptr, kDepGpu, true, false, false,
         "Deferred address wait releases submission and progresses",
         [](const CaseContext& ctx) {
             return RunBoolCase(TestDeferredAddressProgress(FixtureDevice(ctx), false),
                 "PASS: deferred address wait releases submission and progresses without title calls",
                 "FAIL: deferred address wait blocked or did not progress");
         }},
        {"deferred_address_revoked", "fence", nullptr, kDepGpu, true, false, false,
         "An inaccessible address still waits for its pending CPU publication, then fails if revoked",
         [](const CaseContext& ctx) {
             return RunBoolCase(TestDeferredAddressProgress(FixtureDevice(ctx), false, HeldBoundary::RevokeAddress),
                 "PASS: pending CPU publication kept the wait pending and revocation failed the consumer",
                 "FAIL: inaccessible address did not respect the pending CPU publication");
         }},
        {"gpu_complete_publication_pending", "fence", nullptr, kDepGpu, true, false, false,
         "A completed native producer cannot release an address wait before CPU publication",
         [](const CaseContext& ctx) {
             return RunBoolCase(TestDeferredAddressProgress(FixtureDevice(ctx), false, HeldBoundary::PausePublication),
                 "PASS: GPU completed and the consumer stayed parked until CPU publication",
                 "FAIL: GPU completion and CPU publication were not independently ordered");
         }},
        {"scalar_publication_before_native_marker", "fence", nullptr, kDepGpu, false, false, false,
         "One execute batch preserves an earlier CPU scalar before an overlapping native DWORD",
         [](const CaseContext& ctx) {
             auto* const device = FixtureDevice(ctx);
             if (!pc_compat::ProbeScarlettInPlaceHeapCapabilities(device).supportsOpenFromAddress1) {
                 return CaseResult::Skip("host does not support address subrange heaps");
             }
             return RunBoolCase(TestDeferredAddressProgress(device, false, HeldBoundary::NativeAfterDeferred),
                 "PASS: native DWORD follows older CPU QWORD publication and preserves the other half",
                 "FAIL: scalar publication and native marker were not ordered");
         }},
        {"deferred_title_signal", "fence", nullptr, kDepGpu, true, false, false,
         "Deferred title signals preserve publication order",
         [](const CaseContext& ctx) {
             return RunBoolCase(TestDeferredAddressProgress(FixtureDevice(ctx), true),
                 "PASS: deferred title signals return promptly and preserve publication order",
                 "FAIL: title signal blocked or overtook publication");
         }},
        {"recorded_wait_prefix", "fence", nullptr, kDepGpu, true, false, false,
         "Ordinary copies stay before their waits on both guest recording ABIs; external state is not replayed",
         [](const CaseContext&) {
             return RunBoolCase(TestRecordedWaitPrefix(6u) && TestRecordedWaitPrefix(0u),
                 "PASS: ordinary work is sealed before its address wait",
                 "FAIL: address wait changed the command segmentation");
         }},
        {"address_wait_and_empty_batch_admission", "fence", nullptr, kDepGpu, true, false, false,
         "Empty title batches preserve the queue and inaccessible waits fail before or after parking",
         [](const CaseContext& ctx) {
             return RunBoolCase(TestAddressWaitAndEmptyBatchAdmission(*FixtureDevice(ctx)),
                 "PASS: empty title batches and revoked address wait admission",
                 "FAIL: empty title batch or revoked address wait");
         }},
        {"fence_wait_recovery", "fence", nullptr, kDepGpu, true, false, false,
         "Timeout and publication failure remain distinct; native wait recovers",
         [](const CaseContext& ctx) {
             return RunBoolCase(TestFenceWaitRecovery(FixtureDevice(ctx)),
                 "PASS: timeout and publication failure remain distinct; native fence wait recovers",
                 "FAIL: fence timeout classification or recovery");
         }},
        {"suspend_timeout_recovery", "timeout", "slow", kDepGpu, true, false, false,
         "Suspend timeout retains work and can be retried",
         [](const CaseContext& ctx) {
             return RunBoolCase(TestDeferredAddressProgress(FixtureDevice(ctx), false, HeldBoundary::Suspend),
                 "PASS: suspend timeout retains work and can be retried",
                 "FAIL: suspend timeout recovery");
         }},
        {"list_reset_timeout_recovery", "timeout", "slow", kDepGpu, true, false, false,
         "List reset timeout preserves recording and can be retried",
         [](const CaseContext& ctx) {
             return RunBoolCase(TestDeferredAddressProgress(FixtureDevice(ctx), false, HeldBoundary::ListReset),
                 "PASS: list reset timeout preserves recording and can be retried",
                 "FAIL: list reset timeout recovery");
         }},
        {"allocator_reset_timeout_recovery", "timeout", "slow", kDepGpu, true, false, false,
         "Allocator reset timeout preserves recording and can be retried",
         [](const CaseContext& ctx) {
             return RunBoolCase(TestDeferredAddressProgress(FixtureDevice(ctx), false, HeldBoundary::AllocatorReset),
                 "PASS: allocator reset timeout preserves recording and can be retried",
                 "FAIL: allocator reset timeout recovery");
         }},
        {"held_fence_event_wake", "event", nullptr, kDepGpu, true, false, false,
         "Held title fence wakes via event and completes GPU copy",
         [](const CaseContext& ctx) {
             return RunBoolCase(TestHeldTitleFenceEventDrivenHandoff(FixtureDevice(ctx)),
                 "PASS: held title fence wakes via event and completes GPU copy promptly",
                 "FAIL: held title fence event-driven handoff");
         }},
        {"present_caller_path", "present-isolated", nullptr, kDepGpu, false, false, true,
         "Present returns errors synchronously and preserves independent producer progress under legacy flags",
         [](const CaseContext& ctx) {
             if (!ctx.options || ctx.options->selectedCases.size() != 1u || !ctx.options->selectedGroups.empty()) {
                 return CaseResult::Blocked("run --case present_caller_path alone to isolate cached queue flags");
             }
             return RunBoolCase(TestHeldTitleFenceEventDrivenHandoff(FixtureDevice(ctx), true),
                 "PASS: Present caller results and independent queue copy",
                 "FAIL: Present caller results or independent queue copy");
         }},
        {"descriptor_pressure_event_wake", "event", nullptr, kDepGpu, true, false, false,
         "Descriptor pressure drain wakes via fence event",
         [](const CaseContext& ctx) {
             return RunBoolCase(TestDescriptorPressureDrainEventWake(FixtureDevice(ctx)),
                 "PASS: descriptor pressure drain wakes via fence event without blocking on stalled queue",
                 "FAIL: descriptor pressure drain event wake");
         }},
        {"physical_layout_submission", "xmem", nullptr, kDepGpu | kDepXmem, true, false, false,
         "XMem alias admission, GPU fence retention, and timestamp batch snapshots",
         &RunPhysicalLayoutSubmission},
    };

    return RunSuite(cfg, cases, argc, argv);
}
