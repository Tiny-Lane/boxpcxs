#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "../../core/binding/binding_internal.h"
#include "../../core/binding/descriptor_table_scan.h"
#include "../../core/d3d12_xs_internal.h"
#include "../../core/uma/uma_access_summary.h"
#include "../../core/uma/uma_buffer_refresh.h"
#include "../../memory/scarlett_texture_readback.h"
#include "../../memory/scarlett_writable_buffer_tiles.h"
#include "../../memory/scarlett_writable_buffer_use.h"
#include "../../scarlett_descriptor_bridge.h"
#include "../../scarlett_gpu_written_tracker.h"
#include "../../scarlett_resource_proxy.h"
#include "../../scarlett_resource_registry.h"
#include "../../test_common_runner.h"
#include "../../translated/translated_runtime_helpers.h"
#include "../integration/uma_coherency_common.h"

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace pc_compat::tests::memory {

namespace p02_r09_detail {

using Microsoft::WRL::ComPtr;
using pc_compat::test_runner::CaseResult;

// Allocation/free core is the UMA-coherency ScopedVirtualMem above; this
// oracle's distinct fill (memset to 0xA5 on successful allocation) is retained.
struct ScopedVirtualMem final : pc_compat::uma_coherency_test::ScopedVirtualMem {
    bool Allocate(SIZE_T sizeBytes) noexcept
    {
        if (!pc_compat::uma_coherency_test::ScopedVirtualMem::Allocate(sizeBytes)) {
            return false;
        }
        std::memset(ptr, 0xA5, bytes);
        return true;
    }

    UINT64 Address() const noexcept
    {
        return static_cast<UINT64>(reinterpret_cast<uintptr_t>(ptr));
    }

    void Reset() noexcept { Release(); }

    ScopedVirtualMem() = default;
    ScopedVirtualMem(const ScopedVirtualMem&) = delete;
    ScopedVirtualMem& operator=(const ScopedVirtualMem&) = delete;
};

inline bool CreateDefaultTexture2D(
    ID3D12Device* device,
    UINT width,
    UINT height,
    ComPtr<ID3D12Resource>& outTex) noexcept
{
    outTex.Reset();
    if (!device || width == 0u || height == 0u) {
        return false;
    }
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1u;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    return SUCCEEDED(device->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(outTex.GetAddressOf()))) && outTex != nullptr;
}

} // namespace p02_r09_detail

// P02 Oracle:
// Verifies TableResourceAccessSummary-driven incremental UMA refresh:
//  1. O(1) zero-read skip (summaryZeroReadSkips) with empty SubmissionUmaPlan.
//  2. ResolvedBacking out-of-order span coalescing, GpuOwnedAliasPool O(1) skip,
//     per-list summaryDedupHits, and cross-list summaryPlanCache reuse.
//  3. Unresolved unprojected + projected buffer resolution against registry.
//  4. Fail-closed summaryFallbacks on hasDynamicOrUnresolvedSlot, truncated
//     coveredSlotCount, expired backingLifetimes, stale BufferMutationEpoch,
//     and stale mirrorRecordsVersion.
//  5. DeferredWriteDedupTls dedup + clean invalidation across ForgetUmaListRefs.
inline pc_compat::test_runner::CaseResult RunP02UmaSummaryRefreshOracle(ID3D12Device* device)
{
    using namespace pc_compat::d3d12_internal;
    using namespace p02_r09_detail;

    if (!device) {
        return CaseResult::Fail("P02 oracle requires a valid ID3D12Device");
    }

    constexpr SIZE_T kBufBytes = 64u * 1024u;
    ScopedVirtualMem memA;
    ScopedVirtualMem memB;
    ScopedVirtualMem memAlias;
    ScopedVirtualMem memProj;
    ScopedVirtualMem memExtra;
    if (!memA.Allocate(kBufBytes) || !memB.Allocate(kBufBytes) ||
        !memAlias.Allocate(kBufBytes) || !memProj.Allocate(kBufBytes) ||
        !memExtra.Allocate(kBufBytes)) {
        return CaseResult::Fail("VirtualAlloc failed for P02 oracle backing memory");
    }

    ComPtr<ID3D12Resource> bufA;
    ComPtr<ID3D12Resource> bufB;
    ComPtr<ID3D12Resource> bufAlias;
    ComPtr<ID3D12Resource> bufProj;
    ComPtr<ID3D12Resource> bufExtra;
    if (FAILED(pc_compat::translated_detail::CreateDefaultBuffer(device, kBufBytes, true, bufA)) ||
        FAILED(pc_compat::translated_detail::CreateDefaultBuffer(device, kBufBytes, false, bufB)) ||
        FAILED(pc_compat::translated_detail::CreateDefaultBuffer(device, kBufBytes, false, bufAlias)) ||
        FAILED(pc_compat::translated_detail::CreateDefaultBuffer(device, kBufBytes * 2u, false, bufProj)) ||
        FAILED(pc_compat::translated_detail::CreateDefaultBuffer(device, kBufBytes, false, bufExtra))) {
        return CaseResult::Fail("CreateCommittedResource failed for P02 oracle buffers");
    }

    auto registry = pc_compat::ScarlettResourceAddressRegistry::Create();
    if (!registry) {
        return CaseResult::Fail("ScarlettResourceAddressRegistry::Create failed");
    }
    auto regA = registry->Register(memA.Address(), kBufBytes, bufA.Get());
    auto regB = registry->Register(memB.Address(), kBufBytes, bufB.Get());
    auto regAlias = registry->Register(memAlias.Address(), kBufBytes, bufAlias.Get());
    constexpr UINT64 kProjNativeBase = 64ull * 1024ull;
    auto regProj = registry->RegisterProjectedBuffer(
        memProj.Address(), kBufBytes, bufProj.Get(), kProjNativeBase);
    if (!regA.Valid() || !regB.Valid() || !regAlias.Valid() || !regProj.Valid()) {
        return CaseResult::Fail("Registry buffer registration failed in P02 oracle");
    }

    pc_compat::ScarlettDescriptorBridge bridge(device, registry);
    bridge.SetCpuCopyMirrorEnabled(true);

    int listKeyStorage1 = 1;
    int listKeyStorage2 = 2;
    int listKeyStorage3 = 3;
    const void* const listKey1 = &listKeyStorage1;
    const void* const listKey2 = &listKeyStorage2;
    const void* const listKey3 = &listKeyStorage3;

    auto cleanupState = [&]() noexcept {
        ForgetUmaListRefs(listKey1);
        ForgetUmaListRefs(listKey2);
        ForgetUmaListRefs(listKey3);
        ForgetUmaRefreshedBuffer(bufA.Get());
        ForgetUmaRefreshedBuffer(bufB.Get());
        ForgetUmaRefreshedBuffer(bufAlias.Get());
        ForgetUmaRefreshedBuffer(bufProj.Get());
        ForgetUmaRefreshedBuffer(bufExtra.Get());
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(bufA.Get());
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(bufB.Get());
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(bufAlias.Get());
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(bufProj.Get());
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(bufExtra.Get());
    };
    cleanupState();
    struct ExitGuard {
        decltype(cleanupState)& fn;
        ~ExitGuard() noexcept { fn(); }
    } exitGuard{cleanupState};

    UmaBufferRefreshContext ctx1{};
    ctx1.device = device;
    ctx1.resourceRegistry = registry.get();
    ctx1.listKey = listKey1;
    ctx1.listIdentity = 8101ull;
    ctx1.listGeneration = 1ull;
    ctx1.listRecordingGeneration = 1ull;
    ctx1.deferGpuCopyToPrologue = true;
    ctx1.deferSyncToSubmit = true;

    const auto mirrorVer = bridge.ReadMirrorMetadataVersion();
    const UINT64 bufEpoch = registry->BufferMutationEpoch();
    const auto stOracleBegin = SnapshotUmaBufferRefreshStats();

    // Subtest 1: Zero-read summary skips in O(1).
    {
        TableResourceAccessSummary zeroSum{};
        zeroSum.summaryId = NextTableResourceAccessSummaryId();
        zeroSum.mirrorTopologyVersion = mirrorVer.topology;
        zeroSum.mirrorRecordsVersion = mirrorVer.records;
        zeroSum.mirrorHistoryVersion = mirrorVer.history;
        zeroSum.registryBufferMutationEpoch = bufEpoch;
        zeroSum.coveredSlotCount = 8u;
        zeroSum.bufferReadCount = 0u;

        const auto stBefore = SnapshotUmaBufferRefreshStats();
        UINT synced = 99u;
        if (!TryRefreshTableUmaBuffersFromSummary(ctx1, &bridge, &zeroSum, 4u, &synced) || synced != 0u) {
            return CaseResult::Fail("Zero-read summary did not succeed cleanly");
        }
        const auto stAfter = SnapshotUmaBufferRefreshStats();
        if (stAfter.summaryZeroReadSkips <= stBefore.summaryZeroReadSkips) {
            return CaseResult::Fail("Zero-read summary did not increment summaryZeroReadSkips");
        }
        SubmissionUmaPlan plan{};
        const UmaSubmittedListKey keys[] = {{listKey1, 8101ull, 1ull}};
        BuildSubmissionUmaPlan(device, keys, false, plan);
        if (!plan.entries.empty()) {
            return CaseResult::Fail("Zero-read summary unexpectedly populated SubmissionUmaPlan");
        }
    }

    // Subtest 2: ResolvedBacking out-of-order coalescing + GpuOwnedAliasPool skip +
    //            per-list summaryDedupHits + cross-list summaryPlanCache reuse.
    {
        auto liveSentinel = std::make_shared<int>(42);
        TableResourceAccessSummary resolvedSum{};
        resolvedSum.summaryId = NextTableResourceAccessSummaryId();
        resolvedSum.mirrorTopologyVersion = mirrorVer.topology;
        resolvedSum.mirrorRecordsVersion = mirrorVer.records;
        resolvedSum.mirrorHistoryVersion = mirrorVer.history;
        resolvedSum.registryBufferMutationEpoch = bufEpoch;
        resolvedSum.coveredSlotCount = 8u;
        resolvedSum.bufferReadCount = 4u;
        resolvedSum.backingLifetimes.push_back(liveSentinel);

        const uint16_t kResolvedRead =
            ResourceAccessFlagBits(ResourceAccessFlags::ReadSrv) |
            ResourceAccessFlagBits(ResourceAccessFlags::ResolvedBacking);

        BufferAccessEntry e0{};
        e0.nativeBuffer = bufA.Get();
        e0.bindingToken = regA.Token();
        e0.titleBaseAddr = memA.Address();
        e0.backingBytes = kBufBytes;
        e0.byteOffset = 0ull;
        e0.byteLength = 8192ull;
        e0.relativeSlot = 0u;
        e0.flags = kResolvedRead;

        BufferAccessEntry e1 = e0;
        e1.byteOffset = 16384ull;
        e1.byteLength = 8192ull;
        e1.relativeSlot = 1u;

        // Bridges e0 [0,8192) and e1 [16384,24576) while extending backwards past e1.begin!
        BufferAccessEntry e2 = e0;
        e2.byteOffset = 4096ull;
        e2.byteLength = 16384ull;
        e2.relativeSlot = 2u;

        BufferAccessEntry eAlias{};
        eAlias.nativeBuffer = bufAlias.Get();
        eAlias.bindingToken = regAlias.Token();
        eAlias.titleBaseAddr = memAlias.Address();
        eAlias.backingBytes = kBufBytes;
        eAlias.byteOffset = 0ull;
        eAlias.byteLength = 4096ull;
        eAlias.relativeSlot = 3u;
        eAlias.flags = static_cast<uint16_t>(
            kResolvedRead | ResourceAccessFlagBits(ResourceAccessFlags::GpuOwnedAliasPool));

        resolvedSum.bufferEntries = {e0, e1, e2, eAlias};

        const auto st0 = SnapshotUmaBufferRefreshStats();
        if (!TryRefreshTableUmaBuffersFromSummary(ctx1, &bridge, &resolvedSum, 4u)) {
            return CaseResult::Fail("ResolvedBacking summary first bind failed");
        }
        const auto st1 = SnapshotUmaBufferRefreshStats();
        if (st1.summaryFirstBinds <= st0.summaryFirstBinds) {
            return CaseResult::Fail("ResolvedBacking first bind did not increment summaryFirstBinds");
        }

        SubmissionUmaPlan plan1{};
        const UmaSubmittedListKey keys1[] = {{listKey1, 8101ull, 1ull}};
        BuildSubmissionUmaPlan(device, keys1, false, plan1);
        if (plan1.entries.size() != 1u ||
            plan1.entries[0].nativeBuffer != bufA.Get() ||
            plan1.entries[0].begin != 0ull ||
            plan1.entries[0].end != 24576ull) {
            return CaseResult::Fail(
                "ResolvedBacking coalescing or GpuOwnedAliasPool skip mismatch (entries=" +
                std::to_string(plan1.entries.size()) + ")");
        }

        // Second bind on same list must hit O(1) summaryDedupHits.
        if (!TryRefreshTableUmaBuffersFromSummary(ctx1, &bridge, &resolvedSum, 4u)) {
            return CaseResult::Fail("ResolvedBacking summary repeat bind failed");
        }
        const auto st2 = SnapshotUmaBufferRefreshStats();
        if (st2.summaryDedupHits <= st1.summaryDedupHits) {
            return CaseResult::Fail("Repeat bind on same list did not hit summaryDedupHits");
        }

        // First bind on second list reuses cross-list summaryPlanCache cleanly.
        UmaBufferRefreshContext ctx2 = ctx1;
        ctx2.listKey = listKey2;
        ctx2.listIdentity = 8102ull;
        if (!TryRefreshTableUmaBuffersFromSummary(ctx2, &bridge, &resolvedSum, 4u)) {
            return CaseResult::Fail("Cross-list summaryPlanCache reuse failed");
        }
        SubmissionUmaPlan plan2{};
        const UmaSubmittedListKey keys2[] = {{listKey2, 8102ull, 1ull}};
        BuildSubmissionUmaPlan(device, keys2, false, plan2);
        if (plan2.entries.size() != 1u ||
            plan2.entries[0].nativeBuffer != bufA.Get() ||
            plan2.entries[0].begin != 0ull ||
            plan2.entries[0].end != 24576ull) {
            return CaseResult::Fail("Cross-list summaryPlanCache produced mismatched plan");
        }
    }

    // Subtest 3: Unresolved unprojected + projected entries resolve via registry.
    {
        ForgetUmaListRefs(listKey2);
        UmaBufferRefreshContext ctx2 = ctx1;
        ctx2.listKey = listKey2;
        ctx2.listIdentity = 8102ull;
        ctx2.listGeneration = 2ull;
        ctx2.listRecordingGeneration = 2ull;

        TableResourceAccessSummary unresSum{};
        unresSum.summaryId = NextTableResourceAccessSummaryId();
        unresSum.mirrorTopologyVersion = mirrorVer.topology;
        unresSum.mirrorRecordsVersion = mirrorVer.records;
        unresSum.mirrorHistoryVersion = mirrorVer.history;
        unresSum.registryBufferMutationEpoch = 0ull; // Unresolved mode
        unresSum.coveredSlotCount = 4u;
        unresSum.bufferReadCount = 2u;

        BufferAccessEntry uUnproj{};
        uUnproj.nativeBuffer = bufB.Get();
        uUnproj.byteOffset = 4096ull;
        uUnproj.byteLength = 4096ull;
        uUnproj.relativeSlot = 0u;
        uUnproj.flags = ResourceAccessFlagBits(ResourceAccessFlags::ReadSrv);

        BufferAccessEntry uProj{};
        uProj.nativeBuffer = bufProj.Get();
        uProj.bindingToken = regProj.Token();
        uProj.titleBaseAddr = memProj.Address();
        uProj.byteOffset = 0ull;
        uProj.byteLength = 4096ull;
        uProj.relativeSlot = 1u;
        uProj.flags = static_cast<uint16_t>(
            ResourceAccessFlagBits(ResourceAccessFlags::ReadSrv) |
            ResourceAccessFlagBits(ResourceAccessFlags::ProjectedBuffer));

        unresSum.bufferEntries = {uUnproj, uProj};
        if (!TryRefreshTableUmaBuffersFromSummary(ctx2, &bridge, &unresSum, 2u)) {
            return CaseResult::Fail("Unresolved unprojected+projected summary failed");
        }
        SubmissionUmaPlan planUnres{};
        const UmaSubmittedListKey keys2[] = {{listKey2, 8102ull, 2ull}};
        BuildSubmissionUmaPlan(device, keys2, false, planUnres);
        bool sawB = false;
        bool sawProj = false;
        for (const auto& ent : planUnres.entries) {
            if (ent.nativeBuffer == bufB.Get() && ent.begin == 4096ull && ent.end == 8192ull) {
                sawB = true;
            }
            if (ent.nativeBuffer == bufProj.Get() && ent.begin == 0ull && ent.end == 4096ull) {
                sawProj = true;
            }
        }
        if (!sawB || !sawProj) {
            return CaseResult::Fail("Unresolved summary missed unprojected or projected buffer entry");
        }
    }

    // Subtest 4: Fail-closed summaryFallbacks checks & disjoint attribution buckets.
    {
        auto makeValidSummary = [&]() {
            TableResourceAccessSummary s{};
            s.summaryId = NextTableResourceAccessSummaryId();
            s.mirrorTopologyVersion = mirrorVer.topology;
            s.mirrorRecordsVersion = mirrorVer.records;
            s.mirrorHistoryVersion = mirrorVer.history;
            s.registryBufferMutationEpoch = bufEpoch;
            s.coveredSlotCount = 4u;
            s.bufferReadCount = 1u;
            BufferAccessEntry e{};
            e.nativeBuffer = bufA.Get();
            e.bindingToken = regA.Token();
            e.titleBaseAddr = memA.Address();
            e.backingBytes = kBufBytes;
            e.byteOffset = 0ull;
            e.byteLength = 4096ull;
            e.relativeSlot = 0u;
            e.flags = static_cast<uint16_t>(
                ResourceAccessFlagBits(ResourceAccessFlags::ReadSrv) |
                ResourceAccessFlagBits(ResourceAccessFlags::ResolvedBacking));
            s.bufferEntries.push_back(e);
            return s;
        };

        auto checkFallback = [&](const UmaBufferRefreshContext& testCtx,
                                 const TableResourceAccessSummary& s, UINT reqCount,
                                 const char* label,
                                 UINT64 UmaBufferRefreshStats::*bucketField) -> bool {
            const auto b = SnapshotUmaBufferRefreshStats();
            const bool handled = TryRefreshTableUmaBuffersFromSummary(testCtx, &bridge, &s, reqCount);
            const auto a = SnapshotUmaBufferRefreshStats();
            return !handled && (a.summaryFallbacks == b.summaryFallbacks + 1ull) &&
                   (a.*bucketField == b.*bucketField + 1ull) && label != nullptr;
        };

        // P02-B: non-buffer unresolved slots (hasDynamicOrUnresolvedSlot) must NOT poison
        // buffer-SRV refresh when hasUnresolvedBufferSrv is false; only hasUnresolvedBufferSrv
        // fails closed into summaryFbUnresolvedBufSrv.
        auto sDyn = makeValidSummary();
        sDyn.hasDynamicOrUnresolvedSlot = true;
        sDyn.hasUnresolvedBufferSrv = false;
        if (!TryRefreshTableUmaBuffersFromSummary(ctx1, &bridge, &sDyn, 4u)) {
            return CaseResult::Fail("Non-buffer hasDynamicOrUnresolvedSlot unexpectedly poisoned buffer-SRV refresh");
        }

        auto sUnresBuf = makeValidSummary();
        sUnresBuf.hasUnresolvedBufferSrv = true;
        if (!checkFallback(ctx1, sUnresBuf, 4u, "unresolved-buf-srv",
                           &UmaBufferRefreshStats::summaryFbUnresolvedBufSrv)) {
            return CaseResult::Fail("hasUnresolvedBufferSrv did not fail closed into summaryFbUnresolvedBufSrv");
        }

        auto sShort = makeValidSummary();
        if (!checkFallback(ctx1, sShort, 8u, "coveredSlotCount",
                           &UmaBufferRefreshStats::summaryFbRangeShort)) {
            return CaseResult::Fail("Insufficient coveredSlotCount did not fail closed");
        }

        auto sExpired = makeValidSummary();
        {
            auto doomed = std::make_shared<int>(7);
            sExpired.backingLifetimes.push_back(doomed);
        }
        if (!checkFallback(ctx1, sExpired, 4u, "expired-weak",
                           &UmaBufferRefreshStats::summaryFbBackingExpired)) {
            return CaseResult::Fail("Expired backingLifetimes weak_ptr did not fail closed into summaryFbBackingExpired");
        }

        auto sStaleMirror = makeValidSummary();
        sStaleMirror.mirrorRecordsVersion = mirrorVer.records + 1ull;
        if (!checkFallback(ctx1, sStaleMirror, 4u, "stale-mirror",
                           &UmaBufferRefreshStats::summaryFbMirrorEpoch)) {
            return CaseResult::Fail("Stale mirrorRecordsVersion did not fail closed");
        }

        // forceRescan -> summaryFbForcedRescan + attrPlanInvalidExternalWrite;
        // null resourceRegistry -> summaryFbInvalidContext.
        auto sForce = makeValidSummary();
        {
            UmaBufferRefreshContext ctxForce = ctx1;
            ctxForce.forceRescan = true;
            const auto stF0 = SnapshotUmaBufferRefreshStats();
            if (!checkFallback(ctxForce, sForce, 4u, "force-rescan",
                               &UmaBufferRefreshStats::summaryFbForcedRescan)) {
                return CaseResult::Fail("forceRescan did not fail closed into summaryFbForcedRescan");
            }
            const auto stF1 = SnapshotUmaBufferRefreshStats();
            if (stF1.attrPlanInvalidExternalWrite <= stF0.attrPlanInvalidExternalWrite) {
                return CaseResult::Fail("forceRescan summary fallback did not increment attrPlanInvalidExternalWrite");
            }
        }
        {
            UmaBufferRefreshContext ctxNoReg = ctx1;
            ctxNoReg.resourceRegistry = nullptr;
            if (!checkFallback(ctxNoReg, sForce, 4u, "null-registry",
                               &UmaBufferRefreshStats::summaryFbInvalidContext)) {
                return CaseResult::Fail("Null resourceRegistry did not fail closed into summaryFbInvalidContext");
            }
        }

        // RefreshScannedTableUmaBuffers must NOT pre-filter unresolved/short summaries,
        // so R128 summaryFallbacks and sub-buckets observe them on the table-scan path.
        {
            using Bridge = pc_compat::ScarlettDescriptorBridge;
            constexpr UINT kSlots = 8u;
            constexpr UINT kStride = static_cast<UINT>(sizeof(Bridge::CpuMirrorToken));
            ScopedVirtualMem heapMem;
            if (!heapMem.Allocate(SIZE_T{kSlots} * kStride)) {
                return CaseResult::Fail("VirtualAlloc failed for RefreshScannedTableUmaBuffers lease test");
            }
            auto* const tokPtr = static_cast<Bridge::CpuMirrorToken*>(heapMem.ptr);
            std::memset(tokPtr, 0, SIZE_T{kSlots} * kStride);
            const SIZE_T visBase = reinterpret_cast<SIZE_T>(tokPtr);

            Bridge::HeapOptions hOpts{};
            hOpts.xboxCpu = {visBase, kStride};
            hOpts.xboxGpu = {visBase, kStride};
            hOpts.mirrorXboxCpu = true;
            D3D12_DESCRIPTOR_HEAP_DESC hd{
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots,
                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
            std::unique_ptr<Bridge::Heap> visHeap;
            if (FAILED(bridge.CreateHeap(hd, hOpts, visHeap)) || !visHeap) {
                return CaseResult::Fail("CreateHeap failed for R128 RefreshScannedTableUmaBuffers test");
            }

            // Slot 0: bogus LazySrv token -> ResolveGpuTableForTranslated(..., requireFullSpan=false)
            // succeeds with hasUnresolvedBufferSrv == true on the lease summary.
            tokPtr[0].magic = Bridge::kCpuMirrorTokenMagic;
            tokPtr[0].kindAndGen = (1u << 4u) | Bridge::kCpuMirrorKindLazySrv;
            tokPtr[0].view.recordId = 0x7FFFFFFFu;
            tokPtr[0].view.encodedStride = 0u;
            tokPtr[0].view.contentHash = 0x12345678ull;

            D3D12_GPU_DESCRIPTOR_HANDLE dynGpu{};
            ComPtr<Bridge::DynamicTableLease> unresLease;
            if (FAILED(bridge.ResolveGpuTableForTranslated(
                    visBase, 1u, dynGpu, nullptr, nullptr, nullptr, &unresLease, /*requireFullSpan=*/false)) ||
                !unresLease || !unresLease->ResourceAccessSummary() ||
                !unresLease->ResourceAccessSummary()->hasUnresolvedBufferSrv) {
                return CaseResult::Fail("Failed to build lease with hasUnresolvedBufferSrv=true");
            }
            const auto stScanUnres0 = SnapshotUmaBufferRefreshStats();
            static_cast<void>(cmdlist_binding_detail::RefreshScannedTableUmaBuffers(
                ctx1, &bridge, visBase, 1u, nullptr, {},
                unresLease->ResourceAccessSummary().get(), unresLease.Get()));
            const auto stScanUnres1 = SnapshotUmaBufferRefreshStats();
            if (stScanUnres1.summaryFallbacks <= stScanUnres0.summaryFallbacks ||
                stScanUnres1.summaryFbUnresolvedBufSrv <= stScanUnres0.summaryFbUnresolvedBufSrv) {
                return CaseResult::Fail("RefreshScannedTableUmaBuffers masked summaryFbUnresolvedBufSrv");
            }

            // Slot 1: valid buffer SRV with coveredSlotCount=1 requested with refreshCount=4 -> summaryFbRangeShort.
            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
            srvDesc.Format = DXGI_FORMAT_R32_TYPELESS;
            srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srvDesc.Buffer.FirstElement = 0ull;
            srvDesc.Buffer.NumElements = static_cast<UINT>(kBufBytes / 4ull);
            srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            bridge.CreateShaderResourceView(bufA.Get(), &srvDesc, {visBase + kStride});

            ComPtr<Bridge::DynamicTableLease> shortLease;
            if (FAILED(bridge.ResolveGpuTableForTranslated(
                    visBase + kStride, 1u, dynGpu, nullptr, nullptr, nullptr, &shortLease)) ||
                !shortLease || !shortLease->ResourceAccessSummary() ||
                shortLease->ResourceAccessSummary()->coveredSlotCount != 1u) {
                return CaseResult::Fail("Failed to build 1-slot lease for summaryFbRangeShort test");
            }
            const auto stScanShort0 = SnapshotUmaBufferRefreshStats();
            static_cast<void>(cmdlist_binding_detail::RefreshScannedTableUmaBuffers(
                ctx1, &bridge, visBase + kStride, 4u, nullptr, {},
                shortLease->ResourceAccessSummary().get(), shortLease.Get()));
            const auto stScanShort1 = SnapshotUmaBufferRefreshStats();
            if (stScanShort1.summaryFallbacks <= stScanShort0.summaryFallbacks ||
                stScanShort1.summaryFbRangeShort <= stScanShort0.summaryFbRangeShort) {
                return CaseResult::Fail("RefreshScannedTableUmaBuffers masked summaryFbRangeShort");
            }
        }

        // P02-B: advancing BufferMutationEpoch via an unrelated buffer registration must
        // re-peek bufA live and succeed with zero fallback, while a stale/bogus projected
        // bindingToken fails closed into summaryFbBindingStale.
        auto sStaleReg = makeValidSummary();
        auto regExtra = registry->Register(memExtra.Address(), kBufBytes, bufExtra.Get());
        if (!regExtra.Valid()) {
            return CaseResult::Fail("Extra buffer registration failed");
        }
        {
            const auto b = SnapshotUmaBufferRefreshStats();
            const bool handled = TryRefreshTableUmaBuffersFromSummary(ctx1, &bridge, &sStaleReg, 4u);
            const auto a = SnapshotUmaBufferRefreshStats();
            if (!handled || a.summaryFallbacks != b.summaryFallbacks) {
                return CaseResult::Fail("Valid buffer under advanced BufferMutationEpoch failed to re-peek live");
            }
        }
        auto sBogusProj = makeValidSummary();
        sBogusProj.bufferEntries[0].bindingToken = 0xDEADBEEFull;
        sBogusProj.bufferEntries[0].flags = static_cast<uint16_t>(
            ResourceAccessFlagBits(ResourceAccessFlags::ReadSrv) |
            ResourceAccessFlagBits(ResourceAccessFlags::ProjectedBuffer) |
            ResourceAccessFlagBits(ResourceAccessFlags::ResolvedBacking));
        if (!checkFallback(ctx1, sBogusProj, 4u, "stale-proj-token",
                           &UmaBufferRefreshStats::summaryFbBindingStale)) {
            return CaseResult::Fail("Stale projected bindingToken under advanced BufferMutationEpoch did not fail closed into summaryFbBindingStale");
        }
    }

    // Subtest 5: DeferredWriteDedupTls dedup + ForgetUmaListRefs invalidation.
    {
        RecordListDeferredGpuWriteRange(device, listKey3, 8103ull, 1ull, bufA.Get(), 0ull, 4096ull);
        RecordListDeferredGpuWriteRange(device, listKey3, 8103ull, 1ull, bufA.Get(), 0ull, 4096ull);
        SubmissionUmaPlan pBefore{};
        const UmaSubmittedListKey keys3[] = {{listKey3, 8103ull, 1ull}};
        BuildSubmissionUmaPlan(device, keys3, false, pBefore);
        if (pBefore.gpuWrites.size() != 1u ||
            pBefore.gpuWrites[0].resource != bufA.Get() ||
            pBefore.gpuWrites[0].begin != 0ull ||
            pBefore.gpuWrites[0].end != 4096ull) {
            return CaseResult::Fail("DeferredWriteDedupTls initial gpuWrites mismatch");
        }

        ForgetUmaListRefs(listKey3);
        RecordListDeferredGpuWriteRange(device, listKey3, 8103ull, 1ull, bufA.Get(), 0ull, 4096ull);
        SubmissionUmaPlan pAfter{};
        BuildSubmissionUmaPlan(device, keys3, false, pAfter);
        if (pAfter.gpuWrites.size() != 1u ||
            pAfter.gpuWrites[0].resource != bufA.Get() ||
            pAfter.gpuWrites[0].begin != 0ull ||
            pAfter.gpuWrites[0].end != 4096ull) {
            return CaseResult::Fail("DeferredWriteDedupTls failed to invalidate on ForgetUmaListRefs");
        }
    }

    // Subtest 6: A02 3-way BufferMutationEpoch invalidation attribution & R128 bucket sum invariant.
    {
        ScopedVirtualMem memUnrel;
        ScopedVirtualMem memExtra2;
        if (!memUnrel.Allocate(kBufBytes) || !memExtra2.Allocate(kBufBytes)) {
            return CaseResult::Fail("VirtualAlloc failed for Subtest 6 buffers");
        }
        ComPtr<ID3D12Resource> bufUnrel;
        ComPtr<ID3D12Resource> bufExtra2;
        if (FAILED(pc_compat::translated_detail::CreateDefaultBuffer(device, kBufBytes, false, bufUnrel)) ||
            FAILED(pc_compat::translated_detail::CreateDefaultBuffer(device, kBufBytes, false, bufExtra2))) {
            return CaseResult::Fail("CreateDefaultBuffer failed for Subtest 6 buffers");
        }
        int listKeyStorage4 = 4;
        const void* const listKey4 = &listKeyStorage4;
        struct Subtest6Cleanup {
            const void* lk;
            ID3D12Resource* r1;
            ID3D12Resource* r2;
            ~Subtest6Cleanup() noexcept
            {
                ForgetUmaListRefs(lk);
                ForgetUmaRefreshedBuffer(r1);
                ForgetUmaRefreshedBuffer(r2);
                pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(r1);
                pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(r2);
            }
        } s6Clean{listKey4, bufUnrel.Get(), bufExtra2.Get()};

        UmaBufferRefreshContext ctx4 = ctx1;
        ctx4.listKey = listKey4;
        ctx4.listIdentity = 8104ull;
        ctx4.listGeneration = 1ull;
        ctx4.listRecordingGeneration = 1ull;

        const UINT64 curEp = registry->BufferMutationEpoch();
        TableResourceAccessSummary attrSum{};
        attrSum.summaryId = NextTableResourceAccessSummaryId();
        attrSum.mirrorTopologyVersion = mirrorVer.topology;
        attrSum.mirrorRecordsVersion = mirrorVer.records;
        attrSum.mirrorHistoryVersion = mirrorVer.history;
        attrSum.registryBufferMutationEpoch = curEp;
        attrSum.coveredSlotCount = 4u;
        attrSum.bufferReadCount = 2u;

        BufferAccessEntry eRegA{};
        eRegA.nativeBuffer = bufA.Get();
        eRegA.bindingToken = regA.Token();
        eRegA.titleBaseAddr = memA.Address();
        eRegA.backingBytes = kBufBytes;
        eRegA.byteOffset = 0ull;
        eRegA.byteLength = 4096ull;
        eRegA.relativeSlot = 0u;
        eRegA.flags = static_cast<uint16_t>(
            ResourceAccessFlagBits(ResourceAccessFlags::ReadSrv) |
            ResourceAccessFlagBits(ResourceAccessFlags::ResolvedBacking));

        BufferAccessEntry eUnreg2{};
        eUnreg2.nativeBuffer = bufExtra2.Get();
        eUnreg2.byteOffset = 0ull;
        eUnreg2.byteLength = 4096ull;
        eUnreg2.relativeSlot = 1u;
        eUnreg2.flags = static_cast<uint16_t>(
            ResourceAccessFlagBits(ResourceAccessFlags::ReadSrv) |
            ResourceAccessFlagBits(ResourceAccessFlags::UnregisteredAtCapture));

        attrSum.bufferEntries = {eRegA, eUnreg2};

        // Warm summaryPlanCache, summaryDedup, and CmdListBindingCache at curEp.
        if (!TryRefreshTableUmaBuffersFromSummary(ctx4, &bridge, &attrSum, 4u)) {
            return CaseResult::Fail("Subtest 6 initial summary bind failed");
        }

        // 6a: Intra-list cpuCopyMutationEpoch change (listGeneration !=, listRecordingGeneration ==)
        // must be attributed to attrDedupInvalidExternalWrite.
        {
            UmaBufferRefreshContext ctxExt = ctx4;
            ctxExt.listGeneration = 2ull;
            const auto b = SnapshotUmaBufferRefreshStats();
            if (!TryRefreshTableUmaBuffersFromSummary(ctxExt, &bridge, &attrSum, 4u)) {
                return CaseResult::Fail("Subtest 6a external-write summary bind failed");
            }
            const auto a = SnapshotUmaBufferRefreshStats();
            if (a.attrDedupInvalidExternalWrite <= b.attrDedupInvalidExternalWrite) {
                return CaseResult::Fail("Intra-list listGeneration bump did not increment attrDedupInvalidExternalWrite");
            }
            // Re-warm summaryDedup at listGeneration=1 for 6b.
            if (!TryRefreshTableUmaBuffersFromSummary(ctx4, &bridge, &attrSum, 4u)) {
                return CaseResult::Fail("Subtest 6a re-warm failed");
            }
        }

        // 6b: Unrelated buffer registration advances BufferMutationEpoch without changing
        // attrSum's bindings -> unrelated plan/dedup/listBind/repeeks/rescanBytes counters increment,
        // while local counters stay unchanged.
        auto regUnrel = registry->Register(memUnrel.Address(), kBufBytes, bufUnrel.Get());
        if (!regUnrel.Valid()) {
            return CaseResult::Fail("Subtest 6b unrelated buffer registration failed");
        }
        {
            const auto b = SnapshotUmaBufferRefreshStats();
            if (!TryRefreshTableUmaBuffersFromSummary(ctx4, &bridge, &attrSum, 4u)) {
                return CaseResult::Fail("Subtest 6b unrelated-epoch summary bind failed");
            }
            const auto a = SnapshotUmaBufferRefreshStats();
            if (a.attrPlanInvalidUnrelated <= b.attrPlanInvalidUnrelated ||
                a.attrDedupInvalidUnrelated <= b.attrDedupInvalidUnrelated ||
                a.attrListBindInvalidUnrelated <= b.attrListBindInvalidUnrelated ||
                a.attrRegRepeeksUnrelated <= b.attrRegRepeeksUnrelated ||
                a.attrUnrelatedRescanBytes < b.attrUnrelatedRescanBytes + 4096ull ||
                a.attrPlanInvalidLocal != b.attrPlanInvalidLocal ||
                a.attrDedupInvalidLocal != b.attrDedupInvalidLocal) {
                return CaseResult::Fail("Subtest 6b unrelated BufferMutationEpoch invalidation attribution mismatch");
            }
        }

        // 6c: Local buffer mutation (registering previously UnregisteredAtCapture bufExtra2)
        // changes rebuilt plan spans -> attrPlanInvalidLocal & attrDedupInvalidLocal increment.
        auto regExtra2 = registry->Register(memExtra2.Address(), kBufBytes, bufExtra2.Get());
        if (!regExtra2.Valid()) {
            return CaseResult::Fail("Subtest 6c local buffer registration failed");
        }
        {
            const auto b = SnapshotUmaBufferRefreshStats();
            if (!TryRefreshTableUmaBuffersFromSummary(ctx4, &bridge, &attrSum, 4u)) {
                return CaseResult::Fail("Subtest 6c local-mutation summary bind failed");
            }
            const auto a = SnapshotUmaBufferRefreshStats();
            if (a.attrPlanInvalidLocal <= b.attrPlanInvalidLocal ||
                a.attrDedupInvalidLocal <= b.attrDedupInvalidLocal) {
                return CaseResult::Fail("Subtest 6c local BufferMutationEpoch invalidation did not increment local counters");
            }
        }
    }

    // Subtest 7: SummaryPlanCache cross-epoch local proof (A02 first phase).
    // Unrelated registrations advance BufferMutationEpoch; a cached plan may
    // be reused only when every captured registration fact is re-proven.
    {
        ScopedVirtualMem memUnrel7;
        ScopedVirtualMem memNewA;
        ScopedVirtualMem memExtra3;
        if (!memUnrel7.Allocate(kBufBytes) || !memNewA.Allocate(kBufBytes) ||
            !memExtra3.Allocate(kBufBytes)) {
            return CaseResult::Fail("VirtualAlloc failed for Subtest 7 buffers");
        }
        ComPtr<ID3D12Resource> bufUnrel7;
        ComPtr<ID3D12Resource> bufExtra3;
        if (FAILED(pc_compat::translated_detail::CreateDefaultBuffer(device, kBufBytes, false, bufUnrel7)) ||
            FAILED(pc_compat::translated_detail::CreateDefaultBuffer(device, kBufBytes, false, bufExtra3))) {
            return CaseResult::Fail("CreateDefaultBuffer failed for Subtest 7 buffers");
        }
        int listKeyStorage7 = 7;
        const void* const listKey7 = &listKeyStorage7;
        struct Subtest7Cleanup {
            const void* lk;
            ID3D12Resource* r1;
            ID3D12Resource* r2;
            ~Subtest7Cleanup() noexcept
            {
                ForgetUmaListRefs(lk);
                ForgetUmaRefreshedBuffer(r1);
                ForgetUmaRefreshedBuffer(r2);
                pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(r1);
                pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(r2);
            }
        } s7Clean{listKey7, bufUnrel7.Get(), bufExtra3.Get()};

        UmaBufferRefreshContext ctx7 = ctx1;
        ctx7.listKey = listKey7;
        ctx7.listIdentity = 8107ull;
        ctx7.listGeneration = 1ull;
        ctx7.listRecordingGeneration = 1ull;

        TableResourceAccessSummary sumP{};
        sumP.summaryId = NextTableResourceAccessSummaryId();
        sumP.mirrorTopologyVersion = mirrorVer.topology;
        sumP.mirrorRecordsVersion = mirrorVer.records;
        sumP.mirrorHistoryVersion = mirrorVer.history;
        sumP.registryBufferMutationEpoch = registry->BufferMutationEpoch();
        sumP.coveredSlotCount = 4u;
        sumP.bufferReadCount = 1u;
        BufferAccessEntry eP{};
        eP.nativeBuffer = bufA.Get();
        eP.bindingToken = regA.Token();
        eP.titleBaseAddr = memA.Address();
        eP.backingBytes = kBufBytes;
        eP.byteOffset = 0ull;
        eP.byteLength = 4096ull;
        eP.relativeSlot = 0u;
        eP.flags = static_cast<uint16_t>(
            ResourceAccessFlagBits(ResourceAccessFlags::ReadSrv) |
            ResourceAccessFlagBits(ResourceAccessFlags::ResolvedBacking));
        sumP.bufferEntries = {eP};

        if (!TryRefreshTableUmaBuffersFromSummary(ctx7, &bridge, &sumP, 4u)) {
            return CaseResult::Fail("Subtest 7 warm summary bind failed");
        }
        auto regUnrel7 = registry->Register(memUnrel7.Address(), kBufBytes, bufUnrel7.Get());
        if (!regUnrel7.Valid()) {
            return CaseResult::Fail("Subtest 7 unrelated registration failed");
        }
        {
            const auto b = SnapshotUmaBufferRefreshStats();
            if (!TryRefreshTableUmaBuffersFromSummary(ctx7, &bridge, &sumP, 4u)) {
                return CaseResult::Fail("Subtest 7 cross-epoch summary bind failed");
            }
            const auto a = SnapshotUmaBufferRefreshStats();
            if (a.summaryPlanLocalProofHits <= b.summaryPlanLocalProofHits ||
                a.summaryPlanMisses != b.summaryPlanMisses) {
                return CaseResult::Fail("Subtest 7 cross-epoch plan reuse did not take the local-proof hit path");
            }
        }
        // Local change: a newer unprojected registration for bufA supersedes
        // the captured token, so the proof must fail and rebuild must win.
        auto regNewA = registry->Register(memNewA.Address(), kBufBytes, bufA.Get());
        if (!regNewA.Valid()) {
            return CaseResult::Fail("Subtest 7 replacement registration failed");
        }
        {
            const auto b = SnapshotUmaBufferRefreshStats();
            if (!TryRefreshTableUmaBuffersFromSummary(ctx7, &bridge, &sumP, 4u)) {
                return CaseResult::Fail("Subtest 7 local-change summary bind failed");
            }
            const auto a = SnapshotUmaBufferRefreshStats();
            if (a.summaryPlanLocalProofFailures <= b.summaryPlanLocalProofFailures ||
                a.summaryPlanLocalProofHits != b.summaryPlanLocalProofHits) {
                return CaseResult::Fail("Subtest 7 superseded token did not fail the local proof closed");
            }
        }
        // Negative dependency: an unregistered-at-capture entry disqualifies
        // cross-epoch reuse even when every resolved entry still matches.
        TableResourceAccessSummary sumN = sumP;
        sumN.summaryId = NextTableResourceAccessSummaryId();
        sumN.registryBufferMutationEpoch = registry->BufferMutationEpoch();
        sumN.bufferReadCount = 2u;
        BufferAccessEntry eNewA = eP;
        eNewA.bindingToken = regNewA.Token();
        eNewA.titleBaseAddr = memNewA.Address();
        BufferAccessEntry eUnreg3{};
        eUnreg3.nativeBuffer = bufExtra3.Get();
        eUnreg3.byteOffset = 0ull;
        eUnreg3.byteLength = 4096ull;
        eUnreg3.relativeSlot = 1u;
        eUnreg3.flags = static_cast<uint16_t>(
            ResourceAccessFlagBits(ResourceAccessFlags::ReadSrv) |
            ResourceAccessFlagBits(ResourceAccessFlags::UnregisteredAtCapture));
        sumN.bufferEntries = {eNewA, eUnreg3};
        if (!TryRefreshTableUmaBuffersFromSummary(ctx7, &bridge, &sumN, 4u)) {
            return CaseResult::Fail("Subtest 7 negative-dependency warm bind failed");
        }
        if (!registry->Register(memUnrel7.Address(), kBufBytes, bufUnrel7.Get()).Valid()) {
            return CaseResult::Fail("Subtest 7 second unrelated registration failed");
        }
        {
            const auto b = SnapshotUmaBufferRefreshStats();
            if (!TryRefreshTableUmaBuffersFromSummary(ctx7, &bridge, &sumN, 4u)) {
                return CaseResult::Fail("Subtest 7 negative-dependency summary bind failed");
            }
            const auto a = SnapshotUmaBufferRefreshStats();
            if (a.summaryPlanLocalProofDisqualified <= b.summaryPlanLocalProofDisqualified ||
                a.summaryPlanLocalProofHits != b.summaryPlanLocalProofHits) {
                return CaseResult::Fail("Subtest 7 unregistered entry did not disqualify cross-epoch plan reuse");
            }
        }
    }

    // Subtest 8: anchored SummaryDedup cross-epoch return (A02 second phase).
    // The dedup entry was written at the capture epoch, so the plan proof
    // also proves the deferred refs recorded at write time; without the
    // anchor only normal dispatch may reuse the proven plan.
    {
        ScopedVirtualMem memU8[3];
        ComPtr<ID3D12Resource> bufU8[3];
        for (auto& m : memU8) {
            if (!m.Allocate(kBufBytes)) {
                return CaseResult::Fail("VirtualAlloc failed for Subtest 8 buffers");
            }
        }
        for (auto& b : bufU8) {
            if (FAILED(pc_compat::translated_detail::CreateDefaultBuffer(device, kBufBytes, false, b))) {
                return CaseResult::Fail("CreateDefaultBuffer failed for Subtest 8 buffers");
            }
        }
        int listKeyStorage8 = 8;
        const void* const listKey8 = &listKeyStorage8;
        struct Subtest8Cleanup {
            const void* lk;
            ID3D12Resource* r[3];
            ~Subtest8Cleanup() noexcept
            {
                ForgetUmaListRefs(lk);
                for (ID3D12Resource* p : r) {
                    ForgetUmaRefreshedBuffer(p);
                    pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(p);
                }
            }
        } s8Clean{listKey8, {bufU8[0].Get(), bufU8[1].Get(), bufU8[2].Get()}};

        UmaBufferRefreshContext ctx8 = ctx1;
        ctx8.listKey = listKey8;
        ctx8.listIdentity = 8108ull;
        ctx8.listGeneration = 1ull;
        ctx8.listRecordingGeneration = 1ull;

        auto makeSumB = [&](UINT64 epoch) {
            TableResourceAccessSummary s{};
            s.summaryId = NextTableResourceAccessSummaryId();
            s.mirrorTopologyVersion = mirrorVer.topology;
            s.mirrorRecordsVersion = mirrorVer.records;
            s.mirrorHistoryVersion = mirrorVer.history;
            s.registryBufferMutationEpoch = epoch;
            s.coveredSlotCount = 4u;
            s.bufferReadCount = 1u;
            BufferAccessEntry e{};
            e.nativeBuffer = bufB.Get();
            e.bindingToken = regB.Token();
            e.titleBaseAddr = memB.Address();
            e.backingBytes = kBufBytes;
            e.byteOffset = 0ull;
            e.byteLength = 4096ull;
            e.relativeSlot = 0u;
            e.flags = static_cast<uint16_t>(
                ResourceAccessFlagBits(ResourceAccessFlags::ReadSrv) |
                ResourceAccessFlagBits(ResourceAccessFlags::ResolvedBacking));
            s.bufferEntries = {e};
            return s;
        };
        auto bumpEpoch = [&](int idx) {
            return registry->Register(memU8[idx].Address(), kBufBytes, bufU8[idx].Get()).Valid();
        };

        // 8a: anchored dedup return after an unrelated epoch bump.
        TableResourceAccessSummary sum8 = makeSumB(registry->BufferMutationEpoch());
        if (!TryRefreshTableUmaBuffersFromSummary(ctx8, &bridge, &sum8, 4u) || !bumpEpoch(0)) {
            return CaseResult::Fail("Subtest 8a warm bind or unrelated registration failed");
        }
        {
            const auto b = SnapshotUmaBufferRefreshStats();
            if (!TryRefreshTableUmaBuffersFromSummary(ctx8, &bridge, &sum8, 4u)) {
                return CaseResult::Fail("Subtest 8a anchored dedup bind failed");
            }
            const auto a = SnapshotUmaBufferRefreshStats();
            if (a.summaryDedupLocalProofHits <= b.summaryDedupLocalProofHits ||
                a.summaryDedupHits <= b.summaryDedupHits ||
                a.summaryFirstBinds != b.summaryFirstBinds) {
                return CaseResult::Fail("Subtest 8a did not take the anchored dedup return");
            }
            SubmissionUmaPlan plan8{};
            const UmaSubmittedListKey keys8[] = {{listKey8, 8108ull, 1ull}};
            BuildSubmissionUmaPlan(device, keys8, false, plan8);
            bool foundRange = false;
            for (const auto& e : plan8.entries) {
                if (e.nativeBuffer == bufB.Get() && e.begin == 0ull && e.end == 4096ull) foundRange = true;
            }
            if (!foundRange) {
                return CaseResult::Fail("Subtest 8a deferred refs missing after anchored dedup return");
            }
        }

        // 8b: capture epoch older than the dedup write epoch -> anchor absent,
        // the proven plan still dispatches normally.
        {
            TableResourceAccessSummary sumQ = makeSumB(registry->BufferMutationEpoch());
            if (!bumpEpoch(1) ||
                !TryRefreshTableUmaBuffersFromSummary(ctx8, &bridge, &sumQ, 4u) ||
                !bumpEpoch(2)) {
                return CaseResult::Fail("Subtest 8b warm bind or unrelated registration failed");
            }
            const auto b = SnapshotUmaBufferRefreshStats();
            if (!TryRefreshTableUmaBuffersFromSummary(ctx8, &bridge, &sumQ, 4u)) {
                return CaseResult::Fail("Subtest 8b unanchored dedup bind failed");
            }
            const auto a = SnapshotUmaBufferRefreshStats();
            if (a.summaryDedupLocalProofDisqualified <= b.summaryDedupLocalProofDisqualified ||
                a.summaryDedupLocalProofHits != b.summaryDedupLocalProofHits ||
                a.summaryFirstBinds <= b.summaryFirstBinds) {
                return CaseResult::Fail("Subtest 8b did not disqualify the missing anchor and dispatch");
            }
        }

        // 8d: listGeneration change (external CPU write) still wins over dedup.
        {
            UmaBufferRefreshContext ctxExt = ctx8;
            ctxExt.listGeneration = 2ull;
            const auto b = SnapshotUmaBufferRefreshStats();
            if (!TryRefreshTableUmaBuffersFromSummary(ctxExt, &bridge, &sum8, 4u)) {
                return CaseResult::Fail("Subtest 8d external-write bind failed");
            }
            const auto a = SnapshotUmaBufferRefreshStats();
            if (a.attrDedupInvalidExternalWrite <= b.attrDedupInvalidExternalWrite ||
                a.summaryDedupLocalProofHits != b.summaryDedupLocalProofHits) {
                return CaseResult::Fail("Subtest 8d external write did not bypass the dedup proof");
            }
        }
    }

    const auto stOracleEnd = SnapshotUmaBufferRefreshStats();
    const UINT64 fbTotalDelta = stOracleEnd.summaryFallbacks - stOracleBegin.summaryFallbacks;
    const UINT64 fbBucketSumDelta =
        (stOracleEnd.summaryFbUnresolvedBufSrv - stOracleBegin.summaryFbUnresolvedBufSrv) +
        (stOracleEnd.summaryFbForcedRescan - stOracleBegin.summaryFbForcedRescan) +
        (stOracleEnd.summaryFbRangeShort - stOracleBegin.summaryFbRangeShort) +
        (stOracleEnd.summaryFbRegEpoch - stOracleBegin.summaryFbRegEpoch) +
        (stOracleEnd.summaryFbMirrorEpoch - stOracleBegin.summaryFbMirrorEpoch) +
        (stOracleEnd.summaryFbTlsCache - stOracleBegin.summaryFbTlsCache) +
        (stOracleEnd.summaryFbInvalidContext - stOracleBegin.summaryFbInvalidContext) +
        (stOracleEnd.summaryFbBindingStale - stOracleBegin.summaryFbBindingStale) +
        (stOracleEnd.summaryFbBackingExpired - stOracleBegin.summaryFbBackingExpired) +
        (stOracleEnd.summaryFbForgetOrReset - stOracleBegin.summaryFbForgetOrReset);
    if (fbTotalDelta != fbBucketSumDelta) {
        return CaseResult::Fail("R128 summaryFallbacks does not equal exact sum of all 10 summaryFb* buckets");
    }

    return CaseResult::Pass("P02 summary zero-read, coalescing, dedup, fail-closed, deferred-write TLS, and A02/R128 attribution verified");
}

// R09 Oracle:
// Verifies:
//  1. Tiled WritableBufferFamily self-aliases are pre-filtered inside
//     ResolveBufferAliasTargets (zero spurious copies/errors), while untiled
//     same-native offset conflicts STILL reject with DXGI_ERROR_UNSUPPORTED,
//     and genuine cross-resource aliases STILL emit exact copy plans.
//  2. >1 MiB bounded UAV writes cache in BoundedReadbackListSeenCache with
//     exactRbCount=true so repeat writes skip in O(1), smaller <=1 MiB writes
//     still record readbacks, and advancing placedBufferReadbacks invalidates
//     the >1 MiB seen entry so newly <=1 MiB uncovered tails are captured!
inline pc_compat::test_runner::CaseResult RunR09AliasPreFilterAndBoundedCapOracle(ID3D12Device* device)
{
    using namespace pc_compat::d3d12_internal;
    using namespace p02_r09_detail;

    if (!device) {
        return CaseResult::Fail("R09 oracle requires a valid ID3D12Device");
    }

    constexpr SIZE_T kTileBytes = 64u * 1024u;
    constexpr SIZE_T kDualTileBytes = 128u * 1024u;
    constexpr SIZE_T kBigBytes = 1536u * 1024u; // 1.5 MiB (> 1 MiB coherent readback cap)
    constexpr SIZE_T kOneMiB = 1024u * 1024u;

    ScopedVirtualMem memTiled;
    ScopedVirtualMem memConflict;
    ScopedVirtualMem memPeer;
    ScopedVirtualMem memBig;
    if (!memTiled.Allocate(kTileBytes) ||
        !memConflict.Allocate(kTileBytes) ||
        !memPeer.Allocate(kTileBytes) ||
        !memBig.Allocate(kBigBytes)) {
        return CaseResult::Fail("VirtualAlloc failed in R09 oracle");
    }

    ComPtr<ID3D12Resource> tiledBuf;
    ComPtr<ID3D12Resource> conflictBuf;
    ComPtr<ID3D12Resource> peerSrcBuf;
    ComPtr<ID3D12Resource> peerDstBuf;
    ComPtr<ID3D12Resource> bigBuf;
    if (FAILED(pc_compat::translated_detail::CreateDefaultBuffer(device, kDualTileBytes, true, tiledBuf)) ||
        FAILED(pc_compat::translated_detail::CreateDefaultBuffer(device, kDualTileBytes, true, conflictBuf)) ||
        FAILED(pc_compat::translated_detail::CreateDefaultBuffer(device, kTileBytes, true, peerSrcBuf)) ||
        FAILED(pc_compat::translated_detail::CreateDefaultBuffer(device, kTileBytes, true, peerDstBuf)) ||
        FAILED(pc_compat::translated_detail::CreateDefaultBuffer(device, kBigBytes, true, bigBuf))) {
        return CaseResult::Fail("CreateCommittedResource failed in R09 oracle");
    }

    auto cleanupState = [&]() noexcept {
        // Bounded readbacks below allocate SmallReadbackStagingPool slabs in
        // the process-wide pool keyed by the bare device pointer. Production
        // releases them on device teardown; this raw-device oracle must do
        // the same, otherwise a later case reusing the device address
        // inherits nonzero staging offsets (h04b-native-readback-charge).
        cmdlist3d::uma_internal::ReleaseCmdListStagingPoolsForDevice(device);
        ForgetUmaRefreshedBuffer(tiledBuf.Get());
        ForgetUmaRefreshedBuffer(conflictBuf.Get());
        ForgetUmaRefreshedBuffer(peerSrcBuf.Get());
        ForgetUmaRefreshedBuffer(peerDstBuf.Get());
        ForgetUmaRefreshedBuffer(bigBuf.Get());
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(tiledBuf.Get());
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(conflictBuf.Get());
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(peerSrcBuf.Get());
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(peerDstBuf.Get());
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(bigBuf.Get());
    };
    cleanupState();
    struct ExitGuard {
        decltype(cleanupState)& fn;
        ~ExitGuard() noexcept { fn(); }
    } exitGuard{cleanupState};

    auto registry = pc_compat::ScarlettResourceAddressRegistry::Create();
    if (!registry) {
        return CaseResult::Fail("ScarlettResourceAddressRegistry::Create failed in R09 oracle");
    }

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> desktopList;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(alloc.GetAddressOf()))) ||
        FAILED(device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_COMPUTE,
            alloc.Get(), nullptr, IID_PPV_ARGS(desktopList.GetAddressOf())))) {
        return CaseResult::Fail("Compute command list creation failed in R09 oracle");
    }

    using CompatList = std::unique_ptr<ScarlettCommandList, decltype(&ScarlettCommandList::Release)>;
    CompatList scList(
        new ScarlettCommandList(std::move(desktopList), alloc.Get(), false, nullptr),
        &ScarlettCommandList::Release);
    if (!scList->stream.Initialize(GetScarlettCommandListVTable(false, true, false), 64u)) {
        return CaseResult::Fail("ScarlettCommandList stream initialization failed in R09 oracle");
    }
    scList->resourceRegistry = registry;

    // Attach tiled layout where native tile 0 [0,64K) and tile 1 [64K,128K) share heap tile 0.
    auto tiles = std::make_shared<pc_compat::WritableBufferTileLayout>();
    tiles->nativeOrigins = {0ull, kTileBytes};
    tiles->heapTileOffsets = {0u, 0u};
    tiles->uniqueTileCount = 1u;
    tiles->aliasStarts = {0u, 2u};
    tiles->aliasTiles = {0u, 1u};
    if (FAILED(pc_compat::TrackWritableBufferUses(*tiledBuf.Get(), {}, tiles))) {
        return CaseResult::Fail("TrackWritableBufferUses failed for tiledBuf");
    }

    // Subtest 1a: Tiled same-storage self-alias pre-filtered -> S_OK, 0 copies.
    auto regTiled0 = registry->RegisterProjectedBuffer(memTiled.Address(), kTileBytes, tiledBuf.Get(), 0ull);
    auto regTiled1 = registry->RegisterProjectedBuffer(memTiled.Address(), kTileBytes, tiledBuf.Get(), kTileBytes);
    if (!regTiled0.Valid() || !regTiled1.Valid()) {
        return CaseResult::Fail("Failed to register dual tiled views");
    }
    {
        const ComputeBufferAliasWriter w{tiledBuf.Get(), 0ull, kTileBytes};
        std::vector<ComputeBufferAliasCopy> copies;
        ComputeBufferAliasFailure fail{};
        const HRESULT hr = PrepareComputeUavCrossAliasCopies(scList.get(), {&w, 1u}, copies, &fail);
        if (FAILED(hr) || !copies.empty()) {
            return CaseResult::Fail(
                "Tiled same-storage self-alias was not cleanly pre-filtered (copies=" +
                std::to_string(copies.size()) + ")");
        }
    }

    // Subtest 1b: Untiled same-native distinct-offset overlap MUST still fail with DXGI_ERROR_UNSUPPORTED.
    auto regConf0 = registry->RegisterProjectedBuffer(memConflict.Address(), kTileBytes, conflictBuf.Get(), 0ull);
    auto regConf1 = registry->RegisterProjectedBuffer(memConflict.Address(), kTileBytes, conflictBuf.Get(), kTileBytes);
    if (!regConf0.Valid() || !regConf1.Valid()) {
        return CaseResult::Fail("Failed to register untiled conflict views");
    }
    {
        const ComputeBufferAliasWriter w{conflictBuf.Get(), 0ull, kTileBytes};
        std::vector<ComputeBufferAliasCopy> copies;
        ComputeBufferAliasFailure fail{};
        const HRESULT hr = PrepareComputeUavCrossAliasCopies(scList.get(), {&w, 1u}, copies, &fail);
        if (hr != DXGI_ERROR_UNSUPPORTED) {
            return CaseResult::Fail("Untiled same-native offset conflict did not fail with DXGI_ERROR_UNSUPPORTED");
        }
    }

    // Subtest 1c: Distinct cross-resource alias MUST still emit an exact copy.
    auto regPeerSrc = registry->Register(memPeer.Address(), kTileBytes, peerSrcBuf.Get());
    auto regPeerDst = registry->Register(memPeer.Address(), kTileBytes, peerDstBuf.Get());
    if (!regPeerSrc.Valid() || !regPeerDst.Valid()) {
        return CaseResult::Fail("Failed to register cross-resource alias peers");
    }
    {
        const ComputeBufferAliasWriter w{peerSrcBuf.Get(), 0ull, 4096ull};
        std::vector<ComputeBufferAliasCopy> copies;
        ComputeBufferAliasFailure fail{};
        const HRESULT hr = PrepareComputeUavCrossAliasCopies(scList.get(), {&w, 1u}, copies, &fail);
        if (FAILED(hr) || copies.size() != 1u ||
            copies[0].source != peerSrcBuf.Get() ||
            copies[0].destination.Get() != peerDstBuf.Get() ||
            copies[0].bytes != 4096ull) {
            return CaseResult::Fail(
                "Genuine cross-resource alias copy mismatch (copies=" +
                std::to_string(copies.size()) + ")");
        }
    }

    // Subtest 2: >1 MiB bounded UAV write seen-cache + exactRbCount invalidation soundness.
    D3D12_RESOURCE_DESC bigDesc = bigBuf->GetDesc();
    ComPtr<ID3D12Resource> bigProxy;
    if (FAILED(pc_compat::ScarlettResource::Wrap(
            bigBuf.Get(), memBig.Address(), kBigBytes, true,
            IID_PPV_ARGS(bigProxy.GetAddressOf()), registry, &bigDesc))) {
        return CaseResult::Fail("ScarlettResource::Wrap failed for 1.5 MiB buffer");
    }
    {
        const ComputeBufferAliasWriter wBig{bigBuf.Get(), 0ull, kBigBytes};
        const ComputeBufferAliasWriter wFirstMiB{bigBuf.Get(), 0ull, kOneMiB};

        // Call 1 & 2: 1.5 MiB > 1 MiB cap -> 0 readbacks; call 2 hits boundedListSeenCache.
        PrepareSelectiveComputeUavReadbacks(scList.get(), {&wBig, 1u}, {});
        PrepareSelectiveComputeUavReadbacks(scList.get(), {&wBig, 1u}, {});
        if (!pc_compat::d3d12_internal::RecordedPlacedBufferReadbacks(scList.get()).empty()) {
            return CaseResult::Fail(">1 MiB bounded write unexpectedly recorded a readback");
        }

        // Call 3: [0, 1 MiB) fits <= 1 MiB -> must miss seen-cache and record 1 readback.
        PrepareSelectiveComputeUavReadbacks(scList.get(), {&wFirstMiB, 1u}, {});
        const auto afterFirst = pc_compat::d3d12_internal::RecordedPlacedBufferReadbacks(scList.get());
        if (afterFirst.size() != 1u || afterFirst[0].rowBytes != kOneMiB) {
            return CaseResult::Fail("<=1 MiB sub-range write failed to record 1 MiB readback");
        }

        // Call 4: Repeat [0, 1.5 MiB) -> exactRbCount invalidates cached >1 MiB entry because
        // curRbCount advanced 0 -> 1, uncovering the 512 KiB tail [1 MiB, 1.5 MiB)!
        PrepareSelectiveComputeUavReadbacks(scList.get(), {&wBig, 1u}, {});
        const auto afterTail = pc_compat::d3d12_internal::RecordedPlacedBufferReadbacks(scList.get());
        if (afterTail.size() != 2u || afterTail[1].rowBytes != (kBigBytes - kOneMiB)) {
            return CaseResult::Fail(
                "exactRbCount failed to uncover 512 KiB tail after 1 MiB readback (count=" +
                std::to_string(afterTail.size()) + ")");
        }
    }
    scList.reset();

    return CaseResult::Pass("R09 tiled self-alias pre-filter, conflict soundness, cross-alias copy, and >1 MiB exactRbCount cache verified");
}

// P04 Oracle:
// Verifies ResolveComputeRootGpuVa uses BufferMutationEpoch() so unrelated
// texture registrations/evictions never flush nativeMicroCache or BindingDecisionCache,
// while new buffer registrations invalidate cleanly.
inline pc_compat::test_runner::CaseResult RunP04ComputeRootBufferEpochOracle(ID3D12Device* device)
{
    using namespace pc_compat::d3d12_internal;
    using namespace p02_r09_detail;

    if (!device) {
        return CaseResult::Fail("P04 oracle requires a valid ID3D12Device");
    }

    constexpr SIZE_T kBufBytes = 64u * 1024u;
    ScopedVirtualMem memBuf1;
    ScopedVirtualMem memBuf2;
    ScopedVirtualMem memTex;
    if (!memBuf1.Allocate(kBufBytes) || !memBuf2.Allocate(kBufBytes) || !memTex.Allocate(kBufBytes)) {
        return CaseResult::Fail("VirtualAlloc failed in P04 oracle");
    }

    ComPtr<ID3D12Resource> buf1;
    ComPtr<ID3D12Resource> buf2;
    ComPtr<ID3D12Resource> tex;
    if (FAILED(pc_compat::translated_detail::CreateDefaultBuffer(device, kBufBytes, false, buf1)) ||
        FAILED(pc_compat::translated_detail::CreateDefaultBuffer(device, kBufBytes, false, buf2)) ||
        !CreateDefaultTexture2D(device, 64u, 64u, tex)) {
        return CaseResult::Fail("Resource creation failed in P04 oracle");
    }

    auto registry = pc_compat::ScarlettResourceAddressRegistry::Create();
    if (!registry) {
        return CaseResult::Fail("ScarlettResourceAddressRegistry::Create failed in P04 oracle");
    }
    auto regBuf1 = registry->Register(memBuf1.Address(), kBufBytes, buf1.Get());
    if (!regBuf1.Valid()) {
        return CaseResult::Fail("Buffer 1 registration failed in P04 oracle");
    }

    auto cleanupBuffers = [&]() noexcept {
        ForgetUmaRefreshedBuffer(buf1.Get());
        ForgetUmaRefreshedBuffer(buf2.Get());
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(buf1.Get());
        pc_compat::GpuWrittenResourceTracker::Instance().ForgetResource(buf2.Get());
    };
    cleanupBuffers();
    struct ExitGuard {
        decltype(cleanupBuffers)& fn;
        ~ExitGuard() noexcept { fn(); }
    } exitGuard{cleanupBuffers};

    binding_detail::ComputeRootVaResolveContext ctx{};
    ctx.registry = registry.get();
    ctx.desktopDevice = device;
    ctx.registryEpoch = registry->BufferMutationEpoch();

    const UINT64 bufEp0 = registry->BufferMutationEpoch();
    const UINT64 mutEp0 = registry->MutationEpoch();

    pc_compat::scarlett_compute::ResolvedRootGpuVa out1{};
    if (!binding_detail::ResolveComputeRootGpuVa(&ctx, memBuf1.Address(), D3D12_ROOT_PARAMETER_TYPE_SRV, out1) ||
        out1.resource.Get() != buf1.Get() ||
        ctx.nativeMicroCount != 1u ||
        ctx.registryEpoch != bufEp0) {
        return CaseResult::Fail("Initial ResolveComputeRootGpuVa failed to populate nativeMicroCache");
    }

    // Register unrelated texture: bumps MutationEpoch() but NOT BufferMutationEpoch().
    auto regTex = registry->Register(memTex.Address(), kBufBytes, tex.Get());
    if (!regTex.Valid() || registry->MutationEpoch() <= mutEp0 || registry->BufferMutationEpoch() != bufEp0) {
        return CaseResult::Fail("Texture registration did not isolate BufferMutationEpoch from MutationEpoch");
    }

    pc_compat::scarlett_compute::ResolvedRootGpuVa out2{};
    if (!binding_detail::ResolveComputeRootGpuVa(&ctx, memBuf1.Address(), D3D12_ROOT_PARAMETER_TYPE_SRV, out2) ||
        out2.gpuVirtualAddress != out1.gpuVirtualAddress ||
        ctx.nativeMicroCount != 1u ||
        ctx.registryEpoch != bufEp0) {
        return CaseResult::Fail("Unrelated texture registration flushed ComputeRootVaResolveContext nativeMicroCache");
    }

    // Register second buffer: MUST bump BufferMutationEpoch() and flush/refresh micro-cache.
    auto regBuf2 = registry->Register(memBuf2.Address(), kBufBytes, buf2.Get());
    if (!regBuf2.Valid() || registry->BufferMutationEpoch() <= bufEp0) {
        return CaseResult::Fail("Buffer 2 registration did not advance BufferMutationEpoch");
    }

    pc_compat::scarlett_compute::ResolvedRootGpuVa out3{};
    if (!binding_detail::ResolveComputeRootGpuVa(&ctx, memBuf2.Address(), D3D12_ROOT_PARAMETER_TYPE_SRV, out3) ||
        out3.resource.Get() != buf2.Get() ||
        ctx.registryEpoch != registry->BufferMutationEpoch() ||
        ctx.nativeMicroCount != 1u) {
        return CaseResult::Fail("New buffer registration did not refresh ComputeRootVaResolveContext");
    }

    return CaseResult::Pass("P04 ResolveComputeRootGpuVa BufferMutationEpoch texture immunity and buffer invalidation verified");
}

} // namespace pc_compat::tests::memory
