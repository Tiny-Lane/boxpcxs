#include "xmem_internal.h"
#include "../common/runtime_context.h"
#include "../common/system_profile_hooks.h"
#include "../common/title_hooks_abi.h"
#include "../cpu_isa_compat/cpu_isa_compat.h"

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

using namespace pc_compat::xmem;

namespace {

std::atomic<bool> g_titleHooksInitialized{false};
std::mutex        g_titleHooksInitMutex;

int __cdecl HostTryInstallLeafPatch(
    HMODULE module,
    const BoxPcXsLeafReplacementSpecV1* spec,
    uint8_t isaKind,
    size_t* outPatchSize) noexcept {
    if (!spec) {
        return 0;
    }
    pc_compat::cpu_isa::LeafReplacementSpec s{};
    s.rva = spec->rva;
    s.funcSize = spec->funcSize;
    s.expectedSha256 = spec->expectedSha256;
    s.avxPatch = spec->avxPatch;
    s.avxPatchSize = spec->avxPatchSize;
    s.sse2Patch = spec->sse2Patch;
    s.sse2PatchSize = spec->sse2PatchSize;
    return pc_compat::cpu_isa::TryInstallLeafPatchInModule(
               module, s, static_cast<pc_compat::cpu_isa::IsaKind>(isaKind), outPatchSize)
        ? 1
        : 0;
}

int __cdecl HostTryInstallByteSitesPatch(
    HMODULE module,
    uint64_t rva,
    size_t funcSize,
    const uint8_t* expectedSha256,
    const BoxPcXsBytePatchSiteV1* sites,
    size_t siteCount,
    size_t* outPatchedSites) noexcept {
    if (!sites || siteCount == 0u) {
        return 0;
    }
    std::vector<pc_compat::cpu_isa::BytePatchSite> converted(siteCount);
    for (size_t i = 0u; i < siteCount; ++i) {
        converted[i].offset = sites[i].offset;
        converted[i].length = sites[i].length;
        std::memcpy(converted[i].expected, sites[i].expected, sizeof(converted[i].expected));
        std::memcpy(converted[i].replacement, sites[i].replacement, sizeof(converted[i].replacement));
    }
    return pc_compat::cpu_isa::TryInstallByteSitesPatchInModule(
               module, rva, funcSize, expectedSha256, converted.data(), converted.size(), outPatchedSites)
        ? 1
        : 0;
}

int __cdecl HostTryInstallSse4aInsertqSites(
    HMODULE module,
    const BoxPcXsSse4aInsertqSiteV1* sites,
    size_t siteCount,
    size_t* outPatchedSites,
    void** outTrampolinePage) noexcept {
    if (!sites || siteCount == 0u) {
        return 0;
    }
    std::vector<pc_compat::cpu_isa::Sse4aInsertqSiteDescriptor> converted(siteCount);
    for (size_t i = 0u; i < siteCount; ++i) {
        converted[i].rva = sites[i].rva;
        converted[i].insnLen = sites[i].insnLen;
        converted[i].dstIdx = sites[i].dstIdx;
        converted[i].srcIdx = sites[i].srcIdx;
        converted[i].imm0 = sites[i].imm0;
        converted[i].imm1 = sites[i].imm1;
        std::memcpy(converted[i].window, sites[i].window, sizeof(converted[i].window));
    }
    return pc_compat::cpu_isa::TryInstallSse4aInsertqSitesInModule(
               module, converted.data(), converted.size(), outPatchedSites, outTrampolinePage)
        ? 1
        : 0;
}

void __cdecl HostRecordExternalStatus(
    int clzeroInstalled,
    size_t clzeroPatchSize,
    int mwaitxInstalled,
    size_t mwaitxSites,
    size_t sse4aSites) noexcept {
    pc_compat::cpu_isa::RecordExternalHotPatchStatus(
        clzeroInstalled != 0,
        clzeroPatchSize,
        mwaitxInstalled != 0,
        mwaitxSites,
        sse4aSites);
}

uint64_t __cdecl HostGetPoolABase() noexcept {
    return g_xmemPageAuditRing.poolABase;
}

void __cdecl HostRecordAuditEvent(
    uint32_t op,
    uint64_t va,
    uint64_t pfn,
    uint64_t extra,
    uint32_t aux1,
    uint32_t aux2) noexcept {
    RecordXMemAudit(op, va, pfn, extra, aux1, aux2);
}

void __cdecl HostTraceLine(const char* text) noexcept {
    if (text) {
        pc_compat::Trace("%s", text);
    }
}

void* AllocateWithAlignment(
    SIZE_T size,
    const DecodedAllocAttributes& attrs,
    ULONGLONG allocXMemFlags,
    AllocBackend& outBackend,
    SIZE_T& outTrackedBytes,
    bool& outHasWriteWatch) noexcept {
    const auto& api = Api();
    outHasWriteWatch = false;

    const bool requiresVirtualRange =
        attrs.address32BitMapping ||
        attrs.isPhysical ||
        attrs.alignment >= kPage64KiB;
    if (requiresVirtualRange) {
        const SIZE_T commitSize = AlignUp(size, kPage4KiB);
        if (commitSize == 0) {
            return nullptr;
        }

        void* ptr = nullptr;
        // VirtualAllocPage allocates private Win32 pages even when Xbox
        // attributes mark the allocation physical, so MEM_WRITE_WATCH applies.
        if (IsXMemWriteWatchEnabled()) {
            ptr = AllocVirtualInXboxRange(
                api,
                commitSize,
                MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH,
                PAGE_READWRITE,
                attrs.alignment, allocXMemFlags);
            if (ptr) {
                outHasWriteWatch = true;
            }
        }
        if (!ptr) {
            ptr = AllocVirtualInXboxRange(
                api,
                commitSize,
                MEM_RESERVE | MEM_COMMIT,
                PAGE_READWRITE,
                attrs.alignment, allocXMemFlags);
        }
        if (ptr) {
            outBackend = AllocBackend::VirtualAllocPage;
            outTrackedBytes = commitSize;
            return ptr;
        }
        // Never fall back to the 64-bit CRT heap when Xbox VA/alignment/physical
        // semantics require a virtual range allocation.
        return nullptr;
    }

    void* ptr = _aligned_malloc(size, attrs.alignment);
    if (ptr) {
        outBackend = AllocBackend::AlignedHeap;
        outTrackedBytes = size;
    }
    return ptr;
}

} // namespace

namespace pc_compat::xmem {

void EnsureTitleHooksLoadedOutsideDllMain() noexcept {
    if (g_titleHooksInitialized.load(std::memory_order_acquire)) {
        return;
    }
    // An optional provider may call XMem from its installation callback.
    // Keep recursive calls on that thread out of initialization while other
    // threads still wait for the complete publication.
    thread_local bool installingOnThisThread = false;
    if (installingOnThisThread) return;
    std::lock_guard<std::mutex> lock(g_titleHooksInitMutex);
    if (g_titleHooksInitialized.load(std::memory_order_relaxed)) {
        return;
    }
    const DWORD savedError = GetLastError();
    const HMODULE mainExe = pc_compat::runtime_context::TitleModule();
    // A hosted loader may load xmem before mapping the title. Leave the
    // initialization pending; the first real title call can finish it.
    if (!mainExe) {
        SetLastError(savedError);
        return;
    }
    installingOnThisThread = true;
    pc_compat::system_profile::Install();
    pc_compat::cpu_isa::RefreshTitleImageRange(mainExe);
    const BoxPcXsTitleHooksV1* hooks = BoxPcXsLoadTitleHooksFromEnv();
    if (hooks) {
        if (hooks->installCpuIsaPatches) {
            const auto st = pc_compat::cpu_isa::GetRuntimeStatus();
            static const BoxPcXsCpuIsaHostApiV1 cpuHost = {
                static_cast<uint32_t>(sizeof(BoxPcXsCpuIsaHostApiV1)),
                &HostTryInstallLeafPatch,
                &HostTryInstallByteSitesPatch,
                &HostTryInstallSse4aInsertqSites,
                &HostRecordExternalStatus,
            };
            hooks->installCpuIsaPatches(
                mainExe,
                static_cast<uint8_t>(st.cpu.bestIsa),
                static_cast<uint8_t>(st.mode),
                st.forceEnable ? 1 : 0,
                (!st.cpu.hasClzero || st.forceEnable) ? 1 : 0,
                (!st.cpu.hasMwaitx || st.forceEnable) ? 1 : 0,
                (!st.cpu.hasSse4a || st.forceEnable) ? 1 : 0,
                &cpuHost);
        }
        if (hooks->installXMemProbes) {
            // The title module retains this table for callbacks after initialization.
            static const BoxPcXsXMemHostApiV1 xmemHost = {
                static_cast<uint32_t>(sizeof(BoxPcXsXMemHostApiV1)),
                &HostGetPoolABase,
                &HostRecordAuditEvent,
                &HostTraceLine,
            };
            if (pc_compat::PinModuleContainingAddress(&xmemHost)) {
                hooks->installXMemProbes(mainExe, &xmemHost);
            }
        }
        // Hosted mode registers FFX independently so a title without XMem imports
        // still installs its startup hooks before TLS and entry execute.
        if (!pc_compat::runtime_context::HostQuery() && hooks->ffx) {
            if (HMODULE ffxMod = GetModuleHandleW(L"amd_fidelityfx_loader_xbox.dll")) {
                auto regFn = reinterpret_cast<PfnPcCompatFfxRegisterTitleHooks>(
                    GetProcAddress(ffxMod, "PcCompatFfxRegisterTitleHooks"));
                if (regFn) {
                    (void)regFn(hooks->ffx);
                }
            }
        }
    }
    g_titleHooksInitialized.store(true, std::memory_order_release);
    installingOnThisThread = false;
    SetLastError(savedError);
}

} // namespace pc_compat::xmem

extern "C" {

PVOID WINAPI XMemAllocDefault(SIZE_T dwSize, ULONGLONG dwAllocAttributes) {
    EnsureTitleHooksLoadedOutsideDllMain();
    const SIZE_T actualSize = (dwSize == 0) ? 1u : dwSize;
    const DecodedAllocAttributes attrs = DecodeAllocAttributes(dwAllocAttributes);
    const ULONGLONG allocXMemFlags = DeriveXMemFlagsForAlloc(attrs);
    const DWORD allocOriginalProtect = DeriveOriginalProtectForAlloc(attrs.memType);

    AllocBackend backend = AllocBackend::AlignedHeap;
    SIZE_T trackedBytes = 0;
    bool hasWriteWatch = false;
    void* ptr = AllocateWithAlignment(
        actualSize, attrs, allocXMemFlags, backend, trackedBytes, hasWriteWatch);
    if (!ptr) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }

    auto& state = State();
    if (backend == AllocBackend::VirtualAllocPage) {
        // Reuse state.virtualRegions so XMemVirtualQuery and XMemCompatQueryRegionMetadata
        // resolve both base and interior addresses without a parallel interval tree.
        // committedBytes stays 0 because accounting lives in physicalCurrentBytes/conventionalCurrentBytes.
        const uintptr_t baseKey = reinterpret_cast<uintptr_t>(ptr);
        SrwUniqueLock mapGuard(state.mappingLock);
        EraseOverlappingRegionsLocked(state, baseKey, trackedBytes);
        state.virtualRegions[baseKey] = VirtualRegionRecord{
            baseKey,
            trackedBytes,
            0u,
            static_cast<DWORD>(MEM_RESERVE | MEM_COMMIT | (hasWriteWatch ? MEM_WRITE_WATCH : 0u)),
            allocOriginalProtect,
            false,
            hasWriteWatch,
            allocXMemFlags,
            true,
            static_cast<uint8_t>(attrs.memType),
        };
        UpdateVirtualBoundsLocked(state);
        if (hasWriteWatch) {
            RegisterWriteWatchRegion(state, baseKey, trackedBytes, false);
        }
    }
    {
        auto& shard = state.heapShards[XMemState::HeapShardIndex(ptr)];
        SrwUniqueLock guard(shard.lock);
        shard.allocs[ptr] = HeapAllocRecord{
            ptr,
            trackedBytes,
            dwAllocAttributes,
            backend,
            attrs.isPhysical,
            hasWriteWatch,
        };
    }
    state.liveHeapAllocCount.fetch_add(1u, std::memory_order_relaxed);
    if (attrs.isPhysical) {
        state.AddPhysicalBytes(trackedBytes);
    } else {
        state.AddConventionalBytes(trackedBytes);
    }
    return ptr;
}

PVOID WINAPI XMemAlloc(SIZE_T dwSize, ULONGLONG dwAllocAttributes) {
    return XMemAllocDefault(dwSize, dwAllocAttributes);
}

VOID WINAPI XMemFreeDefault(PVOID pAddress, ULONGLONG dwAllocAttributes) {
    (void)dwAllocAttributes;
    if (!pAddress) {
        return;
    }

    HeapAllocRecord record{};
    bool found = false;
    {
        auto& state = State();
        auto& shard = state.heapShards[XMemState::HeapShardIndex(pAddress)];
        SrwUniqueLock guard(shard.lock);
        const auto it = shard.allocs.find(pAddress);
        if (it != shard.allocs.end()) {
            record = it->second;
            shard.allocs.erase(it);
            found = true;
        }
    }

    if (!found) {
        return;
    }

    auto& state = State();
    UINT64 curLive = state.liveHeapAllocCount.load(std::memory_order_relaxed);
    while (curLive > 0u &&
           !state.liveHeapAllocCount.compare_exchange_weak(
               curLive, curLive - 1u, std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
    if (record.isPhysical) {
        state.SubPhysicalBytes(record.trackedBytes);
    } else {
        state.SubConventionalBytes(record.trackedBytes);
    }

    if (record.backend == AllocBackend::VirtualAllocPage) {
        {
            SrwUniqueLock mapGuard(state.mappingLock);
            const uintptr_t baseKey = reinterpret_cast<uintptr_t>(record.rawBase);
            const auto vrIt = state.virtualRegions.find(baseKey);
            if (vrIt != state.virtualRegions.end() && vrIt->second.fromXMemAlloc) {
                state.virtualRegions.erase(vrIt);
                UpdateVirtualBoundsLocked(state);
            }
        }
        if (record.hasWriteWatch) {
            UnregisterWriteWatchRegion(state, reinterpret_cast<uintptr_t>(record.rawBase));
        }
        VirtualFree(record.rawBase, 0, MEM_RELEASE);
    } else {
        _aligned_free(record.rawBase);
    }
}

VOID WINAPI XMemFree(PVOID pAddress, ULONGLONG dwAllocAttributes) {
    XMemFreeDefault(pAddress, dwAllocAttributes);
}

BOOL WINAPI XMemTransferMemory(
    XMemTransferType TransferType,
    SIZE_T TransferSize) {
    if (TransferType != kXMemTransferTitleToSystem &&
        TransferType != kXMemTransferToolsToSystem &&
        TransferType != kXMemTransferToolsToTitle) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (TransferSize == 0u) {
        return TRUE;
    }

    auto& state = State();
    if (state.deferredUnmap.HasPendingCount()) {
        // Pre-drain outside mappingLock to avoid holding exclusive mappingLock
        // across blocking UnmapViewOfFile2 / condition-variable waits.
        state.deferredUnmap.DrainAll();
    }
    SrwUniqueLock guard(state.mappingLock);
    DrainAllDeferredUnmapsLocked(state);
    ReconcileVirtualRegionsLocked(state);

    const UINT64 gameUsed =
        state.conventionalCurrentBytes.load(std::memory_order_relaxed) +
        state.physicalCurrentBytes.load(std::memory_order_relaxed) +
        state.virtualCurrentBytes.load(std::memory_order_relaxed);
    const UINT64 toolsUsed = state.toolsUsedBytes.load(std::memory_order_relaxed);

    switch (TransferType) {
    case kXMemTransferTitleToSystem: {
        const UINT64 avail = (state.gameLimitBytes > gameUsed) ? (state.gameLimitBytes - gameUsed) : 0u;
        if (TransferSize > avail) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return FALSE;
        }
        state.gameLimitBytes -= TransferSize;
        if (state.gpuOptimalBandwidthLimitBytes > state.gameLimitBytes) {
            state.gpuOptimalBandwidthLimitBytes = state.gameLimitBytes;
        }
        // Physical allocation reads these snapshots without taking mappingLock.
        state.configuredGameLimitBytes.store(state.gameLimitBytes, std::memory_order_release);
        state.configuredGpuOptLimitBytes.store(state.gpuOptimalBandwidthLimitBytes, std::memory_order_release);
        return TRUE;
    }
    case kXMemTransferToolsToSystem: {
        const UINT64 avail = (state.toolsLimitBytes > toolsUsed) ? (state.toolsLimitBytes - toolsUsed) : 0u;
        if (TransferSize > avail) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return FALSE;
        }
        state.toolsLimitBytes -= TransferSize;
        if (state.toolsGpuOptimalBandwidthLimitBytes > state.toolsLimitBytes) {
            state.toolsGpuOptimalBandwidthLimitBytes = state.toolsLimitBytes;
        }
        return TRUE;
    }
    case kXMemTransferToolsToTitle: {
        const UINT64 avail = (state.toolsLimitBytes > toolsUsed) ? (state.toolsLimitBytes - toolsUsed) : 0u;
        if (TransferSize > avail) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return FALSE;
        }
        state.toolsLimitBytes -= TransferSize;
        state.gameLimitBytes += TransferSize;
        state.configuredGameLimitBytes.store(state.gameLimitBytes, std::memory_order_release);
        if (state.toolsGpuOptimalBandwidthLimitBytes > state.toolsLimitBytes) {
            state.toolsGpuOptimalBandwidthLimitBytes = state.toolsLimitBytes;
        }
        return TRUE;
    }
    default:
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
}

BOOL WINAPI XMemGetWorkingSetStatistics(
    DWORD WorkingSetFlags,
    XMemWorkingSetStatistics* Statistics) {
    EnsureTitleHooksLoadedOutsideDllMain();
    if (!Statistics || WorkingSetFlags == 0u) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    constexpr DWORD kKnownCategoryMask = 0x1Fu;
    if ((WorkingSetFlags & kKnownCategoryMask) == 0u) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    std::memset(Statistics, 0, sizeof(*Statistics));

    UINT64 gameLimit = 0u;
    UINT64 gameUsed = 0u;
    UINT64 gamePeak = 0u;
    UINT64 toolsLimit = 0u;
    UINT64 toolsUsed = 0u;
    UINT64 gpuOptLimit = 0u;
    UINT64 gpuOptUsed = 0u;
    UINT64 toolsGpuOptLimit = 0u;
    UINT64 toolsGpuOptUsed = 0u;
    UINT64 physPages = 0u;
    UINT64 activeMapped = 0u;
    UINT64 liveHeapCount = 0u;
    size_t virtualRegionCount = 0u;
    size_t placeholderRegionCount = 0u;
    size_t activeMappingViewCount = 0u;
    UINT32 kernelPoolLimit = 0u;

    {
        auto& state = State();
        if (state.deferredUnmap.HasPendingCount()) {
            state.deferredUnmap.DrainAll();
        }
        SrwUniqueLock guard(state.mappingLock);
        DrainAllDeferredUnmapsLocked(state);
        ReconcileVirtualRegionsLocked(state);

        const UINT64 convCur = state.conventionalCurrentBytes.load(std::memory_order_relaxed);
        const UINT64 physCur = state.physicalCurrentBytes.load(std::memory_order_relaxed);
        const UINT64 virtCur = state.virtualCurrentBytes.load(std::memory_order_relaxed);
        gameUsed = convCur + physCur + virtCur;
        gamePeak = (std::max)(state.totalPeakBytes.load(std::memory_order_relaxed), gameUsed);
        gameLimit = state.gameLimitBytes;
        toolsLimit = state.toolsLimitBytes;
        toolsUsed = state.toolsUsedBytes.load(std::memory_order_relaxed);
        gpuOptLimit = state.gpuOptimalBandwidthLimitBytes;
        gpuOptUsed = (std::min)(
            state.gpuOptimalCurrentBytes.load(std::memory_order_relaxed),
            gpuOptLimit);
        toolsGpuOptLimit = state.toolsGpuOptimalBandwidthLimitBytes;
        toolsGpuOptUsed = state.toolsGpuOptimalBandwidthUsedBytes.load(std::memory_order_relaxed);
        physPages = state.physicalLivePageCount.load(std::memory_order_relaxed);
        activeMapped = state.activeMappedPages.load(std::memory_order_relaxed);
        liveHeapCount = state.liveHeapAllocCount.load(std::memory_order_relaxed);
        virtualRegionCount = state.virtualRegions.size();
        placeholderRegionCount = state.placeholderRegions.size();
        activeMappingViewCount = state.activeMappings.size();
        kernelPoolLimit = state.kernelPoolLimitBytes;
    }

    const auto clampU32 = [](UINT64 v) noexcept -> UINT32 {
        return (v > (std::numeric_limits<UINT32>::max)())
            ? (std::numeric_limits<UINT32>::max)()
            : static_cast<UINT32>(v);
    };

    if ((WorkingSetFlags & 0x01u) != 0u) { // XMEM_WORKING_SET_TITLE
        Statistics->GameLimit = static_cast<SIZE_T>(gameLimit);
        Statistics->GameUsed = static_cast<SIZE_T>(gameUsed);
        Statistics->GameAllocatedPhysicalPageCount = clampU32(physPages);
        Statistics->GpuOptimalBandwidthLimit = static_cast<SIZE_T>(gpuOptLimit);
        Statistics->GpuOptimalBandwidthUsed = static_cast<SIZE_T>(gpuOptUsed);
        Statistics->DirectStorageUsed = 0u;
        Statistics->FramePreserveBufferSize = 0u;
        Statistics->GameUsedPeak = static_cast<SIZE_T>(gamePeak);
        const UINT64 gpuPtBytes = (activeMapped > 0u)
            ? AlignUp(static_cast<SIZE_T>(activeMapped * 8u), kPage4KiB)
            : 0u;
        Statistics->GpuPageTableSize = clampU32(gpuPtBytes);
    }

    if ((WorkingSetFlags & 0x02u) != 0u) { // XMEM_WORKING_SET_TOOLS
        Statistics->ToolsLimit = static_cast<SIZE_T>(toolsLimit);
        Statistics->ToolsUsed = static_cast<SIZE_T>(toolsUsed);
        Statistics->ToolsGpuOptimalBandwidthLimit = static_cast<SIZE_T>(toolsGpuOptLimit);
        Statistics->ToolsGpuOptimalBandwidthUsed = static_cast<SIZE_T>(toolsGpuOptUsed);
    }

    if ((WorkingSetFlags & 0x04u) != 0u) { // XMEM_WORKING_SET_STACK
        ULONG_PTR stackLow = 0u;
        ULONG_PTR stackHigh = 0u;
        GetCurrentThreadStackLimits(&stackLow, &stackHigh);
        const ULONG_PTR approxSp = reinterpret_cast<ULONG_PTR>(&stackLow);
        UINT64 stackBytes = kPage64KiB;
        if (stackHigh > approxSp && approxSp >= stackLow) {
            stackBytes = AlignUp(static_cast<SIZE_T>(stackHigh - approxSp), kPage4KiB);
            if (stackBytes == 0u) {
                stackBytes = kPage4KiB;
            }
        }
        Statistics->StackUsed = clampU32(stackBytes);
    }

    if ((WorkingSetFlags & 0x08u) != 0u) { // XMEM_WORKING_SET_KERNEL_POOL
        Statistics->KernelPoolLimit = kernelPoolLimit;
        const UINT64 trackedObjects =
            liveHeapCount +
            static_cast<UINT64>(virtualRegionCount) +
            static_cast<UINT64>(placeholderRegionCount) +
            static_cast<UINT64>(activeMappingViewCount);
        const UINT64 estimatedPool = (trackedObjects > 0u)
            ? (std::min)(static_cast<UINT64>(kernelPoolLimit),
                         static_cast<UINT64>(AlignUp(static_cast<SIZE_T>(trackedObjects * 256u), kPage4KiB)))
            : 0u;
        Statistics->KernelPoolUsed = clampU32(estimatedPool);
    }

    if ((WorkingSetFlags & 0x10u) != 0u) { // XMEM_WORKING_SET_CPU_PTE
        const UINT64 totalTrackedPages =
            activeMapped + static_cast<UINT64>(gameUsed / kPage4KiB);
        const UINT64 cpuPtBytes = (totalTrackedPages > 0u)
            ? AlignUp(static_cast<SIZE_T>(totalTrackedPages * 8u), kPage4KiB)
            : 0u;
        Statistics->CpuPageTableSize = clampU32(cpuPtBytes);
    }

    return TRUE;
}

BOOL WINAPI XMemIsToolsMemAvailable(VOID) {
    // Retail PC compatibility mode: no Xbox DevKit tools memory bank.
    return FALSE;
}

void WINAPI BoxPcXsInitializeXMemTitleV1() noexcept {
    EnsureTitleHooksLoadedOutsideDllMain();
}

BOOL WINAPI XMemCompatHasSystemProfileHooks() noexcept {
    // Preserve the named/ordinal ABI for older xgameruntime builds. Current
    // installers claim process ownership without consulting each other.
    return pc_compat::system_profile::Installed() ? TRUE : FALSE;
}

BOOL WINAPI BoxPcXsWriteTitleCodeV1(const BoxPcXsTitleCodePatchV1* patches, SIZE_T count) noexcept {
    const auto title = pc_compat::runtime_context::TitleImageRange();
    if (!patches || count == 0 || count > 16) return FALSE;
    for (SIZE_T i = 0; i < count; ++i) {
        const uintptr_t address = reinterpret_cast<uintptr_t>(patches[i].target);
        if (!title.Contains(address) || patches[i].length > title.size - (address - title.base)) {
            return FALSE;
        }
    }
    return pc_compat::cpu_isa::WriteVerifiedCodePatches(patches, count);
}

} // extern "C"

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ulReasonForCall, LPVOID lpReserved) {
    if (ulReasonForCall == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        if (!pc_compat::runtime_context::HostQuery()) {
            pc_compat::system_profile::Install();
        }
        InitXMemDiagFlags();
        pc_compat::cpu_isa::Initialize();
        InstallTransientSplitVeh();
    } else if (ulReasonForCall == DLL_PROCESS_DETACH) {
        RemoveTransientSplitVeh();
        pc_compat::cpu_isa::Shutdown();
        if (lpReserved == nullptr) {
            ShutdownAndDestroyState();
        }
    }
    return TRUE;
}
