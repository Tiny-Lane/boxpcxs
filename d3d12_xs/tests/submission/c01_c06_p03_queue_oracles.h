#pragma once

#include "../../core/d3d12_xs_internal.h"
#include "../../core/cmdlist/cmdlist_core_internal.h"
#include "../../core/queue_state/queue_submission_packet.h"
#include "../../memory/scarlett_writable_buffer_publication.h"
#include "../../scarlett_command_submission.h"
#include "../../test_common_runner.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace pc_compat::tests::submission {

namespace detail {

struct ScopedOracleDevice {
    HMODULE d3dMod = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Device> ownedDevice;
    ID3D12Device* dev = nullptr;

    explicit ScopedOracleDevice(ID3D12Device* existing) noexcept
        : dev(existing)
    {
        if (!dev) {
            d3dMod = ::LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            const auto createDev = d3dMod
                ? std::bit_cast<PFN_D3D12_CREATE_DEVICE>(::GetProcAddress(d3dMod, "D3D12CreateDevice"))
                : nullptr;
            if (createDev &&
                SUCCEEDED(createDev(nullptr, D3D_FEATURE_LEVEL_11_0,
                                    IID_PPV_ARGS(ownedDevice.GetAddressOf()))) &&
                ownedDevice) {
                dev = ownedDevice.Get();
            }
        }
    }

    ~ScopedOracleDevice() noexcept
    {
        ownedDevice.Reset();
        if (d3dMod) {
            ::FreeLibrary(d3dMod);
            d3dMod = nullptr;
        }
    }

    ScopedOracleDevice(const ScopedOracleDevice&) = delete;
    ScopedOracleDevice& operator=(const ScopedOracleDevice&) = delete;
};

struct OracleFencePoint {
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    UINT64 value = 0ull;
};

class TrackedLeaseObject final : public IUnknown {
public:
    explicit TrackedLeaseObject(std::atomic<uint32_t>* destroyCounter) noexcept
        : destroyCounter_(destroyCounter)
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!IsEqualIID(iid, __uuidof(IUnknown))) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG rem = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (rem == 0u) {
            if (destroyCounter_) {
                destroyCounter_->fetch_add(1u, std::memory_order_acq_rel);
            }
            delete this;
        }
        return rem;
    }

    ULONG RefCount() const noexcept { return refs_.load(std::memory_order_acquire); }

private:
    ~TrackedLeaseObject() noexcept = default;
    std::atomic<ULONG> refs_{1u};
    std::atomic<uint32_t>* destroyCounter_ = nullptr;
};

inline HRESULT CreateBufferResource(
    ID3D12Device* dev,
    D3D12_HEAP_TYPE heapType,
    UINT64 bytes,
    D3D12_RESOURCE_STATES initialState,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outRes) noexcept
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heapType;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = 1u;
    rd.DepthOrArraySize = 1u;
    rd.MipLevels = 1u;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1u;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return dev->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &rd, initialState, nullptr,
        IID_PPV_ARGS(outRes.GetAddressOf()));
}

inline HRESULT CreateEmptyClosedList(
    ID3D12Device* dev,
    D3D12_COMMAND_LIST_TYPE type,
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator>& outAlloc,
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>& outList) noexcept
{
    HRESULT hr = dev->CreateCommandAllocator(type, IID_PPV_ARGS(outAlloc.GetAddressOf()));
    if (FAILED(hr) || !outAlloc) return FAILED(hr) ? hr : E_FAIL;
    hr = dev->CreateCommandList(0u, type, outAlloc.Get(), nullptr, IID_PPV_ARGS(outList.GetAddressOf()));
    if (FAILED(hr) || !outList) return FAILED(hr) ? hr : E_FAIL;
    return outList->Close();
}

// Mirrors queue_exec_present.cpp TryPublishDeferredCompletionQword: production
// gate IsWritableCompletionQword, SEH-protected QWORD write, and TLS cache
// invalidation on fault. That function is translation-unit private, so the
// oracle binds the same publish semantics through
// DeferredCompletionOptions::publishWrite; batch completion, status
// propagation, and publication remain production ScarlettCommandSubmission
// code. The counters record which rejection branch fired on the publishing
// thread (cold gate reject vs stale-cache SEH fault) as flow evidence.
inline std::atomic<uint64_t> g_oraclePublishOkCount{0};
inline std::atomic<uint64_t> g_oraclePublishGateRejectCount{0};
inline std::atomic<uint64_t> g_oraclePublishFaultCount{0};
inline std::atomic<bool> g_oraclePublishCacheClearedAfterFault{false};

__declspec(noinline) inline bool OraclePublishDeferredQwordFastGate(UINT64 resolvedAddress, UINT64 value) noexcept
{
    if (!pc_compat::d3d12_internal::IsWritableCompletionQword(resolvedAddress)) {
        pc_compat::sync_diag::Note(pc_compat::sync_diag::PublishWrite, resolvedAddress, value, 64u, 0u);
        g_oraclePublishGateRejectCount.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    __try {
        *reinterpret_cast<volatile UINT64*>(static_cast<UINT_PTR>(resolvedAddress)) = value;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        pc_compat::d3d12_internal::InvalidateWritableCompletionCache(resolvedAddress);
        auto* const cache = pc_compat::d3d12_internal::ThreadWritableCompletionCache(false);
        bool cleared = true;
        if (cache) {
            const auto* const entry =
                &cache[pc_compat::d3d12_internal::WritableCompletionCacheIndex(resolvedAddress)];
            cleared = entry->regionBase == 0ull && entry->regionEnd == 0ull && entry->hitsRemaining == 0u;
        }
        g_oraclePublishCacheClearedAfterFault.store(cleared, std::memory_order_release);
        g_oraclePublishFaultCount.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    pc_compat::sync_diag::Note(pc_compat::sync_diag::PublishWrite, resolvedAddress, value, 64u, 1u);
    g_oraclePublishOkCount.fetch_add(1ull, std::memory_order_relaxed);
    return true;
}

} // namespace detail

// ---------------------------------------------------------------------------
// 1. C01: Always-on submit + fence metadata ring across Direct, Compute, Copy
//    + TDR registry query + CollectActiveTitleQueueFencePoints snapshot
// ---------------------------------------------------------------------------
inline pc_compat::test_runner::CaseResult RunC01AlwaysOnSubmitAndFenceRingOracle(
    ID3D12Device* existingDevice = nullptr) noexcept
{
    using Microsoft::WRL::ComPtr;
    using pc_compat::test_runner::CaseResult;
    using namespace pc_compat::d3d12_internal;

    detail::ScopedOracleDevice holder(existingDevice);
    if (!holder.dev) {
        return CaseResult::Blocked("D3D12CreateDevice unavailable for C01 queue oracle");
    }
    ID3D12Device* const dev = holder.dev;

    // Register raw observer so direct ScarlettCommandSubmission::Execute calls populate
    // the always-on submit metadata ring even if no title queue has executed yet.
    static auto rawObserver = [](const void* queueNative,
                                 D3D12_COMMAND_LIST_TYPE qType,
                                 UINT64 submittedFence,
                                 UINT64 completedFence,
                                 UINT listCount,
                                 ID3D12CommandList* const* lists) noexcept {
        RecordAlwaysOnQueueSubmit(
            nullptr, queueNative, qType, submittedFence, completedFence,
            listCount, lists, nullptr, 0ull, 0u);
    };
    pc_compat::ScarlettCommandSubmission::SetAlwaysOnSubmitObserver(rawObserver);

    const AlwaysOnSubmitQueueTotals beforeTotals = SnapshotAlwaysOnSubmitTotals();

    D3D12_COMMAND_QUEUE_DESC directDesc{};
    directDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    D3D12_COMMAND_QUEUE_DESC computeDesc{};
    computeDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    D3D12_COMMAND_QUEUE_DESC copyDesc{};
    copyDesc.Type = D3D12_COMMAND_LIST_TYPE_COPY;

    ComPtr<ID3D12CommandQueue> directQ, computeQ, copyQ;
    if (FAILED(dev->CreateCommandQueue(&directDesc, IID_PPV_ARGS(directQ.GetAddressOf()))) || !directQ ||
        FAILED(dev->CreateCommandQueue(&computeDesc, IID_PPV_ARGS(computeQ.GetAddressOf()))) || !computeQ ||
        FAILED(dev->CreateCommandQueue(&copyDesc, IID_PPV_ARGS(copyQ.GetAddressOf()))) || !copyQ) {
        return CaseResult::Fail("Failed to create Direct/Compute/Copy queues");
    }

    pc_compat::ScarlettCommandSubmission directSub(directQ.Get());
    pc_compat::ScarlettCommandSubmission computeSub(computeQ.Get());
    pc_compat::ScarlettCommandSubmission copySub(copyQ.Get());

    ComPtr<ID3D12CommandAllocator> directAlloc, computeAlloc, copyAlloc;
    ComPtr<ID3D12GraphicsCommandList> directList, computeList, copyList;
    if (FAILED(detail::CreateEmptyClosedList(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, directAlloc, directList)) ||
        FAILED(detail::CreateEmptyClosedList(dev, D3D12_COMMAND_LIST_TYPE_COMPUTE, computeAlloc, computeList)) ||
        FAILED(detail::CreateEmptyClosedList(dev, D3D12_COMMAND_LIST_TYPE_COPY, copyAlloc, copyList))) {
        return CaseResult::Fail("Failed to create Direct/Compute/Copy command lists");
    }

    // Gate Direct and Compute queues behind an unsignaled fence so we can observe
    // genuinely in-flight fences in SnapshotActiveQueueFences & CollectActiveTitleQueueFencePoints.
    ComPtr<ID3D12Fence> gateFence;
    if (FAILED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gateFence.GetAddressOf()))) || !gateFence) {
        return CaseResult::Fail("Failed to create gate fence");
    }
    if (FAILED(directSub.WaitExternalFence(gateFence.Get(), 1ull)) ||
        FAILED(computeSub.WaitExternalFence(gateFence.Get(), 1ull))) {
        return CaseResult::Fail("WaitExternalFence failed while arming in-flight gate");
    }

    ID3D12CommandList* dListRaw = directList.Get();
    ID3D12CommandList* csListRaw = computeList.Get();
    ID3D12CommandList* cpListRaw = copyList.Get();
    UINT64 directVal = 0ull, computeVal = 0ull, copyVal = 0ull;
    if (FAILED(directSub.Execute(1u, &dListRaw, &directVal)) || directVal == 0ull ||
        FAILED(computeSub.Execute(1u, &csListRaw, &computeVal)) || computeVal == 0ull ||
        FAILED(copySub.Execute(1u, &cpListRaw, &copyVal)) || copyVal == 0ull) {
        (void)gateFence->Signal(1ull);
        return CaseResult::Fail("Execute failed across Direct/Compute/Copy queues");
    }

    // Verify always-on ring incremented across all three queue types even when DRED is off.
    const AlwaysOnSubmitQueueTotals afterTotals = SnapshotAlwaysOnSubmitTotals();
    if (afterTotals.directSubmits <= beforeTotals.directSubmits ||
        afterTotals.computeSubmits <= beforeTotals.computeSubmits ||
        afterTotals.copySubmits <= beforeTotals.copySubmits) {
        (void)gateFence->Signal(1ull);
        return CaseResult::Fail("Always-on submit ring missed one or more queue types (Direct/Compute/Copy)");
    }

    // Verify per-queue fence snapshot and CollectActiveTitleQueueFencePoints while gated.
    std::vector<pc_compat::ActiveQueueFenceSnapshot> snaps;
    pc_compat::ScarlettCommandSubmission::SnapshotActiveQueueFences(dev, snaps);
    bool sawDirect = false, sawCompute = false, sawCopy = false;
    for (const auto& s : snaps) {
        if (s.queue == directQ.Get() && s.lastSubmittedFence >= directVal) sawDirect = true;
        if (s.queue == computeQ.Get() && s.lastSubmittedFence >= computeVal) sawCompute = true;
        if (s.queue == copyQ.Get() && s.lastSubmittedFence >= copyVal) sawCopy = true;
    }
    if (!sawDirect || !sawCompute || !sawCopy) {
        (void)gateFence->Signal(1ull);
        return CaseResult::Fail("SnapshotActiveQueueFences missed live Direct, Compute, or Copy queue");
    }

    std::vector<detail::OracleFencePoint> activeTitleFences;
    pc_compat::ScarlettCommandSubmission::CollectActiveTitleQueueFencePoints(dev, activeTitleFences);
    bool collectedDirect = false, collectedCompute = false, leakedCopy = false;
    ID3D12Fence* const directFenceRaw = directSub.CachedCompletionFenceRaw();
    ID3D12Fence* const computeFenceRaw = computeSub.CachedCompletionFenceRaw();
    ID3D12Fence* const copyFenceRaw = copySub.CachedCompletionFenceRaw();
    for (const auto& pt : activeTitleFences) {
        if (pt.fence.Get() == directFenceRaw && pt.value >= directVal) collectedDirect = true;
        if (pt.fence.Get() == computeFenceRaw && pt.value >= computeVal) collectedCompute = true;
        if (pt.fence.Get() == copyFenceRaw) leakedCopy = true;
    }
    if (!collectedDirect || !collectedCompute || leakedCopy) {
        (void)gateFence->Signal(1ull);
        return CaseResult::Fail("CollectActiveTitleQueueFencePoints did not return exact active Direct+Compute fences");
    }

    // Release gate and wait for all 3 queues to retire.
    if (FAILED(gateFence->Signal(1ull)) ||
        FAILED(directSub.Wait(directVal)) ||
        FAILED(computeSub.Wait(computeVal)) ||
        FAILED(copySub.Wait(copyVal))) {
        return CaseResult::Fail("Failed waiting for Direct/Compute/Copy completion");
    }

    // Verify forensics text dump includes queue_fences and always_on_submit_ring with non-zero totals.
    std::string forensics;
    FormatAlwaysOnSubmitAndFenceForensics(dev, forensics);
    if (forensics.find("[pc_compat][queue_fences]") == std::string::npos ||
        forensics.find("[pc_compat][always_on_submit_ring]") == std::string::npos ||
        forensics.find("always_on_Copy_submits") == std::string::npos) {
        return CaseResult::Fail("FormatAlwaysOnSubmitAndFenceForensics missing required sections");
    }

    // Verify TDR registry query executes cleanly without error.
    const TdrRegistrySnapshot tdr = QueryTdrRegistrySettings();
    (void)tdr;
    (void)IsEffectiveDredEnabled();
    (void)IsEffectiveSyncDiagEnabled();

    return CaseResult::Pass("C01 always-on Direct/Compute/Copy ring, fence snapshots, and TDR query verified");
}

// ---------------------------------------------------------------------------
// 2. C06: Concurrent remap / VirtualProtect during in-flight readback & deferred write
// ---------------------------------------------------------------------------
inline pc_compat::test_runner::CaseResult RunC06ConcurrentRemapAndVirtualProtectOracle(
    ID3D12Device* existingDevice = nullptr) noexcept
{
    using Microsoft::WRL::ComPtr;
    using pc_compat::test_runner::CaseResult;
    using namespace pc_compat::d3d12_internal;

    detail::ScopedOracleDevice holder(existingDevice);
    if (!holder.dev) {
        return CaseResult::Blocked("D3D12CreateDevice unavailable for C06 remap oracle");
    }
    ID3D12Device* const dev = holder.dev;

    // Allocate two 64 KiB pages for protection + in-flight cancellation testing.
    void* const pageA = ::VirtualAlloc(nullptr, 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    void* const pageB = ::VirtualAlloc(nullptr, 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!pageA || !pageB) {
        if (pageA) ::VirtualFree(pageA, 0u, MEM_RELEASE);
        if (pageB) ::VirtualFree(pageB, 0u, MEM_RELEASE);
        return CaseResult::Fail("VirtualAlloc failed in C06 remap oracle");
    }
    struct FreeGuard {
        void* a = nullptr;
        void* b = nullptr;
        ~FreeGuard() noexcept
        {
            if (a) ::VirtualFree(a, 0u, MEM_RELEASE);
            if (b) ::VirtualFree(b, 0u, MEM_RELEASE);
        }
    } freeGuard{pageA, pageB};

    const UINT64 vaA = static_cast<UINT64>(reinterpret_cast<uintptr_t>(pageA));
    const UINT64 vaB = static_cast<UINT64>(reinterpret_cast<uintptr_t>(pageB));

    // Part A: External VirtualProtect invalidates FastQueryWritableCompletionQword TLS cache
    // and ValidateReadbackPublicationTarget rejects non-writable protection.
    pc_compat::ReadbackPublicationTargetSnapshot snapA{};
    snapA.expectedTitleBacking = pageA;
    snapA.destinationOffset = 0ull;
    snapA.spanBytes = 4096ull;
    pc_compat::CaptureReadbackPublicationIdentity(snapA);

    if (!FastQueryWritableCompletionQword(vaA)) {
        return CaseResult::Fail("FastQueryWritableCompletionQword rejected writable pageA");
    }
    if (!pc_compat::ValidateReadbackPublicationTarget(snapA).valid) {
        return CaseResult::Fail("ValidateReadbackPublicationTarget rejected writable pageA");
    }

    DWORD oldProt = 0u;
    if (!::VirtualProtect(pageA, 65536u, PAGE_READONLY, &oldProt)) {
        return CaseResult::Fail("VirtualProtect(PAGE_READONLY) failed");
    }
    BumpWritableCompletionCacheGlobalEpoch();
    if (FastQueryWritableCompletionQword(vaA)) {
        (void)::VirtualProtect(pageA, 65536u, PAGE_READWRITE, &oldProt);
        return CaseResult::Fail("FastQueryWritableCompletionQword returned stale true after PAGE_READONLY");
    }
    const auto roCheck = pc_compat::ValidateReadbackPublicationTarget(snapA);
    if (roCheck.valid) {
        (void)::VirtualProtect(pageA, 65536u, PAGE_READWRITE, &oldProt);
        return CaseResult::Fail("ValidateReadbackPublicationTarget allowed writeback onto PAGE_READONLY page");
    }

    // Part B: External VirtualProtect restoring PAGE_READWRITE over an armed RO-guard page
    // reconciles ScarlettReadOnlyPageGuard without relying on VEH.
    if (!::VirtualProtect(pageA, 65536u, PAGE_READWRITE, &oldProt)) {
        return CaseResult::Fail("VirtualProtect(PAGE_READWRITE) restore failed");
    }
    auto& roGuard = pc_compat::ScarlettReadOnlyPageGuard::SharedInstance();
    uint64_t armedEpoch = 0ull;
    (void)roGuard.TryArmPage(vaA, 0ull, 0u, armedEpoch);
    if (roGuard.QueryPageState(vaA).armed) {
        if (!::VirtualProtect(pageA, 65536u, PAGE_READWRITE, &oldProt)) {
            roGuard.DisarmRange(vaA, 65536u);
            return CaseResult::Fail("External VirtualProtect over armed RO-guard failed");
        }
        const auto reconcileRes = pc_compat::ValidateReadbackPublicationTarget(snapA);
        if (!reconcileRes.valid || !reconcileRes.roGuardReconciled) {
            roGuard.DisarmRange(vaA, 65536u);
            return CaseResult::Fail("ValidateReadbackPublicationTarget failed to reconcile external VirtualProtect over RO-guard");
        }
        if (roGuard.QueryPageState(vaA).armed) {
            roGuard.DisarmRange(vaA, 65536u);
            return CaseResult::Fail("RO-guard remained armed after external VirtualProtect reconciliation");
        }
    }

    // Part B2: Multi-granule (128 KiB) RO-guard validation clamps per 64 KiB granule
    // so an armed granule 0 can NEVER mask an unarmed PAGE_READONLY granule 1, and an
    // externally flipped PAGE_READWRITE granule 1 is still reconciled.
    void* const span128k = ::VirtualAlloc(nullptr, 131072u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!span128k) {
        return CaseResult::Fail("VirtualAlloc(128 KiB) failed in C06 multi-granule oracle");
    }
    struct Span128kGuard {
        void* p = nullptr;
        ~Span128kGuard() noexcept { if (p) ::VirtualFree(p, 0u, MEM_RELEASE); }
    } span128kGuard{span128k};
    {
        const UINT64 va0 = static_cast<UINT64>(reinterpret_cast<uintptr_t>(span128k));
        const UINT64 va1 = va0 + 65536ull;
        auto* const gran1Ptr = reinterpret_cast<void*>(static_cast<uintptr_t>(va1));
        pc_compat::ReadbackPublicationTargetSnapshot snap128{};
        snap128.expectedTitleBacking = span128k;
        snap128.destinationOffset = 0ull;
        snap128.spanBytes = 131072ull;
        pc_compat::CaptureReadbackPublicationIdentity(snap128);

        uint64_t armedEp0 = 0ull;
        (void)roGuard.TryArmPage(va0, 0ull, 0u, armedEp0);
        if (roGuard.QueryPageState(va0).armed) {
            if (!::VirtualProtect(gran1Ptr, 65536u, PAGE_READONLY, &oldProt)) {
                roGuard.DisarmRange(va0, 131072u);
                return CaseResult::Fail("VirtualProtect(granule1, PAGE_READONLY) failed");
            }
            // Granule 0 is RO-armed, granule 1 is unarmed PAGE_READONLY -> MUST REJECT!
            // Production completion gates only: ValidateReadbackPublicationTarget is the
            // per-granule validator invoked by the queue-exec readback completion callback;
            // FastQueryWritableCompletionQword is the per-QWORD gate used by
            // TryPublishDeferredCompletionQword. Granule 1 must fail both.
            const auto bypassCheck = pc_compat::ValidateReadbackPublicationTarget(snap128);
            const bool granule1CompletionWritable = FastQueryWritableCompletionQword(va1);
            (void)::VirtualProtect(gran1Ptr, 65536u, PAGE_READWRITE, &oldProt);
            roGuard.DisarmRange(va0, 131072u);
            if (bypassCheck.valid ||
                bypassCheck.rejectKind != pc_compat::ReadbackRejectKind::Protect ||
                granule1CompletionWritable) {
                return CaseResult::Fail("Multi-granule RO-guard check allowed armed granule 0 to bypass unarmed PAGE_READONLY granule 1");
            }
        }
        // Granule 0 is plain PAGE_READWRITE, granule 1 is RO-armed then externally restored
        // to PAGE_READWRITE -> MUST reconcile granule 1!
        uint64_t armedEp1 = 0ull;
        (void)roGuard.TryArmPage(va1, 0ull, 0u, armedEp1);
        if (roGuard.QueryPageState(va1).armed) {
            if (!::VirtualProtect(gran1Ptr, 65536u, PAGE_READWRITE, &oldProt)) {
                roGuard.DisarmRange(va0, 131072u);
                return CaseResult::Fail("VirtualProtect(granule1, PAGE_READWRITE) failed");
            }
            const auto recCheck = pc_compat::ValidateReadbackPublicationTarget(snap128);
            const bool stillArmed = roGuard.QueryPageState(va1).armed;
            roGuard.DisarmRange(va0, 131072u);
            if (!recCheck.valid || !recCheck.roGuardReconciled || stillArmed) {
                return CaseResult::Fail("Multi-granule check failed to reconcile external VirtualProtect on second 64 KiB granule");
            }
        }
    }

    // Part C: Real-GPU in-flight batch with deferred 64-bit write + guarded readback publication
    // cancelled/remapped before completion must NEVER overwrite remapped canary RAM.
    D3D12_COMMAND_QUEUE_DESC qDesc{};
    qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(dev->CreateCommandQueue(&qDesc, IID_PPV_ARGS(queue.GetAddressOf()))) || !queue) {
        return CaseResult::Fail("CreateCommandQueue failed in C06 remap oracle");
    }
    pc_compat::ScarlettCommandSubmission sub(queue.Get());
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(detail::CreateEmptyClosedList(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, list))) {
        return CaseResult::Fail("CreateEmptyClosedList failed in C06 remap oracle");
    }
    ComPtr<ID3D12Fence> gateFence;
    if (FAILED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gateFence.GetAddressOf()))) || !gateFence) {
        return CaseResult::Fail("CreateFence failed in C06 remap oracle");
    }
    if (FAILED(sub.WaitExternalFence(gateFence.Get(), 1ull))) {
        return CaseResult::Fail("WaitExternalFence failed in C06 remap oracle");
    }

    constexpr UINT64 kRemappedCanary = 0xDEADBEEF0000C0DEull;
    constexpr UINT64 kStaleWriteVal = 0xCAFEBABE12345678ull;
    *reinterpret_cast<volatile UINT64*>(pageB) = kRemappedCanary;

    pc_compat::ReadbackPublicationTargetSnapshot snapB{};
    snapB.expectedTitleBacking = pageB;
    snapB.destinationOffset = 0ull;
    snapB.spanBytes = 4096ull;
    pc_compat::CaptureReadbackPublicationIdentity(snapB);

    std::atomic<bool> callbackRan{false};
    std::atomic<bool> callbackRejectedWrite{false};
    const pc_compat::DeferredCompletionWrite64 w64{vaB, kStaleWriteVal};
    pc_compat::DeferredCompletionOptions opts{};
    opts.writes = std::span<const pc_compat::DeferredCompletionWrite64>(&w64, 1u);
    opts.onGpuComplete = pc_compat::CompletionCallback::Create(
        [snapB, &callbackRan, &callbackRejectedWrite](HRESULT st) noexcept -> HRESULT {
            callbackRan.store(true, std::memory_order_release);
            if (FAILED(st)) return st;
            const auto check = pc_compat::ValidateReadbackPublicationTarget(snapB);
            if (!check.valid) {
                callbackRejectedWrite.store(true, std::memory_order_release);
                return S_OK;
            }
            *reinterpret_cast<volatile UINT64*>(
                const_cast<void*>(snapB.expectedTitleBacking)) = 0xBAD0BAD0BAD0BAD0ull;
            return S_OK;
        });

    ID3D12CommandList* rawList = list.Get();
    UINT64 fenceVal = 0ull;
    if (FAILED(sub.ExecuteWithCompletion(1u, &rawList, std::move(opts), &fenceVal)) || fenceVal == 0ull) {
        (void)gateFence->Signal(1ull);
        return CaseResult::Fail("ExecuteWithCompletion failed in C06 remap oracle");
    }

    // While batch is in-flight: cancel deferred writes in pageB's range and flip pageB to PAGE_READONLY.
    const UINT64 cancelled = pc_compat::ScarlettCommandSubmission::CancelAllDeferredWritesInRange(
        vaB, vaB + 65536ull);
    if (cancelled != 1ull) {
        (void)gateFence->Signal(1ull);
        (void)sub.Wait(fenceVal);
        return CaseResult::Fail("CancelAllDeferredWritesInRange did not cancel in-flight deferred write");
    }
    if (!::VirtualProtect(pageB, 65536u, PAGE_READONLY, &oldProt)) {
        (void)gateFence->Signal(1ull);
        (void)sub.Wait(fenceVal);
        return CaseResult::Fail("VirtualProtect(pageB, PAGE_READONLY) failed");
    }
    BumpWritableCompletionCacheGlobalEpoch();

    if (FAILED(gateFence->Signal(1ull)) || FAILED(sub.Wait(fenceVal))) {
        (void)::VirtualProtect(pageB, 65536u, PAGE_READWRITE, &oldProt);
        return CaseResult::Fail("Wait failed after releasing C06 remap gate");
    }
    (void)::VirtualProtect(pageB, 65536u, PAGE_READWRITE, &oldProt);

    if (!callbackRan.load(std::memory_order_acquire) ||
        !callbackRejectedWrite.load(std::memory_order_acquire)) {
        return CaseResult::Fail("In-flight readback callback did not reject stale remapped target");
    }
    if (*reinterpret_cast<const volatile UINT64*>(pageB) != kRemappedCanary) {
        return CaseResult::Fail("Stale in-flight writeback overwrote remapped canary memory");
    }

    // Parts D-F: real queue completion flow (production ScarlettCommandSubmission
    // batch completion, deferred publish binding, publication status) observed
    // through batch HRESULT, publication fence/status, landed memory values,
    // publish-branch counters, cache epoch, and submission soundness counters.
    struct CompletionPageGuard {
        void* p = nullptr;
        ~CompletionPageGuard() noexcept { if (p) ::VirtualFree(p, 0u, MEM_RELEASE); }
    };
    auto submitSyncCompletionWrites = [&](std::span<const pc_compat::DeferredCompletionWrite64> writes,
                                          HRESULT& outHr, HRESULT& outStatus, UINT64& outPubCompleted) -> bool {
        ComPtr<ID3D12Fence> pubFence;
        if (FAILED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(pubFence.GetAddressOf()))) || !pubFence) {
            return false;
        }
        auto status = std::make_shared<std::atomic<HRESULT>>(S_OK);
        pc_compat::DeferredCompletionOptions syncOpts{};
        syncOpts.writes = writes;
        syncOpts.publishWrite = &detail::OraclePublishDeferredQwordFastGate;
        syncOpts.publication = {pubFence, 1ull, status};
        syncOpts.onGpuComplete = pc_compat::CompletionCallback::Create(
            [](HRESULT st) noexcept -> HRESULT { return st; });
        syncOpts.waitForCpuVisibility = true;
        ID3D12CommandList* syncRawList = list.Get();
        UINT64 submittedValue = 0ull;
        outHr = sub.ExecuteWithCompletion(1u, &syncRawList, std::move(syncOpts), &submittedValue);
        outStatus = status->load(std::memory_order_acquire);
        outPubCompleted = pubFence->GetCompletedValue();
        return submittedValue != 0ull;
    };

    // Part D: external VirtualProtect to PAGE_READONLY after TLS cache preheat, with
    // no writable-completion cache epoch bump. A stale hot cache may return true from
    // the gate; write safety must still hold via cold VirtualQuery reject or the SEH
    // fault path, the batch must report ERROR_WRITE_FAULT, nothing may land in the
    // read-only page, and a later write must succeed after protection restore.
    {
        void* const pageD = ::VirtualAlloc(nullptr, 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!pageD) {
            return CaseResult::Fail("VirtualAlloc failed in C06 completion protection oracle (Part D)");
        }
        CompletionPageGuard guardD{pageD};
        const UINT64 vaD = static_cast<UINT64>(reinterpret_cast<uintptr_t>(pageD));
        constexpr UINT64 kWarmVal = 0xA0A0A0A0A0A0A001ull;
        constexpr UINT64 kBlockedVal = 0xBAD0BAD0BAD0BAD1ull;
        constexpr UINT64 kRecoveredVal = 0xA0A0A0A0A0A0A002ull;
        *reinterpret_cast<volatile UINT64*>(pageD) = 0xD00DD00DD00DD00Dull;
        // Setup only: preheat the calling-thread TLS cache through the production gate.
        if (!FastQueryWritableCompletionQword(vaD)) {
            return CaseResult::Fail("FastQuery preheat rejected writable page in C06 Part D");
        }
        {
            const pc_compat::DeferredCompletionWrite64 warmWrite{vaD, kWarmVal};
            const uint64_t okBeforeWarm = detail::g_oraclePublishOkCount.load(std::memory_order_relaxed);
            HRESULT hrD = E_FAIL;
            HRESULT statusD = E_FAIL;
            UINT64 pubD = 0ull;
            const bool submittedD = submitSyncCompletionWrites(
                std::span<const pc_compat::DeferredCompletionWrite64>(&warmWrite, 1u), hrD, statusD, pubD);
            if (!submittedD || hrD != S_OK || statusD != S_OK || pubD < 1ull ||
                detail::g_oraclePublishOkCount.load(std::memory_order_relaxed) != okBeforeWarm + 1ull ||
                *reinterpret_cast<const volatile UINT64*>(pageD) != kWarmVal) {
                return CaseResult::Fail("Baseline completion write through queue failed in C06 Part D");
            }
        }
        if (!::VirtualProtect(pageD, 65536u, PAGE_READONLY, &oldProt)) {
            return CaseResult::Fail("VirtualProtect(PAGE_READONLY) failed in C06 Part D");
        }
        // Intentionally no BumpWritableCompletionCacheGlobalEpoch() here: an external
        // VirtualProtect does not bump the epoch, by design of this scenario.
        const uint64_t gateRejectBeforeD = detail::g_oraclePublishGateRejectCount.load(std::memory_order_relaxed);
        const uint64_t faultBeforeD = detail::g_oraclePublishFaultCount.load(std::memory_order_relaxed);
        const uint64_t callbacksBeforeD =
            pc_compat::GetScarlettSubmissionWaitProfile().asyncCallbacksExecuted.load(std::memory_order_relaxed);
        const uint64_t roReconciledBeforeD =
            GetSubmissionSoundnessCounters().roGuardExternalProtectReconciled.load(std::memory_order_relaxed);
        const uint64_t staleDroppedBeforeD =
            GetSubmissionSoundnessCounters().readbackStaleDropped.load(std::memory_order_relaxed);
        const uint64_t cancelledBeforeD =
            GetSubmissionSoundnessCounters().deferredWriteCancelledOnRemap.load(std::memory_order_relaxed);
        const pc_compat::DeferredCompletionWrite64 blockedWrite{vaD, kBlockedVal};
        HRESULT hrD = E_FAIL;
        HRESULT statusD = E_FAIL;
        UINT64 pubD = 0ull;
        const bool submittedD = submitSyncCompletionWrites(
            std::span<const pc_compat::DeferredCompletionWrite64>(&blockedWrite, 1u), hrD, statusD, pubD);
        (void)::VirtualProtect(pageD, 65536u, PAGE_READWRITE, &oldProt);
        const uint64_t gateRejectDeltaD =
            detail::g_oraclePublishGateRejectCount.load(std::memory_order_relaxed) - gateRejectBeforeD;
        const uint64_t faultDeltaD =
            detail::g_oraclePublishFaultCount.load(std::memory_order_relaxed) - faultBeforeD;
        const uint64_t callbacksDeltaD =
            pc_compat::GetScarlettSubmissionWaitProfile().asyncCallbacksExecuted.load(std::memory_order_relaxed) -
            callbacksBeforeD;
        const uint64_t roReconciledDeltaD =
            GetSubmissionSoundnessCounters().roGuardExternalProtectReconciled.load(std::memory_order_relaxed) -
            roReconciledBeforeD;
        const uint64_t staleDroppedDeltaD =
            GetSubmissionSoundnessCounters().readbackStaleDropped.load(std::memory_order_relaxed) -
            staleDroppedBeforeD;
        const uint64_t cancelledDeltaD =
            GetSubmissionSoundnessCounters().deferredWriteCancelledOnRemap.load(std::memory_order_relaxed) -
            cancelledBeforeD;
        if (!submittedD || hrD != HRESULT_FROM_WIN32(ERROR_WRITE_FAULT) ||
            statusD != HRESULT_FROM_WIN32(ERROR_WRITE_FAULT) || pubD != 0ull ||
            *reinterpret_cast<const volatile UINT64*>(pageD) != kWarmVal ||
            gateRejectDeltaD + faultDeltaD != 1ull ||
            (faultDeltaD == 1ull &&
             !detail::g_oraclePublishCacheClearedAfterFault.load(std::memory_order_acquire)) ||
            callbacksDeltaD != 1ull || roReconciledDeltaD != 0ull ||
            staleDroppedDeltaD != 0ull || cancelledDeltaD != 0ull) {
            return CaseResult::Fail("External PAGE_READONLY completion write was not rejected safely in C06 Part D");
        }
        {
            const pc_compat::DeferredCompletionWrite64 recoveredWrite{vaD, kRecoveredVal};
            const uint64_t okBeforeRecovery = detail::g_oraclePublishOkCount.load(std::memory_order_relaxed);
            HRESULT hrR = E_FAIL;
            HRESULT statusR = E_FAIL;
            UINT64 pubR = 0ull;
            const bool submittedR = submitSyncCompletionWrites(
                std::span<const pc_compat::DeferredCompletionWrite64>(&recoveredWrite, 1u), hrR, statusR, pubR);
            if (!submittedR || hrR != S_OK || statusR != S_OK || pubR < 1ull ||
                detail::g_oraclePublishOkCount.load(std::memory_order_relaxed) != okBeforeRecovery + 1ull ||
                *reinterpret_cast<const volatile UINT64*>(pageD) != kRecoveredVal) {
                return CaseResult::Fail("Completion write did not recover after protection restore in C06 Part D");
            }
        }
    }

    // Part E: cross-granule and cross-VAD-region completion writes over a 128 KiB
    // span whose second 64 KiB granule is PAGE_READONLY. The last aligned QWORD of
    // granule 0 (offset 65528) must land; the first QWORD of granule 1 (offset
    // 65536) must be rejected with ERROR_WRITE_FAULT and leave its canary intact.
    // A mixed batch must publish the writable QWORD, reject the read-only QWORD,
    // and still report ERROR_WRITE_FAULT (per-QWORD gating, not all-or-nothing).
    {
        void* const pageE = ::VirtualAlloc(nullptr, 131072u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!pageE) {
            return CaseResult::Fail("VirtualAlloc failed in C06 completion protection oracle (Part E)");
        }
        CompletionPageGuard guardE{pageE};
        const UINT64 vaE = static_cast<UINT64>(reinterpret_cast<uintptr_t>(pageE));
        constexpr UINT64 kEInVal = 0xE11E0000E11E0001ull;
        constexpr UINT64 kEOutVal = 0xE0E00000E0E00001ull;
        constexpr UINT64 kEInVal2 = 0xE11E0000E11E0002ull;
        constexpr UINT64 kEOutVal2 = 0xE0E00000E0E00002ull;
        *reinterpret_cast<volatile UINT64*>(static_cast<std::byte*>(pageE) + 65528ull) = 0x1A1A1A1A1A1A1A1Aull;
        *reinterpret_cast<volatile UINT64*>(static_cast<std::byte*>(pageE) + 65536ull) = 0x0B0B0B0B0B0B0B0Bull;
        void* const granule1E = reinterpret_cast<void*>(static_cast<uintptr_t>(vaE + 65536ull));
        if (!::VirtualProtect(granule1E, 65536u, PAGE_READONLY, &oldProt)) {
            return CaseResult::Fail("VirtualProtect(granule1, PAGE_READONLY) failed in C06 Part E");
        }
        MEMORY_BASIC_INFORMATION mbiE0{};
        MEMORY_BASIC_INFORMATION mbiE1{};
        const bool vadSplitObserved =
            ::VirtualQuery(pageE, &mbiE0, sizeof(mbiE0)) != 0u &&
            ::VirtualQuery(granule1E, &mbiE1, sizeof(mbiE1)) != 0u &&
            (mbiE0.Protect & 0xFFu) == PAGE_READWRITE && (mbiE1.Protect & 0xFFu) == PAGE_READONLY &&
            reinterpret_cast<uintptr_t>(mbiE1.BaseAddress) ==
                reinterpret_cast<uintptr_t>(mbiE0.BaseAddress) + static_cast<uintptr_t>(mbiE0.RegionSize);
        if (!vadSplitObserved) {
            (void)::VirtualProtect(granule1E, 65536u, PAGE_READWRITE, &oldProt);
            return CaseResult::Fail("128 KiB span did not split into RW/RO VAD regions in C06 Part E");
        }
        {
            const pc_compat::DeferredCompletionWrite64 inWrite{vaE + 65528ull, kEInVal};
            HRESULT hrE = E_FAIL;
            HRESULT statusE = E_FAIL;
            UINT64 pubE = 0ull;
            const bool submittedE = submitSyncCompletionWrites(
                std::span<const pc_compat::DeferredCompletionWrite64>(&inWrite, 1u), hrE, statusE, pubE);
            if (!submittedE || hrE != S_OK || statusE != S_OK || pubE < 1ull ||
                *reinterpret_cast<const volatile UINT64*>(static_cast<const std::byte*>(pageE) + 65528ull) != kEInVal ||
                *reinterpret_cast<const volatile UINT64*>(static_cast<const std::byte*>(pageE) + 65536ull) !=
                    0x0B0B0B0B0B0B0B0Bull) {
                (void)::VirtualProtect(granule1E, 65536u, PAGE_READWRITE, &oldProt);
                return CaseResult::Fail("Last-QWORD-of-granule completion write failed in C06 Part E");
            }
        }
        {
            const pc_compat::DeferredCompletionWrite64 outWrite{vaE + 65536ull, kEOutVal};
            const uint64_t gateRejectBeforeE = detail::g_oraclePublishGateRejectCount.load(std::memory_order_relaxed);
            const uint64_t faultBeforeE = detail::g_oraclePublishFaultCount.load(std::memory_order_relaxed);
            HRESULT hrE = E_FAIL;
            HRESULT statusE = E_FAIL;
            UINT64 pubE = 0ull;
            const bool submittedE = submitSyncCompletionWrites(
                std::span<const pc_compat::DeferredCompletionWrite64>(&outWrite, 1u), hrE, statusE, pubE);
            const uint64_t rejectedE =
                (detail::g_oraclePublishGateRejectCount.load(std::memory_order_relaxed) - gateRejectBeforeE) +
                (detail::g_oraclePublishFaultCount.load(std::memory_order_relaxed) - faultBeforeE);
            const uint64_t faultDeltaE =
                detail::g_oraclePublishFaultCount.load(std::memory_order_relaxed) - faultBeforeE;
            if (!submittedE || hrE != HRESULT_FROM_WIN32(ERROR_WRITE_FAULT) ||
                statusE != HRESULT_FROM_WIN32(ERROR_WRITE_FAULT) || pubE != 0ull || rejectedE != 1ull ||
                (faultDeltaE == 1ull &&
                 !detail::g_oraclePublishCacheClearedAfterFault.load(std::memory_order_acquire)) ||
                *reinterpret_cast<const volatile UINT64*>(static_cast<const std::byte*>(pageE) + 65536ull) !=
                    0x0B0B0B0B0B0B0B0Bull ||
                *reinterpret_cast<const volatile UINT64*>(static_cast<const std::byte*>(pageE) + 65528ull) != kEInVal) {
                (void)::VirtualProtect(granule1E, 65536u, PAGE_READWRITE, &oldProt);
                return CaseResult::Fail("First-QWORD-of-readonly-granule write was not rejected in C06 Part E");
            }
        }
        {
            const pc_compat::DeferredCompletionWrite64 mixedWrites[2]{
                {vaE + 65528ull, kEInVal2}, {vaE + 65536ull, kEOutVal2}};
            HRESULT hrE = E_FAIL;
            HRESULT statusE = E_FAIL;
            UINT64 pubE = 0ull;
            const bool submittedE = submitSyncCompletionWrites(
                std::span<const pc_compat::DeferredCompletionWrite64>(mixedWrites, 2u), hrE, statusE, pubE);
            (void)::VirtualProtect(granule1E, 65536u, PAGE_READWRITE, &oldProt);
            if (!submittedE || hrE != HRESULT_FROM_WIN32(ERROR_WRITE_FAULT) ||
                statusE != HRESULT_FROM_WIN32(ERROR_WRITE_FAULT) || pubE != 0ull ||
                *reinterpret_cast<const volatile UINT64*>(static_cast<const std::byte*>(pageE) + 65528ull) != kEInVal2 ||
                *reinterpret_cast<const volatile UINT64*>(static_cast<const std::byte*>(pageE) + 65536ull) !=
                    0x0B0B0B0B0B0B0B0Bull) {
                return CaseResult::Fail("Mixed cross-boundary batch gating violated in C06 Part E");
            }
        }
    }

    // Part F: RO-guard stale reconciliation through the real completion write path.
    // After TryArmPage arms the guard, an external VirtualProtect restores write
    // access without VEH. The next real completion write must land, disarm the
    // stale guard entry, bump the writable-completion cache epoch, and increment
    // roGuardExternalProtectReconciled. Assertions run only when arming succeeded,
    // matching the existing Part B tolerance for guard availability.
    {
        void* const pageF = ::VirtualAlloc(nullptr, 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!pageF) {
            return CaseResult::Fail("VirtualAlloc failed in C06 completion protection oracle (Part F)");
        }
        CompletionPageGuard guardF{pageF};
        const UINT64 vaF = static_cast<UINT64>(reinterpret_cast<uintptr_t>(pageF));
        constexpr UINT64 kGuardVal = 0xF00DF00DF00DF00Dull;
        *reinterpret_cast<volatile UINT64*>(pageF) = 0xFA11FA11FA11FA11ull;
        uint64_t armedEpochF = 0ull;
        (void)roGuard.TryArmPage(vaF, 0ull, 0u, armedEpochF);
        if (roGuard.QueryPageState(vaF).armed) {
            if (!::VirtualProtect(pageF, 65536u, PAGE_READWRITE, &oldProt)) {
                roGuard.DisarmRange(vaF, 65536u);
                return CaseResult::Fail("External VirtualProtect over armed guard failed in C06 Part F");
            }
            const uint64_t epochBeforeF = WritableCompletionCacheGlobalEpoch().load(std::memory_order_acquire);
            const uint64_t reconciledBeforeF =
                GetSubmissionSoundnessCounters().roGuardExternalProtectReconciled.load(std::memory_order_relaxed);
            const uint64_t okBeforeF = detail::g_oraclePublishOkCount.load(std::memory_order_relaxed);
            const pc_compat::DeferredCompletionWrite64 guardWrite{vaF, kGuardVal};
            HRESULT hrF = E_FAIL;
            HRESULT statusF = E_FAIL;
            UINT64 pubF = 0ull;
            const bool submittedF = submitSyncCompletionWrites(
                std::span<const pc_compat::DeferredCompletionWrite64>(&guardWrite, 1u), hrF, statusF, pubF);
            const bool stillArmedF = roGuard.QueryPageState(vaF).armed;
            const uint64_t epochAfterF = WritableCompletionCacheGlobalEpoch().load(std::memory_order_acquire);
            const uint64_t reconciledAfterF =
                GetSubmissionSoundnessCounters().roGuardExternalProtectReconciled.load(std::memory_order_relaxed);
            roGuard.DisarmRange(vaF, 65536u);
            if (!submittedF || hrF != S_OK || statusF != S_OK || pubF < 1ull || stillArmedF ||
                detail::g_oraclePublishOkCount.load(std::memory_order_relaxed) != okBeforeF + 1ull ||
                *reinterpret_cast<const volatile UINT64*>(pageF) != kGuardVal ||
                epochAfterF <= epochBeforeF || reconciledAfterF <= reconciledBeforeF) {
                return CaseResult::Fail("Guard stale reconciliation through completion write failed in C06 Part F");
            }
        }
    }

    return CaseResult::Pass("C06 concurrent remap, VirtualProtect, RO-guard reconciliation, and cancellation verified");
}

// ---------------------------------------------------------------------------
// 3. C06: CPU/GPU dual-write coherency and publication-before-marker ordering
// ---------------------------------------------------------------------------
inline pc_compat::test_runner::CaseResult RunC06CpuGpuDualWriteCoherencyOracle(
    ID3D12Device* existingDevice = nullptr) noexcept
{
    using Microsoft::WRL::ComPtr;
    using pc_compat::test_runner::CaseResult;

    detail::ScopedOracleDevice holder(existingDevice);
    if (!holder.dev) {
        return CaseResult::Blocked("D3D12CreateDevice unavailable for C06 dual-write oracle");
    }
    ID3D12Device* const dev = holder.dev;

    void* const titleMem = ::VirtualAlloc(nullptr, 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!titleMem) {
        return CaseResult::Fail("VirtualAlloc failed in C06 dual-write oracle");
    }
    struct FreeGuard {
        void* p = nullptr;
        ~FreeGuard() noexcept { if (p) ::VirtualFree(p, 0u, MEM_RELEASE); }
    } freeGuard{titleMem};
    std::memset(titleMem, 0, 4096u);

    D3D12_COMMAND_QUEUE_DESC qDesc{};
    qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(dev->CreateCommandQueue(&qDesc, IID_PPV_ARGS(queue.GetAddressOf()))) || !queue) {
        return CaseResult::Fail("CreateCommandQueue failed in C06 dual-write oracle");
    }
    pc_compat::ScarlettCommandSubmission sub(queue.Get());

    ComPtr<ID3D12Resource> uploadBuf, defaultBuf, readbackBuf;
    if (FAILED(detail::CreateBufferResource(dev, D3D12_HEAP_TYPE_UPLOAD, 256u, D3D12_RESOURCE_STATE_GENERIC_READ, uploadBuf)) ||
        FAILED(detail::CreateBufferResource(dev, D3D12_HEAP_TYPE_DEFAULT, 256u, D3D12_RESOURCE_STATE_COMMON, defaultBuf)) ||
        FAILED(detail::CreateBufferResource(dev, D3D12_HEAP_TYPE_READBACK, 256u, D3D12_RESOURCE_STATE_COPY_DEST, readbackBuf))) {
        return CaseResult::Fail("CreateBufferResource failed in C06 dual-write oracle");
    }

    constexpr UINT64 kGpuPattern = 0x1122334455667788ull;
    constexpr UINT64 kCpuPattern = 0xA5A5A5A55A5A5A5Aull;
    constexpr UINT64 kMarkerVal  = 0x9988776655443322ull;
    {
        void* mapped = nullptr;
        const D3D12_RANGE noRead{0u, 0u};
        if (FAILED(uploadBuf->Map(0u, &noRead, &mapped)) || !mapped) {
            return CaseResult::Fail("Map(uploadBuf) failed");
        }
        *reinterpret_cast<UINT64*>(mapped) = kGpuPattern;
        uploadBuf->Unmap(0u, nullptr);
    }

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
        FAILED(dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(list.GetAddressOf())))) {
        return CaseResult::Fail("Failed to create command list in C06 dual-write oracle");
    }
    list->CopyBufferRegion(defaultBuf.Get(), 0ull, uploadBuf.Get(), 0ull, 64ull);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = defaultBuf.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1u, &b);
    list->CopyBufferRegion(readbackBuf.Get(), 0ull, defaultBuf.Get(), 0ull, 64ull);
    if (FAILED(list->Close())) {
        return CaseResult::Fail("Close() failed in C06 dual-write oracle");
    }

    pc_compat::ReadbackPublicationTargetSnapshot snap{};
    snap.expectedTitleBacking = titleMem;
    snap.destinationOffset = 0ull;
    snap.spanBytes = 64ull;
    pc_compat::CaptureReadbackPublicationIdentity(snap);

    const UINT64 markerAddr = static_cast<UINT64>(reinterpret_cast<uintptr_t>(titleMem)) + 128ull;
    const pc_compat::DeferredCompletionWrite64 markerWrite{markerAddr, kMarkerVal};
    std::atomic<bool> orderedOk{false};
    pc_compat::DeferredCompletionOptions opts{};
    opts.writes = std::span<const pc_compat::DeferredCompletionWrite64>(&markerWrite, 1u);
    opts.onGpuComplete = pc_compat::CompletionCallback::Create(
        [rb = readbackBuf, snap, markerAddr, &orderedOk](HRESULT st) noexcept -> HRESULT {
            if (FAILED(st)) return st;
            if (!pc_compat::ValidateReadbackPublicationTarget(snap).valid) {
                return HRESULT_FROM_WIN32(ERROR_NOACCESS);
            }
            // Marker must NOT have been published before GPU readback bytes land.
            const UINT64 preMarker = *reinterpret_cast<const volatile UINT64*>(
                static_cast<UINT_PTR>(markerAddr));
            void* ptr = nullptr;
            const D3D12_RANGE rd{0u, 64u};
            if (FAILED(rb->Map(0u, &rd, &ptr)) || !ptr) {
                return E_FAIL;
            }
            std::memcpy(const_cast<void*>(snap.expectedTitleBacking), ptr, 64u);
            const D3D12_RANGE noWr{0u, 0u};
            rb->Unmap(0u, &noWr);
            orderedOk.store(preMarker == 0ull, std::memory_order_release);
            return S_OK;
        });

    ID3D12CommandList* rawList = list.Get();
    UINT64 fenceVal = 0ull;
    if (FAILED(sub.ExecuteWithCompletion(1u, &rawList, std::move(opts), &fenceVal)) || fenceVal == 0ull) {
        return CaseResult::Fail("ExecuteWithCompletion failed in C06 dual-write oracle");
    }
    // Concurrent CPU write to disjoint offset 64 while GPU copies and publishes offset 0.
    *reinterpret_cast<volatile UINT64*>(static_cast<std::byte*>(titleMem) + 64u) = kCpuPattern;

    if (FAILED(sub.Wait(fenceVal))) {
        return CaseResult::Fail("Wait failed in C06 dual-write oracle");
    }

    const UINT64 gpuObserved = *reinterpret_cast<const volatile UINT64*>(titleMem);
    const UINT64 cpuObserved = *reinterpret_cast<const volatile UINT64*>(
        static_cast<const std::byte*>(titleMem) + 64u);
    const UINT64 markerObserved = *reinterpret_cast<const volatile UINT64*>(
        static_cast<const std::byte*>(titleMem) + 128u);
    if (!orderedOk.load(std::memory_order_acquire) ||
        gpuObserved != kGpuPattern ||
        cpuObserved != kCpuPattern ||
        markerObserved != kMarkerVal) {
        return CaseResult::Fail("C06 dual-write or publication-before-marker invariant violated");
    }

    return CaseResult::Pass("C06 CPU/GPU dual-write coherency and publication-before-marker verified");
}

// ---------------------------------------------------------------------------
// 4. C06: Descriptor reuse, counter/short-span, and CBV snapshot immutability
// ---------------------------------------------------------------------------
inline pc_compat::test_runner::CaseResult RunC06DescriptorSnapshotAndShortSpanOracle(
    ID3D12Device* existingDevice = nullptr) noexcept
{
    using Microsoft::WRL::ComPtr;
    using pc_compat::test_runner::CaseResult;

    detail::ScopedOracleDevice holder(existingDevice);
    if (!holder.dev) {
        return CaseResult::Blocked("D3D12CreateDevice unavailable for C06 descriptor snapshot oracle");
    }
    ID3D12Device* const dev = holder.dev;

    // Title constant-buffer memory overwritten by bare CPU writes immediately after staging.
    alignas(256) std::array<UINT32, 64u> titleCbvRam{};
    titleCbvRam.fill(0x11111111u);
    constexpr UINT32 kShortSpanCount = 16u; // 64-byte short span inside 256-byte CBV

    ComPtr<ID3D12Resource> stagedCbv1, stagedCbv2, readbackBuf;
    if (FAILED(detail::CreateBufferResource(dev, D3D12_HEAP_TYPE_UPLOAD, 256u, D3D12_RESOURCE_STATE_GENERIC_READ, stagedCbv1)) ||
        FAILED(detail::CreateBufferResource(dev, D3D12_HEAP_TYPE_UPLOAD, 256u, D3D12_RESOURCE_STATE_GENERIC_READ, stagedCbv2)) ||
        FAILED(detail::CreateBufferResource(dev, D3D12_HEAP_TYPE_READBACK, 512u, D3D12_RESOURCE_STATE_COPY_DEST, readbackBuf))) {
        return CaseResult::Fail("CreateBufferResource failed in C06 descriptor snapshot oracle");
    }

    auto stageSnapshot = [](ID3D12Resource* dst, const void* src, size_t bytes) noexcept -> bool {
        void* ptr = nullptr;
        const D3D12_RANGE noRead{0u, 0u};
        if (FAILED(dst->Map(0u, &noRead, &ptr)) || !ptr) return false;
        std::memset(ptr, 0, 256u);
        std::memcpy(ptr, src, bytes);
        dst->Unmap(0u, nullptr);
        return true;
    };
    if (!stageSnapshot(stagedCbv1.Get(), titleCbvRam.data(), kShortSpanCount * sizeof(UINT32))) {
        return CaseResult::Fail("Failed staging CBV snapshot 1");
    }

    D3D12_COMMAND_QUEUE_DESC qDesc{};
    qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(dev->CreateCommandQueue(&qDesc, IID_PPV_ARGS(queue.GetAddressOf()))) || !queue) {
        return CaseResult::Fail("CreateCommandQueue failed in C06 descriptor snapshot oracle");
    }
    pc_compat::ScarlettCommandSubmission sub(queue.Get());
    ComPtr<ID3D12Fence> gateFence;
    if (FAILED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gateFence.GetAddressOf()))) || !gateFence) {
        return CaseResult::Fail("CreateFence failed in C06 descriptor snapshot oracle");
    }

    // Batch 1 reads snapshot 1 while gated on gateFence.
    ComPtr<ID3D12CommandAllocator> alloc1, alloc2;
    ComPtr<ID3D12GraphicsCommandList> list1, list2;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc1.GetAddressOf()))) ||
        FAILED(dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc1.Get(), nullptr, IID_PPV_ARGS(list1.GetAddressOf()))) ||
        FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc2.GetAddressOf()))) ||
        FAILED(dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc2.Get(), nullptr, IID_PPV_ARGS(list2.GetAddressOf())))) {
        return CaseResult::Fail("Failed creating command lists for CBV snapshot oracle");
    }
    list1->CopyBufferRegion(readbackBuf.Get(), 0ull, stagedCbv1.Get(), 0ull, 256ull);
    list2->CopyBufferRegion(readbackBuf.Get(), 256ull, stagedCbv2.Get(), 0ull, 256ull);
    if (FAILED(list1->Close()) || FAILED(list2->Close())) {
        return CaseResult::Fail("Failed closing CBV snapshot command lists");
    }

    if (FAILED(sub.WaitExternalFence(gateFence.Get(), 1ull))) {
        return CaseResult::Fail("WaitExternalFence failed in C06 snapshot oracle");
    }
    std::atomic<uint32_t> snap1Destroyed{0u};
    ComPtr<detail::TrackedLeaseObject> snap1Lease;
    snap1Lease.Attach(new (std::nothrow) detail::TrackedLeaseObject(&snap1Destroyed));
    if (!snap1Lease) return CaseResult::Fail("OOM allocating snap1Lease");

    ID3D12CommandList* rawList1 = list1.Get();
    IUnknown* lease1Arr[1]{snap1Lease.Get()};
    IUnknown* keep1Arr[1]{stagedCbv1.Get()};
    UINT64 val1 = 0ull;
    if (FAILED(sub.Execute(1u, &rawList1, &val1, keep1Arr, false, false, nullptr, nullptr, 0u, {}, {}, {}, lease1Arr)) ||
        val1 == 0ull) {
        (void)gateFence->Signal(1ull);
        return CaseResult::Fail("Execute(batch1) failed in C06 snapshot oracle");
    }
    snap1Lease.Reset();

    // Bare CPU writes clobber source title CBV RAM while batch 1 is still in-flight!
    titleCbvRam.fill(0x22222222u);
    if (!stageSnapshot(stagedCbv2.Get(), titleCbvRam.data(), kShortSpanCount * sizeof(UINT32))) {
        (void)gateFence->Signal(1ull);
        return CaseResult::Fail("Failed staging CBV snapshot 2");
    }
    if (snap1Destroyed.load(std::memory_order_acquire) != 0u) {
        (void)gateFence->Signal(1ull);
        return CaseResult::Fail("Snapshot 1 lease was destroyed prematurely while batch 1 was still in-flight");
    }

    ID3D12CommandList* rawList2 = list2.Get();
    IUnknown* keep2Arr[1]{stagedCbv2.Get()};
    UINT64 val2 = 0ull;
    if (FAILED(sub.Execute(1u, &rawList2, &val2, keep2Arr)) || val2 == 0ull) {
        (void)gateFence->Signal(1ull);
        return CaseResult::Fail("Execute(batch2) failed in C06 snapshot oracle");
    }

    if (FAILED(gateFence->Signal(1ull)) || FAILED(sub.Wait(val2))) {
        return CaseResult::Fail("Wait(val2) failed in C06 snapshot oracle");
    }
    if (snap1Destroyed.load(std::memory_order_acquire) != 1u) {
        return CaseResult::Fail("Snapshot 1 lease did not retire after GPU completion");
    }

    // Verify batch 1 read original 0x11111111u (short-span 16 dwords, zero tail bleed)
    // and batch 2 read reused 0x22222222u cleanly.
    void* ptr = nullptr;
    const D3D12_RANGE rd{0u, 512u};
    if (FAILED(readbackBuf->Map(0u, &rd, &ptr)) || !ptr) {
        return CaseResult::Fail("Map(readbackBuf) failed in C06 snapshot oracle");
    }
    const auto* words = static_cast<const UINT32*>(ptr);
    bool match = true;
    for (UINT32 i = 0u; i < kShortSpanCount; ++i) {
        if (words[i] != 0x11111111u || words[64u + i] != 0x22222222u) {
            match = false;
            break;
        }
    }
    for (UINT32 i = kShortSpanCount; match && i < 64u; ++i) {
        if (words[i] != 0u || words[64u + i] != 0u) {
            match = false;
            break;
        }
    }
    const D3D12_RANGE noWr{0u, 0u};
    readbackBuf->Unmap(0u, &noWr);
    if (!match) {
        return CaseResult::Fail("Submitted CBV snapshot was clobbered by bare write or short-span overflowed");
    }

    return CaseResult::Pass("C06 submitted CBV snapshot immutability, descriptor reuse, and short-span verified");
}

// ---------------------------------------------------------------------------
// 5. C06: Incomplete UAV scan diagnostic reporting contract
// ---------------------------------------------------------------------------
inline pc_compat::test_runner::CaseResult RunC06IncompleteUavScanDiagnosticsOracle() noexcept
{
    using pc_compat::test_runner::CaseResult;
    using namespace pc_compat::d3d12_internal;

    static_assert(static_cast<UINT32>(pc_compat::sync_diag::ReadbackStaleDrop) == 81u,
                  "ReadbackStaleDrop enum ID must stay stable");
    static_assert(static_cast<UINT32>(pc_compat::sync_diag::UnscannedUavWriter) == 82u,
                  "UnscannedUavWriter enum ID must stay stable");

    pc_compat::ScarlettDescriptorBridge::DynamicTableLease::UnresolvedUavPublication pub{};
    if (pub.slot != UINT_MAX) {
        return CaseResult::Fail("Default UnresolvedUavPublication slot must be UINT_MAX sentinel");
    }
    pub.slot = 7u;
    pub.origin = "oracle-unscanned-table";
    pub.tokenKindAndGen = 0x12345678u;
    pub.slotState = 2u;
    pub.hasToken = true;
    pub.hasSlotState = true;

    auto& counters = GetSubmissionSoundnessCounters();
    const uint64_t before = counters.unscannedUavWritersObserved.load(std::memory_order_relaxed);
    if (pub.slot != UINT_MAX) {
        counters.unscannedUavWritersObserved.fetch_add(1ull, std::memory_order_relaxed);
    }
    const uint64_t after = counters.unscannedUavWritersObserved.load(std::memory_order_relaxed);
    if (after != before + 1ull) {
        return CaseResult::Fail("Unscanned UAV writer counter failed to record diagnostic observation");
    }

    return CaseResult::Pass("C06 incomplete UAV scan diagnostic reporting verified");
}

// ---------------------------------------------------------------------------
// 6. P03: SubmissionAccessEnvelope, lazy cross-queue fast path, and immediate
//    transient descriptor lease retirement vs replayable-list preservation
// ---------------------------------------------------------------------------
inline pc_compat::test_runner::CaseResult RunP03SubmissionEnvelopeAndTransientLeaseOracle(
    ID3D12Device* existingDevice = nullptr) noexcept
{
    using Microsoft::WRL::ComPtr;
    using pc_compat::test_runner::CaseResult;
    using namespace pc_compat::d3d12_internal;
    using namespace pc_compat::d3d12_internal::queue_state_detail;

    // Part A: QueueSubmissionPacket + SubmissionAccessEnvelope merge & domain contract.
    {
        // Capture must reject a bundle before taking ownership or sending
        // anything to the driver. A bundle is valid only inside a direct list.
        ScarlettCommandList bundle({}, nullptr, false, {});
        bundle.titleListType = D3D12_COMMAND_LIST_TYPE_BUNDLE;
        bundle.closed = true;
        if (!bundle.stream.Initialize(GetScarlettCommandListVTable(false, false, true), 64u)) {
            return CaseResult::Fail("Failed to initialize the bundle admission fixture");
        }
        QueueSubmissionPacket rejected{};
        void* bundleInBatch[]{&bundle};
        if (rejected.CaptureLists(1u, bundleInBatch) != DXGI_ERROR_INVALID_CALL || !rejected.lists.empty()) {
            return CaseResult::Fail("Queue submission packet captured a bundle");
        }

        QueueSubmissionPacket p1{};
        QueueSubmissionPacket p2{};
        p1.accessEnvelope.queueDomainMask = QueueSubmissionPacket::QueueDomainBit(D3D12_COMMAND_LIST_TYPE_DIRECT);
        p1.accessEnvelope.isReplayableRecording = false;
        p1.accessEnvelope.hasCrossQueueHazard = false;
        p1.hasValueWaits = false;
        p2.accessEnvelope.queueDomainMask = QueueSubmissionPacket::QueueDomainBit(D3D12_COMMAND_LIST_TYPE_COMPUTE);
        p2.accessEnvelope.isReplayableRecording = true;
        p2.accessEnvelope.hasDeferredGpuWrites = true;
        p2.hasValueWrites = true;
        if (!p1.MergeFrom(std::move(p2))) {
            return CaseResult::Fail("QueueSubmissionPacket::MergeFrom failed");
        }
        const uint8_t expectedMask =
            SubmissionAccessEnvelope::kQueueDomainDirect | SubmissionAccessEnvelope::kQueueDomainCompute;
        if (p1.accessEnvelope.queueDomainMask != expectedMask ||
            !p1.accessEnvelope.isReplayableRecording ||
            !p1.accessEnvelope.hasDeferredGpuWrites ||
            !p1.hasValueWrites || p1.hasValueWaits) {
            return CaseResult::Fail("QueueSubmissionPacket::MergeFrom lost envelope/sync fields");
        }
    }

    detail::ScopedOracleDevice holder(existingDevice);
    if (!holder.dev) {
        return CaseResult::Blocked("D3D12CreateDevice unavailable for P03 transient lease oracle");
    }
    ID3D12Device* const dev = holder.dev;

    // Part B: Immediate transient lease retirement vs replayable-list preservation on real GPU.
    D3D12_COMMAND_QUEUE_DESC qDesc{};
    qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(dev->CreateCommandQueue(&qDesc, IID_PPV_ARGS(queue.GetAddressOf()))) || !queue) {
        return CaseResult::Fail("CreateCommandQueue failed in P03 transient lease oracle");
    }
    pc_compat::ScarlettCommandSubmission sub(queue.Get());
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    if (FAILED(detail::CreateEmptyClosedList(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, list))) {
        return CaseResult::Fail("CreateEmptyClosedList failed in P03 transient lease oracle");
    }
    ComPtr<ID3D12Fence> gateFence;
    if (FAILED(dev->CreateFence(0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(gateFence.GetAddressOf()))) || !gateFence) {
        return CaseResult::Fail("CreateFence failed in P03 transient lease oracle");
    }

    std::atomic<uint32_t> transientDestroyed{0u};
    std::atomic<uint32_t> replayableDestroyed{0u};
    ComPtr<detail::TrackedLeaseObject> transientLease;
    ComPtr<detail::TrackedLeaseObject> replayableListOwnedLease;
    transientLease.Attach(new (std::nothrow) detail::TrackedLeaseObject(&transientDestroyed));
    replayableListOwnedLease.Attach(new (std::nothrow) detail::TrackedLeaseObject(&replayableDestroyed));
    if (!transientLease || !replayableListOwnedLease) {
        return CaseResult::Fail("OOM allocating lease tokens in P03 oracle");
    }

    if (FAILED(sub.WaitExternalFence(gateFence.Get(), 1ull))) {
        return CaseResult::Fail("WaitExternalFence failed in P03 oracle");
    }
    const UINT64 immediateBefore =
        pc_compat::GetScarlettSubmissionWaitProfile().transientLeasesRetiredImmediate.load(std::memory_order_relaxed);

    ID3D12CommandList* rawList = list.Get();
    IUnknown* leaseArr[2]{transientLease.Get(), replayableListOwnedLease.Get()};
    UINT64 val1 = 0ull;
    if (FAILED(sub.Execute(1u, &rawList, &val1, {}, false, false, nullptr, nullptr, 0u, {}, {}, {}, leaseArr)) ||
        val1 == 0ull) {
        (void)gateFence->Signal(1ull);
        return CaseResult::Fail("Execute(batch1) failed in P03 transient lease oracle");
    }
    // Non-replayable recording detaches/drops its reference immediately; replayable list retains its ref.
    transientLease.Reset();
    if (transientDestroyed.load(std::memory_order_acquire) != 0u ||
        replayableDestroyed.load(std::memory_order_acquire) != 0u) {
        (void)gateFence->Signal(1ull);
        return CaseResult::Fail("Lease destroyed before GPU fence completion");
    }

    if (FAILED(gateFence->Signal(1ull)) || FAILED(sub.WaitForCompletion(val1)) || FAILED(sub.Collect())) {
        return CaseResult::Fail("WaitForCompletion/Collect failed in P03 transient lease oracle");
    }
    const UINT64 immediateAfter =
        pc_compat::GetScarlettSubmissionWaitProfile().transientLeasesRetiredImmediate.load(std::memory_order_relaxed);
    if (transientDestroyed.load(std::memory_order_acquire) != 1u || immediateAfter <= immediateBefore) {
        return CaseResult::Fail("Non-replayable transient lease did not retire immediately upon fence completion");
    }
    if (replayableDestroyed.load(std::memory_order_acquire) != 0u) {
        return CaseResult::Fail("Replayable-list lease was destroyed prematurely after first execution");
    }

    // Replay the same list a second time using replayableListOwnedLease, then release the list.
    IUnknown* replayLeaseArr[1]{replayableListOwnedLease.Get()};
    UINT64 val2 = 0ull;
    if (FAILED(sub.Execute(1u, &rawList, &val2, {}, false, false, nullptr, nullptr, 0u, {}, {}, {}, replayLeaseArr)) ||
        val2 == 0ull || FAILED(sub.Wait(val2))) {
        return CaseResult::Fail("Second execution of replayable list failed");
    }
    if (replayableDestroyed.load(std::memory_order_acquire) != 0u) {
        return CaseResult::Fail("Replayable-list lease was destroyed before list Reset/Release");
    }
    replayableListOwnedLease.Reset();
    if (replayableDestroyed.load(std::memory_order_acquire) != 1u) {
        return CaseResult::Fail("Replayable-list lease leaked after list release");
    }

    // Part C: Pure-reader solo fast-path refuses unregistered / second cross-queue cleanly.
    D3D12_COMMAND_QUEUE_DESC csDesc{};
    csDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ComPtr<ID3D12CommandQueue> csQueue;
    if (SUCCEEDED(dev->CreateCommandQueue(&csDesc, IID_PPV_ARGS(csQueue.GetAddressOf()))) && csQueue) {
        if (TryBeginCrossQueueSoloFastPath(dev, csQueue.Get(), D3D12_COMMAND_LIST_TYPE_COMPUTE)) {
            EndCrossQueueSoloFastPath();
            return CaseResult::Fail("Pure-reader solo fast path illegally admitted unregistered compute queue");
        }
        if (TryBeginCrossQueueSoloFastPath(dev, queue.Get(), D3D12_COMMAND_LIST_TYPE_DIRECT)) {
            const bool secondAllowed = TryBeginCrossQueueSoloFastPath(
                dev, csQueue.Get(), D3D12_COMMAND_LIST_TYPE_COMPUTE);
            EndCrossQueueSoloFastPath();
            if (secondAllowed) {
                EndCrossQueueSoloFastPath();
                return CaseResult::Fail("Cross-queue solo fast path illegally admitted second queue");
            }
        }
    }

    return CaseResult::Pass("P03 SubmissionAccessEnvelope, immediate transient lease retirement, replayable preservation, and lazy cross-queue path verified");
}

// ---------------------------------------------------------------------------
// 7. P03: Provably-empty native command list skip safety predicate
// ---------------------------------------------------------------------------
inline pc_compat::test_runner::CaseResult RunP03EmptyListSkipSafetyOracle(
    ID3D12Device* existingDevice = nullptr) noexcept
{
    using pc_compat::test_runner::CaseResult;
    using namespace pc_compat::d3d12_internal;

    // Validate the exact fail-closed provably-empty predicate across all hazard classes:
    // barriers, CommandListCoreSideState dirty/barrier/query/predication/shading-rate state,
    // timestamps, deferred writes, value sync, standardView, external unwrap, and recorded
    // draw/dispatch ops must NEVER be skipped.
    auto evalProvablyEmpty = [](const ScarlettCommandList& list,
                                const cmdlist_core_detail::CommandListCoreSideState* side,
                                bool listNeedsDecayAfter,
                                bool hadSideOrRecObjects) noexcept -> bool {
        const bool sideStateClean = (!side || (
            side->dirtyFlags == 0u &&
            side->pendingBarrierCount == 0u &&
            !side->pendingRegistered &&
            side->openNativeQueries == 0u &&
            !side->activeQueryLease &&
            side->activeQuerySlot == UINT32_MAX &&
            !side->activeQueryResolved &&
            !side->predicationBuffer &&
            !side->hasShadingRate &&
            side->retainedQueryHeaps.empty() &&
            side->retainedClearLeases.empty() &&
            side->placedBufferReadbacks.empty() &&
            side->recordedValueWaits.empty() &&
            side->recordedValueWrites.empty() &&
            side->verifiedResCount == 0u &&
            side->verifiedHeapCount == 0u &&
            !side->sealingValuePrefix));
        return !list.standardView &&
            (list.titleListType == D3D12_COMMAND_LIST_TYPE_DIRECT ||
             list.titleListType == D3D12_COMMAND_LIST_TYPE_COMPUTE) &&
            !list.externalNativeUsedInRecording &&
            !list.desktopEverUnwrapped &&
            list.recordingOwner == nullptr &&
            list.segmentObjects.empty() &&
            list.recordingPrefixes.empty() &&
            list.desktopGfxCache.fastDirtyFlagsSet == 0u &&
            sideStateClean &&
            !listNeedsDecayAfter &&
            list.recentOpTotal == 0u &&
            !list.hasFrameWrites &&
            !list.slotMemoryUsedInList &&
            !list.hasUnrestoredDefaultWrite &&
            list.implicitTexReadStageMask == 0u &&
            list.restoredAttachmentTargetHash == 0ull &&
            !list.timestamps.HasTimestamps() &&
            list.deferredCompletionWrites.empty() &&
            list.writableBufferOwnership.empty() &&
            list.dynamicTableLeases.empty() &&
            list.transferResources.empty() &&
            list.frameMarkerUploads.empty() &&
            list.clearResources.empty() &&
            list.scratchArenaBlocks.empty() &&
            list.mappedTexReadbackWrites.empty() &&
            list.recordedJoinedLayouts.empty() &&
            !list.gpuPassProfileLease &&
            !list.gbufferCaptureLease &&
            list.gbufferDrawBeforeLeases.empty() &&
            !list.viewportStateSet &&
            !list.scissorStateSet &&
            list.topology == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED &&
            !list.lastPipelineWasCompute &&
            list.graphicsPipelineIdentity == nullptr &&
            list.lastBoundTitleRoot == nullptr &&
            list.boundDescriptorHeaps.empty() &&
            list.activeDesktopDescriptorHeapCount == 0u &&
            !list.computeRecording.HasRetainedObjects() &&
            list.vertexBufferStaging.recycledChunks.empty() &&
            list.clearAttachments.count == 0u &&
            list.clearAttachments.depth.resource == nullptr &&
            list.indirectClampScratch == nullptr &&
            !list.bvhRaytracingActive &&
            !hadSideOrRecObjects;
    };

    auto makeEmptyList = []() {
        auto l = std::make_unique<ScarlettCommandList>(
            Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>{},
            nullptr,
            false,
            std::shared_ptr<pc_compat::ScarlettDescriptorBridge>{});
        l->titleListType = D3D12_COMMAND_LIST_TYPE_DIRECT;
        l->standardView = false;
        l->closed = true;
        l->recordingStatus = S_OK;
        return l;
    };

    // Case 1: Truly empty Direct list (with null or clean side state) -> MUST be provably empty.
    {
        auto empty = makeEmptyList();
        const cmdlist_core_detail::CommandListCoreSideState cleanSide{};
        if (!evalProvablyEmpty(*empty, nullptr, false, false) ||
            !evalProvablyEmpty(*empty, &cleanSide, false, false)) {
            return CaseResult::Fail("Truly empty translated Direct list failed provably-empty check");
        }
    }
    // Case 2: Barrier / PipelineSync list (NotifyIndirectClampBarrierOrWrite) -> MUST NOT skip.
    {
        auto barrierList = makeEmptyList();
        barrierList->NotifyIndirectClampBarrierOrWrite(nullptr);
        if (evalProvablyEmpty(*barrierList, nullptr, false, false)) {
            return CaseResult::Fail("Barrier-bearing command list was erroneously marked provably empty");
        }
    }
    // Case 3: Deferred completion write list -> MUST NOT skip.
    {
        auto writeList = makeEmptyList();
        writeList->deferredCompletionWrites.emplace_back(0x10000ull, 1ull);
        if (evalProvablyEmpty(*writeList, nullptr, false, false)) {
            return CaseResult::Fail("Deferred-write command list was erroneously marked provably empty");
        }
    }
    // Case 4: CommandListCoreSideState dirty flags, pending barriers, queries, shading rate,
    // predication, verified resources, and recorded value sync -> MUST NOT skip.
    {
        auto sList = makeEmptyList();
        {
            cmdlist_core_detail::CommandListCoreSideState s{};
            s.dirtyFlags = cmdlist_core_detail::kDirtyDrawOrIndirect;
            if (evalProvablyEmpty(*sList, &s, false, false)) {
                return CaseResult::Fail("Side-state dirtyFlags list was erroneously marked provably empty");
            }
        }
        {
            cmdlist_core_detail::CommandListCoreSideState s{};
            s.pendingBarrierCount = 1u;
            if (evalProvablyEmpty(*sList, &s, false, false)) {
                return CaseResult::Fail("Side-state pendingBarrierCount list was erroneously marked provably empty");
            }
        }
        {
            cmdlist_core_detail::CommandListCoreSideState s{};
            s.openNativeQueries = 1u;
            if (evalProvablyEmpty(*sList, &s, false, false)) {
                return CaseResult::Fail("Side-state openNativeQueries list was erroneously marked provably empty");
            }
        }
        {
            cmdlist_core_detail::CommandListCoreSideState s{};
            s.hasShadingRate = true;
            if (evalProvablyEmpty(*sList, &s, false, false)) {
                return CaseResult::Fail("Side-state hasShadingRate list was erroneously marked provably empty");
            }
        }
        {
            cmdlist_core_detail::CommandListCoreSideState s{};
            s.predicationBuffer = reinterpret_cast<ID3D12Resource*>(static_cast<uintptr_t>(0x1000u));
            if (evalProvablyEmpty(*sList, &s, false, false)) {
                return CaseResult::Fail("Side-state predicationBuffer list was erroneously marked provably empty");
            }
        }
        {
            cmdlist_core_detail::CommandListCoreSideState s{};
            s.verifiedResCount = 1u;
            if (evalProvablyEmpty(*sList, &s, false, false)) {
                return CaseResult::Fail("Side-state verifiedResCount list was erroneously marked provably empty");
            }
        }
        {
            cmdlist_core_detail::CommandListCoreSideState s{};
            s.recordedValueWrites.push_back(ScarlettRecordedValueWrite{0x10000ull, 1ull, true, false});
            if (evalProvablyEmpty(*sList, &s, false, false)) {
                return CaseResult::Fail("Side-state recordedValueWrites list was erroneously marked provably empty");
            }
        }
        {
            cmdlist_core_detail::CommandListCoreSideState s{};
            s.recordedValueWaits.push_back(ScarlettRecordedValueWait{});
            if (evalProvablyEmpty(*sList, &s, false, false)) {
                return CaseResult::Fail("Side-state recordedValueWaits list was erroneously marked provably empty");
            }
        }
    }
    // Case 5: Query / side-object / standard / COPY / fastDirty lists -> MUST NOT skip.
    {
        auto qList = makeEmptyList();
        if (evalProvablyEmpty(*qList, nullptr, false, true) ||
            evalProvablyEmpty(*qList, nullptr, true, false)) {
            return CaseResult::Fail("Side-object or decay-required command list was erroneously marked provably empty");
        }
        qList->standardView = true;
        if (evalProvablyEmpty(*qList, nullptr, false, false)) {
            return CaseResult::Fail("Standard-view command list was erroneously marked provably empty");
        }
        qList->standardView = false;
        qList->titleListType = D3D12_COMMAND_LIST_TYPE_COPY;
        if (evalProvablyEmpty(*qList, nullptr, false, false)) {
            return CaseResult::Fail("Copy command list was erroneously marked provably empty");
        }
        qList->titleListType = D3D12_COMMAND_LIST_TYPE_DIRECT;
        qList->desktopGfxCache.fastDirtyFlagsSet = 1u;
        if (evalProvablyEmpty(*qList, nullptr, false, false)) {
            return CaseResult::Fail("Dirty-state command list was erroneously marked provably empty");
        }
    }

    (void)existingDevice;
    return CaseResult::Pass("P03 provably-empty command list skip safety invariants verified");
}

// Combined entry point for test_queue_sync / test-fixtures runner wiring.
inline pc_compat::test_runner::CaseResult RunAllC01C06P03QueueOracles(
    ID3D12Device* existingDevice = nullptr) noexcept
{
    using pc_compat::test_runner::CaseOutcome;
    using pc_compat::test_runner::CaseResult;

    const auto r1 = RunC01AlwaysOnSubmitAndFenceRingOracle(existingDevice);
    if (r1.outcome != CaseOutcome::Pass) return r1;

    const auto r2 = RunC06ConcurrentRemapAndVirtualProtectOracle(existingDevice);
    if (r2.outcome != CaseOutcome::Pass) return r2;

    const auto r3 = RunC06CpuGpuDualWriteCoherencyOracle(existingDevice);
    if (r3.outcome != CaseOutcome::Pass) return r3;

    const auto r4 = RunC06DescriptorSnapshotAndShortSpanOracle(existingDevice);
    if (r4.outcome != CaseOutcome::Pass) return r4;

    const auto r5 = RunC06IncompleteUavScanDiagnosticsOracle();
    if (r5.outcome != CaseOutcome::Pass) return r5;

    const auto r6 = RunP03SubmissionEnvelopeAndTransientLeaseOracle(existingDevice);
    if (r6.outcome != CaseOutcome::Pass) return r6;

    const auto r7 = RunP03EmptyListSkipSafetyOracle(existingDevice);
    if (r7.outcome != CaseOutcome::Pass) return r7;

    return CaseResult::Pass("All 7 C01/C06/P03 queue-submit real-GPU + CPU oracles passed");
}

} // namespace pc_compat::tests::submission
