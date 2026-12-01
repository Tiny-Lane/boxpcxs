#include "d3d12_xs_internal.h"
#include "binding/binding_internal.h"
#include "binding/cmdlist_binding_internal.h"
#include "binding/compute_pso_demand.h"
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
    const bool indexesGlobalHeap =
        (plan.cs.featureMask & pc_compat::translated_shader_cache::kFeatDirectHeap) != 0u;
    const UINT64 curDesktopEpoch = self->computeRecording.DesktopStateEpoch();
    const uint64_t curDirectMirrorEpoch = descriptors ? descriptors->DirectMirrorCacheEpoch() : 0ull;
    state.EnsureUavResCacheEpoch(descriptors, curDirectMirrorEpoch);
    const UINT rawThreadsX = (!execIn.isIndirect && convertedThreadDims) ? execIn.groupsX : 0u;
    const auto ambientRole =
        (activePso->ambientRole != pc_compat::translated_shader_cache::AmbientPassRole::None)
            ? activePso->ambientRole
            : plan.ambientRole;
    const bool hasAmbientHook =
        !execIn.isIndirect &&
        ambientRole != pc_compat::translated_shader_cache::AmbientPassRole::None &&
        pc_compat::ScarlettTranslatedAmbientPass::ShouldRunForBvhState(self->bvhRaytracingActive);
    const bool tracksBvhBuild = !execIn.isIndirect && self->bvhRaytracingActive &&
        self->translatedPageDirectory && IsBvh4Constructor(*activePso);
    const bool readsBvhState = self->bvhRaytracingActive &&
        std::any_of(plan.cs.userData.begin(), plan.cs.userData.end(), [](const auto& entry) {
            return entry.rootKind == pc_compat::translated_shader_cache::kRootKindOther &&
                   entry.otherCode == pc_compat::translated_shader_cache::kUserBvhEmpty;
        });
    if (!execIn.isIndirect && !indexesGlobalHeap && !plan.memory.Required() && !hasAmbientHook &&
        !tracksBvhBuild && !readsBvhState &&
        TryDispatchBindSameFast(
            self, desktop, state, *activePso, *activeRoot, plan,
            groupsX, groupsY, groupsZ, rawThreadsX,
            curDesktopEpoch, resolveCtx.registryEpoch, curDirectMirrorEpoch)) {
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
    std::array<ID3D12Resource*, 32u> uavBarrierResources{};
    UINT uavBarrierResCount = 0u;
    bool uavResOverflow = false;
    bool hasUnresolvedTableUav = false;
    bool anyUnscannedViewTable = false;
    std::array<const pc_compat::ScarlettDescriptorBridge::DynamicTableLease*, 16u> uavShadowLeases{};
    UINT uavShadowLeaseCount = 0u;
    std::array<OptDirectUavShadowTable, 16u> directUavShadowTables{};
    UINT directUavShadowTableCount = 0u;
    std::array<ID3D12Resource*, 16u> dispatchBoundAliasTwins{};
    UINT dispatchBoundAliasTwinCount = 0u;
    std::array<ID3D12Resource*, 16u> dispatchWrittenAliasSources{};
    UINT dispatchWrittenAliasSourceCount = 0u;
    const auto& aliasReg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    const bool hasActiveAliasTwins = aliasReg.HasActiveTwins();
    const UINT64 curAliasCreateSeq = aliasReg.CreationEpoch();

    bool bindSameEligible =
        !execIn.isIndirect && !indexesGlobalHeap && fallbackSamplerHeap == nullptr && !hasAmbientHook;
    std::array<OptComputeListState::BindSameTable, OptComputeListState::kMaxBindSameTables> candBindSameTables{};
    UINT candBindSameTableCount = 0u;

    auto addUavBarrierResource = [&](ID3D12Resource* res) noexcept {
        if (!res) {
            return;
        }
        for (UINT k = 0u; k < uavBarrierResCount; ++k) {
            if (uavBarrierResources[k] == res) {
                return;
            }
        }
        if (uavBarrierResCount < uavBarrierResources.size()) {
            uavBarrierResources[uavBarrierResCount++] = res;
        } else {
            uavResOverflow = true;
        }
    };
    auto addUavShadowLease = [&](const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lp) noexcept {
        if (!lp || lp->UavShadows().empty()) {
            return;
        }
        for (UINT k = 0u; k < uavShadowLeaseCount; ++k) {
            if (uavShadowLeases[k] == lp) {
                return;
            }
        }
        if (uavShadowLeaseCount < uavShadowLeases.size()) {
            uavShadowLeases[uavShadowLeaseCount++] = lp;
        }
    };
    auto addDirectUavShadowTable = [&](UINT64 handle, UINT count,
                                       OptComputeListState::TableCacheEntry* cacheEntry = nullptr) noexcept {
        if (handle == 0ull || count == 0u) {
            return;
        }
        for (UINT k = 0u; k < directUavShadowTableCount; ++k) {
            if (directUavShadowTables[k].titleHandle == handle) {
                if (count > directUavShadowTables[k].count) {
                    directUavShadowTables[k].count = count;
                }
                if (!directUavShadowTables[k].cacheEntry && cacheEntry) {
                    directUavShadowTables[k].cacheEntry = cacheEntry;
                }
                return;
            }
        }
        if (directUavShadowTableCount < directUavShadowTables.size()) {
            directUavShadowTables[directUavShadowTableCount++] =
                OptDirectUavShadowTable{handle, count, cacheEntry};
        }
    };
    auto recordTableScanUavs = [&](const OptComputeTableScan& s,
                                   std::array<ID3D12Resource*, 8u>* outCachedRes = nullptr,
                                   UINT* outCachedCount = nullptr,
                                   bool* outCachedOverflow = nullptr,
                                   bool* outCachedValid = nullptr) noexcept {
        if (outCachedCount) {
            *outCachedCount = 0u;
        }
        if (outCachedOverflow) {
            *outCachedOverflow = false;
        }
        if (outCachedValid) {
            *outCachedValid = false;
        }
        if (!s.hasUavToken) {
            if (outCachedValid) {
                *outCachedValid = true;
            }
            return;
        }
        bool allResolved = !s.uavSlotsOverflow;
        if (s.uavSlotsOverflow) {
            hasUnresolvedTableUav = true;
            if (outCachedOverflow) {
                *outCachedOverflow = true;
            }
        }
        UINT cachedCount = 0u;
        for (UINT u = 0u; u < s.uavSlotCount; ++u) {
            const auto& tok = s.uavTokens[u];
            if (ID3D12Resource* const cachedUav = state.FindCachedUavRes(tok)) {
                addUavBarrierResource(cachedUav);
                if (outCachedRes && cachedCount < outCachedRes->size()) {
                    (*outCachedRes)[cachedCount++] = cachedUav;
                }
                continue;
            }
            ComPtr<ID3D12Resource> uavRes;
            bool isNull = false;
            if (!pc_compat::scarlett_compute::ResolveComputeUavTokenResource(
                    descriptors, tok, uavRes, isNull)) {
                hasUnresolvedTableUav = true;
                allResolved = false;
                continue;
            }
            if (!isNull && uavRes) {
                if (!self->computeRecording.RetainExternalObject(uavRes.Get())) {
                    hasUnresolvedTableUav = true;
                    allResolved = false;
                    continue;
                }
                state.StoreCachedUavRes(tok, uavRes.Get());
                addUavBarrierResource(uavRes.Get());
                if (outCachedRes && cachedCount < outCachedRes->size()) {
                    (*outCachedRes)[cachedCount++] = uavRes.Get();
                }
            }
        }
        if (outCachedCount) {
            *outCachedCount = cachedCount;
        }
        if (outCachedValid) {
            *outCachedValid = allResolved;
        }
    };
    auto maybeRefreshTableUma = [&](UINT64 titleHandle, UINT resolvedCount,
                                    const OptComputeTableScan* scan) noexcept {
        if (!tableRefreshCtx.resourceRegistry || !descriptors) {
            return;
        }
        UINT scanCount = resolvedCount;
        uint64_t dLo = 0ull;
        uint64_t dHi = 0ull;
        if (scan && scan->valid) {
            scanCount = (scan->populatedEnd > 0u) ? (std::min)(scan->populatedEnd, resolvedCount) : resolvedCount;
            if (scanCount == 0u) {
                return;
            }
            // RefreshTranslatedTableUmaBuffers only inspects kCpuMirrorKindSrv / kCpuMirrorKindLazySrv
            // tokens within [0, umaWindow), where umaWindow is 256 for tableCount > 1024 and
            // min(tableCount, 512) otherwise; non-token slots, CBVs, UAVs, and trailing slots are no-ops.
            const UINT umaWindow = (scanCount > 1024u) ? 256u : (std::min)(scanCount, 512u);
            if (!scan->hasSrvOrLazySrvToken && scan->scannedCount >= umaWindow) {
                return;
            }
            if (umaWindow <= 64u) {
                if (scan->umaSrv64Count == 0u) {
                    return;
                }
                if (umaWindow >= scan->umaSrvLastSlot64) {
                    if (state.AlreadyRefreshedUmaBySrvDigest(
                            scan->umaSrv64Count, scan->umaSrv64DigestLo, scan->umaSrv64DigestHi,
                            curDirectMirrorEpoch, resolveCtx.registryEpoch)) {
                        return;
                    }
                    ScopedPhaseTimer subTblUma(GetPhaseProfileCounters().computeSubTblUmaTicks);
                    (void)RefreshTranslatedTableUmaBuffers(
                        tableRefreshCtx, descriptors, titleHandle, scan->umaSrvLastSlot64);
                    state.RecordUmaRefreshBySrvDigest(
                        scan->umaSrv64Count, scan->umaSrv64DigestLo, scan->umaSrv64DigestHi,
                        curDirectMirrorEpoch, resolveCtx.registryEpoch);
                    return;
                }
            } else if (umaWindow <= 128u) {
                if (scan->umaSrv128Count == 0u) {
                    return;
                }
                if (umaWindow >= scan->umaSrvLastSlot128) {
                    if (state.AlreadyRefreshedUmaBySrvDigest(
                            scan->umaSrv128Count, scan->umaSrv128DigestLo, scan->umaSrv128DigestHi,
                            curDirectMirrorEpoch, resolveCtx.registryEpoch)) {
                        return;
                    }
                    ScopedPhaseTimer subTblUma(GetPhaseProfileCounters().computeSubTblUmaTicks);
                    (void)RefreshTranslatedTableUmaBuffers(
                        tableRefreshCtx, descriptors, titleHandle, scan->umaSrvLastSlot128);
                    state.RecordUmaRefreshBySrvDigest(
                        scan->umaSrv128Count, scan->umaSrv128DigestLo, scan->umaSrv128DigestHi,
                        curDirectMirrorEpoch, resolveCtx.registryEpoch);
                    return;
                }
            }
            if (scanCount == scan->populatedEnd && scan->populatedEnd > 0u) {
                dLo = scan->populatedDigestLo;
                dHi = scan->populatedDigestHi;
            } else {
                dLo = scan->tokenDigestLo;
                dHi = scan->tokenDigestHi;
            }
        }
        const bool canMemoize = scan && scan->valid;
        if (canMemoize && state.AlreadyRefreshedUma(
                titleHandle, scanCount, dLo, dHi, curDirectMirrorEpoch, resolveCtx.registryEpoch)) {
            return;
        }
        ScopedPhaseTimer subTblUma(GetPhaseProfileCounters().computeSubTblUmaTicks);
        (void)RefreshTranslatedTableUmaBuffers(tableRefreshCtx, descriptors, titleHandle, scanCount);
        if (canMemoize) {
            state.RecordUmaRefresh(
                titleHandle, scanCount, dLo, dHi, curDirectMirrorEpoch, resolveCtx.registryEpoch);
        }
    };
    auto recordBindSameTableCandidate = [&](UINT64 titleHandle, UINT resolvedCount,
                                            const OptComputeTableScan& scan,
                                            size_t leaseIdx,
                                            const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* leasePtr,
                                            bool isDirectVis) noexcept {
        if (!bindSameEligible) {
            return;
        }
        if (!scan.valid || !scan.cacheable ||
            (scan.hasCbvToken && scan.cbvSliceCount > OptComputeListState::kMaxBindSameCbvSlices) ||
            candBindSameTableCount >= OptComputeListState::kMaxBindSameTables) {
            bindSameEligible = false;
            return;
        }
        const UINT verifyCount = (resolvedCount <= 64u)
            ? resolvedCount
            : (std::min)(resolvedCount, (std::max)(scan.populatedEnd, 64u));
        if (verifyCount == 0u || verifyCount > 256u) {
            bindSameEligible = false;
            return;
        }
        uint64_t pLo = 0ull;
        uint64_t pHi = 0ull;
        if (verifyCount == scan.scannedCount) {
            pLo = scan.tokenDigestLo;
            pHi = scan.tokenDigestHi;
        } else if (verifyCount == 64u && scan.scannedCount >= 64u) {
            pLo = scan.prefix64Lo;
            pHi = scan.prefix64Hi;
        } else if (verifyCount == scan.populatedEnd && scan.populatedEnd > 0u) {
            pLo = scan.populatedDigestLo;
            pHi = scan.populatedDigestHi;
        } else if (!HashOptTableTokenPrefix(titleHandle, verifyCount, pLo, pHi)) {
            bindSameEligible = false;
            return;
        }
        auto& bt = candBindSameTables[candBindSameTableCount++];
        bt = {};
        bt.titleHandle = titleHandle;
        bt.verifyCount = verifyCount;
        bt.prefixDigestLo = pLo;
        bt.prefixDigestHi = pHi;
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
                    appendUniqueAddr(writtenAddrs, writtenAddrCount, staged.titleVa);
                }
            }
        }
        // Translated kFeatSlotMemory builders lower title root descriptors into
        // kUserRootAddressLo/Hi (and ray-traversal shaders lower table views into
        // kUserViewAddressLo/Hi), leaving plan.rootDescriptors empty. Inspect both
        // to open UAV bindings for writes and map referenced pages.
        bool hasRootAddrUd = false;
        bool hasViewAddrUd = false;
        bool hasTableUd = false;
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
                                appendUniqueAddr(writtenAddrs, writtenAddrCount, staged.titleVa);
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
                            appendUniqueAddr(writtenAddrs, writtenAddrCount, viewVa);
                        }
                    }
                }
            }
        }
        const bool isBuilderDispatch =
            (writtenAddrCount > 0u) ||
            (hasRootAddrUd && !hasViewAddrUd && !hasTableUd) ||
            (!hasTableUd && !hasViewAddrUd && plan.cs.tableSpans.empty());
        if (isBuilderDispatch && writtenAddrCount == 0u && activeRoot) {
            const UINT paramLimit = static_cast<UINT>((std::min)(
                activeRoot->params.size(),
                static_cast<size_t>(pc_compat::scarlett_compute::ComputeCommandRecording::kMaxRootTables)));
            for (UINT slot = 0u; slot < paramLimit; ++slot) {
                const auto staged = self->computeRecording.GetStagedRootDescriptor(slot);
                if (staged.bound && staged.titleVa != 0ull &&
                    isRootSlotUav(static_cast<uint8_t>(slot), staged.type)) {
                    appendUniqueAddr(rootAddrs, rootAddrCount, staged.titleVa);
                    appendUniqueAddr(writtenAddrs, writtenAddrCount, staged.titleVa);
                }
            }
        }
        std::array<uint32_t, 64u> rootConsts{};
        size_t rootConstCount = 0u;
        {
            for (UINT slot = 0u;
                 slot < pc_compat::scarlett_compute::StagedRootConstants::kMaxParams &&
                 rootConstCount < rootConsts.size();
                 ++slot) {
                const UINT32* ptr = nullptr;
                UINT cnt = 0u;
                if (self->computeRecording.TryGetStagedConstantsPadded(static_cast<uint8_t>(slot), ptr, cnt) && ptr) {
                    // Separate root parameters: never synthesize a 64-bit
                    // pointer from the last dword of one and first of another.
                    const UINT take = (std::min)(cnt, static_cast<UINT>(rootConsts.size() - rootConstCount));
                    for (UINT ci = 0u; ci < take; ++ci) {
                        rootConsts[rootConstCount++] = ptr[ci];
                    }
                    if (rootConstCount < rootConsts.size()) rootConsts[rootConstCount++] = 0u;
                }
            }
        }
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
        memReq.rootConstants = rootConsts.data();
        memReq.rootConstantCount = rootConstCount;
        memReq.isBuilder = isBuilderDispatch;
        memReq.recordingReferences = std::addressof(self->slotMemoryReferences);
        if (tracksBvhBuild) {
            memReq.bvhOutput = pc_compat::FindSlotMemoryBvhBuildOutput(self->computeRecording);
            if (memReq.bvhOutput.titleAddress != 0ull) {
                memReq.bvhCompletion = &slotMemoryBvhCompletion;
            }
        }
        memBinding = pageDir->PrepareForDispatch(memReq);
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

    const bool planHasHalfViews =
        (((plan.featureMask | plan.cs.featureMask) & pc_compat::translated_shader_cache::kFeatHalfViews) != 0u) ||
        plan.cs.HasHalfViews();
    bool halfViewsPreValid = true;
    if (planHasHalfViews) {
        bindSameEligible = false;
        if (!plan.cs.HasHalfViews()) {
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

    const bool udOk = halfViewsPreValid && pc_compat::translated_shader_cache::FillTranslatedUserDataDwords(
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
            const auto stagedTable = self->computeRecording.GetStagedTable(titleSlot);
            if (!stagedTable.bound || !descriptors) {
                udFailSubcase = UdFailSubcase::TableUnbound;
                return false;
            }
            const UINT64 titleHandle = stagedTable.titleHandle;
            const bool boundedTable =
                activeRoot->AcceptsDescriptorTable(titleSlot) &&
                !activeRoot->params[titleSlot].tableHasUnboundedRange &&
                activeRoot->params[titleSlot].tableDescriptorCount != 0u;
            const bool rootHasCbv = activeRoot->TableHasCbvRange(titleSlot);
            const auto shaderSpan = plan.cs.TableSpan(titleSlot);
            constexpr UINT kMaxBoundedFullSpan = 4096u;
            const UINT rawBoundedCount = boundedTable
                ? activeRoot->params[titleSlot].tableDescriptorCount
                : 0u;
            std::array<uint32_t, 64u> halfViewSlots{};
            uint32_t halfViewCount = 0u;
            uint32_t halfRequiredSpan = 0u;
            uint32_t halfUnalignedCount = 0u;
            if (planHasHalfViews) {
                if (!pc_compat::CollectHalfViewRelativeSlotsForTable(
                        plan.cs.halfViews, titleSlot, 0u,
                        halfViewSlots.data(), static_cast<uint32_t>(halfViewSlots.size()),
                        halfViewCount, &halfRequiredSpan, &halfUnalignedCount) ||
                    halfUnalignedCount != 0u) {
                    udFailSubcase = UdFailSubcase::TableResolve;
                    udTableResolveHr = E_INVALIDARG;
                    tableFailure = "half-view-invalid-places";
                    return false;
                }
            }
            const std::span<const uint32_t> halfViewRelSlots(halfViewSlots.data(), halfViewCount);
            const bool slotHasHalfViews = !halfViewRelSlots.empty();
            if (slotHasHalfViews && (halfRequiredSpan == 0u || halfRequiredSpan > kMaxBoundedFullSpan)) {
                udFailSubcase = UdFailSubcase::TableResolve;
                udTableResolveHr = E_INVALIDARG;
                tableFailure = "half-view-invalid-span";
                return false;
            }
            const uint64_t halfViewSig = pc_compat::ComputeHalfViewOverrideSignature(halfViewRelSlots);
            UINT tableCount = 0u;
            if (shaderSpan.descriptors != 0u) {
                tableCount = (std::min)(shaderSpan.descriptors, kMaxBoundedFullSpan);
            } else if (boundedTable) {
                tableCount = (std::min)(rawBoundedCount, kMaxBoundedFullSpan);
            } else {
                tableCount = activeRoot->EstimateTableDescriptorCount(titleSlot, 64u, kMaxBoundedFullSpan);
            }
            if (slotHasHalfViews) {
                tableCount = (std::max)(tableCount, halfRequiredSpan);
            }
            if (hasAmbientHook) {
                using AP = pc_compat::ScarlettTranslatedAmbientPass;
                using AR = AP::Role;
                UINT minAmbientSlots = 0u;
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
            const bool shaderMayReadCbv = shaderSpan.descriptors != 0u
                ? shaderSpan.hasCbv
                : rootHasCbv;
            const bool reqFullSpan =
                slotHasHalfViews ||
                (shaderSpan.descriptors != 0u && shaderSpan.descriptors <= kMaxBoundedFullSpan) ||
                (boundedTable && rawBoundedCount <= kMaxBoundedFullSpan);
            failedRequestedCount = tableCount;
            failedHalfSpan = halfRequiredSpan;
            for (UINT c = 0u; c < dispatchTableCount; ++c) {
                if (dispatchTables[c].titleHandle == titleHandle &&
                    dispatchTables[c].requestedCount == tableCount &&
                    dispatchTables[c].halfViewSig == halfViewSig &&
                    (!reqFullSpan || dispatchTables[c].resolvedCount >= tableCount) &&
                    (dispatchTables[c].isSampler || !shaderMayReadCbv || dispatchTables[c].cbvVerified)) {
                    outHeapIndex = dispatchTables[c].heapIndex;
                    outIsSampler = dispatchTables[c].isSampler;
                    if (hasAmbientHook && !outIsSampler && titleSlot < ambientTables.size()) {
                        ambientTables[titleSlot] = {
                            true, titleHandle, outHeapIndex, dispatchTables[c].resolvedCount};
                    }
                    return true;
                }
            }

            // L1 fast path for Sampler tables (direct-visible, immutable mapping per list).
            if (!slotHasHalfViews) {
                if (const auto* l1 = state.FindTable(titleHandle, tableCount)) {
                if (l1->isSampler && l1->heap == state.samplerHeap) {
                    outHeapIndex = l1->heapIndex;
                    outIsSampler = true;
                    if (dispatchTableCount < dispatchTables.size()) {
                        dispatchTables[dispatchTableCount++] =
                            OptResolvedTableInfo{titleHandle, tableCount, l1->heapIndex, true, 0ull, l1->resolvedCount};
                    }
                    return true;
                }
                }
            }

            const bool cpuMirrorOn = descriptors->CpuCopyMirrorEnabled();
            OptComputeTableScan scan{};
            if (cpuMirrorOn && tableCount <= kMaxBoundedFullSpan) {
                const bool allowEarlyStop = !reqFullSpan && !shaderMayReadCbv &&
                    shaderSpan.descriptors == 0u && !boundedTable;
                scan = ScanOptComputeTableTokens(titleHandle, tableCount, allowEarlyStop);
            }
            // Only a complete scan can prove that the table has no CBVs.
            const bool cbvsAbsent = scan.valid && scan.scannedCount == tableCount &&
                !scan.hasCbvToken && !scan.hasNonTokenNonZero;
            const bool effectiveRequireCbvSnapshot =
                (shaderMayReadCbv || (shaderSpan.descriptors == 0u && scan.hasCbvToken)) && !cbvsAbsent;
            const bool cbvVerified = cbvsAbsent || effectiveRequireCbvSnapshot;
            if (cpuMirrorOn && tableCount <= kMaxBoundedFullSpan) {
                if (scan.valid && scan.cacheable) {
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
                        if ((directHit || leaseHit) && halfSpanOk &&
                            (plan.viewHeapLimit == 0u || cached->heapIndex < plan.viewHeapLimit)) {
                            if (cached->uavResValid) {
                                if (cached->uavResOverflow) {
                                    hasUnresolvedTableUav = true;
                                } else {
                                    for (UINT u = 0u; u < cached->uavResCount; ++u) {
                                        addUavBarrierResource(cached->uavRes[u]);
                                    }
                                }
                            } else if (scan.hasUavToken) {
                                recordTableScanUavs(scan);
                            }
                            if (scan.hasNonTokenNonZero) {
                                anyUnscannedViewTable = true;
                            }
                            if (leaseHit) {
                                addUavShadowLease(self->dynamicTableLeases[cached->leaseIndex].Get());
                            } else if (directHit) {
                                const bool mayHaveNewPendingRaw =
                                    !scan.hasAnyToken || scan.hasNonTokenNonZero ||
                                    (scan.hasPendingRawToken &&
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
                                    (cached->hasUavToken || scan.hasUavToken ||
                                     scan.hasSrvOrLazySrvToken || scan.hasNonTokenNonZero)) {
                                    addDirectUavShadowTable(titleHandle, cached->resolvedCount, cached);
                                }
                            }
                            maybeRefreshTableUma(titleHandle, cached->resolvedCount, &scan);
                            if (hasActiveAliasTwins) {
                                if (!cached->aliasScanValid || cached->aliasTwinCreateSeq != curAliasCreateSeq) {
                                    cached->boundAliasTwinCount = 0u;
                                    cached->writtenAliasSourceCount = 0u;
                                    bool allSrvsResolved = false;
                                    ScanOptTableForAliasTwinsAndSources(
                                        self, descriptors, titleHandle, cached->resolvedCount,
                                        cached->boundAliasTwins.data(),
                                        static_cast<UINT>(cached->boundAliasTwins.size()),
                                        cached->boundAliasTwinCount,
                                        cached->writtenAliasSources.data(),
                                        static_cast<UINT>(cached->writtenAliasSources.size()),
                                        cached->writtenAliasSourceCount,
                                        &scan,
                                        cached->uavRes.data(),
                                        cached->uavResCount,
                                        cached->uavResValid && !cached->uavResOverflow,
                                        &allSrvsResolved);
                                    cached->aliasTwinCreateSeq = curAliasCreateSeq;
                                    cached->aliasScanValid = allSrvsResolved;
                                }
                                for (UINT ti = 0u; ti < cached->boundAliasTwinCount; ++ti) {
                                    AppendUniqueAliasResource(
                                        cached->boundAliasTwins[ti],
                                        dispatchBoundAliasTwins.data(),
                                        static_cast<UINT>(dispatchBoundAliasTwins.size()),
                                        dispatchBoundAliasTwinCount);
                                }
                                for (UINT si = 0u; si < cached->writtenAliasSourceCount; ++si) {
                                    AppendUniqueAliasResource(
                                        cached->writtenAliasSources[si],
                                        dispatchWrittenAliasSources.data(),
                                        static_cast<UINT>(dispatchWrittenAliasSources.size()),
                                        dispatchWrittenAliasSourceCount);
                                }
                            }
                            const UINT effectiveBindSameCount = (std::min)(cached->resolvedCount, tableCount);
                            if (hasActiveAliasTwins && !cached->aliasScanValid) {
                                bindSameEligible = false;
                            } else {
                                recordBindSameTableCandidate(
                                    titleHandle, effectiveBindSameCount, scan,
                                    cached->leaseIndex, cached->leasePtr, directHit);
                            }
                            outHeapIndex = cached->heapIndex;
                            outIsSampler = false;
                            if (hasAmbientHook && titleSlot < ambientTables.size()) {
                                ambientTables[titleSlot] = {
                                    true, titleHandle, cached->heapIndex, cached->resolvedCount};
                            }
                            if (dispatchTableCount < dispatchTables.size()) {
                                dispatchTables[dispatchTableCount++] = OptResolvedTableInfo{
                                    titleHandle, tableCount, cached->heapIndex, false,
                                    halfViewSig, cached->resolvedCount, cached->cbvVerified};
                            }
                            return true;
                        }
                    }
                }
            }

            D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle{};
            ID3D12DescriptorHeap* visibleHeap = nullptr;
            UINT heapIdx = 0u;
            D3D12_DESCRIPTOR_HEAP_TYPE heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease;
            UINT resolvedCount = tableCount;
            if (!reqFullSpan && scan.valid && scan.earlyStopped) {
                resolvedCount = (std::min)(tableCount, (std::max)(scan.populatedEnd, 256u));
            }
            {
            ScopedPhaseTimer subUdRes(GetPhaseProfileCounters().computeSubUdResolveTicks);
            udTableResolveHr = descriptors->ResolveGpuTableForTranslated(
                titleHandle, resolvedCount, gpuHandle,
                &visibleHeap, &heapIdx, &heapType, &lease,
                reqFullSpan, effectiveRequireCbvSnapshot, halfViewRelSlots);
            if (udTableResolveHr == E_OUTOFMEMORY) {
                pc_compat::scarlett_compute::NotifyBridgeLeaseOom(descriptors);
                udTableResolveHr = descriptors->ResolveGpuTableForTranslated(
                    titleHandle, resolvedCount, gpuHandle,
                    &visibleHeap, &heapIdx, &heapType, &lease,
                    reqFullSpan, effectiveRequireCbvSnapshot, halfViewRelSlots);
            }
            if (udTableResolveHr == E_OUTOFMEMORY && !reqFullSpan) {
                static constexpr UINT kStepDownCounts[] = {256u, 64u};
                for (const UINT stepCount : kStepDownCounts) {
                    if (stepCount >= resolvedCount) {
                        continue;
                    }
                    const HRESULT retryHr = descriptors->ResolveGpuTableForTranslated(
                        titleHandle, stepCount, gpuHandle,
                        &visibleHeap, &heapIdx, &heapType, &lease,
                        false, effectiveRequireCbvSnapshot, halfViewRelSlots);
                    if (SUCCEEDED(retryHr) && visibleHeap) {
                        udTableResolveHr = retryHr;
                        resolvedCount = stepCount;
                        break;
                    }
                    udTableResolveHr = retryHr;
                    if (retryHr != E_OUTOFMEMORY) {
                        break;
                    }
                }
            }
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
            if (isSampler) {
                OptComputeListState::TableCacheEntry ce{};
                ce.valid = true;
                ce.isSampler = true;
                ce.isDirectVisible = true;
                ce.requestedCount = tableCount;
                ce.resolvedCount = resolvedCount;
                ce.titleHandle = titleHandle;
                ce.heap = visibleHeap;
                ce.heapIndex = heapIdx;
                state.InsertTable(ce);
            } else {
                const bool isDirectVis = (storedLeasePtr == nullptr);
                OptComputeListState::TableCacheEntry* insertedCacheEntry = nullptr;
                if (scan.valid) {
                    std::array<ID3D12Resource*, 8u> cachedUavRes{};
                    UINT cachedUavCount = 0u;
                    bool cachedUavOverflow = false;
                    bool cachedUavValid = false;
                    std::array<ID3D12Resource*, 8u> tableBoundTwins{};
                    UINT tableBoundTwinCount = 0u;
                    std::array<ID3D12Resource*, 8u> tableWrittenSources{};
                    UINT tableWrittenSourceCount = 0u;
                    bool tableAliasScanValid = false;

                    const bool canUseTokenMeta = (resolvedCount >= scan.populatedEnd);
                    OptComputeListState::TokenMetaEntry* tokenMeta = canUseTokenMeta
                        ? state.FindTokenMeta(
                              titleHandle, scan.populatedEnd,
                              scan.nonCbvPopulatedDigestLo, scan.nonCbvPopulatedDigestHi,
                              curDirectMirrorEpoch)
                        : nullptr;
                    const bool reusedUavs = (tokenMeta != nullptr && tokenMeta->uavResValid);
                    if (reusedUavs) {
                        cachedUavValid = true;
                        cachedUavOverflow = tokenMeta->uavResOverflow;
                        cachedUavCount = tokenMeta->uavResCount;
                        cachedUavRes = tokenMeta->uavRes;
                        if (cachedUavOverflow) {
                            hasUnresolvedTableUav = true;
                        } else {
                            for (UINT u = 0u; u < cachedUavCount; ++u) {
                                addUavBarrierResource(cachedUavRes[u]);
                            }
                        }
                    } else if (scan.hasUavToken) {
                        recordTableScanUavs(
                            scan,
                            &cachedUavRes, &cachedUavCount, &cachedUavOverflow, &cachedUavValid);
                    } else {
                        cachedUavValid = true;
                    }
                    if (scan.hasNonTokenNonZero) {
                        anyUnscannedViewTable = true;
                    }
                    bool reusedAlias = false;
                    if (hasActiveAliasTwins) {
                        if (tokenMeta && tokenMeta->aliasScanValid &&
                            tokenMeta->aliasTwinCreateSeq == curAliasCreateSeq) {
                            reusedAlias = true;
                            tableAliasScanValid = true;
                            tableBoundTwinCount = tokenMeta->boundAliasTwinCount;
                            tableBoundTwins = tokenMeta->boundAliasTwins;
                            tableWrittenSourceCount = tokenMeta->writtenAliasSourceCount;
                            tableWrittenSources = tokenMeta->writtenAliasSources;
                        } else {
                            bool allSrvsResolved = false;
                            ScanOptTableForAliasTwinsAndSources(
                                self, descriptors, titleHandle, resolvedCount,
                                tableBoundTwins.data(), static_cast<UINT>(tableBoundTwins.size()),
                                tableBoundTwinCount,
                                tableWrittenSources.data(), static_cast<UINT>(tableWrittenSources.size()),
                                tableWrittenSourceCount,
                                &scan,
                                cachedUavRes.data(),
                                cachedUavCount,
                                cachedUavValid && !cachedUavOverflow,
                                &allSrvsResolved);
                            tableAliasScanValid = allSrvsResolved;
                        }
                        for (UINT ti = 0u; ti < tableBoundTwinCount; ++ti) {
                            AppendUniqueAliasResource(
                                tableBoundTwins[ti],
                                dispatchBoundAliasTwins.data(),
                                static_cast<UINT>(dispatchBoundAliasTwins.size()),
                                dispatchBoundAliasTwinCount);
                        }
                        for (UINT si = 0u; si < tableWrittenSourceCount; ++si) {
                            AppendUniqueAliasResource(
                                tableWrittenSources[si],
                                dispatchWrittenAliasSources.data(),
                                static_cast<UINT>(dispatchWrittenAliasSources.size()),
                                dispatchWrittenAliasSourceCount);
                        }
                    }
                    const bool tokenMetaDirty =
                        (tokenMeta == nullptr) ||
                        (!reusedUavs && cachedUavValid) ||
                        (hasActiveAliasTwins && !reusedAlias && tableAliasScanValid);
                    if (canUseTokenMeta && tokenMetaDirty && (cachedUavValid || tableAliasScanValid)) {
                        OptComputeListState::TokenMetaEntry tm{};
                        tm.valid = true;
                        tm.uavResValid = cachedUavValid;
                        tm.uavResOverflow = cachedUavOverflow;
                        tm.aliasScanValid = hasActiveAliasTwins ? tableAliasScanValid : false;
                        tm.populatedEnd = scan.populatedEnd;
                        tm.uavResCount = cachedUavCount;
                        tm.boundAliasTwinCount = tableBoundTwinCount;
                        tm.writtenAliasSourceCount = tableWrittenSourceCount;
                        tm.titleHandle = titleHandle;
                        tm.nonCbvDigestLo = scan.nonCbvPopulatedDigestLo;
                        tm.nonCbvDigestHi = scan.nonCbvPopulatedDigestHi;
                        tm.directMirrorEpoch = curDirectMirrorEpoch;
                        tm.aliasTwinCreateSeq = hasActiveAliasTwins ? curAliasCreateSeq : 0ull;
                        tm.uavRes = cachedUavRes;
                        tm.boundAliasTwins = tableBoundTwins;
                        tm.writtenAliasSources = tableWrittenSources;
                        (void)state.UpsertTokenMeta(tm);
                    }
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
                            ce.uavResValid = cachedUavValid;
                            ce.uavResOverflow = cachedUavOverflow;
                            ce.uavShadowChecked = false;
                            ce.hasDirectUavShadows = true;
                            ce.uavResCount = cachedUavCount;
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
                            ce.uavRes = cachedUavRes;
                            ce.aliasTwinCreateSeq = hasActiveAliasTwins ? curAliasCreateSeq : 0ull;
                            ce.aliasScanValid = hasActiveAliasTwins ? tableAliasScanValid : false;
                            ce.boundAliasTwinCount = tableBoundTwinCount;
                            ce.boundAliasTwins = tableBoundTwins;
                            ce.writtenAliasSourceCount = tableWrittenSourceCount;
                            ce.writtenAliasSources = tableWrittenSources;
                            insertedCacheEntry = state.InsertTable(ce);
                        }
                        if (hasActiveAliasTwins && !tableAliasScanValid) {
                            bindSameEligible = false;
                        } else {
                            recordBindSameTableCandidate(
                                titleHandle, resolvedCount, scan,
                                storedLeaseIdx, storedLeasePtr, isDirectVis);
                        }
                    } else {
                        anyUnscannedViewTable = true;
                        bindSameEligible = false;
                    }
                } else {
                    anyUnscannedViewTable = true;
                    bindSameEligible = false;
                    if (hasActiveAliasTwins) {
                        ScanOptTableForAliasTwinsAndSources(
                            self, descriptors, titleHandle, resolvedCount,
                            dispatchBoundAliasTwins.data(),
                            static_cast<UINT>(dispatchBoundAliasTwins.size()),
                            dispatchBoundAliasTwinCount,
                            dispatchWrittenAliasSources.data(),
                            static_cast<UINT>(dispatchWrittenAliasSources.size()),
                            dispatchWrittenAliasSourceCount);
                    }
                }
                if (isDirectVis && (!scan.valid || scan.hasUavToken ||
                                    scan.hasSrvOrLazySrvToken || scan.hasNonTokenNonZero)) {
                    addDirectUavShadowTable(titleHandle, resolvedCount, insertedCacheEntry);
                }
                maybeRefreshTableUma(titleHandle, resolvedCount, scan.valid ? &scan : nullptr);
            }
            outHeapIndex = heapIdx;
            outIsSampler = isSampler;
            if (hasAmbientHook && !isSampler && titleSlot < ambientTables.size()) {
                ambientTables[titleSlot] = {true, titleHandle, heapIdx, resolvedCount};
            }
            if (dispatchTableCount < dispatchTables.size()) {
                dispatchTables[dispatchTableCount++] = OptResolvedTableInfo{
                    titleHandle, tableCount, heapIdx, isSampler, halfViewSig, resolvedCount, cbvVerified};
            }
            return true;
        },
        udDwords, udCount, &failedUdSlot, &udFailReason, &specialCtx);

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
            addUavBarrierResource(resolved.resource.Get());
        }
        resolvedVas[i] = std::move(resolved);
    }

    if (descriptors && state.viewHeap &&
        (plan.cs.featureMask & (pc_compat::translated_shader_cache::kFeatDirectHeap |
                                pc_compat::translated_shader_cache::kFeatSlotStrides)) != 0u) {
        // Only bindless compute shaders (kFeatDirectHeap) dynamically index
        // ResourceDescriptorHeap[computed_idx] outside bound root tables; non-bindless
        // dispatches already materialize their exact bound table ranges above.
        if (indexesGlobalHeap && descriptors->HasAnyShaderVisiblePendingRawDirty()) {
            ScopedPhaseTimer subMatDirty(GetPhaseProfileCounters().computeSubMatDirtyTicks);
            (void)descriptors->MaterializeDirtyForVisibleHeap(state.viewHeap);
        }
        if ((plan.cs.featureMask & pc_compat::translated_shader_cache::kFeatSlotStrides) != 0u) {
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

    static thread_local std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry> s_optUavShadowScratch;
    static thread_local std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry> s_optUavShadowTmp;
    std::array<const pc_compat::ScarlettDescriptorBridge::UavShadowEntry*, 32u> syncedUavEntries{};
    UINT syncedUavShadowCount = 0u;
    {
    ScopedPhaseTimer subUavShadow(GetPhaseProfileCounters().computeSubUavShadowTicks);
    CollectAndSyncOptUavShadows(
        self, desktop, tableRefreshCtx, descriptors, isComputeQueueList,
        uavShadowLeases, uavShadowLeaseCount,
        directUavShadowTables, directUavShadowTableCount,
        s_optUavShadowScratch, s_optUavShadowTmp,
        syncedUavEntries, syncedUavShadowCount);
    }
    if (syncedUavShadowCount > 0u) {
        bindSameEligible = false;
        state.InvalidateBindFilter();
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
        bindRootVaIfChanged(rd.desktopParamIndex, rd.paramType, resolvedVas[i].gpuVirtualAddress);
    }
    if (dispatchBoundAliasTwinCount > 0u) {
        SyncCrossFormatAliasTwinsBeforeCompute(
            self, desktop,
            dispatchBoundAliasTwins.data(), dispatchBoundAliasTwinCount,
            uavBarrierResources.data(), uavBarrierResCount);
    }
    const size_t smallReadbackIndex = smallSlotMemoryWriteVa
        ? BeginSmallSlotMemoryReadback(self, smallSlotMemoryWriteVa) : SIZE_MAX;
    if (execIn.isIndirect) {
        desktop->ExecuteIndirect(
            execIn.cmdSig, execIn.maxCount,
            execIn.argBuffer, execIn.argOffset,
            execIn.countBuffer, execIn.countOffset);
    } else {
        desktop->Dispatch(groupsX, groupsY, groupsZ);
    }

    subNativeRec.Stop();
    const auto access = pc_compat::scarlett_compute::ClassifyComputeResourceAccess(plan, activePso->psv0);
    const bool hasUnknownUavWrites = access.HasUnknownWrites(
        anyUnscannedViewTable, uavResOverflow || hasUnresolvedTableUav);
    const bool needsGlobalUavBarrier = access.NeedsGlobalBarrier(
        execIn.isIndirect, anyUnscannedViewTable, uavResOverflow || hasUnresolvedTableUav);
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
    if (hasAmbientHook && state.viewHeap && descriptors) {
        pc_compat::ScarlettTranslatedAmbientPass::NoteDispatchSeen(execIn.isIndirect);
        // When traversal is enabled, leave the title's lighting outputs intact
        // while GPU-side BVH completion and hit coverage are still unknown.
        const bool bvhEnabled = self->bvhRaytracingActive;
        if (pc_compat::ScarlettTranslatedAmbientPass::ShouldRunForBvhState(bvhEnabled)) {
            ID3D12Device* dev = resolveCtx.desktopDevice;
            ComPtr<ID3D12Device> fallbackDev;
            if (!dev && SUCCEEDED(desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
                dev = fallbackDev.Get();
            }
            if (dev) {
                const UINT descInc = dev->GetDescriptorHandleIncrementSize(
                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                const UINT viewHeapSize = state.viewHeap->GetDesc().NumDescriptors;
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
                        shapeOk = is3D && imageFmt == DXGI_FORMAT_R11G11B10_FLOAT;
                    }
                    if (!shapeOk) {
                        AmbientPass::NoteShapeFail();
                    }
                    if (shapeOk && imageDesc.Width > 0ull && imageDesc.Width <= 16384ull &&
                        imageDesc.Height > 0u && imageDesc.Height <= 16384u) {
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
    // The ambient hook already orders the title dispatch's writes with its
    // entry UAV barrier. Otherwise order them here before shadow copy-back.
    if (!recordedAmbient) {
        if (needsGlobalUavBarrier) {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            desktop->ResourceBarrier(1u, &barrier);
        } else if (uavBarrierResCount > 0u) {
            std::array<D3D12_RESOURCE_BARRIER, 32u> barriers{};
            for (UINT k = 0u; k < uavBarrierResCount; ++k) {
                barriers[k].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                barriers[k].UAV.pResource = uavBarrierResources[k];
            }
            desktop->ResourceBarrier(uavBarrierResCount, barriers.data());
        }
    }
    if (syncedUavShadowCount > 0u && descriptors) {
        bool anyDepthBlitClobbered = false;
        for (UINT k = 0u; k < syncedUavShadowCount; ++k) {
            const auto& entry = *syncedUavEntries[k];
            if (entry.readOnly) {
                continue;
            }
            if (entry.isDepthStencil && !isComputeQueueList) {
                pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop);
            }
            auto* const source = entry.sourceNativeResource.Get();
            if (pc_compat::scarlett_compute::RecordComputeShadowCopy(
                    *descriptors, desktop, entry, self->computeRecording.UmaPoolStateBeforeCopy(source),
                    false, self->transferResources, &anyDepthBlitClobbered)) {
                if (dispatchWrittenAliasSourceCount == dispatchWrittenAliasSources.size()) {
                    pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(source);
                } else {
                    AppendUniqueAliasResource(
                        source, dispatchWrittenAliasSources.data(),
                        static_cast<UINT>(dispatchWrittenAliasSources.size()), dispatchWrittenAliasSourceCount);
                }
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
        uavBarrierResCount, dispatchWrittenAliasSources.data(), dispatchWrittenAliasSourceCount,
        hasUnknownUavWrites, execIn.isIndirect);
    MarkCrossFormatAliasSourcesAfterCompute(
        uavBarrierResources.data(),
        uavBarrierResCount,
        dispatchWrittenAliasSources.data(),
        dispatchWrittenAliasSourceCount);
    if (ambientWrittenResource) {
        auto* const image = ambientWrittenResource.Get();
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(image);
        // A direct ambient UAV write must publish even when the alias-source
        // scratch table is full. A shadow's source is published by copy-back.
        const auto primary = std::span(uavBarrierResources).first(uavBarrierResCount);
        const auto extra = std::span(dispatchWrittenAliasSources).first(dispatchWrittenAliasSourceCount);
        if (std::find(primary.begin(), primary.end(), image) == primary.end() &&
            std::find(extra.begin(), extra.end(), image) == extra.end()) {
            pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkSourceWritten(image);
        }
    }
    if (outMayMutateLiveBatchInputs) {
        bool mayMutate = false;
        if (self->indirectClampScratch &&
            self->indirectClampScratch->HasOpenLiveBatch() &&
            !self->indirectClampScratch->IsLiveBatchGpuImmutableInputsOnly()) {
            if (hasUnknownUavWrites) {
                mayMutate = true;
            } else {
                for (UINT k = 0u; k < uavBarrierResCount; ++k) {
                    if (self->indirectClampScratch->LiveBatchTracksResource(uavBarrierResources[k])) {
                        mayMutate = true;
                        break;
                    }
                }
                if (!mayMutate) {
                    for (UINT k = 0u; k < syncedUavShadowCount; ++k) {
                        if (syncedUavEntries[k] && !syncedUavEntries[k]->readOnly &&
                            self->indirectClampScratch->LiveBatchTracksResource(
                                syncedUavEntries[k]->sourceNativeResource.Get())) {
                            mayMutate = true;
                            break;
                        }
                    }
                }
            }
        }
        *outMayMutateLiveBatchInputs = mayMutate;
    }
    s_optUavShadowScratch.clear();
    s_optUavShadowTmp.clear();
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
        snap.boundAliasTwinCount = dispatchBoundAliasTwinCount;
        for (UINT k = 0u; k < snap.boundAliasTwinCount; ++k) {
            snap.boundAliasTwins[k] = dispatchBoundAliasTwins[k];
        }
        snap.writtenAliasSourceCount = dispatchWrittenAliasSourceCount;
        for (UINT k = 0u; k < snap.writtenAliasSourceCount; ++k) {
            snap.writtenAliasSources[k] = dispatchWrittenAliasSources[k];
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

        refresh.device = list.cachedDesktopDevice.Get();
        refresh.cmdList = list.desktop.Get();
        refresh.transferResources = &list.transferResources;
        refresh.resourceRegistry = resolve.registry;
        refresh.listKey = &list;
        refresh.computeRecording = &list.computeRecording;
        refresh.listGeneration =
            (list.recordingGeneration * 0x9E3779B185EBCA87ull) ^ list.cpuCopyMutationEpoch;
        refresh.frameKey = list.activePassShared
            ? (list.activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
            : 0ull;
        refresh.onGpuBufferCopy = &NotifyComputeUmaGpuBufferCopyForIndirectClamp;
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
    const auto activePso = self->computeRecording.ActivePso();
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
    ScopedPhaseTimer subFallback(GetPhaseProfileCounters().computeSubFallbackTicks);
    ScopedFallbackComputeUavShadowSync fallbackShadowSync(
        self, self->descriptors.get());
    std::array<ID3D12Resource*, 16u> boundTwins{};
    UINT boundTwinCount = 0u;
    std::array<ID3D12Resource*, 16u> writtenSources{};
    UINT writtenSourceCount = 0u;
    if (pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().HasActiveTwins()) {
        CollectFallbackComputeStagedAliasResources(
            self, self->descriptors.get(),
            boundTwins.data(), static_cast<UINT>(boundTwins.size()), boundTwinCount,
            writtenSources.data(), static_cast<UINT>(writtenSources.size()), writtenSourceCount);
        SyncCrossFormatAliasTwinsBeforeCompute(
            self, self->desktop.Get(), boundTwins.data(), boundTwinCount,
            writtenSources.data(), writtenSourceCount);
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
            writtenSources.data(), writtenSourceCount, nullptr, 0, true, false);
        MarkCrossFormatAliasSourcesAfterCompute(writtenSources.data(), writtenSourceCount);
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
    if (self->desktop != nullptr && self->desktop->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(self->desktop.Get());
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
        report = RecordComputeWorkload(self, activeHeaps, exec, context);
    }
    if (report.outcome == pc_compat::scarlett_compute::ComputeCommandRecording::DispatchOutcome::RecordedNative) {
        self->desktopGraphicsRootClobbered = true;
        self->activeDesktopGraphicsRoot = nullptr;
        // A direct compute dispatch may produce indirect argument buffers consumed later.
        self->NotifyIndirectClampBarrierOrWrite(nullptr);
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

void STDMETHODCALLTYPE ScarlettCommandList::DispatchX(
    ScarlettCommandList* self, UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ)
{
    DispatchCommon<0x70>(
        self, "DispatchX", threadGroupCountX, threadGroupCountY, threadGroupCountZ, 0u, _ReturnAddress());
}

void STDMETHODCALLTYPE ScarlettCommandList::DispatchWithFlagsX(
    ScarlettCommandList* self, UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ, UINT flags)
{
    DispatchCommon<0x280>(
        self, "DispatchWithFlagsX", threadGroupCountX, threadGroupCountY, threadGroupCountZ, flags, _ReturnAddress());
}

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
    bool* outMayMutateLiveBatchInputs) noexcept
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
        pc_compat::FlushTranslatedOutputBarriersForDesktopList(desktop.Get());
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
