#include "d3d12_xs_internal.h"
#include "binding/binding_internal.h"
#include "binding/cmdlist_binding_internal.h"
#include "binding/pre_resolved_binding.h"
#include "binding/compute_pso_demand.h"
#include "translated_gfx/translated_gfx_internal.h"
#include "../translated/compute_resource_access.h"
#include "uma/uma_buffer_refresh.h"
#include "../memory/scarlett_translated_page_directory.h"
#include "../translated/translated_ambient_pass.h"
#include "../scarlett_sync_diagnostics.h"

#include <bit>
#include <shared_mutex>

namespace pc_compat::d3d12_internal {

using namespace binding_detail;
using namespace cmdlist_binding_detail;

namespace {

bool TryRecordTranslatedComputeOptimized(
    ScarlettCommandList* self,
    std::span<ID3D12DescriptorHeap* const> activeDesktopHeaps,
    const OptTranslatedComputeExec& execIn,
    ComputeRootVaResolveContext& resolveCtx,
    const UmaBufferRefreshContext& tableRefreshCtx,
    pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport& outReport,
    bool* outMayMutateLiveBatchInputs = nullptr) noexcept
{
    using Rec = pc_compat::scarlett_compute::ComputeCommandRecording;
    using Outcome = Rec::DispatchOutcome;
    if (!self || !self->desktop) {
        return false;
    }
    // Own the entries for the full recording operation, including resource callbacks.
    const auto activePso = self->computeRecording.ActivePso();
    const auto activeRoot = self->computeRecording.ActiveRoot();
    if (!activePso || activePso->pendingTranslation || !activePso->pipeline ||
        !activePso->translatedPlan || !activePso->translatedRoot ||
        !activeRoot || !activeRoot->root ||
        !activePso->root || activePso->root.Get() != activeRoot->root.Get()) {
        return false;
    }

    ID3D12GraphicsCommandList* const desktop = self->desktop.Get();
    const pc_compat::ScarlettDescriptorBridge* const descriptors = self->descriptors.get();
    const auto& plan = *activePso->translatedPlan;
    const PreResolvedComputeBinding* const prep =
        AcquirePreResolvedComputeBinding(activePso->translatedPlan, activeRoot);
    const auto access = prep
        ? prep->access
        : pc_compat::scarlett_compute::ClassifyComputeResourceAccess(plan, plan.cs.psv0);
    auto& counters = pc_compat::scarlett_compute::GetComputeDispatchCounters();
    auto& translatedCounters = pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters();

    auto traceEvent = [&plan, &translatedCounters](bool recorded, const char* reason) noexcept {
        auto& count = recorded ? translatedCounters.recorded : translatedCounters.skipped;
        const auto n = count.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
        if ((n <= 16ull || std::has_single_bit(n)) && pc_compat::TraceEnabled()) {
            const auto& hash = plan.sourceSha256;
            pc_compat::Trace(
                "[pc_compat][translated-compute] %s reason=%s sha256=%02X%02X%02X%02X%02X%02X%02X%02X",
                recorded ? "exec" : "skip", reason,
                unsigned(hash[0]), unsigned(hash[1]), unsigned(hash[2]), unsigned(hash[3]),
                unsigned(hash[4]), unsigned(hash[5]), unsigned(hash[6]), unsigned(hash[7]));
        }
    };
    auto rejectDispatch = [&](
        const char* reason,
        std::atomic<UINT64>* skipCounter = nullptr,
        UINT failedParamIndex = UINT_MAX,
        D3D12_ROOT_PARAMETER_TYPE failedParamType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
        UINT64 failedTitleVa = 0ull) noexcept -> bool {
        traceEvent(false, reason);
        const bool isUnbound = (skipCounter == &counters.skippedUnboundParam);
        const bool isRootVa = (skipCounter == &counters.skippedUnbackedRootVa);
        if (skipCounter) {
            skipCounter->fetch_add(1ull, std::memory_order_relaxed);
        }
        counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
        outReport = Rec::DispatchReport{
            Outcome::StrictRejected, E_NOTIMPL, reason,
            failedParamIndex, failedParamType, failedTitleVa, isUnbound, isRootVa};
        return true;
    };

    UINT groupsX = execIn.groupsX;
    UINT groupsY = execIn.groupsY;
    UINT groupsZ = execIn.groupsZ;
    bool convertedThreadDims = false;
    if (execIn.isIndirect) {
        if (!execIn.cmdSig || !execIn.argBuffer || execIn.maxCount == 0u) {
            return rejectDispatch("translated-invalid-indirect-args", &counters.skippedUnbackedRootVa);
        }
    } else {
        if ((execIn.dispatchFlags & pc_compat::scarlett_compute::kScarlettDispatchFlagThreadDimensions) != 0u &&
            pc_compat::scarlett_compute::DispatchThreadDimensionsEnabled()) {
            const auto dims = pc_compat::scarlett_compute::ResolveTranslatedComputeThreadGroupDimensions(plan);
            if (dims[0] > 0u && dims[1] > 0u && dims[2] > 0u) {
                groupsX = pc_compat::scarlett_compute::DivideRoundUpU32(execIn.groupsX, dims[0]);
                groupsY = pc_compat::scarlett_compute::DivideRoundUpU32(execIn.groupsY, dims[1]);
                groupsZ = pc_compat::scarlett_compute::DivideRoundUpU32(execIn.groupsZ, dims[2]);
                convertedThreadDims = true;
                translatedCounters.threadDimensionsConverted.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                translatedCounters.threadDimensionsMissing.fetch_add(1ull, std::memory_order_relaxed);
                return rejectDispatch("translated-missing-thread-group-dimensions");
            }
        }
        if (const char* reason = pc_compat::scarlett_compute::ValidateTranslatedDispatchGroups(
                groupsX, groupsY, groupsZ)) {
            return rejectDispatch(reason, &counters.skippedUnbackedRootVa);
        }
    }

    OptComputeListState* const statePtr = AcquireOptComputeListState(self, desktop);
    if (!statePtr) {
        return false;
    }
    OptComputeListState& state = *statePtr;
    RefreshOptComputeHeapState(state, activeDesktopHeaps);
    if (!state.viewHeap) {
        translatedCounters.skipHeap.fetch_add(1ull, std::memory_order_relaxed);
        return rejectDispatch("translated-missing-bindless-heap", &counters.skippedUnresolvedTable);
    }
    if ((plan.viewHeapLimit != 0u && plan.viewHeapLimit >= state.viewHeapNumDescriptors) ||
        (plan.rawViewsBase != 0u &&
         (plan.rawViewsBase <= (plan.viewHeapLimit != 0u ? plan.viewHeapLimit : (plan.rawViewsBase - 1u)) ||
          UINT64{plan.rawViewsBase} + UINT64{plan.viewHeapLimit != 0u ? plan.viewHeapLimit : (plan.rawViewsBase - 1u)} >=
              UINT64{state.viewHeapNumDescriptors}))) {
        translatedCounters.skipHeap.fetch_add(1ull, std::memory_order_relaxed);
        return rejectDispatch("translated-incompatible-view-heap", &counters.skippedUnresolvedTable);
    }

    const bool isComputeQueueList = state.isComputeQueueList;
    const bool indexesGlobalHeap = prep
        ? prep->indexesGlobalHeap
        : pc_compat::translated_shader_cache::UsesDirectResourceHeap(plan.cs.featureMask);
    const UINT64 curDesktopEpoch = self->computeRecording.DesktopStateEpoch();
    const uint64_t curDirectMirrorEpoch = descriptors ? descriptors->DirectMirrorCacheEpoch() : 0ull;
    const UINT rawThreadsX = (!execIn.isIndirect && convertedThreadDims) ? execIn.groupsX : 0u;
    const auto ambientRole =
        (activePso->ambientRole != pc_compat::translated_shader_cache::AmbientPassRole::None)
            ? activePso->ambientRole
            : plan.ambientRole;
    const bool bvhTraversalReady =
        self->bvhRaytracingActive &&
        (!self->translatedPageDirectory || self->translatedPageDirectory->HasCompletedBvhBuild());
    const bool hasAmbientHook =
        !execIn.isIndirect &&
        ambientRole != pc_compat::translated_shader_cache::AmbientPassRole::None &&
        pc_compat::ScarlettTranslatedAmbientPass::ShouldRunForBvhState(bvhTraversalReady);
    const bool tracksBvhBuild = !execIn.isIndirect && self->bvhRaytracingActive &&
        self->translatedPageDirectory && IsBvh4Constructor(*activePso);
    const bool readsBvhState = self->bvhRaytracingActive &&
        (prep ? prep->readsBvhState
              : std::any_of(plan.cs.userData.begin(), plan.cs.userData.end(), [](const auto& entry) {
                    return entry.rootKind == pc_compat::translated_shader_cache::kRootKindOther &&
                           entry.otherCode == pc_compat::translated_shader_cache::kUserBvhEmpty;
                }));
    const bool hasBoundedRoots = prep
        ? prep->hasBoundedRoots
        : std::any_of(plan.rootDescriptors.begin(), plan.rootDescriptors.end(),
              [](const auto& root) { return root.boundedTable; });
    // Exclude root descriptors (root CBV restaging / root SRV & UAV UMA refresh) and
    // bindless slot-stride heaps so BindSame never bypasses lower-layer UMA coherency.
    const bool hasRootDescriptors = prep ? prep->hasRootDescriptors : !plan.rootDescriptors.empty();
    const bool needsBindlessUmaRefresh = prep
        ? prep->needsBindlessUmaRefresh
        : pc_compat::translated_shader_cache::NeedsBindlessHeapUmaRefresh(plan.cs.featureMask);
    if (!hasBoundedRoots && !hasRootDescriptors && !needsBindlessUmaRefresh &&
        !execIn.isIndirect && !indexesGlobalHeap && !plan.memory.Required() && !hasAmbientHook &&
        !tracksBvhBuild && !readsBvhState &&
        TryDispatchBindSameFast(
            self, desktop, state, tableRefreshCtx, descriptors, *activePso, *activeRoot, plan, access,
            groupsX, groupsY, groupsZ, rawThreadsX,
            curDesktopEpoch, resolveCtx.registryEpoch, curDirectMirrorEpoch, prep)) {
        if (outMayMutateLiveBatchInputs) {
            const auto& snap = state.bindSame;
            const auto writers = std::span(snap.uavBarrierResources).first(snap.uavBarrierCount);
            const auto* scratch = self->indirectClampScratch.get();
            *outMayMutateLiveBatchInputs = scratch && scratch->LiveBatchInputsMayBeWritten(
                access.mayWriteBufferUav ? std::span<ID3D12Resource* const>{writers} :
                    std::span<ID3D12Resource* const>{},
                access.HasUnknownBufferWrites(snap.hasUnknownUavWrites, false));
        }
        const char* const okReason = plan.strides.Required()
            ? "zero-stride-fallback"
            : "translated-cache-dispatch";
        outReport = Rec::DispatchReport{
            Outcome::RecordedNative, S_OK, okReason,
            UINT_MAX, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, 0ull, false, false,
            groupsX, groupsY, groupsZ, convertedThreadDims};
        return true;
    }

    ID3D12DescriptorHeap* fallbackSamplerHeap = nullptr;
    if (!state.samplerHeap) {
        ID3D12Device* dev = resolveCtx.desktopDevice;
        ComPtr<ID3D12Device> fallbackDev;
        if (!dev && SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
            dev = fallbackDev.Get();
        }
        if (dev) {
            fallbackSamplerHeap = self->computeRecording.AcquireFallbackSamplerHeap(dev);
        }
        if (!fallbackSamplerHeap) {
            translatedCounters.skipHeap.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-missing-bindless-heap", &counters.skippedUnresolvedTable);
        }
    }

    self->PrepareDynamicTableLeases();
    const size_t leasesBefore = self->dynamicTableLeases.size();
    const bool anyRootBindingStaged = self->computeRecording.HasAnyStagedRootBinding();

    enum class UdFailSubcase : UINT8 {
        None = 0u,
        Const,
        TableUnbound,
        TableResolve,
        TableHeapBound,
        TableLimit,
    };
    UdFailSubcase udFailSubcase = UdFailSubcase::None;
    std::array<uint32_t, pc_compat::translated_shader_cache::kMaxUserDataDwords> udDwords{};
    uint32_t udCount = 0u;
    uint8_t failedUdSlot = 0u;
    const char* udFailReason = "translated-userdata-failed";
    const char* tableFailure = nullptr;
    HRESULT udTableResolveHr = S_OK;
    UINT failedRequestedCount = 0u;
    UINT failedHalfSpan = 0u;

    std::array<OptResolvedTableInfo, 16u> dispatchTables{};
    UINT dispatchTableCount = 0u;
    std::array<AmbientBoundTable, 4u> ambientTables{};
    struct ScopedClearOptScratchRefs {
        OptComputeListState& st;
        ~ScopedClearOptScratchRefs() noexcept { st.ClearDispatchScratchRefs(); }
    } clearScratchGuard{state};
    auto& uavBarrierResources = state.scratchUavBarrierResources;
    uavBarrierResources.clear();
    bool hasUnresolvedTableUav = false;
    bool anyUnscannedViewTable = false;
    bool workListAllocationFailed = false;
    auto& uavShadowLeases = state.scratchUavShadowLeases;
    uavShadowLeases.clear();
    auto& directUavShadowTables = state.scratchDirectUavShadowTables;
    directUavShadowTables.clear();
    auto& dispatchBoundAliasTwins = state.scratchBoundAliasTwins;
    dispatchBoundAliasTwins.clear();
    auto& textureViews = state.scratchTextureViews;
    textureViews.clear();
    auto& aliasReg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    const UINT64 curAliasCreateSeq = aliasReg.CreationEpoch();

    bool bindSameEligible =
        !hasBoundedRoots && !hasRootDescriptors && !needsBindlessUmaRefresh &&
        !execIn.isIndirect && !indexesGlobalHeap && !plan.memory.Required() &&
        !tracksBvhBuild && !readsBvhState &&
        fallbackSamplerHeap == nullptr && !hasAmbientHook;
    std::array<OptComputeListState::BindSameTable, OptComputeListState::kMaxBindSameTables> candBindSameTables{};
    UINT candBindSameTableCount = 0u;

    auto addUavBarrierResource = [&](ID3D12Resource* res) noexcept {
        try {
            AppendUniqueResource(uavBarrierResources, res);
        } catch (...) {
            workListAllocationFailed = true;
        }
    };
    auto addUavShadowLease = [&](const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease) noexcept {
        if (!lease || lease->UavShadows().empty() ||
            std::find(uavShadowLeases.begin(), uavShadowLeases.end(), lease) != uavShadowLeases.end()) {
            return;
        }
        try {
            uavShadowLeases.push_back(lease);
        } catch (...) {
            workListAllocationFailed = true;
        }
    };
    auto addDirectUavShadowTable = [&](UINT64 handle, UINT count,
                                       OptComputeListState::TableCacheEntry* cacheEntry = nullptr) noexcept {
        if (handle == 0ull || count == 0u) {
            return;
        }
        for (auto& table : directUavShadowTables) {
            if (table.titleHandle == handle) {
                table.count = (std::max)(table.count, count);
                if (!table.cacheEntry) {
                    table.cacheEntry = cacheEntry;
                }
                return;
            }
        }
        try {
            directUavShadowTables.push_back({handle, count, cacheEntry});
        } catch (...) {
            workListAllocationFailed = true;
        }
    };
    const auto recordViewAccess = [&](UINT64 handle, UINT count, const OptComputeTableScan& scan,
                                      std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preTokens,
                                      bool wantTextures = true,
                                      bool wantWriters = true) noexcept {
        if (!wantTextures && !wantWriters) {
            return;
        }
        try {
            auto& aliasOut = state.scratchAliasAccess;
            // Note parameter order: (scanUavs, collectTextures). Texture UAVs also need
            // TextureViewAccess entries for state transitions and GPU-written tracking.
            ScanTableAliasAccessInto(
                descriptors, handle, count, &scan, wantWriters,
                wantTextures || wantWriters, preTokens, aliasOut);
            if (wantWriters) {
                anyUnscannedViewTable |= !aliasOut.complete;
            }
            bindSameEligible &= aliasOut.cacheable;
            for (auto* twin : aliasOut.boundTwins) {
                AppendUniqueResource(dispatchBoundAliasTwins, twin);
            }
            for (auto* writer : aliasOut.writers) {
                if (self->computeRecording.RetainExternalObject(writer)) {
                    addUavBarrierResource(writer);
                } else {
                    hasUnresolvedTableUav = true;
                }
            }
            for (auto& texture : aliasOut.textures) {
                textureViews.push_back(std::move(texture));
            }
            aliasOut.textures.clear();
        } catch (...) {
            state.scratchAliasAccess.textures.clear();
            workListAllocationFailed = true;
        }
    };
    auto maybeRefreshTableUma = [&](UINT64 titleHandle, UINT resolvedCount,
                                    const OptComputeTableScan* scan,
                                    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScanned = {},
                                    bool mayAccessBufSrv = true,
                                    bool mayAccessTexSrv = true) noexcept {
        if (!tableRefreshCtx.resourceRegistry || !descriptors) {
            return;
        }
        if (mayAccessTexSrv) {
            // Sync CPU-updated UMA textures bound in this compute table (O(1) cached per
            // command list and skipped immediately when scan proves no SRV tokens exist).
            bool recordedTexUpload = false;
            translated_gfx_detail::SyncTranslatedTableUmaTextures(
                *self, titleHandle, resolvedCount, recordedTexUpload, scan, preScanned);
            if (recordedTexUpload) {
                self->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
                state.InvalidateBindFilter();
                bindSameEligible = false;
            }
        }
        if (!mayAccessBufSrv) {
            return;
        }
        const UINT refreshCount = ComputeTableUmaBufferRefreshCount(scan, resolvedCount);
        if (refreshCount == 0u) {
            return;
        }
        PreScannedTableUmaHint umaHint{};
        const bool hasHint = BuildOptTableUmaHint(scan, refreshCount, preScanned, umaHint);
        ScopedPhaseTimer subTblUma(GetPhaseProfileCounters().computeSubTblUmaTicks);
        (void)RefreshTranslatedTableUmaBuffers(
            tableRefreshCtx, descriptors, titleHandle, refreshCount, preScanned,
            hasHint ? &umaHint : nullptr);
    };
    auto recordBindSameTableCandidate = [&](UINT64 titleHandle, UINT resolvedCount,
                                            const OptComputeTableScan& scan,
                                            size_t leaseIdx,
                                            const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* leasePtr,
                                            bool isDirectVis,
                                            std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> preScanned = {},
                                            bool mayAccessBufSrv = true,
                                            bool mayAccessTexSrv = true) noexcept {
        if (!bindSameEligible) {
            return;
        }
        if (!scan.valid || !scan.cacheable ||
            (scan.hasCbvToken && scan.cbvSliceCount > OptComputeListState::kMaxBindSameCbvSlices) ||
            candBindSameTableCount >= OptComputeListState::kMaxBindSameTables) {
            bindSameEligible = false;
            return;
        }
        // The bound range can gain a writer in any slot between dispatches.
        const UINT verifyCount = resolvedCount;
        if (verifyCount == 0u || verifyCount != scan.scannedCount || verifyCount > 256u) {
            bindSameEligible = false;
            return;
        }
        auto& bt = candBindSameTables[candBindSameTableCount++];
        bt = {};
        bt.titleHandle = titleHandle;
        bt.verifyCount = verifyCount;
        bt.mayAccessBufferSrv = mayAccessBufSrv;
        bt.mayAccessTextureSrv = mayAccessTexSrv;
        bt.umaRefreshCount = mayAccessBufSrv
            ? ComputeTableUmaBufferRefreshCount(&scan, resolvedCount)
            : 0u;
        bt.hasAnySrv = scan.hasSrvOrLazySrvToken || scan.hasDeferredUmaTexToken;
        if (bt.umaRefreshCount > 0u) {
            PreScannedTableUmaHint umaHint{};
            if (BuildOptTableUmaHint(&scan, bt.umaRefreshCount, preScanned, umaHint)) {
                bt.umaHintValid = true;
                bt.umaHintSrvCount = umaHint.srvTokenCount;
                bt.umaHintDigestLo = umaHint.tokenDigestLo;
                bt.umaHintDigestHi = umaHint.tokenDigestHi;
                if (umaHint.srvTokenIndices.size() == umaHint.srvTokenCount &&
                    umaHint.srvTokenIndices.size() <= OptComputeListState::BindSameTable::kMaxUmaSrvIndices) {
                    bt.umaHintIndexCount = static_cast<uint8_t>(umaHint.srvTokenIndices.size());
                    for (UINT ui = 0u; ui < bt.umaHintIndexCount; ++ui) {
                        bt.umaHintIndices[ui] = umaHint.srvTokenIndices[ui];
                    }
                }
            }
        }
        bt.prefixDigestLo = scan.tokenDigestLo;
        bt.prefixDigestHi = scan.tokenDigestHi;
        bt.leaseIndex = leaseIdx;
        bt.leasePtr = leasePtr;
        bt.isDirectVisible = isDirectVis;
        bt.hasCbv = scan.hasCbvToken;
        if (scan.hasCbvToken) {
            bt.cbvSliceCount = scan.cbvSliceCount;
            for (UINT ci = 0u; ci < scan.cbvSliceCount; ++ci) {
                bt.cbvSlices[ci] = scan.cbvSlices[ci];
            }
            bt.cbvDigestLo = scan.cbvDigestLo;
            bt.cbvDigestHi = scan.cbvDigestHi;
        }
    };

    bool hasViewAddrSpecialUd = false;
    bool hasDispatchThreadsXUd = false;
    if (prep) {
        hasViewAddrSpecialUd = prep->hasViewAddrSpecialUd;
        hasDispatchThreadsXUd = prep->hasDispatchThreadsXUd;
    } else {
        for (const auto& u : plan.cs.userData) {
            if (u.rootKind == pc_compat::translated_shader_cache::kRootKindOther) {
                if (u.otherCode == pc_compat::translated_shader_cache::kUserViewAddressLo ||
                    u.otherCode == pc_compat::translated_shader_cache::kUserViewAddressHi) {
                    hasViewAddrSpecialUd = true;
                } else if (u.otherCode == pc_compat::translated_shader_cache::kUserDispatchThreadsX) {
                    hasDispatchThreadsXUd = true;
                }
            }
        }
    }
    if (hasViewAddrSpecialUd) {
        bindSameEligible = false;
    }

    OptSpecialUdHelper specialHelper{self};
    pc_compat::translated_shader_cache::SpecialUserDataContext specialCtx{};
    specialCtx.context = &specialHelper;
    specialCtx.resolveViewAddress = &OptSpecialUdHelper::ResolveViewAddress;
    specialCtx.resolveViewBias = &OptSpecialUdHelper::ResolveViewBias;
    specialCtx.resolveRootAddress = &OptSpecialUdHelper::ResolveRootAddress;
    specialCtx.dispatchThreadsX = rawThreadsX;
    specialCtx.bvhEmpty = !readsBvhState || !self->translatedPageDirectory ||
        !self->translatedPageDirectory->HasCompletedBvhBuild();

    pc_compat::translated_shader_cache::TranslatedPageDirectoryBinding memBinding{};
    pc_compat::ScarlettTranslatedPageDirectory::BvhBuildCompletionTicket slotMemoryBvhCompletion{};
    uint64_t smallSlotMemoryWriteVa = 0ull;
    if (plan.memory.Required()) {
        bindSameEligible = false;
        auto* pageDir = self->translatedPageDirectory.get();
        if (!pageDir || !descriptors ||
            !EnsureHeapRegisteredWithPageDirectory(pageDir, self->descriptors.get(), state.viewHeap)) {
            if (execIn.isIndirect) {
                translatedCounters.skipSlotMemoryIndirect.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                translatedCounters.skipSlotMemoryDirect.fetch_add(1ull, std::memory_order_relaxed);
            }
            return rejectDispatch("slot-memory-heap-unavailable", &counters.skippedUnbackedRootVa);
        }
        std::array<uint64_t, 16u> rootAddrs{};
        size_t rootAddrCount = 0u;
        std::array<uint64_t, 16u> writtenAddrs{};
        std::array<uint64_t, 16u> writtenWindowBytes{};
        size_t writtenAddrCount = 0u;
        auto appendUniqueAddr = [](std::array<uint64_t, 16u>& arr, size_t& count, uint64_t addr) noexcept {
            if (addr == 0ull || count >= arr.size()) {
                return;
            }
            for (size_t i = 0u; i < count; ++i) {
                if (arr[i] == addr) {
                    return;
                }
            }
            arr[count++] = addr;
        };
        auto appendWrittenAddr = [&](uint64_t addr, uint64_t viewSpanBytes) noexcept {
            if (addr == 0ull) {
                return;
            }
            const uint64_t span = ResolveWrittenAddressWindowBytes(self, addr, viewSpanBytes);
            for (size_t i = 0u; i < writtenAddrCount; ++i) {
                if (writtenAddrs[i] == addr) {
                    writtenWindowBytes[i] = (std::max)(writtenWindowBytes[i], span);
                    return;
                }
            }
            if (writtenAddrCount < writtenAddrs.size()) {
                writtenAddrs[writtenAddrCount] = addr;
                writtenWindowBytes[writtenAddrCount] = span;
                ++writtenAddrCount;
            }
        };
        auto isRootSlotUav = [&](uint8_t slot, D3D12_ROOT_PARAMETER_TYPE stagedType) noexcept -> bool {
            if (stagedType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
                return true;
            }
            return activeRoot &&
                   slot < activeRoot->params.size() &&
                   activeRoot->params[slot].type == D3D12_ROOT_PARAMETER_TYPE_UAV;
        };
        for (const auto& rd : plan.rootDescriptors) {
            const auto staged = self->computeRecording.GetStagedRootDescriptor(rd.titleSlot);
            if (staged.bound && staged.titleVa != 0ull) {
                appendUniqueAddr(rootAddrs, rootAddrCount, staged.titleVa);
                if (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV ||
                    isRootSlotUav(rd.titleSlot, staged.type)) {
                    appendWrittenAddr(staged.titleVa, 0ull);
                }
            }
        }
        // Translated kFeatSlotMemory builders lower title root descriptors into
        // kUserRootAddressLo/Hi (and ray-traversal shaders lower table views into
        // kUserViewAddressLo/Hi), leaving plan.rootDescriptors empty. Inspect both
        // to open UAV bindings for writes and map referenced pages.
        bool hasRootAddrUd = false;
        bool hasRawRootUav = false;
        bool hasViewAddrUd = false;
        bool hasTableUd = false;
        if (prep) {
            hasTableUd = prep->hasTableUd;
            hasRootAddrUd = prep->hasRootAddrUd;
            hasViewAddrUd = prep->hasViewAddrSpecialUd;
            for (const auto& slotInfo : prep->memRootAddrSlots) {
                const auto staged = self->computeRecording.GetStagedRootDescriptor(slotInfo.slot);
                if (staged.bound && staged.titleVa != 0ull) {
                    appendUniqueAddr(rootAddrs, rootAddrCount, staged.titleVa);
                    if (staged.type == D3D12_ROOT_PARAMETER_TYPE_UAV || slotInfo.rootParamIsUav) {
                        hasRawRootUav = true;
                        appendWrittenAddr(staged.titleVa, 0ull);
                    }
                }
            }
            for (const auto& viewEntry : prep->memViewAddrEntries) {
                uint64_t viewVa = 0ull;
                if (OptSpecialUdHelper::ResolveViewAddress(&specialHelper, viewEntry.slot, viewEntry.dword, viewVa) &&
                    viewVa != 0ull) {
                    appendUniqueAddr(rootAddrs, rootAddrCount, viewVa);
                    if (specialHelper.cachedViewUav) {
                        appendWrittenAddr(viewVa, specialHelper.cachedViewSpanBytes);
                    }
                }
            }
        } else {
            uint64_t seenRootAddrSlotMask = 0ull;
            for (const auto& u : plan.cs.userData) {
                if (u.rootKind == pc_compat::translated_shader_cache::kRootKindTable) {
                    hasTableUd = true;
                } else if (u.rootKind == pc_compat::translated_shader_cache::kRootKindOther) {
                    if (u.otherCode == pc_compat::translated_shader_cache::kUserRootAddressLo ||
                        u.otherCode == pc_compat::translated_shader_cache::kUserRootAddressHi) {
                        hasRootAddrUd = true;
                        const uint64_t slotBit = (u.slot < 64u) ? (uint64_t{1} << u.slot) : 0ull;
                        if (slotBit == 0ull || (seenRootAddrSlotMask & slotBit) == 0ull) {
                            seenRootAddrSlotMask |= slotBit;
                            const auto staged = self->computeRecording.GetStagedRootDescriptor(u.slot);
                            if (staged.bound && staged.titleVa != 0ull) {
                                appendUniqueAddr(rootAddrs, rootAddrCount, staged.titleVa);
                                if (isRootSlotUav(u.slot, staged.type)) {
                                    hasRawRootUav = true;
                                    appendWrittenAddr(staged.titleVa, 0ull);
                                }
                            }
                        }
                    } else if (u.otherCode == pc_compat::translated_shader_cache::kUserViewAddressLo ||
                               u.otherCode == pc_compat::translated_shader_cache::kUserViewAddressHi) {
                        hasViewAddrUd = true;
                        uint64_t viewVa = 0ull;
                        if (OptSpecialUdHelper::ResolveViewAddress(&specialHelper, u.slot, u.dword, viewVa) &&
                            viewVa != 0ull) {
                            appendUniqueAddr(rootAddrs, rootAddrCount, viewVa);
                            if (specialHelper.cachedViewUav) {
                                appendWrittenAddr(viewVa, specialHelper.cachedViewSpanBytes);
                            }
                        }
                    }
                }
            }
        }
        pc_compat::SlotMemoryDispatchClassInput classInput{};
        classInput.isKnownBvhConstructor = tracksBvhBuild;
        classInput.usesDispatchThreadsX = hasDispatchThreadsXUd;
        classInput.usesRootAddressUserData = hasRootAddrUd;
        classInput.usesViewAddressUserData = hasViewAddrUd;
        classInput.usesDescriptorTables = hasTableUd || !plan.cs.tableSpans.empty();
        classInput.hasNativeRootDescriptors = !plan.rootDescriptors.empty();
        classInput.hasRawRootUav = hasRawRootUav;
        classInput.hasAnyWrittenAddress = (writtenAddrCount > 0u);
        const pc_compat::SlotMemoryDispatchKind dispatchKind =
            pc_compat::ClassifySlotMemoryDispatch(classInput);
        const bool isBuilderDispatch =
            (dispatchKind == pc_compat::SlotMemoryDispatchKind::StructureBuilder);
        if (isBuilderDispatch && writtenAddrCount == 0u && activeRoot) {
            if (prep) {
                const UINT paramLimit = static_cast<UINT>((std::min)(
                    activeRoot->params.size(),
                    static_cast<size_t>(pc_compat::scarlett_compute::ComputeCommandRecording::kMaxRootTables)));
                for (UINT slot = 0u; slot < paramLimit; ++slot) {
                    const auto staged = self->computeRecording.GetStagedRootDescriptor(slot);
                    if (staged.bound && staged.titleVa != 0ull &&
                        (staged.type == D3D12_ROOT_PARAMETER_TYPE_UAV ||
                         std::find(prep->memBuilderUavRootSlots.begin(), prep->memBuilderUavRootSlots.end(),
                                   static_cast<uint8_t>(slot)) != prep->memBuilderUavRootSlots.end())) {
                        appendUniqueAddr(rootAddrs, rootAddrCount, staged.titleVa);
                        appendWrittenAddr(staged.titleVa, 0ull);
                    }
                }
            } else {
                const UINT paramLimit = static_cast<UINT>((std::min)(
                    activeRoot->params.size(),
                    static_cast<size_t>(pc_compat::scarlett_compute::ComputeCommandRecording::kMaxRootTables)));
                for (UINT slot = 0u; slot < paramLimit; ++slot) {
                    const auto staged = self->computeRecording.GetStagedRootDescriptor(slot);
                    if (staged.bound && staged.titleVa != 0ull &&
                        isRootSlotUav(static_cast<uint8_t>(slot), staged.type)) {
                        appendUniqueAddr(rootAddrs, rootAddrCount, staged.titleVa);
                        appendWrittenAddr(staged.titleVa, 0ull);
                    }
                }
            }
        }
        std::array<uint32_t, 64u> rootConsts{};
        const size_t rootConstCount = CollectSeparatedRootConstants(
            [&](UINT slot, const UINT32*& ptr, UINT& cnt) noexcept {
                return self->computeRecording.TryGetStagedConstantsPadded(slot, ptr, cnt);
            },
            rootConsts);
        pc_compat::ScarlettTranslatedPageDirectory::DispatchPrepareRequest memReq{};
        memReq.cmdList = desktop;
        memReq.visibleHeap = state.viewHeap;
        memReq.frameIndex = self->activePassShared
            ? (self->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
            : 0ull;
        memReq.rootAddresses = rootAddrs.data();
        memReq.rootAddressCount = rootAddrCount;
        memReq.writtenAddresses = writtenAddrs.data();
        memReq.writtenAddressCount = writtenAddrCount;
        memReq.writtenAddressWindowBytes = writtenWindowBytes.data();
        memReq.rootConstants = rootConsts.data();
        memReq.rootConstantCount = rootConstCount;
        memReq.isBuilder = isBuilderDispatch;
        memReq.dispatchKind = dispatchKind;
        memReq.recordingReferences = std::addressof(self->slotMemoryReferences);
        if (tracksBvhBuild) {
            memReq.bvhOutput = pc_compat::FindSlotMemoryBvhBuildOutput(self->computeRecording);
            if (memReq.bvhOutput.titleAddress != 0ull) {
                memReq.bvhCompletion = &slotMemoryBvhCompletion;
            }
        }
        {
            ScopedPhaseTimer subSlotMem(GetPhaseProfileCounters().computeSubSlotMemoryTicks);
            memBinding = pageDir->PrepareForDispatch(memReq);
        }
        const UINT viewHeapSize = state.viewHeapNumDescriptors;
        if (!memBinding.Satisfies(plan.memory, viewHeapSize)) {
            if (execIn.isIndirect) {
                translatedCounters.skipSlotMemoryIndirect.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                translatedCounters.skipSlotMemoryDirect.fetch_add(1ull, std::memory_order_relaxed);
            }
            return rejectDispatch("slot-memory-binding-unsatisfied", &counters.skippedUnbackedRootVa);
        }
        specialCtx.memoryHeapBaseSlot = memBinding.memoryHeapBaseSlot;
        specialCtx.hasMemoryHeapBase = true;
        if (ID3D12Resource* dirRes = pageDir->DirectoryGpuResourceForTesting()) {
            (void)self->computeRecording.RetainExternalObject(dirRes);
        }
        if (ID3D12Resource* faultRes = pageDir->FaultResourceForTesting()) {
            (void)self->computeRecording.RetainExternalObject(faultRes);
        }
        self->slotMemoryUsedInList = true;
        // Size/counter kernels have a single thread and a bounded output.
        // Do not read back large builder or traversal buffers on every dispatch.
        if (!execIn.isIndirect && isBuilderDispatch && writtenAddrCount == 1u &&
            groupsX == 1u && groupsY == 1u && groupsZ == 1u &&
            pc_compat::scarlett_compute::ResolveTranslatedComputeThreadGroupDimensions(plan) ==
                std::array<UINT, 3>{1u, 1u, 1u}) {
            smallSlotMemoryWriteVa = writtenAddrs[0];
            // A native resource uses the existing per-dispatch readback. Raw
            // pages are snapshotted at submission boundaries instead.
            self->slotMemoryRawWritePages.insert(smallSlotMemoryWriteVa >>
                pc_compat::ScarlettTranslatedPageDirectory::kPageShift);
        }
    }

    const bool planHasHalfViews = prep
        ? prep->planHasHalfViews
        : ((((plan.featureMask | plan.cs.featureMask) & pc_compat::translated_shader_cache::kFeatHalfViews) != 0u) ||
           plan.cs.HasHalfViews());
    bool halfViewsPreValid = true;
    if (planHasHalfViews) {
        bindSameEligible = false;
        if (prep) {
            if (!prep->halfViewsStaticValid) {
                halfViewsPreValid = false;
                udFailSubcase = prep->halfViewsFailIsLimit ? UdFailSubcase::TableLimit : UdFailSubcase::TableResolve;
                udTableResolveHr = prep->halfViewsFailIsLimit ? S_OK : E_INVALIDARG;
                udFailReason = prep->halfViewsStaticFailReason;
                failedUdSlot = prep->halfViewsStaticFailSlot;
            } else {
                for (const uint8_t reqSlot : prep->halfViewRequiredSlots) {
                    const auto staged = self->computeRecording.GetStagedTable(reqSlot);
                    if (!staged.bound || staged.titleHandle == 0ull) {
                        halfViewsPreValid = false;
                        udFailSubcase = UdFailSubcase::TableUnbound;
                        udFailReason = "translated-half-views-table-unbound";
                        failedUdSlot = reqSlot;
                        break;
                    }
                }
            }
        } else if (!plan.cs.HasHalfViews()) {
            halfViewsPreValid = false;
            udFailSubcase = UdFailSubcase::TableResolve;
            udTableResolveHr = E_INVALIDARG;
            udFailReason = "translated-half-views-missing-metadata";
        } else {
            constexpr UINT kMaxHalfViewSpan = 4096u;
            for (const auto& place : plan.cs.halfViews) {
                if (!place.IsDescriptorSlotAligned()) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    udFailReason = "translated-half-views-unaligned-place";
                    failedUdSlot = place.rootSlot;
                    break;
                }
                bool inUserDataTable = false;
                for (const auto& u : plan.cs.userData) {
                    if (u.rootKind == pc_compat::translated_shader_cache::kRootKindTable &&
                        u.slot == place.rootSlot) {
                        inUserDataTable = true;
                        break;
                    }
                }
                bool isRootDesc = false;
                for (const auto& rd : plan.rootDescriptors) {
                    if (rd.titleSlot == place.rootSlot) {
                        isRootDesc = true;
                        break;
                    }
                }
                const uint32_t relIdx = place.DescriptorIndex();
                if (place.rootSlot >= pc_compat::translated_shader_cache::kMinSyntheticRootSlot ||
                    !inUserDataTable || isRootDesc ||
                    !activeRoot->AcceptsDescriptorTable(place.rootSlot)) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    udFailReason = "translated-half-views-unsupported-slot";
                    failedUdSlot = place.rootSlot;
                    break;
                }
                if (relIdx == UINT32_MAX || relIdx + 1u > kMaxHalfViewSpan ||
                    (plan.viewHeapLimit != 0u && relIdx >= plan.viewHeapLimit)) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableLimit;
                    udFailReason = "translated-half-views-slot-oob";
                    failedUdSlot = place.rootSlot;
                    break;
                }
                const auto staged = self->computeRecording.GetStagedTable(place.rootSlot);
                if (!staged.bound || staged.titleHandle == 0ull) {
                    halfViewsPreValid = false;
                    udFailSubcase = UdFailSubcase::TableUnbound;
                    udFailReason = "translated-half-views-table-unbound";
                    failedUdSlot = place.rootSlot;
                    break;
                }
            }
        }
    }

    const uint64_t curHeapGen = pc_compat::descriptor_bridge_detail::HeapGeneration();
    const UINT64 curFrameIndex = self->activePassShared
        ? (self->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
        : 0ull;

    auto resolveTableSlot = [&](
        uint8_t titleSlot,
        const PreResolvedComputeBinding::TableSlotPlan* preTable,
        uint32_t& outHeapIndex,
        bool& outIsSampler) noexcept -> bool {
            const auto stagedTable = self->computeRecording.GetStagedTable(titleSlot);
            if (!stagedTable.bound || !descriptors) {
                udFailSubcase = UdFailSubcase::TableUnbound;
                return false;
            }
            const UINT64 titleHandle = stagedTable.titleHandle;
            std::array<uint32_t, 64u> fallbackHalfViewSlots{};
            std::span<const uint32_t> halfViewRelSlots{};
            uint32_t halfRequiredSpan = 0u;
            uint64_t halfViewSig = 0ull;
            bool boundedTable = false;
            bool shaderMayReadCbv = false;
            bool tableMayAccessBufferSrv = true;
            bool tableMayAccessTextureSrv = true;
            bool tableMayAccessUav = true;
            bool tableHasExactAccessFlags = false;
            bool reqFullSpan = false;
            bool samplerTable = false;
            bool slotHasHalfViews = false;
            UINT shaderSpanDescriptors = 0u;
            UINT tableCount = 0u;
            if (preTable && prep) {
                if (preTable->halfViewStaticError) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    tableFailure = preTable->halfViewStaticFailReason;
                    return false;
                }
                boundedTable = preTable->boundedTable;
                shaderMayReadCbv = preTable->shaderMayReadCbv;
                tableMayAccessBufferSrv = preTable->mayAccessBufferSrv;
                tableMayAccessTextureSrv = preTable->mayAccessTextureSrv;
                tableMayAccessUav = preTable->mayAccessUav;
                tableHasExactAccessFlags = preTable->hasExactAccessFlags;
                reqFullSpan = preTable->reqFullSpan;
                samplerTable = preTable->samplerTable;
                slotHasHalfViews = preTable->slotHasHalfViews;
                shaderSpanDescriptors = preTable->shaderSpanDescriptors;
                tableCount = preTable->baseTableCount;
                halfRequiredSpan = preTable->halfRequiredSpan;
                halfViewSig = preTable->halfViewSig;
                halfViewRelSlots = prep->HalfViewSlotsFor(*preTable);
            } else {
                boundedTable =
                    activeRoot->AcceptsDescriptorTable(titleSlot) &&
                    !activeRoot->params[titleSlot].tableHasUnboundedRange &&
                    activeRoot->params[titleSlot].tableDescriptorCount != 0u;
                const bool rootHasCbv = activeRoot->TableHasCbvRange(titleSlot);
                const auto shaderSpan = plan.cs.TableSpan(titleSlot);
                shaderSpanDescriptors = shaderSpan.descriptors;
                constexpr UINT kMaxHalfViewSpan = 4096u;
                const UINT rawBoundedCount = boundedTable
                    ? activeRoot->params[titleSlot].tableDescriptorCount
                    : 0u;
                uint32_t halfViewCount = 0u;
                uint32_t halfUnalignedCount = 0u;
                if (planHasHalfViews) {
                    if (!pc_compat::CollectHalfViewRelativeSlotsForTable(
                            plan.cs.halfViews, titleSlot, 0u,
                            fallbackHalfViewSlots.data(), static_cast<uint32_t>(fallbackHalfViewSlots.size()),
                            halfViewCount, &halfRequiredSpan, &halfUnalignedCount) ||
                        halfUnalignedCount != 0u) {
                        udFailSubcase = UdFailSubcase::TableResolve;
                        udTableResolveHr = E_INVALIDARG;
                        tableFailure = "half-view-invalid-places";
                        return false;
                    }
                }
                halfViewRelSlots = std::span<const uint32_t>(fallbackHalfViewSlots.data(), halfViewCount);
                slotHasHalfViews = !halfViewRelSlots.empty();
                if (slotHasHalfViews && (halfRequiredSpan == 0u || halfRequiredSpan > kMaxHalfViewSpan)) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    tableFailure = "half-view-invalid-span";
                    return false;
                }
                halfViewSig = slotHasHalfViews
                    ? pc_compat::ComputeHalfViewOverrideSignature(halfViewRelSlots)
                    : 0ull;
                if (shaderSpan.descriptors != 0u) {
                    tableCount = shaderSpan.descriptors;
                } else if (boundedTable) {
                    tableCount = rawBoundedCount;
                } else {
                    tableCount = activeRoot->EstimateTableDescriptorCount(titleSlot, 64u, UINT_MAX);
                }
                if (slotHasHalfViews) {
                    tableCount = (std::max)(tableCount, halfRequiredSpan);
                }
                tableHasExactAccessFlags = shaderSpan.HasExactAccessFlags();
                shaderMayReadCbv = tableHasExactAccessFlags
                    ? shaderSpan.MayAccessCbv()
                    : ((shaderSpan.descriptors != 0u) ? shaderSpan.hasCbv : rootHasCbv);
                tableMayAccessBufferSrv = shaderSpan.MayAccessBufferSrv();
                tableMayAccessTextureSrv = shaderSpan.MayAccessTextureSrv();
                tableMayAccessUav = shaderSpan.MayAccessAnyUav();
                reqFullSpan = slotHasHalfViews || shaderSpan.descriptors != 0u || boundedTable;
                samplerTable = activeRoot->AcceptsDescriptorTable(titleSlot) &&
                    !activeRoot->params[titleSlot].ranges.empty() &&
                    activeRoot->params[titleSlot].ranges.front().rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            }
            UINT minAmbientSlots = 0u;
            if (hasAmbientHook) {
                using AP = pc_compat::ScarlettTranslatedAmbientPass;
                using AR = AP::Role;
                if (ambientRole == AR::ScreenSpaceRadiance && titleSlot == AP::kRadianceTarget.rootParam) {
                    minAmbientSlots = AP::kRadianceTarget.DescriptorIndex() + 1u;
                } else if (ambientRole == AR::ScreenProbesResolve) {
                    if (titleSlot == AP::kResolveLightTarget.rootParam) {
                        minAmbientSlots = AP::kResolveLightTarget.DescriptorIndex() + 1u;
                    } else if (titleSlot == AP::kResolveDepthSource.rootParam) {
                        minAmbientSlots = AP::kResolveDepthSource.DescriptorIndex() + 1u;
                    }
                } else if (ambientRole == AR::VolumetricInscattering && titleSlot == AP::kAirVolumeTarget.rootParam) {
                    minAmbientSlots = AP::kAirVolumeTarget.DescriptorIndex() + 1u;
                }
                if (minAmbientSlots > 0u) {
                    tableCount = (std::max)(tableCount, minAmbientSlots);
                }
            }
            failedRequestedCount = tableCount;
            failedHalfSpan = halfRequiredSpan;
            auto commitResolvedTable =
                [&](UINT resolvedHeapIdx,
                    bool resolvedIsSampler,
                    UINT resolvedSpan,
                    bool resolvedCbvVerified,
                    bool recordDispatchEntry,
                    std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken> ambientPreTokens) noexcept -> bool {
                outHeapIndex = resolvedHeapIdx;
                outIsSampler = resolvedIsSampler;
                if (hasAmbientHook && !resolvedIsSampler && titleSlot < ambientTables.size()) {
                    AmbientBoundTable amb{true, titleHandle, resolvedHeapIdx, resolvedSpan};
                    if (minAmbientSlots > 0u && ambientPreTokens.size() >= minAmbientSlots) {
                        amb.hasPrefetchedToken = true;
                        amb.prefetchedDescIndex = minAmbientSlots - 1u;
                        amb.prefetchedToken = ambientPreTokens[amb.prefetchedDescIndex];
                    }
                    ambientTables[titleSlot] = amb;
                }
                if (recordDispatchEntry && dispatchTableCount < dispatchTables.size()) {
                    dispatchTables[dispatchTableCount++] = OptResolvedTableInfo{
                        titleHandle, tableCount, resolvedHeapIdx, resolvedIsSampler,
                        halfViewSig, resolvedSpan, resolvedCbvVerified};
                }
                return true;
            };
            for (UINT c = 0u; c < dispatchTableCount; ++c) {
                if (dispatchTables[c].titleHandle == titleHandle &&
                    dispatchTables[c].requestedCount == tableCount &&
                    dispatchTables[c].halfViewSig == halfViewSig &&
                    (!reqFullSpan || dispatchTables[c].resolvedCount >= tableCount) &&
                    (dispatchTables[c].isSampler || !shaderMayReadCbv || dispatchTables[c].cbvVerified)) {
                    return commitResolvedTable(
                        dispatchTables[c].heapIndex, dispatchTables[c].isSampler,
                        dispatchTables[c].resolvedCount, dispatchTables[c].cbvVerified,
                        false, {});
                }
            }

            auto& scan = state.scratchScan;
            scan.ResetPreservingCapacity();
            std::array<pc_compat::ScarlettDescriptorBridge::CpuMirrorToken,
                       OptComputeTableScan::kUmaPrefixTokenCapacity> scanPrefix;
            if (!samplerTable && descriptors->CpuCopyMirrorEnabled()) {
                ScanOptComputeTableTokensInto(titleHandle, tableCount, true, scanPrefix, scan);
            }
            const auto preScannedTokens = scan.valid
                ? std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken>(
                      scanPrefix.data(), scan.prefixTokenCount)
                : std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken>{};
            // Only a complete scan can prove that the table has no CBVs.
            const bool cbvsAbsent = scan.valid && scan.scannedCount == tableCount &&
                !scan.hasCbvToken && !scan.hasNonTokenNonZero;
            const bool effectiveRequireCbvSnapshot =
                (shaderMayReadCbv || (!tableHasExactAccessFlags && shaderSpanDescriptors == 0u && scan.hasCbvToken)) && !cbvsAbsent;
            const bool cbvVerified = cbvsAbsent || effectiveRequireCbvSnapshot;
            if (scan.valid) {
                if (scan.cacheable) {
                    if (auto* cached = state.FindTableForScan(
                            titleHandle, tableCount, scan, curDirectMirrorEpoch, state.viewHeap, halfViewSig,
                            effectiveRequireCbvSnapshot, reqFullSpan)) {
                        const bool directHit = cached->isDirectVisible;
                        const bool leaseHit = !cached->isDirectVisible &&
                            cached->leaseIndex < self->dynamicTableLeases.size() &&
                            self->dynamicTableLeases[cached->leaseIndex].Get() == cached->leasePtr;
                        const bool halfSpanOk = !slotHasHalfViews ||
                            (cached->resolvedCount >= halfRequiredSpan &&
                             (plan.viewHeapLimit == 0u ||
                              UINT64{cached->heapIndex} + UINT64{halfRequiredSpan} <= UINT64{plan.viewHeapLimit}));
                        // A leased table with PendingRaw, Lazy, DeferredUmaTex, or
                        // unknown slots may resolve differently after a registry
                        // mutation; re-resolve it when registryEpoch changes.
                        const bool leaseDependsOnRegistry =
                            scan.hasPendingRawToken || cached->hasPendingRawToken ||
                            scan.hasLazyToken || cached->hasLazyToken ||
                            scan.hasDeferredUmaTexToken ||
                            scan.hasNonTokenNonZero || cached->hasNonTokenNonZero;
                        const bool pendingLeaseStale =
                            leaseHit && leaseDependsOnRegistry &&
                            cached->registryEpoch != resolveCtx.registryEpoch;
                        if ((directHit || leaseHit) && !pendingLeaseStale && halfSpanOk &&
                            (plan.viewHeapLimit == 0u || cached->heapIndex < plan.viewHeapLimit)) {
                            if (leaseHit) {
                                addUavShadowLease(self->dynamicTableLeases[cached->leaseIndex].Get());
                            } else if (directHit) {
                                const bool mayHaveNewPendingRaw =
                                    !scan.hasAnyToken || scan.hasNonTokenNonZero ||
                                    ((scan.hasPendingRawToken || scan.hasLazyToken || scan.hasDeferredUmaTexToken) &&
                                     cached->registryEpoch != resolveCtx.registryEpoch);
                                if (mayHaveNewPendingRaw && descriptors->HasAnyShaderVisiblePendingRawDirty()) {
                                    (void)descriptors->EnsureGpuRangeMaterialized(
                                        titleHandle, cached->resolvedCount);
                                    cached->registryEpoch = resolveCtx.registryEpoch;
                                    cached->uavShadowChecked = false;
                                    cached->hasDirectUavShadows = true;
                                }
                                const bool skipDirectShadowScan =
                                    cached->uavShadowChecked && !cached->hasDirectUavShadows &&
                                    scan.hasAnyToken && !scan.hasNonTokenNonZero &&
                                    !scan.hasLazyToken && !scan.hasPendingRawToken;
                                if (!skipDirectShadowScan &&
                                    (tableMayAccessUav || tableMayAccessTextureSrv) &&
                                    (cached->hasUavToken || scan.hasUavToken ||
                                     scan.hasSrvOrLazySrvToken || scan.hasNonTokenNonZero)) {
                                    addDirectUavShadowTable(titleHandle, cached->resolvedCount, cached);
                                }
                            }
                            maybeRefreshTableUma(
                                titleHandle, cached->resolvedCount, &scan, preScannedTokens,
                                tableMayAccessBufferSrv, tableMayAccessTextureSrv);
                            recordViewAccess(
                                titleHandle, cached->resolvedCount, scan, preScannedTokens,
                                tableMayAccessTextureSrv, tableMayAccessUav);
                            recordBindSameTableCandidate(
                                titleHandle, cached->resolvedCount, scan,
                                cached->leaseIndex, cached->leasePtr, directHit, preScannedTokens,
                                tableMayAccessBufferSrv, tableMayAccessTextureSrv);
                            return commitResolvedTable(
                                cached->heapIndex, false, cached->resolvedCount, cached->cbvVerified,
                                true, preScannedTokens);
                        }
                    }
                }
            }

            const bool scannedPrefix = scan.valid && !scan.hasNonTokenNonZero;
            const UINT minimumCount = (std::max)({1u, shaderSpanDescriptors, halfRequiredSpan,
                minAmbientSlots, scannedPrefix ? scan.populatedEnd : 1u});
            const bool readOnlyCrossListSafe =
                !samplerTable && scannedPrefix && scan.hasAnyToken && scan.cacheable &&
                scan.ordinarySrvOnly && !scan.hasPendingRawToken && !scan.hasLazyToken &&
                !scan.hasDeferredUmaTexToken && !scan.hasCbvToken && !scan.hasUavToken &&
                tableCount <= translated_gfx_detail::SharedReadOnlyTableLeaseCache::kMaxCachedTableCount;
            if (readOnlyCrossListSafe) {
                ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> sharedLease;
                pc_compat::translated_gfx::ResolvedGraphicsTable sharedResolved{};
                if (translated_gfx_detail::SharedReadOnlyTableLeaseCache::Instance().Lookup(
                        descriptors, titleHandle, tableCount,
                        scan.tokenDigestLo, scan.tokenDigestHi,
                        curDirectMirrorEpoch, curHeapGen, curFrameIndex,
                        sharedResolved, sharedLease, halfViewSig) &&
                    sharedLease &&
                    !sharedResolved.isSampler &&
                    sharedResolved.heap == state.viewHeap &&
                    descriptor_bridge_detail::TableResultCovers(
                        tableCount, sharedLease->Count(), minimumCount) &&
                    (!reqFullSpan || sharedLease->Count() >= tableCount) &&
                    (!slotHasHalfViews ||
                     (sharedLease->Count() >= halfRequiredSpan &&
                      (plan.viewHeapLimit == 0u ||
                       UINT64{sharedResolved.heapIndex} + UINT64{halfRequiredSpan} <= UINT64{plan.viewHeapLimit}))) &&
                    (plan.viewHeapLimit == 0u || sharedResolved.heapIndex < plan.viewHeapLimit)) {
                    const UINT sharedCount = sharedLease->Count();
                    size_t sharedLeaseIdx = SIZE_MAX;
                    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* sharedLeasePtr = nullptr;
                    try {
                        sharedLeaseIdx = self->dynamicTableLeases.size();
                        sharedLeasePtr = sharedLease.Get();
                        self->dynamicTableLeases.push_back(std::move(sharedLease));
                        addUavShadowLease(sharedLeasePtr);
                    } catch (...) {
                        udFailSubcase = UdFailSubcase::TableResolve;
                        udTableResolveHr = E_OUTOFMEMORY;
                        return false;
                    }
                    OptComputeListState::TableCacheEntry ce{};
                    ce.valid = true;
                    ce.isSampler = false;
                    ce.isDirectVisible = false;
                    ce.cbvVerified = cbvVerified;
                    ce.hasAnyToken = scan.hasAnyToken;
                    ce.hasUavToken = false;
                    ce.hasSrvOrLazySrvToken = scan.hasSrvOrLazySrvToken;
                    ce.hasCbvToken = false;
                    ce.hasLazyToken = false;
                    ce.hasPendingRawToken = false;
                    ce.hasNonTokenNonZero = false;
                    ce.uavShadowChecked = true;
                    ce.hasDirectUavShadows = false;
                    ce.requestedCount = tableCount;
                    ce.resolvedCount = sharedCount;
                    ce.populatedEnd = scan.populatedEnd;
                    ce.titleHandle = titleHandle;
                    ce.tokenDigestLo = scan.tokenDigestLo;
                    ce.tokenDigestHi = scan.tokenDigestHi;
                    ce.populatedDigestLo = scan.populatedDigestLo;
                    ce.populatedDigestHi = scan.populatedDigestHi;
                    ce.cbvDigestLo = scan.cbvDigestLo;
                    ce.cbvDigestHi = scan.cbvDigestHi;
                    ce.directMirrorEpoch = curDirectMirrorEpoch;
                    ce.registryEpoch = resolveCtx.registryEpoch;
                    ce.halfViewSig = halfViewSig;
                    ce.leaseIndex = sharedLeaseIdx;
                    ce.leasePtr = sharedLeasePtr;
                    ce.heap = sharedResolved.heap;
                    ce.heapIndex = sharedResolved.heapIndex;
                    state.InsertTable(ce);
                    maybeRefreshTableUma(
                        titleHandle, sharedCount, &scan, preScannedTokens,
                        tableMayAccessBufferSrv, tableMayAccessTextureSrv);
                    recordViewAccess(
                        titleHandle, sharedCount, scan, preScannedTokens,
                        tableMayAccessTextureSrv, tableMayAccessUav);
                    recordBindSameTableCandidate(
                        titleHandle, sharedCount, scan,
                        sharedLeaseIdx, sharedLeasePtr, false, preScannedTokens,
                        tableMayAccessBufferSrv, tableMayAccessTextureSrv);
                    return commitResolvedTable(
                        sharedResolved.heapIndex, false, sharedCount, cbvVerified,
                        true, preScannedTokens);
                }
            }

            D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle{};
            ID3D12DescriptorHeap* visibleHeap = nullptr;
            UINT heapIdx = 0u;
            D3D12_DESCRIPTOR_HEAP_TYPE heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease;
            const UINT requestedCount = !reqFullSpan && scannedPrefix
                ? (std::min)(tableCount, (std::max)(minimumCount, 256u)) : tableCount;
            constexpr UINT stepDownCounts[] = {256u, 64u};
            UINT resolvedCount = 0u;
            {
                ScopedPhaseTimer subUdRes(GetPhaseProfileCounters().computeSubUdResolveTicks);
                udTableResolveHr = binding_detail::ResolveTranslatedTable(
                    *descriptors, titleHandle, requestedCount, minimumCount,
                    reqFullSpan, effectiveRequireCbvSnapshot, halfViewRelSlots,
                    scannedPrefix ? std::span<const UINT>{stepDownCounts} : std::span<const UINT>{},
                    gpuHandle, visibleHeap, heapIdx, heapType, lease, resolvedCount);
            }
            if (FAILED(udTableResolveHr) || !visibleHeap) {
                udFailSubcase = UdFailSubcase::TableResolve;
                tableFailure = udTableResolveHr == E_OUTOFMEMORY ? "descriptor-lease-oom" : "descriptor-resolve";
                return false;
            }
            const bool isSampler = (heapType == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            if (heapType != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && !isSampler) {
                udFailSubcase = UdFailSubcase::TableLimit;
                return false;
            }
            if (slotHasHalfViews && isSampler) {
                udFailSubcase = UdFailSubcase::TableLimit;
                return false;
            }
            const bool heapBound = isSampler
                ? (visibleHeap == state.samplerHeap)
                : (visibleHeap == state.viewHeap);
            if (!heapBound) {
                udFailSubcase = UdFailSubcase::TableHeapBound;
                return false;
            }
            if (!isSampler && plan.viewHeapLimit != 0u && heapIdx >= plan.viewHeapLimit) {
                udFailSubcase = UdFailSubcase::TableLimit;
                return false;
            }
            if (!isSampler && tableMayAccessUav &&
                ((!reqFullSpan && shaderSpanDescriptors == 0u) ||
                 (resolvedCount < tableCount &&
                  (!scan.valid || scan.hasNonTokenNonZero || resolvedCount < scan.populatedEnd)))) {
                anyUnscannedViewTable = true;
                bindSameEligible = false;
            } else if (!isSampler &&
                       ((!reqFullSpan && shaderSpanDescriptors == 0u) ||
                        (resolvedCount < tableCount &&
                         (!scan.valid || scan.hasNonTokenNonZero || resolvedCount < scan.populatedEnd)))) {
                bindSameEligible = false;
            }
            if (slotHasHalfViews) {
                D3D12_CPU_DESCRIPTOR_HANDLE staging{};
                const bool coversHalfViews = lease ? lease->Count() >= halfRequiredSpan :
                    descriptors->TryResolveGpuToStagingCpu(titleHandle, halfRequiredSpan, staging);
                if (resolvedCount < halfRequiredSpan || !coversHalfViews) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    tableFailure = "half-view-truncated-range";
                    return false;
                }
                if (plan.viewHeapLimit != 0u &&
                    UINT64{heapIdx} + UINT64{halfRequiredSpan} > UINT64{plan.viewHeapLimit}) {
                    udFailSubcase = UdFailSubcase::TableLimit;
                    return false;
                }
            }

            size_t storedLeaseIdx = SIZE_MAX;
            const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* storedLeasePtr = nullptr;
            if (lease) {
                try {
                    storedLeaseIdx = self->dynamicTableLeases.size();
                    storedLeasePtr = lease.Get();
                    self->dynamicTableLeases.push_back(std::move(lease));
                    addUavShadowLease(storedLeasePtr);
                } catch (...) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_OUTOFMEMORY;
                    return false;
                }
            }
            if (!isSampler) {
                const bool isDirectVis = (storedLeasePtr == nullptr);
                OptComputeListState::TableCacheEntry* insertedCacheEntry = nullptr;
                if (scan.valid) {
                    recordViewAccess(
                        titleHandle, resolvedCount, scan, preScannedTokens,
                        tableMayAccessTextureSrv, tableMayAccessUav);
                    if (scan.cacheable) {
                        if (!isDirectVis || !scan.hasCbvToken || scan.cbvPayloadsHashed) {
                            OptComputeListState::TableCacheEntry ce{};
                            ce.valid = true;
                            ce.isSampler = false;
                            ce.isDirectVisible = isDirectVis;
                            ce.cbvVerified = cbvVerified;
                            ce.hasAnyToken = scan.hasAnyToken;
                            ce.hasUavToken = scan.hasUavToken;
                            ce.hasSrvOrLazySrvToken = scan.hasSrvOrLazySrvToken;
                            ce.hasCbvToken = scan.hasCbvToken;
                            ce.hasLazyToken = scan.hasLazyToken;
                            ce.hasPendingRawToken = scan.hasPendingRawToken;
                            ce.hasNonTokenNonZero = scan.hasNonTokenNonZero;
                            ce.uavShadowChecked = false;
                            ce.hasDirectUavShadows = true;
                            ce.requestedCount = tableCount;
                            ce.resolvedCount = resolvedCount;
                            ce.populatedEnd = scan.populatedEnd;
                            ce.titleHandle = titleHandle;
                            ce.tokenDigestLo = scan.tokenDigestLo;
                            ce.tokenDigestHi = scan.tokenDigestHi;
                            ce.populatedDigestLo = scan.populatedDigestLo;
                            ce.populatedDigestHi = scan.populatedDigestHi;
                            ce.cbvDigestLo = scan.cbvDigestLo;
                            ce.cbvDigestHi = scan.cbvDigestHi;
                            ce.directMirrorEpoch = curDirectMirrorEpoch;
                            ce.registryEpoch = resolveCtx.registryEpoch;
                            ce.halfViewSig = halfViewSig;
                            ce.leaseIndex = storedLeaseIdx;
                            ce.leasePtr = storedLeasePtr;
                            ce.heap = visibleHeap;
                            ce.heapIndex = heapIdx;
                            insertedCacheEntry = state.InsertTable(ce);
                        }
                        if (!isDirectVis && readOnlyCrossListSafe &&
                            resolvedCount >= minimumCount &&
                            (!reqFullSpan || resolvedCount >= tableCount) && self->descriptors &&
                            storedLeaseIdx < self->dynamicTableLeases.size()) {
                            pc_compat::translated_gfx::ResolvedGraphicsTable sharedResolved{};
                            sharedResolved.heap = visibleHeap;
                            sharedResolved.heapIndex = heapIdx;
                            sharedResolved.isSampler = false;
                            sharedResolved.resolvedSpan = resolvedCount;
                            translated_gfx_detail::SharedReadOnlyTableLeaseCache::Instance().Insert(
                                self->descriptors, titleHandle, tableCount,
                                scan.tokenDigestLo, scan.tokenDigestHi,
                                curDirectMirrorEpoch, curHeapGen, curFrameIndex,
                                sharedResolved, self->dynamicTableLeases[storedLeaseIdx].Get(), halfViewSig);
                        }
                        recordBindSameTableCandidate(
                            titleHandle, resolvedCount, scan,
                            storedLeaseIdx, storedLeasePtr, isDirectVis, preScannedTokens,
                            tableMayAccessBufferSrv, tableMayAccessTextureSrv);
                    } else {
                        bindSameEligible = false;
                    }
                } else {
                    if (tableMayAccessUav) {
                        anyUnscannedViewTable = true;
                    }
                    bindSameEligible = false;
                    recordViewAccess(
                        titleHandle, resolvedCount, scan, preScannedTokens,
                        tableMayAccessTextureSrv, tableMayAccessUav);
                }
                if (isDirectVis && (tableMayAccessUav || tableMayAccessTextureSrv) &&
                    (!scan.valid || scan.hasUavToken ||
                                    scan.hasSrvOrLazySrvToken || scan.hasNonTokenNonZero)) {
                    addDirectUavShadowTable(titleHandle, resolvedCount, insertedCacheEntry);
                }
                maybeRefreshTableUma(
                    titleHandle, resolvedCount, scan.valid ? &scan : nullptr, preScannedTokens,
                    tableMayAccessBufferSrv, tableMayAccessTextureSrv);
            }
            const auto ambientPreTokens =
                (scan.valid && !scan.hasLazyToken)
                    ? preScannedTokens
                    : std::span<const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken>{};
            return commitResolvedTable(
                heapIdx, isSampler, resolvedCount, cbvVerified,
                true, ambientPreTokens);
    };

    bool udOk = false;
    if (halfViewsPreValid) {
        if (prep && prep->canUseFastPack) {
            namespace cache = pc_compat::translated_shader_cache;
            udCount = prep->effectiveUdCount;
            std::memset(udDwords.data(), 0, static_cast<size_t>(udCount) * sizeof(uint32_t));
            udOk = true;
            // 1. Coalesced root-constant runs (one staged lookup per run).
            for (const auto& run : prep->constRuns) {
                const UINT32* ptr = nullptr;
                UINT stagedCount = 0u;
                if (self->computeRecording.TryGetStagedConstantsPadded(run.titleSlot, ptr, stagedCount) && ptr) {
                    for (UINT ci = 0u; ci < run.count; ++ci) {
                        const UINT src = UINT{run.srcDword} + ci;
                        udDwords[UINT{run.destUdIndex} + ci] = (src < stagedCount) ? ptr[src] : 0u;
                    }
                } else if (anyRootBindingStaged && run.rootAllowsZeroFallback &&
                           UINT32{run.srcDword} + UINT32{run.count} <= run.rootNum32BitValues) {
                    // Already zero-initialized above.
                } else {
                    udFailSubcase = UdFailSubcase::Const;
                    failedUdSlot = run.titleSlot;
                    udFailReason = "translated-unbound-root-constant";
                    udOk = false;
                    break;
                }
            }
            // 2. Pre-resolved unique descriptor-table slots.
            if (udOk) {
                for (const auto& t : prep->tables) {
                    uint32_t heapIndex = 0u;
                    bool isSampler = false;
                    if (!resolveTableSlot(t.titleSlot, &t, heapIndex, isSampler)) {
                        failedUdSlot = t.titleSlot;
                        udFailReason = "translated-unresolved-descriptor-table";
                        udOk = false;
                        break;
                    }
                    const uint32_t offsetBytes = heapIndex * (isSampler ? 16u : 32u);
                    for (uint8_t k = 0u; k < t.udIndexCount; ++k) {
                        udDwords[t.udIndices[k]] = offsetBytes;
                    }
                }
            }
            // 3. Pre-filtered special user-data entries (empty for most shaders).
            if (udOk && !prep->specialUds.empty()) {
                bool hasCachedRootVa = false;
                uint8_t cachedRootSlot = 0u;
                uint64_t cachedRootVa = 0ull;
                for (const auto& su : prep->specialUds) {
                    switch (su.otherCode) {
                    case cache::kUserMemoryBase:
                        if (!specialCtx.hasMemoryHeapBase) {
                            failedUdSlot = su.slot;
                            udFailReason = "translated-special-memory-base-unsupported";
                            udOk = false;
                        } else {
                            udDwords[su.udIndex] = specialCtx.memoryHeapBaseSlot;
                        }
                        break;
                    case cache::kUserViewAddressLo:
                    case cache::kUserViewAddressHi: {
                        uint64_t titleVa = 0ull;
                        if (!OptSpecialUdHelper::ResolveViewAddress(&specialHelper, su.slot, su.dword, titleVa)) {
                            titleVa = 0ull;
                        }
                        udDwords[su.udIndex] = (su.otherCode == cache::kUserViewAddressLo)
                            ? static_cast<uint32_t>(titleVa & 0xFFFFFFFFull)
                            : static_cast<uint32_t>(titleVa >> 32u);
                        break;
                    }
                    case cache::kUserViewBias:
                        // Populated after AcquireBoundedRootView when bounded root descriptors bind.
                        break;
                    case cache::kUserRootAddressLo:
                    case cache::kUserRootAddressHi: {
                        uint64_t titleVa = 0ull;
                        if (hasCachedRootVa && cachedRootSlot == su.slot) {
                            titleVa = cachedRootVa;
                        } else {
                            if (!OptSpecialUdHelper::ResolveRootAddress(&specialHelper, su.slot, titleVa)) {
                                titleVa = 0ull;
                            }
                            hasCachedRootVa = true;
                            cachedRootSlot = su.slot;
                            cachedRootVa = titleVa;
                        }
                        udDwords[su.udIndex] = (su.otherCode == cache::kUserRootAddressLo)
                            ? static_cast<uint32_t>(titleVa & 0xFFFFFFFFull)
                            : static_cast<uint32_t>(titleVa >> 32u);
                        break;
                    }
                    case cache::kUserDispatchThreadsX:
                        udDwords[su.udIndex] = specialCtx.dispatchThreadsX;
                        break;
                    case cache::kUserNanSlot:
                        udDwords[su.udIndex] = 0u;
                        break;
                    case cache::kUserBvhEmpty:
                        udDwords[su.udIndex] = specialCtx.bvhEmpty ? 1u : 0u;
                        break;
                    default:
                        failedUdSlot = su.slot;
                        udFailReason = "translated-special-userdata-unsupported";
                        udOk = false;
                        break;
                    }
                    if (!udOk) {
                        break;
                    }
                }
            }
        } else {
            udOk = pc_compat::translated_shader_cache::FillTranslatedUserDataDwords(
                plan.cs,
                [&](uint8_t titleSlot, uint32_t dwordIdx, uint32_t& outVal) noexcept -> bool {
                    if (dwordIdx >= pc_compat::scarlett_compute::StagedRootConstants::kMaxDwordsPerParam) {
                        udFailSubcase = UdFailSubcase::Const;
                        return false;
                    }
                    const UINT32* ptr = nullptr;
                    UINT stagedCount = 0u;
                    if (self->computeRecording.TryGetStagedConstantsPadded(titleSlot, ptr, stagedCount) && ptr) {
                        outVal = (dwordIdx < stagedCount) ? ptr[dwordIdx] : 0u;
                        return true;
                    }
                    if (anyRootBindingStaged &&
                        titleSlot < activeRoot->params.size() &&
                        activeRoot->params[titleSlot].type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
                        dwordIdx < activeRoot->params[titleSlot].num32BitValues) {
                        outVal = 0u;
                        return true;
                    }
                    udFailSubcase = UdFailSubcase::Const;
                    return false;
                },
                [&](uint8_t titleSlot, uint32_t& outHeapIndex, bool& outIsSampler) noexcept -> bool {
                    return resolveTableSlot(titleSlot, nullptr, outHeapIndex, outIsSampler);
                },
                udDwords, udCount, &failedUdSlot, &udFailReason, &specialCtx);
        }
    }

    if (!udOk) {
        self->dynamicTableLeases.resize(leasesBefore);
        translatedCounters.skipUserData.fetch_add(1ull, std::memory_order_relaxed);
        switch (udFailSubcase) {
        case UdFailSubcase::Const:
            translatedCounters.skipUdConst.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableUnbound:
            translatedCounters.skipUdTableUnbound.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableResolve: {
            const auto sample = translatedCounters.skipUdTableResolve.fetch_add(
                1ull, std::memory_order_relaxed) + 1ull;
            if ((sample <= 16ull || std::has_single_bit(sample)) && pc_compat::TraceEnabled()) {
                const auto staged = self->computeRecording.GetStagedTable(failedUdSlot);
                const auto& hash = plan.sourceSha256;
                pc_compat::Trace(
                    "[pc_compat][translated-compute] table-resolve sample=%llu cs=%02X%02X%02X%02X "
                    "slot=%u handle=0x%llX "
                    "req=%u halfSpan=%u hr=0x%08lX reason=%s indirect=%u",
                    static_cast<unsigned long long>(sample),
                    static_cast<UINT>(hash[0]), static_cast<UINT>(hash[1]),
                    static_cast<UINT>(hash[2]), static_cast<UINT>(hash[3]),
                    static_cast<UINT>(failedUdSlot),
                    static_cast<unsigned long long>(staged.titleHandle),
                    failedRequestedCount, failedHalfSpan, static_cast<DWORD>(udTableResolveHr),
                    tableFailure ? tableFailure : udFailReason, execIn.isIndirect ? 1u : 0u);
            }
            break;
        }
        case UdFailSubcase::TableHeapBound:
            translatedCounters.skipUdTableHeapBound.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::TableLimit:
            translatedCounters.skipUdTableLimit.fetch_add(1ull, std::memory_order_relaxed);
            break;
        case UdFailSubcase::None:
            break;
        }
        return rejectDispatch(udFailReason, &counters.skippedUnresolvedTable, failedUdSlot);
    }

    constexpr size_t kMaxRootDescs = pc_compat::scarlett_compute::ComputeCommandRecording::kMaxRootTables;
    if (plan.rootDescriptors.size() > kMaxRootDescs) {
        self->dynamicTableLeases.resize(leasesBefore);
        return rejectDispatch("translated-too-many-root-descs", &counters.skippedMissingRootOrMismatch);
    }
    std::array<pc_compat::scarlett_compute::ResolvedRootGpuVa, kMaxRootDescs> resolvedVas{};
    std::array<D3D12_GPU_DESCRIPTOR_HANDLE, kMaxRootDescs> boundedTables{};
    bool hasUmaPoolRoots = false;
    for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
        const auto& rd = plan.rootDescriptors[i];
        if (rd.titleSlot >= pc_compat::translated_shader_cache::kMinSyntheticRootSlot ||
            rd.titleSlot >= kMaxRootDescs) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipRootDesc.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-unsupported-root-slot", &counters.skippedExtendedDisabled,
                                  rd.titleSlot, rd.paramType, 0ull);
        }
        const auto staged = self->computeRecording.GetStagedRootDescriptor(rd.titleSlot);
        if (!staged.bound || staged.type != rd.paramType) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipRootDesc.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-unbound-root-desc", &counters.skippedUnboundParam,
                                  rd.titleSlot, rd.paramType, 0ull);
        }
        if (staged.titleVa == 0ull) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipRootVa.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-null-root-va", &counters.skippedUnbackedRootVa,
                                  rd.titleSlot, rd.paramType, 0ull);
        }
        pc_compat::scarlett_compute::ResolvedRootGpuVa resolved{};
        bool ok = ResolveComputeRootGpuVa(&resolveCtx, staged.titleVa, rd.paramType, resolved);
        if ((!ok || !IsOptComputeRootVaCompat(resolved, rd.paramType)) &&
            resolveCtx.umaPool != nullptr &&
            (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV ||
             rd.paramType == D3D12_ROOT_PARAMETER_TYPE_SRV ||
             rd.paramType == D3D12_ROOT_PARAMETER_TYPE_CBV)) {
            ID3D12Device* dev = resolveCtx.desktopDevice;
            ComPtr<ID3D12Device> fallbackDev;
            if (!dev && SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
                dev = fallbackDev.Get();
            }
            pc_compat::scarlett_compute::ResolvedRootGpuVa umaRes{};
            if (dev && resolveCtx.umaPool->Resolve(dev, staged.titleVa, rd.paramType, umaRes)) {
                resolved = std::move(umaRes);
                ok = true;
            }
        }
        if (!ok || !IsOptComputeRootVaCompat(resolved, rd.paramType)) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipRootVa.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-unbacked-root-va", &counters.skippedUnbackedRootVa,
                                  rd.titleSlot, rd.paramType, staged.titleVa);
        }
        if (resolved.isUmaPoolBacked) {
            hasUmaPoolRoots = true;
        }
        if (rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            hasUnresolvedTableUav |= !resolved.resource;
            addUavBarrierResource(resolved.resource.Get());
        }
        if (rd.boundedTable) {
            UINT byteBias = 0u;
            if (!translated_gfx_detail::AcquireBoundedRootView(
                    *self, state.viewHeap, resolved.resource.Get(), resolved.gpuVirtualAddress,
                    resolved.remainingBytes & ~3ull, rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV,
                    true, boundedTables[i], byteBias)) {
                self->dynamicTableLeases.resize(leasesBefore);
                return rejectDispatch("translated-bounded-root-allocation", &counters.skippedUnbackedRootVa,
                                      rd.titleSlot, rd.paramType, staged.titleVa);
            }
            if (prep && i < prep->rootDescViewBias.size() && !prep->rootDescViewBias[i].overflowed) {
                const auto& biasMap = prep->rootDescViewBias[i];
                for (uint8_t k = 0u; k < biasMap.count; ++k) {
                    udDwords[biasMap.udIndices[k]] = byteBias;
                }
            } else {
                for (const auto& u : plan.cs.userData) {
                    if (u.rootKind == pc_compat::translated_shader_cache::kRootKindOther &&
                        u.otherCode == pc_compat::translated_shader_cache::kUserViewBias && u.slot == rd.titleSlot &&
                        u.index < udDwords.size()) {
                        udDwords[u.index] = byteBias;
                    }
                }
            }
        }
        resolvedVas[i] = std::move(resolved);
    }

    if (descriptors && state.viewHeap && (indexesGlobalHeap || needsBindlessUmaRefresh)) {
        // Only true bindless compute shaders dynamically index
        // ResourceDescriptorHeap[computed_idx] outside bound root tables; non-bindless
        // dispatches already materialize their exact bound table ranges above.
        if (indexesGlobalHeap && descriptors->HasAnyShaderVisiblePendingRawDirty()) {
            ScopedPhaseTimer subMatDirty(GetPhaseProfileCounters().computeSubMatDirtyTicks);
            (void)descriptors->MaterializeDirtyForVisibleHeap(state.viewHeap);
        }
        if (needsBindlessUmaRefresh) {
            ScopedPhaseTimer subBindless(GetPhaseProfileCounters().computeSubBindlessUmaTicks);
            const UINT64 curFrame = self->activePassShared
                ? (self->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
                : 0ull;
            (void)RefreshBindlessHeapUmaBuffers(
                tableRefreshCtx, descriptors, state.viewHeap, curFrame);
        }
    }

    D3D12_GPU_VIRTUAL_ADDRESS strideVa = 0ull;
    ID3D12Resource* chosenStride = nullptr;
    if (plan.strides.Required()) {
        ID3D12Resource* liveStride = nullptr;
        if (descriptors && state.viewHeap) {
            if (state.strideBridge == descriptors && state.liveStride != nullptr) {
                liveStride = state.liveStride;
            } else {
                liveStride = descriptors->AcquireLiveStrideBufferForNativeHeap(state.viewHeap);
                if (liveStride) {
                    state.strideBridge = descriptors;
                    state.liveStride = liveStride;
                }
            }
        }
        chosenStride = liveStride
            ? liveStride
            : (plan.zeroStrideBuffer ? plan.zeroStrideBuffer->Get() : nullptr);
        if (!chosenStride) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipStride.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-stride-buffer-unavailable", &counters.skippedUnbackedRootVa);
        }
        strideVa = chosenStride->GetGPUVirtualAddress();
        if (!strideVa ||
            (chosenStride != state.retainedStride &&
             !self->computeRecording.RetainExternalObject(chosenStride))) {
            self->dynamicTableLeases.resize(leasesBefore);
            translatedCounters.skipStride.fetch_add(1ull, std::memory_order_relaxed);
            return rejectDispatch("translated-stride-buffer-unavailable", &counters.skippedUnbackedRootVa);
        }
        state.retainedStride = chosenStride;
    }

    ID3D12PipelineState* const retainPsoPtr = activePso->pipeline.Get();
    ID3D12RootSignature* const retainRootPtr = activePso->translatedRoot.Get();
    if ((retainPsoPtr != state.retainedPso && !self->computeRecording.RetainExternalObject(retainPsoPtr)) ||
        (retainRootPtr != state.retainedRoot && !self->computeRecording.RetainExternalObject(retainRootPtr)) ||
        (state.viewHeap != state.retainedViewHeap && !self->computeRecording.RetainExternalObject(state.viewHeap)) ||
        (state.samplerHeap && state.samplerHeap != state.retainedSamplerHeap &&
         !self->computeRecording.RetainExternalObject(state.samplerHeap)) ||
        (fallbackSamplerHeap && !self->computeRecording.RetainExternalObject(fallbackSamplerHeap)) ||
        (execIn.isIndirect &&
         (!self->computeRecording.RetainExternalObject(execIn.cmdSig) ||
          !self->computeRecording.RetainExternalObject(execIn.argBuffer) ||
          (execIn.countBuffer && !self->computeRecording.RetainExternalObject(execIn.countBuffer))))) {
        self->dynamicTableLeases.resize(leasesBefore);
        counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
        outReport = {Outcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
        return true;
    }
    state.retainedPso = retainPsoPtr;
    state.retainedRoot = retainRootPtr;
    state.retainedViewHeap = state.viewHeap;
    if (state.samplerHeap) {
        state.retainedSamplerHeap = state.samplerHeap;
    }
    for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
        if (resolvedVas[i].resource &&
            !self->computeRecording.RetainExternalObject(resolvedVas[i].resource.Get())) {
            self->dynamicTableLeases.resize(leasesBefore);
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            outReport = {Outcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
            return true;
        }
    }

    std::array<ID3D12Resource*, kMaxRootDescs> umaRestoreResources{};
    UINT umaRestoreCount = 0u;
    if (hasUmaPoolRoots) {
        bindSameEligible = false;
        bool aliasConflict = false;
        if (!self->computeRecording.PrepareTranslatedUmaPoolBarriers(
                desktop, plan.rootDescriptors,
                std::span<const pc_compat::scarlett_compute::ResolvedRootGpuVa>(
                    resolvedVas.data(), plan.rootDescriptors.size()),
                umaRestoreResources, umaRestoreCount, aliasConflict)) {
            self->dynamicTableLeases.resize(leasesBefore);
            if (aliasConflict) {
                translatedCounters.skipAlias.fetch_add(1ull, std::memory_order_relaxed);
                return rejectDispatch("translated-uma-srv-uav-alias", &counters.skippedUnbackedRootVa);
            }
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            outReport = {Outcome::StrictRejected, E_OUTOFMEMORY, "oom-retain"};
            return true;
        }
    }

    auto& syncedUavEntries = state.scratchSyncedUavEntries;
    syncedUavEntries.clear();
    {
        ScopedPhaseTimer subUavShadow(GetPhaseProfileCounters().computeSubUavShadowTicks);
        if (workListAllocationFailed || !CollectAndSyncOptUavShadows(
                self, desktop, tableRefreshCtx, descriptors,
                uavShadowLeases, directUavShadowTables, syncedUavEntries)) {
            self->dynamicTableLeases.resize(leasesBefore);
            if (umaRestoreCount > 0u) {
                self->computeRecording.RestoreTranslatedUmaPoolBarriers(
                    desktop, umaRestoreResources, umaRestoreCount);
            }
            counters.strictRejected.fetch_add(1ull, std::memory_order_relaxed);
            outReport = {Outcome::StrictRejected, E_OUTOFMEMORY, "translated-resource-tracking-oom"};
            return true;
        }
    }
    if (!syncedUavEntries.empty()) {
        bindSameEligible = false;
    }
    const UINT uavBarrierResCount = static_cast<UINT>(uavBarrierResources.size());
    if (!dispatchBoundAliasTwins.empty()) {
        SyncCrossFormatAliasTwinsBeforeCompute(
            self, desktop,
            dispatchBoundAliasTwins.data(), static_cast<UINT>(dispatchBoundAliasTwins.size()),
            uavBarrierResources.data(), uavBarrierResCount);
    }
    if (!textureViews.empty()) {
        bindSameEligible = false;
        const HRESULT viewHr = PrepareComputeTextureViews(*self, textureViews, syncedUavEntries);
        if (FAILED(viewHr)) {
            self->RestoreTextureStates();
            self->RecordFailure("ComputeTextureViews", 0u, nullptr, viewHr);
            return rejectDispatch("translated-texture-state-failed", nullptr,
                                  UINT_MAX, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, 0ull);
        }
    }

    const UINT64 nativeBindEpoch = self->computeRecording.DesktopStateEpoch();
    // Payload-only ExecuteIndirect does not reset root parameters. Actual
    // clamp passes and other native pipeline changes advance the epoch.
    if (state.bindFilterEpoch != nativeBindEpoch) {
        state.InvalidateBindFilter();
    }
    ScopedPhaseTimer subNativeRec(GetPhaseProfileCounters().computeSubNativeRecTicks);
    ID3D12RootSignature* const targetRoot = activePso->translatedRoot.Get();
    ID3D12PipelineState* const targetPso = activePso->pipeline.Get();
    ApplyOptComputePipelineBindings(
        desktop, state, fallbackSamplerHeap, targetRoot, targetPso,
        plan.cs.desktopUserDataParamIndex, udCount, udDwords.data());
    auto bindRootVaIfChanged = [&](UINT paramIdx, D3D12_ROOT_PARAMETER_TYPE ptype,
                                   D3D12_GPU_VIRTUAL_ADDRESS gpuVa) noexcept {
        BindOptComputeRootVa(desktop, state, paramIdx, ptype, gpuVa);
    };
    if (plan.strides.slotStridesParamIndex != UINT_MAX) {
        bindRootVaIfChanged(plan.strides.slotStridesParamIndex, D3D12_ROOT_PARAMETER_TYPE_SRV, strideVa);
    }
    if (plan.strides.slotTableStridesParamIndex != UINT_MAX) {
        bindRootVaIfChanged(plan.strides.slotTableStridesParamIndex, D3D12_ROOT_PARAMETER_TYPE_SRV, strideVa);
    }
    if (plan.memory.Required()) {
        if (plan.memory.slotMemoryParamIndex != UINT_MAX) {
            bindRootVaIfChanged(plan.memory.slotMemoryParamIndex, D3D12_ROOT_PARAMETER_TYPE_SRV,
                                memBinding.pageDirectoryVa);
        }
        if (plan.memory.slotFaultsParamIndex != UINT_MAX) {
            bindRootVaIfChanged(plan.memory.slotFaultsParamIndex, D3D12_ROOT_PARAMETER_TYPE_UAV,
                                memBinding.faultBufferVa);
        }
    }
    for (size_t i = 0u; i < plan.rootDescriptors.size(); ++i) {
        const auto& rd = plan.rootDescriptors[i];
        if (rd.boundedTable) {
            desktop->SetComputeRootDescriptorTable(rd.desktopParamIndex, boundedTables[i]);
        } else {
            bindRootVaIfChanged(rd.desktopParamIndex, rd.paramType, resolvedVas[i].gpuVirtualAddress);
        }
    }
    const size_t smallReadbackIndex = smallSlotMemoryWriteVa
        ? BeginSmallSlotMemoryReadback(self, smallSlotMemoryWriteVa) : SIZE_MAX;
    if (execIn.isIndirect) {
        desktop->ExecuteIndirect(
            execIn.cmdSig, execIn.maxCount,
            execIn.argBuffer, execIn.argOffset,
            execIn.countBuffer, execIn.countOffset);
        if (execIn.mutatesRootConstants) {
            // Indirect CONSTANT arguments mutate desktop root constants on the GPU;
            // drop the CPU shadow so later dispatches re-upload staged constants.
            state.lastUdParam = UINT_MAX;
            state.lastUdCount = 0u;
            state.bindSame.valid = false;
            bindSameEligible = false;
        }
    } else {
        desktop->Dispatch(groupsX, groupsY, groupsZ);
    }

    subNativeRec.Stop();
    const bool hasUnknownUavWrites = access.HasUnknownWrites(
        anyUnscannedViewTable, hasUnresolvedTableUav);
    const bool hasUnknownTextureWrites = access.HasUnknownTextureWrites(
        anyUnscannedViewTable, hasUnresolvedTableUav);
    const bool hasUnknownBufferWrites = access.HasUnknownBufferWrites(
        anyUnscannedViewTable, hasUnresolvedTableUav);
    const bool needsGlobalUavBarrier = access.NeedsGlobalBarrier(
        execIn.isIndirect, anyUnscannedViewTable, hasUnresolvedTableUav);
    auto enqueueBvhCompletion = [&](IUnknown* ticket, UINT64 address) noexcept {
        if (ticket && address != 0ull && self->computeRecording.RetainExternalObject(ticket)) {
            const auto marker = std::pair<UINT64, UINT64>{address, 1ull};
            if (std::find(self->deferredCompletionWrites.begin(), self->deferredCompletionWrites.end(), marker) ==
                self->deferredCompletionWrites.end()) {
                try {
                    self->deferredCompletionWrites.push_back(marker);
                } catch (...) {
                    // The next build for this output may retry attaching the marker.
                }
            }
        }
    };
    if (slotMemoryBvhCompletion.keepAlive) {
        enqueueBvhCompletion(slotMemoryBvhCompletion.keepAlive.Get(), slotMemoryBvhCompletion.address);
    } else if (tracksBvhBuild && !plan.memory.Required()) {
        const auto output = self->computeRecording.GetStagedRootDescriptor(0u);
        if (output.bound && output.type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            for (size_t i = 0; i < plan.rootDescriptors.size(); ++i) {
                const auto& rd = plan.rootDescriptors[i];
                if (rd.titleSlot == 0u && rd.paramType == D3D12_ROOT_PARAMETER_TYPE_UAV &&
                    !resolvedVas[i].isUmaPoolBacked) {
                    uint64_t completionAddr = 0ull;
                    const auto completion = self->translatedPageDirectory->PrepareBvhBuildCompletion(
                        resolvedVas[i].resource.Get(), output.titleVa, completionAddr);
                    static std::atomic<uint64_t> bvhBuildSamples{0ull};
                    const auto sample = bvhBuildSamples.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                    if ((sample <= 8ull || std::has_single_bit(sample)) && pc_compat::TraceEnabled()) {
                        pc_compat::Trace(
                            "[pc_compat][translated-compute] bvh-build sample=%llu titleVa=0x%llX "
                            "completionTicket=%u alreadyCompleted=%u",
                            static_cast<unsigned long long>(sample),
                            static_cast<unsigned long long>(output.titleVa), completion ? 1u : 0u,
                            self->translatedPageDirectory->HasCompletedBvhBuild() ? 1u : 0u);
                    }
                    enqueueBvhCompletion(completion.Get(), completionAddr);
                    break;
                }
            }
        }
    }
    ComPtr<ID3D12Resource> ambientWrittenResource;
    bool recordedAmbient = false;
    const bool bvhEnabled = bvhTraversalReady;
    if (ambientRole != pc_compat::translated_shader_cache::AmbientPassRole::None) {
        pc_compat::ScarlettTranslatedAmbientPass::NoteDispatchSeen(execIn.isIndirect);
    }
    if (ambientRole != pc_compat::translated_shader_cache::AmbientPassRole::None &&
        pc_compat::ScarlettTranslatedAmbientPass::ShouldRunForBvhState(bvhEnabled)) {
        // When traversal is enabled, leave the title's lighting outputs intact
        // while GPU-side BVH completion and hit coverage are still unknown.
        if (hasAmbientHook && state.viewHeap && descriptors) {
            ID3D12Device* dev = resolveCtx.desktopDevice;
            ComPtr<ID3D12Device> fallbackDev;
            if (!dev && SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
                dev = fallbackDev.Get();
            }
            if (dev) {
                const UINT descInc = dev->GetDescriptorHandleIncrementSize(
                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                const UINT viewHeapSize = state.viewHeapNumDescriptors != 0u
                    ? state.viewHeapNumDescriptors
                    : state.viewHeap->GetDesc().NumDescriptors;
                using AmbientPass = pc_compat::ScarlettTranslatedAmbientPass;
                using Role = AmbientPass::Role;
                const AmbientPass::TableSlotRef imageRef =
                    (ambientRole == Role::ScreenSpaceRadiance) ? AmbientPass::kRadianceTarget :
                    (ambientRole == Role::ScreenProbesResolve) ? AmbientPass::kResolveLightTarget :
                                                                 AmbientPass::kAirVolumeTarget;
                D3D12_RESOURCE_DESC imageDesc{};
                DXGI_FORMAT imageFmt = DXGI_FORMAT_UNKNOWN;
                D3D12_GPU_DESCRIPTOR_HANDLE imageHandle{};
                ComPtr<ID3D12Resource> imageRes;
                bool viewsValid = TryResolveAmbientTableView(
                    descriptors, state.viewHeap, descInc, viewHeapSize,
                    ambientTables, imageRef, /*expectUav=*/true,
                    imageDesc, imageFmt, imageHandle, &imageRes);
                D3D12_RESOURCE_DESC depthDesc{};
                DXGI_FORMAT depthFmt = DXGI_FORMAT_UNKNOWN;
                D3D12_GPU_DESCRIPTOR_HANDLE depthHandle{};
                if (viewsValid && ambientRole == Role::ScreenProbesResolve) {
                    viewsValid = TryResolveAmbientTableView(
                        descriptors, state.viewHeap, descInc, viewHeapSize,
                        ambientTables, AmbientPass::kResolveDepthSource, /*expectUav=*/false,
                        depthDesc, depthFmt, depthHandle);
                }
                if (!viewsValid) {
                    AmbientPass::NoteResolveFail();
                }
                if (viewsValid) {
                    const bool is3D = (imageDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D);
                    const bool is2D = (imageDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D);
                    bool shapeOk = false;
                    if (ambientRole == Role::ScreenSpaceRadiance) {
                        shapeOk = is2D && imageFmt == DXGI_FORMAT_R11G11B10_FLOAT;
                    } else if (ambientRole == Role::ScreenProbesResolve) {
                        shapeOk = is2D &&
                            (imageFmt == DXGI_FORMAT_R32_UINT || imageFmt == DXGI_FORMAT_R32_TYPELESS) &&
                            depthDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                            depthDesc.Width == imageDesc.Width &&
                            depthDesc.Height == imageDesc.Height;
                    } else if (ambientRole == Role::VolumetricInscattering) {
                        shapeOk = is3D && imageFmt == DXGI_FORMAT_R11G11B10_FLOAT &&
                            imageDesc.DepthOrArraySize > 0u && imageDesc.DepthOrArraySize <= 2048u;
                    }
                    const bool dimsInBounds =
                        imageDesc.Width > 0ull && imageDesc.Width <= 16384ull &&
                        imageDesc.Height > 0u && imageDesc.Height <= 16384u;
                    if (!shapeOk || !dimsInBounds) {
                        AmbientPass::NoteShapeFail();
                    } else {
                        if (auto ambientPass = AmbientPass::AcquireForDevice(dev)) {
                            AmbientPass::Views v{};
                            v.imageHandle = imageHandle;
                            v.depthHandle = depthHandle;
                            v.width = static_cast<uint32_t>(imageDesc.Width);
                            v.height = imageDesc.Height;
                            v.depthSlices = is3D ? static_cast<uint32_t>(imageDesc.DepthOrArraySize) : 1u;
                            // The hook uses the UAV handle bound by the dispatch. Keep it
                            // before copy-back so any shadow carries the final lighting.
                            if (ambientPass->RecordAfterDispatch(
                                    desktop, ambientRole, v, bvhEnabled,
                                    &RetainObjectForAmbientPassTrampoline, self)) {
                                recordedAmbient = true;
                                if (ambientRole != Role::ScreenSpaceRadiance) {
                                    ambientWrittenResource = std::move(imageRes);
                                }
                                state.InvalidateBindFilter();
                                bindSameEligible = false;
                            }
                        }
                    }
                }
            }
        }
    }
    // Ambient work synchronizes the dispatch at entry. Native texture restores
    // and the remaining internal GPU work require the original barrier order.
    const bool deferPostDispatchUav = !self->textureStates.HasTrackedResources() &&
        syncedUavEntries.empty() && smallReadbackIndex == SIZE_MAX && umaRestoreCount == 0u;
    if (!recordedAmbient && !deferPostDispatchUav) {
        self->EnqueuePostDispatchUavBarriers(uavBarrierResources, needsGlobalUavBarrier, /*defer=*/false);
    }
    if (access.mayWriteTextureUav) {
        for (const auto& texture : textureViews) {
            if (texture.write) pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(texture.resource.Get());
        }
    }
    self->RestoreTextureStates();
    if (!recordedAmbient && deferPostDispatchUav) {
        self->EnqueuePostDispatchUavBarriers(uavBarrierResources, needsGlobalUavBarrier);
    }
    bool copiedBackToLiveInput = false;
    if (!syncedUavEntries.empty() && descriptors) {
        bool anyDepthBlitClobbered = false;
        for (const auto& entry : syncedUavEntries) {
            if (entry.readOnly) {
                continue;
            }
            if (entry.isDepthStencil && !isComputeQueueList) {
                self->RestoreTextureStates();
            }
            auto* const source = entry.sourceNativeResource.Get();
            if (pc_compat::scarlett_compute::RecordComputeShadowCopy(
                    *descriptors, desktop, entry, self->computeRecording.UmaPoolStateBeforeCopy(source),
                    false, self->transferResources, &anyDepthBlitClobbered)) {
                if (outMayMutateLiveBatchInputs && self->indirectClampScratch) {
                    copiedBackToLiveInput |= self->indirectClampScratch->LiveBatchTracksResource(source);
                }
                // Shadow copy-back is a real write regardless of the shader's UAV ops.
                if (!hasUnknownTextureWrites &&
                    (!access.mayWriteTextureUav ||
                     std::find(uavBarrierResources.begin(), uavBarrierResources.end(), source) ==
                        uavBarrierResources.end())) {
                    aliasReg.MarkSourceWritten(source);
                }
                TraceIndirectProducer(*self, plan.sourceSha256.data(), nullptr, 0u, &source, 1u,
                    false, execIn.isIndirect);
            } else if (entry.isDepthStencil) {
                self->RecordFailure("ComputeDepthShadowCopyBack", 0u, nullptr, DXGI_ERROR_UNSUPPORTED);
            }
        }
        if (anyDepthBlitClobbered) {
            self->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
            state.InvalidateBindFilter();
            bindSameEligible = false;
        }
    }
    FinishSmallSlotMemoryReadback(self, smallReadbackIndex);
    TraceIndirectProducer(*self, plan.sourceSha256.data(), uavBarrierResources.data(),
        access.mayWriteBufferUav ? uavBarrierResCount : 0u, nullptr, 0u,
        hasUnknownBufferWrites, execIn.isIndirect);
    if (access.mayWriteTextureUav) {
        MarkCrossFormatAliasSourcesAfterCompute(uavBarrierResources, hasUnknownTextureWrites);
    }
    if (ambientWrittenResource) {
        auto* const image = ambientWrittenResource.Get();
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(image);
        aliasReg.MarkSourceWritten(image);
    }
    if (outMayMutateLiveBatchInputs) {
        const auto* scratch = self->indirectClampScratch.get();
        // Root UAVs are already in the writer set. The UMA restore list also
        // contains read-only SRVs and CBVs, whose transitions follow the clamp.
        *outMayMutateLiveBatchInputs = scratch &&
            scratch->HasOpenLiveBatch() &&
            !scratch->IsLiveBatchGpuImmutableInputsOnly() &&
            (scratch->LiveBatchInputsMayBeWritten(
                 access.mayWriteBufferUav ? std::span<ID3D12Resource* const>{uavBarrierResources} :
                     std::span<ID3D12Resource* const>{},
                 hasUnknownBufferWrites) ||
             scratch->LiveBatchTracksResource(ambientWrittenResource.Get()) ||
             copiedBackToLiveInput);
    }
    if (umaRestoreCount > 0u) {
        self->computeRecording.RestoreTranslatedUmaPoolBarriers(
            desktop, umaRestoreResources, umaRestoreCount);
    }

    state.bindFilterEpoch = nativeBindEpoch;
    if (self->computeRecording.DesktopStateEpoch() != nativeBindEpoch) {
        state.InvalidateBindFilter();
        bindSameEligible = false;
    }
    if (bindSameEligible && uavBarrierResCount <= OptComputeListState::kMaxBindSameUavBarriers) {
        auto& snap = state.bindSame;
        snap.valid = true;
        snap.hasDispatchThreadsX = hasDispatchThreadsXUd;
        snap.needsGlobalUavBarrier = needsGlobalUavBarrier;
        snap.hasUnknownUavWrites = hasUnknownUavWrites;
        snap.desktopEpoch = nativeBindEpoch;
        snap.nonConstEpoch = self->computeRecording.StageNonConstEpoch();
        snap.constEpoch = self->computeRecording.StageConstEpoch();
        snap.registryEpoch = resolveCtx.registryEpoch;
        snap.directMirrorEpoch = curDirectMirrorEpoch;
        snap.aliasTwinCreateSeq = curAliasCreateSeq;
        snap.titlePso = self->computeRecording.ActiveTitlePso();
        snap.titleRoot = self->computeRecording.ActiveTitleRoot();
        snap.psoPtr = targetPso;
        snap.rootPtr = targetRoot;
        snap.viewHeap = state.viewHeap;
        snap.samplerHeap = state.samplerHeap;
        snap.rawThreadsX = rawThreadsX;
        snap.udParamIndex = plan.cs.desktopUserDataParamIndex;
        snap.udCount = udCount;
        if (udCount > 0u) {
            std::memcpy(snap.udDwords.data(), udDwords.data(),
                        static_cast<size_t>(udCount) * sizeof(uint32_t));
        }
        snap.viewTableCount = candBindSameTableCount;
        for (UINT ti = 0u; ti < candBindSameTableCount; ++ti) {
            snap.viewTables[ti] = candBindSameTables[ti];
        }
        // Global ordering replaces per-resource barriers, not the set of
        // known written resources used by alias synchronization on reuse.
        snap.uavBarrierCount = uavBarrierResCount;
        for (UINT k = 0u; k < snap.uavBarrierCount; ++k) {
            snap.uavBarrierResources[k] = uavBarrierResources[k];
        }
        try {
            snap.boundAliasTwins.assign(dispatchBoundAliasTwins.begin(), dispatchBoundAliasTwins.end());
        } catch (...) {
            state.bindSame.valid = false;
        }
    } else {
        state.bindSame.valid = false;
    }

    self->computeRecording.NotifyFastTranslatedDesktopBind();
    counters.nativeDispatches.fetch_add(1ull, std::memory_order_relaxed);
    const char* const okReason = execIn.isIndirect
        ? "translated-indirect-dispatch"
        : (plan.strides.Required() ? "zero-stride-fallback" : "translated-cache-dispatch");
    traceEvent(true, okReason);
    outReport = Rec::DispatchReport{
        Outcome::RecordedNative, S_OK, okReason,
        UINT_MAX, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, 0ull, false, false,
        groupsX, groupsY, groupsZ, convertedThreadDims};
    return true;
}

// Keep address resolution and UMA refresh state identical for direct and indirect work.
struct ComputeDispatchContext {
    ComputeRootVaResolveContext resolve{};
    UmaBufferRefreshContext refresh{};

    explicit ComputeDispatchContext(ScarlettCommandList& list) noexcept
    {
        resolve.registry = list.resourceRegistry.get();
        resolve.desktopDevice = list.cachedDesktopDevice.Get();
        resolve.desktopList = list.desktop.Get();
        resolve.umaPool = list.computeRegistry ? &list.computeRegistry->UmaRootBuffers() : nullptr;
        resolve.ownerToken = list.computeRegistry;
        resolve.registryEpoch = resolve.registry ? resolve.registry->MutationEpoch() : 0ull;

        refresh = MakeBindingUmaRefreshContext(list, resolve.desktopDevice);
    }
};

pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport RecordComputeWorkload(
    ScarlettCommandList* self,
    std::span<ID3D12DescriptorHeap* const> activeHeaps,
    const OptTranslatedComputeExec& exec,
    ComputeDispatchContext& context,
    bool* outMayMutateLiveBatchInputs = nullptr) noexcept
{
    using Rec = pc_compat::scarlett_compute::ComputeCommandRecording;
    auto& resolveCtx = context.resolve;
    auto& tableRefreshCtx = context.refresh;
    const auto& activePso = self->computeRecording.ActivePso();
    if (activePso && (activePso->translatedPlan || activePso->translatedRoot)) {
        Rec::DispatchReport report{};
        if (TryRecordTranslatedComputeOptimized(
                self, activeHeaps, exec, resolveCtx, tableRefreshCtx,
                report, outMayMutateLiveBatchInputs)) {
            return report;
        }
        return {Rec::DispatchOutcome::StrictRejected, E_FAIL, "translated-recording-unavailable"};
    }
    if (exec.isIndirect) {
        return {Rec::DispatchOutcome::StrictRejected, E_NOTIMPL, "native-indirect-compute-unsupported"};
    }

    if (outMayMutateLiveBatchInputs) {
        *outMayMutateLiveBatchInputs = true;
    }
    // Native DXIL does not use the PCSH binding ABI.
    const auto activeRoot = self->computeRecording.ActiveRoot();
    ScopedPhaseTimer subFallback(GetPhaseProfileCounters().computeSubFallbackTicks);
    ScopedFallbackComputeUavShadowSync fallbackShadowSync(
        self, self->descriptors.get());
    std::vector<ID3D12Resource*> nativeWriters;
    if (pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().HasActiveTwins() && activeRoot) {
        try {
            std::vector<ID3D12Resource*> boundTwins;
            for (UINT slot = 0u; slot < activeRoot->params.size(); ++slot) {
                const auto staged = self->computeRecording.GetStagedTable(slot);
                const auto& param = activeRoot->params[slot];
                if (!staged.bound || param.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
                    (!param.ranges.empty() && param.ranges.front().rangeType == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)) {
                    continue;
                }
                const UINT count = activeRoot->EstimateTableDescriptorCount(slot, 512u, 8192u);
                const auto access = ScanTableAliasAccess(self->descriptors.get(), staged.titleHandle, count);
                for (auto* twin : access.boundTwins) {
                    AppendUniqueResource(boundTwins, twin);
                }
                for (auto* writer : access.writers) {
                    AppendUniqueResource(nativeWriters, writer);
                }
            }
            SyncCrossFormatAliasTwinsBeforeCompute(
                self, self->desktop.Get(), boundTwins.data(), static_cast<UINT>(boundTwins.size()),
                nativeWriters.data(), static_cast<UINT>(nativeWriters.size()));
        } catch (...) {
            return {Rec::DispatchOutcome::StrictRejected, E_OUTOFMEMORY, "native-alias-tracking-oom"};
        }
    }
    const auto resolve = (resolveCtx.registry || resolveCtx.umaPool) ? &ResolveComputeRootGpuVa : nullptr;
    const auto refresh = (tableRefreshCtx.resourceRegistry || self->descriptors)
        ? &RefreshComputeTableUmaBuffersTrampoline : nullptr;
    self->PrepareDynamicTableLeases();
    const auto report = self->computeRecording.TryRecordNativeDispatch(
        self->dynamicTableLeases, self->desktop.Get(), self->descriptors.get(), activeHeaps,
        exec.groupsX, exec.groupsY, exec.groupsZ,
        resolve, &resolveCtx, resolveCtx.umaPool, refresh, &tableRefreshCtx,
        exec.dispatchFlags);
    const bool recorded = report.outcome == Rec::DispatchOutcome::RecordedNative;
    fallbackShadowSync.Finish(recorded);
    if (recorded) {
        TraceIndirectProducer(*self, activePso ? activePso->shaderHash.data() : nullptr,
            nativeWriters.data(), static_cast<UINT>(nativeWriters.size()), nullptr, 0u, true, false);
        MarkCrossFormatAliasSourcesAfterCompute(nativeWriters, true);
    }
    return report;
}

} // namespace

void STDMETHODCALLTYPE ScarlettCommandList::SetGraphicsPipelineX(ScarlettCommandList* self, const void* titlePipeline)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            TraceArgValue(titlePipeline));
        return;
    }
    // Hot fast-path: re-binding the already-active compute PSO skips both pipelineRegistry
    // and computeRegistry mutex lookups.
    if (titlePipeline != nullptr &&
        self->lastPipelineWasCompute &&
        self->computeRecording.ActiveTitlePso() == titlePipeline &&
        self->computeRecording.ActivePso() != nullptr &&
        !self->computeRecording.ActivePso()->pendingTranslation &&
        !pc_compat::TraceEnabled()) {
        const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
        if (FAILED(streamHr)) {
            self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), streamHr,
                                TraceArgValue(titlePipeline));
            return;
        }
        return;
    }
    HRESULT hr = E_NOINTERFACE;
    const bool isComputeQueue =
        (self->desktop != nullptr && self->desktop->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE);
    if (self->pipelineRegistry && !isComputeQueue) {
        hr = self->graphicsRecording.RecordPipeline(self->desktop.Get(), self->stream, *self->pipelineRegistry,
                                                  titlePipeline);
        if (SUCCEEDED(hr)) {
            self->graphicsPipelineIdentity = titlePipeline;
            self->lastPipelineWasCompute = false;
            self->computeRecording.OnGraphicsPipelineBound();
            const auto& binding = self->graphicsRecording.Active();
            if (!binding->pipeline && binding->titleRoot &&
                binding->titleRoot == self->lastBoundTitleRoot) {
                (void)binding->translatedOverlay.TriggerLazyCompile();
            }
            if (pc_compat::TraceEnabled()) {
                static std::atomic<uint64_t> s_bindC8Trace{0};
                if (pc_compat::ShouldSampleHotTrace(s_bindC8Trace, false)) {
                    pc_compat::Trace("[pc_compat] Scarlett graphics bind 0xC8 list=%p pso=%p -> 0x00000000",
                                     self, titlePipeline);
                }
            }
            return;
        }
        if (hr != E_NOINTERFACE) {
            self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), hr, TraceArgValue(titlePipeline));
            return;
        }
    } else {
        const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
        if (FAILED(streamHr)) {
            self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), streamHr,
                                TraceArgValue(titlePipeline));
            return;
        }
    }
    if (auto computeEntry = LookupCachedComputePipeline(self->computeRegistry.get(), titlePipeline)) {
        // Begin foreground-priority prewarm at bind, but leave blocking
        // resolution to dispatch. Staging a PSO must not consume its wait.
        if (computeEntry->pendingTranslation &&
            computeEntry->leftOutFamily == pc_compat::translated_shader_cache::LeftOutComputeFamily::None) {
            pc_compat::translated_shader_cache::LazyComputePsoRegistry::Global()
                .PromotePrewarmOnBind(titlePipeline);
        }
        self->graphicsPipelineIdentity = nullptr;
        self->lastPipelineWasCompute = true;
        self->computeRecording.BindComputePipeline(computeEntry, titlePipeline);
        if (pc_compat::TraceEnabled()) {
            AcquireComputeProbeSlot(self).lastUnregisteredPso = nullptr;
            static std::atomic<UINT64> computeBindCount{0};
            static std::mutex computeDistinctMutex;
            static std::array<const void*, 32> distinctComputePsos{};
            static size_t distinctComputeCount = 0;
            static std::atomic<size_t> distinctComputeCountAtomic{0};
            bool isNewDistinct = false;
            if (distinctComputeCountAtomic.load(std::memory_order_relaxed) < distinctComputePsos.size()) {
                std::lock_guard lock(computeDistinctMutex);
                const auto end = distinctComputePsos.begin() + static_cast<std::ptrdiff_t>(distinctComputeCount);
                if (std::find(distinctComputePsos.begin(), end, titlePipeline) == end &&
                    distinctComputeCount < distinctComputePsos.size()) {
                    distinctComputePsos[distinctComputeCount++] = titlePipeline;
                    distinctComputeCountAtomic.store(distinctComputeCount, std::memory_order_relaxed);
                    isNewDistinct = true;
                }
            }
            UINT64 sample = 0;
            if (ShouldSampleTrace(computeBindCount, sample) || isNewDistinct) {
                pc_compat::Trace("[pc_compat] Scarlett compute bind 0xC8 list=%p pso=%p pending=%u slot=0x%X "
                                 "distinct=%u -> 0x00000000 (sample=%llu)",
                                 self, titlePipeline, computeEntry->pendingTranslation ? 1u : 0u,
                                 computeEntry->creationSlot,
                                 isNewDistinct ? 1u : 0u, static_cast<unsigned long long>(sample));
            }
        }
        return;
    }
    self->computeRecording.ClearActivePipeline();
    if (hr == E_NOINTERFACE) {
        self->graphicsPipelineIdentity = nullptr;
        self->lastPipelineWasCompute = false;
        if (pc_compat::TraceEnabled()) {
            AcquireComputeProbeSlot(self).lastUnregisteredPso = titlePipeline;
            static std::atomic<UINT64> unregBindCount{0};
            static std::mutex distinctMutex;
            static std::array<const void*, 16> distinctPsos{};
            static size_t distinctCount = 0;
            static std::atomic<size_t> distinctCountAtomic{0};
            bool isNewDistinct = false;
            if (distinctCountAtomic.load(std::memory_order_relaxed) < distinctPsos.size()) {
                std::lock_guard lock(distinctMutex);
                const auto end = distinctPsos.begin() + static_cast<std::ptrdiff_t>(distinctCount);
                if (std::find(distinctPsos.begin(), end, titlePipeline) == end &&
                    distinctCount < distinctPsos.size()) {
                    distinctPsos[distinctCount++] = titlePipeline;
                    distinctCountAtomic.store(distinctCount, std::memory_order_relaxed);
                    isNewDistinct = true;
                }
            }
            UINT64 sample = 0;
            if (ShouldSampleTrace(unregBindCount, sample) || isNewDistinct) {
                pc_compat::Trace("[pc_compat] Scarlett pipeline bind 0xC8 unregistered list=%p pso=%p distinct=%u -> 0x00000000 (sample=%llu)",
                                 self, titlePipeline, isNewDistinct ? 1u : 0u,
                                 static_cast<unsigned long long>(sample));
            }
        }
        return;
    }
    self->RecordFailure("SetGraphicsPipelineX", 0xC8, _ReturnAddress(), hr, TraceArgValue(titlePipeline));
    static std::atomic<uint64_t> s_bindC8Trace{0};
    if (pc_compat::ShouldSampleHotTrace(s_bindC8Trace, true)) {
        pc_compat::Trace("[pc_compat] Scarlett graphics bind 0xC8 list=%p pso=%p -> 0x%08lX",
                         self, titlePipeline, static_cast<DWORD>(hr));
    }
}


void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootSignatureX(ScarlettCommandList* self, const void* titleRoot)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetComputeRootSignatureX", 0x108, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, TraceArgValue(titleRoot));
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetComputeRootSignatureX", 0x108, _ReturnAddress(),
                            streamHr, TraceArgValue(titleRoot));
        return;
    }
    // Per D3D12 spec, re-binding the identical registered compute root signature is a no-op
    // that preserves staged root arguments and avoids cache/probe churn.
    if (titleRoot != nullptr &&
        titleRoot == self->computeRecording.ActiveTitleRoot() &&
        self->computeRecording.ActiveRoot() != nullptr) {
        if (self->computeRecording.ActiveTitlePso() != nullptr || self->graphicsPipelineIdentity == nullptr) {
            self->lastPipelineWasCompute = true;
        }
        return;
    }
    auto rsEntry = LookupCachedRootSignature(self->rootSignatureCatalog.get(), titleRoot);
    if (self->computeRecording.ActiveTitlePso() != nullptr || self->graphicsPipelineIdentity == nullptr) {
        self->lastPipelineWasCompute = true;
    }
    self->computeRecording.BindComputeRootSignature(titleRoot, rsEntry);
    if (pc_compat::TraceEnabled()) {
        auto& probe = AcquireComputeProbeSlot(self);
        if (probe.root != titleRoot) {
            probe.root = titleRoot;
            probe.params = {};
        }
    }
    if (!rsEntry) {
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> unreg108Count{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(unreg108Count, sample)) {
                const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
                pc_compat::Trace("[pc_compat] Scarlett compute staged slot=0x108 list=%p pso=%p rva=0x%llX "
                                 "root=%p -> 0x00000000 (sample=%llu)",
                                 self, self->computeRecording.ActiveTitlePso(),
                                 static_cast<unsigned long long>(rva), titleRoot,
                                 static_cast<unsigned long long>(sample));
            }
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootDescriptorTableX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 baseDescriptor)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetComputeRootDescriptorTableX", 0x118, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, rootParameterIndex, baseDescriptor);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetComputeRootDescriptorTableX", 0x118, _ReturnAddress(),
                            streamHr, rootParameterIndex, baseDescriptor);
        return;
    }
    self->computeRecording.StageDescriptorTable(rootParameterIndex, baseDescriptor);
    const bool traceEnabled = pc_compat::TraceEnabled();
    if (traceEnabled) {
        auto& probe = AcquireComputeProbeSlot(self);
        if (rootParameterIndex < probe.params.size()) {
            auto& slotParam = probe.params[rootParameterIndex];
            if (slotParam.kind != ComputeRootProbeSlot::Kind::Table || slotParam.value != baseDescriptor) {
                slotParam = {ComputeRootProbeSlot::Kind::Table, baseDescriptor, 0u};
            }
        }
    }
    if (!traceEnabled) {
        return;
    }
    const auto& activeRoot = self->computeRecording.ActiveRoot();
    D3D12_GPU_DESCRIPTOR_HANDLE nativeGpu{};
    ID3D12DescriptorHeap* visibleHeap = nullptr;
    const bool resolved = self->descriptors &&
        SUCCEEDED(self->descriptors->ResolveGpu(baseDescriptor, 1u, nativeGpu, &visibleHeap)) &&
        visibleHeap != nullptr;
    if (!activeRoot || !resolved) {
        static std::atomic<UINT64> staged118Count{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(staged118Count, sample)) {
            const UINT_PTR rva = ResolveCallerRva(_ReturnAddress());
            pc_compat::Trace("[pc_compat] Scarlett compute staged slot=0x118 list=%p pso=%p rva=0x%llX "
                             "p=%u desc=0x%llX resolved=%u -> 0x00000000 (sample=%llu)",
                             self, self->computeRecording.ActiveTitlePso(),
                             static_cast<unsigned long long>(rva), rootParameterIndex,
                             static_cast<unsigned long long>(baseDescriptor), resolved ? 1u : 0u,
                             static_cast<unsigned long long>(sample));
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRoot32BitConstantX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT srcData, UINT destOffsetIn32BitValues)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetComputeRoot32BitConstantX", 0x128, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, rootParameterIndex, srcData, destOffsetIn32BitValues);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetComputeRoot32BitConstantX", 0x128, _ReturnAddress(),
                            streamHr, rootParameterIndex, srcData, destOffsetIn32BitValues);
        return;
    }
    self->computeRecording.StageRoot32BitConstant(rootParameterIndex, srcData, destOffsetIn32BitValues);
    const bool traceEnabled = pc_compat::TraceEnabled();
    if (traceEnabled) {
        const UINT32 val = srcData;
        StageComputeProbeC32(self, rootParameterIndex, &val, 1u, destOffsetIn32BitValues);
    }
    if (traceEnabled) {
        const auto& activeRoot = self->computeRecording.ActiveRoot();
        const bool accepted =
            activeRoot && activeRoot->Accepts32BitConstants(rootParameterIndex, 1u, destOffsetIn32BitValues);
        if (!accepted) {
            static std::atomic<UINT64> staged128Count{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(staged128Count, sample)) {
                const UINT_PTR rva = ResolveCallerRvaCached(_ReturnAddress());
                pc_compat::Trace("[pc_compat] Scarlett compute staged slot=0x128 list=%p pso=%p rva=0x%llX "
                                 "p=%u val=0x%08X off=%u -> 0x00000000 (sample=%llu)",
                                 self, self->computeRecording.ActiveTitlePso(),
                                 static_cast<unsigned long long>(rva), rootParameterIndex,
                                 srcData, destOffsetIn32BitValues,
                                 static_cast<unsigned long long>(sample));
            }
        }
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRoot32BitConstantsX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT num32BitValues,
    const void* pSrcData, UINT destOffsetIn32BitValues)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetComputeRoot32BitConstantsX", 0x138, _ReturnAddress(),
                            DXGI_ERROR_INVALID_CALL, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure("SetComputeRoot32BitConstantsX", 0x138, _ReturnAddress(),
                            streamHr, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    constexpr UINT kMaxDwords = pc_compat::scarlett_compute::StagedRootConstants::kMaxDwordsPerParam;
    if (num32BitValues > kMaxDwords) {
        self->RecordFailure("SetComputeRoot32BitConstantsX", 0x138, _ReturnAddress(),
                            E_INVALIDARG, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        return;
    }
    UINT32 values[kMaxDwords];
    if (num32BitValues > 0u) {
        const SIZE_T wantBytes = static_cast<SIZE_T>(num32BitValues) * sizeof(UINT32);
        if (!pSrcData || !pc_compat::detail::SehCopyCurrentProcessMemory(values, pSrcData, wantBytes)) {
            self->RecordFailure("SetComputeRoot32BitConstantsX", 0x138, _ReturnAddress(),
                                E_INVALIDARG, rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
            return;
        }
    }
    self->computeRecording.StageRoot32BitConstants(
        rootParameterIndex,
        std::span<const UINT32>(values, num32BitValues),
        destOffsetIn32BitValues);
    const bool traceEnabled = pc_compat::TraceEnabled();
    if (traceEnabled) {
        StageComputeProbeC32(self, rootParameterIndex, values, num32BitValues, destOffsetIn32BitValues);
    }
    if (traceEnabled) {
        const auto& activeRoot = self->computeRecording.ActiveRoot();
        const bool accepted =
            activeRoot && activeRoot->Accepts32BitConstants(rootParameterIndex, num32BitValues, destOffsetIn32BitValues);
        if (!accepted) {
            static std::atomic<UINT64> staged138Count{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(staged138Count, sample)) {
                const UINT_PTR rva = ResolveCallerRvaCached(_ReturnAddress());
                pc_compat::Trace("[pc_compat] Scarlett compute staged slot=0x138 list=%p pso=%p rva=0x%llX "
                                 "p=%u n=%u off=%u -> 0x00000000 (sample=%llu)",
                                 self, self->computeRecording.ActiveTitlePso(),
                                 static_cast<unsigned long long>(rva), rootParameterIndex,
                                 num32BitValues, destOffsetIn32BitValues,
                                 static_cast<unsigned long long>(sample));
            }
        }
    }
}

namespace {

template<UINT Slot, ComputeRootProbeSlot::Kind Kind, auto Stage, auto Accepts>
void SetComputeRootView(
    ScarlettCommandList* list, UINT rootParameterIndex, UINT64 bufferLocation,
    const char* operation, void* caller)
{
    if (FAILED(list->recordingStatus)) {
        return;
    }
    if (list->closed) {
        list->RecordFailure(operation, Slot, caller, DXGI_ERROR_INVALID_CALL,
                            rootParameterIndex, bufferLocation);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(list->stream);
    if (FAILED(streamHr)) {
        list->RecordFailure(operation, Slot, caller, streamHr, rootParameterIndex, bufferLocation);
        return;
    }
    (list->computeRecording.*Stage)(rootParameterIndex, bufferLocation);
    const bool traceEnabled = pc_compat::TraceEnabled();
    if (traceEnabled) {
        auto& probe = AcquireComputeProbeSlot(list);
        if (rootParameterIndex < probe.params.size()) {
            auto& slotParam = probe.params[rootParameterIndex];
            if (slotParam.kind != Kind || slotParam.value != bufferLocation) {
                slotParam = {Kind, bufferLocation, 0u};
            }
        }
    }
    if (!traceEnabled) {
        return;
    }
    const auto& activeRoot = list->computeRecording.ActiveRoot();
    if (activeRoot && (activeRoot.get()->*Accepts)(rootParameterIndex)) {
        return;
    }
    static std::atomic<UINT64> stagedCount{0};
    UINT64 sample = 0;
    if (ShouldSampleTrace(stagedCount, sample)) {
        const UINT_PTR rva = ResolveCallerRvaCached(caller);
        pc_compat::Trace("[pc_compat] Scarlett compute staged slot=0x%X list=%p pso=%p rva=0x%llX "
                         "p=%u va=0x%llX -> 0x00000000 (sample=%llu)",
                         Slot, list, list->computeRecording.ActiveTitlePso(),
                         static_cast<unsigned long long>(rva), rootParameterIndex,
                         static_cast<unsigned long long>(bufferLocation),
                         static_cast<unsigned long long>(sample));
    }
}

} // namespace

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootCbvX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation)
{
    SetComputeRootView<0x148, ComputeRootProbeSlot::Kind::Cbv,
                       &pc_compat::scarlett_compute::ComputeCommandRecording::StageRootCbv,
                       &pc_compat::scarlett_compute::RootSignatureCatalog::Entry::AcceptsRootCbv>(
        self, rootParameterIndex, bufferLocation, "SetComputeRootCbvX", _ReturnAddress());
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootSrvX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation)
{
    SetComputeRootView<0x158, ComputeRootProbeSlot::Kind::Srv,
                       &pc_compat::scarlett_compute::ComputeCommandRecording::StageRootSrv,
                       &pc_compat::scarlett_compute::RootSignatureCatalog::Entry::AcceptsRootSrv>(
        self, rootParameterIndex, bufferLocation, "SetComputeRootSrvX", _ReturnAddress());
}

void STDMETHODCALLTYPE ScarlettCommandList::SetComputeRootUavX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation)
{
    SetComputeRootView<0x168, ComputeRootProbeSlot::Kind::Uav,
                       &pc_compat::scarlett_compute::ComputeCommandRecording::StageRootUav,
                       &pc_compat::scarlett_compute::RootSignatureCatalog::Entry::AcceptsRootUav>(
        self, rootParameterIndex, bufferLocation, "SetComputeRootUavX", _ReturnAddress());
}

template<UINT Slot>
void ScarlettCommandList::DispatchCommon(
    ScarlettCommandList* self, const char* opName,
    UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ, UINT flags, void* caller)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure(opName, Slot, caller,
                            DXGI_ERROR_INVALID_CALL, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }
    const HRESULT streamHr = pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(streamHr)) {
        self->RecordFailure(opName, Slot, caller,
                            streamHr, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }
    GetPhaseProfileCounters().computeRecordingAttempts.fetch_add(1ull);
    // A zero group count is a legal no-op, not a missing producer.
    if (threadGroupCountX == 0u || threadGroupCountY == 0u || threadGroupCountZ == 0u) {
        return;
    }
    const void* const curTitlePso = self->computeRecording.ActiveTitlePso();

    HRESULT demandPsoHr = S_FALSE;
    auto activeComputePso = self->computeRecording.ActivePso();
    if (activeComputePso && (activeComputePso->dropOnly || activeComputePso->unavailableTranslation)) {
        pc_compat::d3d12_internal::AccumulateTranslatedComputePsoDropSample(
            activeComputePso.get(), curTitlePso, /*indirect=*/false);
        self->RecordFailure("DispatchX: missing compute translation", Slot, caller,
                            E_NOTIMPL, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }
    demandPsoHr = ResolveDemandedComputePipeline(*self);
    activeComputePso = self->computeRecording.ActivePso();
    if (activeComputePso && activeComputePso->translatedPlan &&
        activeComputePso->translatedPlan->memory.Required() &&
        !self->translatedPageDirectory) {
        auto& counters = pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters();
        counters.skipped.fetch_add(1ull, std::memory_order_relaxed);
        counters.skipSlotMemoryDirect.fetch_add(1ull, std::memory_order_relaxed);
        self->RecordFailure("DispatchX: slot-memory backing unavailable", Slot, caller,
                            E_NOTIMPL, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }
    const bool computePipelineUnavailable =
        (!activeComputePso || activeComputePso->pendingTranslation || !activeComputePso->pipeline);
    const auto activeHeaps = std::span<ID3D12DescriptorHeap* const>(
        self->activeDesktopDescriptorHeaps.data(), self->activeDesktopDescriptorHeapCount);

    if (computePipelineUnavailable) {
        if (demandPsoHr == E_PENDING && activeComputePso && activeComputePso->pendingTranslation) {
            auto& counters = pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters();
            counters.skipped.fetch_add(1ull, std::memory_order_relaxed);
            static std::atomic<uint64_t> pendingSkips{0ull};
            if (pc_compat::ShouldSampleHotTrace(pendingSkips)) {
                pc_compat::Trace("[pc_compat][compute-pending] dispatch skipped while PSO compiles; list=%p pso=%p",
                    self, curTitlePso);
            }
            UINT64 sha = 0;
            std::memcpy(&sha, activeComputePso->shaderHash.data(), sizeof(sha));
            sync_diag::Note(sync_diag::PendingComputeWork, sync_diag::Ptr(self->desktop.Get()),
                self->recordingGeneration, sync_diag::Ptr(curTitlePso), sha,
                threadGroupCountX, threadGroupCountY, threadGroupCountZ);
            // No dispatch was emitted. Do not poison subsequent recording.
            return;
        }
        self->RecordFailure("DispatchX: demanded compute PSO unavailable", Slot, caller,
                            FAILED(demandPsoHr) ? demandPsoHr : E_FAIL,
                            threadGroupCountX, threadGroupCountY, threadGroupCountZ);
        return;
    }

    pc_compat::scarlett_compute::ComputeCommandRecording::DispatchReport report{};
    bool mayMutateLiveBatchInputs = true;
    {
        auto& phase = GetPhaseProfileCounters();
        ScopedPhaseTimer timer(phase.computeDispatchTicks, &phase.computeDispatchCount);
        ComputeDispatchContext context(*self);
        ScopedActiveComputeRefreshList activeRefreshGuard(self, context.refresh.listGeneration);
        OptTranslatedComputeExec exec{};
        exec.groupsX = threadGroupCountX;
        exec.groupsY = threadGroupCountY;
        exec.groupsZ = threadGroupCountZ;
        exec.dispatchFlags = flags;
        report = RecordComputeWorkload(self, activeHeaps, exec, context, &mayMutateLiveBatchInputs);
    }
    if (report.outcome == pc_compat::scarlett_compute::ComputeCommandRecording::DispatchOutcome::RecordedNative) {
        self->desktopGraphicsRootClobbered = true;
        self->activeDesktopGraphicsRoot = nullptr;
        if (mayMutateLiveBatchInputs) {
            self->NotifyIndirectClampBarrierOrWrite(nullptr);
        }
        const UINT effectiveX = report.convertedThreadDimensions ? report.effectiveGroupsX : threadGroupCountX;
        const UINT effectiveY = report.convertedThreadDimensions ? report.effectiveGroupsY : threadGroupCountY;
        const UINT effectiveZ = report.convertedThreadDimensions ? report.effectiveGroupsZ : threadGroupCountZ;
        {
            const auto& activePso = self->computeRecording.ActivePso();
            const uint8_t* shaPtr = (activePso && activePso->translatedPlan)
                ? activePso->translatedPlan->sourceSha256.data()
                : nullptr;
            self->PushRecentOpTrace(1u, shaPtr, effectiveX, effectiveY, effectiveZ,
                                    static_cast<UINT64>(flags));
        }
        if (pc_compat::TraceEnabled()) {
            static std::atomic<UINT64> nativeCount{0};
            UINT64 sample = 0;
            if (ShouldSampleTrace(nativeCount, sample)) {
                pc_compat::Trace("[pc_compat] Scarlett compute native dispatch 0x%X list=%p pso=%p root=%p "
                                 "groups=(%u,%u,%u) threads=(%u,%u,%u) threadDims=%u flags=0x%X (sample=%llu)",
                                 Slot, self, self->computeRecording.ActiveTitlePso(),
                                 self->computeRecording.ActiveTitleRoot(),
                                 effectiveX, effectiveY, effectiveZ,
                                 threadGroupCountX, threadGroupCountY, threadGroupCountZ,
                                 report.convertedThreadDimensions ? 1u : 0u,
                                 flags, static_cast<unsigned long long>(sample));
                TraceComputeDispatchCountersSummary("native", sample);
            }
        }
        return;
    }
    if (pc_compat::TraceEnabled()) {
        TraceSampledComputeSkipDiagnostic(Slot, self, report, caller);
    }
    // A valid compute PSO is bound; drop only this individual dispatch on transient
    // resource/descriptor rejection rather than poisoning the entire command list.
}

template void ScarlettCommandList::DispatchCommon<0x70>(
    ScarlettCommandList* self, const char* opName,
    UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ, UINT flags, void* caller);
template void ScarlettCommandList::DispatchCommon<0x280>(
    ScarlettCommandList* self, const char* opName,
    UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ, UINT flags, void* caller);

HRESULT ResolveDemandedComputePipeline(ScarlettCommandList& list, bool* attemptedLazyResolve) noexcept
{
    namespace cache = pc_compat::translated_shader_cache;
    auto& recording = list.computeRecording;
    const auto& registry = list.computeRegistry;
    if (attemptedLazyResolve) {
        *attemptedLazyResolve = false;
    }
    const auto& active = recording.ActivePso();
    if (active && (active->dropOnly || active->unavailableTranslation)) {
        return E_NOTIMPL;
    }
    if (active && !active->pendingTranslation && active->pipeline) {
        return S_OK;
    }
    const void* const titlePso = recording.ActiveTitlePso();
    if (!titlePso || !registry) {
        return S_FALSE;
    }

    // Another recording thread may have published the PSO while this list was bound.
    const auto bindReady = [&]() noexcept {
        auto latest = registry->Find(titlePso);
        if (!latest || latest->pendingTranslation || !latest->pipeline ||
            latest->dropOnly || latest->unavailableTranslation) {
            return false;
        }
        recording.BindComputePipeline(latest, titlePso);
        return true;
    };
    if (bindReady()) {
        return S_OK;
    }
    if (attemptedLazyResolve) {
        *attemptedLazyResolve = true;
    }
    HRESULT hr = S_FALSE;
    auto& lazy = cache::LazyComputePsoRegistry::Global();
    if (auto mat = lazy.ResolveOnBind(titlePso, true,
                                      nullptr, &hr, /*unregisterOnResolve=*/false)) {
        hr = registry->AttachTranslatedOverlay(
            titlePso, mat->pipeline.Get(), mat->rootSignature.Get(), mat->plan);
        if (SUCCEEDED(hr)) {
            lazy.Unregister(titlePso);
        }
    }
    return bindReady() ? S_OK : (hr == S_OK ? E_FAIL : hr);
}

bool ScarlettCommandList::TryRecordTranslatedIndirectCompute(
    ID3D12CommandSignature* cmdSig, UINT maxCount, ID3D12Resource* clampedArgs,
    UINT64 clampedArgOffset, ID3D12Resource* countBuf, UINT64 countOffset,
    bool* outMayMutateLiveBatchInputs,
    bool mutatesRootConstants) noexcept
{
    if (outMayMutateLiveBatchInputs) {
        *outMayMutateLiveBatchInputs = true;
    }
    using namespace binding_detail;
    if (FAILED(recordingStatus) || closed || !desktop || !cmdSig || !clampedArgs || maxCount == 0u) {
        return false;
    }
    const D3D12_COMMAND_LIST_TYPE listType = desktop->GetType();
    if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
        listType != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        return false;
    }
    if (listType == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        RestoreTextureStates();
    }
    // The outer recorder invalidates native state when a clamp really runs.
    // Appending to an existing batch emits no clamp, so its bindings may survive.
    // The outer indirect recorder resolves demand before recording any clamp
    // or chunk. Do not wait a second time after modifying the native list.
    const auto activeComputePso = computeRecording.ActivePso();
    if (!activeComputePso || activeComputePso->pendingTranslation || !activeComputePso->pipeline ||
        !activeComputePso->translatedPlan || !activeComputePso->translatedRoot) {
        RecordFailure("ExecuteIndirectX: demanded compute PSO unavailable", 0x1E8,
                      _ReturnAddress(), E_FAIL, maxCount);
        return false;
    }
    const auto activeHeaps = std::span<ID3D12DescriptorHeap* const>(
        activeDesktopDescriptorHeaps.data(), activeDesktopDescriptorHeapCount);
    auto& phase = GetPhaseProfileCounters();
    ScopedPhaseTimer timer(phase.computeDispatchTicks, &phase.computeDispatchCount);
    ComputeDispatchContext context(*this);
    ScopedActiveComputeRefreshList activeRefreshGuard(this, context.refresh.listGeneration);
    OptTranslatedComputeExec exec{};
    exec.isIndirect = true;
    exec.mutatesRootConstants = mutatesRootConstants;
    exec.cmdSig = cmdSig;
    exec.maxCount = maxCount;
    exec.argBuffer = clampedArgs;
    exec.argOffset = clampedArgOffset;
    exec.countBuffer = countBuf;
    exec.countOffset = countOffset;
    const auto report = RecordComputeWorkload(
        this, activeHeaps, exec, context, outMayMutateLiveBatchInputs);
    if (report.outcome == pc_compat::scarlett_compute::ComputeCommandRecording::DispatchOutcome::RecordedNative) {
        {
            const uint8_t* shaPtr = (activeComputePso && activeComputePso->translatedPlan)
                ? activeComputePso->translatedPlan->sourceSha256.data()
                : nullptr;
            PushRecentOpTrace(2u, shaPtr, maxCount, static_cast<UINT32>(clampedArgOffset),
                              static_cast<UINT32>(countOffset), countBuf ? 1ull : 0ull);
        }
        desktopGraphicsRootClobbered = true;
        activeDesktopGraphicsRoot = nullptr;
        return true;
    }
    if (pc_compat::TraceEnabled()) {
        static std::atomic<UINT64> s_indirectSkipCount{0ull};
        UINT64 sample = 0ull;
        if (ShouldSampleTrace(s_indirectSkipCount, sample)) {
            pc_compat::Trace(
                "[pc_compat][translated-compute] indirect-skip reason=%s list=%p pso=%p maxCount=%u (sample=%llu)",
                report.reason ? report.reason : "unknown", this,
                computeRecording.ActiveTitlePso(), maxCount,
                static_cast<unsigned long long>(sample));
        }
    }
    // Drop only this indirect compute workload on transient resource/descriptor
    // rejection; TryRecordTranslatedExecuteIndirect records the skip without poisoning.
    return false;
}



} // namespace pc_compat::d3d12_internal
