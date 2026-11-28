#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <psapi.h>
#include "clzero_compat.h"
#include "xmem_write_watch.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr SIZE_T kPage4KiB = 4u * 1024u;
constexpr SIZE_T kPage64KiB = 64u * 1024u;
constexpr SIZE_T kPage2MiB = 2u * 1024u * 1024u;
constexpr SIZE_T kPage4MiB = 4u * 1024u * 1024u;

constexpr DWORD kXboxMemTitleOverride = 0x04000000u;
constexpr DWORD kXboxMemGraphics = 0x10000000u;
constexpr DWORD kXboxMem2MbPages = 0x20000000u;                     // GDKX MEM_2MB_PAGES
constexpr DWORD kXboxMem64kPages = kXboxMem2MbPages | MEM_PHYSICAL; // GDKX MEM_64K_PAGES (0x20400000)
constexpr DWORD kXboxMem4MbPages = MEM_4MB_PAGES;                   // Legacy ERA 4 MiB (0x80000000)
constexpr DWORD kXboxPageGpuReadOnly = PAGE_GRAPHICS_READONLY; // 0x00001000
constexpr DWORD kXboxPageGpuCoherent = PAGE_GRAPHICS_COHERENT; // 0x00020000

constexpr DWORD kXMemWorkingSetTitle = 0x20000001u;
constexpr DWORD kXMemWorkingSetTools = 0x20000002u;
constexpr DWORD kXMemWorkingSetStack = 0x20000004u;
constexpr DWORD kXMemWorkingSetKernelPool = 0x20000008u;
constexpr DWORD kXMemWorkingSetCpuPte = 0x20000010u;
constexpr DWORD kXMemWorkingSetAll =
    kXMemWorkingSetTitle | kXMemWorkingSetTools | kXMemWorkingSetStack |
    kXMemWorkingSetKernelPool | kXMemWorkingSetCpuPte;

enum XMemTransferType : int32_t {
    kXMemTransferTitleToSystem = 0,
    kXMemTransferToolsToSystem = 1,
    kXMemTransferToolsToTitle = 2,
};

struct XMemWorkingSetStatistics {
    SIZE_T GameLimit;
    SIZE_T GameUsed;
    SIZE_T ToolsLimit;
    SIZE_T ToolsUsed;
    UINT32 StackUsed;
    UINT32 GameAllocatedPhysicalPageCount;
    SIZE_T GpuOptimalBandwidthLimit;
    SIZE_T GpuOptimalBandwidthUsed;
    SIZE_T ToolsGpuOptimalBandwidthLimit;
    SIZE_T ToolsGpuOptimalBandwidthUsed;
    UINT32 KernelPoolUsed;
    UINT32 KernelPoolLimit;
    UINT32 DirectStorageUsed;
    UINT32 FramePreserveBufferSize;
    SIZE_T GameUsedPeak;
    UINT32 GpuPageTableSize;
    UINT32 CpuPageTableSize;
    SIZE_T reserved1[2];
};
static_assert(sizeof(XMemWorkingSetStatistics) == 0x78u, "GDKX XMEM_WORKING_SET_STATISTICS is 120 bytes");
static_assert(offsetof(XMemWorkingSetStatistics, GameLimit) == 0x00u);
static_assert(offsetof(XMemWorkingSetStatistics, GameUsed) == 0x08u);
static_assert(offsetof(XMemWorkingSetStatistics, GameAllocatedPhysicalPageCount) == 0x24u);
static_assert(offsetof(XMemWorkingSetStatistics, GpuOptimalBandwidthLimit) == 0x28u);
static_assert(offsetof(XMemWorkingSetStatistics, GameUsedPeak) == 0x58u);
static_assert(offsetof(XMemWorkingSetStatistics, CpuPageTableSize) == 0x64u);
static_assert(offsetof(XMemWorkingSetStatistics, reserved1) == 0x68u);

constexpr ULONGLONG MakeXAllocAttributes(
    uint32_t objectType,
    uint32_t pageSizeCode,
    uint32_t allocatorId,
    uint32_t alignCode,
    uint32_t memProtect,
    bool zeroInit,
    uint32_t memType) noexcept {
    return (static_cast<ULONGLONG>(objectType & 0x1FFFu) << 0u) |
           (static_cast<ULONGLONG>(pageSizeCode & 0x3u) << 14u) |
           (static_cast<ULONGLONG>(allocatorId & 0xFFu) << 16u) |
           (static_cast<ULONGLONG>(alignCode & 0xFu) << 24u) |
           (static_cast<ULONGLONG>(memProtect & 0x3u) << 28u) |
           (static_cast<ULONGLONG>(zeroInit ? 1u : 0u) << 30u) |
           (static_cast<ULONGLONG>(memType & 0xFu) << 31u);
}

struct XMemExports {
    PVOID(WINAPI* XMemAlloc)(SIZE_T, ULONGLONG) = nullptr;
    PVOID(WINAPI* XMemAllocDefault)(SIZE_T, ULONGLONG) = nullptr;
    BOOL(WINAPI* XMemAllocatePhysicalPages)(DWORD, PULONG_PTR, PULONG_PTR) = nullptr;
    VOID(WINAPI* XMemFree)(PVOID, ULONGLONG) = nullptr;
    VOID(WINAPI* XMemFreeDefault)(PVOID, ULONGLONG) = nullptr;
    BOOL(WINAPI* XMemFreePhysicalPages)(ULONG_PTR, PULONG_PTR) = nullptr;
    BOOL(WINAPI* XMemGetWorkingSetStatistics)(DWORD, XMemWorkingSetStatistics*) = nullptr;
    BOOL(WINAPI* XMemIsToolsMemAvailable)(VOID) = nullptr;
    BOOL(WINAPI* XMemMapPhysicalPages)(PVOID, ULONG_PTR, PULONG_PTR) = nullptr;
    BOOL(WINAPI* XMemMapPhysicalPagesScatter)(PVOID*, ULONG_PTR, PULONG_PTR) = nullptr;
    BOOL(WINAPI* XMemTransferMemory)(XMemTransferType, SIZE_T) = nullptr;
    PVOID(WINAPI* XMemVirtualAlloc)(PVOID, SIZE_T, DWORD, DWORD) = nullptr;
    SIZE_T(WINAPI* XMemVirtualQuery)(LPCVOID, PMEMORY_BASIC_INFORMATION, SIZE_T) = nullptr;
};

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s (Win32 err=%lu)\n",            \
                         __FILE__, __LINE__, (msg), GetLastError());               \
            return false;                                                          \
        }                                                                          \
    } while (false)

template <typename Fn>
bool ResolveSymbol(HMODULE mod, const char* name, Fn& out) {
    const FARPROC proc = GetProcAddress(mod, name);
    if (!proc) {
        std::fprintf(stderr, "FAIL: missing export %s\n", name);
        return false;
    }
    out = std::bit_cast<Fn>(proc);
    return true;
}

bool ResolveAllExports(HMODULE mod, XMemExports& api) {
    bool ok = true;
    ok &= ResolveSymbol(mod, "XMemAlloc", api.XMemAlloc);
    ok &= ResolveSymbol(mod, "XMemAllocDefault", api.XMemAllocDefault);
    ok &= ResolveSymbol(mod, "XMemAllocatePhysicalPages", api.XMemAllocatePhysicalPages);
    ok &= ResolveSymbol(mod, "XMemFree", api.XMemFree);
    ok &= ResolveSymbol(mod, "XMemFreeDefault", api.XMemFreeDefault);
    ok &= ResolveSymbol(mod, "XMemFreePhysicalPages", api.XMemFreePhysicalPages);
    ok &= ResolveSymbol(mod, "XMemGetWorkingSetStatistics", api.XMemGetWorkingSetStatistics);
    ok &= ResolveSymbol(mod, "XMemIsToolsMemAvailable", api.XMemIsToolsMemAvailable);
    ok &= ResolveSymbol(mod, "XMemMapPhysicalPages", api.XMemMapPhysicalPages);
    ok &= ResolveSymbol(mod, "XMemMapPhysicalPagesScatter", api.XMemMapPhysicalPagesScatter);
    ok &= ResolveSymbol(mod, "XMemTransferMemory", api.XMemTransferMemory);
    ok &= ResolveSymbol(mod, "XMemVirtualAlloc", api.XMemVirtualAlloc);
    ok &= ResolveSymbol(mod, "XMemVirtualQuery", api.XMemVirtualQuery);
    if (ok) {
        std::puts("PASS: resolved all 13 xmem.dll exports via GetProcAddress");
    }
    return ok;
}

bool TestToolsMem(const XMemExports& api) {
    CHECK(api.XMemIsToolsMemAvailable() == FALSE,
          "XMemIsToolsMemAvailable must return FALSE in retail PC compat mode");
    std::puts("PASS: XMemIsToolsMemAvailable returned FALSE");
    return true;
}

bool TestAllocFreeAndStats(const XMemExports& api) {
    // Null free safety.
    api.XMemFree(nullptr, 0);
    api.XMemFreeDefault(nullptr, 0);

    // Alignment tests up to 4 MiB.
    struct AlignCase {
        SIZE_T size;
        ULONGLONG attrs;
        SIZE_T expectedAlign;
        const char* label;
    };
    const AlignCase cases[] = {
        {512u, MakeXAllocAttributes(1, 0, 1, 0, 1, false, 0), 64u, "default-64B"},
        {1024u, MakeXAllocAttributes(2, 0, 1, 7, 1, false, 0), 256u, "align-256B"},
        {8192u, MakeXAllocAttributes(3, 0, 1, 11, 1, true, 0), 4096u, "align-4KiB-zero"},
        {16384u, MakeXAllocAttributes(4, 1, 1, 0, 1, true, 0), kPage64KiB, "pagesize-64KiB"},
        {65536u, MakeXAllocAttributes(5, 2, 1, 0, 1, true, 0), kPage2MiB, "pagesize-2MiB"},
        {131072u, MakeXAllocAttributes(6, 3, 1, 0, 1, true, 1), kPage4MiB, "pagesize-4MiB-phys"},
    };

    std::vector<std::pair<void*, ULONGLONG>> live;
    for (size_t i = 0; i < std::size(cases); ++i) {
        const auto& c = cases[i];
        void* p = (i % 2 == 0) ? api.XMemAlloc(c.size, c.attrs)
                               : api.XMemAllocDefault(c.size, c.attrs);
        CHECK(p != nullptr, c.label);
        const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
        CHECK((addr % c.expectedAlign) == 0, "allocation alignment check failed");

        const bool zeroInit = ((c.attrs >> 30u) & 1ULL) != 0u;
        if (zeroInit) {
            const auto* bytes = static_cast<const uint8_t*>(p);
            for (SIZE_T b = 0; b < c.size; ++b) {
                CHECK(bytes[b] == 0u, "zero-initialized allocation contained non-zero byte");
            }
        }
        std::memset(p, static_cast<int>(0x30u + i), c.size);
        live.emplace_back(p, c.attrs);
    }

    // Zero-size allocation must succeed and return a valid freeable pointer.
    void* zeroSized = api.XMemAlloc(0, 0);
    CHECK(zeroSized != nullptr, "zero-sized XMemAlloc returned nullptr");
    live.emplace_back(zeroSized, 0ULL);

    XMemWorkingSetStatistics stats{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) == TRUE,
          "XMemGetWorkingSetStatistics failed");
    CHECK(stats.GameLimit > 0u, "GameLimit should be non-zero");
    CHECK(stats.GameUsed >= 131072u, "GameUsed should track live XMemAlloc bytes");
    CHECK(stats.GameUsedPeak >= stats.GameUsed, "GameUsedPeak < GameUsed");
    CHECK(stats.GpuOptimalBandwidthLimit > 0u && stats.GpuOptimalBandwidthLimit <= stats.GameLimit,
          "GpuOptimalBandwidthLimit invalid");
    CHECK(stats.ToolsLimit == 0u && stats.ToolsUsed == 0u, "Retail tools limits should be 0");
    CHECK(stats.StackUsed > 0u, "StackUsed should be reported when XMEM_WORKING_SET_STACK is set");
    CHECK(stats.KernelPoolLimit > 0u && stats.KernelPoolUsed > 0u, "KernelPool stats should be reported");
    CHECK(stats.CpuPageTableSize > 0u, "CpuPageTableSize should be reported for live allocations");
    CHECK(stats.reserved1[0] == 0u && stats.reserved1[1] == 0u, "reserved1 must be zero");

    // Zero-init check after dirty reuse on CRT heap.
    const ULONGLONG dirtyAttrs = MakeXAllocAttributes(9, 0, 1, 0, 1, false, 0);
    const ULONGLONG cleanAttrs = MakeXAllocAttributes(9, 0, 1, 0, 1, true, 0);
    void* dirty = api.XMemAlloc(4096, dirtyAttrs);
    CHECK(dirty != nullptr, "dirty alloc failed");
    std::memset(dirty, 0xA5, 4096);
    api.XMemFree(dirty, dirtyAttrs);
    void* clean = api.XMemAlloc(4096, cleanAttrs);
    CHECK(clean != nullptr, "clean alloc failed");
    for (size_t i = 0; i < 4096; ++i) {
        CHECK(static_cast<const uint8_t*>(clean)[i] == 0u, "zero-init did not clear recycled block");
    }
    api.XMemFreeDefault(clean, cleanAttrs);

    // Cross-free all live allocations.
    for (size_t i = 0; i < live.size(); ++i) {
        if (i % 2 == 0) {
            api.XMemFreeDefault(live[i].first, live[i].second);
        } else {
            api.XMemFree(live[i].first, live[i].second);
        }
    }

    XMemWorkingSetStatistics afterFree{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &afterFree) == TRUE,
          "XMemGetWorkingSetStatistics after free failed");
    CHECK(afterFree.GameUsed == 0u, "GameUsed should be 0 after free");
    CHECK(afterFree.GameUsedPeak >= stats.GameUsed, "GameUsedPeak lost");

    // Parameter validation & per-category flag filtering on XMemGetWorkingSetStatistics.
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, nullptr) == FALSE &&
              GetLastError() == ERROR_INVALID_PARAMETER,
          "nullptr Statistics should fail with ERROR_INVALID_PARAMETER");
    CHECK(api.XMemGetWorkingSetStatistics(0u, &afterFree) == FALSE &&
              GetLastError() == ERROR_INVALID_PARAMETER,
          "zero WorkingSetFlags should fail with ERROR_INVALID_PARAMETER");

    XMemWorkingSetStatistics titleOnly{};
    std::memset(&titleOnly, 0xCC, sizeof(titleOnly));
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetTitle, &titleOnly) == TRUE,
          "XMEM_WORKING_SET_TITLE query failed");
    CHECK(titleOnly.GameLimit == afterFree.GameLimit && titleOnly.GameUsedPeak == afterFree.GameUsedPeak,
          "title-only stats mismatch");
    CHECK(titleOnly.StackUsed == 0u && titleOnly.KernelPoolLimit == 0u && titleOnly.CpuPageTableSize == 0u,
          "title-only query should zero non-requested categories");

    std::printf("PASS: XMemAlloc/Default/Free/Default (64B..4MiB, zero-init, stats peak=%llu bytes)\n",
                static_cast<unsigned long long>(afterFree.GameUsedPeak));
    return true;
}

bool TestTransferMemory(const XMemExports& api) {
    XMemWorkingSetStatistics before{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &before) == TRUE,
          "initial stats query failed");
    CHECK(before.GameLimit > 64u * 1024u * 1024u, "expected realistic title GameLimit");

    // Invalid transfer type must fail with ERROR_INVALID_PARAMETER.
    SetLastError(ERROR_SUCCESS);
    CHECK(api.XMemTransferMemory(static_cast<XMemTransferType>(3), kPage64KiB) == FALSE &&
              GetLastError() == ERROR_INVALID_PARAMETER,
          "invalid TransferType should fail with ERROR_INVALID_PARAMETER");

    // Zero-size transfers are valid no-ops for all 3 GDKX transfer types.
    CHECK(api.XMemTransferMemory(kXMemTransferTitleToSystem, 0u) == TRUE, "zero TitleToSystem failed");
    CHECK(api.XMemTransferMemory(kXMemTransferToolsToSystem, 0u) == TRUE, "zero ToolsToSystem failed");
    CHECK(api.XMemTransferMemory(kXMemTransferToolsToTitle, 0u) == TRUE, "zero ToolsToTitle failed");

    // Retail mode has ToolsLimit == 0, so non-zero tools transfers must fail cleanly.
    SetLastError(ERROR_SUCCESS);
    CHECK(api.XMemTransferMemory(kXMemTransferToolsToSystem, kPage64KiB) == FALSE &&
              GetLastError() == ERROR_NOT_ENOUGH_MEMORY,
          "non-zero ToolsToSystem in retail mode should fail with ERROR_NOT_ENOUGH_MEMORY");
    SetLastError(ERROR_SUCCESS);
    CHECK(api.XMemTransferMemory(kXMemTransferToolsToTitle, kPage64KiB) == FALSE &&
              GetLastError() == ERROR_NOT_ENOUGH_MEMORY,
          "non-zero ToolsToTitle in retail mode should fail with ERROR_NOT_ENOUGH_MEMORY");

    // Transferring 64 MiB from Title to System reduces GameLimit by 64 MiB.
    constexpr SIZE_T kTransferBytes = 64u * 1024u * 1024u;
    CHECK(api.XMemTransferMemory(kXMemTransferTitleToSystem, kTransferBytes) == TRUE,
          "TitleToSystem 64 MiB transfer failed");
    XMemWorkingSetStatistics after{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &after) == TRUE,
          "post-transfer stats query failed");
    CHECK(after.GameLimit == before.GameLimit - kTransferBytes,
          "GameLimit did not decrease by transferred bytes");

    // Over-budget TitleToSystem transfer must fail without altering GameLimit.
    SetLastError(ERROR_SUCCESS);
    CHECK(api.XMemTransferMemory(kXMemTransferTitleToSystem, after.GameLimit + kPage64KiB) == FALSE &&
              GetLastError() == ERROR_NOT_ENOUGH_MEMORY,
          "over-budget TitleToSystem transfer should fail with ERROR_NOT_ENOUGH_MEMORY");
    XMemWorkingSetStatistics afterReject{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &afterReject) == TRUE &&
              afterReject.GameLimit == after.GameLimit,
          "rejected transfer must not mutate GameLimit");

    std::puts("PASS: XMemTransferMemory (GDKX quota accounting, retail tools bounds, invalid enum checks)");
    return true;
}

bool TestVirtualAllocAndQuery(const XMemExports& api) {
    // Xbox-only flags sanitization + 64 KiB page hint.
    const DWORD xboxFlags =
        MEM_RESERVE | MEM_COMMIT | kXboxMemGraphics | kXboxMem64kPages | kXboxMemTitleOverride;
    const DWORD xboxProt = PAGE_READWRITE | kXboxPageGpuCoherent | kXboxPageGpuReadOnly;
    void* v64 = api.XMemVirtualAlloc(nullptr, 256u * 1024u, xboxFlags, xboxProt);
    CHECK(v64 != nullptr, "XMemVirtualAlloc with Xbox flags failed");
    CHECK((reinterpret_cast<uintptr_t>(v64) % kPage64KiB) == 0, "v64 not 64 KiB aligned");

    auto* words = static_cast<uint32_t*>(v64);
    words[0] = 0x11223344u;
    words[65535] = 0x55667788u;
    CHECK(words[0] == 0x11223344u && words[65535] == 0x55667788u, "v64 memory R/W failed");

    MEMORY_BASIC_INFORMATION mbi{};
    CHECK(api.XMemVirtualQuery(v64, &mbi, sizeof(mbi)) == sizeof(mbi),
          "XMemVirtualQuery on v64 failed");
    CHECK(mbi.AllocationBase == v64, "mbi.AllocationBase mismatch");
    CHECK(mbi.State == MEM_COMMIT, "mbi.State should be MEM_COMMIT");
    CHECK((mbi.Protect & 0xFFu) == PAGE_READWRITE, "mbi.Protect base protection mismatch");
    CHECK((mbi.Protect & kXboxPageGpuCoherent) != 0u, "Xbox PAGE_GPU_COHERENT not preserved");
    CHECK((mbi.AllocationProtect & kXboxPageGpuReadOnly) != 0u, "Xbox PAGE_GPU_READONLY not preserved");

    auto* bootPage = static_cast<volatile uint32_t*>(api.XMemVirtualAlloc(
        nullptr, kPage64KiB, MEM_RESERVE | MEM_COMMIT | kXboxMem2MbPages, 0x183u));
    CHECK(bootPage != nullptr, "Scarlett boot allocation failed");
    CHECK(VirtualQuery(const_cast<uint32_t*>(bootPage), &mbi, sizeof(mbi)) == sizeof(mbi) &&
          mbi.Protect == PAGE_READWRITE, "Scarlett boot allocation acquired a Windows guard page");
    bootPage[4] = 0xA5A5u;
    CHECK(bootPage[4] == 0xA5A5u, "Scarlett boot memory R/W failed");
    CHECK(VirtualFree(const_cast<uint32_t*>(bootPage), 0, MEM_RELEASE), "Scarlett boot allocation free failed");

    auto* committed64k = static_cast<volatile uint32_t*>(api.XMemVirtualAlloc(
        nullptr, kPage64KiB, MEM_RESERVE | MEM_COMMIT | MEM_64K_PAGES, 0x181u));
    CHECK(committed64k != nullptr, "Scarlett 64 KiB commit failed");
    CHECK(VirtualQuery(const_cast<uint32_t*>(committed64k), &mbi, sizeof(mbi)) == sizeof(mbi) &&
          mbi.State == MEM_COMMIT && mbi.Protect == PAGE_READWRITE, "Scarlett 64 KiB commit remained a placeholder");
    committed64k[4] = 0x1234u;
    CHECK(committed64k[4] == 0x1234u, "Scarlett 64 KiB committed memory R/W failed");
    CHECK(VirtualFree(const_cast<uint32_t*>(committed64k), 0, MEM_RELEASE), "Scarlett 64 KiB free failed");

    void* guardPage = api.XMemVirtualAlloc(nullptr, kPage64KiB, MEM_RESERVE | MEM_COMMIT,
                                           PAGE_READWRITE | PAGE_GUARD);
    CHECK(guardPage != nullptr, "Explicit Win32 guard allocation failed");
    CHECK(VirtualQuery(guardPage, &mbi, sizeof(mbi)) == sizeof(mbi) && (mbi.Protect & PAGE_GUARD) != 0u,
          "Explicit Win32 guard flag was dropped");
    CHECK(VirtualFree(guardPage, 0, MEM_RELEASE), "Win32 guard allocation free failed");

    // 2 MiB and 4 MiB aligned virtual allocations.
    void* v2m = api.XMemVirtualAlloc(
        nullptr, kPage2MiB, MEM_RESERVE | MEM_COMMIT | kXboxMem2MbPages | kXboxMemGraphics,
        PAGE_READWRITE | kXboxPageGpuCoherent);
    CHECK(v2m != nullptr, "2 MiB XMemVirtualAlloc failed");
    CHECK((reinterpret_cast<uintptr_t>(v2m) % kPage2MiB) == 0, "v2m not 2 MiB aligned");

    void* v4m = api.XMemVirtualAlloc(
        nullptr, kPage4MiB, MEM_RESERVE | MEM_COMMIT | kXboxMem4MbPages, PAGE_READWRITE);
    CHECK(v4m != nullptr, "4 MiB XMemVirtualAlloc failed");
    CHECK((reinterpret_cast<uintptr_t>(v4m) % kPage4MiB) == 0, "v4m not 4 MiB aligned");

    // Two-step MEM_RESERVE then MEM_COMMIT.
    void* reserved = api.XMemVirtualAlloc(nullptr, 128u * 1024u, MEM_RESERVE | kXboxMemGraphics, PAGE_READWRITE);
    CHECK(reserved != nullptr, "MEM_RESERVE failed");
    void* committed = api.XMemVirtualAlloc(reserved, 64u * 1024u, MEM_COMMIT, PAGE_READWRITE);
    CHECK(committed == reserved, "subsequent MEM_COMMIT failed");
    *static_cast<uint64_t*>(committed) = 0xCAFE1234567890ABULL;
    CHECK(*static_cast<uint64_t*>(committed) == 0xCAFE1234567890ABULL, "committed R/W failed");

    // Stats reflect committed virtual bytes.
    XMemWorkingSetStatistics stats{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) == TRUE, "stats query failed");
    const UINT64 expectedVirtual = 256u * 1024u + kPage2MiB + kPage4MiB + 64u * 1024u;
    CHECK(stats.GameUsed == expectedVirtual, "GameUsed virtual mismatch");

    // Passthrough XMemVirtualQuery on a stack address.
    int stackVar = 42;
    MEMORY_BASIC_INFORMATION stackMbi{};
    CHECK(api.XMemVirtualQuery(&stackVar, &stackMbi, sizeof(stackMbi)) == sizeof(stackMbi),
          "XMemVirtualQuery on stack address failed");
    CHECK(stackMbi.State == MEM_COMMIT, "stack variable should be MEM_COMMIT");

    // Free via standard Win32 VirtualFree and verify reconciliation.
    CHECK(VirtualFree(v64, 0, MEM_RELEASE) == TRUE, "VirtualFree(v64) failed");
    CHECK(VirtualFree(v2m, 0, MEM_RELEASE) == TRUE, "VirtualFree(v2m) failed");
    CHECK(VirtualFree(v4m, 0, MEM_RELEASE) == TRUE, "VirtualFree(v4m) failed");
    CHECK(VirtualFree(reserved, 0, MEM_RELEASE) == TRUE, "VirtualFree(reserved) failed");

    MEMORY_BASIC_INFORMATION freedMbi{};
    CHECK(api.XMemVirtualQuery(v64, &freedMbi, sizeof(freedMbi)) == sizeof(freedMbi),
          "XMemVirtualQuery after VirtualFree failed");
    CHECK(freedMbi.State == MEM_FREE, "freed region should report MEM_FREE");

    XMemWorkingSetStatistics afterStats{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &afterStats) == TRUE, "after stats failed");
    CHECK(afterStats.GameUsed == 0u, "GameUsed should reconcile to 0");
    CHECK(afterStats.GameUsedPeak >= expectedVirtual, "GameUsedPeak lost");

    std::puts("PASS: XMemVirtualAlloc & XMemVirtualQuery (Xbox flags, 64KiB/2MiB/4MiB align, reconciliation)");
    return true;
}

bool TestExplicitPlaceholderMapping(const XMemExports& api) {
    auto* base = static_cast<uint8_t*>(api.XMemVirtualAlloc(nullptr, 2 * kPage64KiB, 0x00042000u, 0x7u));
    CHECK(base, "Explicit Xbox placeholder reservation failed");
    CHECK(VirtualFree(base, kPage64KiB, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER),
          "Splitting the Xbox placeholder through VirtualFree failed");
    CHECK(api.XMemVirtualAlloc(base, kPage64KiB, 0x20406000u, 0x27u) == base,
          "Preparing the split placeholder failed");

    ULONG_PTR count = 1;
    ULONG_PTR page = 0;
    CHECK(api.XMemAllocatePhysicalPages(0x280u, &count, &page) && count == 1, "Allocating the physical page failed");
    CHECK(api.XMemMapPhysicalPages(base, count, &page), "Mapping the explicit placeholder failed");
    MEMORY_BASIC_INFORMATION view{};
    CHECK(VirtualQuery(base, &view, sizeof(view)) == sizeof(view) &&
          view.Protect == PAGE_READWRITE, "0x280 Xbox bank allocation must map as shared PAGE_READWRITE");
    base[0] = 0x5A;
    CHECK(base[0] == 0x5A, "Mapped physical page is not writable");
    CHECK(api.XMemMapPhysicalPages(base, count, nullptr), "Unmapping the explicit placeholder page failed");
    CHECK(api.XMemFreePhysicalPages(count, &page), "Freeing the explicit placeholder page failed");
    CHECK(VirtualFree(base, 0, MEM_RELEASE), "Releasing the mapped placeholder failed");
    CHECK(VirtualFree(base + kPage64KiB, 0, MEM_RELEASE), "Releasing the other placeholder failed");
    std::puts("PASS: Scarlett placeholder reserve, split and physical mapping");
    return true;
}

bool TestPhysicalWriteCopy(const XMemExports& api) {
    constexpr size_t slotCount = 4;
    constexpr size_t byteOffset = 0xB4E0;
    constexpr DWORD flags[] = {PAGE_WRITECOPY, PAGE_EXECUTE_WRITECOPY};
    for (const auto flag : flags) {
        ULONG_PTR count = 1;
        ULONG_PTR pfn{};
        CHECK(api.XMemAllocatePhysicalPages(flag, &count, &pfn) && count == 1, "Allocating write-copy page failed");
        auto* base = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, slotCount * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, PAGE_READWRITE));
        CHECK(base != nullptr, "Reserving write-copy views failed");
        PVOID scatter[] = {base + kPage64KiB, base + 2 * kPage64KiB, base + 3 * kPage64KiB};
        ULONG_PTR repeated[] = {pfn, pfn, pfn};
        CHECK(api.XMemMapPhysicalPages(base, 1, &pfn), "Mapping contiguous write-copy view failed");
        CHECK(api.XMemMapPhysicalPagesScatter(scatter, 3, repeated), "Mapping scatter write-copy views failed");

        for (size_t i = 0; i < slotCount; ++i) {
            MEMORY_BASIC_INFORMATION view{};
            CHECK(VirtualQuery(base + i * kPage64KiB, &view, sizeof(view)) == sizeof(view) &&
                  view.State == MEM_COMMIT && view.Type == MEM_MAPPED && view.Protect == (flag & 0xFFu),
                  "Write-copy view protection did not match the request");
        }

        auto* first = reinterpret_cast<volatile uint32_t*>(base + byteOffset);
        auto* second = reinterpret_cast<volatile uint32_t*>(base + kPage64KiB + byteOffset);
        auto* third = reinterpret_cast<volatile uint32_t*>(base + 2 * kPage64KiB + byteOffset);
        auto* fourth = reinterpret_cast<volatile uint32_t*>(base + 3 * kPage64KiB + byteOffset);
        *first = 0x000DDCE7u;
        CHECK(*second == 0 && *third == 0 && *fourth == 0, "Contiguous write leaked to peer views");
        *second = 0x726932DEu;
        *third = 0x12345678u;
        CHECK(*first == 0x000DDCE7u && *second == 0x726932DEu &&
              *third == 0x12345678u && *fourth == 0, "Scatter writes overwrote a peer view");

        CHECK(api.XMemMapPhysicalPages(base, 1, &pfn) && *first == 0,
              "Remapping the same PFN did not restore the original section bytes");
        CHECK(*second == 0x726932DEu && *third == 0x12345678u, "Remap changed peer views");
        CHECK(api.XMemMapPhysicalPagesScatter(scatter, 3, nullptr), "Unmapping scatter write-copy views failed");
        CHECK(api.XMemMapPhysicalPages(base, 1, nullptr), "Unmapping contiguous write-copy view failed");
        CHECK(VirtualFree(base, 0, MEM_RELEASE), "Releasing write-copy placeholders failed");
        CHECK(api.XMemFreePhysicalPages(1, &pfn), "Freeing write-copy page failed");
    }
    std::puts("PASS: Physical write-copy views (0x08, 0x80, repeated PFN isolation and remap)");
    return true;
}

bool TestPhysicalWriteCopyWithoutPlaceholder(const XMemExports& api) {
    constexpr DWORD flags[] = {PAGE_WRITECOPY, PAGE_EXECUTE_WRITECOPY, PAGE_EXECUTE_READWRITE};
    for (const auto flag : flags) {
        // Supply free, allocation-granularity-aligned addresses to take the
        // MapViewOfFileEx path without changing the DLL's API availability.
        auto* first = static_cast<uint8_t*>(VirtualAlloc(nullptr, 2 * kPage64KiB, MEM_RESERVE, PAGE_NOACCESS));
        CHECK(first, "Reserving test addresses for MapViewOfFileEx failed");
        auto* second = first + kPage64KiB;
        CHECK(VirtualFree(first, 0, MEM_RELEASE), "Releasing test reservation failed");

        ULONG_PTR count = 1;
        ULONG_PTR pfn{};
        CHECK(api.XMemAllocatePhysicalPages(flag, &count, &pfn) && count == 1, "Allocating fallback page failed");
        CHECK(api.XMemMapPhysicalPages(first, 1, &pfn), "Mapping first fallback view failed");
        CHECK(api.XMemMapPhysicalPages(second, 1, &pfn), "Mapping second fallback view failed");

        MEMORY_BASIC_INFORMATION view{};
        CHECK(VirtualQuery(first, &view, sizeof(view)) == sizeof(view) &&
              view.State == MEM_COMMIT && view.Type == MEM_MAPPED && view.Protect == (flag & 0xFFu),
              "Fallback view protection did not match the request");
        auto* firstByte = static_cast<volatile uint8_t*>(first);
        auto* secondByte = static_cast<volatile uint8_t*>(second);
        *firstByte = 0x5Au;
        const bool shared = flag == PAGE_EXECUTE_READWRITE;
        CHECK(*secondByte == (shared ? 0x5Au : 0u), "Fallback view sharing did not match the request");
        *secondByte = 0xA5u;
        CHECK(*firstByte == (shared ? 0xA5u : 0x5Au), "Fallback peer write did not match the request");

        CHECK(api.XMemMapPhysicalPages(first, 1, nullptr), "Unmapping first fallback view failed");
        CHECK(api.XMemMapPhysicalPages(second, 1, nullptr), "Unmapping second fallback view failed");
        CHECK(VirtualQuery(first, &view, sizeof(view)) == sizeof(view) && view.State == MEM_FREE,
              "Fallback unmap did not return a free address");
        CHECK(api.XMemFreePhysicalPages(1, &pfn), "Freeing fallback page failed");
    }
    std::puts("PASS: MapViewOfFileEx fallback (0x08, 0x80 and shared RWX)");
    return true;
}

bool TestPhysicalPagePool64KiB(const XMemExports& api) {
    ULONG_PTR count = 4;
    ULONG_PTR pfns[4]{};
    CHECK(api.XMemAllocatePhysicalPages(
              kXboxMem64kPages | kXboxMemGraphics | PAGE_READWRITE, &count, pfns) == TRUE,
          "XMemAllocatePhysicalPages(64KiB x 4) failed");
    CHECK(count == 4, "expected 4 allocated 64 KiB physical pages");
    CHECK(pfns[1] - pfns[0] == 0x10u, "MEM_64K_PAGES must allocate 64 KiB pages (0x10 PFN stride), not 2 MiB");
    for (int i = 0; i < 4; ++i) {
        CHECK(pfns[i] != 0, "PFN must be non-zero");
        for (int j = i + 1; j < 4; ++j) {
            CHECK(pfns[i] != pfns[j], "PFNs must be unique");
        }
    }

    XMemWorkingSetStatistics stats{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) == TRUE, "stats failed");
    CHECK(stats.GameAllocatedPhysicalPageCount == 4u, "GameAllocatedPhysicalPageCount should be 4");
    CHECK(stats.GameUsed == 4u * kPage64KiB, "GameUsed should be 256 KiB");
    CHECK(stats.GpuOptimalBandwidthUsed == 4u * kPage64KiB, "GpuOptimalBandwidthUsed should track graphics physical pages");

    // Reserve two independent placeholder virtual regions A and B.
    auto* viewA = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, 4u * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, PAGE_READWRITE));
    auto* viewB = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, 4u * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, PAGE_READWRITE));
    CHECK(viewA != nullptr && viewB != nullptr, "placeholder reservation failed");

    // Contiguously map [pfn0, pfn1, pfn2, pfn3] into viewA.
    CHECK(api.XMemMapPhysicalPages(viewA, 4, pfns) == TRUE,
          "XMemMapPhysicalPages(viewA) failed");

    // Scatter-map into viewB with permutation + aliasing (pfn1 mapped TWICE in viewB + once in viewA).
    PVOID scatterAddrs[4] = {
        viewB + 0u * kPage64KiB,
        viewB + 1u * kPage64KiB,
        viewB + 2u * kPage64KiB,
        viewB + 3u * kPage64KiB,
    };
    ULONG_PTR scatterPfns[4] = {pfns[3], pfns[1], pfns[0], pfns[1]};
    CHECK(api.XMemMapPhysicalPagesScatter(scatterAddrs, 4, scatterPfns) == TRUE,
          "XMemMapPhysicalPagesScatter(viewB) failed");

    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) == TRUE, "stats failed");
    CHECK(stats.GpuPageTableSize > 0u, "GpuPageTableSize should be > 0 while mapped");

    // Write unique signatures via viewA and verify IMMEDIATE shared-memory coherence via viewB!
    for (size_t p = 0; p < 4; ++p) {
        auto* pagePtr = reinterpret_cast<uint64_t*>(viewA + p * kPage64KiB);
        pagePtr[0] = 0xA000000000000000ULL | (p + 1u);
        pagePtr[(kPage64KiB / sizeof(uint64_t)) - 1u] = 0xB000000000000000ULL | (p + 1u);
    }

    const auto ReadFirst = [](const uint8_t* base, size_t slot) -> uint64_t {
        return *reinterpret_cast<const uint64_t*>(base + slot * kPage64KiB);
    };
    const auto ReadLast = [](const uint8_t* base, size_t slot) -> uint64_t {
        return reinterpret_cast<const uint64_t*>(base + slot * kPage64KiB)[(kPage64KiB / 8u) - 1u];
    };

    CHECK(ReadFirst(viewB, 0) == 0xA000000000000004ULL && ReadLast(viewB, 0) == 0xB000000000000004ULL,
          "viewB[0] <-> pfn3 coherence failed");
    CHECK(ReadFirst(viewB, 1) == 0xA000000000000002ULL && ReadLast(viewB, 1) == 0xB000000000000002ULL,
          "viewB[1] <-> pfn1 coherence failed");
    CHECK(ReadFirst(viewB, 2) == 0xA000000000000001ULL && ReadLast(viewB, 2) == 0xB000000000000001ULL,
          "viewB[2] <-> pfn0 coherence failed");
    CHECK(ReadFirst(viewB, 3) == 0xA000000000000002ULL && ReadLast(viewB, 3) == 0xB000000000000002ULL,
          "viewB[3] <-> pfn1 alias coherence failed");

    // Write through alias viewB[3] -> MUST immediately reflect in BOTH viewA[1] and viewB[1]!
    *reinterpret_cast<uint64_t*>(viewB + 3u * kPage64KiB + 128u) = 0xF00DCAFE1337BEEFULL;
    CHECK(*reinterpret_cast<const uint64_t*>(viewA + 1u * kPage64KiB + 128u) == 0xF00DCAFE1337BEEFULL,
          "reverse alias write viewB[3] -> viewA[1] failed");
    CHECK(*reinterpret_cast<const uint64_t*>(viewB + 1u * kPage64KiB + 128u) == 0xF00DCAFE1337BEEFULL,
          "peer alias write viewB[3] -> viewB[1] failed");

    // Remap viewB[0] in place from pfn3 -> pfn2.
    PVOID remapAddr[1] = {viewB + 0u * kPage64KiB};
    ULONG_PTR remapPfn[1] = {pfns[2]};
    CHECK(api.XMemMapPhysicalPagesScatter(remapAddr, 1, remapPfn) == TRUE, "in-place remap failed");
    CHECK(ReadFirst(viewB, 0) == 0xA000000000000003ULL, "remapped viewB[0] <-> pfn2 mismatch");

    // Unmap viewB via scatter nullptr and viewA via contiguous nullptr.
    CHECK(api.XMemMapPhysicalPagesScatter(scatterAddrs, 4, nullptr) == TRUE, "scatter unmap failed");
    CHECK(api.XMemMapPhysicalPages(viewA, 4, nullptr) == TRUE, "contiguous unmap failed");

    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) == TRUE, "stats failed");
    CHECK(stats.GpuPageTableSize == 0u, "GpuPageTableSize should be 0 after unmap");

    // Releasing both placeholder regions via standard Win32 VirtualFree confirms clean coalescing!
    CHECK(VirtualFree(viewA, 0, MEM_RELEASE) == TRUE, "VirtualFree(viewA) after coalesce failed");
    CHECK(VirtualFree(viewB, 0, MEM_RELEASE) == TRUE, "VirtualFree(viewB) after coalesce failed");

    // Reject invalid / duplicate PFN free.
    ULONG_PTR dupPfns[2] = {pfns[0], pfns[0]};
    CHECK(api.XMemFreePhysicalPages(2, dupPfns) == FALSE, "duplicate PFN free must fail");
    ULONG_PTR bogusPfn[1] = {0x99999999u};
    CHECK(api.XMemFreePhysicalPages(1, bogusPfn) == FALSE, "unknown PFN free must fail");

    // Free in two partial batches: [pfn0, pfn2] then [pfn1, pfn3].
    ULONG_PTR batch1[2] = {pfns[0], pfns[2]};
    ULONG_PTR batch2[2] = {pfns[1], pfns[3]};
    CHECK(api.XMemFreePhysicalPages(2, batch1) == TRUE, "partial free batch1 failed");
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) == TRUE, "stats failed");
    CHECK(stats.GameAllocatedPhysicalPageCount == 2u && stats.GameUsed == 2u * kPage64KiB,
          "stats after partial physical free mismatch");

    CHECK(api.XMemFreePhysicalPages(2, batch2) == TRUE, "partial free batch2 failed");
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) == TRUE, "stats failed");
    CHECK(stats.GameAllocatedPhysicalPageCount == 0u && stats.GameUsed == 0u && stats.GpuOptimalBandwidthUsed == 0u,
          "stats after full physical free should be 0");

    std::puts("PASS: Physical page pool 64 KiB (scatter aliasing, bidirectional coherence, remap, coalesce, partial free)");
    return true;
}

bool TestPhysicalPagePoolLargeGranularities(const XMemExports& api) {
    // 2 MiB physical pages.
    {
        ULONG_PTR count = 2;
        ULONG_PTR pfns[2]{};
        CHECK(api.XMemAllocatePhysicalPages(kXboxMem2MbPages | PAGE_READWRITE, &count, pfns) == TRUE,
              "allocate 2 MiB physical pages failed");
        CHECK(count == 2, "expected 2 x 2 MiB pages");
        CHECK(pfns[1] - pfns[0] == 0x200u, "MEM_2MB_PAGES (0x20000000) must allocate 2 MiB pages (0x200 PFN stride)");

        auto* va = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, 2u * kPage2MiB, MEM_RESERVE | kXboxMem2MbPages, 0x23u));
        CHECK(va != nullptr, "2 MiB placeholder reservation failed");
        CHECK((reinterpret_cast<uintptr_t>(va) % kPage2MiB) == 0, "2 MiB placeholder unaligned");

        PVOID addrs[2] = {va, va + kPage2MiB};
        ULONG_PTR aliased[2] = {pfns[0], pfns[0]};
        CHECK(api.XMemMapPhysicalPagesScatter(addrs, 2, aliased) == TRUE, "2 MiB scatter alias failed");

        *reinterpret_cast<uint64_t*>(va) = 0x22222222AAAAAAA1ULL;
        *reinterpret_cast<uint64_t*>(va + kPage2MiB - sizeof(uint64_t)) = 0x22222222BBBBBBB2ULL;
        CHECK(*reinterpret_cast<const uint64_t*>(va + kPage2MiB) == 0x22222222AAAAAAA1ULL,
              "2 MiB start coherence failed");
        CHECK(*reinterpret_cast<const uint64_t*>(va + 2u * kPage2MiB - sizeof(uint64_t)) == 0x22222222BBBBBBB2ULL,
              "2 MiB end coherence failed");

        CHECK(api.XMemMapPhysicalPages(va, 2, nullptr) == TRUE, "2 MiB unmap failed");
        CHECK(VirtualFree(va, 0, MEM_RELEASE) == TRUE, "2 MiB VirtualFree failed");
        CHECK(api.XMemFreePhysicalPages(2, pfns) == TRUE, "2 MiB free failed");
    }

    // 4 MiB physical page.
    {
        ULONG_PTR count = 1;
        ULONG_PTR pfn[1]{};
        CHECK(api.XMemAllocatePhysicalPages(
                  kXboxMem4MbPages | kXboxMemGraphics | PAGE_READWRITE, &count, pfn) == TRUE,
              "allocate 4 MiB physical page failed");
        CHECK(count == 1 && pfn[0] != 0, "expected 1 x 4 MiB page");

        auto* va = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, 2u * kPage4MiB, MEM_RESERVE | MEM_PHYSICAL | kXboxMem4MbPages, PAGE_READWRITE));
        CHECK(va != nullptr, "4 MiB placeholder reservation failed");
        CHECK((reinterpret_cast<uintptr_t>(va) % kPage4MiB) == 0, "4 MiB placeholder unaligned");

        PVOID addrs[2] = {va, va + kPage4MiB};
        ULONG_PTR aliased[2] = {pfn[0], pfn[0]};
        CHECK(api.XMemMapPhysicalPagesScatter(addrs, 2, aliased) == TRUE, "4 MiB scatter alias failed");

        *reinterpret_cast<uint64_t*>(va) = 0x4444444411111111ULL;
        *reinterpret_cast<uint64_t*>(va + kPage4MiB - sizeof(uint64_t)) = 0x4444444499999999ULL;
        CHECK(*reinterpret_cast<const uint64_t*>(va + kPage4MiB) == 0x4444444411111111ULL,
              "4 MiB start coherence failed");
        CHECK(*reinterpret_cast<const uint64_t*>(va + 2u * kPage4MiB - sizeof(uint64_t)) == 0x4444444499999999ULL,
              "4 MiB end coherence failed");

        CHECK(api.XMemMapPhysicalPagesScatter(addrs, 2, nullptr) == TRUE, "4 MiB unmap failed");
        CHECK(VirtualFree(va, 0, MEM_RELEASE) == TRUE, "4 MiB VirtualFree failed");
        CHECK(api.XMemFreePhysicalPages(1, pfn) == TRUE, "4 MiB free failed");
    }

    std::puts("PASS: Physical page pool 2 MiB & 4 MiB granularities (aligned placeholders + shared coherence)");
    return true;
}

bool TestConcurrency(const XMemExports& api) {
    std::atomic<bool> failed{false};
    std::vector<std::thread> workers;
    constexpr int kThreads = 4;
    constexpr int kIters = 32;

    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            for (int i = 0; i < kIters; ++i) {
                const ULONGLONG attrs = MakeXAllocAttributes(
                    static_cast<uint32_t>(t), static_cast<uint32_t>(i % 2), 1, 6, 1, true, 0);
                void* p = api.XMemAlloc(4096u + static_cast<SIZE_T>(i * 64), attrs);
                if (!p) {
                    failed.store(true);
                    return;
                }
                std::memset(p, t + 1, 256);

                ULONG_PTR n = 1;
                ULONG_PTR pfn = 0;
                if (!api.XMemAllocatePhysicalPages(kXboxMem64kPages | PAGE_READWRITE, &n, &pfn) ||
                    n != 1 || pfn == 0) {
                    api.XMemFree(p, attrs);
                    failed.store(true);
                    return;
                }

                XMemWorkingSetStatistics st{};
                if (!api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &st)) {
                    failed.store(true);
                }

                if (!api.XMemFreePhysicalPages(1, &pfn)) {
                    failed.store(true);
                }
                api.XMemFree(p, attrs);
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }

    CHECK(!failed.load(), "concurrent worker reported error");
    XMemWorkingSetStatistics finalStats{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &finalStats) == TRUE, "final stats failed");
    CHECK(finalStats.GameAllocatedPhysicalPageCount == 0u, "leak after concurrency test (pages)");
    CHECK(finalStats.GpuPageTableSize == 0u, "leak after concurrency test (mappings)");
    CHECK(finalStats.GameUsed == 0u, "leak after concurrency test (bytes)");

    std::puts("PASS: Multi-threaded concurrency stress test (4 threads x 32 iters, zero leaks)");
    return true;
}

bool TestCoalescedLargeMappingPartialUnmapAndErrors(const XMemExports& api) {
    // 1. Large contiguous 128 MiB (2048 x 64 KiB) mapping in shared RW, 0x380 shared RW, and pure COW modes.
    constexpr ULONG_PTR kPages = 2048u; // 128 MiB -> 2 x 64 MiB coalesced views
    constexpr SIZE_T kTotalBytes = static_cast<SIZE_T>(kPages) * kPage64KiB;
    constexpr SIZE_T kExpectedChunkBytes = 64u * 1024u * 1024u;
    constexpr DWORD kModes[] = {
        kXboxMem64kPages | PAGE_READWRITE,
        0x380u,
        PAGE_EXECUTE_WRITECOPY,
    };

    for (const DWORD mode : kModes) {
        const bool isCow = (mode == PAGE_EXECUTE_WRITECOPY);
        ULONG_PTR count = kPages;
        std::vector<ULONG_PTR> pfns(kPages, 0);
        CHECK(api.XMemAllocatePhysicalPages(mode, &count, pfns.data()) == TRUE && count == kPages,
              "Large contiguous XMemAllocatePhysicalPages failed");

        auto* base = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, kTotalBytes, MEM_RESERVE | kXboxMem64kPages, PAGE_READWRITE));
        CHECK(base != nullptr, "Large contiguous placeholder reservation failed");

        CHECK(api.XMemMapPhysicalPages(base, kPages, pfns.data()) == TRUE,
              "Large contiguous XMemMapPhysicalPages failed");

        // Verify coalescing reduced VAD count (RegionSize == 64 MiB instead of 64 KiB).
        MEMORY_BASIC_INFORMATION mbi0{}, mbi1{};
        CHECK(VirtualQuery(base, &mbi0, sizeof(mbi0)) == sizeof(mbi0) &&
                  mbi0.State == MEM_COMMIT && mbi0.Type == MEM_MAPPED &&
                  mbi0.RegionSize == kExpectedChunkBytes,
              "First 64 MiB run was not coalesced into a single view");
        CHECK(VirtualQuery(base + kExpectedChunkBytes, &mbi1, sizeof(mbi1)) == sizeof(mbi1) &&
                  mbi1.State == MEM_COMMIT && mbi1.Type == MEM_MAPPED &&
                  mbi1.RegionSize == kExpectedChunkBytes,
              "Second 64 MiB run was not coalesced into a single view");

        XMemWorkingSetStatistics stats{};
        CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) == TRUE &&
                  stats.GpuPageTableSize > 0u,
              "GpuPageTableSize must be > 0 for coalesced views");

        // Map a peer alias of page 0 to confirm COW isolation vs shared coherence.
        auto* aliasVa = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, kPage64KiB, MEM_RESERVE | kXboxMem64kPages, PAGE_READWRITE));
        CHECK(aliasVa != nullptr, "Alias placeholder reservation failed");
        PVOID aliasAddr[1] = {aliasVa};
        ULONG_PTR aliasPfn[1] = {pfns[0]};
        CHECK(api.XMemMapPhysicalPagesScatter(aliasAddr, 1, aliasPfn) == TRUE,
              "Mapping peer alias of coalesced page 0 failed");

        // Dirty pages 0, 3, and 1024 (start of second 64 MiB chunk); leave page 4 untouched.
        *reinterpret_cast<volatile uint64_t*>(base + 0u * kPage64KiB + 64u) = 0x1111111122222222ULL;
        *reinterpret_cast<volatile uint64_t*>(base + 3u * kPage64KiB + 128u) = 0x3333333344444444ULL;
        *reinterpret_cast<volatile uint64_t*>(base + 1024u * kPage64KiB + 256u) = 0x5555555566666666ULL;

        const uint64_t peerVal = *reinterpret_cast<volatile uint64_t*>(aliasVa + 64u);
        CHECK(peerVal == (isCow ? 0ULL : 0x1111111122222222ULL),
              "Coalesced view peer alias semantics mismatch");

        // Partially unmap pages [1, 2] out of the first 64 MiB coalesced view.
        CHECK(api.XMemMapPhysicalPages(base + 1u * kPage64KiB, 2, nullptr) == TRUE,
              "Partial contiguous unmap inside coalesced view failed");

        MEMORY_BASIC_INFORMATION unmappedMbi{}, untouchedMbi{};
        CHECK(VirtualQuery(base + 1u * kPage64KiB, &unmappedMbi, sizeof(unmappedMbi)) == sizeof(unmappedMbi) &&
                  unmappedMbi.State == MEM_RESERVE && unmappedMbi.RegionSize == 2u * kPage64KiB,
              "Partially unmapped middle pages did not return to MEM_RESERVE placeholder");
        CHECK(*reinterpret_cast<volatile uint64_t*>(base + 0u * kPage64KiB + 64u) == 0x1111111122222222ULL,
              "Partial unmap lost data on surviving prefix page 0");
        CHECK(*reinterpret_cast<volatile uint64_t*>(base + 3u * kPage64KiB + 128u) == 0x3333333344444444ULL,
              "Partial unmap lost data on surviving suffix page 3");
        CHECK(VirtualQuery(base + 4u * kPage64KiB, &untouchedMbi, sizeof(untouchedMbi)) == sizeof(untouchedMbi) &&
                  untouchedMbi.State == MEM_COMMIT &&
                  untouchedMbi.Protect == static_cast<DWORD>(isCow ? PAGE_EXECUTE_WRITECOPY : PAGE_READWRITE),
              "Untouched surviving suffix page lost expected protection after split");
        CHECK(*reinterpret_cast<volatile uint64_t*>(aliasVa + 64u) == (isCow ? 0ULL : 0x1111111122222222ULL),
              "Partial split altered peer alias visibility");

        // In-place remap single page 5 inside surviving suffix to pfn[1024] (shared vs COW).
        PVOID remapAddr[1] = {base + 5u * kPage64KiB};
        ULONG_PTR remapPfn[1] = {pfns[1024]};
        CHECK(api.XMemMapPhysicalPagesScatter(remapAddr, 1, remapPfn) == TRUE,
              "In-place single-page remap inside coalesced suffix failed");
        CHECK(*reinterpret_cast<volatile uint64_t*>(base + 5u * kPage64KiB + 256u) ==
                  (isCow ? 0ULL : 0x5555555566666666ULL),
              "In-place remapped page contents mismatch");
        CHECK(*reinterpret_cast<volatile uint64_t*>(base + 3u * kPage64KiB + 128u) == 0x3333333344444444ULL,
              "In-place remap disturbed neighboring page 3");

        // Scatter-unmap single page 1025 out of second 64 MiB chunk.
        PVOID scatterUnmap[1] = {base + 1025u * kPage64KiB};
        CHECK(api.XMemMapPhysicalPagesScatter(scatterUnmap, 1, nullptr) == TRUE,
              "Scatter partial unmap inside coalesced chunk failed");
        CHECK(*reinterpret_cast<volatile uint64_t*>(base + 1024u * kPage64KiB + 256u) == 0x5555555566666666ULL,
              "Scatter partial unmap disturbed neighboring page 1024");

        // Full cleanup & coalesced VirtualFree check.
        CHECK(api.XMemMapPhysicalPagesScatter(aliasAddr, 1, nullptr) == TRUE, "Unmap alias failed");
        CHECK(api.XMemMapPhysicalPages(base, kPages, nullptr) == TRUE, "Full contiguous unmap failed");
        CHECK(VirtualFree(aliasVa, 0, MEM_RELEASE) == TRUE, "VirtualFree(aliasVa) failed");
        CHECK(VirtualFree(base, 0, MEM_RELEASE) == TRUE, "VirtualFree(base) after split/unmap failed");
        CHECK(api.XMemFreePhysicalPages(kPages, pfns.data()) == TRUE, "Freeing large physical pages failed");

        CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) == TRUE &&
                  stats.GpuPageTableSize == 0u && stats.GameAllocatedPhysicalPageCount == 0u,
              "Leak detected after large coalesced mapping test");
    }

    // 2. Contiguous XMemMapPhysicalPages across caller pre-split external placeholders.
    {
        auto* extBase = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, 2u * kPage64KiB, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS));
        CHECK(extBase != nullptr, "External placeholder reserve failed");
        CHECK(VirtualFree(extBase, kPage64KiB, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) == TRUE,
              "Pre-splitting external placeholder failed");
        ULONG_PTR count = 2;
        ULONG_PTR pfns[2]{};
        CHECK(api.XMemAllocatePhysicalPages(kXboxMem64kPages | PAGE_READWRITE, &count, pfns) == TRUE && count == 2,
              "Allocating 2 pages for pre-split external test failed");
        CHECK(api.XMemMapPhysicalPages(extBase, 2, pfns) == TRUE,
              "Contiguous map across pre-split external placeholders failed");
        extBase[0] = 0x41;
        extBase[kPage64KiB] = 0x42;
        CHECK(extBase[0] == 0x41 && extBase[kPage64KiB] == 0x42, "Pre-split external data check failed");
        CHECK(api.XMemMapPhysicalPages(extBase, 2, nullptr) == TRUE, "Unmap pre-split external failed");
        CHECK(VirtualFree(extBase, 2u * kPage64KiB, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS) == TRUE,
              "Coalesce pre-split external failed");
        CHECK(VirtualFree(extBase, 0, MEM_RELEASE) == TRUE, "Release external placeholder failed");
        CHECK(api.XMemFreePhysicalPages(2, pfns) == TRUE, "Free pre-split external pages failed");
    }

    // 3. Error preservation across partial failure + rollback.
    {
        ULONG_PTR count = 2;
        ULONG_PTR pfns[2]{};
        CHECK(api.XMemAllocatePhysicalPages(kXboxMem64kPages | PAGE_READWRITE, &count, pfns) == TRUE && count == 2,
              "Allocating pages for error-preservation test failed");

        // Allocate a 1-page managed placeholder and a 1-page regular MEM_COMMIT blocker.
        auto* goodVa = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, kPage64KiB, MEM_RESERVE | kXboxMem64kPages, PAGE_READWRITE));
        auto* badVa = static_cast<uint8_t*>(VirtualAlloc(nullptr, kPage64KiB, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        CHECK(goodVa != nullptr && badVa != nullptr, "Allocating error test VAs failed");

        // Scatter maps goodVa first (succeeds), then badVa (MEM_COMMIT -> ERROR_INVALID_ADDRESS),
        // forcing rollback of goodVa. GetLastError() must remain ERROR_INVALID_ADDRESS!
        PVOID addrs[2] = {goodVa, badVa};
        SetLastError(ERROR_SUCCESS);
        CHECK(api.XMemMapPhysicalPagesScatter(addrs, 2, pfns) == FALSE,
              "Mapping onto committed non-placeholder address must fail");
        const DWORD err = GetLastError();
        CHECK(err == ERROR_INVALID_ADDRESS, "Rollback clobbered ERROR_INVALID_ADDRESS");

        XMemWorkingSetStatistics stats{};
        CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) == TRUE && stats.GpuPageTableSize == 0u,
              "Rollback did not unmap previously mapped slot");
        MEMORY_BASIC_INFORMATION mbi{};
        CHECK(VirtualQuery(goodVa, &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.State == MEM_RESERVE,
              "Rolled-back slot did not return to MEM_RESERVE placeholder");

        // Non-placeholder MEM_RESERVE: MapViewOfFile3.external fails without clobbering to MapViewOfFileEx.
        auto* plainReserve = static_cast<uint8_t*>(VirtualAlloc(nullptr, kPage64KiB, MEM_RESERVE, PAGE_NOACCESS));
        CHECK(plainReserve != nullptr, "Plain MEM_RESERVE allocation failed");
        SetLastError(ERROR_SUCCESS);
        CHECK(api.XMemMapPhysicalPages(plainReserve, 1, pfns) == FALSE,
              "Mapping onto non-placeholder MEM_RESERVE must fail");
        const DWORD plainErr = GetLastError();
        CHECK(plainErr != ERROR_SUCCESS, "Failed non-placeholder map did not set Win32 error");

        // Invalid PFN preserves ERROR_INVALID_PARAMETER.
        ULONG_PTR bogus[1] = {0xDEADBEEFu};
        SetLastError(ERROR_SUCCESS);
        CHECK(api.XMemMapPhysicalPages(goodVa, 1, bogus) == FALSE && GetLastError() == ERROR_INVALID_PARAMETER,
              "Invalid PFN did not preserve ERROR_INVALID_PARAMETER");

        CHECK(VirtualFree(plainReserve, 0, MEM_RELEASE) == TRUE, "Free plainReserve failed");
        CHECK(VirtualFree(badVa, 0, MEM_RELEASE) == TRUE, "Free badVa failed");
        CHECK(VirtualFree(goodVa, 0, MEM_RELEASE) == TRUE, "Free goodVa failed");
        CHECK(api.XMemFreePhysicalPages(2, pfns) == TRUE, "Free error test pages failed");
    }

    std::puts("PASS: Coalesced 128 MiB mapping (RW, 0x380 shared RW & COW), partial unmap/remap splits, pre-split external, and error preservation");
    return true;
}

std::wstring GetSiblingDllPath() {
    wchar_t exePath[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return L"xmem.dll";
    }
    std::wstring path(exePath, len);
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return L"xmem.dll";
    }
    path.resize(slash + 1u);
    path += L"xmem.dll";
    return path;
}

// Synthetic 64-byte leaf function using CLZERO to clear a 64B-aligned line at rcx:
//   mov rax, rcx; clzero; ret; padded with 0x90 to 64 bytes.
constexpr uint64_t kSyntheticLeafRva = 0x10000ULL;
constexpr std::array<uint8_t, 64> MakeSyntheticClzeroLeaf() noexcept {
    std::array<uint8_t, 64> buf{};
    for (size_t i = 0; i < buf.size(); ++i) buf[i] = 0x90u;
    buf[0] = 0x48u; buf[1] = 0x89u; buf[2] = 0xC8u; // mov rax, rcx
    buf[3] = 0x0Fu; buf[4] = 0x01u; buf[5] = 0xFCu; // clzero
    buf[6] = 0xC3u;                                 // ret
    return buf;
}
constexpr std::array<uint8_t, 64> kSyntheticClzeroLeaf = MakeSyntheticClzeroLeaf();

// Synthetic SSE2 replacement for kSyntheticClzeroLeaf (34 bytes):
//   pxor xmm0, xmm0; mov rax, rcx; and rax, -0x40;
//   movntdq [rax+0x00..0x30], xmm0; sfence; ret
constexpr std::array<uint8_t, 34> kSyntheticSse2Patch = {
    0x66u, 0x0Fu, 0xEFu, 0xC0u,             // pxor xmm0, xmm0
    0x48u, 0x89u, 0xC8u,                    // mov rax, rcx
    0x48u, 0x83u, 0xE0u, 0xC0u,             // and rax, -64
    0x66u, 0x0Fu, 0xE7u, 0x00u,             // movntdq [rax+0x00], xmm0
    0x66u, 0x0Fu, 0xE7u, 0x40u, 0x10u,      // movntdq [rax+0x10], xmm0
    0x66u, 0x0Fu, 0xE7u, 0x40u, 0x20u,      // movntdq [rax+0x20], xmm0
    0x66u, 0x0Fu, 0xE7u, 0x40u, 0x30u,      // movntdq [rax+0x30], xmm0
    0x0Fu, 0xAEu, 0xF8u,                    // sfence
    0xC3u,                                  // ret
};

// Synthetic AVX replacement for kSyntheticClzeroLeaf (29 bytes):
//   vxorps xmm0, xmm0, xmm0; mov rax, rcx; and rax, -0x40;
//   vmovntdq [rax+0x00], ymm0; vmovntdq [rax+0x20], ymm0; sfence; vzeroupper; ret
constexpr std::array<uint8_t, 29> kSyntheticAvxPatch = {
    0xC5u, 0xF8u, 0x57u, 0xC0u,             // vxorps xmm0, xmm0, xmm0
    0x48u, 0x89u, 0xC8u,                    // mov rax, rcx
    0x48u, 0x83u, 0xE0u, 0xC0u,             // and rax, -64
    0xC5u, 0xFDu, 0xE7u, 0x00u,             // vmovntdq [rax+0x00], ymm0
    0xC5u, 0xFDu, 0xE7u, 0x40u, 0x20u,      // vmovntdq [rax+0x20], ymm0
    0x0Fu, 0xAEu, 0xF8u,                    // sfence
    0xC5u, 0xF8u, 0x77u,                    // vzeroupper
    0xC3u,                                  // ret
};

using GameClzeroFn = void (*)(void*);
using RawClzeroCallerFn = void (*)(void* targetLine, const void* clzeroStub);
using RawVoidFn = void (*)();

// Plain-C SEH wrappers (no C++ destructors in frame so /EHsc compiles cleanly under /W4 /WX).
DWORD InvokeVoidCatchSeh(RawVoidFn fn) noexcept {
    __try {
        fn();
        return 0u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
}

DWORD InvokeOneArgCatchSeh(GameClzeroFn fn, void* arg) noexcept {
    __try {
        fn(arg);
        return 0u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
}

DWORD InvokeTwoArgCatchSeh(RawClzeroCallerFn fn, void* arg0, const void* arg1) noexcept {
    __try {
        fn(arg0, arg1);
        return 0u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
}

DWORD ReadByteCatchSeh(const volatile uint8_t* ptr, uint8_t* outValue) noexcept {
    __try {
        const uint8_t v = *ptr;
        if (outValue) {
            *outValue = v;
        }
        return 0u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
}

uint8_t MakeSentinelByte(size_t index) noexcept {
    return static_cast<uint8_t>(((index * 37u + 13u) & 0xFEu) | 0x01u); // Always non-zero
}

void FillSentinelPattern(uint8_t* buf, size_t size) noexcept {
    for (size_t i = 0; i < size; ++i) {
        buf[i] = MakeSentinelByte(i);
    }
}

bool ContainsClzeroOpcode(const uint8_t* buf, size_t len) noexcept {
    if (!buf || len < 3u) {
        return false;
    }
    for (size_t i = 0; i + 3u <= len; ++i) {
        if (buf[i] == 0x0Fu && buf[i + 1u] == 0x01u && buf[i + 2u] == 0xFCu) {
            return true;
        }
    }
    return false;
}

bool TestClzeroSha256AndDetection() {
    using namespace pc_compat::clzero;

    // 1. Verify built-in SHA-256 against NIST test vectors.
    {
        const auto emptyDigest = Sha256(nullptr, 0u);
        constexpr std::array<uint8_t, 32> kEmptyExpected = {
            0xE3u, 0xB0u, 0xC4u, 0x42u, 0x98u, 0xFCu, 0x1Cu, 0x14u,
            0x9Au, 0xFBu, 0xF4u, 0xC8u, 0x99u, 0x6Fu, 0xB9u, 0x24u,
            0x27u, 0xAEu, 0x41u, 0xE4u, 0x64u, 0x9Bu, 0x93u, 0x4Cu,
            0xA4u, 0x95u, 0x99u, 0x1Bu, 0x78u, 0x52u, 0xB8u, 0x55u,
        };
        CHECK(emptyDigest == kEmptyExpected, "SHA-256 empty string vector mismatch");

        const uint8_t abc[3] = {'a', 'b', 'c'};
        const auto abcDigest = Sha256(abc, 3u);
        constexpr std::array<uint8_t, 32> kAbcExpected = {
            0xBAu, 0x78u, 0x16u, 0xBFu, 0x8Fu, 0x01u, 0xCFu, 0xEAu,
            0x41u, 0x41u, 0x40u, 0xDEu, 0x5Du, 0xAEu, 0x22u, 0x23u,
            0xB0u, 0x03u, 0x61u, 0xA3u, 0x96u, 0x17u, 0x7Au, 0x9Cu,
            0xB4u, 0x10u, 0xFFu, 0x61u, 0xF2u, 0x00u, 0x15u, 0xADu,
        };
        CHECK(abcDigest == kAbcExpected, "SHA-256 'abc' vector mismatch");
    }

    // 2. Verify CPUID detection invariants and PE bounds check on test host EXE.
    const CpuFeatures cpu = DetectCpuFeatures();
    if (cpu.bestIsa == IsaKind::Avx2) {
        CHECK(cpu.hasAvx && cpu.osYmmEnabled && cpu.hasAvx2, "Inconsistent AVX2 CPU feature flags");
    } else if (cpu.bestIsa == IsaKind::Avx) {
        CHECK(cpu.hasAvx && cpu.osYmmEnabled && !cpu.hasAvx2, "Inconsistent AVX CPU feature flags");
    }
    const auto leafDigest = Sha256(kSyntheticClzeroLeaf.data(), kSyntheticClzeroLeaf.size());
    LeafReplacementSpec bogusSpec{};
    bogusSpec.rva = 0x50000000ULL;
    bogusSpec.funcSize = kSyntheticClzeroLeaf.size();
    bogusSpec.expectedSha256 = leafDigest.data();
    bogusSpec.avxPatch = kSyntheticAvxPatch.data();
    bogusSpec.avxPatchSize = kSyntheticAvxPatch.size();
    bogusSpec.sse2Patch = kSyntheticSse2Patch.data();
    bogusSpec.sse2PatchSize = kSyntheticSse2Patch.size();
    CHECK(!TryInstallLeafPatchInModule(GetModuleHandleW(nullptr), bogusSpec, cpu.bestIsa),
          "Hot-patch unexpectedly matched out-of-bounds RVA in test EXE module");

    std::printf("PASS: CLZERO SHA-256, fingerprint verification, and CPUID detection (hasClzero=%d isa=%s)\n",
                cpu.hasClzero ? 1 : 0, IsaHotPatchLabel(cpu.bestIsa));
    return true;
}

bool TestClzeroPlan1HotPatch(std::vector<uint8_t>& outRefAligned64, std::vector<uint8_t>& outRefAligned32) {
    using namespace pc_compat::clzero;

    const CpuFeatures cpu = DetectCpuFeatures();
    const auto expectedDigest = Sha256(kSyntheticClzeroLeaf.data(), kSyntheticClzeroLeaf.size());
    std::vector<IsaKind> isasToTest;
    if (cpu.bestIsa == IsaKind::Avx2 || cpu.bestIsa == IsaKind::Avx) {
        isasToTest.push_back(cpu.bestIsa);
    }
    isasToTest.push_back(IsaKind::Sse2);

    constexpr size_t kDataSize = 512u;
    auto* dataBuf = static_cast<uint8_t*>(VirtualAlloc(nullptr, kDataSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(dataBuf != nullptr, "VirtualAlloc for Plan 1 data buffer failed");
    CHECK((reinterpret_cast<uintptr_t>(dataBuf) & 0x3Fu) == 0u, "VirtualAlloc base not 64B aligned");

    auto* codePage = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    CHECK(codePage != nullptr, "VirtualAlloc for Plan 1 executable page failed");

    auto verifyClearedLine = [](const uint8_t* buf, size_t len, size_t argOff) -> bool {
        const size_t lineStart = argOff & ~static_cast<size_t>(0x3Fu);
        for (size_t i = 0; i < len; ++i) {
            if (i >= lineStart && i < lineStart + 64u) {
                if (buf[i] != 0u) return false;
            } else {
                if (buf[i] != MakeSentinelByte(i)) return false;
            }
        }
        return true;
    };

    bool ok = true;
    for (const IsaKind isa : isasToTest) {
        const bool useAvx = (isa == IsaKind::Avx2 || isa == IsaKind::Avx);
        const uint8_t* patchData = useAvx ? kSyntheticAvxPatch.data() : kSyntheticSse2Patch.data();
        const size_t expectedSize = useAvx ? kSyntheticAvxPatch.size() : kSyntheticSse2Patch.size();

        DWORD oldProt = 0;
        CHECK(VirtualProtect(codePage, 4096u, PAGE_EXECUTE_READWRITE, &oldProt) == TRUE, "VirtualProtect RWX failed");
        std::memset(codePage, 0xCC, 4096u);
        std::memcpy(codePage, kSyntheticClzeroLeaf.data(), kSyntheticClzeroLeaf.size());
        CHECK(VirtualProtect(codePage, 4096u, PAGE_EXECUTE_READ, &oldProt) == TRUE, "VirtualProtect RX failed");

        size_t patchSize = 0;
        CHECK(PatchLeafFunctionInPlace(
                  codePage, kSyntheticClzeroLeaf.size(), expectedDigest.data(),
                  patchData, expectedSize, isa, kSyntheticLeafRva, &patchSize),
              "PatchLeafFunctionInPlace failed");
        CHECK(patchSize == expectedSize, "Unexpected hot-patch machine-code size");

        // Confirm protection was restored to PAGE_EXECUTE_READ.
        MEMORY_BASIC_INFORMATION mbi{};
        CHECK(VirtualQuery(codePage, &mbi, sizeof(mbi)) == sizeof(mbi) &&
                  (mbi.Protect & 0xFFu) == PAGE_EXECUTE_READ,
              "PatchLeafFunctionInPlace did not restore PAGE_EXECUTE_READ");

        // Confirm zero remaining 0F 01 FC bytes and exact 0xCC padding.
        CHECK(!ContainsClzeroOpcode(codePage, kSyntheticClzeroLeaf.size()), "Patched function still contains 0F 01 FC");
        for (size_t i = patchSize; i < kSyntheticClzeroLeaf.size(); ++i) {
            CHECK(codePage[i] == 0xCCu, "Trailing byte after patch is not 0xCC");
        }

        // Confirm re-patching an already-patched buffer is refused.
        CHECK(!PatchLeafFunctionInPlace(
                  codePage, kSyntheticClzeroLeaf.size(), expectedDigest.data(),
                  patchData, expectedSize, isa, kSyntheticLeafRva),
              "Re-patching patched buffer must be refused");

        auto fn = std::bit_cast<GameClzeroFn>(codePage);

        // Case A: 64-byte aligned rcx (offset 0x100 from 4 KiB page base).
        FillSentinelPattern(dataBuf, kDataSize);
        const DWORD ex64 = InvokeOneArgCatchSeh(fn, dataBuf + 0x100u);
        CHECK(ex64 == 0u, "Patched function raised exception on 64B-aligned rcx");
        if (!verifyClearedLine(dataBuf, kDataSize, 0x100u)) {
            ok = false;
            break;
        }
        if (outRefAligned64.empty()) {
            outRefAligned64.assign(dataBuf, dataBuf + kDataSize);
        } else {
            CHECK(std::memcmp(outRefAligned64.data(), dataBuf, kDataSize) == 0,
                  "AVX and SSE2 hot-patch outputs differed for 64B-aligned rcx");
        }

        // Case B: 32-byte aligned (non-64B aligned) rcx (offset 0x120 from 4 KiB page base).
        FillSentinelPattern(dataBuf, kDataSize);
        const DWORD ex32 = InvokeOneArgCatchSeh(fn, dataBuf + 0x120u);
        CHECK(ex32 == 0u, "Patched function raised exception on 32B-aligned rcx");
        if (!verifyClearedLine(dataBuf, kDataSize, 0x120u)) {
            ok = false;
            break;
        }
        if (outRefAligned32.empty()) {
            outRefAligned32.assign(dataBuf, dataBuf + kDataSize);
        } else {
            CHECK(std::memcmp(outRefAligned32.data(), dataBuf, kDataSize) == 0,
                  "AVX and SSE2 hot-patch outputs differed for 32B-aligned rcx");
        }
    }

    // Case C: Signature mismatch refuses to patch and leaves bytes untouched.
    if (ok) {
        DWORD oldProt = 0;
        CHECK(VirtualProtect(codePage, 4096u, PAGE_EXECUTE_READWRITE, &oldProt) == TRUE, "VirtualProtect RWX failed");
        auto mutated = kSyntheticClzeroLeaf;
        mutated[0x10u] ^= 0x80u;
        std::memcpy(codePage, mutated.data(), mutated.size());
        CHECK(VirtualProtect(codePage, 4096u, PAGE_EXECUTE_READ, &oldProt) == TRUE, "VirtualProtect RX failed");

        size_t patchSize = 999u;
        CHECK(!PatchLeafFunctionInPlace(
                  codePage, kSyntheticClzeroLeaf.size(), expectedDigest.data(),
                  kSyntheticSse2Patch.data(), kSyntheticSse2Patch.size(),
                  cpu.bestIsa, kSyntheticLeafRva, &patchSize),
              "Signature-mismatched buffer was patched unexpectedly");
        CHECK(patchSize == 0u, "Failed patch did not zero outPatchSize");
        CHECK(std::memcmp(codePage, mutated.data(), mutated.size()) == 0,
              "Failed patch modified bytes in target buffer");
    }

    // Case D: End-to-end TryInstallLeafPatchInModule on a synthetic PE64 image.
    if (ok) {
        constexpr size_t kSyntheticImageSize = 0x20000u;
        auto* imgBase = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, kSyntheticImageSize, MEM_RESERVE, PAGE_NOACCESS));
        CHECK(imgBase != nullptr, "VirtualAlloc(MEM_RESERVE) for synthetic PE64 image failed");
        auto* hdrPage = static_cast<uint8_t*>(
            VirtualAlloc(imgBase, 4096u, MEM_COMMIT, PAGE_READWRITE));
        auto* targetPage = static_cast<uint8_t*>(
            VirtualAlloc(imgBase + kSyntheticLeafRva, 4096u, MEM_COMMIT, PAGE_EXECUTE_READWRITE));
        CHECK(hdrPage != nullptr && targetPage != nullptr, "VirtualAlloc(MEM_COMMIT) for synthetic PE64 pages failed");

        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(hdrPage);
        dos->e_magic = IMAGE_DOS_SIGNATURE;
        dos->e_lfanew = 0x80;
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(hdrPage + dos->e_lfanew);
        nt->Signature = IMAGE_NT_SIGNATURE;
        nt->FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
        nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
        nt->OptionalHeader.SizeOfImage = static_cast<DWORD>(kSyntheticImageSize);

        uint8_t* const rvaTarget = imgBase + kSyntheticLeafRva;
        std::memcpy(rvaTarget, kSyntheticClzeroLeaf.data(), kSyntheticClzeroLeaf.size());
        DWORD oldProt = 0;
        CHECK(VirtualProtect(targetPage, 4096u, PAGE_EXECUTE_READ, &oldProt) == TRUE,
              "VirtualProtect RX on synthetic PE target page failed");

        LeafReplacementSpec spec{};
        spec.rva = kSyntheticLeafRva;
        spec.funcSize = kSyntheticClzeroLeaf.size();
        spec.expectedSha256 = expectedDigest.data();
        spec.avxPatch = kSyntheticAvxPatch.data();
        spec.avxPatchSize = kSyntheticAvxPatch.size();
        spec.sse2Patch = kSyntheticSse2Patch.data();
        spec.sse2PatchSize = kSyntheticSse2Patch.size();

        size_t modPatchSize = 0;
        CHECK(TryInstallLeafPatchInModule(reinterpret_cast<HMODULE>(imgBase), spec, cpu.bestIsa, &modPatchSize),
              "TryInstallLeafPatchInModule failed on synthetic PE64 image");
        CHECK(modPatchSize == ((cpu.bestIsa == IsaKind::Sse2) ? kSyntheticSse2Patch.size() : kSyntheticAvxPatch.size()),
              "TryInstallLeafPatchInModule returned unexpected patch size");
        CHECK(!ContainsClzeroOpcode(rvaTarget, kSyntheticClzeroLeaf.size()),
              "Synthetic PE64 patched target still contains 0F 01 FC");

        FillSentinelPattern(dataBuf, kDataSize);
        const DWORD exMod = InvokeOneArgCatchSeh(std::bit_cast<GameClzeroFn>(rvaTarget), dataBuf + 0x100u);
        CHECK(exMod == 0u, "Synthetic PE64 patched target raised exception");
        if (!verifyClearedLine(dataBuf, kDataSize, 0x100u)) {
            ok = false;
        }
        VirtualFree(imgBase, 0, MEM_RELEASE);
    }

    VirtualFree(codePage, 0, MEM_RELEASE);
    VirtualFree(dataBuf, 0, MEM_RELEASE);
    if (!ok) {
        return false;
    }

    std::puts("PASS: Plan 1 CLZERO hot-patch (AVX2/SSE2, 64B & 32B alignment, 0 remaining 0F 01 FC, mismatch refusal)");
    return true;
}

bool TestClzeroPlan2LiveVeh(
    const std::wstring& dllPath,
    const std::vector<uint8_t>& refAligned64,
    const std::vector<uint8_t>& refAligned32) {
    using namespace pc_compat::clzero;

    const CpuFeatures cpu = DetectCpuFeatures();

    // Allocate dedicated executable page containing exact 4-byte {0x0F, 0x01, 0xFC, 0xC3} stub,
    // plus separate trampoline, ud2 stub, and unpatched 433-byte game function copy.
    auto* clzeroStubPage = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    auto* helperCodePage = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    auto* dataBuf = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 0xE200u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    auto* roPage = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    auto* guardPage = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(clzeroStubPage && helperCodePage && dataBuf && roPage && guardPage,
          "VirtualAlloc for Plan 2 VEH test failed");

    // Exact {0x0F, 0x01, 0xFC, 0xC3} (clzero; ret) on its own executable page.
    constexpr uint8_t kClzeroRet[4] = {0x0Fu, 0x01u, 0xFCu, 0xC3u};
    std::memcpy(clzeroStubPage, kClzeroRet, sizeof(kClzeroRet));
    // Also place 40 distinct copies of {0x0F, 0x01, 0xFC, 0xC3} to exercise the 32-RVA dedup table.
    for (size_t i = 1; i <= 40u; ++i) {
        std::memcpy(clzeroStubPage + i * 16u, kClzeroRet, sizeof(kClzeroRet));
    }

    // Helper 0 (offset 0x00): mov rax, rcx; jmp rdx -> invokes stub at rdx with rax = rcx.
    constexpr uint8_t kCallWithRax[5] = {0x48u, 0x89u, 0xC8u, 0xFFu, 0xE2u};
    std::memcpy(helperCodePage + 0x00u, kCallWithRax, sizeof(kCallWithRax));

    // Helper 1 (offset 0x20): ud2; ret (non-CLZERO illegal instruction).
    constexpr uint8_t kUd2Ret[3] = {0x0Fu, 0x0Bu, 0xC3u};
    std::memcpy(helperCodePage + 0x20u, kUd2Ret, sizeof(kUd2Ret));

    // Helper 2 (offset 0x100): Unpatched synthetic CLZERO leaf function.
    std::memcpy(helperCodePage + 0x100u, kSyntheticClzeroLeaf.data(), kSyntheticClzeroLeaf.size());

    DWORD oldProt = 0;
    CHECK(VirtualProtect(clzeroStubPage, 4096u, PAGE_EXECUTE_READ, &oldProt) == TRUE, "Protect clzeroStubPage RX failed");
    CHECK(VirtualProtect(helperCodePage, 4096u, PAGE_EXECUTE_READ, &oldProt) == TRUE, "Protect helperCodePage RX failed");
    std::memset(roPage, 0x5Au, 4096u);
    CHECK(VirtualProtect(roPage, 4096u, PAGE_READONLY, &oldProt) == TRUE, "Protect roPage RO failed");
    std::memset(guardPage, 0x5Bu, 4096u);
    CHECK(VirtualProtect(guardPage, 4096u, PAGE_READWRITE | PAGE_GUARD, &oldProt) == TRUE, "Protect guardPage GUARD failed");
    FlushInstructionCache(GetCurrentProcess(), clzeroStubPage, 4096u);
    FlushInstructionCache(GetCurrentProcess(), helperCodePage, 4096u);

    auto invokeClzero = std::bit_cast<RawClzeroCallerFn>(helperCodePage + 0x00u);
    auto invokeUd2 = std::bit_cast<RawVoidFn>(helperCodePage + 0x20u);
    auto unpatchedGameFn = std::bit_cast<GameClzeroFn>(helperCodePage + 0x100u);

    bool ok = true;
    auto clearEnv = [] {
        SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_MODE", nullptr);
        SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_FORCE_ENABLE", nullptr);
    };

    // Baseline: before xmem.dll is loaded, on CPUs without native CLZERO, 0F 01 FC must fault with #UD.
    if (!cpu.hasClzero) {
        std::memset(dataBuf, 0xA5, 256u);
        const DWORD ex = InvokeTwoArgCatchSeh(invokeClzero, dataBuf + 64u, clzeroStubPage);
        CHECK(ex == EXCEPTION_ILLEGAL_INSTRUCTION,
              "Baseline CLZERO without xmem.dll did not raise EXCEPTION_ILLEGAL_INSTRUCTION");
    }

    // Test PC_COMPAT_CLZERO_MODE=off: VEH must NOT be armed.
    if (!cpu.hasClzero) {
        SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_MODE", L"off");
        SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_FORCE_ENABLE", L"1");
        HMODULE mod = LoadLibraryW(dllPath.c_str());
        CHECK(mod != nullptr, "LoadLibraryW(xmem.dll) with mode=off failed");
        const DWORD ex = InvokeTwoArgCatchSeh(invokeClzero, dataBuf + 64u, clzeroStubPage);
        FreeLibrary(mod);
        clearEnv();
        CHECK(GetModuleHandleW(L"xmem.dll") == nullptr, "xmem.dll stayed loaded after FreeLibrary (mode=off)");
        CHECK(ex == EXCEPTION_ILLEGAL_INSTRUCTION, "mode=off unexpectedly swallowed CLZERO");
    }

    // Test PC_COMPAT_CLZERO_MODE=patch: Plan 1 only, VEH must NOT be armed.
    if (!cpu.hasClzero) {
        SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_MODE", L"patch");
        SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_FORCE_ENABLE", L"1");
        HMODULE mod = LoadLibraryW(dllPath.c_str());
        CHECK(mod != nullptr, "LoadLibraryW(xmem.dll) with mode=patch failed");
        const DWORD ex = InvokeTwoArgCatchSeh(invokeClzero, dataBuf + 64u, clzeroStubPage);
        FreeLibrary(mod);
        clearEnv();
        CHECK(GetModuleHandleW(L"xmem.dll") == nullptr, "xmem.dll stayed loaded after FreeLibrary (mode=patch)");
        CHECK(ex == EXCEPTION_ILLEGAL_INSTRUCTION, "mode=patch unexpectedly armed VEH");
    }

    // Test live Plan 2 VEH under mode=auto (default) and mode=veh + force enable.
    const std::array<const wchar_t*, 2> modes = {L"veh", L"auto"};
    for (const wchar_t* modeStr : modes) {
        SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_MODE", modeStr);
        SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_FORCE_ENABLE", L"1");
        HMODULE mod = LoadLibraryW(dllPath.c_str());
        CHECK(mod != nullptr, "LoadLibraryW(xmem.dll) for live VEH test failed");

        // 1. Aligned 64-byte line via exact {0x0F, 0x01, 0xFC, 0xC3} page.
        FillSentinelPattern(dataBuf, 256u);
        const DWORD exAligned = InvokeTwoArgCatchSeh(invokeClzero, dataBuf + 64u, clzeroStubPage);
        CHECK(exAligned == 0u, "VEH failed to handle 64B-aligned CLZERO");
        for (size_t i = 0; i < 64u; ++i) {
            CHECK(dataBuf[i] == MakeSentinelByte(i), "VEH modified bytes before target cache line");
        }
        for (size_t i = 64u; i < 128u; ++i) {
            CHECK(dataBuf[i] == 0u, "VEH did not zero full 64B target cache line");
        }
        for (size_t i = 128u; i < 256u; ++i) {
            CHECK(dataBuf[i] == MakeSentinelByte(i), "VEH modified bytes after target cache line");
        }

        // 2. Unaligned RAX inside the cache line (buf + 64 + 0x17) must still mask to 64B boundary.
        FillSentinelPattern(dataBuf, 256u);
        const DWORD exUnaligned = InvokeTwoArgCatchSeh(invokeClzero, dataBuf + 64u + 0x17u, clzeroStubPage);
        CHECK(exUnaligned == 0u, "VEH failed to handle unaligned-RAX CLZERO");
        for (size_t i = 0; i < 64u; ++i) {
            CHECK(dataBuf[i] == MakeSentinelByte(i), "VEH (unaligned) modified bytes before target line");
        }
        for (size_t i = 64u; i < 128u; ++i) {
            CHECK(dataBuf[i] == 0u, "VEH (unaligned) did not zero masked 64B line");
        }
        for (size_t i = 128u; i < 256u; ++i) {
            CHECK(dataBuf[i] == MakeSentinelByte(i), "VEH (unaligned) modified bytes after target line");
        }

        // 3. Non-CLZERO illegal instruction (0F 0B ud2) MUST NOT be swallowed.
        const DWORD exUd2 = InvokeVoidCatchSeh(invokeUd2);
        CHECK(exUd2 == EXCEPTION_ILLEGAL_INSTRUCTION,
              "VEH swallowed non-CLZERO illegal instruction (ud2)");

        // 4. Non-writable target memory (PAGE_READONLY & PAGE_GUARD) MUST NOT be masked by VEH.
        if (!cpu.hasClzero) {
            const DWORD exRo = InvokeTwoArgCatchSeh(invokeClzero, roPage, clzeroStubPage);
            CHECK(exRo == EXCEPTION_ILLEGAL_INSTRUCTION,
                  "VEH masked CLZERO targeting PAGE_READONLY memory");
            CHECK(roPage[0] == 0x5Au, "Read-only page was unexpectedly modified");

            const DWORD exGuard = InvokeTwoArgCatchSeh(invokeClzero, guardPage, clzeroStubPage);
            CHECK(exGuard == EXCEPTION_ILLEGAL_INSTRUCTION,
                  "VEH masked or triggered CLZERO targeting PAGE_GUARD memory");
            MEMORY_BASIC_INFORMATION gmbi{};
            CHECK(VirtualQuery(guardPage, &gmbi, sizeof(gmbi)) == sizeof(gmbi) &&
                      (gmbi.Protect & PAGE_GUARD) != 0u,
                  "PAGE_GUARD bit was stripped during VEH check");
        }

        // 5. Exercise > 32 distinct CLZERO RIP addresses (dedup table overflow safety).
        for (size_t i = 1; i <= 40u; ++i) {
            std::memset(dataBuf + 64u, 0xCC, 64u);
            const DWORD exMulti = InvokeTwoArgCatchSeh(invokeClzero, dataBuf + 64u, clzeroStubPage + i * 16u);
            CHECK(exMulti == 0u, "VEH failed during >32 distinct RVA stress test");
            CHECK(dataBuf[64u] == 0u && dataBuf[127u] == 0u, "VEH did not zero line during multi-RVA test");
        }

        // 6. Bit-for-bit semantic equivalence: run UNPATCHED synthetic leaf via VEH
        //    and confirm exact match against Plan 1 hot-patch output (both 64B and 32B aligned rcx).
        if (!refAligned64.empty() && !refAligned32.empty()) {
            FillSentinelPattern(dataBuf, refAligned64.size());
            const DWORD exOrig64 = InvokeOneArgCatchSeh(unpatchedGameFn, dataBuf + 0x100u);
            CHECK(exOrig64 == 0u, "Unpatched synthetic CLZERO leaf failed under VEH (64B aligned)");
            CHECK(std::memcmp(dataBuf, refAligned64.data(), refAligned64.size()) == 0,
                  "Unpatched+VEH output differed from Plan 1 hot-patch (64B aligned)");

            FillSentinelPattern(dataBuf, refAligned32.size());
            const DWORD exOrig32 = InvokeOneArgCatchSeh(unpatchedGameFn, dataBuf + 0x120u);
            CHECK(exOrig32 == 0u, "Unpatched synthetic CLZERO leaf failed under VEH (32B aligned)");
            CHECK(std::memcmp(dataBuf, refAligned32.data(), refAligned32.size()) == 0,
                  "Unpatched+VEH output differed from Plan 1 hot-patch (32B aligned)");
        }

        FreeLibrary(mod);
        clearEnv();
        CHECK(GetModuleHandleW(L"xmem.dll") == nullptr, "xmem.dll stayed loaded after FreeLibrary");

        // 7. After DLL_PROCESS_DETACH, VEH handler MUST be removed cleanly.
        if (!cpu.hasClzero) {
            const DWORD exAfterUnload = InvokeTwoArgCatchSeh(invokeClzero, dataBuf + 64u, clzeroStubPage);
            CHECK(exAfterUnload == EXCEPTION_ILLEGAL_INSTRUCTION,
                  "VEH remained active after xmem.dll FreeLibrary / DLL_PROCESS_DETACH");
        }
    }

    VirtualFree(guardPage, 0, MEM_RELEASE);
    VirtualFree(roPage, 0, MEM_RELEASE);
    VirtualFree(dataBuf, 0, MEM_RELEASE);
    VirtualFree(helperCodePage, 0, MEM_RELEASE);
    VirtualFree(clzeroStubPage, 0, MEM_RELEASE);

    if (!ok) {
        return false;
    }

    std::puts("PASS: Plan 2 live in-process CLZERO VEH (no debugger, aligned/unaligned, ud2 passthrough, RO/GUARD safety, env modes, detach cleanup, exact unpatched==hotpatch equivalence)");
    return true;
}

bool TestMwaitxPlan1AndPlan2Veh(const std::wstring& dllPath) {
    using namespace pc_compat::clzero;
    bool ok = true;
    // Synthetic 64-byte function containing two MONITORX/MWAITX pairs.
    std::vector<uint8_t> synthBytes(64u, 0x90u);
    synthBytes[0x08u] = 0x0Fu; synthBytes[0x09u] = 0x01u; synthBytes[0x0Au] = 0xFAu;
    synthBytes[0x14u] = 0x0Fu; synthBytes[0x15u] = 0x01u; synthBytes[0x16u] = 0xFBu;
    synthBytes[0x24u] = 0x0Fu; synthBytes[0x25u] = 0x01u; synthBytes[0x26u] = 0xFAu;
    synthBytes[0x30u] = 0x0Fu; synthBytes[0x31u] = 0x01u; synthBytes[0x32u] = 0xFBu;
    synthBytes[0x3Fu] = 0xC3u;
    const auto synthDigest = Sha256(synthBytes.data(), synthBytes.size());
    const std::array<BytePatchSite, 4> kSynthSites = {{
        {0x08u, 3u, {0x0Fu, 0x01u, 0xFAu}, {0x0Fu, 0x1Fu, 0x00u}},
        {0x14u, 3u, {0x0Fu, 0x01u, 0xFBu}, {0xF3u, 0x90u, 0x90u}},
        {0x24u, 3u, {0x0Fu, 0x01u, 0xFAu}, {0x0Fu, 0x1Fu, 0x00u}},
        {0x30u, 3u, {0x0Fu, 0x01u, 0xFBu}, {0xF3u, 0x90u, 0x90u}},
    }};

    std::vector<uint8_t> mutated = synthBytes;
    mutated[0x20u] ^= 0x01u;

    // Plan 1 in-memory hot-patch verification on an RX page copy.
    auto* codePage = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(codePage != nullptr, "VirtualAlloc failed for MWAITX Plan 1 test");
    if (!ok) return false;

    std::memcpy(codePage, mutated.data(), mutated.size());
    DWORD oldProt = 0;
    CHECK(VirtualProtect(codePage, 4096u, PAGE_EXECUTE_READ, &oldProt) != FALSE, "VirtualProtect RX failed");
    size_t sites = 99u;
    CHECK(!PatchByteSitesInPlace(
              codePage, synthBytes.size(), synthDigest.data(),
              kSynthSites.data(), kSynthSites.size(), 0x20000ULL, &sites) && sites == 0u,
          "PatchByteSitesInPlace must refuse mutated bytes");

    CHECK(VirtualProtect(codePage, 4096u, PAGE_READWRITE, &oldProt) != FALSE, "VirtualProtect RW failed");
    std::memcpy(codePage, synthBytes.data(), synthBytes.size());
    CHECK(VirtualProtect(codePage, 4096u, PAGE_EXECUTE_READ, &oldProt) != FALSE, "VirtualProtect RX failed");
    CHECK(PatchByteSitesInPlace(
              codePage, synthBytes.size(), synthDigest.data(),
              kSynthSites.data(), kSynthSites.size(), 0x20000ULL, &sites) && sites == kSynthSites.size(),
          "PatchByteSitesInPlace failed on synthetic MWAITX function");

    MEMORY_BASIC_INFORMATION mbi{};
    CHECK(VirtualQuery(codePage, &mbi, sizeof(mbi)) != 0 && mbi.Protect == PAGE_EXECUTE_READ,
          "PatchByteSitesInPlace did not restore PAGE_EXECUTE_READ");

    constexpr std::array<size_t, 4> kSites = {0x08u, 0x14u, 0x24u, 0x30u};
    constexpr std::array<uint8_t, 3> kNop3 = {0x0Fu, 0x1Fu, 0x00u};
    constexpr std::array<uint8_t, 3> kPauseNop = {0xF3u, 0x90u, 0x90u};
    CHECK(std::memcmp(codePage + 0x08u, kNop3.data(), 3) == 0, "Site +0x08 not patched to 3-byte NOP");
    CHECK(std::memcmp(codePage + 0x14u, kPauseNop.data(), 3) == 0, "Site +0x14 not patched to PAUSE;NOP");
    CHECK(std::memcmp(codePage + 0x24u, kNop3.data(), 3) == 0, "Site +0x24 not patched to 3-byte NOP");
    CHECK(std::memcmp(codePage + 0x30u, kPauseNop.data(), 3) == 0, "Site +0x30 not patched to PAUSE;NOP");

    // Every byte outside the 4 patched 3-byte sites must remain untouched.
    for (size_t i = 0; i < synthBytes.size(); ++i) {
        bool inSite = false;
        for (size_t s : kSites) {
            if (i >= s && i < s + 3u) { inSite = true; break; }
        }
        if (!inSite && codePage[i] != synthBytes[i]) {
            CHECK(false, "PatchByteSitesInPlace modified byte outside target sites");
            break;
        }
    }
    // Zero remaining 0F 01 FA or 0F 01 FB in patched function.
    for (size_t i = 0; i + 3u <= synthBytes.size(); ++i) {
        const bool stale = codePage[i] == 0x0Fu && codePage[i + 1u] == 0x01u &&
                           (codePage[i + 2u] == 0xFAu || codePage[i + 2u] == 0xFBu);
        CHECK(!stale, "Patched MWAITX function still contains 0F 01 FA/FB");
        if (stale) break;
    }
    VirtualFree(codePage, 0, MEM_RELEASE);
    if (!ok) return false;

    // Plan 2 live in-process VEH test for MONITORX + MWAITX (no debugger).
    auto* stubPage = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(stubPage != nullptr, "VirtualAlloc failed for MWAITX VEH stub");
    if (!ok) return false;
    // 0F 01 FA (monitorx); 0F 01 FB (mwaitx); C3 (ret)
    constexpr std::array<uint8_t, 7> kStub = {0x0Fu, 0x01u, 0xFAu, 0x0Fu, 0x01u, 0xFBu, 0xC3u};
    std::memcpy(stubPage, kStub.data(), kStub.size());
    // Helper caller at +0x40: mov rax, rcx; xor ecx, ecx; xor edx, edx; jmp rdx_target (call r8) -> simpler: call rdx; ret
    // Actually invoke stub directly as void (*)(void*, const void*) -> doesn't touch rcx/rdx.
    CHECK(VirtualProtect(stubPage, 4096u, PAGE_EXECUTE_READ, &oldProt) != FALSE, "VirtualProtect RX failed for VEH stub");

    const auto invokeStub = reinterpret_cast<RawClzeroCallerFn>(stubPage);
    SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_MODE", L"veh");
    SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_FORCE_ENABLE", L"1");
    const HMODULE mod = LoadLibraryW(dllPath.c_str());
    CHECK(mod != nullptr, "LoadLibraryW failed for MWAITX VEH test");
    if (mod) {
        const DWORD ex = InvokeTwoArgCatchSeh(invokeStub, nullptr, nullptr);
        CHECK(ex == 0u, "In-process VEH did not handle MONITORX + MWAITX cleanly");
        FreeLibrary(mod);
    }
    SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_MODE", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_FORCE_ENABLE", nullptr);
    VirtualFree(stubPage, 0, MEM_RELEASE);
    if (!ok) return false;

    std::puts("PASS: Plan 1 + Plan 2 MONITORX/MWAITX hot-patch (948B SHA-256, 4 sites) & live in-process VEH");
    return true;
}

bool TestCpuIsaTlsCacheAndDynamicMwaitxPatch() {
    using namespace pc_compat::clzero;
    bool ok = true;
    const CpuFeatures cpu = DetectCpuFeatures();

    auto* stubPage = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    auto* helperPage = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    auto* dataBuf = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(stubPage && helperPage && dataBuf, "VirtualAlloc failed for TLS cache + dynamic MWAITX patch test");
    if (!ok) {
        if (stubPage) VirtualFree(stubPage, 0, MEM_RELEASE);
        if (helperPage) VirtualFree(helperPage, 0, MEM_RELEASE);
        if (dataBuf) VirtualFree(dataBuf, 0, MEM_RELEASE);
        return false;
    }

    // +0x00: clzero; ret
    constexpr uint8_t kClzeroRet[] = {0x0Fu, 0x01u, 0xFCu, 0xC3u};
    std::memcpy(stubPage + 0x00u, kClzeroRet, sizeof(kClzeroRet));
    // +0x20: 67 0F 01 FC C3 (addr32 clzero; ret)
    constexpr uint8_t kClzeroAddr32Ret[] = {0x67u, 0x0Fu, 0x01u, 0xFCu, 0xC3u};
    std::memcpy(stubPage + 0x20u, kClzeroAddr32Ret, sizeof(kClzeroAddr32Ret));
    // +0x40: monitorx; mwaitx; ret (aligned inside a single 16-byte CAS window)
    constexpr uint8_t kWaitRet[] = {0x0Fu, 0x01u, 0xFAu, 0x0Fu, 0x01u, 0xFBu, 0xC3u};
    std::memcpy(stubPage + 0x40u, kWaitRet, sizeof(kWaitRet));

    // helperPage +0x00: mov rax, rcx; jmp rdx
    constexpr uint8_t kCallWithRax[] = {0x48u, 0x89u, 0xC8u, 0xFFu, 0xE2u};
    std::memcpy(helperPage, kCallWithRax, sizeof(kCallWithRax));

    DWORD oldProt = 0;
    CHECK(VirtualProtect(stubPage, 4096u, PAGE_EXECUTE_READ, &oldProt) != FALSE, "Protect stubPage RX failed");
    CHECK(VirtualProtect(helperPage, 4096u, PAGE_EXECUTE_READ, &oldProt) != FALSE, "Protect helperPage RX failed");
    FlushInstructionCache(GetCurrentProcess(), stubPage, 4096u);
    FlushInstructionCache(GetCurrentProcess(), helperPage, 4096u);

    auto invokeWithRax = std::bit_cast<RawClzeroCallerFn>(helperPage);
    auto invokeWait = std::bit_cast<RawClzeroCallerFn>(stubPage + 0x40u);

    SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_MODE", L"auto");
    SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_FORCE_ENABLE", L"1");
    Initialize();

    if (!cpu.hasClzero) {
        // 1. Thread-local writable-region cache: 100 CLZERO faults in same 4 KiB page => 1 VirtualQuery.
        std::memset(dataBuf, 0x5Au, 4096u);
        const uint64_t vqBefore = GetRuntimeStatus().virtualQueryCount;
        for (size_t i = 0; i < 100u; ++i) {
            const size_t off = (i * 64u) % 4096u;
            const DWORD ex = InvokeTwoArgCatchSeh(invokeWithRax, dataBuf + off, stubPage + 0x00u);
            CHECK(ex == 0u, "CLZERO VEH failed during TLS cache test");
        }
        const uint64_t vqAfter100 = GetRuntimeStatus().virtualQueryCount;
        CHECK(vqAfter100 == vqBefore + 1ULL,
              "TLS writable-region cache did not coalesce 100 CLZERO faults into 1 VirtualQuery");
        CHECK(dataBuf[0] == 0u && dataBuf[4095] == 0u, "CLZERO TLS cache test did not zero buffer");

        // 2. Refresh after 4096 cache hits: hit 4096 more times, ensure VirtualQuery fires again.
        for (size_t i = 0; i < 4096u; ++i) {
            const DWORD ex = InvokeTwoArgCatchSeh(invokeWithRax, dataBuf, stubPage + 0x00u);
            if (ex != 0u) {
                CHECK(false, "CLZERO VEH failed during 4096-hit refresh test");
                break;
            }
        }
        const uint64_t vqAfterRefresh = GetRuntimeStatus().virtualQueryCount;
        CHECK(vqAfterRefresh >= vqAfter100 + 1ULL,
              "TLS writable-region cache did not refresh after 4096 hits");

        // 3. Stale cache invalidation when cached page becomes PAGE_READONLY.
        std::memset(dataBuf, 0x77, 128u);
        CHECK(VirtualProtect(dataBuf, 4096u, PAGE_READONLY, &oldProt) != FALSE,
              "VirtualProtect PAGE_READONLY failed");
        const DWORD exRo = InvokeTwoArgCatchSeh(invokeWithRax, dataBuf, stubPage + 0x00u);
        CHECK(exRo == EXCEPTION_ILLEGAL_INSTRUCTION,
              "Stale TLS cache masked CLZERO on page flipped to PAGE_READONLY");
        CHECK(dataBuf[0] == 0x77u, "PAGE_READONLY page modified through stale TLS cache");
        CHECK(VirtualProtect(dataBuf, 4096u, PAGE_READWRITE, &oldProt) != FALSE,
              "VirtualProtect PAGE_READWRITE restore failed");

        // 4. 0x67 address-size override prefix (only if dataBuf fits in 32-bit VA space).
        auto* lowPage = static_cast<uint8_t*>(VirtualAlloc(
            reinterpret_cast<LPVOID>(0x10000000ULL), 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (lowPage && reinterpret_cast<uintptr_t>(lowPage) <= 0xFFFFFFFFULL) {
            std::memset(lowPage, 0x3Cu, 128u);
            auto* tagged = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(lowPage) | 0xDEADBEEF00000000ULL);
            const DWORD exAddr32 = InvokeTwoArgCatchSeh(invokeWithRax, tagged, stubPage + 0x20u);
            CHECK(exAddr32 == 0u, "0x67-prefixed CLZERO VEH failed");
            CHECK(lowPage[0] == 0u && lowPage[63] == 0u && lowPage[64] == 0x3Cu,
                  "0x67-prefixed CLZERO did not mask RAX to 32 bits");
        }
        if (lowPage) {
            VirtualFree(lowPage, 0, MEM_RELEASE);
        }
    }

    if (!cpu.hasMwaitx) {
        // 5. Dynamic MONITORX/MWAITX hot-patch on first fault in Mode::Auto.
        const RuntimeStatus beforeWait = GetRuntimeStatus();
        const DWORD ex1 = InvokeTwoArgCatchSeh(invokeWait, nullptr, nullptr);
        CHECK(ex1 == 0u, "First execution of unpatched MONITORX+MWAITX faulted in Auto mode");
        const RuntimeStatus afterFirst = GetRuntimeStatus();
        CHECK(afterFirst.mwaitxVehHitCount == beforeWait.mwaitxVehHitCount + 2ULL,
              "Expected 2 initial VEH hits for MONITORX + MWAITX");
        CHECK(afterFirst.mwaitxDynamicPatchCount == beforeWait.mwaitxDynamicPatchCount + 2ULL,
              "Expected dynamic hot-patch of both MONITORX and MWAITX on first fault");

        constexpr std::array<uint8_t, 7> kExpectedPatched = {
            0x0Fu, 0x1Fu, 0x00u, 0xF3u, 0x90u, 0x90u, 0xC3u};
        CHECK(std::memcmp(stubPage + 0x40u, kExpectedPatched.data(), kExpectedPatched.size()) == 0,
              "Dynamic MONITORX/MWAITX patch bytes mismatch");

        MEMORY_BASIC_INFORMATION mbi{};
        CHECK(VirtualQuery(stubPage + 0x40u, &mbi, sizeof(mbi)) == sizeof(mbi) &&
                  (mbi.Protect & 0xFFu) == PAGE_EXECUTE_READ,
              "Dynamic MWAITX patch did not restore PAGE_EXECUTE_READ");

        const DWORD ex2 = InvokeTwoArgCatchSeh(invokeWait, nullptr, nullptr);
        CHECK(ex2 == 0u, "Second execution of dynamically patched MONITORX+MWAITX faulted");
        const RuntimeStatus afterSecond = GetRuntimeStatus();
        CHECK(afterSecond.mwaitxVehHitCount == afterFirst.mwaitxVehHitCount,
              "Dynamically patched MONITORX/MWAITX unexpectedly hit VEH on second run");
    }

    Shutdown();
    SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_MODE", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_FORCE_ENABLE", nullptr);
    VirtualFree(stubPage, 0, MEM_RELEASE);
    VirtualFree(helperPage, 0, MEM_RELEASE);
    VirtualFree(dataBuf, 0, MEM_RELEASE);

    if (!ok) {
        return false;
    }
    std::puts("PASS: cpu_isa_compat TLS writable-region cache & dynamic MONITORX/MWAITX hot-patch");
    return true;
}

struct alignas(16) Sse4aXmmReg {
    uint64_t lo;
    uint64_t hi;
};

struct alignas(16) Sse4aTestState {
    Sse4aXmmReg xmm[16];
    Sse4aXmmReg saved[10];
};

size_t BuildSse4aHarnessStub(
    uint8_t* outBuf,
    const uint8_t* instr,
    size_t instrLen,
    bool setR8To3 = false,
    size_t* outInstrEndOffset = nullptr) {
    size_t p = 0;
    auto emit = [&](uint8_t b) { outBuf[p++] = b; };
    auto emit32 = [&](uint32_t v) {
        std::memcpy(outBuf + p, &v, 4u);
        p += 4u;
    };
    auto emitLoadStoreXmmRcx = [&](bool isStore, int regIdx, uint32_t disp) {
        emit(0xF3u);
        if (regIdx >= 8) {
            emit(0x44u);
        }
        emit(0x0Fu);
        emit(isStore ? 0x7Fu : 0x6Fu);
        emit(static_cast<uint8_t>(0x81u | ((regIdx & 7) << 3)));
        emit32(disp);
    };

    // Leaf function (never modifies RSP) so x64 SEH unwinds directly to InvokeTwoArgCatchSeh.
    for (int i = 6; i < 16; ++i) {
        emitLoadStoreXmmRcx(true, i, static_cast<uint32_t>(0x100 + (i - 6) * 16));
    }
    for (int i = 0; i < 16; ++i) {
        emitLoadStoreXmmRcx(false, i, static_cast<uint32_t>(i * 16));
    }
    if (setR8To3) {
        // mov r8, 3
        const uint8_t kMovR8_3[] = {0x49u, 0xC7u, 0xC0u, 0x03u, 0x00u, 0x00u, 0x00u};
        std::memcpy(outBuf + p, kMovR8_3, sizeof(kMovR8_3));
        p += sizeof(kMovR8_3);
    }

    std::memcpy(outBuf + p, instr, instrLen);
    p += instrLen;
    if (outInstrEndOffset) {
        *outInstrEndOffset = p;
    }

    for (int i = 0; i < 16; ++i) {
        emitLoadStoreXmmRcx(true, i, static_cast<uint32_t>(i * 16));
    }
    for (int i = 6; i < 16; ++i) {
        emitLoadStoreXmmRcx(false, i, static_cast<uint32_t>(0x100 + (i - 6) * 16));
    }

    emit(0xC3u);
    return p;
}

Sse4aTestState MakeInitialSse4aState() noexcept {
    Sse4aTestState s{};
    for (size_t i = 0; i < 16u; ++i) {
        s.xmm[i].lo = 0x1000000000000000ULL + (static_cast<uint64_t>(i) * 0x0111222233334444ULL);
        s.xmm[i].hi = 0xA000000000000000ULL + (static_cast<uint64_t>(i) * 0x0555666677778888ULL);
    }
    return s;
}

bool TestSse4aLiveVeh(const std::wstring& dllPath) {
    using namespace pc_compat::clzero;
    bool ok = true;
    const CpuFeatures cpu = DetectCpuFeatures();

    // Allocate 2 contiguous pages: page 0 = executable stub, page 1 = RW target for RIP-relative test.
    auto* twoPages = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 8192u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    auto* memBuf = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    auto* roPage = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    auto* guardPage = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    // Allocate 64 KiB page block for 40 distinct stub RIPs to verify RVA dedup table overflow safety.
    auto* multiStubPages = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 65536u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(twoPages && memBuf && roPage && guardPage && multiStubPages,
          "VirtualAlloc failed for SSE4a VEH test");
    if (!ok) {
        return false;
    }

    DWORD oldProt = 0;
    std::memset(roPage, 0x5Au, 4096u);
    CHECK(VirtualProtect(roPage, 4096u, PAGE_READONLY, &oldProt) != FALSE, "Protect roPage RO failed");
    std::memset(guardPage, 0x5Bu, 4096u);
    CHECK(VirtualProtect(guardPage, 4096u, PAGE_READWRITE | PAGE_GUARD, &oldProt) != FALSE, "Protect guardPage GUARD failed");

    uint8_t* stubPage = twoPages;
    uint8_t* ripTargetPage = twoPages + 4096u;
    auto invokeStub = std::bit_cast<RawClzeroCallerFn>(stubPage);

    auto runStub = [&](const uint8_t* instr, size_t instrLen, Sse4aTestState& state, void* memArg, bool setR8 = false) -> DWORD {
        DWORD prot = 0;
        if (!VirtualProtect(stubPage, 4096u, PAGE_READWRITE, &prot)) {
            return 0xFFFFFFFFu;
        }
        std::memset(stubPage, 0xCC, 4096u);
        BuildSse4aHarnessStub(stubPage, instr, instrLen, setR8);
        if (!VirtualProtect(stubPage, 4096u, PAGE_EXECUTE_READ, &prot)) {
            return 0xFFFFFFFFu;
        }
        FlushInstructionCache(GetCurrentProcess(), stubPage, 4096u);
        return InvokeTwoArgCatchSeh(invokeStub, &state, memArg);
    };

    // Arm xmem.dll in default auto mode WITHOUT PC_COMPAT_CLZERO_FORCE_ENABLE
    // to verify VEH still arms when !hasSse4a (even if CLZERO/MWAITX are hotpatched).
    SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_MODE", L"auto");
    SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_FORCE_ENABLE", nullptr);
    const HMODULE mod = LoadLibraryW(dllPath.c_str());
    CHECK(mod != nullptr, "LoadLibraryW(xmem.dll) failed for SSE4a VEH test");
    if (!mod) {
        VirtualFree(multiStubPages, 0, MEM_RELEASE);
        VirtualFree(guardPage, 0, MEM_RELEASE);
        VirtualFree(roPage, 0, MEM_RELEASE);
        VirtualFree(memBuf, 0, MEM_RELEASE);
        VirtualFree(twoPages, 0, MEM_RELEASE);
        return false;
    }

    // 1. Exact crash bytes from live run: F2 44 0F 78 CF 08 00 -> INSERTQ xmm9, xmm7, 8, 0
    {
        constexpr uint8_t kCrashBytes[] = {0xF2u, 0x44u, 0x0Fu, 0x78u, 0xCFu, 0x08u, 0x00u};
        Sse4aTestState st = MakeInitialSse4aState();
        st.xmm[9].lo = 0x1122334455667788ULL;
        st.xmm[9].hi = 0xAABBCCDDEEFF0011ULL;
        st.xmm[7].lo = 0xDEADBEEFCAFEBABEULL;
        st.xmm[7].hi = 0x0102030405060708ULL;
        const Sse4aTestState expected = [&]() {
            Sse4aTestState e = st;
            e.xmm[9].lo = 0x11223344556677BEULL;
            return e;
        }();
        const DWORD ex = runStub(kCrashBytes, sizeof(kCrashBytes), st, nullptr);
        CHECK(ex == 0u, "Exact crash bytes F2 44 0F 78 CF 08 00 faulted");
        CHECK(std::memcmp(st.xmm, expected.xmm, sizeof(st.xmm)) == 0,
              "INSERTQ xmm9, xmm7, 8, 0 produced wrong register state");
    }

    // 2. INSERTQ immediate form with non-zero index (len=12, idx=20): F2 0F 78 C1 0C 14 (xmm0, xmm1)
    {
        constexpr uint8_t kInstr[] = {0xF2u, 0x0Fu, 0x78u, 0xC1u, 0x0Cu, 0x14u};
        Sse4aTestState st = MakeInitialSse4aState();
        st.xmm[0].lo = 0xFEDCBA9876543210ULL;
        st.xmm[0].hi = 0x0F1E2D3C4B5A6978ULL;
        st.xmm[1].lo = 0x0000000000000ABCu;
        Sse4aTestState expected = st;
        expected.xmm[0].lo = (st.xmm[0].lo & ~(0xFFFULL << 20u)) | (0xABCULL << 20u);
        const DWORD ex = runStub(kInstr, sizeof(kInstr), st, nullptr);
        CHECK(ex == 0u, "INSERTQ imm (len=12, idx=20) faulted");
        CHECK(std::memcmp(st.xmm, expected.xmm, sizeof(st.xmm)) == 0,
              "INSERTQ imm (len=12, idx=20) produced wrong register state");
    }

    // 3. INSERTQ immediate form with len=0 (full 64-bit replace): F2 41 0F 78 C0 00 00 (xmm0, xmm8)
    {
        constexpr uint8_t kInstr[] = {0xF2u, 0x41u, 0x0Fu, 0x78u, 0xC0u, 0x00u, 0x00u};
        Sse4aTestState st = MakeInitialSse4aState();
        st.xmm[0].lo = 0x1111222233334444ULL;
        st.xmm[0].hi = 0x9999888877776666ULL;
        st.xmm[8].lo = 0xCAFEBABEDEADBEEFULL;
        Sse4aTestState expected = st;
        expected.xmm[0].lo = st.xmm[8].lo;
        const DWORD ex = runStub(kInstr, sizeof(kInstr), st, nullptr);
        CHECK(ex == 0u, "INSERTQ imm (len=0) faulted");
        CHECK(std::memcmp(st.xmm, expected.xmm, sizeof(st.xmm)) == 0,
              "INSERTQ imm (len=0) produced wrong register state");
    }

    // 4. INSERTQ register form: F2 45 0F 79 D3 (xmm10, xmm11), normal + len=0 + dst==src
    {
        constexpr uint8_t kInstr[] = {0xF2u, 0x45u, 0x0Fu, 0x79u, 0xD3u};
        Sse4aTestState st = MakeInitialSse4aState();
        st.xmm[10].lo = 0x0123456789ABCDEFULL;
        st.xmm[10].hi = 0x5555AAAA5555AAAAULL;
        st.xmm[11].lo = 0x000000000000BEEFULL;
        st.xmm[11].hi = (24ULL << 8u) | 16ULL; // idx=24, len=16
        Sse4aTestState expected = st;
        expected.xmm[10].lo = (st.xmm[10].lo & ~(0xFFFFULL << 24u)) | (0xBEEFULL << 24u);
        const DWORD ex = runStub(kInstr, sizeof(kInstr), st, nullptr);
        CHECK(ex == 0u, "INSERTQ reg (xmm10, xmm11) faulted");
        CHECK(std::memcmp(st.xmm, expected.xmm, sizeof(st.xmm)) == 0,
              "INSERTQ reg (xmm10, xmm11) produced wrong register state");

        // len=0 (full 64-bit) with idx=0 in src.hi
        st = MakeInitialSse4aState();
        st.xmm[11].lo = 0x0BADF00D12345678ULL;
        st.xmm[11].hi = 0ULL; // len=0 -> 64, idx=0
        expected = st;
        expected.xmm[10].lo = st.xmm[11].lo;
        const DWORD exLen0 = runStub(kInstr, sizeof(kInstr), st, nullptr);
        CHECK(exLen0 == 0u, "INSERTQ reg (len=0) faulted");
        CHECK(std::memcmp(st.xmm, expected.xmm, sizeof(st.xmm)) == 0,
              "INSERTQ reg (len=0) produced wrong register state");
    }

    // 5. EXTRQ immediate form: 66 0F 78 C3 0C 10 (EXTRQ xmm3, 12, 16) + 66 41 0F 78 C2 00 00 (EXTRQ xmm10, 0, 0)
    {
        constexpr uint8_t kInstr1[] = {0x66u, 0x0Fu, 0x78u, 0xC3u, 0x0Cu, 0x10u};
        Sse4aTestState st = MakeInitialSse4aState();
        st.xmm[3].lo = 0xFFFF0ABC0000FFFFULL;
        st.xmm[3].hi = 0x123456789ABCDEF0ULL;
        Sse4aTestState expected = st;
        expected.xmm[3].lo = (st.xmm[3].lo >> 16u) & 0xFFFULL;
        const DWORD ex1 = runStub(kInstr1, sizeof(kInstr1), st, nullptr);
        CHECK(ex1 == 0u, "EXTRQ imm (xmm3, 12, 16) faulted");
        CHECK(std::memcmp(st.xmm, expected.xmm, sizeof(st.xmm)) == 0,
              "EXTRQ imm (xmm3, 12, 16) produced wrong register state");

        constexpr uint8_t kInstrLen0[] = {0x66u, 0x41u, 0x0Fu, 0x78u, 0xC2u, 0x00u, 0x00u};
        st = MakeInitialSse4aState();
        expected = st; // len=64, idx=0 keeps full 64-bit lo
        const DWORD ex2 = runStub(kInstrLen0, sizeof(kInstrLen0), st, nullptr);
        CHECK(ex2 == 0u, "EXTRQ imm (xmm10, 0, 0) faulted");
        CHECK(std::memcmp(st.xmm, expected.xmm, sizeof(st.xmm)) == 0,
              "EXTRQ imm (xmm10, 0, 0) produced wrong register state");

        // Non-zero reg field in 66 0F 78 /r must NOT be emulated when !hasSse4a
        if (!cpu.hasSse4a) {
            constexpr uint8_t kBadReg[] = {0x66u, 0x0Fu, 0x78u, 0xC8u, 0x08u, 0x00u};
            st = MakeInitialSse4aState();
            const DWORD exBad = runStub(kBadReg, sizeof(kBadReg), st, nullptr);
            CHECK(exBad == EXCEPTION_ILLEGAL_INSTRUCTION,
                  "EXTRQ imm unexpectedly accepted non-zero ModRM.reg");
        }
    }

    // 6. EXTRQ register form: 66 44 0F 79 CE (EXTRQ xmm9, xmm6), including len=0
    {
        constexpr uint8_t kInstr[] = {0x66u, 0x44u, 0x0Fu, 0x79u, 0xCEu};
        Sse4aTestState st = MakeInitialSse4aState();
        st.xmm[9].lo = 0x1122334455667788ULL;
        st.xmm[9].hi = 0xCAFE0000BEEF0000ULL;
        st.xmm[6].lo = (16ULL << 8u) | 20ULL; // idx=16, len=20
        Sse4aTestState expected = st;
        expected.xmm[9].lo = (st.xmm[9].lo >> 16u) & 0xFFFFFULL;
        const DWORD ex = runStub(kInstr, sizeof(kInstr), st, nullptr);
        CHECK(ex == 0u, "EXTRQ reg (xmm9, xmm6) faulted");
        CHECK(std::memcmp(st.xmm, expected.xmm, sizeof(st.xmm)) == 0,
              "EXTRQ reg (xmm9, xmm6) produced wrong register state");

        // len=0, idx=8 -> mask=UINT64_MAX, shifts right by 8
        st = MakeInitialSse4aState();
        st.xmm[9].lo = 0xAABBCCDDEEFF1122ULL;
        st.xmm[6].lo = (8ULL << 8u) | 0ULL;
        expected = st;
        expected.xmm[9].lo = st.xmm[9].lo >> 8u;
        const DWORD exLen0 = runStub(kInstr, sizeof(kInstr), st, nullptr);
        CHECK(exLen0 == 0u, "EXTRQ reg (len=0) faulted");
        CHECK(std::memcmp(st.xmm, expected.xmm, sizeof(st.xmm)) == 0,
              "EXTRQ reg (len=0) produced wrong register state");
    }

    // 7. MOVNTSS (F3 0F 2B) & MOVNTSD (F2 0F 2B): unaligned, disp8, SIB+REX.X, RIP-relative, 0x67, RO/GUARD
    {
        // 7a. MOVNTSS [rdx], xmm2 at unaligned offset +3: F3 0F 2B 12
        constexpr uint8_t kMovntss[] = {0xF3u, 0x0Fu, 0x2Bu, 0x12u};
        FillSentinelPattern(memBuf, 128u);
        Sse4aTestState st = MakeInitialSse4aState();
        st.xmm[2].lo = 0x112233443F800000ULL;
        const DWORD exSs = runStub(kMovntss, sizeof(kMovntss), st, memBuf + 3u);
        CHECK(exSs == 0u, "MOVNTSS [rdx], xmm2 faulted");
        uint32_t written32 = 0;
        std::memcpy(&written32, memBuf + 3u, 4u);
        CHECK(written32 == 0x3F800000u, "MOVNTSS wrote wrong 32-bit value");
        CHECK(memBuf[2u] == MakeSentinelByte(2u) && memBuf[7u] == MakeSentinelByte(7u),
              "MOVNTSS corrupted adjacent bytes");

        // 7b. MOVNTSD [rdx + 0x10], xmm11: F2 44 0F 2B 5A 10
        constexpr uint8_t kMovntsdDisp8[] = {0xF2u, 0x44u, 0x0Fu, 0x2Bu, 0x5Au, 0x10u};
        FillSentinelPattern(memBuf, 128u);
        st = MakeInitialSse4aState();
        st.xmm[11].lo = 0x400921FB54442D18ULL;
        const DWORD exSd = runStub(kMovntsdDisp8, sizeof(kMovntsdDisp8), st, memBuf + 5u);
        CHECK(exSd == 0u, "MOVNTSD [rdx+0x10], xmm11 faulted");
        uint64_t written64 = 0;
        std::memcpy(&written64, memBuf + 5u + 0x10u, 8u);
        CHECK(written64 == 0x400921FB54442D18ULL, "MOVNTSD wrote wrong 64-bit value");
        CHECK(memBuf[0x14u] == MakeSentinelByte(0x14u) && memBuf[0x1Du] == MakeSentinelByte(0x1Du),
              "MOVNTSD corrupted adjacent bytes");

        // 7c. MOVNTSD [rdx + r8*4 + 0x20], xmm1 (SIB + REX.X): F2 42 0F 2B 4C 82 20 (stub sets r8=3)
        constexpr uint8_t kMovntsdSib[] = {0xF2u, 0x42u, 0x0Fu, 0x2Bu, 0x4Cu, 0x82u, 0x20u};
        FillSentinelPattern(memBuf, 128u);
        st = MakeInitialSse4aState();
        st.xmm[1].lo = 0x0102030405060708ULL;
        const DWORD exSib = runStub(kMovntsdSib, sizeof(kMovntsdSib), st, memBuf, true);
        CHECK(exSib == 0u, "MOVNTSD [rdx+r8*4+0x20], xmm1 faulted");
        std::memcpy(&written64, memBuf + 3u * 4u + 0x20u, 8u);
        CHECK(written64 == 0x0102030405060708ULL, "MOVNTSD SIB wrote wrong 64-bit value");

        // 7d. MOVNTSS [rip + disp32], xmm0 targeting ripTargetPage (twoPages + 4096)
        DWORD prot = 0;
        CHECK(VirtualProtect(stubPage, 4096u, PAGE_READWRITE, &prot) != FALSE, "Protect stubPage RW failed");
        std::memset(stubPage, 0xCC, 4096u);
        FillSentinelPattern(ripTargetPage, 64u);
        uint8_t movntssRip[] = {0xF3u, 0x0Fu, 0x2Bu, 0x05u, 0x00u, 0x00u, 0x00u, 0x00u};
        size_t instrEndOff = 0;
        BuildSse4aHarnessStub(stubPage, movntssRip, sizeof(movntssRip), false, &instrEndOff);
        const int32_t relDisp = static_cast<int32_t>(4096u - instrEndOff);
        std::memcpy(stubPage + instrEndOff - 4u, &relDisp, 4u);
        CHECK(VirtualProtect(stubPage, 4096u, PAGE_EXECUTE_READ, &prot) != FALSE, "Protect stubPage RX failed");
        FlushInstructionCache(GetCurrentProcess(), stubPage, 4096u);
        st = MakeInitialSse4aState();
        st.xmm[0].lo = 0xABCD123455667788ULL;
        const DWORD exRip = InvokeTwoArgCatchSeh(invokeStub, &st, nullptr);
        CHECK(exRip == 0u, "MOVNTSS [rip+disp32], xmm0 faulted");
        std::memcpy(&written32, ripTargetPage, 4u);
        CHECK(written32 == 0x55667788u, "MOVNTSS RIP-relative wrote wrong value");

        // 7e. 0x67 address-size prefix (67 F3 0F 2B 02 -> [edx]) with garbage high 32 bits in rdx
        void* lowPage = nullptr;
        for (uintptr_t cand = 0x18000000ULL; cand < 0x70000000ULL; cand += 0x01000000ULL) {
            lowPage = VirtualAlloc(reinterpret_cast<void*>(cand), 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (lowPage) {
                break;
            }
        }
        if (lowPage) {
            constexpr uint8_t kMovntssAddr32[] = {0x67u, 0xF3u, 0x0Fu, 0x2Bu, 0x02u};
            std::memset(lowPage, 0xAA, 64u);
            st = MakeInitialSse4aState();
            st.xmm[0].lo = 0x9988776613572468ULL;
            auto* taggedPtr = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(lowPage) | 0xDEADBEEF00000000ULL);
            const DWORD ex32 = runStub(kMovntssAddr32, sizeof(kMovntssAddr32), st, taggedPtr);
            CHECK(ex32 == 0u, "MOVNTSS with 0x67 32-bit address prefix faulted");
            std::memcpy(&written32, lowPage, 4u);
            CHECK(written32 == 0x13572468u, "MOVNTSS 0x67 wrote wrong value");
            VirtualFree(lowPage, 0, MEM_RELEASE);
        }

        // 7f. PAGE_READONLY and PAGE_GUARD targets MUST NOT be masked or stripped.
        if (!cpu.hasSse4a) {
            st = MakeInitialSse4aState();
            const DWORD exRo = runStub(kMovntss, sizeof(kMovntss), st, roPage);
            CHECK(exRo == EXCEPTION_ILLEGAL_INSTRUCTION,
                  "VEH masked MOVNTSS targeting PAGE_READONLY memory");
            CHECK(roPage[0] == 0x5Au, "Read-only page modified by MOVNTSS");

            const DWORD exGuard = runStub(kMovntss, sizeof(kMovntss), st, guardPage);
            CHECK(exGuard == EXCEPTION_ILLEGAL_INSTRUCTION,
                  "VEH masked MOVNTSS targeting PAGE_GUARD memory");
            MEMORY_BASIC_INFORMATION gmbi{};
            CHECK(VirtualQuery(guardPage, &gmbi, sizeof(gmbi)) == sizeof(gmbi) &&
                      (gmbi.Protect & PAGE_GUARD) != 0u,
                  "PAGE_GUARD bit was stripped during MOVNTSS VEH check");
        }
    }

    // 8. Exercise > 32 distinct SSE4a RIP addresses (dedup table overflow safety)
    {
        constexpr uint8_t kCrashBytes[] = {0xF2u, 0x44u, 0x0Fu, 0x78u, 0xCFu, 0x08u, 0x00u};
        for (size_t i = 0; i < 40u; ++i) {
            BuildSse4aHarnessStub(multiStubPages + i * 1024u, kCrashBytes, sizeof(kCrashBytes));
        }
        DWORD prot = 0;
        CHECK(VirtualProtect(multiStubPages, 65536u, PAGE_EXECUTE_READ, &prot) != FALSE,
              "Protect multiStubPages RX failed");
        FlushInstructionCache(GetCurrentProcess(), multiStubPages, 65536u);
        for (size_t i = 0; i < 40u; ++i) {
            Sse4aTestState st = MakeInitialSse4aState();
            st.xmm[9].lo = 0x1122334455667700ULL;
            st.xmm[7].lo = static_cast<uint64_t>(i + 1u);
            const DWORD ex = InvokeTwoArgCatchSeh(
                std::bit_cast<RawClzeroCallerFn>(multiStubPages + i * 1024u), &st, nullptr);
            CHECK(ex == 0u, "SSE4a VEH failed during >32 distinct RVA stress test");
            CHECK(st.xmm[9].lo == (0x1122334455667700ULL | static_cast<uint64_t>(i + 1u)),
                  "SSE4a VEH produced wrong result during >32 RVA test");
        }
    }

    FreeLibrary(mod);
    SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_MODE", nullptr);
    SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_FORCE_ENABLE", nullptr);

    VirtualFree(multiStubPages, 0, MEM_RELEASE);
    VirtualFree(guardPage, 0, MEM_RELEASE);
    VirtualFree(roPage, 0, MEM_RELEASE);
    VirtualFree(memBuf, 0, MEM_RELEASE);
    VirtualFree(twoPages, 0, MEM_RELEASE);

    if (!ok) {
        return false;
    }

    std::printf("PASS: SSE4a live in-process VEH (hasSse4a=%d; INSERTQ/EXTRQ imm+reg, MOVNTSS/MOVNTSD EA+SIB+RIP+addr32, RO/GUARD safety, >32 RVAs)\n",
                cpu.hasSse4a ? 1 : 0);
    return true;
}

struct alignas(32) Sse4aHotPatchState {
    struct alignas(32) YmmReg {
        uint64_t lo;
        uint64_t hi;
        uint64_t u2;
        uint64_t u3;
    };
    YmmReg ymm[16];            // 0x000..0x1FF (512B)
    uint64_t gprIn[16];        // 0x200..0x27F (128B)
    uint64_t gprOut[16];       // 0x280..0x2FF (128B)
    uint64_t rflagsIn;         // 0x300
    uint64_t rflagsOut;        // 0x308
    uint64_t rspExpected;      // 0x310
    uint64_t rspOut;           // 0x318
    Sse4aXmmReg savedXmm[10];  // 0x320..0x3BF (160B)
    uint64_t savedGpr[8];      // 0x3C0..0x3FF (64B) rbx, rbp, rsi, rdi, r12, r13, r14, r15
};

Sse4aHotPatchState* g_sse4aHotPatchStatePtr = nullptr;

void BuildSse4aHotPatchHarness(
    uint8_t* entryBuf,
    uint8_t* epilogBuf,
    const void* siteAddr,
    bool useYmm) {
    // Entry: void (*)(Sse4aHotPatchState* state)
    {
        size_t p = 0;
        auto emit = [&](uint8_t b) { entryBuf[p++] = b; };
        auto emit32 = [&](uint32_t v) { std::memcpy(entryBuf + p, &v, 4u); p += 4u; };
        auto emit64 = [&](uint64_t v) { std::memcpy(entryBuf + p, &v, 8u); p += 8u; };

        // mov rax, &g_sse4aHotPatchStatePtr; mov [rax], rcx
        emit(0x48u); emit(0xB8u); emit64(reinterpret_cast<uint64_t>(&g_sse4aHotPatchStatePtr));
        emit(0x48u); emit(0x89u); emit(0x08u);

        // Save host callee-saved GPRs to [rcx + savedGpr[i]]
        constexpr uint8_t kCalleeRegs[8] = {3u, 5u, 6u, 7u, 12u, 13u, 14u, 15u};
        for (size_t i = 0; i < 8u; ++i) {
            const uint8_t r = kCalleeRegs[i];
            emit(r >= 8u ? 0x4Cu : 0x48u);
            emit(0x89u);
            emit(static_cast<uint8_t>(0x81u | ((r & 7u) << 3u)));
            emit32(static_cast<uint32_t>(offsetof(Sse4aHotPatchState, savedGpr) + i * 8u));
        }

        // Save host xmm6..15
        for (uint8_t i = 6u; i < 16u; ++i) {
            emit(0xF3u);
            if (i >= 8u) emit(0x44u);
            emit(0x0Fu); emit(0x7Fu);
            emit(static_cast<uint8_t>(0x81u | ((i & 7u) << 3u)));
            emit32(static_cast<uint32_t>(offsetof(Sse4aHotPatchState, savedXmm) + (i - 6u) * 16u));
        }

        // Load test xmm0..15 / ymm0..15
        for (uint8_t i = 0u; i < 16u; ++i) {
            if (useYmm) {
                emit(0xC5u);
                emit(i >= 8u ? 0x7Eu : 0xFEu);
                emit(0x6Fu);
            } else {
                emit(0xF3u);
                if (i >= 8u) emit(0x44u);
                emit(0x0Fu); emit(0x6Fu);
            }
            emit(static_cast<uint8_t>(0x81u | ((i & 7u) << 3u)));
            emit32(static_cast<uint32_t>(offsetof(Sse4aHotPatchState, ymm) + i * sizeof(Sse4aHotPatchState::YmmReg)));
        }

        // Record expected RSP ([rcx + rspExpected] = rsp)
        emit(0x48u); emit(0x89u); emit(0xA1u);
        emit32(static_cast<uint32_t>(offsetof(Sse4aHotPatchState, rspExpected)));

        // Load rflagsIn via push [rcx + rflagsIn]; popfq
        emit(0xFFu); emit(0xB1u);
        emit32(static_cast<uint32_t>(offsetof(Sse4aHotPatchState, rflagsIn)));
        emit(0x9Du);

        // Load test GPRs (rax, rdx, rbx, rbp, rsi, rdi, r8..r15), then rcx last
        constexpr uint8_t kLoadOrder[14] = {0u, 2u, 3u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u};
        for (uint8_t r : kLoadOrder) {
            emit(r >= 8u ? 0x4Cu : 0x48u);
            emit(0x8Bu);
            emit(static_cast<uint8_t>(0x81u | ((r & 7u) << 3u)));
            emit32(static_cast<uint32_t>(offsetof(Sse4aHotPatchState, gprIn) + r * 8u));
        }
        emit(0x48u); emit(0x8Bu); emit(0x89u);
        emit32(static_cast<uint32_t>(offsetof(Sse4aHotPatchState, gprIn) + 1u * 8u)); // rcx

        // jmp qword ptr [rip + 0]; dq siteAddr
        emit(0xFFu); emit(0x25u); emit32(0u);
        emit64(reinterpret_cast<uint64_t>(siteAddr));
    }

    // Epilog: entered via jmp from siteAddr + insnLen
    {
        size_t p = 0;
        auto emit = [&](uint8_t b) { epilogBuf[p++] = b; };
        auto emit32 = [&](uint32_t v) { std::memcpy(epilogBuf + p, &v, 4u); p += 4u; };
        auto emit64 = [&](uint64_t v) { std::memcpy(epilogBuf + p, &v, 8u); p += 8u; };

        emit(0x9Cu); // pushfq
        emit(0x50u); // push rax
        emit(0x48u); emit(0xB8u); emit64(reinterpret_cast<uint64_t>(&g_sse4aHotPatchStatePtr));
        emit(0x48u); emit(0x8Bu); emit(0x00u); // mov rax, [rax]

        // Save rcx, rdx, rbx, rbp, rsi, rdi, r8..r15 to [rax + gprOut[r]]
        constexpr uint8_t kSaveOrder[14] = {1u, 2u, 3u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u};
        for (uint8_t r : kSaveOrder) {
            emit(r >= 8u ? 0x4Cu : 0x48u);
            emit(0x89u);
            emit(static_cast<uint8_t>(0x80u | ((r & 7u) << 3u)));
            emit32(static_cast<uint32_t>(offsetof(Sse4aHotPatchState, gprOut) + r * 8u));
        }

        // Pop saved rax -> gprOut[0], pop saved rflags -> rflagsOut
        emit(0x59u); // pop rcx (rax)
        emit(0x48u); emit(0x89u); emit(0x88u);
        emit32(static_cast<uint32_t>(offsetof(Sse4aHotPatchState, gprOut) + 0u * 8u));
        emit(0x59u); // pop rcx (rflags)
        emit(0x48u); emit(0x89u); emit(0x88u);
        emit32(static_cast<uint32_t>(offsetof(Sse4aHotPatchState, rflagsOut)));

        // Record rspOut
        emit(0x48u); emit(0x89u); emit(0xA0u);
        emit32(static_cast<uint32_t>(offsetof(Sse4aHotPatchState, rspOut)));

        // Save test xmm0..15 / ymm0..15
        for (uint8_t i = 0u; i < 16u; ++i) {
            if (useYmm) {
                emit(0xC5u);
                emit(i >= 8u ? 0x7Eu : 0xFEu);
                emit(0x7Fu);
            } else {
                emit(0xF3u);
                if (i >= 8u) emit(0x44u);
                emit(0x0Fu); emit(0x7Fu);
            }
            emit(static_cast<uint8_t>(0x80u | ((i & 7u) << 3u)));
            emit32(static_cast<uint32_t>(offsetof(Sse4aHotPatchState, ymm) + i * sizeof(Sse4aHotPatchState::YmmReg)));
        }

        // Restore host xmm6..15
        for (uint8_t i = 6u; i < 16u; ++i) {
            emit(0xF3u);
            if (i >= 8u) emit(0x44u);
            emit(0x0Fu); emit(0x6Fu);
            emit(static_cast<uint8_t>(0x80u | ((i & 7u) << 3u)));
            emit32(static_cast<uint32_t>(offsetof(Sse4aHotPatchState, savedXmm) + (i - 6u) * 16u));
        }
        if (useYmm) {
            emit(0xC5u); emit(0xF8u); emit(0x77u); // vzeroupper
        }

        // Restore host callee-saved GPRs
        constexpr uint8_t kCalleeRegs[8] = {3u, 5u, 6u, 7u, 12u, 13u, 14u, 15u};
        for (size_t i = 0; i < 8u; ++i) {
            const uint8_t r = kCalleeRegs[i];
            emit(r >= 8u ? 0x4Cu : 0x48u);
            emit(0x8Bu);
            emit(static_cast<uint8_t>(0x80u | ((r & 7u) << 3u)));
            emit32(static_cast<uint32_t>(offsetof(Sse4aHotPatchState, savedGpr) + i * 8u));
        }

        emit(0xC3u); // ret
    }
}

bool TestSse4aHotPatch() {
    using namespace pc_compat::clzero;
    bool ok = true;
    const CpuFeatures cpu = DetectCpuFeatures();
    const bool useYmm = cpu.hasAvx && cpu.osYmmEnabled;

    constexpr std::array<Sse4aInsertqSiteDescriptor, 3> kSynthSites = {{
        {0x1020ULL, 7u, 8u, 7u, 24u, 0u, {
            0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u,
            0xF2u, 0x44u, 0x0Fu, 0x78u, 0xC7u, 0x18u, 0x00u,
            0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u}},
        {0x1080ULL, 7u, 11u, 12u, 16u, 16u, {
            0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u,
            0xF2u, 0x45u, 0x0Fu, 0x78u, 0xDCu, 0x10u, 0x10u,
            0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u}},
        {0x2040ULL, 6u, 1u, 1u, 8u, 16u, {
            0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u,
            0xF2u, 0x0Fu, 0x78u, 0xC9u, 0x08u, 0x10u,
            0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u}},
    }};

    // Reserve a synthetic PE64 image with the test harness in its final page.
    constexpr size_t kSyntheticImageSize = 0x10000u;
    auto* imgBase = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, kSyntheticImageSize, MEM_RESERVE, PAGE_NOACCESS));
    auto* harnessPage = imgBase ? static_cast<uint8_t*>(
        VirtualAlloc(imgBase + kSyntheticImageSize - 4096u, 4096u, MEM_COMMIT, PAGE_READWRITE)) : nullptr;
    auto* unpatchedPage = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(imgBase != nullptr && harnessPage != nullptr && unpatchedPage != nullptr,
          "VirtualAlloc failed for SSE4a hot-patch test");
    if (!ok) {
        if (imgBase) VirtualFree(imgBase, 0, MEM_RELEASE);
        if (unpatchedPage) VirtualFree(unpatchedPage, 0, MEM_RELEASE);
        return false;
    }

    auto* hdrPage = static_cast<uint8_t*>(
        VirtualAlloc(imgBase, 4096u, MEM_COMMIT, PAGE_READWRITE));
    CHECK(hdrPage != nullptr, "Failed to commit synthetic PE64 header page");
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(hdrPage);
    dos->e_magic = IMAGE_DOS_SIGNATURE;
    dos->e_lfanew = 0x80;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(hdrPage + dos->e_lfanew);
    nt->Signature = IMAGE_NT_SIGNATURE;
    nt->FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
    nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
    nt->OptionalHeader.SizeOfImage = static_cast<DWORD>(kSyntheticImageSize);

    std::array<uint8_t*, kSynthSites.size()> committedPages{};
    std::array<size_t, kSynthSites.size()> committedSizes{};
    for (size_t i = 0; i < kSynthSites.size(); ++i) {
        const uintptr_t startPage = static_cast<uintptr_t>(kSynthSites[i].rva - 8u) & ~static_cast<uintptr_t>(0xFFFu);
        const uintptr_t endPage = static_cast<uintptr_t>(kSynthSites[i].rva + 31u) & ~static_cast<uintptr_t>(0xFFFu);
        const size_t spanSize = static_cast<size_t>(endPage - startPage + 4096u);
        const uintptr_t pageBase = reinterpret_cast<uintptr_t>(imgBase) + startPage;
        committedSizes[i] = spanSize;
        committedPages[i] = static_cast<uint8_t*>(
            VirtualAlloc(reinterpret_cast<void*>(pageBase), spanSize, MEM_COMMIT, PAGE_EXECUTE_READWRITE));
        CHECK(committedPages[i] != nullptr, "Failed to commit synthetic PE64 site page");
    }

    auto populateWindows = [&](bool mutateAll) {
        for (size_t i = 0; i < kSynthSites.size(); ++i) {
            DWORD prot = 0;
            VirtualProtect(committedPages[i], committedSizes[i], PAGE_EXECUTE_READWRITE, &prot);
        }
        // Some sites share a page and their read-only verification windows overlap.
        for (size_t i = 0; i < kSynthSites.size(); ++i) {
            uint8_t* dst = imgBase + kSynthSites[i].rva - 8u;
            std::memcpy(dst, kSynthSites[i].window, sizeof(kSynthSites[i].window));
        }
        for (size_t i = 0; i < kSynthSites.size(); ++i) {
            if (mutateAll) {
                imgBase[kSynthSites[i].rva] ^= 0x01u;
            }
        }
        for (size_t i = 0; i < kSynthSites.size(); ++i) {
            DWORD prot = 0;
            VirtualProtect(committedPages[i], committedSizes[i], PAGE_EXECUTE_READ, &prot);
        }
    };

    // 3. Mismatch refusal test: mutated context window must not be patched.
    populateWindows(true);
    size_t mutatedPatched = 99u;
    void* mutatedTramp = reinterpret_cast<void*>(1);
    CHECK(!TryInstallSse4aInsertqSitesInModule(
              reinterpret_cast<HMODULE>(imgBase), kSynthSites.data(), kSynthSites.size(), &mutatedPatched, &mutatedTramp),
          "TryInstallSse4aInsertqSitesInModule unexpectedly patched mutated sites");
    CHECK(mutatedPatched == 0u && mutatedTramp == nullptr,
          "Failed SSE4a hot-patch left non-zero site count or trampoline");

    // Check installation across all synthetic sites.
    populateWindows(false);
    size_t patchedSites = 0;
    void* trampolinePage = nullptr;
    CHECK(TryInstallSse4aInsertqSitesInModule(
              reinterpret_cast<HMODULE>(imgBase), kSynthSites.data(), kSynthSites.size(), &patchedSites, &trampolinePage),
          "TryInstallSse4aInsertqSitesInModule failed on valid synthetic PE64 image");
    CHECK(patchedSites == kSynthSites.size() && trampolinePage != nullptr,
          "Unexpected SSE4a hot-patch count or null trampoline");

    if (ok) {
        const int64_t delta = static_cast<int64_t>(reinterpret_cast<uintptr_t>(trampolinePage)) -
                              static_cast<int64_t>(reinterpret_cast<uintptr_t>(imgBase));
        CHECK(delta >= -0x7FFFFFFFLL && delta <= 0x7FFFFFFFLL,
              "SSE4a trampoline page was not allocated within +-2 GiB of module base");

        MEMORY_BASIC_INFORMATION trampMbi{};
        CHECK(VirtualQuery(trampolinePage, &trampMbi, sizeof(trampMbi)) == sizeof(trampMbi) &&
                  trampMbi.Protect == PAGE_EXECUTE_READ,
              "SSE4a trampoline page protection is not PAGE_EXECUTE_READ");

        for (size_t i = 0; i < kSynthSites.size(); ++i) {
            const uint8_t* site = imgBase + kSynthSites[i].rva;
            MEMORY_BASIC_INFORMATION siteMbi{};
            CHECK(VirtualQuery(site, &siteMbi, sizeof(siteMbi)) == sizeof(siteMbi) &&
                      siteMbi.Protect == PAGE_EXECUTE_READ,
                  "Patched SSE4a site protection was not restored to PAGE_EXECUTE_READ");
            CHECK(site[0] == 0xE9u, "Patched SSE4a site does not start with E9 jmp rel32");
            for (size_t k = 5u; k < kSynthSites[i].insnLen; ++k) {
                CHECK(site[k] == 0x90u, "Patched SSE4a site trailing byte is not 90 NOP");
            }
        }

        // Compare the complete stub bytes through the return JMP opcode, then check its target.
        const auto verifyStub = [&](uint64_t rva, const auto& expected) {
            const uint8_t* const site = imgBase + rva;
            int32_t forward = 0;
            std::memcpy(&forward, site + 1u, sizeof(forward));
            const uintptr_t stubAddr = reinterpret_cast<uintptr_t>(site + 5u) + forward;
            const uintptr_t pageAddr = reinterpret_cast<uintptr_t>(trampolinePage);
            CHECK(stubAddr >= pageAddr && stubAddr <= pageAddr + 4096u - sizeof(expected) - 4u,
                  "SSE4a site JMP did not reach the trampoline page");
            const auto* const stub = reinterpret_cast<const uint8_t*>(stubAddr);
            CHECK(std::memcmp(stub, expected, sizeof(expected)) == 0, "SSE4a trampoline bytes differ");
            int32_t back = 0;
            std::memcpy(&back, stub + sizeof(expected), sizeof(back));
            CHECK(reinterpret_cast<uintptr_t>(stub + sizeof(expected) + sizeof(back)) + back ==
                      reinterpret_cast<uintptr_t>(site + 7u),
                  "SSE4a trampoline JMP did not return after INSERTQ");
            return true;
        };
        constexpr uint8_t kXmm8FromXmm7[] = {
            0x9C, 0x50, 0x51, 0x48, 0x83, 0xEC, 0x10,             // save RFLAGS, RAX, RCX and reserve scratch
            0xF2, 0x44, 0x0F, 0x11, 0x04, 0x24,                   // movsd [rsp], xmm8
            0xF2, 0x0F, 0x11, 0x7C, 0x24, 0x08,                   // movsd [rsp+8], xmm7
            0x48, 0x8B, 0x04, 0x24, 0x48, 0x8B, 0x4C, 0x24, 0x08, // load low qwords
            0x48, 0x25, 0x00, 0x00, 0x00, 0xFF,                   // and rax, -0x1000000
            0x48, 0x81, 0xE1, 0xFF, 0xFF, 0xFF, 0x00,             // and rcx, 0xffffff
            0x48, 0x09, 0xC8, 0x48, 0x89, 0x04, 0x24,             // merge into [rsp]
            0x66, 0x44, 0x0F, 0x12, 0x04, 0x24,                   // movlpd xmm8, [rsp]
            0x48, 0x83, 0xC4, 0x10, 0x59, 0x58, 0x9D, 0xE9,       // restore state and jump back
        };
        constexpr uint8_t kXmm11FromXmm12[] = {
            0x9C, 0x50, 0x51, 0x48, 0x83, 0xEC, 0x10,
            0xF2, 0x44, 0x0F, 0x11, 0x1C, 0x24,                   // movsd [rsp], xmm11
            0xF2, 0x44, 0x0F, 0x11, 0x64, 0x24, 0x08,             // movsd [rsp+8], xmm12
            0x48, 0x8B, 0x04, 0x24, 0x48, 0x8B, 0x4C, 0x24, 0x08,
            0x48, 0xC1, 0xC8, 0x10, 0x48, 0x25, 0x00, 0x00, 0xFF, 0xFF, 0x48, 0xC1, 0xC0, 0x10,
            0x48, 0x81, 0xE1, 0xFF, 0xFF, 0x00, 0x00, 0x48, 0xC1, 0xE1, 0x10,
            0x48, 0x09, 0xC8, 0x48, 0x89, 0x04, 0x24,
            0x66, 0x44, 0x0F, 0x12, 0x1C, 0x24,                   // movlpd xmm11, [rsp]
            0x48, 0x83, 0xC4, 0x10, 0x59, 0x58, 0x9D, 0xE9,
        };
        ok = verifyStub(0x1020ULL, kXmm8FromXmm7) && verifyStub(0x1080ULL, kXmm11FromXmm12);

        // Re-patching already-patched sites must be refused.
        size_t secondCount = 99u;
        void* secondTramp = nullptr;
        CHECK(!TryInstallSse4aInsertqSitesInModule(
                  reinterpret_cast<HMODULE>(imgBase), kSynthSites.data(), kSynthSites.size(), &secondCount, &secondTramp) &&
                  secondCount == 0u && secondTramp == nullptr,
              "Re-patching already-patched SSE4a sites must be refused");
    }

    // Execute every patched site with VEH armed and check full register state.
    if (ok) {
        SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_MODE", L"auto");
        SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_FORCE_ENABLE", L"1");
        Initialize();
        const RuntimeStatus initStatus = GetRuntimeStatus();
        CHECK(initStatus.vehArmed, "VEH did not arm in test runtime for SSE4a hot-patch verification");
        CHECK(initStatus.sse4aVehHitCount == 0ULL, "Initial sse4aVehHitCount must be 0");

        uint8_t* const entryCode = harnessPage;
        uint8_t* const epilogCode = harnessPage + 1024u;
        auto invokeHarness = std::bit_cast<void (*)(Sse4aHotPatchState*)>(entryCode);

        for (size_t i = 0; i < kSynthSites.size(); ++i) {
            const auto& s = kSynthSites[i];
            uint8_t* const sitePtr = imgBase + s.rva;
            uint8_t* const retLanding = sitePtr + s.insnLen;

            // A five-byte rel32 jump fits even when another site follows six bytes later.
            DWORD oldProt = 0;
            CHECK(VirtualProtect(committedPages[i], committedSizes[i], PAGE_EXECUTE_READWRITE, &oldProt) != FALSE,
                  "Failed to unprotect synthetic site page for epilog jump");
            const auto epilogRel32 = static_cast<int32_t>(
                reinterpret_cast<uintptr_t>(epilogCode) - reinterpret_cast<uintptr_t>(retLanding + 5u));
            retLanding[0] = 0xE9u;
            std::memcpy(retLanding + 1u, &epilogRel32, sizeof(epilogRel32));
            CHECK(VirtualProtect(committedPages[i], committedSizes[i], PAGE_EXECUTE_READ, &oldProt) != FALSE,
                  "Failed to re-protect synthetic site page RX");
            FlushInstructionCache(GetCurrentProcess(), retLanding, 5u);

            CHECK(VirtualProtect(harnessPage, 4096u, PAGE_READWRITE, &oldProt) != FALSE,
                  "Failed to set harnessPage RW");
            std::memset(harnessPage, 0xCC, 4096u);
            BuildSse4aHotPatchHarness(entryCode, epilogCode, sitePtr, useYmm);
            CHECK(VirtualProtect(harnessPage, 4096u, PAGE_EXECUTE_READ, &oldProt) != FALSE,
                  "Failed to set harnessPage RX");
            FlushInstructionCache(GetCurrentProcess(), harnessPage, 4096u);

            constexpr std::array<uint64_t, 2> kFlagPatterns = {0x00000202ULL, 0x00000AD7ULL};
            for (size_t round = 0; round < kFlagPatterns.size(); ++round) {
                Sse4aHotPatchState st{};
                for (size_t r = 0; r < 16u; ++r) {
                    st.ymm[r].lo = 0xF0E0D0C0B0A09080ULL ^ (static_cast<uint64_t>(r) * 0x0102030405060708ULL) ^ (round * 0x55AA55AA55AA55AAULL);
                    st.ymm[r].hi = 0xA1B2C3D4E5F60718ULL ^ (static_cast<uint64_t>(r) * 0x1111222233334444ULL);
                    st.ymm[r].u2 = 0x123456789ABCDEF0ULL + static_cast<uint64_t>(r);
                    st.ymm[r].u3 = 0x0FEDCBA987654321ULL - static_cast<uint64_t>(r);
                    st.gprIn[r] = 0x8877665544332211ULL + (static_cast<uint64_t>(r) * 0x0101010101010101ULL) + round;
                }
                st.rflagsIn = kFlagPatterns[round];

                const uint64_t mask = (s.imm0 >= 64u) ? UINT64_MAX : ((1ULL << s.imm0) - 1ULL);
                const uint64_t expectedLo =
                    (st.ymm[s.dstIdx].lo & ~(mask << s.imm1)) |
                    ((st.ymm[s.srcIdx].lo & mask) << s.imm1);
                const auto expectedYmm = std::to_array(st.ymm);

                const DWORD ex = InvokeOneArgCatchSeh(
                    std::bit_cast<GameClzeroFn>(invokeHarness), &st);
                CHECK(ex == 0u, "Patched SSE4a site raised an exception");
                CHECK(st.rspOut == st.rspExpected, "Patched SSE4a site altered RSP");
                constexpr uint64_t kStatusFlagsMask = 0x0CD5ULL; // CF, PF, AF, ZF, SF, DF, OF
                CHECK((st.rflagsOut & kStatusFlagsMask) == (st.rflagsIn & kStatusFlagsMask),
                      "Patched SSE4a site clobbered RFLAGS");

                for (size_t r = 0; r < 16u; ++r) {
                    if (r == 4u) continue; // rsp checked separately
                    CHECK(st.gprOut[r] == st.gprIn[r], "Patched SSE4a site clobbered GPR");
                }
                for (size_t r = 0; r < 16u; ++r) {
                    const uint64_t wantLo = (r == s.dstIdx) ? expectedLo : expectedYmm[r].lo;
                    CHECK(st.ymm[r].lo == wantLo, "Patched SSE4a site produced wrong xmm.lo");
                    CHECK(st.ymm[r].hi == expectedYmm[r].hi, "Patched SSE4a site clobbered xmm.hi");
                    if (useYmm) {
                        CHECK(st.ymm[r].u2 == expectedYmm[r].u2 && st.ymm[r].u3 == expectedYmm[r].u3,
                              "Patched SSE4a site clobbered ymm[255:128]");
                    }
                }
            }
        }

        const uint64_t vehHitsAfterPatched = GetRuntimeStatus().sse4aVehHitCount;
        CHECK(vehHitsAfterPatched == 0ULL, "Hot-patched SSE4a sites unexpectedly hit VEH");

        // Confirm VEH counter is live by executing one unpatched INSERTQ instruction when !hasSse4a.
        if (!cpu.hasSse4a) {
            constexpr uint8_t kCrashBytes[] = {0xF2u, 0x44u, 0x0Fu, 0x78u, 0xC7u, 0x18u, 0x00u};
            DWORD prot = 0;
            VirtualProtect(unpatchedPage, 4096u, PAGE_READWRITE, &prot);
            BuildSse4aHarnessStub(unpatchedPage, kCrashBytes, sizeof(kCrashBytes));
            VirtualProtect(unpatchedPage, 4096u, PAGE_EXECUTE_READ, &prot);
            FlushInstructionCache(GetCurrentProcess(), unpatchedPage, 4096u);
            Sse4aTestState st = MakeInitialSse4aState();
            const DWORD exUnpatched = InvokeTwoArgCatchSeh(
                std::bit_cast<RawClzeroCallerFn>(unpatchedPage), &st, nullptr);
            CHECK(exUnpatched == 0u, "Unpatched fallback INSERTQ failed under VEH");
            CHECK(GetRuntimeStatus().sse4aVehHitCount == 1ULL,
                  "Expected sse4aVehHitCount == 1 after unpatched fallback execution");

            // Re-run the live crash site and verify that the VEH count stays at one.
            Sse4aHotPatchState st2{};
            st2.ymm[8].lo = 0x1122334455667788ULL;
            st2.ymm[8].hi = 0xAABBCCDDEEFF0011ULL;
            st2.ymm[7].lo = 0xDEADBEEFCAFEBABEULL;
            st2.rflagsIn = 0x202ULL;
            uint8_t* const site2 = imgBase + 0x1020u;
            VirtualProtect(harnessPage, 4096u, PAGE_READWRITE, &prot);
            BuildSse4aHotPatchHarness(entryCode, epilogCode, site2, useYmm);
            VirtualProtect(harnessPage, 4096u, PAGE_EXECUTE_READ, &prot);
            FlushInstructionCache(GetCurrentProcess(), harnessPage, 4096u);
            const DWORD ex2 = InvokeOneArgCatchSeh(std::bit_cast<GameClzeroFn>(invokeHarness), &st2);
            CHECK(ex2 == 0u && st2.ymm[8].lo == 0x1122334455FEBABEULL && st2.ymm[8].hi == 0xAABBCCDDEEFF0011ULL,
                  "Re-run of hot-patched synthetic site 0x1020 failed");
            CHECK(GetRuntimeStatus().sse4aVehHitCount == 1ULL,
                  "Patched synthetic site 0x1020 hit VEH instead of trampoline");
        }

        Shutdown();
        SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_MODE", nullptr);
        SetEnvironmentVariableW(L"PC_COMPAT_CLZERO_FORCE_ENABLE", nullptr);
    }

    if (trampolinePage) {
        VirtualFree(trampolinePage, 0, MEM_RELEASE);
    }
    VirtualFree(unpatchedPage, 0, MEM_RELEASE);
    VirtualFree(imgBase, 0, MEM_RELEASE);

    if (!ok) {
        return false;
    }
    std::printf("PASS: SSE4a in-place hot-patch (%zu synthetic sites, exact trampoline bytes, "
                "XMM/YMM/GPR/RFLAGS preservation, 0 VEH hits)\n", kSynthSites.size());
    return true;
}

bool TestNullPfnUnmapInMapAndScatter(const XMemExports& api) {
    bool ok = true;
    constexpr ULONG_PTR kPageCount = 6u;
    constexpr SIZE_T kPageBytes = 64u * 1024u;
    constexpr SIZE_T kTotalBytes = kPageCount * kPageBytes;

    ULONG_PTR pfns[kPageCount]{};
    ULONG_PTR allocated = kPageCount;
    CHECK(api.XMemAllocatePhysicalPages(PAGE_READWRITE, &allocated, pfns) != FALSE && allocated == kPageCount,
          "XMemAllocatePhysicalPages failed for null-PFN unmap test");
    void* base = api.XMemVirtualAlloc(nullptr, kTotalBytes, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE);
    CHECK(base != nullptr, "XMemVirtualAlloc placeholder reserve failed for null-PFN unmap test");
    if (!ok) {
        if (base) VirtualFree(base, 0, MEM_RELEASE);
        if (allocated > 0) api.XMemFreePhysicalPages(allocated, pfns);
        return false;
    }

    // 1. Map all 6 pages as one coalesced run and tag each page.
    CHECK(api.XMemMapPhysicalPages(base, kPageCount, pfns) != FALSE, "Initial contiguous XMemMapPhysicalPages failed");
    XMemWorkingSetStatistics stats{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) != FALSE && stats.GpuPageTableSize > 0u,
          "GpuPageTableSize should be > 0 after initial contiguous map");
    auto* bytes = static_cast<uint8_t*>(base);
    for (ULONG_PTR i = 0; i < kPageCount; ++i) {
        bytes[i * kPageBytes] = static_cast<uint8_t>(0x30u + i);
    }

    // 2. Scatter unmap 3 contiguous middle pages [1, 2, 3] using pfn == 0 (matches 0xF2CC3E game pattern).
    PVOID scatterVAs[3]{
        bytes + 1u * kPageBytes,
        bytes + 2u * kPageBytes,
        bytes + 3u * kPageBytes,
    };
    ULONG_PTR zeroPfns[3]{0u, 0u, 0u};
    CHECK(api.XMemMapPhysicalPagesScatter(scatterVAs, 3u, zeroPfns) != FALSE,
          "XMemMapPhysicalPagesScatter with all pfn==0 failed");
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) != FALSE && stats.GpuPageTableSize > 0u,
          "GpuPageTableSize should remain > 0 with 3 pages still mapped");

    // Pages 0, 4, 5 must remain intact; pages 1, 2, 3 must be unmapped placeholders (MEM_RESERVE).
    CHECK(bytes[0u * kPageBytes] == 0x30u && bytes[4u * kPageBytes] == 0x34u && bytes[5u * kPageBytes] == 0x35u,
          "Neighbor pages corrupted after scatter pfn==0 unmap");
    for (ULONG_PTR i = 1u; i <= 3u; ++i) {
        MEMORY_BASIC_INFORMATION mbi{};
        CHECK(VirtualQuery(bytes + i * kPageBytes, &mbi, sizeof(mbi)) != 0 && mbi.State == MEM_RESERVE,
              "Unmapped pfn==0 page did not return to MEM_RESERVE placeholder");
        uint8_t dummy = 0;
        CHECK(ReadByteCatchSeh(bytes + i * kPageBytes, &dummy) == EXCEPTION_ACCESS_VIOLATION,
              "Unmapped pfn==0 page remained readable instead of raising ACCESS_VIOLATION");
    }

    // 3. Idempotent second pfn==0 scatter call on already-unmapped placeholders must succeed.
    CHECK(api.XMemMapPhysicalPagesScatter(scatterVAs, 3u, zeroPfns) != FALSE,
          "Idempotent XMemMapPhysicalPagesScatter pfn==0 on already-unmapped placeholders failed");
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) != FALSE && stats.GpuPageTableSize > 0u,
          "GpuPageTableSize changed unexpectedly on idempotent scatter pfn==0 unmap");

    // 4. Mixed scatter call: remap page 1 -> pfn[3], unmap page 4 -> 0, remap page 2 -> pfn[1].
    PVOID mixedVAs[3]{
        bytes + 1u * kPageBytes,
        bytes + 4u * kPageBytes,
        bytes + 2u * kPageBytes,
    };
    ULONG_PTR mixedPfns[3]{pfns[3], 0u, pfns[1]};
    CHECK(api.XMemMapPhysicalPagesScatter(mixedVAs, 3u, mixedPfns) != FALSE,
          "Mixed XMemMapPhysicalPagesScatter (valid + pfn==0) failed");
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) != FALSE && stats.GpuPageTableSize > 0u,
          "GpuPageTableSize should be > 0 after mixed scatter call");
    CHECK(bytes[1u * kPageBytes] == 0x33u && bytes[2u * kPageBytes] == 0x31u,
          "Mixed scatter remapped pages did not retain original physical data");
    {
        MEMORY_BASIC_INFORMATION mbi{};
        CHECK(VirtualQuery(bytes + 4u * kPageBytes, &mbi, sizeof(mbi)) != 0 && mbi.State == MEM_RESERVE,
              "Mixed scatter pfn==0 page 4 did not return to MEM_RESERVE");
        uint8_t dummy = 0;
        CHECK(ReadByteCatchSeh(bytes + 4u * kPageBytes, &dummy) == EXCEPTION_ACCESS_VIOLATION,
              "Mixed scatter pfn==0 page 4 remained readable");
    }

    // 5. Contiguous XMemMapPhysicalPages with mixed [0, pfn[2], 0, 0].
    ULONG_PTR contigMixed[4]{0u, pfns[2], 0u, 0u};
    CHECK(api.XMemMapPhysicalPages(bytes + 1u * kPageBytes, 4u, contigMixed) != FALSE,
          "Contiguous XMemMapPhysicalPages with pfn==0 entries failed");
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) != FALSE && stats.GpuPageTableSize > 0u,
          "GpuPageTableSize should be > 0 after contiguous mixed call");
    CHECK(bytes[2u * kPageBytes] == 0x32u, "Contiguous mixed remap page 2 mismatch");
    for (ULONG_PTR idx : {1u, 3u, 4u}) {
        MEMORY_BASIC_INFORMATION mbi{};
        CHECK(VirtualQuery(bytes + idx * kPageBytes, &mbi, sizeof(mbi)) != 0 && mbi.State == MEM_RESERVE,
              "Contiguous mixed pfn==0 page did not return to MEM_RESERVE");
        uint8_t dummy = 0;
        CHECK(ReadByteCatchSeh(bytes + idx * kPageBytes, &dummy) == EXCEPTION_ACCESS_VIOLATION,
              "Contiguous mixed pfn==0 page remained readable");
    }

    // 6. Non-zero unknown PFN must STILL fail with ERROR_INVALID_PARAMETER without mutating mappings.
    ULONG_PTR badPfns[2]{0u, static_cast<ULONG_PTR>(0xDEADBEEFULL)};
    PVOID badScatterVAs[2]{bytes + 0u * kPageBytes, bytes + 1u * kPageBytes};
    SetLastError(ERROR_SUCCESS);
    CHECK(api.XMemMapPhysicalPagesScatter(badScatterVAs, 2u, badPfns) == FALSE && GetLastError() == ERROR_INVALID_PARAMETER,
          "Non-zero unknown PFN in scatter must still fail with ERROR_INVALID_PARAMETER");
    CHECK(bytes[0u * kPageBytes] == 0x30u,
          "Failed scatter call with invalid PFN must not unmap prior pfn==0 entry");

    SetLastError(ERROR_SUCCESS);
    CHECK(api.XMemMapPhysicalPages(bytes + 0u * kPageBytes, 2u, badPfns) == FALSE && GetLastError() == ERROR_INVALID_PARAMETER,
          "Non-zero unknown PFN in contiguous map must still fail with ERROR_INVALID_PARAMETER");
    CHECK(bytes[0u * kPageBytes] == 0x30u,
          "Failed contiguous call with invalid PFN must not unmap prior pfn==0 entry");

    // 7. Contiguous all-zero PageArray unmap + idempotent repeat.
    ULONG_PTR allZeroContig[kPageCount]{0u, 0u, 0u, 0u, 0u, 0u};
    CHECK(api.XMemMapPhysicalPages(base, kPageCount, allZeroContig) != FALSE,
          "Contiguous all-zero XMemMapPhysicalPages failed");
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) != FALSE && stats.GpuPageTableSize == 0u,
          "GpuPageTableSize should be 0 after contiguous all-zero unmap");
    {
        MEMORY_BASIC_INFORMATION mbi{};
        CHECK(VirtualQuery(base, &mbi, sizeof(mbi)) != 0 && mbi.State == MEM_RESERVE && mbi.RegionSize == kTotalBytes,
              "Contiguous all-zero unmap did not coalesce back into full MEM_RESERVE placeholder");
    }
    CHECK(api.XMemMapPhysicalPages(base, kPageCount, allZeroContig) != FALSE,
          "Idempotent contiguous all-zero XMemMapPhysicalPages on placeholders failed");

    // Clean up 64 KiB region.
    CHECK(VirtualFree(base, 0, MEM_RELEASE) != FALSE, "VirtualFree(base) after pfn==0 unmap failed");
    CHECK(api.XMemFreePhysicalPages(kPageCount, pfns) != FALSE, "Final XMemFreePhysicalPages failed");

    // 8. 2 MiB granularity all-zero unmap (scatter & contiguous) + idempotency.
    {
        ULONG_PTR count2m = 2u;
        ULONG_PTR pfns2m[2]{};
        CHECK(api.XMemAllocatePhysicalPages(kXboxMem2MbPages | PAGE_READWRITE, &count2m, pfns2m) != FALSE && count2m == 2u,
              "Allocating 2 x 2 MiB physical pages failed");
        auto* va2m = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, 2u * kPage2MiB, MEM_RESERVE | kXboxMem2MbPages, 0x23u));
        CHECK(va2m != nullptr, "Reserving 2 x 2 MiB placeholder failed");
        CHECK(api.XMemMapPhysicalPages(va2m, 2u, pfns2m) != FALSE, "Mapping 2 x 2 MiB pages failed");
        va2m[0] = 0xAAu;
        va2m[kPage2MiB] = 0xBBu;

        PVOID scatter2m[1]{va2m + kPage2MiB};
        ULONG_PTR zero1[1]{0u};
        CHECK(api.XMemMapPhysicalPagesScatter(scatter2m, 1u, zero1) != FALSE,
              "Scatter pfn==0 unmap on 2 MiB page failed");
        CHECK(va2m[0] == 0xAAu, "2 MiB neighbor corrupted after scatter pfn==0 unmap");
        CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) != FALSE && stats.GpuPageTableSize > 0u,
              "GpuPageTableSize should remain > 0 after 2 MiB scatter pfn==0 unmap");
        uint8_t dummy = 0;
        CHECK(ReadByteCatchSeh(va2m + kPage2MiB, &dummy) == EXCEPTION_ACCESS_VIOLATION,
              "Unmapped 2 MiB page remained readable");
        CHECK(api.XMemMapPhysicalPagesScatter(scatter2m, 1u, zero1) != FALSE,
              "Idempotent 2 MiB scatter pfn==0 unmap failed");

        ULONG_PTR zero2m[2]{0u, 0u};
        CHECK(api.XMemMapPhysicalPages(va2m, 2u, zero2m) != FALSE,
              "Contiguous all-zero pfn==0 unmap on 2 MiB region failed");
        CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) != FALSE && stats.GpuPageTableSize == 0u,
              "GpuPageTableSize should be 0 after 2 MiB contiguous all-zero unmap");
        CHECK(api.XMemMapPhysicalPages(va2m, 2u, zero2m) != FALSE,
              "Idempotent 2 MiB contiguous all-zero unmap failed");
        CHECK(VirtualFree(va2m, 0, MEM_RELEASE) != FALSE, "VirtualFree(va2m) failed");
        CHECK(api.XMemFreePhysicalPages(2u, pfns2m) != FALSE, "Freeing 2 MiB physical pages failed");
    }

    if (ok) {
        std::puts("PASS: Null PFN (pfn==0) unmap in XMemMapPhysicalPages & XMemMapPhysicalPagesScatter");
    }
    return ok;
}

bool TestWriteCopyLargeSectionCommitCap(const XMemExports& api) {
    // 192 MiB (3072 x 64 KiB) with pure Win32 PAGE_EXECUTE_WRITECOPY spans 3 x 64 MiB COW windows
    // while capping the underlying zero-filled backing section to 64 MiB.
    constexpr ULONG_PTR kPages = 3072u;
    constexpr SIZE_T kTotalBytes = static_cast<SIZE_T>(kPages) * kPage64KiB;
    constexpr SIZE_T kChunkBytes = 64u * 1024u * 1024u;

    ULONG_PTR count = kPages;
    std::vector<ULONG_PTR> pfns(kPages, 0u);
    CHECK(api.XMemAllocatePhysicalPages(PAGE_EXECUTE_WRITECOPY, &count, pfns.data()) != FALSE && count == kPages,
          "192 MiB COW XMemAllocatePhysicalPages failed");

    auto* base = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kTotalBytes, MEM_RESERVE | kXboxMem64kPages, PAGE_READWRITE));
    CHECK(base != nullptr, "192 MiB placeholder reservation failed");

    CHECK(api.XMemMapPhysicalPages(base, kPages, pfns.data()) != FALSE,
          "192 MiB 0x380 contiguous XMemMapPhysicalPages failed");

    for (size_t chunk = 0; chunk < 3u; ++chunk) {
        MEMORY_BASIC_INFORMATION mbi{};
        CHECK(VirtualQuery(base + chunk * kChunkBytes, &mbi, sizeof(mbi)) == sizeof(mbi) &&
                  mbi.State == MEM_COMMIT && mbi.Type == MEM_MAPPED &&
                  mbi.Protect == PAGE_EXECUTE_WRITECOPY && mbi.RegionSize == kChunkBytes,
              "Expected 64 MiB PAGE_EXECUTE_WRITECOPY coalesced chunk");
    }

    XMemWorkingSetStatistics stats{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) != FALSE &&
              stats.GpuPageTableSize > 0u && stats.GameUsed == kTotalBytes &&
              stats.GameAllocatedPhysicalPageCount == kPages,
          "Stats mismatch for 192 MiB 0x380 mapping");

    // Pages 0, 1024, and 2048 all wrap to sectionOffset 0: writes must remain fully isolated.
    auto* p0 = reinterpret_cast<volatile uint64_t*>(base + 0u * kPage64KiB + 32u);
    auto* p1023 = reinterpret_cast<volatile uint64_t*>(base + 1023u * kPage64KiB + 32u);
    auto* p1024 = reinterpret_cast<volatile uint64_t*>(base + 1024u * kPage64KiB + 32u);
    auto* p1025 = reinterpret_cast<volatile uint64_t*>(base + 1025u * kPage64KiB + 32u);
    auto* p2048 = reinterpret_cast<volatile uint64_t*>(base + 2048u * kPage64KiB + 32u);
    auto* p3071 = reinterpret_cast<volatile uint64_t*>(base + 3071u * kPage64KiB + 32u);

    *p0 = 0xAA00000000000001ULL;
    CHECK(*p1024 == 0ULL && *p2048 == 0ULL, "COW write at page 0 leaked across wrapped sectionOffset");
    *p1023 = 0xAA00000000001023ULL;
    *p1024 = 0xAA00000000001024ULL;
    *p1025 = 0xAA00000000001025ULL;
    *p2048 = 0xAA00000000002048ULL;
    *p3071 = 0xAA00000000003071ULL;
    CHECK(*p0 == 0xAA00000000000001ULL && *p1023 == 0xAA00000000001023ULL &&
              *p1024 == 0xAA00000000001024ULL && *p1025 == 0xAA00000000001025ULL &&
              *p2048 == 0xAA00000000002048ULL && *p3071 == 0xAA00000000003071ULL,
          "COW wrapped pages did not preserve isolated values");

    // Unmap page 1024 via scatter pfn==0; dirty neighbors 1023 and 1025 must stay intact.
    PVOID unmap1024[1]{base + 1024u * kPage64KiB};
    ULONG_PTR zero1[1]{0u};
    CHECK(api.XMemMapPhysicalPagesScatter(unmap1024, 1u, zero1) != FALSE,
          "Scatter pfn==0 unmap on 0x380 page 1024 failed");
    uint8_t dummy = 0;
    CHECK(ReadByteCatchSeh(base + 1024u * kPage64KiB, &dummy) == EXCEPTION_ACCESS_VIOLATION,
          "Unmapped 0x380 page 1024 remained readable");
    CHECK(*p1023 == 0xAA00000000001023ULL && *p1025 == 0xAA00000000001025ULL,
          "0x380 COW neighbors corrupted after scatter pfn==0 unmap");

    // Remap a run straddling the 64 MiB wrap boundary (pages 1022..1025) contiguously.
    ULONG_PTR straddlePfns[4]{pfns[1022], pfns[1023], pfns[1024], pfns[1025]};
    CHECK(api.XMemMapPhysicalPages(base + 1022u * kPage64KiB, 4u, straddlePfns) != FALSE,
          "Contiguous remap straddling 64 MiB COW section boundary failed");
    CHECK(*p1023 == 0ULL && *p1024 == 0ULL && *p1025 == 0ULL,
          "Remapped straddling 0x380 COW pages did not reset to zero");
    CHECK(*p0 == 0xAA00000000000001ULL && *p2048 == 0xAA00000000002048ULL,
          "Straddling remap disturbed other wrapped COW chunks");

    // Full cleanup via all-zero contiguous unmap.
    std::vector<ULONG_PTR> allZeros(kPages, 0u);
    CHECK(api.XMemMapPhysicalPages(base, kPages, allZeros.data()) != FALSE,
          "All-zero contiguous unmap of 192 MiB 0x380 region failed");
    CHECK(VirtualFree(base, 0, MEM_RELEASE) != FALSE, "VirtualFree(192 MiB 0x380) failed");
    CHECK(api.XMemFreePhysicalPages(kPages, pfns.data()) != FALSE, "Freeing 192 MiB 0x380 pages failed");
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) != FALSE &&
              stats.GpuPageTableSize == 0u && stats.GameAllocatedPhysicalPageCount == 0u,
          "Leak detected after 192 MiB 0x380 test");

    std::puts("PASS: Large 192 MiB COW commit-cap (64 MiB section wrap, isolation, pfn==0 split, boundary straddle)");
    return true;
}

bool TestVirtualAlloc40BitCeiling(const XMemExports& api) {
    constexpr uintptr_t kLimit40Bit = 1ULL << 40;
    constexpr uintptr_t kMaxEnd40Bit = 0x000000FFFFFFFFFFULL;

    uintptr_t minObserved = UINTPTR_MAX;
    uintptr_t maxEndObserved = 0u;
    auto check40Bit = [&](void* ptr, SIZE_T size, const char* label) -> bool {
        CHECK(ptr != nullptr, label);
        const uintptr_t start = reinterpret_cast<uintptr_t>(ptr);
        const uintptr_t end = start + size - 1u;
        if (start >= kLimit40Bit || end > kMaxEnd40Bit) {
            std::fprintf(stderr, "FAIL: %s exceeded 40-bit VA ceiling: [0x%llX..0x%llX]\n",
                         label, static_cast<unsigned long long>(start), static_cast<unsigned long long>(end));
            return false;
        }
        if (start < minObserved) {
            minObserved = start;
        }
        if (end > maxEndObserved) {
            maxEndObserved = end;
        }
        return true;
    };

    // 1. Standard MEM_RESERVE | MEM_COMMIT (64 KiB, 2 MiB, 4 MiB, and MEM_TOP_DOWN).
    void* p64k = api.XMemVirtualAlloc(nullptr, kPage64KiB, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!check40Bit(p64k, kPage64KiB, "XMemVirtualAlloc 64KB")) return false;

    void* pTopDown = api.XMemVirtualAlloc(nullptr, kPage64KiB, MEM_RESERVE | MEM_COMMIT | MEM_TOP_DOWN, PAGE_READWRITE);
    if (!check40Bit(pTopDown, kPage64KiB, "XMemVirtualAlloc 64KB MEM_TOP_DOWN")) return false;

    void* p2m = api.XMemVirtualAlloc(nullptr, kPage2MiB, MEM_RESERVE | MEM_COMMIT | kXboxMem2MbPages, PAGE_READWRITE);
    if (!check40Bit(p2m, kPage2MiB, "XMemVirtualAlloc 2MB")) return false;
    CHECK((reinterpret_cast<uintptr_t>(p2m) % kPage2MiB) == 0u, "2MB alloc alignment mismatch");

    void* p4m = api.XMemVirtualAlloc(nullptr, kPage4MiB, MEM_RESERVE | MEM_COMMIT | kXboxMem4MbPages, PAGE_READWRITE);
    if (!check40Bit(p4m, kPage4MiB, "XMemVirtualAlloc 4MB")) return false;
    CHECK((reinterpret_cast<uintptr_t>(p4m) % kPage4MiB) == 0u, "4MB alloc alignment mismatch");

    // 2. Two-step reserve + commit (lpAddress != nullptr on commit).
    void* pReserve = api.XMemVirtualAlloc(nullptr, 2u * kPage64KiB, MEM_RESERVE, PAGE_READWRITE);
    if (!check40Bit(pReserve, 2u * kPage64KiB, "XMemVirtualAlloc MEM_RESERVE")) return false;
    void* pCommit = api.XMemVirtualAlloc(pReserve, kPage64KiB, MEM_COMMIT, PAGE_READWRITE);
    CHECK(pCommit == pReserve, "XMemVirtualAlloc follow-up MEM_COMMIT failed");

    // 3. MEM_PHYSICAL placeholder (64 KiB and 2 MiB) & explicit MEM_RESERVE_PLACEHOLDER.
    void* pPhys64k = api.XMemVirtualAlloc(
        nullptr, 4u * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, PAGE_READWRITE);
    if (!check40Bit(pPhys64k, 4u * kPage64KiB, "XMemVirtualAlloc MEM_PHYSICAL 64KB")) return false;

    void* pPhys2m = api.XMemVirtualAlloc(
        nullptr, kPage2MiB, MEM_RESERVE | kXboxMem2MbPages, 0x23u);
    if (!check40Bit(pPhys2m, kPage2MiB, "XMemVirtualAlloc MEM_PHYSICAL 2MB")) return false;
    CHECK((reinterpret_cast<uintptr_t>(pPhys2m) % kPage2MiB) == 0u, "2MB MEM_PHYSICAL alignment mismatch");

    void* pExplicitPh = api.XMemVirtualAlloc(nullptr, 2u * kPage64KiB, 0x00042000u, 0x7u);
    if (!check40Bit(pExplicitPh, 2u * kPage64KiB, "XMemVirtualAlloc MEM_RESERVE_PLACEHOLDER")) return false;

    // 4. XMemAlloc VirtualAllocPage backend (64 KiB, 2 MiB, 4 MiB).
    const ULONGLONG attr64k = MakeXAllocAttributes(10, 1, 1, 0, 1, false, 0);
    const ULONGLONG attr2m = MakeXAllocAttributes(11, 2, 1, 0, 1, false, 0);
    const ULONGLONG attr4m = MakeXAllocAttributes(12, 3, 1, 0, 1, false, 0);
    void* xm64k = api.XMemAlloc(kPage64KiB, attr64k);
    if (!check40Bit(xm64k, kPage64KiB, "XMemAlloc 64KB")) return false;
    void* xm2m = api.XMemAlloc(kPage2MiB, attr2m);
    if (!check40Bit(xm2m, kPage2MiB, "XMemAlloc 2MB")) return false;
    void* xm4m = api.XMemAlloc(kPage4MiB, attr4m);
    if (!check40Bit(xm4m, kPage4MiB, "XMemAlloc 4MB")) return false;

    CHECK(VirtualFree(p64k, 0, MEM_RELEASE) != FALSE, "VirtualFree(p64k) failed");
    CHECK(VirtualFree(pTopDown, 0, MEM_RELEASE) != FALSE, "VirtualFree(pTopDown) failed");
    CHECK(VirtualFree(p2m, 0, MEM_RELEASE) != FALSE, "VirtualFree(p2m) failed");
    CHECK(VirtualFree(p4m, 0, MEM_RELEASE) != FALSE, "VirtualFree(p4m) failed");
    CHECK(VirtualFree(pReserve, 0, MEM_RELEASE) != FALSE, "VirtualFree(pReserve) failed");
    CHECK(VirtualFree(pPhys64k, 0, MEM_RELEASE) != FALSE, "VirtualFree(pPhys64k) failed");
    CHECK(VirtualFree(pPhys2m, 0, MEM_RELEASE) != FALSE, "VirtualFree(pPhys2m) failed");
    CHECK(VirtualFree(pExplicitPh, 0, MEM_RELEASE) != FALSE, "VirtualFree(pExplicitPh) failed");
    api.XMemFree(xm64k, attr64k);
    api.XMemFree(xm2m, attr2m);
    api.XMemFree(xm4m, attr4m);

    std::printf("PASS: 40-bit VA ceiling (< 1 TiB) verified across VirtualAlloc/Placeholder/XMemAlloc (range=0x%llX..0x%llX)\n",
                static_cast<unsigned long long>(minObserved),
                static_cast<unsigned long long>(maxEndObserved));
    return true;
}

bool TestCompatUpdateGpuPageMappings(HMODULE xmem, const XMemExports& api) {
    struct ScarlettVmMappingOp {
        UINT32 op;
        UINT32 srcPageIndex;
        UINT32 numPages;
    };
    static_assert(sizeof(ScarlettVmMappingOp) == 12u);

    struct ScarlettVmRange {
        UINT64 dstGpuVa;
        UINT32 numOps;
        UINT32 reserved;
        const ScarlettVmMappingOp* pOps;
    };
    static_assert(sizeof(ScarlettVmRange) == 24u);

    using UpdateGpuMapFn = BOOL(WINAPI*)(UINT32, const void*, UINT64, UINT32, UINT64*, UINT64*);
    using WritePagesFn = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, const void*, SIZE_T);
    using TranslateAliasFn = UINT64(WINAPI*)(UINT64);

    UpdateGpuMapFn updateGpuMap = nullptr;
    WritePagesFn writePages = nullptr;
    TranslateAliasFn xlatAlias = nullptr;
    CHECK(ResolveSymbol(xmem, "XMemCompatUpdateGpuPageMappings", updateGpuMap),
          "missing XMemCompatUpdateGpuPageMappings");
    CHECK(ResolveSymbol(xmem, "XMemCompatWritePhysicalPages", writePages),
          "missing XMemCompatWritePhysicalPages");
    CHECK(ResolveSymbol(xmem, "XMemCompatTranslateAliasAddress", xlatAlias),
          "missing XMemCompatTranslateAliasAddress");
    CHECK(GetProcAddress(xmem, "g_xmemPageAuditRing") != nullptr,
          "missing g_xmemPageAuditRing");

    constexpr SIZE_T kPoolABBytes = 24u * 1024u * 1024u; // 24 MiB (384 x 64 KiB pages)
    constexpr ULONG_PTR kPoolCPages = 1088u;             // 68 MiB -> spans two 64 MiB coalesced views
    constexpr SIZE_T kPoolCBytes = static_cast<SIZE_T>(kPoolCPages) * kPage64KiB;

    auto* poolA = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPoolABBytes, MEM_RESERVE | kXboxMem64kPages, 0x21u));
    auto* poolB = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPoolABBytes, MEM_RESERVE | kXboxMem64kPages, 0x03u));
    auto* poolC = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPoolCBytes, MEM_RESERVE | kXboxMem64kPages, 0x21u));
    auto* plainReserve = static_cast<uint8_t*>(VirtualAlloc(nullptr, 2u * kPage64KiB, MEM_RESERVE, PAGE_NOACCESS));

    std::vector<ULONG_PTR> pfns(kPoolCPages, 0u);
    ULONG_PTR allocCount = kPoolCPages;
    bool physAllocated = false;
    bool poolCMapped = false;

    struct Cleanup {
        const XMemExports& api;
        uint8_t*& poolA;
        uint8_t*& poolB;
        uint8_t*& poolC;
        uint8_t*& plainReserve;
        std::vector<ULONG_PTR>& pfns;
        bool& physAllocated;
        bool& poolCMapped;
        ~Cleanup() {
            if (poolB) {
                api.XMemMapPhysicalPages(poolB, kPoolABBytes / kPage64KiB, nullptr);
                VirtualFree(poolB, 0, MEM_RELEASE);
            }
            if (poolA) {
                api.XMemMapPhysicalPages(poolA, kPoolABBytes / kPage64KiB, nullptr);
                VirtualFree(poolA, 0, MEM_RELEASE);
            }
            if (poolCMapped && poolC) {
                api.XMemMapPhysicalPages(poolC, kPoolCPages, nullptr);
            }
            if (poolC) {
                VirtualFree(poolC, 0, MEM_RELEASE);
            }
            if (plainReserve) {
                VirtualFree(plainReserve, 0, MEM_RELEASE);
            }
            if (physAllocated) {
                api.XMemFreePhysicalPages(kPoolCPages, pfns.data());
            }
        }
    } cleanup{api, poolA, poolB, poolC, plainReserve, pfns, physAllocated, poolCMapped};

    CHECK(poolA != nullptr && poolB != nullptr && poolC != nullptr && plainReserve != nullptr,
          "Pool A/B/C placeholder or plain reserve allocation failed");
    CHECK(api.XMemAllocatePhysicalPages(0x380u, &allocCount, pfns.data()) && allocCount == kPoolCPages,
          "Pool C XMemAllocatePhysicalPages failed");
    physAllocated = true;
    CHECK(api.XMemMapPhysicalPages(poolC, kPoolCPages, pfns.data()),
          "Pool C XMemMapPhysicalPages failed");
    poolCMapped = true;

    const auto makePagePattern = [](UINT32 pageIdx, uint8_t salt) {
        std::vector<uint8_t> buf(kPage64KiB);
        for (SIZE_T i = 0; i < kPage64KiB; ++i) {
            buf[i] = static_cast<uint8_t>(((pageIdx * 31u) ^ (i * 17u) ^ salt) & 0xFFu);
        }
        // Put a clear 8-byte header tag at offset 0 for easy diagnosis.
        const uint64_t tag = (static_cast<uint64_t>(pageIdx) << 32u) | (static_cast<uint64_t>(salt) << 16u) | 0xBEEFu;
        std::memcpy(buf.data(), &tag, sizeof(tag));
        return buf;
    };

    const UINT32 testPages[] = {5u, 19u, 1023u, 1024u, 1050u, 1087u};
    std::vector<std::vector<uint8_t>> patterns;
    for (size_t i = 0; i < std::size(testPages); ++i) {
        auto pat = makePagePattern(testPages[i], static_cast<uint8_t>(0x41u + i));
        CHECK(writePages(&pfns[testPages[i]], 1u, 0u, pat.data(), kPage64KiB),
              "XMemCompatWritePhysicalPages failed for Pool C test page");
        patterns.push_back(std::move(pat));
    }
    // patterns: [0]=5, [1]=19, [2]=1023, [3]=1024, [4]=1050, [5]=1087

    const UINT64 poolCVa = reinterpret_cast<uintptr_t>(poolC);
    const UINT64 poolBVa = reinterpret_cast<uintptr_t>(poolB);

    // 1. MAP non-contiguous Pool C pages (including across the 64 MiB coalesced boundary 1023/1024)
    //    contiguously into Pool B.
    const ScarlettVmMappingOp opsRange0[] = {
        {1u, 1050u, 1u},
        {1u, 5u,    1u},
        {1u, 1024u, 1u},
        {1u, 19u,   1u},
    };
    const ScarlettVmMappingOp opsRange1[] = {
        {1u, 1023u, 2u}, // multi-page MAP crossing 64 MiB chunk boundary: 1023 + 1024
    };
    const ScarlettVmRange mapRanges[] = {
        {poolBVa + 16u * kPage64KiB, static_cast<UINT32>(std::size(opsRange0)), 0u, opsRange0},
        {poolBVa + 40u * kPage64KiB, static_cast<UINT32>(std::size(opsRange1)), 0u, opsRange1},
    };
    UINT64 mappedCount = 999u;
    UINT64 unmappedCount = 999u;
    CHECK(updateGpuMap(static_cast<UINT32>(std::size(mapRanges)), mapRanges,
                       poolCVa, static_cast<UINT32>(kPoolCPages), &mappedCount, &unmappedCount),
          "XMemCompatUpdateGpuPageMappings initial MAP failed");
    CHECK(mappedCount == 6u && unmappedCount == 0u,
          "XMemCompatUpdateGpuPageMappings initial MAP counts mismatch");

    // Verify non-contiguous slots [16..19] stay independent 64 KiB views while contiguous
    // opsRange1 [40..41] (Pool C pages 1023..1024 in the same backing section) coalesces into one 128 KiB view.
    const SIZE_T scatteredSlots[] = {16u, 17u, 18u, 19u};
    for (SIZE_T slot : scatteredSlots) {
        MEMORY_BASIC_INFORMATION mbi{};
        CHECK(VirtualQuery(poolB + slot * kPage64KiB, &mbi, sizeof(mbi)) != 0, "VirtualQuery Pool B failed");
        CHECK(mbi.State == MEM_COMMIT && mbi.Type == MEM_MAPPED && mbi.Protect == PAGE_READWRITE,
              "Pool B mapped view must be MEM_COMMIT | MEM_MAPPED | PAGE_READWRITE");
        CHECK(mbi.AllocationBase == poolB + slot * kPage64KiB && mbi.RegionSize == kPage64KiB,
              "Non-contiguous Pool B mapped view must stay an independent 64 KiB view");
    }
    {
        MEMORY_BASIC_INFORMATION mbi40{};
        MEMORY_BASIC_INFORMATION mbi41{};
        CHECK(VirtualQuery(poolB + 40u * kPage64KiB, &mbi40, sizeof(mbi40)) != 0, "VirtualQuery Pool B [40] failed");
        CHECK(VirtualQuery(poolB + 41u * kPage64KiB, &mbi41, sizeof(mbi41)) != 0, "VirtualQuery Pool B [41] failed");
        CHECK(mbi40.State == MEM_COMMIT && mbi40.Type == MEM_MAPPED && mbi40.Protect == PAGE_READWRITE,
              "Coalesced Pool B [40..41] view must be MEM_COMMIT | MEM_MAPPED | PAGE_READWRITE");
        CHECK(mbi40.AllocationBase == poolB + 40u * kPage64KiB && mbi40.RegionSize == 2u * kPage64KiB,
              "Contiguous Pool B [40..41] should coalesce into a single 128 KiB view");
        CHECK(mbi41.AllocationBase == poolB + 40u * kPage64KiB && mbi41.RegionSize == kPage64KiB,
              "Pool B [41] must share AllocationBase with coalesced view at [40]");
    }

    // Verify contiguous CPU reads across Pool B match the exact non-contiguous Pool C bytes.
    std::vector<uint8_t> expectedContig(4u * kPage64KiB);
    std::memcpy(expectedContig.data() + 0u * kPage64KiB, patterns[4].data(), kPage64KiB); // 1050
    std::memcpy(expectedContig.data() + 1u * kPage64KiB, patterns[0].data(), kPage64KiB); // 5
    std::memcpy(expectedContig.data() + 2u * kPage64KiB, patterns[3].data(), kPage64KiB); // 1024
    std::memcpy(expectedContig.data() + 3u * kPage64KiB, patterns[1].data(), kPage64KiB); // 19
    CHECK(std::memcmp(poolB + 16u * kPage64KiB, expectedContig.data(), expectedContig.size()) == 0,
          "Contiguous CPU read from Pool B [16..19] mismatched Pool C pages");
    CHECK(std::memcmp(poolB + 40u * kPage64KiB, patterns[2].data(), kPage64KiB) == 0,
          "Pool B [40] mismatched Pool C page 1023");
    CHECK(std::memcmp(poolB + 41u * kPage64KiB, patterns[3].data(), kPage64KiB) == 0,
          "Pool B [41] mismatched Pool C page 1024");

    // Verify Pool A remains completely unmapped.
    {
        MEMORY_BASIC_INFORMATION mbiA{};
        CHECK(VirtualQuery(poolA, &mbiA, sizeof(mbiA)) != 0, "VirtualQuery Pool A failed");
        CHECK(mbiA.State == MEM_RESERVE && mbiA.RegionSize == kPoolABBytes,
              "Pool A must remain completely unmapped");
    }

    // Verify true zero-copy physical aliasing: writes to Pool C immediately appear in Pool B.
    std::vector<uint8_t> delta(256u, 0x5Au);
    for (size_t i = 0; i < delta.size(); ++i) delta[i] = static_cast<uint8_t>(0xA0u + (i & 0x3Fu));
    CHECK(writePages(&pfns[5u], 1u, 0x2300u, delta.data(), delta.size()),
          "Live mutation of Pool C page 5 failed");
    std::memcpy(patterns[0].data() + 0x2300u, delta.data(), delta.size());
    CHECK(std::memcmp(poolB + 17u * kPage64KiB + 0x2300u, delta.data(), delta.size()) == 0,
          "Pool B did not observe live shared-section mutation from Pool C");

    // Verify XMemCompatTranslateAliasAddress returns the mapped Pool B VA directly as readable,
    // even if Pool A maps a different physical page at the same pool-relative offset.
    {
        const UINT64 probePoolB = poolBVa + 16u * kPage64KiB + 0x456u;
        CHECK(xlatAlias(probePoolB) == probePoolB,
              "TranslateAlias should return mapped Pool B VA directly when Pool A is unmapped");
        CHECK(api.XMemMapPhysicalPages(poolA + 16u * kPage64KiB, 1u, &pfns[1087u]),
              "Temporary Pool A map failed");
        const UINT64 resolved = xlatAlias(probePoolB);
        CHECK(resolved == probePoolB,
              "TranslateAlias must return directly-mapped Pool B VA rather than Pool A");
        CHECK(std::memcmp(reinterpret_cast<const void*>(static_cast<uintptr_t>(resolved)),
                          patterns[4].data() + 0x456u, 64u) == 0,
              "Direct Pool B VA read mismatched after TranslateAlias");
        CHECK(api.XMemMapPhysicalPages(poolA + 16u * kPage64KiB, 1u, nullptr),
              "Temporary Pool A unmap failed");
        MEMORY_BASIC_INFORMATION mbiA{};
        CHECK(VirtualQuery(poolA, &mbiA, sizeof(mbiA)) != 0 &&
              mbiA.State == MEM_RESERVE && mbiA.RegionSize == kPoolABBytes,
              "Pool A did not return to clean unmapped placeholder");
    }

    // 2. Idempotent remap of identical page + overwrite/remap of an already-mapped page cleanly.
    {
        const ScarlettVmMappingOp sameOp = {1u, 5u, 1u};
        const ScarlettVmRange sameRange = {poolBVa + 17u * kPage64KiB, 1u, 0u, &sameOp};
        CHECK(updateGpuMap(1u, &sameRange, poolCVa, static_cast<UINT32>(kPoolCPages),
                           &mappedCount, &unmappedCount) &&
              mappedCount == 1u && unmappedCount == 0u,
              "Idempotent remap of Pool B [17] failed");
        CHECK(std::memcmp(poolB + 17u * kPage64KiB, patterns[0].data(), kPage64KiB) == 0,
              "Idempotent remap altered Pool B [17] contents");

        const ScarlettVmMappingOp overwriteOp = {1u, 1087u, 1u};
        const ScarlettVmRange overwriteRange = {poolBVa + 17u * kPage64KiB, 1u, 0u, &overwriteOp};
        CHECK(updateGpuMap(1u, &overwriteRange, poolCVa, static_cast<UINT32>(kPoolCPages),
                           &mappedCount, &unmappedCount) &&
              mappedCount == 1u && unmappedCount == 0u,
              "Overwrite remap of Pool B [17] failed");
        CHECK(std::memcmp(poolB + 17u * kPage64KiB, patterns[5].data(), kPage64KiB) == 0,
              "Overwrite remap of Pool B [17] did not switch to Pool C page 1087");
        CHECK(std::memcmp(poolB + 16u * kPage64KiB, patterns[4].data(), kPage64KiB) == 0,
              "Overwrite remap disturbed left neighbor Pool B [16]");
        CHECK(std::memcmp(poolB + 18u * kPage64KiB, patterns[3].data(), kPage64KiB) == 0,
              "Overwrite remap disturbed right neighbor Pool B [18]");
    }

    // 3. Unmap middle page via op=2 without disturbing neighbors, verify placeholder preserved,
    //    re-unmap safely as no-op, and re-map cleanly.
    {
        const ScarlettVmMappingOp unmapMid = {2u, 0u, 1u};
        const ScarlettVmRange unmapRange = {poolBVa + 17u * kPage64KiB, 1u, 0u, &unmapMid};
        CHECK(updateGpuMap(1u, &unmapRange, poolCVa, static_cast<UINT32>(kPoolCPages),
                           &mappedCount, &unmappedCount) &&
              mappedCount == 0u && unmappedCount == 1u,
              "Middle-page UNMAP failed");

        MEMORY_BASIC_INFORMATION mbiMid{};
        CHECK(api.XMemVirtualQuery(poolB + 17u * kPage64KiB, &mbiMid, sizeof(mbiMid)) != 0,
              "XMemVirtualQuery unmapped middle page failed");
        CHECK(mbiMid.State == MEM_RESERVE && mbiMid.RegionSize == kPage64KiB,
              "Unmapped middle page should be preserved as a 64 KiB MEM_RESERVE placeholder");

        // Neighbors must remain mapped and intact.
        CHECK(std::memcmp(poolB + 16u * kPage64KiB, patterns[4].data(), kPage64KiB) == 0,
              "Middle UNMAP disturbed left neighbor Pool B [16]");
        CHECK(std::memcmp(poolB + 18u * kPage64KiB, patterns[3].data(), kPage64KiB) == 0,
              "Middle UNMAP disturbed right neighbor Pool B [18]");
        CHECK(std::memcmp(poolB + 19u * kPage64KiB, patterns[1].data(), kPage64KiB) == 0,
              "Middle UNMAP disturbed neighbor Pool B [19]");

        // Pure UNMAP on an already-unmapped slot with SrcPoolBaseVa=0 must succeed as a safe no-op.
        CHECK(updateGpuMap(1u, &unmapRange, 0ull, 0u, &mappedCount, &unmappedCount) &&
              mappedCount == 0u && unmappedCount == 1u,
              "Idempotent pure UNMAP failed");

        // Re-map the freed middle slot cleanly.
        const ScarlettVmMappingOp remapMid = {1u, 19u, 1u};
        const ScarlettVmRange remapRange = {poolBVa + 17u * kPage64KiB, 1u, 0u, &remapMid};
        CHECK(updateGpuMap(1u, &remapRange, poolCVa, static_cast<UINT32>(kPoolCPages),
                           &mappedCount, &unmappedCount) &&
              mappedCount == 1u && unmappedCount == 0u,
              "Re-mapping previously unmapped middle slot failed");
        CHECK(std::memcmp(poolB + 17u * kPage64KiB, patterns[1].data(), kPage64KiB) == 0,
              "Re-mapped middle slot content mismatch");

        // Cleanly unmap all 6 mapped Pool B pages in one batch and confirm full coalescing.
        const ScarlettVmMappingOp clearOp0 = {2u, 0u, 4u};
        const ScarlettVmMappingOp clearOp1 = {2u, 0u, 2u};
        const ScarlettVmRange clearRanges[] = {
            {poolBVa + 16u * kPage64KiB, 1u, 0u, &clearOp0},
            {poolBVa + 40u * kPage64KiB, 1u, 0u, &clearOp1},
        };
        CHECK(updateGpuMap(2u, clearRanges, poolCVa, static_cast<UINT32>(kPoolCPages),
                           &mappedCount, &unmappedCount) &&
              mappedCount == 0u && unmappedCount == 6u,
              "Batch clear UNMAP failed");

        MEMORY_BASIC_INFORMATION mbiB{};
        CHECK(VirtualQuery(poolB, &mbiB, sizeof(mbiB)) != 0, "VirtualQuery coalesced Pool B failed");
        CHECK(mbiB.State == MEM_RESERVE && mbiB.RegionSize == kPoolABBytes,
              "Pool B placeholders did not coalesce cleanly back to 24 MiB");
    }

    // 4. Verify ZERO extra private commit charge when mapping 128 pages (8 MiB) into Pool B.
    {
        constexpr UINT32 kCommitPages = 128u;
        std::vector<ScarlettVmMappingOp> ops(kCommitPages);
        for (UINT32 i = 0; i < kCommitPages; ++i) {
            ops[i] = ScarlettVmMappingOp{1u, (i * 7u) % static_cast<UINT32>(kPoolCPages), 1u};
        }
        const ScarlettVmRange bulkRange = {poolBVa, kCommitPages, 0u, ops.data()};
        PROCESS_MEMORY_COUNTERS_EX pmcBefore{};
        pmcBefore.cb = sizeof(pmcBefore);
        PROCESS_MEMORY_COUNTERS_EX pmcAfter{};
        pmcAfter.cb = sizeof(pmcAfter);
        const BOOL gotBefore = K32GetProcessMemoryInfo(
            GetCurrentProcess(), reinterpret_cast<PPROCESS_MEMORY_COUNTERS>(&pmcBefore), sizeof(pmcBefore));
        CHECK(updateGpuMap(1u, &bulkRange, poolCVa, static_cast<UINT32>(kPoolCPages),
                           &mappedCount, &unmappedCount) &&
              mappedCount == kCommitPages && unmappedCount == 0u,
              "8 MiB Pool B commit-charge mapping failed");
        const BOOL gotAfter = K32GetProcessMemoryInfo(
            GetCurrentProcess(), reinterpret_cast<PPROCESS_MEMORY_COUNTERS>(&pmcAfter), sizeof(pmcAfter));
        if (gotBefore && gotAfter && pmcAfter.PrivateUsage > pmcBefore.PrivateUsage) {
            const SIZE_T deltaPriv = pmcAfter.PrivateUsage - pmcBefore.PrivateUsage;
            CHECK(deltaPriv < 2u * 1024u * 1024u,
                  "Mapping 8 MiB of Pool C into Pool B unexpectedly increased PrivateUsage");
        }
        const ScarlettVmMappingOp unmapBulk = {2u, 0u, kCommitPages};
        const ScarlettVmRange unmapBulkRange = {poolBVa, 1u, 0u, &unmapBulk};
        CHECK(updateGpuMap(1u, &unmapBulkRange, poolCVa, static_cast<UINT32>(kPoolCPages),
                           &mappedCount, &unmappedCount) &&
              unmappedCount == kCommitPages,
              "8 MiB Pool B cleanup UNMAP failed");
    }

    // 5. Parameter validation & SEH fault safety (malformed title pointers must never crash).
    {
        mappedCount = 77u;
        unmappedCount = 88u;
        CHECK(updateGpuMap(0u, nullptr, 0ull, 0u, &mappedCount, &unmappedCount) &&
              mappedCount == 0u && unmappedCount == 0u,
              "NumRanges==0 should succeed and zero outputs");

        SetLastError(ERROR_SUCCESS);
        CHECK(!updateGpuMap(1u, nullptr, poolCVa, static_cast<UINT32>(kPoolCPages), nullptr, nullptr) &&
              GetLastError() == ERROR_INVALID_PARAMETER,
              "Null Ranges with NumRanges==1 must fail with ERROR_INVALID_PARAMETER");

        SetLastError(ERROR_SUCCESS);
        CHECK(!updateGpuMap(1u, reinterpret_cast<const void*>(uintptr_t{0x1000u}),
                            poolCVa, static_cast<UINT32>(kPoolCPages), &mappedCount, &unmappedCount) &&
              GetLastError() == ERROR_NOACCESS,
              "Bad Ranges pointer must be caught by SEH with ERROR_NOACCESS");

        const ScarlettVmRange badOpsRange = {
            poolBVa, 1u, 0u, reinterpret_cast<const ScarlettVmMappingOp*>(uintptr_t{0x2000u})
        };
        SetLastError(ERROR_SUCCESS);
        CHECK(!updateGpuMap(1u, &badOpsRange, poolCVa, static_cast<UINT32>(kPoolCPages),
                            &mappedCount, &unmappedCount) &&
              GetLastError() == ERROR_NOACCESS,
              "Bad pOps pointer must be caught by SEH with ERROR_NOACCESS");

        const ScarlettVmMappingOp okOp = {1u, 5u, 1u};
        const ScarlettVmRange unalignedRange = {poolBVa + 0x1000u, 1u, 0u, &okOp};
        CHECK(!updateGpuMap(1u, &unalignedRange, poolCVa, static_cast<UINT32>(kPoolCPages), nullptr, nullptr),
              "Unaligned dstGpuVa must fail");

        const ScarlettVmRange nonPhRange = {reinterpret_cast<uintptr_t>(plainReserve), 1u, 0u, &okOp};
        CHECK(!updateGpuMap(1u, &nonPhRange, poolCVa, static_cast<UINT32>(kPoolCPages), nullptr, nullptr),
              "Non-placeholder dstGpuVa must fail");

        const ScarlettVmMappingOp oobOps[] = {{1u, 5u, 1u}, {1u, static_cast<UINT32>(kPoolCPages), 1u}};
        const ScarlettVmRange oobRange = {poolBVa, 2u, 0u, oobOps};
        CHECK(!updateGpuMap(1u, &oobRange, poolCVa, static_cast<UINT32>(kPoolCPages), nullptr, nullptr),
              "Out-of-bounds srcPageIndex must fail");
        // Upfront validation must have prevented slot 0 from being partially mapped.
        MEMORY_BASIC_INFORMATION mbiCheck{};
        CHECK(VirtualQuery(poolB, &mbiCheck, sizeof(mbiCheck)) != 0 &&
              mbiCheck.State == MEM_RESERVE && mbiCheck.RegionSize == kPoolABBytes,
              "Failed OOB batch must not leave partial Pool B mappings");

        const ScarlettVmMappingOp badOpcode = {99u, 0u, 1u};
        const ScarlettVmRange badOpcodeRange = {poolBVa, 1u, 0u, &badOpcode};
        CHECK(!updateGpuMap(1u, &badOpcodeRange, poolCVa, static_cast<UINT32>(kPoolCPages), nullptr, nullptr),
              "Unknown mapping opcode must fail");
    }

    // Final Pool A check: still completely unmapped.
    {
        MEMORY_BASIC_INFORMATION mbiA{};
        CHECK(VirtualQuery(poolA, &mbiA, sizeof(mbiA)) != 0 &&
              mbiA.State == MEM_RESERVE && mbiA.RegionSize == kPoolABBytes,
              "Pool A must stay unmapped at end of Pool B GPU page-table test");
    }

    std::puts("PASS: XMemCompatUpdateGpuPageMappings (Pool B GPU page-table map/remap/unmap + 64 MiB chunk boundary + SEH)");
    return true;
}

bool TestCompatUpdateGpuPageMappingsCoalescing(HMODULE xmem, const XMemExports& api) {
    struct ScarlettVmMappingOp {
        UINT32 op;
        UINT32 srcPageIndex;
        UINT32 numPages;
    };
    struct ScarlettVmRange {
        UINT64 dstGpuVa;
        UINT32 numOps;
        UINT32 reserved;
        const ScarlettVmMappingOp* pOps;
    };

    using UpdateGpuMapFn = BOOL(WINAPI*)(UINT32, const void*, UINT64, UINT32, UINT64*, UINT64*);
    using WritePagesFn = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, const void*, SIZE_T);
    using ReadPagesFn = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, void*, SIZE_T);
    using QueryUmaRangeFn = DWORD(WINAPI*)(UINT64, SIZE_T, UINT64*);
    using GetMapGenFn = UINT64(WINAPI*)();

    UpdateGpuMapFn updateGpuMap = nullptr;
    WritePagesFn writePages = nullptr;
    ReadPagesFn readPages = nullptr;
    QueryUmaRangeFn queryUma = nullptr;
    GetMapGenFn getGen = nullptr;
    CHECK(ResolveSymbol(xmem, "XMemCompatUpdateGpuPageMappings", updateGpuMap),
          "missing XMemCompatUpdateGpuPageMappings");
    CHECK(ResolveSymbol(xmem, "XMemCompatWritePhysicalPages", writePages),
          "missing XMemCompatWritePhysicalPages");
    CHECK(ResolveSymbol(xmem, "XMemCompatReadPhysicalPages", readPages),
          "missing XMemCompatReadPhysicalPages");
    CHECK(ResolveSymbol(xmem, "XMemCompatQueryUmaRange", queryUma),
          "missing XMemCompatQueryUmaRange");
    CHECK(ResolveSymbol(xmem, "XMemCompatGetMappingGeneration", getGen),
          "missing XMemCompatGetMappingGeneration");

    constexpr ULONG_PTR kPoolBPages = 128u; // 8 MiB
    constexpr SIZE_T kPoolBBytes = static_cast<SIZE_T>(kPoolBPages) * kPage64KiB;
    constexpr ULONG_PTR kSecAPages = 64u;   // Section A: Pool C indices [0..63]
    constexpr ULONG_PTR kSecBPages = 16u;   // Section B: Pool C indices [64..79] (distinct backing section)
    constexpr ULONG_PTR kPoolCPages = kSecAPages + kSecBPages;
    constexpr SIZE_T kPoolCBytes = static_cast<SIZE_T>(kPoolCPages) * kPage64KiB;

    auto* poolB = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPoolBBytes, MEM_RESERVE | kXboxMem64kPages, 0x03u));
    auto* poolC = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPoolCBytes, MEM_RESERVE | kXboxMem64kPages, 0x21u));

    std::vector<ULONG_PTR> pfnsA(kSecAPages, 0u);
    std::vector<ULONG_PTR> pfnsB(kSecBPages, 0u);
    ULONG_PTR allocA = kSecAPages;
    ULONG_PTR allocB = kSecBPages;
    bool hasPhysA = false;
    bool hasPhysB = false;
    bool poolCMapped = false;

    struct Cleanup {
        const XMemExports& api;
        uint8_t*& poolB;
        uint8_t*& poolC;
        std::vector<ULONG_PTR>& pfnsA;
        std::vector<ULONG_PTR>& pfnsB;
        bool& hasPhysA;
        bool& hasPhysB;
        bool& poolCMapped;
        ~Cleanup() {
            if (poolB) {
                api.XMemMapPhysicalPages(poolB, kPoolBPages, nullptr);
                VirtualFree(poolB, 0, MEM_RELEASE);
            }
            if (poolCMapped && poolC) {
                api.XMemMapPhysicalPages(poolC, kPoolCPages, nullptr);
            }
            if (poolC) {
                VirtualFree(poolC, 0, MEM_RELEASE);
            }
            if (hasPhysB) {
                api.XMemFreePhysicalPages(kSecBPages, pfnsB.data());
            }
            if (hasPhysA) {
                api.XMemFreePhysicalPages(kSecAPages, pfnsA.data());
            }
        }
    } cleanup{api, poolB, poolC, pfnsA, pfnsB, hasPhysA, hasPhysB, poolCMapped};

    CHECK(poolB != nullptr && poolC != nullptr, "Failed to allocate Pool B / Pool C for coalescing test");
    CHECK(api.XMemAllocatePhysicalPages(0x380u, &allocA, pfnsA.data()) && allocA == kSecAPages,
          "Failed to allocate Section A physical pages");
    hasPhysA = true;
    CHECK(api.XMemAllocatePhysicalPages(0x380u, &allocB, pfnsB.data()) && allocB == kSecBPages,
          "Failed to allocate Section B physical pages");
    hasPhysB = true;

    CHECK(api.XMemMapPhysicalPages(poolC, kSecAPages, pfnsA.data()),
          "Failed to map Section A into Pool C");
    CHECK(api.XMemMapPhysicalPages(poolC + kSecAPages * kPage64KiB, kSecBPages, pfnsB.data()),
          "Failed to map Section B into Pool C");
    poolCMapped = true;

    std::vector<ULONG_PTR> allPfns;
    allPfns.reserve(kPoolCPages);
    allPfns.insert(allPfns.end(), pfnsA.begin(), pfnsA.end());
    allPfns.insert(allPfns.end(), pfnsB.begin(), pfnsB.end());

    const auto fillPattern = [](UINT32 pageIdx, uint8_t generation, std::vector<uint8_t>& out) {
        out.resize(kPage64KiB);
        for (SIZE_T i = 0; i < kPage64KiB; ++i) {
            out[i] = static_cast<uint8_t>(((pageIdx * 43u) ^ (i * 19u) ^ (generation * 7u) ^ 0xA5u) & 0xFFu);
        }
        const uint64_t hdr = (static_cast<uint64_t>(pageIdx) << 32u) |
                             (static_cast<uint64_t>(generation) << 16u) | 0xC0A1u;
        std::memcpy(out.data(), &hdr, sizeof(hdr));
    };

    std::vector<std::vector<uint8_t>> pageData(kPoolCPages);
    for (UINT32 p = 0u; p < static_cast<UINT32>(kPoolCPages); ++p) {
        fillPattern(p, 1u, pageData[p]);
        CHECK(writePages(&allPfns[p], 1u, 0u, pageData[p].data(), kPage64KiB),
              "Initial XMemCompatWritePhysicalPages failed");
    }

    const UINT64 poolBVa = reinterpret_cast<uintptr_t>(poolB);
    const UINT64 poolCVa = reinterpret_cast<uintptr_t>(poolC);
    UINT64 mappedCount = 0ull;
    UINT64 unmappedCount = 0ull;

    // 1. Contiguous 16-page GPU mapping expressed as 16 individual 1-page MAP ops (streaming pattern)
    //    must coalesce into a single 1 MiB MapViewOfFile3 view.
    {
        std::vector<ScarlettVmMappingOp> ops(16u);
        for (UINT32 i = 0u; i < 16u; ++i) {
            ops[i] = ScarlettVmMappingOp{1u, 8u + i, 1u};
        }
        const ScarlettVmRange range = {poolBVa + 16u * kPage64KiB, 16u, 0u, ops.data()};
        const UINT64 genBefore = getGen();
        CHECK(updateGpuMap(1u, &range, poolCVa, static_cast<UINT32>(kPoolCPages), &mappedCount, &unmappedCount) &&
              mappedCount == 16u && unmappedCount == 0u,
              "16-page contiguous MAP failed");
        CHECK(getGen() > genBefore, "Mapping generation must advance after contiguous 16-page MAP");

        MEMORY_BASIC_INFORMATION mbi{};
        CHECK(VirtualQuery(poolB + 16u * kPage64KiB, &mbi, sizeof(mbi)) != 0,
              "VirtualQuery coalesced 16-page view failed");
        CHECK(mbi.State == MEM_COMMIT && mbi.Type == MEM_MAPPED && mbi.Protect == PAGE_READWRITE &&
              mbi.AllocationBase == poolB + 16u * kPage64KiB && mbi.RegionSize == 16u * kPage64KiB,
              "16 contiguous 1-page MAP ops must coalesce into one 1 MiB MapViewOfFile3 view");

        UINT64 cpuVa = 0ull;
        CHECK(queryUma(poolBVa + 16u * kPage64KiB, 16u * kPage64KiB, &cpuVa) == MEM_COMMIT &&
              cpuVa == poolBVa + 16u * kPage64KiB,
              "XMemCompatQueryUmaRange must report MEM_COMMIT across entire coalesced 16-page view");
        CHECK(queryUma(poolBVa + 15u * kPage64KiB, kPage64KiB, nullptr) == MEM_RESERVE &&
              queryUma(poolBVa + 32u * kPage64KiB, kPage64KiB, nullptr) == MEM_RESERVE,
              "Pages adjacent to coalesced 16-page view must stay MEM_RESERVE");
        for (UINT32 i = 0u; i < 16u; ++i) {
            CHECK(std::memcmp(poolB + (16u + i) * kPage64KiB, pageData[8u + i].data(), kPage64KiB) == 0,
                  "Coalesced 16-page data mismatch");
        }
    }

    // 2. Repeated no-op mapping (both full 16-page range and mid-view 4-page sub-range) must incur
    //    0 kernel remap/unmap syscalls (mapping generation unchanged, single 1 MiB view preserved).
    {
        const UINT64 genStable = getGen();
        const ScarlettVmMappingOp fullNoopOp = {1u, 8u, 16u};
        const ScarlettVmRange fullNoopRange = {poolBVa + 16u * kPage64KiB, 1u, 0u, &fullNoopOp};
        CHECK(updateGpuMap(1u, &fullNoopRange, poolCVa, static_cast<UINT32>(kPoolCPages), &mappedCount, &unmappedCount) &&
              mappedCount == 16u && unmappedCount == 0u,
              "Full 16-page no-op MAP failed");
        CHECK(getGen() == genStable, "Full 16-page no-op MAP must not bump mapping generation");

        const ScarlettVmMappingOp subNoopOps[] = {
            {1u, 12u, 1u}, {1u, 13u, 1u}, {1u, 14u, 1u}, {1u, 15u, 1u},
        };
        const ScarlettVmRange subNoopRange = {poolBVa + 20u * kPage64KiB, 4u, 0u, subNoopOps};
        CHECK(updateGpuMap(1u, &subNoopRange, poolCVa, static_cast<UINT32>(kPoolCPages), &mappedCount, &unmappedCount) &&
              mappedCount == 4u && unmappedCount == 0u,
              "Mid-view 4-page no-op MAP failed");
        CHECK(getGen() == genStable, "Mid-view 4-page no-op MAP must not bump mapping generation");

        MEMORY_BASIC_INFORMATION mbi{};
        CHECK(VirtualQuery(poolB + 16u * kPage64KiB, &mbi, sizeof(mbi)) != 0 &&
              mbi.AllocationBase == poolB + 16u * kPage64KiB && mbi.RegionSize == 16u * kPage64KiB,
              "No-op remaps must keep the 16-page coalesced view intact");
    }

    // 3. Partial overwrite / split in the middle of the 16-page coalesced view:
    //    remap pages [4..7] (slots 20..23) to Pool C pages [32..35] and verify all 16 pages!
    {
        const ScarlettVmMappingOp midOps[] = {
            {1u, 32u, 1u}, {1u, 33u, 1u}, {1u, 34u, 1u}, {1u, 35u, 1u},
        };
        const ScarlettVmRange midRange = {poolBVa + 20u * kPage64KiB, 4u, 0u, midOps};
        const UINT64 genBefore = getGen();
        CHECK(updateGpuMap(1u, &midRange, poolCVa, static_cast<UINT32>(kPoolCPages), &mappedCount, &unmappedCount) &&
              mappedCount == 4u && unmappedCount == 0u,
              "Middle split remap of pages 4..7 failed");
        CHECK(getGen() == genBefore + 1ull,
              "Middle split remap must coalesce internal split+remap bumps into exactly +1 generation");

        MEMORY_BASIC_INFORMATION mbiPrefix{}, mbiMid{}, mbiSuffix{};
        CHECK(VirtualQuery(poolB + 16u * kPage64KiB, &mbiPrefix, sizeof(mbiPrefix)) != 0 &&
              VirtualQuery(poolB + 20u * kPage64KiB, &mbiMid, sizeof(mbiMid)) != 0 &&
              VirtualQuery(poolB + 24u * kPage64KiB, &mbiSuffix, sizeof(mbiSuffix)) != 0,
              "VirtualQuery after middle split failed");
        CHECK(mbiPrefix.AllocationBase == poolB + 16u * kPage64KiB && mbiPrefix.RegionSize == 4u * kPage64KiB,
              "Surviving prefix [0..3] must be a 4-page view");
        CHECK(mbiMid.AllocationBase == poolB + 20u * kPage64KiB && mbiMid.RegionSize == 4u * kPage64KiB,
              "Remapped middle [4..7] must coalesce into a 4-page view");
        CHECK(mbiSuffix.AllocationBase == poolB + 24u * kPage64KiB && mbiSuffix.RegionSize == 8u * kPage64KiB,
              "Surviving suffix [8..15] must be an 8-page view");

        for (UINT32 i = 0u; i < 16u; ++i) {
            const UINT32 expectedSrc = (i >= 4u && i < 8u) ? (32u + (i - 4u)) : (8u + i);
            CHECK(std::memcmp(poolB + (16u + i) * kPage64KiB, pageData[expectedSrc].data(), kPage64KiB) == 0,
                  "Data mismatch after middle split remap of pages 4..7");
        }
        CHECK(queryUma(poolBVa + 16u * kPage64KiB, 16u * kPage64KiB, nullptr) == MEM_COMMIT,
              "UMA bitmap must remain MEM_COMMIT across all 16 pages after middle split remap");

        // Partial UNMAP in the middle of surviving suffix [8..15] (unmap slots 26..27 via two 1-page UNMAP ops).
        const ScarlettVmMappingOp splitUnmapOps[] = {{2u, 0u, 1u}, {2u, 0u, 1u}};
        const ScarlettVmRange splitUnmapRange = {poolBVa + 26u * kPage64KiB, 2u, 0u, splitUnmapOps};
        const UINT64 genBeforeSplitUnmap = getGen();
        CHECK(updateGpuMap(1u, &splitUnmapRange, 0ull, 0u, &mappedCount, &unmappedCount) &&
              mappedCount == 0u && unmappedCount == 2u,
              "Middle partial UNMAP failed");
        CHECK(getGen() == genBeforeSplitUnmap + 1ull,
              "Middle partial UNMAP must advance mapping generation by exactly +1");
        MEMORY_BASIC_INFORMATION mbiHole{};
        CHECK(VirtualQuery(poolB + 26u * kPage64KiB, &mbiHole, sizeof(mbiHole)) != 0 &&
              mbiHole.State == MEM_RESERVE && mbiHole.RegionSize == 2u * kPage64KiB,
              "Middle partial UNMAP must leave a coalesced 128 KiB MEM_RESERVE placeholder");
        CHECK(queryUma(poolBVa + 26u * kPage64KiB, 2u * kPage64KiB, nullptr) == MEM_RESERVE,
              "UMA bitmap must report MEM_RESERVE for unmapped hole [26..27]");
        CHECK(queryUma(poolBVa + 24u * kPage64KiB, 2u * kPage64KiB, nullptr) == MEM_COMMIT &&
              queryUma(poolBVa + 28u * kPage64KiB, 4u * kPage64KiB, nullptr) == MEM_COMMIT,
              "UMA bitmap must preserve MEM_COMMIT for suffix neighbors around hole");
        for (UINT32 i : {8u, 9u, 12u, 13u, 14u, 15u}) {
            CHECK(std::memcmp(poolB + (16u + i) * kPage64KiB, pageData[8u + i].data(), kPage64KiB) == 0,
                  "Suffix neighbor data corrupted after middle partial UNMAP");
        }

        // Re-map full [16..31] with a fresh contiguous 16-page run [40..55] over fragmented views + hole
        // via two adjacent ScarlettVmRanges (8 + 8) to also verify cross-range coalescing.
        const ScarlettVmMappingOp rA = {1u, 40u, 8u};
        const ScarlettVmMappingOp rB = {1u, 48u, 8u};
        const ScarlettVmRange adjRanges[] = {
            {poolBVa + 16u * kPage64KiB, 1u, 0u, &rA},
            {poolBVa + 24u * kPage64KiB, 1u, 0u, &rB},
        };
        CHECK(updateGpuMap(2u, adjRanges, poolCVa, static_cast<UINT32>(kPoolCPages), &mappedCount, &unmappedCount) &&
              mappedCount == 16u && unmappedCount == 0u,
              "Overlapping overwrite across fragmented sub-views + hole failed");
        MEMORY_BASIC_INFORMATION mbiMerged{};
        CHECK(VirtualQuery(poolB + 16u * kPage64KiB, &mbiMerged, sizeof(mbiMerged)) != 0 &&
              mbiMerged.AllocationBase == poolB + 16u * kPage64KiB &&
              mbiMerged.RegionSize == 16u * kPage64KiB,
              "Adjacent ranges overwriting fragmented sub-views should re-coalesce into one 1 MiB view");
        for (UINT32 i = 0u; i < 16u; ++i) {
            CHECK(std::memcmp(poolB + (16u + i) * kPage64KiB, pageData[40u + i].data(), kPage64KiB) == 0,
                  "Re-coalesced 16-page overwrite data mismatch");
        }
    }

    // 4. Backing-section boundary: Pool C [62..65] crosses Section A (62,63) -> Section B (64,65).
    //    Must coalesce into TWO 128 KiB views (never across distinct SectionBlocks).
    {
        const ScarlettVmMappingOp crossSecOp = {1u, 62u, 4u};
        const ScarlettVmRange crossSecRange = {poolBVa + 64u * kPage64KiB, 1u, 0u, &crossSecOp};
        CHECK(updateGpuMap(1u, &crossSecRange, poolCVa, static_cast<UINT32>(kPoolCPages), &mappedCount, &unmappedCount) &&
              mappedCount == 4u && unmappedCount == 0u,
              "Cross-section MAP failed");
        MEMORY_BASIC_INFORMATION mbiA{}, mbiB{};
        CHECK(VirtualQuery(poolB + 64u * kPage64KiB, &mbiA, sizeof(mbiA)) != 0 &&
              VirtualQuery(poolB + 66u * kPage64KiB, &mbiB, sizeof(mbiB)) != 0,
              "VirtualQuery cross-section views failed");
        CHECK(mbiA.AllocationBase == poolB + 64u * kPage64KiB && mbiA.RegionSize == 2u * kPage64KiB &&
              mbiB.AllocationBase == poolB + 66u * kPage64KiB && mbiB.RegionSize == 2u * kPage64KiB,
              "Cross-section MAP must split cleanly into two 128 KiB views at SectionBlock boundary");
        for (UINT32 i = 0u; i < 4u; ++i) {
            CHECK(std::memcmp(poolB + (64u + i) * kPage64KiB, pageData[62u + i].data(), kPage64KiB) == 0,
                  "Cross-section mapped data mismatch");
        }
    }

    // 5. Non-contiguous scattered PFNs (and mixed isolated + contiguous sub-runs).
    {
        const UINT32 scatteredSrc[16] = {
            59u, 3u, 42u, 43u, 11u, 70u, 71u, 72u, 0u, 63u, 64u, 27u, 19u, 18u, 55u, 79u
        };
        ScarlettVmMappingOp scatOps[16]{};
        for (UINT32 i = 0u; i < 16u; ++i) {
            scatOps[i] = ScarlettVmMappingOp{1u, scatteredSrc[i], 1u};
        }
        const ScarlettVmRange scatRange = {poolBVa + 80u * kPage64KiB, 16u, 0u, scatOps};
        const UINT64 genBeforeScat = getGen();
        CHECK(updateGpuMap(1u, &scatRange, poolCVa, static_cast<UINT32>(kPoolCPages), &mappedCount, &unmappedCount) &&
              mappedCount == 16u && unmappedCount == 0u,
              "Scattered PFN MAP failed");
        CHECK(getGen() == genBeforeScat + 1ull,
              "Multi-view scattered MAP batch must bump mapping generation exactly once");

        // Check isolated pages stay 64 KiB, [2..3] coalesces to 128 KiB, [5..7] coalesces to 192 KiB,
        // and [9..10] (63 -> 64 across Section A/B) stays two separate 64 KiB views.
        MEMORY_BASIC_INFORMATION mbi{};
        CHECK(VirtualQuery(poolB + 80u * kPage64KiB, &mbi, sizeof(mbi)) != 0 && mbi.RegionSize == kPage64KiB,
              "Isolated scattered page [0] must be 64 KiB");
        CHECK(VirtualQuery(poolB + 82u * kPage64KiB, &mbi, sizeof(mbi)) != 0 && mbi.RegionSize == 2u * kPage64KiB,
              "Contiguous sub-run [2..3] inside scattered batch must coalesce to 128 KiB");
        CHECK(VirtualQuery(poolB + 85u * kPage64KiB, &mbi, sizeof(mbi)) != 0 && mbi.RegionSize == 3u * kPage64KiB,
              "Contiguous sub-run [5..7] inside scattered batch must coalesce to 192 KiB");
        CHECK(VirtualQuery(poolB + 89u * kPage64KiB, &mbi, sizeof(mbi)) != 0 && mbi.RegionSize == kPage64KiB &&
              VirtualQuery(poolB + 90u * kPage64KiB, &mbi, sizeof(mbi)) != 0 && mbi.RegionSize == kPage64KiB,
              "Cross-section scattered pair 63/64 must remain independent 64 KiB views");
        for (UINT32 i = 0u; i < 16u; ++i) {
            CHECK(std::memcmp(poolB + (80u + i) * kPage64KiB, pageData[scatteredSrc[i]].data(), kPage64KiB) == 0,
                  "Scattered PFN data mismatch");
        }
    }

    // Clean unmap everything before concurrency stress test.
    {
        const ScarlettVmMappingOp clearAll = {2u, 0u, static_cast<UINT32>(kPoolBPages)};
        const ScarlettVmRange clearRange = {poolBVa, 1u, 0u, &clearAll};
        CHECK(updateGpuMap(1u, &clearRange, 0ull, 0u, &mappedCount, &unmappedCount) &&
              unmappedCount == kPoolBPages,
              "Full Pool B cleanup UNMAP failed");
        MEMORY_BASIC_INFORMATION mbiB{};
        CHECK(VirtualQuery(poolB, &mbiB, sizeof(mbiB)) != 0 &&
              mbiB.State == MEM_RESERVE && mbiB.RegionSize == kPoolBBytes,
              "Pool B must coalesce cleanly back to a single MEM_RESERVE placeholder");
    }

    // 5b. Out-of-order range coalescing, pure no-op unmap 0-bump, same-VA last-writer-wins,
    //     and single-bump-per-batch epoch coalescing.
    {
        // Pure no-op UNMAP of multiple already-unmapped ranges must NOT advance mapping generation.
        const UINT64 genBeforeNoopUnmap = getGen();
        const ScarlettVmMappingOp u1 = {2u, 0u, 4u};
        const ScarlettVmMappingOp u2 = {2u, 0u, 8u};
        const ScarlettVmRange noopUnmapRanges[] = {
            {poolBVa + 48u * kPage64KiB, 1u, 0u, &u1},
            {poolBVa + 8u * kPage64KiB, 1u, 0u, &u2},
        };
        CHECK(updateGpuMap(2u, noopUnmapRanges, 0ull, 0u, &mappedCount, &unmappedCount) &&
              mappedCount == 0u && unmappedCount == 12u,
              "Multi-range pure no-op UNMAP failed");
        CHECK(getGen() == genBeforeNoopUnmap,
              "Pure no-op UNMAP of already-unmapped ranges must not bump mapping generation");

        // Out-of-order 8 ranges mapping contiguous Pool C [10..17] in reverse VA order into Pool B [40..47]
        // must coalesce into ONE single 512 KiB view and bump mapping generation by exactly +1.
        ScarlettVmMappingOp revMapOps[8]{};
        ScarlettVmRange revMapRanges[8]{};
        for (UINT32 i = 0u; i < 8u; ++i) {
            const UINT32 slot = 7u - i;
            revMapOps[i] = ScarlettVmMappingOp{1u, 10u + slot, 1u};
            revMapRanges[i] = ScarlettVmRange{poolBVa + (40u + slot) * kPage64KiB, 1u, 0u, &revMapOps[i]};
        }
        const UINT64 genBeforeRevMap = getGen();
        CHECK(updateGpuMap(8u, revMapRanges, poolCVa, static_cast<UINT32>(kPoolCPages), &mappedCount, &unmappedCount) &&
              mappedCount == 8u && unmappedCount == 0u,
              "Out-of-order reverse MAP batch failed");
        CHECK(getGen() == genBeforeRevMap + 1ull,
              "Out-of-order reverse MAP batch must bump mapping generation by exactly +1");
        MEMORY_BASIC_INFORMATION mbiRev{};
        CHECK(VirtualQuery(poolB + 40u * kPage64KiB, &mbiRev, sizeof(mbiRev)) != 0 &&
              mbiRev.State == MEM_COMMIT && mbiRev.AllocationBase == poolB + 40u * kPage64KiB &&
              mbiRev.RegionSize == 8u * kPage64KiB,
              "Out-of-order reverse MAP ranges must coalesce into one 512 KiB view");
        for (UINT32 i = 0u; i < 8u; ++i) {
            CHECK(std::memcmp(poolB + (40u + i) * kPage64KiB, pageData[10u + i].data(), kPage64KiB) == 0,
                  "Out-of-order coalesced MAP data mismatch");
        }

        // Same-VA overlap in one batch: UNMAP [40..47] followed by identical MAP [40..47] -> net no-op (+0 gen)!
        const ScarlettVmMappingOp overlapUnmap = {2u, 0u, 8u};
        const ScarlettVmMappingOp overlapSameMap = {1u, 10u, 8u};
        const ScarlettVmRange overlapNoopRanges[] = {
            {poolBVa + 40u * kPage64KiB, 1u, 0u, &overlapUnmap},
            {poolBVa + 40u * kPage64KiB, 1u, 0u, &overlapSameMap},
        };
        const UINT64 genBeforeOverlapNoop = getGen();
        CHECK(updateGpuMap(2u, overlapNoopRanges, poolCVa, static_cast<UINT32>(kPoolCPages), &mappedCount, &unmappedCount) &&
              mappedCount == 8u && unmappedCount == 8u,
              "Same-VA UNMAP+identical-MAP overlap batch failed");
        CHECK(getGen() == genBeforeOverlapNoop,
              "Same-VA UNMAP followed by identical MAP must collapse to 0 generation bumps");

        // Same-VA overwrite (MAP pfnA then MAP pfnB) + out-of-order reverse UNMAP of [40..47] in separate steps:
        // first verify mixed multi-range batch (map [96..99] + map [104..107] + reverse unmap [40..47]) bumps gen ONCE.
        const ScarlettVmMappingOp map96 = {1u, 20u, 4u};
        const ScarlettVmMappingOp map104 = {1u, 30u, 4u};
        ScarlettVmMappingOp revUnmapOps[8]{};
        ScarlettVmRange mixedRanges[10]{};
        mixedRanges[0] = ScarlettVmRange{poolBVa + 96u * kPage64KiB, 1u, 0u, &map96};
        for (UINT32 i = 0u; i < 8u; ++i) {
            const UINT32 slot = 7u - i;
            revUnmapOps[i] = ScarlettVmMappingOp{2u, 0u, 1u};
            mixedRanges[1u + i] = ScarlettVmRange{poolBVa + (40u + slot) * kPage64KiB, 1u, 0u, &revUnmapOps[i]};
        }
        mixedRanges[9] = ScarlettVmRange{poolBVa + 104u * kPage64KiB, 1u, 0u, &map104};
        const UINT64 genBeforeMixed = getGen();
        CHECK(updateGpuMap(10u, mixedRanges, poolCVa, static_cast<UINT32>(kPoolCPages), &mappedCount, &unmappedCount) &&
              mappedCount == 8u && unmappedCount == 8u,
              "Mixed multi-range MAP + reverse-UNMAP batch failed");
        CHECK(getGen() == genBeforeMixed + 1ull,
              "Mixed batch with multiple views and unmaps must bump mapping generation by exactly +1");
        CHECK(queryUma(poolBVa + 40u * kPage64KiB, 8u * kPage64KiB, nullptr) == MEM_RESERVE &&
              queryUma(poolBVa + 96u * kPage64KiB, 4u * kPage64KiB, nullptr) == MEM_COMMIT &&
              queryUma(poolBVa + 104u * kPage64KiB, 4u * kPage64KiB, nullptr) == MEM_COMMIT,
              "Mixed batch UMA state mismatch");

        // Clean up [96..107] before section 6 stress test.
        const ScarlettVmMappingOp cleanTail = {2u, 0u, 16u};
        const ScarlettVmRange cleanTailRange = {poolBVa + 96u * kPage64KiB, 1u, 0u, &cleanTail};
        const UINT64 genBeforeCleanTail = getGen();
        CHECK(updateGpuMap(1u, &cleanTailRange, 0ull, 0u, &mappedCount, &unmappedCount) &&
              unmappedCount == 16u,
              "Cleanup UNMAP after 5b failed");
        CHECK(getGen() == genBeforeCleanTail + 1ull,
              "Cleanup UNMAP of 2 disjoint views must bump mapping generation by exactly +1");
    }

    // 6. Concurrent XMemCompatWritePhysicalPages + XMemCompatUpdateGpuPageMappings +
    //    lock-free XMemCompatQueryUmaRange + surviving-prefix CPU read stress test.
    {
        // Pre-map slots [0..15] -> Pool C [0..15] so surviving prefix [0..3] stays readable across splits.
        const ScarlettVmMappingOp initOp = {1u, 0u, 16u};
        const ScarlettVmRange initRange = {poolBVa, 1u, 0u, &initOp};
        CHECK(updateGpuMap(1u, &initRange, poolCVa, static_cast<UINT32>(kPoolCPages), &mappedCount, &unmappedCount),
              "Stress test initial 16-page MAP failed");

        std::atomic<bool> stop{false};
        std::atomic<bool> workerFailed{false};
        std::atomic<uint64_t> writeOpsCompleted{0ull};

        // 4 concurrent decompression-style writers calling XMemCompatWritePhysicalPages into disjoint Pool C pages.
        std::vector<std::thread> writers;
        for (UINT32 tid = 0u; tid < 4u; ++tid) {
            writers.emplace_back([&, tid]() {
                std::vector<uint8_t> buf(4096u);
                UINT32 iter = 0u;
                while (!stop.load(std::memory_order_relaxed)) {
                    // Write to Pool C pages [16 + tid*8 .. 16 + tid*8 + 7] (disjoint per thread).
                    const UINT32 srcIdx = 16u + tid * 8u + (iter & 7u);
                    const uint64_t stamp = (static_cast<uint64_t>(tid) << 56u) |
                                           (static_cast<uint64_t>(srcIdx) << 32u) |
                                           static_cast<uint64_t>(iter + 1u);
                    std::memset(buf.data(), static_cast<int>((tid * 37u + iter) & 0xFFu), buf.size());
                    std::memcpy(buf.data(), &stamp, sizeof(stamp));
                    const UINT16 pageOff = static_cast<UINT16>((iter * 4096u) & 0xF000u);
                    if (!writePages(&allPfns[srcIdx], 1u, pageOff, buf.data(), buf.size())) {
                        workerFailed.store(true, std::memory_order_release);
                        return;
                    }
                    writeOpsCompleted.fetch_add(1ull, std::memory_order_relaxed);
                    ++iter;
                }
            });
        }

        // Concurrent lock-free UMA bitmap + monotonic generation reader.
        std::thread umaReader([&]() {
            UINT64 lastGen = getGen();
            while (!stop.load(std::memory_order_relaxed)) {
                const UINT64 curGen = getGen();
                if (curGen < lastGen) {
                    workerFailed.store(true, std::memory_order_release);
                    return;
                }
                lastGen = curGen;
                UINT64 cpuVa = 0ull;
                const DWORD st = queryUma(poolBVa + 5u * kPage64KiB + 0x200u, 0x400u, &cpuVa);
                if (st != MEM_COMMIT && st != MEM_RESERVE) {
                    workerFailed.store(true, std::memory_order_release);
                    return;
                }
                if (st == MEM_COMMIT && cpuVa != poolBVa + 5u * kPage64KiB + 0x200u) {
                    workerFailed.store(true, std::memory_order_release);
                    return;
                }
            }
        });

        // Concurrent reader of untouched surviving prefix page 0 during repeated mid-view splits.
        std::thread prefixReader([&]() {
            uint64_t expectedHdr = 0ull;
            std::memcpy(&expectedHdr, pageData[0].data(), sizeof(expectedHdr));
            while (!stop.load(std::memory_order_relaxed)) {
                const uint64_t observed = *reinterpret_cast<const volatile uint64_t*>(poolB);
                if (observed != expectedHdr) {
                    workerFailed.store(true, std::memory_order_release);
                    return;
                }
            }
        });

        // Main thread cycles coalesced maps, no-op remaps, middle splits, partial unmaps, and scattered remaps.
        for (UINT32 round = 0u; round < 64u; ++round) {
            // Middle split remap of slots [4..7] to Pool C pages [16 + (round%4)*8 .. +3]
            const UINT32 baseSrc = 16u + (round & 3u) * 8u;
            const ScarlettVmMappingOp midOps[] = {
                {1u, baseSrc + 0u, 1u}, {1u, baseSrc + 1u, 1u},
                {1u, baseSrc + 2u, 1u}, {1u, baseSrc + 3u, 1u},
            };
            const ScarlettVmRange midRange = {poolBVa + 4u * kPage64KiB, 4u, 0u, midOps};
            CHECK(updateGpuMap(1u, &midRange, poolCVa, static_cast<UINT32>(kPoolCPages), &mappedCount, &unmappedCount),
                  "Stress mid-view split remap failed");
            // Repeated no-op remap of same [4..7]
            CHECK(updateGpuMap(1u, &midRange, poolCVa, static_cast<UINT32>(kPoolCPages), &mappedCount, &unmappedCount),
                  "Stress no-op remap failed");
            // Partial unmap of [6..7]
            const ScarlettVmMappingOp unmapTail[] = {{2u, 0u, 1u}, {2u, 0u, 1u}};
            const ScarlettVmRange unmapTailRange = {poolBVa + 6u * kPage64KiB, 2u, 0u, unmapTail};
            CHECK(updateGpuMap(1u, &unmapTailRange, 0ull, 0u, &mappedCount, &unmappedCount),
                  "Stress partial unmap failed");
            // Re-coalesce [4..15] back to Pool C [4..15] (keeping [0..3] untouched throughout!)
            const ScarlettVmMappingOp restoreOp = {1u, 4u, 12u};
            const ScarlettVmRange restoreRange = {poolBVa + 4u * kPage64KiB, 1u, 0u, &restoreOp};
            CHECK(updateGpuMap(1u, &restoreRange, poolCVa, static_cast<UINT32>(kPoolCPages), &mappedCount, &unmappedCount),
                  "Stress re-coalesce remap failed");
        }

        stop.store(true, std::memory_order_release);
        for (auto& w : writers) {
            w.join();
        }
        umaReader.join();
        prefixReader.join();
        CHECK(!workerFailed.load(std::memory_order_acquire),
              "Concurrent writer/reader failed during coalesced GPU mapping stress test");
        CHECK(writeOpsCompleted.load(std::memory_order_relaxed) > 0ull,
              "Concurrent XMemCompatWritePhysicalPages threads made no progress");

        // Map all 32 writer-modified Pool C pages [16..47] coalesced into Pool B [32..63] and verify
        // exact consistency against XMemCompatReadPhysicalPages.
        const ScarlettVmMappingOp verifyMapOp = {1u, 16u, 32u};
        const ScarlettVmRange verifyRange = {poolBVa + 32u * kPage64KiB, 1u, 0u, &verifyMapOp};
        CHECK(updateGpuMap(1u, &verifyRange, poolCVa, static_cast<UINT32>(kPoolCPages), &mappedCount, &unmappedCount) &&
              mappedCount == 32u,
              "Post-stress 32-page coalesced verify MAP failed");
        std::vector<uint8_t> readBack(kPage64KiB);
        for (UINT32 i = 0u; i < 32u; ++i) {
            CHECK(readPages(&allPfns[16u + i], 1u, 0u, readBack.data(), kPage64KiB),
                  "Post-stress XMemCompatReadPhysicalPages failed");
            CHECK(std::memcmp(poolB + (32u + i) * kPage64KiB, readBack.data(), kPage64KiB) == 0,
                  "Post-stress Pool B coalesced view mismatched physical page contents");
        }
    }

    std::puts("PASS: XMemCompatUpdateGpuPageMappings coalescing (16-page coalesce, mid-view split/unmap, section boundary, scattered, no-op, concurrent stress)");
    return true;
}

bool TestFastUmaBitmapAndPersistentWrite(HMODULE xmem, const XMemExports& api) {
    using QueryUmaRangeFn = DWORD(WINAPI*)(UINT64, SIZE_T, UINT64*);
    using GetMapGenFn = UINT64(WINAPI*)();
    using WritePagesFn = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, const void*, SIZE_T);
    using ReadPagesFn = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, void*, SIZE_T);

    QueryUmaRangeFn queryUma = nullptr;
    GetMapGenFn getGen = nullptr;
    WritePagesFn writePages = nullptr;
    ReadPagesFn readPages = nullptr;
    CHECK(ResolveSymbol(xmem, "XMemCompatQueryUmaRange", queryUma),
          "missing XMemCompatQueryUmaRange export");
    CHECK(ResolveSymbol(xmem, "XMemCompatGetMappingGeneration", getGen),
          "missing XMemCompatGetMappingGeneration export");
    CHECK(ResolveSymbol(xmem, "XMemCompatWritePhysicalPages", writePages),
          "missing XMemCompatWritePhysicalPages export");
    CHECK(ResolveSymbol(xmem, "XMemCompatReadPhysicalPages", readPages),
          "missing XMemCompatReadPhysicalPages export");

    // 1. Regular stack / heap pointers and bytes==0 must return 0 without clobbering outCpuVa.
    {
        uint64_t stackVar = 0x123456789ABCDEF0ull;
        std::vector<uint8_t> heapBuf(4096u, 0xABu);
        UINT64 outVa = 0xDEADBEEFull;
        CHECK(queryUma(reinterpret_cast<uintptr_t>(&stackVar), sizeof(stackVar), &outVa) == 0u &&
                  outVa == 0xDEADBEEFull,
              "Stack pointer must return 0 from XMemCompatQueryUmaRange");
        CHECK(queryUma(reinterpret_cast<uintptr_t>(heapBuf.data()), heapBuf.size(), &outVa) == 0u &&
                  outVa == 0xDEADBEEFull,
              "Heap pointer must return 0 from XMemCompatQueryUmaRange");
        CHECK(queryUma(reinterpret_cast<uintptr_t>(heapBuf.data()), 0u, &outVa) == 0u,
              "bytes==0 must return 0 from XMemCompatQueryUmaRange");
        CHECK(queryUma(0ull, 64u, &outVa) == 0u,
              "titleVa==0 must return 0 from XMemCompatQueryUmaRange");
    }

    // 2. Placeholder pool bitmap lifecycle (unmapped -> mapped -> partial split -> peer alias -> unmapped -> freed).
    constexpr ULONG_PTR kPoolPages = 80u; // spans > 1 bitmap word (64 bits + 16 bits)
    constexpr SIZE_T kPoolBytes = static_cast<SIZE_T>(kPoolPages) * kPage64KiB;
    const UINT64 gen0 = getGen();
    CHECK(gen0 > 0ull, "Initial mapping generation must be > 0");

    auto* poolA = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPoolBytes, MEM_RESERVE | kXboxMem64kPages, 0x21u));
    auto* poolB = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPoolBytes, MEM_RESERVE | kXboxMem64kPages, 0x03u));
    CHECK(poolA != nullptr && poolB != nullptr, "Failed to allocate paired Pool A / Pool B for UMA bitmap test");

    const UINT64 genAfterAlloc = getGen();
    CHECK(genAfterAlloc > gen0, "Mapping generation must advance on pool registration");

    const UINT64 baseA = reinterpret_cast<uintptr_t>(poolA);
    const UINT64 baseB = reinterpret_cast<uintptr_t>(poolB);

    // Before mapping: all pages inside poolA / poolB return MEM_RESERVE; spanning past pool end returns 0.
    {
        UINT64 cpuVa = 0xCAFEBABEull;
        CHECK(queryUma(baseA, kPage64KiB, &cpuVa) == MEM_RESERVE && cpuVa == 0xCAFEBABEull,
              "Unmapped Pool A page must return MEM_RESERVE");
        CHECK(queryUma(baseB + 65u * kPage64KiB + 0x100u, 0x200u, &cpuVa) == MEM_RESERVE,
              "Unmapped Pool B high-word page must return MEM_RESERVE");
        CHECK(queryUma(baseA + kPoolBytes - 0x1000u, 0x2000u, &cpuVa) == 0u,
              "Range spanning past pool end must return 0");
    }

    // Allocate 3 separate SectionBlocks to test both bitmap transitions and multi-section persistent writes.
    ULONG_PTR c1 = 16u, c2 = 4u, c3 = 8u;
    ULONG_PTR pfns1[16]{}, pfns2[4]{}, pfns3[8]{};
    CHECK(api.XMemAllocatePhysicalPages(0x380u, &c1, pfns1) && c1 == 16u, "Alloc section 1 failed");
    CHECK(api.XMemAllocatePhysicalPages(0x380u, &c2, pfns2) && c2 == 4u, "Alloc section 2 failed");
    CHECK(api.XMemAllocatePhysicalPages(0x380u, &c3, pfns3) && c3 == 8u, "Alloc section 3 failed");

    // Map pages [60..75] in Pool A (crosses 64-bit word boundary between bit 63 and bit 64!).
    const UINT64 genBeforeMap = getGen();
    CHECK(api.XMemMapPhysicalPages(poolA + 60u * kPage64KiB, 16u, pfns1),
          "Pool A cross-word map failed");
    const UINT64 genAfterMap = getGen();
    CHECK(genAfterMap > genBeforeMap, "Mapping generation must advance after XMemMapPhysicalPages");

    // Verify Pool A direct hit, cross-word hit, partial-overlap miss, and Pool B -> Pool A alias hit.
    {
        UINT64 cpuVa = 0ull;
        const UINT64 crossVaA = baseA + 62u * kPage64KiB + 0xF000u;
        CHECK(queryUma(crossVaA, 4u * kPage64KiB, &cpuVa) == MEM_COMMIT && cpuVa == crossVaA,
              "Pool A cross-word mapped range must return MEM_COMMIT with direct VA");

        // Straddling mapped [60..75] into unmapped [59] or [76] must return MEM_RESERVE.
        CHECK(queryUma(baseA + 59u * kPage64KiB + 0x8000u, kPage64KiB, &cpuVa) == MEM_RESERVE,
              "Range straddling unmapped prefix page must return MEM_RESERVE");
        CHECK(queryUma(baseA + 75u * kPage64KiB + 0x8000u, kPage64KiB, &cpuVa) == MEM_RESERVE,
              "Range straddling unmapped suffix page must return MEM_RESERVE");

        // Same-size peer alias: Pool B [62..66] is unmapped in Pool B, mapped in Pool A -> translates to Pool A!
        const UINT64 crossVaB = baseB + 62u * kPage64KiB + 0xF000u;
        cpuVa = 0ull;
        CHECK(queryUma(crossVaB, 4u * kPage64KiB, &cpuVa) == MEM_COMMIT && cpuVa == crossVaA,
              "Unmapped Pool B range must resolve to mapped Pool A alias VA");
    }

    // Map Pool B [63..66] directly with pfns2; now Pool B [63..66] must return Pool B VA directly!
    const UINT64 genBeforePoolBMap = getGen();
    CHECK(api.XMemMapPhysicalPages(poolB + 63u * kPage64KiB, 4u, pfns2),
          "Pool B direct map failed");
    CHECK(getGen() > genBeforePoolBMap, "Generation must advance after Pool B map");
    {
        UINT64 cpuVa = 0ull;
        const UINT64 directVaB = baseB + 63u * kPage64KiB + 0x400u;
        CHECK(queryUma(directVaB, 2u * kPage64KiB, &cpuVa) == MEM_COMMIT && cpuVa == directVaB,
              "Directly-mapped Pool B range must return Pool B VA instead of Pool A alias");
    }

    // Partial unmap (splits coalesced Pool A [60..75] at page 64): page 64 becomes MEM_RESERVE, 63 & 65 stay MEM_COMMIT.
    const UINT64 genBeforeSplit = getGen();
    {
        PVOID splitVa[1] = {poolA + 64u * kPage64KiB};
        ULONG_PTR zeroPfn[1] = {0u};
        CHECK(api.XMemMapPhysicalPagesScatter(splitVa, 1u, zeroPfn),
              "Partial split unmap of Pool A page 64 failed");
    }
    CHECK(getGen() > genBeforeSplit, "Generation must advance after partial split unmap");
    {
        UINT64 cpuVa = 0ull;
        CHECK(queryUma(baseA + 64u * kPage64KiB, kPage64KiB, &cpuVa) == MEM_COMMIT &&
                  cpuVa == baseB + 64u * kPage64KiB,
              "Unmapped Pool A page 64 should fall back to directly-mapped Pool B page 64 alias");
        CHECK(queryUma(baseA + 63u * kPage64KiB, kPage64KiB, &cpuVa) == MEM_COMMIT &&
                  cpuVa == baseA + 63u * kPage64KiB,
              "Surviving prefix page 63 must stay MEM_COMMIT in Pool A");
        CHECK(queryUma(baseA + 65u * kPage64KiB, kPage64KiB, &cpuVa) == MEM_COMMIT &&
                  cpuVa == baseA + 65u * kPage64KiB,
              "Surviving suffix page 65 must stay MEM_COMMIT in Pool A");
    }

    // Unmap Pool B [63..66]; now page 64 is unmapped in BOTH pools -> MEM_RESERVE!
    const UINT64 genBeforePoolBUnmap = getGen();
    CHECK(api.XMemMapPhysicalPages(poolB + 63u * kPage64KiB, 4u, nullptr),
          "Pool B unmap failed");
    CHECK(getGen() > genBeforePoolBUnmap, "Generation must advance after Pool B unmap");
    {
        UINT64 cpuVa = 0ull;
        CHECK(queryUma(baseA + 64u * kPage64KiB, kPage64KiB, &cpuVa) == MEM_RESERVE,
              "Page 64 unmapped in both pools must return MEM_RESERVE");
        CHECK(queryUma(baseB + 64u * kPage64KiB, kPage64KiB, &cpuVa) == MEM_RESERVE,
              "Pool B page 64 unmapped in both pools must return MEM_RESERVE");
    }

    // 3. Persistent-view TransferCompatPhysicalPages stress across 3 distinct SectionBlocks & boundary offsets.
    {
        // Combine pages from all 3 separate SectionBlocks in one mixed PageArray.
        const ULONG_PTR mixedPfns[5] = {pfns1[0], pfns2[1], pfns3[0], pfns3[1], pfns1[15]};
        // Write across all 5 pages with unaligned offset 0xE123 (spans 4 full page boundaries and 3 sections!).
        constexpr UINT16 kStartOff = 0xE123u;
        constexpr SIZE_T kTotalBytes = (kPage64KiB - kStartOff) + 3u * kPage64KiB + 0x2345u;
        std::vector<uint8_t> src(kTotalBytes);
        std::vector<uint8_t> dst(kTotalBytes, 0u);
        for (SIZE_T i = 0; i < kTotalBytes; ++i) {
            src[i] = static_cast<uint8_t>(((i * 73u) ^ (i >> 8u) ^ 0x5Au) & 0xFFu);
        }
        CHECK(writePages(mixedPfns, 5u, kStartOff, src.data(), kTotalBytes),
              "Multi-section boundary XMemCompatWritePhysicalPages failed");
        CHECK(readPages(mixedPfns, 5u, kStartOff, dst.data(), kTotalBytes) && dst == src,
              "Multi-section boundary XMemCompatReadPhysicalPages mismatch");

        // Verify mapped Pool A page 60 (pfns1[0]) and page 75 (pfns1[15]) immediately see the written bytes.
        CHECK(std::memcmp(poolA + 60u * kPage64KiB + kStartOff, src.data(), kPage64KiB - kStartOff) == 0,
              "Pool A page 60 did not observe persistent-view write bytes");
        const SIZE_T tailOffsetInSrc = (kPage64KiB - kStartOff) + 3u * kPage64KiB;
        CHECK(std::memcmp(poolA + 75u * kPage64KiB, src.data() + tailOffsetInSrc, 0x2345u) == 0,
              "Pool A page 75 did not observe persistent-view write tail bytes");

        // Rapid repeated writes/reads across all 3 sections (simulating DirectStorage streaming without MapViewOfFile thrash).
        std::vector<uint8_t> block(4096u);
        std::vector<uint8_t> verify(4096u);
        for (uint32_t iter = 0; iter < 512u; ++iter) {
            const ULONG_PTR pfn = (iter % 3u == 0u) ? pfns1[iter % 16u]
                                : (iter % 3u == 1u) ? pfns2[iter % 4u]
                                                    : pfns3[iter % 8u];
            const UINT16 off = static_cast<UINT16>((iter * 509u) & 0xE000u); // stays within 64 KiB page
            const uint8_t fill = static_cast<uint8_t>((iter * 29u + 7u) & 0xFFu);
            std::memset(block.data(), fill, block.size());
            block[0] = static_cast<uint8_t>(iter & 0xFFu);
            block[block.size() - 1u] = static_cast<uint8_t>((iter >> 4u) & 0xFFu);
            CHECK(writePages(&pfn, 1u, off, block.data(), block.size()),
                  "Repeated persistent-view write failed");
            CHECK(readPages(&pfn, 1u, off, verify.data(), verify.size()) && verify == block,
                  "Repeated persistent-view readback mismatch");
        }
    }

    // 4. Concurrent lock-free XMemCompatQueryUmaRange + XMemCompatGetMappingGeneration stress test.
    {
        std::atomic<bool> stop{false};
        std::atomic<bool> bad{false};
        std::thread reader([&]() {
            UINT64 lastGen = getGen();
            while (!stop.load(std::memory_order_relaxed)) {
                const UINT64 curGen = getGen();
                if (curGen < lastGen) {
                    bad.store(true, std::memory_order_relaxed);
                    return;
                }
                lastGen = curGen;
                UINT64 cpuVa = 0ull;
                const DWORD st = queryUma(baseB + 2u * kPage64KiB + 0x100u, 0x200u, &cpuVa);
                if (st != MEM_COMMIT && st != MEM_RESERVE) {
                    bad.store(true, std::memory_order_relaxed);
                    return;
                }
                if (st == MEM_COMMIT && cpuVa != baseB + 2u * kPage64KiB + 0x100u) {
                    bad.store(true, std::memory_order_relaxed);
                    return;
                }
            }
        });
        for (int round = 0; round < 64; ++round) {
            PVOID va[1] = {poolB + 2u * kPage64KiB};
            ULONG_PTR p[1] = {pfns3[round % 8]};
            ULONG_PTR z[1] = {0u};
            CHECK(api.XMemMapPhysicalPagesScatter(va, 1u, p), "Concurrent bitmap map failed");
            CHECK(api.XMemMapPhysicalPagesScatter(va, 1u, z), "Concurrent bitmap unmap failed");
        }
        stop.store(true, std::memory_order_release);
        reader.join();
        CHECK(!bad.load(std::memory_order_acquire), "Concurrent UMA bitmap reader observed invalid state or non-monotonic gen");
    }

    // Clean unmap, free, and verify pool deregistration after VirtualFree + XMemVirtualQuery.
    {
        const UINT64 lowOutside = (std::min)(baseA, baseB);
        const UINT64 highOutside = (std::max)(baseA, baseB) + kPoolBytes;
        UINT64 outVa = 0x11223344ull;
        if (lowOutside >= kPage64KiB) {
            CHECK(queryUma(lowOutside - kPage64KiB, 64u, &outVa) == 0u && outVa == 0x11223344ull,
                  "Address below fast-pool bounding box must return 0");
        }
        CHECK(queryUma(highOutside, 64u, &outVa) == 0u && outVa == 0x11223344ull,
              "Address at/above fast-pool bounding box must return 0");
    }
    CHECK(api.XMemMapPhysicalPages(poolA + 60u * kPage64KiB, 16u, nullptr), "Pool A final unmap failed");
    CHECK(queryUma(baseA + 60u * kPage64KiB, kPage64KiB, nullptr) == MEM_RESERVE,
          "Pool A must return MEM_RESERVE after final unmap");
    CHECK(VirtualFree(poolA, 0, MEM_RELEASE), "Pool A VirtualFree failed");
    MEMORY_BASIC_INFORMATION mbiFree{};
    CHECK(api.XMemVirtualQuery(poolA, &mbiFree, sizeof(mbiFree)) != 0 && mbiFree.State == MEM_FREE,
          "XMemVirtualQuery should prune freed Pool A");
    CHECK(queryUma(baseA, kPage64KiB, nullptr) == 0u,
          "Freed Pool A must return 0 after pruning while Pool B remains active");
    CHECK(queryUma(baseB, kPage64KiB, nullptr) == MEM_RESERVE,
          "Surviving Pool B must still return MEM_RESERVE after Pool A bounding-box shrink");
    CHECK(VirtualFree(poolB, 0, MEM_RELEASE), "Pool B VirtualFree failed");
    CHECK(api.XMemVirtualQuery(poolB, &mbiFree, sizeof(mbiFree)) != 0 && mbiFree.State == MEM_FREE,
          "XMemVirtualQuery should prune freed Pool B");
    CHECK(queryUma(baseA, kPage64KiB, nullptr) == 0u,
          "Freed Pool A must return 0 after pruning");
    CHECK(queryUma(baseB, kPage64KiB, nullptr) == 0u,
          "Freed Pool B must return 0 after pruning");

    CHECK(api.XMemFreePhysicalPages(16u, pfns1), "Free section 1 failed");
    CHECK(api.XMemFreePhysicalPages(4u, pfns2), "Free section 2 failed");
    CHECK(api.XMemFreePhysicalPages(8u, pfns3), "Free section 3 failed");

    std::puts("PASS: XMemCompatQueryUmaRange + XMemCompatGetMappingGeneration + Persistent-View TransferCompatPhysicalPages");
    return true;
}

DWORD WriteByteCatchSeh(volatile uint8_t* ptr, uint8_t value) noexcept {
    __try {
        *ptr = value;
        return 0u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
}

bool TestLargeDemandCommitPhysicalPool(HMODULE xmem, const XMemExports& api) {
    using WritePagesFn = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, const void*, SIZE_T);
    using ReadPagesFn = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, void*, SIZE_T);
    using UpdateGpuMapFn = BOOL(WINAPI*)(UINT32, const void*, UINT64, UINT32, UINT64*, UINT64*);

    struct ScarlettVmMappingOp {
        UINT32 op;
        UINT32 srcPageIndex;
        UINT32 numPages;
    };
    struct ScarlettVmRange {
        UINT64 dstGpuVa;
        UINT32 numOps;
        UINT32 reserved;
        const ScarlettVmMappingOp* pOps;
    };

    const auto writePages = reinterpret_cast<WritePagesFn>(
        GetProcAddress(xmem, "XMemCompatWritePhysicalPages"));
    const auto readPages = reinterpret_cast<ReadPagesFn>(
        GetProcAddress(xmem, "XMemCompatReadPhysicalPages"));
    const auto updateGpuMap = reinterpret_cast<UpdateGpuMapFn>(
        GetProcAddress(xmem, "XMemCompatUpdateGpuPageMappings"));
    CHECK(writePages && readPages && updateGpuMap,
          "Missing XMemCompat exports for demand-commit test");

    const auto readProcessPrivateBytes = []() -> UINT64 {
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        if (K32GetProcessMemoryInfo(
                GetCurrentProcess(),
                reinterpret_cast<PPROCESS_MEMORY_COUNTERS>(&pmc),
                sizeof(pmc))) {
            return static_cast<UINT64>(pmc.PrivateUsage);
        }
        return 0ull;
    };
    const auto readSystemCommitBytes = []() -> UINT64 {
        PERFORMANCE_INFORMATION pi{};
        if (K32GetPerformanceInfo(&pi, sizeof(pi))) {
            return static_cast<UINT64>(pi.CommitTotal) * static_cast<UINT64>(pi.PageSize);
        }
        return 0ull;
    };

    // (a) Allocate a large 6.09 GiB physical pool (0x185C0 x 64 KiB, alloc_flags=0x380)
    //     and contiguously map all 99,776 pages into Pool C (MapPhysical #6 pattern).
    constexpr ULONG_PTR kPoolPages = 0x185C0u; // 99,776 x 64 KiB = 6.09 GiB
    constexpr SIZE_T kPoolBytes = static_cast<SIZE_T>(kPoolPages) * kPage64KiB;
    std::vector<ULONG_PTR> pfns(kPoolPages, 0u);
    ULONG_PTR count = kPoolPages;

    const UINT64 privBefore = readProcessPrivateBytes();
    const UINT64 sysBefore = readSystemCommitBytes();

    CHECK(api.XMemAllocatePhysicalPages(0x380u, &count, pfns.data()) != FALSE && count == kPoolPages,
          "6.09 GiB demand-commit XMemAllocatePhysicalPages(0x185C0, 0x380) failed");

    const UINT64 privAfterAlloc = readProcessPrivateBytes();
    const UINT64 sysAfterAlloc = readSystemCommitBytes();
    const UINT64 allocPrivDelta = (privAfterAlloc > privBefore) ? (privAfterAlloc - privBefore) : 0ull;
    const UINT64 allocSysDelta = (sysAfterAlloc > sysBefore) ? (sysAfterAlloc - sysBefore) : 0ull;
    CHECK(allocPrivDelta < 256ull * 1024ull * 1024ull,
          "6.09 GiB SEC_RESERVE physical allocation unexpectedly spiked PrivateUsage");
    CHECK(allocSysDelta < 512ull * 1024ull * 1024ull,
          "6.09 GiB SEC_RESERVE physical allocation unexpectedly spiked system commit");

    auto* poolC = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPoolBytes, MEM_RESERVE | kXboxMem64kPages, 0x23u));
    CHECK(poolC != nullptr, "Reserving 6.09 GiB Pool C placeholder failed");

    CHECK(api.XMemMapPhysicalPages(poolC, kPoolPages, pfns.data()) != FALSE,
          "Contiguous 6.09 GiB MapPhysical #6 into Pool C failed");

    const UINT64 privAfterMap = readProcessPrivateBytes();
    const UINT64 mapPrivDelta = (privAfterMap > privBefore) ? (privAfterMap - privBefore) : 0ull;
    CHECK(mapPrivDelta < 512ull * 1024ull * 1024ull,
          "Mapping full 6.09 GiB Pool C eagerly committed instead of staying lazy");

    // Untouched Pool C view must be MEM_RESERVE + MEM_MAPPED (zero upfront commit).
    MEMORY_BASIC_INFORMATION mbi{};
    CHECK(VirtualQuery(poolC, &mbi, sizeof(mbi)) == sizeof(mbi) &&
              mbi.State == MEM_RESERVE && mbi.Type == MEM_MAPPED,
          "Untouched Pool C page 0 should remain MEM_RESERVE MEM_MAPPED before touch");

    XMemWorkingSetStatistics stats{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) != FALSE &&
              stats.GameAllocatedPhysicalPageCount == kPoolPages && stats.GpuPageTableSize > 0u,
          "Working-set statistics mismatch after 6.09 GiB Pool C map");

    // Reserve small Pool A and Pool B alias windows (16 MiB each).
    constexpr ULONG_PTR kAliasPoolPages = 256u;
    constexpr SIZE_T kAliasPoolBytes = static_cast<SIZE_T>(kAliasPoolPages) * kPage64KiB;
    auto* poolA = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kAliasPoolBytes, MEM_RESERVE | kXboxMem64kPages, 0x21u));
    auto* poolB = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kAliasPoolBytes, MEM_RESERVE | kXboxMem64kPages, 0x03u));
    CHECK(poolA != nullptr && poolB != nullptr, "Reserving Pool A/B alias placeholders failed");

    // (b1) Touch Pool C pages 0 and 50000 via CPU -> VEH commits only touched 2 MiB chunks.
    constexpr size_t kVehPageA = 0u;
    constexpr size_t kVehPageB = 50000u; // ~3.05 GiB offset
    constexpr size_t kUntouchedPage = 60000u; // ~3.66 GiB offset
    *reinterpret_cast<volatile uint64_t*>(poolC + kVehPageA * kPage64KiB + 0x100u) = 0xCAFEBABE11110001ULL;
    *reinterpret_cast<volatile uint64_t*>(poolC + kVehPageB * kPage64KiB + 0x200u) = 0xDEADBEEF50000002ULL;

    CHECK(VirtualQuery(poolC + kVehPageA * kPage64KiB, &mbi, sizeof(mbi)) == sizeof(mbi) &&
              mbi.State == MEM_COMMIT && mbi.Protect == PAGE_READWRITE,
          "Pool C page 0 was not committed by VEH");
    CHECK(VirtualQuery(poolC + kVehPageB * kPage64KiB, &mbi, sizeof(mbi)) == sizeof(mbi) &&
              mbi.State == MEM_COMMIT && mbi.Protect == PAGE_READWRITE,
          "Pool C page 50000 was not committed by VEH");
    CHECK(VirtualQuery(poolC + kUntouchedPage * kPage64KiB, &mbi, sizeof(mbi)) == sizeof(mbi) &&
              mbi.State == MEM_RESERVE && mbi.Type == MEM_MAPPED,
          "Untouched Pool C page 60000 must still be MEM_RESERVE");

    // (b2) Cross-alias coherence: scatter-map pages 0, 50000, and untouched 70000 into Pool A.
    constexpr size_t kScatterFreshPage = 70000u;
    PVOID scatterVas[3] = {
        poolA + 0u * kPage64KiB,
        poolA + 1u * kPage64KiB,
        poolA + 2u * kPage64KiB,
    };
    ULONG_PTR scatterPfns[3] = {pfns[kVehPageA], pfns[kVehPageB], pfns[kScatterFreshPage]};
    CHECK(api.XMemMapPhysicalPagesScatter(scatterVas, 3u, scatterPfns) != FALSE,
          "MapScatter from 6.09 GiB SEC_RESERVE pool failed");

    CHECK(*reinterpret_cast<const volatile uint64_t*>(poolA + 0u * kPage64KiB + 0x100u) == 0xCAFEBABE11110001ULL,
          "Pool A scatter alias did not observe Pool C page 0 VEH write");
    CHECK(*reinterpret_cast<const volatile uint64_t*>(poolA + 1u * kPage64KiB + 0x200u) == 0xDEADBEEF50000002ULL,
          "Pool A scatter alias did not observe Pool C page 50000 VEH write");
    *reinterpret_cast<volatile uint64_t*>(poolA + 1u * kPage64KiB + 0x208u) = 0x123456789ABCDEF0ULL;
    CHECK(*reinterpret_cast<const volatile uint64_t*>(poolC + kVehPageB * kPage64KiB + 0x208u) == 0x123456789ABCDEF0ULL,
          "Pool C did not observe reverse alias write from Pool A");

    // Untouched page 70000 mapped via MapScatter must be immediately MEM_COMMIT in BOTH Pool A and Pool C!
    CHECK(VirtualQuery(poolA + 2u * kPage64KiB, &mbi, sizeof(mbi)) == sizeof(mbi) &&
              mbi.State == MEM_COMMIT && mbi.Protect == PAGE_READWRITE,
          "Fresh scatter-mapped Pool A page 70000 must be immediately MEM_COMMIT");
    CHECK(VirtualQuery(poolC + kScatterFreshPage * kPage64KiB, &mbi, sizeof(mbi)) == sizeof(mbi) &&
              mbi.State == MEM_COMMIT && mbi.Protect == PAGE_READWRITE,
          "Shared prototype PTE must make Pool C page 70000 immediately MEM_COMMIT");

    // (b3) CompatUpdateGpuPageMappings into Pool B for untouched pages 80000..80003.
    constexpr UINT32 kGpuFreshStart = 80000u;
    const ScarlettVmMappingOp gpuMapOp = {1u, kGpuFreshStart, 4u};
    const ScarlettVmRange gpuMapRange = {reinterpret_cast<UINT64>(poolB), 1u, 0u, &gpuMapOp};
    UINT64 mappedOut = 0ull, unmappedOut = 0ull;
    CHECK(updateGpuMap(1u, &gpuMapRange, reinterpret_cast<UINT64>(poolC),
                       static_cast<UINT32>(kPoolPages), &mappedOut, &unmappedOut) != FALSE &&
              mappedOut == 4ull && unmappedOut == 0ull,
          "CompatUpdateGpuPageMappings from 6.09 GiB SEC_RESERVE Pool C failed");
    CHECK(VirtualQuery(poolB, &mbi, sizeof(mbi)) == sizeof(mbi) &&
              mbi.State == MEM_COMMIT && mbi.Protect == PAGE_READWRITE &&
              mbi.RegionSize == 4u * kPage64KiB,
          "Pool B mapped pages must be immediately MEM_COMMIT");
    CHECK(VirtualQuery(poolC + static_cast<size_t>(kGpuFreshStart) * kPage64KiB, &mbi, sizeof(mbi)) == sizeof(mbi) &&
              mbi.State == MEM_COMMIT && mbi.Protect == PAGE_READWRITE,
          "Pool C must immediately observe MEM_COMMIT for Pool B mapped pages");
    *reinterpret_cast<volatile uint64_t*>(poolB + 2u * kPage64KiB + 0x40u) = 0x777788889999AAAAULL;
    CHECK(*reinterpret_cast<const volatile uint64_t*>(
              poolC + static_cast<size_t>(kGpuFreshStart + 2u) * kPage64KiB + 0x40u) == 0x777788889999AAAAULL,
          "Pool C did not observe write made through Pool B");

    // (b4) XMemCompatWritePhysicalPages / ReadPhysicalPages on untouched page 90000 (~5.49 GiB offset).
    constexpr size_t kCompatPage = 90000u;
    std::vector<uint8_t> compatSrc(4096u);
    std::vector<uint8_t> compatDst(4096u, 0u);
    for (size_t i = 0; i < compatSrc.size(); ++i) {
        compatSrc[i] = static_cast<uint8_t>((i * 41u + 0x5Au) & 0xFFu);
    }
    CHECK(writePages(&pfns[kCompatPage], 1u, 0x1000u, compatSrc.data(), compatSrc.size()) != FALSE,
          "XMemCompatWritePhysicalPages on untouched 6.09 GiB SEC_RESERVE page failed");
    CHECK(readPages(&pfns[kCompatPage], 1u, 0x1000u, compatDst.data(), compatDst.size()) != FALSE &&
              compatDst == compatSrc,
          "XMemCompatReadPhysicalPages round-trip mismatch");
    CHECK(VirtualQuery(poolC + kCompatPage * kPage64KiB, &mbi, sizeof(mbi)) == sizeof(mbi) &&
              mbi.State == MEM_COMMIT && mbi.Protect == PAGE_READWRITE,
          "CompatWritePhysicalPages must make Pool C alias immediately MEM_COMMIT");
    CHECK(std::memcmp(poolC + kCompatPage * kPage64KiB + 0x1000u, compatSrc.data(), compatSrc.size()) == 0,
          "Pool C did not observe bytes written via XMemCompatWritePhysicalPages");

    // (c) Kernel I/O (ReadFile) + ReadProcessMemory compatibility on Pool A, Pool B, and committed Pool C.
    wchar_t selfExePath[MAX_PATH]{};
    const DWORD pathLen = GetModuleFileNameW(nullptr, selfExePath, MAX_PATH);
    CHECK(pathLen > 0u && pathLen < MAX_PATH, "GetModuleFileNameW failed");
    HANDLE hSelf = CreateFileW(
        selfExePath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(hSelf != INVALID_HANDLE_VALUE, "Opening self executable for ReadFile test failed");

    DWORD bytesRead = 0u;
    CHECK(ReadFile(hSelf, poolA + 2u * kPage64KiB, 4096u, &bytesRead, nullptr) != FALSE && bytesRead == 4096u,
          "Win32 ReadFile directly into scatter-mapped Pool A page failed");
    CHECK(poolA[2u * kPage64KiB] == 'M' && poolA[2u * kPage64KiB + 1u] == 'Z',
          "ReadFile into Pool A did not write expected MZ header");
    CHECK(std::memcmp(poolC + kScatterFreshPage * kPage64KiB, poolA + 2u * kPage64KiB, 4096u) == 0,
          "Pool C did not observe kernel ReadFile bytes written into Pool A");

    CHECK(SetFilePointer(hSelf, 0, nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER, "SetFilePointer failed");
    bytesRead = 0u;
    CHECK(ReadFile(hSelf, poolB, 4096u, &bytesRead, nullptr) != FALSE && bytesRead == 4096u,
          "Win32 ReadFile directly into Pool B page failed");
    CHECK(std::memcmp(poolC + static_cast<size_t>(kGpuFreshStart) * kPage64KiB, poolB, 4096u) == 0,
          "Pool C did not observe kernel ReadFile bytes written into Pool B");
    CloseHandle(hSelf);

    std::vector<uint8_t> rpmBuf(4096u, 0u);
    SIZE_T rpmGot = 0u;
    CHECK(ReadProcessMemory(GetCurrentProcess(), poolC + kCompatPage * kPage64KiB + 0x1000u,
                            rpmBuf.data(), rpmBuf.size(), &rpmGot) != FALSE &&
              rpmGot == rpmBuf.size() && rpmBuf == compatSrc,
          "ReadProcessMemory on committed Pool C page failed or mismatched");

    // (d1) Partial split of a SEC_RESERVE 64 MiB coalesced view must preserve data without
    //      eagerly committing untouched neighbors in the surviving suffix.
    CHECK(api.XMemMapPhysicalPages(poolC + (kVehPageB + 1u) * kPage64KiB, 1u, nullptr) != FALSE,
          "Partial unmap inside 6.09 GiB SEC_RESERVE coalesced view failed");
    CHECK(*reinterpret_cast<const volatile uint64_t*>(poolC + kVehPageB * kPage64KiB + 0x200u) == 0xDEADBEEF50000002ULL,
          "Partial split lost committed data on surviving prefix page");
    CHECK(VirtualQuery(poolC + (kVehPageB + 1u) * kPage64KiB, &mbi, sizeof(mbi)) == sizeof(mbi) &&
              mbi.State == MEM_RESERVE && mbi.Type == MEM_PRIVATE,
          "Unmapped split slot must return to MEM_RESERVE placeholder");
    // Pick a page > 2 MiB past kVehPageB inside the same 64 MiB coalesced view (aligned at 49152..50175).
    constexpr size_t kSameChunkUntouched = 50100u;
    CHECK(VirtualQuery(poolC + kSameChunkUntouched * kPage64KiB, &mbi, sizeof(mbi)) == sizeof(mbi) &&
              mbi.State == MEM_RESERVE && mbi.Type == MEM_MAPPED,
          "Partial split must not eagerly commit untouched pages in surviving suffix");

    // (d2) Multi-thread concurrent VEH demand-commit race on the same uncommitted 2 MiB chunk.
    constexpr size_t kRaceBasePage = 40960u; // 2.5 GiB, 2 MiB aligned
    CHECK(VirtualQuery(poolC + kRaceBasePage * kPage64KiB, &mbi, sizeof(mbi)) == sizeof(mbi) &&
              mbi.State == MEM_RESERVE && mbi.Type == MEM_MAPPED,
          "Race target chunk must start MEM_RESERVE");
    std::atomic<bool> raceGo{false};
    std::atomic<bool> raceFailed{false};
    std::vector<std::thread> raceThreads;
    for (unsigned t = 0u; t < 4u; ++t) {
        raceThreads.emplace_back([&, t]() {
            while (!raceGo.load(std::memory_order_acquire)) {
                SwitchToThread();
            }
            auto* slot = reinterpret_cast<volatile uint64_t*>(
                poolC + (kRaceBasePage + t) * kPage64KiB + 0x80u);
            const uint64_t expected = 0x55AA000000000000ULL | static_cast<uint64_t>(t + 1u);
            *slot = expected;
            if (*slot != expected) {
                raceFailed.store(true, std::memory_order_relaxed);
            }
        });
    }
    raceGo.store(true, std::memory_order_release);
    for (auto& th : raceThreads) {
        th.join();
    }
    CHECK(!raceFailed.load(std::memory_order_acquire),
          "Concurrent VEH demand-commit threads failed");
    for (unsigned t = 0u; t < 4u; ++t) {
        const uint64_t actual = *reinterpret_cast<const volatile uint64_t*>(
            poolC + (kRaceBasePage + t) * kPage64KiB + 0x80u);
        CHECK(actual == (0x55AA000000000000ULL | static_cast<uint64_t>(t + 1u)),
              "Concurrent VEH demand-commit written value mismatch");
    }

    // (c2) Real protection violation on a PAGE_READONLY demand-commit view must NOT infinite-loop:
    //      read commits cleanly via VEH, write still raises EXCEPTION_ACCESS_VIOLATION.
    {
        constexpr ULONG_PTR kRoPages = 4096u; // 256 MiB -> triggers SEC_RESERVE
        constexpr SIZE_T kRoBytes = static_cast<SIZE_T>(kRoPages) * kPage64KiB;
        std::vector<ULONG_PTR> roPfns(kRoPages, 0u);
        ULONG_PTR roCount = kRoPages;
        CHECK(api.XMemAllocatePhysicalPages(PAGE_READONLY, &roCount, roPfns.data()) != FALSE && roCount == kRoPages,
              "256 MiB PAGE_READONLY SEC_RESERVE allocation failed");
        auto* roBase = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, kRoBytes, MEM_RESERVE | kXboxMem64kPages, PAGE_READONLY));
        CHECK(roBase != nullptr, "256 MiB PAGE_READONLY placeholder reserve failed");
        CHECK(api.XMemMapPhysicalPages(roBase, kRoPages, roPfns.data()) != FALSE,
              "256 MiB PAGE_READONLY contiguous map failed");
        uint8_t readVal = 0xFFu;
        CHECK(ReadByteCatchSeh(roBase, &readVal) == 0u && readVal == 0u,
              "Read on uncommitted PAGE_READONLY SEC_RESERVE view must commit via VEH and read zero");
        CHECK(WriteByteCatchSeh(roBase, 0x42u) == EXCEPTION_ACCESS_VIOLATION,
              "Write on PAGE_READONLY SEC_RESERVE view must still raise EXCEPTION_ACCESS_VIOLATION");
        CHECK(api.XMemMapPhysicalPages(roBase, kRoPages, nullptr) != FALSE, "Unmap PAGE_READONLY failed");
        CHECK(VirtualFree(roBase, 0, MEM_RELEASE) != FALSE, "VirtualFree PAGE_READONLY failed");
        CHECK(api.XMemFreePhysicalPages(kRoPages, roPfns.data()) != FALSE, "Free PAGE_READONLY physical pages failed");
    }

    // (e) Clean unmap, free, and zero-leak verification.
    const ScarlettVmMappingOp gpuUnmapOp = {2u, 0u, 4u};
    const ScarlettVmRange gpuUnmapRange = {reinterpret_cast<UINT64>(poolB), 1u, 0u, &gpuUnmapOp};
    CHECK(updateGpuMap(1u, &gpuUnmapRange, 0ull, 0u, &mappedOut, &unmappedOut) != FALSE && unmappedOut == 4ull,
          "Pool B cleanup unmap failed");
    CHECK(api.XMemMapPhysicalPagesScatter(scatterVas, 3u, nullptr) != FALSE,
          "Pool A scatter cleanup unmap failed");
    CHECK(api.XMemMapPhysicalPages(poolC, kPoolPages, nullptr) != FALSE,
          "Pool C 6.09 GiB cleanup unmap failed");
    CHECK(VirtualFree(poolB, 0, MEM_RELEASE) != FALSE, "VirtualFree(poolB) failed");
    CHECK(VirtualFree(poolA, 0, MEM_RELEASE) != FALSE, "VirtualFree(poolA) failed");
    CHECK(VirtualFree(poolC, 0, MEM_RELEASE) != FALSE, "VirtualFree(poolC) failed");
    CHECK(api.XMemFreePhysicalPages(kPoolPages, pfns.data()) != FALSE,
          "Freeing 6.09 GiB physical pages failed");

    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) != FALSE &&
              stats.GpuPageTableSize == 0u && stats.GameAllocatedPhysicalPageCount == 0u,
          "Leak detected after 6.09 GiB demand-commit test");

    std::printf(
        "PASS: 6.09 GiB SEC_RESERVE demand-commit pool (allocPrivDelta=%llu MiB, mapPrivDelta=%llu MiB, "
        "VEH/PoolA/PoolB/CompatWrite coherence, ReadFile/RPM/VQ, split, concurrent VEH, RO AV, clean free)\n",
        static_cast<unsigned long long>(allocPrivDelta / (1024ull * 1024ull)),
        static_cast<unsigned long long>(mapPrivDelta / (1024ull * 1024ull)));
    return true;
}

bool TestPerf9LockDecompositionAndChunkTable(HMODULE xmem, const XMemExports& api) {
    using QuerySpanFn = BOOL(WINAPI*)(const ULONG_PTR*, UINT16, SIZE_T, SIZE_T*);
    using WritePagesFn = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, const void*, SIZE_T);
    using ReadPagesFn = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, void*, SIZE_T);
    using QueryUmaFn = DWORD(WINAPI*)(UINT64, SIZE_T, UINT64*);

    auto qSpan = reinterpret_cast<QuerySpanFn>(GetProcAddress(xmem, "XMemCompatQueryPhysicalPageSpan"));
    auto wPages = reinterpret_cast<WritePagesFn>(GetProcAddress(xmem, "XMemCompatWritePhysicalPages"));
    auto rPages = reinterpret_cast<ReadPagesFn>(GetProcAddress(xmem, "XMemCompatReadPhysicalPages"));
    auto queryUma = reinterpret_cast<QueryUmaFn>(GetProcAddress(xmem, "XMemCompatQueryUmaRange"));
    CHECK(qSpan && wPages && rPages && queryUma, "Perf9 test missing compat exports");

    // 1. Chunked physical page table: duplicate PFN rejection (small <=32 and large >32),
    //    unaligned PFN rejection, partial free, and full chunk compaction.
    constexpr ULONG_PTR kChunkPages = 48u;
    ULONG_PTR pfns[kChunkPages]{};
    ULONG_PTR cnt = kChunkPages;
    CHECK(api.XMemAllocatePhysicalPages(0x380u, &cnt, pfns) && cnt == kChunkPages,
          "Perf9: XMemAllocatePhysicalPages failed");

    // Unaligned PFN must be rejected without mutating any page.
    ULONG_PTR badUnaligned[2] = {pfns[0], pfns[1] + 1u};
    CHECK(api.XMemFreePhysicalPages(2u, badUnaligned) == FALSE,
          "Perf9: unaligned PFN free should fail");

    // Small unsorted duplicate (<= 32) must be rejected atomically.
    ULONG_PTR dupSmall[4] = {pfns[3], pfns[1], pfns[2], pfns[1]};
    CHECK(api.XMemFreePhysicalPages(4u, dupSmall) == FALSE,
          "Perf9: small duplicate PFN free should fail");

    // Large unsorted duplicate (> 32) must be rejected atomically.
    std::vector<ULONG_PTR> dupLarge(40u);
    for (size_t i = 0u; i < 39u; ++i) {
        dupLarge[i] = pfns[39u - i];
    }
    dupLarge[39u] = pfns[10u];
    CHECK(api.XMemFreePhysicalPages(static_cast<ULONG_PTR>(dupLarge.size()), dupLarge.data()) == FALSE,
          "Perf9: large duplicate PFN free should fail");

    // Partial out-of-order free (even indices), then verify odd indices remain live & even fail.
    std::vector<ULONG_PTR> evens, odds;
    for (ULONG_PTR i = 0u; i < kChunkPages; ++i) {
        if ((i & 1u) == 0u) evens.push_back(pfns[kChunkPages - 2u - i]);
        else odds.push_back(pfns[i]);
    }
    CHECK(api.XMemFreePhysicalPages(static_cast<ULONG_PTR>(evens.size()), evens.data()) == TRUE,
          "Perf9: partial out-of-order free failed");
    SIZE_T span = 0u;
    CHECK(qSpan(&evens[0], 0u, 4096u, &span) == FALSE, "Perf9: freed even PFN must not query");
    CHECK(qSpan(odds.data(), 0u, kPage64KiB * 2u, &span) == TRUE && span == 2u,
          "Perf9: live odd PFNs must still query");
    CHECK(api.XMemFreePhysicalPages(static_cast<ULONG_PTR>(odds.size()), odds.data()) == TRUE,
          "Perf9: freeing remaining odd PFNs failed");

    // 2. FastUmaMruCache topology invalidation when a same-size peer pool is added/retired.
    constexpr SIZE_T kTopoPoolBytes = 8u * kPage64KiB;
    ULONG_PTR pOne = 0;
    ULONG_PTR oneCnt = 1u;
    CHECK(api.XMemAllocatePhysicalPages(0x380u, &oneCnt, &pOne) && oneCnt == 1u,
          "Perf9: alloc 1 page for topo test failed");
    auto* topoA = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kTopoPoolBytes, MEM_RESERVE | kXboxMem64kPages, 0x21u));
    CHECK(topoA != nullptr, "Perf9: topoA VirtualAlloc failed");
    UINT64 cpuVa = 0;
    // Prime MRU cache on topoA while peerCount == 0.
    CHECK(queryUma(reinterpret_cast<uintptr_t>(topoA) + kPage64KiB, 4096u, &cpuVa) == MEM_RESERVE,
          "Perf9: topoA initial unmapped query must be MEM_RESERVE");

    // Now register same-size peer topoB and map page 1 there -> MRU must invalidate and find alias!
    auto* topoB = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kTopoPoolBytes, MEM_RESERVE | kXboxMem64kPages, 0x03u));
    CHECK(topoB != nullptr, "Perf9: topoB VirtualAlloc failed");
    CHECK(api.XMemMapPhysicalPages(topoB + kPage64KiB, 1u, &pOne) == TRUE,
          "Perf9: map topoB page 1 failed");
    cpuVa = 0;
    CHECK(queryUma(reinterpret_cast<uintptr_t>(topoA) + kPage64KiB, 4096u, &cpuVa) == MEM_COMMIT &&
              cpuVa == reinterpret_cast<uintptr_t>(topoB) + kPage64KiB,
          "Perf9: MRU cache must observe newly registered peer alias");

    // Unmap and retire topoB -> MRU must invalidate and return MEM_RESERVE.
    CHECK(api.XMemMapPhysicalPages(topoB + kPage64KiB, 1u, nullptr) == TRUE,
          "Perf9: unmap topoB failed");
    CHECK(VirtualFree(topoB, 0, MEM_RELEASE) != FALSE, "Perf9: VirtualFree topoB failed");
    MEMORY_BASIC_INFORMATION mbi{};
    CHECK(api.XMemVirtualQuery(topoB, &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.State == MEM_FREE,
          "Perf9: XMemVirtualQuery prune of topoB failed");
    CHECK(queryUma(reinterpret_cast<uintptr_t>(topoA) + kPage64KiB, 4096u, &cpuVa) == MEM_RESERVE,
          "Perf9: query after topoB retirement must be MEM_RESERVE");
    CHECK(VirtualFree(topoA, 0, MEM_RELEASE) != FALSE, "Perf9: VirtualFree topoA failed");
    CHECK(api.XMemVirtualQuery(topoA, &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.State == MEM_FREE,
          "Perf9: XMemVirtualQuery prune of topoA failed");
    CHECK(api.XMemFreePhysicalPages(1u, &pOne) == TRUE, "Perf9: free pOne failed");

    // 3. Multi-threaded sharded heap alloc/free + concurrent physical I/O + scatter mapping stress.
    constexpr ULONG_PTR kStressPages = 32u;
    ULONG_PTR stressPfns[kStressPages]{};
    ULONG_PTR stressCnt = kStressPages;
    CHECK(api.XMemAllocatePhysicalPages(0x380u, &stressCnt, stressPfns) && stressCnt == kStressPages,
          "Perf9: stress alloc phys failed");
    auto* stressPool = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kStressPages * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21u));
    CHECK(stressPool != nullptr, "Perf9: stressPool alloc failed");

    std::atomic<bool> stop{false};
    std::atomic<bool> anyFail{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t]() {
            for (int iter = 0; iter < 512 && !anyFail.load(std::memory_order_relaxed); ++iter) {
                const ULONGLONG attrs = ((iter + t) & 1) ? (1ULL << 31u) : 0ULL;
                const SIZE_T sz = 64u + static_cast<SIZE_T>((iter * 73 + t * 19) & 0x1FFFu);
                void* p = api.XMemAlloc(sz, attrs);
                if (!p) {
                    anyFail.store(true, std::memory_order_relaxed);
                    break;
                }
                std::memset(p, static_cast<int>(t ^ iter), 64u);
                api.XMemFree(p, attrs);
            }
        });
    }
    for (int t = 0; t < 2; ++t) {
        threads.emplace_back([&, t]() {
            uint8_t wbuf[4096]{};
            uint8_t rbuf[4096]{};
            for (int iter = 0; iter < 256 && !anyFail.load(std::memory_order_relaxed); ++iter) {
                const size_t idx = static_cast<size_t>(t * 8 + (iter & 7));
                wbuf[0] = static_cast<uint8_t>(iter & 0xFFu);
                wbuf[4095] = static_cast<uint8_t>((iter ^ t) & 0xFFu);
                SIZE_T sp = 0;
                if (!qSpan(&stressPfns[idx], 0u, sizeof(wbuf), &sp) || sp != 1u ||
                    !wPages(&stressPfns[idx], 1u, 0u, wbuf, sizeof(wbuf)) ||
                    !rPages(&stressPfns[idx], 1u, 0u, rbuf, sizeof(rbuf)) ||
                    rbuf[0] != wbuf[0] || rbuf[4095] != wbuf[4095]) {
                    anyFail.store(true, std::memory_order_relaxed);
                    break;
                }
            }
        });
    }
    std::thread scatterTh([&]() {
        PVOID vas[8]{};
        ULONG_PTR zeros[8]{};
        for (int i = 0; i < 8; ++i) vas[i] = stressPool + static_cast<SIZE_T>(16 + i) * kPage64KiB;
        for (int iter = 0; iter < 32 && !stop.load(std::memory_order_relaxed); ++iter) {
            if (!api.XMemMapPhysicalPagesScatter(vas, 8u, stressPfns + 16u) ||
                !api.XMemMapPhysicalPagesScatter(vas, 8u, zeros)) {
                anyFail.store(true, std::memory_order_relaxed);
                break;
            }
        }
    });
    for (auto& th : threads) th.join();
    stop.store(true, std::memory_order_release);
    scatterTh.join();
    CHECK(!anyFail.load(std::memory_order_acquire), "Perf9: concurrent stress thread reported failure");

    CHECK(VirtualFree(stressPool, 0, MEM_RELEASE) != FALSE, "Perf9: stressPool VirtualFree failed");
    CHECK(api.XMemVirtualQuery(stressPool, &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.State == MEM_FREE,
          "Perf9: stressPool prune failed");
    CHECK(api.XMemFreePhysicalPages(kStressPages, stressPfns) == TRUE, "Perf9: stressPfns free failed");

    XMemWorkingSetStatistics stats{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) != FALSE &&
              stats.GameAllocatedPhysicalPageCount == 0u &&
              stats.GpuPageTableSize == 0u &&
              stats.GameUsed == 0u,
          "Perf9: leak detected in stats after concurrent stress");

    std::puts("PASS: Perf9 lock decomposition, PhysicalAllocChunk, FastUmaMruCache topology invalidation, and sharded heap stress");
    return true;
}

bool TestWriteWatchTrackingAndBenchmark(HMODULE xmem, const XMemExports& api) {
    auto isAutomaticWriteWatchExpected = []() -> bool {
        constexpr DWORD kBufCap = 16u;
        wchar_t buf[kBufCap]{};
        SetLastError(ERROR_SUCCESS);
        const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_XMEM_WRITE_WATCH", buf, kBufCap);
        if (len == 0u && GetLastError() == ERROR_ENVVAR_NOT_FOUND) {
            return true;
        }
        if (len == 0u || len >= kBufCap) {
            return false;
        }
        auto eqIgnoreCaseAscii = [&](const char* lit) -> bool {
            size_t i = 0u;
            while (lit[i] != '\0') {
                if (i >= len) {
                    return false;
                }
                wchar_t c = buf[i];
                if (c >= L'A' && c <= L'Z') {
                    c = static_cast<wchar_t>(c - L'A' + L'a');
                }
                if (c != static_cast<wchar_t>(lit[i])) {
                    return false;
                }
                ++i;
            }
            return i == len;
        };
        return eqIgnoreCaseAscii("1") || eqIgnoreCaseAscii("true") || eqIgnoreCaseAscii("on");
    };
    PfnXMemCompatQueryWriteWatch queryWw = nullptr;
    PfnXMemCompatResetWriteWatch resetWw = nullptr;
    PfnXMemCompatHasWriteWatch hasWw = nullptr;
    CHECK(ResolveSymbol(xmem, "XMemCompatQueryWriteWatch", queryWw),
          "missing XMemCompatQueryWriteWatch export");
    CHECK(ResolveSymbol(xmem, "XMemCompatResetWriteWatch", resetWw),
          "missing XMemCompatResetWriteWatch export");
    CHECK(ResolveSymbol(xmem, "XMemCompatHasWriteWatch", hasWw),
          "missing XMemCompatHasWriteWatch export");

    // 1. Invalid arguments and overflow safety.
    {
        void* pages[4]{};
        ULONG_PTR count = 4u;
        CHECK(hasWw(nullptr, kPage4KiB) == FALSE, "hasWw(nullptr) must be FALSE");
        CHECK(hasWw(pages, 0u) == FALSE, "hasWw(size=0) must be FALSE");
        CHECK(hasWw(reinterpret_cast<const void*>(static_cast<uintptr_t>(-16)), 64u) == FALSE,
              "hasWw(overflow) must be FALSE");
        CHECK(queryWw(nullptr, kPage4KiB, pages, &count, FALSE) == FALSE && count == 0u,
              "queryWw(nullptr) must fail cleanly");
        count = 4u;
        CHECK(queryWw(pages, 0u, pages, &count, FALSE) == FALSE && count == 0u,
              "queryWw(size=0) must fail cleanly");
        count = 4u;
        CHECK(queryWw(pages, kPage4KiB, nullptr, &count, FALSE) == FALSE && count == 0u,
              "queryWw(outDirtyPages=nullptr) must fail cleanly");
        count = 0u;
        CHECK(queryWw(pages, kPage4KiB, pages, &count, FALSE) == FALSE && count == 0u,
              "queryWw(count=0) must fail cleanly");
        CHECK(queryWw(pages, kPage4KiB, pages, nullptr, FALSE) == FALSE,
              "queryWw(inOutPageCount=nullptr) must fail cleanly");
        CHECK(resetWw(nullptr, kPage4KiB) == FALSE, "resetWw(nullptr) must fail cleanly");
        CHECK(resetWw(pages, 0u) == FALSE, "resetWw(size=0) must fail cleanly");
        CHECK(resetWw(reinterpret_cast<void*>(static_cast<uintptr_t>(-16)), 64u) == FALSE,
              "resetWw(overflow) must fail cleanly");
    }

    // 2. Explicit MEM_WRITE_WATCH 256 KiB virtual allocation:
    //    4 KiB sub-page dirty detection, partial writes, sub-range query/reset,
    //    truncated output buffer with resetDirty=TRUE, and stale VirtualFree prune.
    {
        constexpr SIZE_T kBufSize = 256u * 1024u; // 64 x 4 KiB pages
        auto* buf = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr,
            kBufSize,
            MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH,
            PAGE_READWRITE));
        CHECK(buf != nullptr, "XMemVirtualAlloc(MEM_WRITE_WATCH, 256 KiB) failed");
        CHECK(hasWw(buf, kBufSize) == TRUE, "Explicit MEM_WRITE_WATCH buffer must report hasWw=TRUE");
        CHECK(hasWw(buf + 123u, 5000u) == TRUE, "Unaligned interior sub-range must report hasWw=TRUE");
        CHECK(hasWw(buf + kBufSize - kPage4KiB, kPage4KiB * 2u) == FALSE,
              "Range extending past end of watched allocation must report hasWw=FALSE");

        std::array<void*, 64> dirty{};
        ULONG_PTR count = dirty.size();
        CHECK(queryWw(buf, kBufSize, dirty.data(), &count, FALSE) == TRUE,
              "Initial queryWw on clean watched buffer failed");
        CHECK(count == 0u, "Freshly committed watched buffer must start with 0 dirty pages");

        // Dirty 4 specific 4 KiB pages: 0, 7, 31, 63.
        buf[0u * kPage4KiB + 17u] = 0x11u;
        buf[7u * kPage4KiB + 4095u] = 0x22u;
        buf[31u * kPage4KiB + 0u] = 0x33u;
        buf[63u * kPage4KiB + 2048u] = 0x44u;

        count = dirty.size();
        CHECK(queryWw(buf, kBufSize, dirty.data(), &count, FALSE) == TRUE && count == 4u,
              "Expected exactly 4 dirty 4 KiB pages");
        std::vector<uintptr_t> got;
        for (ULONG_PTR i = 0u; i < count; ++i) {
            got.push_back(reinterpret_cast<uintptr_t>(dirty[i]));
        }
        std::sort(got.begin(), got.end());
        const uintptr_t base = reinterpret_cast<uintptr_t>(buf);
        const std::vector<uintptr_t> expected4 = {
            base + 0u * kPage4KiB,
            base + 7u * kPage4KiB,
            base + 31u * kPage4KiB,
            base + 63u * kPage4KiB,
        };
        CHECK(got == expected4, "Dirty 4 KiB page addresses mismatch");

        // Non-resetting query must retain all 4 dirty pages.
        count = dirty.size();
        CHECK(queryWw(buf, kBufSize, dirty.data(), &count, FALSE) == TRUE && count == 4u,
              "Non-resetting queryWw unexpectedly cleared dirty pages");

        // Partial single-byte write at unaligned offset inside page 13, queried via unaligned sub-range.
        buf[13u * kPage4KiB + 2719u] = 0x5Au;
        count = dirty.size();
        CHECK(queryWw(buf + 12u * kPage4KiB + 100u, 3u * kPage4KiB - 200u, dirty.data(), &count, FALSE) == TRUE &&
                  count == 1u && dirty[0] == buf + 13u * kPage4KiB,
              "Unaligned sub-range partial-write detection on page 13 failed");

        // Reset only sub-range [12..16), preserving pages 0, 7, 31, 63.
        CHECK(resetWw(buf + 12u * kPage4KiB + 50u, 4u * kPage4KiB - 100u) == TRUE,
              "Sub-range resetWw failed");
        count = dirty.size();
        CHECK(queryWw(buf + 12u * kPage4KiB, 4u * kPage4KiB, dirty.data(), &count, FALSE) == TRUE && count == 0u,
              "Sub-range pages remained dirty after resetWw");
        count = dirty.size();
        CHECK(queryWw(buf, kBufSize, dirty.data(), &count, FALSE) == TRUE && count == 4u,
              "Sub-range resetWw unexpectedly cleared pages outside sub-range");

        // Truncated output buffer (capacity=2) with resetDirty=TRUE must return 2 pages,
        // reset only those 2, and leave the other 2 dirty for the next call.
        void* smallOut[2]{};
        ULONG_PTR smallCount = 2u;
        CHECK(queryWw(buf, kBufSize, smallOut, &smallCount, TRUE) == TRUE && smallCount == 2u,
              "Truncated reset queryWw (first batch) failed");
        count = dirty.size();
        CHECK(queryWw(buf, kBufSize, dirty.data(), &count, TRUE) == TRUE && count == 2u,
              "Truncated reset queryWw (second batch) did not return remaining 2 pages");
        std::vector<uintptr_t> combined = {
            reinterpret_cast<uintptr_t>(smallOut[0]),
            reinterpret_cast<uintptr_t>(smallOut[1]),
            reinterpret_cast<uintptr_t>(dirty[0]),
            reinterpret_cast<uintptr_t>(dirty[1]),
        };
        std::sort(combined.begin(), combined.end());
        CHECK(combined == expected4, "Truncated reset batches did not partition all 4 dirty pages");

        count = dirty.size();
        CHECK(queryWw(buf, kBufSize, dirty.data(), &count, FALSE) == TRUE && count == 0u,
              "Buffer still had dirty pages after full reset");

        // Write again and clear via full-buffer XMemCompatResetWriteWatch.
        buf[5u * kPage4KiB] = 0xAAu;
        buf[20u * kPage4KiB + 512u] = 0xBBu;
        CHECK(resetWw(buf, kBufSize) == TRUE, "Full-buffer resetWw failed");
        count = dirty.size();
        CHECK(queryWw(buf, kBufSize, dirty.data(), &count, FALSE) == TRUE && count == 0u,
              "Full-buffer resetWw failed to clear dirty pages");

        // Cross-boundary query/reset must return FALSE cleanly.
        count = dirty.size();
        CHECK(queryWw(buf + kBufSize - kPage4KiB, kPage4KiB * 2u, dirty.data(), &count, FALSE) == FALSE &&
                  count == 0u,
              "Cross-boundary queryWw must fail cleanly");
        CHECK(resetWw(buf + kBufSize - kPage4KiB, kPage4KiB * 2u) == FALSE,
              "Cross-boundary resetWw must fail cleanly");

        // Free via raw Win32 VirtualFree: queryWw must return FALSE and prune the stale region.
        CHECK(VirtualFree(buf, 0, MEM_RELEASE) == TRUE, "VirtualFree(watched 256 KiB) failed");
        count = dirty.size();
        CHECK(queryWw(buf, kPage4KiB, dirty.data(), &count, FALSE) == FALSE && count == 0u,
              "queryWw after VirtualFree must return FALSE");
        CHECK(hasWw(buf, kPage4KiB) == FALSE,
              "Stale write-watch region was not pruned after failed queryWw");
    }

    // 3. Automatic write-watch on two-step MEM_RESERVE + partial MEM_COMMIT
    //    (XMemVirtualAlloc) and non-physical 64 KiB-aligned XMemAlloc / XMemFree.
    {
        const bool autoWwExpected = isAutomaticWriteWatchExpected();

        constexpr SIZE_T kReserveSize = 256u * 1024u;
        auto* res = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, kReserveSize, MEM_RESERVE | kXboxMemGraphics, PAGE_READWRITE));
        CHECK(res != nullptr, "Two-step XMemVirtualAlloc(MEM_RESERVE) failed");
        CHECK(hasWw(res, kReserveSize) == (autoWwExpected ? TRUE : FALSE),
              "Non-physical virtual reserve write-watch state mismatch");
        CHECK(api.XMemVirtualAlloc(res, kPage64KiB, MEM_COMMIT, PAGE_READWRITE) == res,
              "Partial MEM_COMMIT on watched reserve failed");
        res[2u * kPage4KiB + 8u] = 0x77u;
        res[15u * kPage4KiB + 4000u] = 0x88u;
        void* dirty[16]{};
        ULONG_PTR count = 16u;
        if (autoWwExpected) {
            CHECK(queryWw(res, kReserveSize, dirty, &count, TRUE) == TRUE && count == 2u,
                  "Two-step reserve+partial-commit dirty query mismatch");
        } else {
            CHECK(queryWw(res, kReserveSize, dirty, &count, TRUE) == FALSE && count == 0u,
                  "Disabled auto write-watch must return FALSE on non-explicit virtual reserve");
        }
        CHECK(VirtualFree(res, 0, MEM_RELEASE) == TRUE, "VirtualFree(two-step reserve) failed");
        MEMORY_BASIC_INFORMATION mbi{};
        CHECK(api.XMemVirtualQuery(res, &mbi, sizeof(mbi)) == sizeof(mbi) && mbi.State == MEM_FREE,
              "XMemVirtualQuery reconciliation on two-step reserve failed");
        CHECK(hasWw(res, kPage4KiB) == FALSE,
              "XMemVirtualQuery prune must also unregister write-watch region");

        const ULONGLONG nonPhys64kAttrs = MakeXAllocAttributes(0u, 1u, 0u, 0u, 0u, true, 0u);
        auto* allocBuf = static_cast<uint8_t*>(api.XMemAlloc(256u * 1024u, nonPhys64kAttrs));
        CHECK(allocBuf != nullptr, "Non-physical 64 KiB-aligned XMemAlloc failed");
        CHECK(hasWw(allocBuf, 256u * 1024u) == (autoWwExpected ? TRUE : FALSE),
              "Non-physical 64 KiB-aligned XMemAlloc write-watch state mismatch");
        count = 16u;
        if (autoWwExpected) {
            CHECK(queryWw(allocBuf, 256u * 1024u, dirty, &count, FALSE) == TRUE && count == 0u,
                  "zeroInit VirtualAllocPage XMemAlloc must start with 0 dirty pages");
            allocBuf[10u * kPage4KiB + 1u] = 0x3Cu;
            allocBuf[42u * kPage4KiB + 100u] = 0xC3u;
            count = 16u;
            CHECK(queryWw(allocBuf, 256u * 1024u, dirty, &count, TRUE) == TRUE && count == 2u,
                  "XMemAlloc write-watch dirty detection mismatch");
        } else {
            CHECK(queryWw(allocBuf, 256u * 1024u, dirty, &count, FALSE) == FALSE && count == 0u,
                  "Disabled auto write-watch must return FALSE on XMemAlloc");
        }
        api.XMemFree(allocBuf, nonPhys64kAttrs);
        CHECK(hasWw(allocBuf, kPage4KiB) == FALSE,
              "XMemFree must immediately unregister write-watch region");
    }

    // 4. Clean FALSE fallback on incompatible / non-watched regions:
    //    physical placeholder pools, explicit placeholders, physical XMemAlloc,
    //    CRT-backed small XMemAlloc, guard-page allocation, and stack memory.
    {
        constexpr SIZE_T kPoolBytes = 4u * kPage64KiB;
        auto* physPool = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, kPoolBytes, MEM_RESERVE | kXboxMem64kPages, 0x21u));
        CHECK(physPool != nullptr, "Physical placeholder pool allocation failed");
        ULONG_PTR pfnCount = 2u;
        ULONG_PTR pfns[2]{};
        CHECK(api.XMemAllocatePhysicalPages(0x380u, &pfnCount, pfns) == TRUE && pfnCount == 2u,
              "XMemAllocatePhysicalPages failed in write-watch fallback test");
        CHECK(api.XMemMapPhysicalPages(physPool, 2u, pfns) == TRUE,
              "XMemMapPhysicalPages failed in write-watch fallback test");
        physPool[0] = 0x55u;
        physPool[kPage64KiB + 123u] = 0x66u;
        CHECK(physPool[0] == 0x55u && physPool[kPage64KiB + 123u] == 0x66u,
              "Physical mapped page read/write failed");

        void* dirty[8]{};
        ULONG_PTR count = 8u;
        CHECK(hasWw(physPool, 2u * kPage64KiB) == FALSE,
              "Physical placeholder mapped pages must return hasWw=FALSE");
        CHECK(queryWw(physPool, 2u * kPage64KiB, dirty, &count, TRUE) == FALSE && count == 0u,
              "Physical placeholder mapped pages must return queryWw=FALSE");
        CHECK(resetWw(physPool, 2u * kPage64KiB) == FALSE,
              "Physical placeholder mapped pages must return resetWw=FALSE");

        CHECK(api.XMemMapPhysicalPages(physPool, 2u, nullptr) == TRUE, "Unmap physical pool failed");
        CHECK(VirtualFree(physPool, 0, MEM_RELEASE) == TRUE, "Free physical pool failed");
        CHECK(api.XMemFreePhysicalPages(2u, pfns) == TRUE, "Free physical pages failed");

        // Explicit placeholder reservation.
        void* explicitPh = api.XMemVirtualAlloc(nullptr, 2u * kPage64KiB, 0x00042000u, 0x7u);
        CHECK(explicitPh != nullptr, "Explicit placeholder reserve failed");
        count = 8u;
        CHECK(hasWw(explicitPh, kPage64KiB) == FALSE &&
                  queryWw(explicitPh, kPage64KiB, dirty, &count, FALSE) == FALSE &&
                  resetWw(explicitPh, kPage64KiB) == FALSE,
              "Explicit placeholder must not have write-watch");
        CHECK(VirtualFree(explicitPh, 0, MEM_RELEASE) == TRUE, "Free explicit placeholder failed");

        // Physical XMemAlloc (memType=1 -> isPhysical=true).
        const ULONGLONG phys64kAttrs = MakeXAllocAttributes(0u, 1u, 0u, 0u, 0u, false, 1u);
        void* physAlloc = api.XMemAlloc(128u * 1024u, phys64kAttrs);
        CHECK(physAlloc != nullptr, "Physical 64 KiB XMemAlloc failed");
        count = 8u;
        CHECK(hasWw(physAlloc, kPage64KiB) == FALSE &&
                  queryWw(physAlloc, kPage64KiB, dirty, &count, FALSE) == FALSE,
              "Physical XMemAlloc must not have write-watch");
        api.XMemFree(physAlloc, phys64kAttrs);

        // Small-alignment XMemAlloc (CRT _aligned_malloc).
        void* smallHeap = api.XMemAlloc(4096u, 0u);
        CHECK(smallHeap != nullptr, "Small XMemAlloc failed");
        count = 8u;
        CHECK(hasWw(smallHeap, 4096u) == FALSE &&
                  queryWw(smallHeap, 4096u, dirty, &count, FALSE) == FALSE,
              "Small CRT-backed XMemAlloc must not have write-watch");
        api.XMemFree(smallHeap, 0u);

        // Guard page allocation must remain untouched and not watched.
        void* guardPage = api.XMemVirtualAlloc(
            nullptr, kPage64KiB, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD);
        CHECK(guardPage != nullptr, "Guard page allocation failed");
        CHECK(hasWw(guardPage, kPage4KiB) == FALSE, "Guard page must not auto-enable write-watch");
        CHECK(VirtualFree(guardPage, 0, MEM_RELEASE) == TRUE, "Free guard page failed");

        // Stack address.
        uint8_t stackBuf[64]{};
        count = 8u;
        CHECK(hasWw(stackBuf, sizeof(stackBuf)) == FALSE &&
                  queryWw(stackBuf, sizeof(stackBuf), dirty, &count, FALSE) == FALSE &&
                  resetWw(stackBuf, sizeof(stackBuf)) == FALSE,
              "Stack address must return FALSE from write-watch helpers");
    }

    // 5. Multi-threaded safety under concurrent alloc/write/query/reset/free.
    {
        constexpr SIZE_T kSharedSize = 256u * 1024u;
        auto* sharedWatched = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, kSharedSize, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE));
        CHECK(sharedWatched != nullptr, "MT shared watched allocation failed");

        auto* sharedPhysPool = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, 2u * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21u));
        CHECK(sharedPhysPool != nullptr, "MT shared physical pool failed");

        std::atomic<bool> failed{false};
        std::atomic<bool> stop{false};
        std::atomic<void*> racingPtr{nullptr};

        const ULONGLONG nonPhys64kAttrs = MakeXAllocAttributes(0u, 1u, 0u, 0u, 0u, false, 0u);
        const bool autoWwMt = isAutomaticWriteWatchExpected();
        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&, t]() {
                std::array<void*, 64> localDirty{};
                for (int iter = 0; iter < 80 && !failed.load(std::memory_order_relaxed); ++iter) {
                    auto* p = static_cast<uint8_t*>(api.XMemAlloc(128u * 1024u, nonPhys64kAttrs));
                    if (!p) {
                        failed.store(true, std::memory_order_relaxed);
                        return;
                    }
                    if (t == 0) {
                        racingPtr.store(p, std::memory_order_release);
                    }
                    if (hasWw(p, 128u * 1024u) != (autoWwMt ? TRUE : FALSE)) {
                        failed.store(true, std::memory_order_relaxed);
                    }
                    const size_t pg = static_cast<size_t>((t * 7 + iter) % 32);
                    p[pg * kPage4KiB + 32u] = static_cast<uint8_t>(iter & 0xFF);
                    ULONG_PTR cnt = localDirty.size();
                    if (autoWwMt) {
                        if (queryWw(p, 128u * 1024u, localDirty.data(), &cnt, TRUE) != TRUE) {
                            failed.store(true, std::memory_order_relaxed);
                        } else if (t != 0 && (cnt != 1u || localDirty[0] != p + pg * kPage4KiB)) {
                            failed.store(true, std::memory_order_relaxed);
                        }
                    } else {
                        if (queryWw(p, 128u * 1024u, localDirty.data(), &cnt, TRUE) != FALSE || cnt != 0u) {
                            failed.store(true, std::memory_order_relaxed);
                        }
                    }
                    if (t == 0) {
                        racingPtr.store(nullptr, std::memory_order_release);
                    }
                    api.XMemFree(p, nonPhys64kAttrs);

                    // Also write and query shared watched buffer concurrently.
                    const size_t sharedPg = static_cast<size_t>((t * 11 + iter) % 64);
                    sharedWatched[sharedPg * kPage4KiB] = static_cast<uint8_t>(t);
                    cnt = localDirty.size();
                    if (queryWw(sharedWatched, kSharedSize, localDirty.data(), &cnt, (iter % 4) == 0) != TRUE) {
                        failed.store(true, std::memory_order_relaxed);
                    }
                }
            });
        }

        std::thread probeThread([&]() {
            std::array<void*, 32> localDirty{};
            uint8_t stackByte = 0;
            while (!stop.load(std::memory_order_acquire) && !failed.load(std::memory_order_relaxed)) {
                if (hasWw(sharedPhysPool, kPage64KiB) != FALSE) {
                    failed.store(true, std::memory_order_relaxed);
                    break;
                }
                if (hasWw(&stackByte, 1u) != FALSE) {
                    failed.store(true, std::memory_order_relaxed);
                    break;
                }
                void* snap = racingPtr.load(std::memory_order_acquire);
                if (snap) {
                    ULONG_PTR cnt = localDirty.size();
                    // May return TRUE or FALSE as thread 0 frees snap; must never crash.
                    (void)queryWw(snap, kPage4KiB, localDirty.data(), &cnt, FALSE);
                }
                if (hasWw(sharedWatched, kSharedSize) != TRUE) {
                    failed.store(true, std::memory_order_relaxed);
                    break;
                }
            }
        });

        for (auto& w : workers) {
            w.join();
        }
        stop.store(true, std::memory_order_release);
        probeThread.join();
        CHECK(!failed.load(std::memory_order_acquire), "Multi-threaded write-watch stress failed");
        CHECK(VirtualFree(sharedWatched, 0, MEM_RELEASE) == TRUE, "Free MT sharedWatched failed");
        CHECK(VirtualFree(sharedPhysPool, 0, MEM_RELEASE) == TRUE, "Free MT sharedPhysPool failed");
    }

    // 6. Micro-benchmark: XMemCompatQueryWriteWatch vs full-buffer 64-bit content hash
    //    and non-watched XMemCompatHasWriteWatch fast-reject latency.
    {
        constexpr SIZE_T kBench256K = 256u * 1024u;
        constexpr SIZE_T kBench1M = 1024u * 1024u;
        auto* buf256 = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, kBench256K, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE));
        auto* buf1m = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, kBench1M, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE));
        auto* nonWatched = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, 2u * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21u));
        CHECK(buf256 && buf1m && nonWatched, "Benchmark buffer allocation failed");

        std::memset(buf256, 0x5A, kBench256K);
        std::memset(buf1m, 0xA5, kBench1M);
        CHECK(resetWw(buf256, kBench256K) == TRUE && resetWw(buf1m, kBench1M) == TRUE,
              "Benchmark initial resetWw failed");

        auto hashBuffer64 = [](const uint8_t* ptr, SIZE_T bytes) noexcept -> uint64_t {
            uint64_t h = 0xCBF29CE484222325ull;
            const auto* words = reinterpret_cast<const uint64_t*>(ptr);
            const size_t n = bytes / sizeof(uint64_t);
            for (size_t i = 0u; i < n; ++i) {
                h ^= words[i];
                h *= 0x100000001B3ull;
            }
            return h;
        };

        using Clock = std::chrono::steady_clock;
        std::array<void*, 256> dirty{};
        volatile uint64_t sink = 0u;

        constexpr int kIters256 = 5000;
        const auto tHash0 = Clock::now();
        for (int i = 0; i < kIters256; ++i) {
            sink = sink ^ hashBuffer64(buf256, kBench256K);
        }
        const auto tHash1 = Clock::now();

        const auto tClean0 = Clock::now();
        for (int i = 0; i < kIters256; ++i) {
            ULONG_PTR cnt = dirty.size();
            if (queryWw(buf256, kBench256K, dirty.data(), &cnt, FALSE) != TRUE || cnt != 0u) {
                CHECK(false, "Benchmark clean queryWw failed");
            }
        }
        const auto tClean1 = Clock::now();

        const auto tDirty0 = Clock::now();
        for (int i = 0; i < kIters256; ++i) {
            buf256[(static_cast<size_t>(i) & 63u) * kPage4KiB] = static_cast<uint8_t>(i & 0xFF);
            ULONG_PTR cnt = dirty.size();
            if (queryWw(buf256, kBench256K, dirty.data(), &cnt, TRUE) != TRUE || cnt != 1u) {
                CHECK(false, "Benchmark 1-dirty-page queryWw failed");
            }
        }
        const auto tDirty1 = Clock::now();

        constexpr int kIters1M = 2000;
        const auto tHash1m0 = Clock::now();
        for (int i = 0; i < kIters1M; ++i) {
            sink = sink ^ hashBuffer64(buf1m, kBench1M);
        }
        const auto tHash1m1 = Clock::now();

        const auto tClean1m0 = Clock::now();
        for (int i = 0; i < kIters1M; ++i) {
            ULONG_PTR cnt = dirty.size();
            if (queryWw(buf1m, kBench1M, dirty.data(), &cnt, FALSE) != TRUE || cnt != 0u) {
                CHECK(false, "Benchmark 1 MiB clean queryWw failed");
            }
        }
        const auto tClean1m1 = Clock::now();

        constexpr int kRejectIters = 100000;
        const auto tRej0 = Clock::now();
        for (int i = 0; i < kRejectIters; ++i) {
            if (hasWw(nonWatched, kPage64KiB) != FALSE) {
                CHECK(false, "Benchmark nonWatched fast-reject returned TRUE");
            }
        }
        const auto tRej1 = Clock::now();

        const double hash256Ns =
            std::chrono::duration<double, std::nano>(tHash1 - tHash0).count() / kIters256;
        const double clean256Ns =
            std::chrono::duration<double, std::nano>(tClean1 - tClean0).count() / kIters256;
        const double dirty256Ns =
            std::chrono::duration<double, std::nano>(tDirty1 - tDirty0).count() / kIters256;
        const double hash1mNs =
            std::chrono::duration<double, std::nano>(tHash1m1 - tHash1m0).count() / kIters1M;
        const double clean1mNs =
            std::chrono::duration<double, std::nano>(tClean1m1 - tClean1m0).count() / kIters1M;
        const double rejectNs =
            std::chrono::duration<double, std::nano>(tRej1 - tRej0).count() / kRejectIters;

        std::printf(
            "BENCH [WriteWatch]: 256KiB hash=%.0fns cleanQuery=%.0fns (%.1fx) 1dirty+reset=%.0fns (%.1fx) | "
            "1MiB hash=%.0fns cleanQuery=%.0fns (%.1fx) | nonWatched hasWw=%.1fns (sink=%llu)\n",
            hash256Ns,
            clean256Ns,
            (clean256Ns > 0.0) ? (hash256Ns / clean256Ns) : 0.0,
            dirty256Ns,
            (dirty256Ns > 0.0) ? (hash256Ns / dirty256Ns) : 0.0,
            hash1mNs,
            clean1mNs,
            (clean1mNs > 0.0) ? (hash1mNs / clean1mNs) : 0.0,
            rejectNs,
            static_cast<unsigned long long>(sink));

        CHECK(VirtualFree(buf256, 0, MEM_RELEASE) == TRUE, "Free benchmark buf256 failed");
        CHECK(VirtualFree(buf1m, 0, MEM_RELEASE) == TRUE, "Free benchmark buf1m failed");
        CHECK(VirtualFree(nonWatched, 0, MEM_RELEASE) == TRUE, "Free benchmark nonWatched failed");
    }

    std::puts("PASS: XMemCompat*WriteWatch (4 KiB dirty detection, reset, sub-range, physical/placeholder FALSE fallback, MT stress, benchmark)");
    return true;
}

bool TestWriteWatchDefaultAndOverrideModes(const std::wstring& dllPath) {
    CHECK(GetModuleHandleW(L"xmem.dll") == nullptr,
          "xmem.dll must be unloaded before TestWriteWatchDefaultAndOverrideModes");

    std::wstring savedEnv;
    bool hadSavedEnv = false;
    {
        const DWORD needed = GetEnvironmentVariableW(L"PC_COMPAT_XMEM_WRITE_WATCH", nullptr, 0u);
        if (needed > 0u) {
            savedEnv.resize(needed);
            const DWORD got = GetEnvironmentVariableW(
                L"PC_COMPAT_XMEM_WRITE_WATCH", savedEnv.data(), needed);
            if (got > 0u && got < needed) {
                savedEnv.resize(got);
                hadSavedEnv = true;
            }
        }
    }
    auto restoreEnv = [&]() {
        if (hadSavedEnv) {
            SetEnvironmentVariableW(L"PC_COMPAT_XMEM_WRITE_WATCH", savedEnv.c_str());
        } else {
            SetEnvironmentVariableW(L"PC_COMPAT_XMEM_WRITE_WATCH", nullptr);
        }
    };

    struct ModeCase {
        const wchar_t* envValue;
        bool expectAutoOn;
        const char* label;
    };
    const std::array<ModeCase, 6> cases = {{
        {nullptr, true, "unset (default ON)"},
        {L"0", false, "0 (explicit OFF)"},
        {L"false", false, "false (explicit OFF)"},
        {L"1", true, "1 (explicit ON)"},
        {L"true", true, "true (explicit ON)"},
        {L"ON", true, "ON (explicit ON)"},
    }};

    bool allOk = true;
    for (const ModeCase& tc : cases) {
        SetEnvironmentVariableW(L"PC_COMPAT_XMEM_WRITE_WATCH", tc.envValue);
        HMODULE mod = LoadLibraryW(dllPath.c_str());
        if (!mod) {
            std::fprintf(stderr, "FAIL: LoadLibraryW(xmem.dll) failed for WriteWatch mode %s\n", tc.label);
            allOk = false;
            break;
        }

        XMemExports api{};
        PfnXMemCompatQueryWriteWatch queryWw = nullptr;
        PfnXMemCompatHasWriteWatch hasWw = nullptr;
        bool caseOk = ResolveAllExports(mod, api) &&
                      ResolveSymbol(mod, "XMemCompatQueryWriteWatch", queryWw) &&
                      ResolveSymbol(mod, "XMemCompatHasWriteWatch", hasWw);

        if (caseOk) {
            constexpr SIZE_T kSize = 256u * 1024u;
            auto* res = static_cast<uint8_t*>(api.XMemVirtualAlloc(
                nullptr, kSize, MEM_RESERVE | kXboxMemGraphics, PAGE_READWRITE));
            if (!res) {
                caseOk = false;
            } else {
                if (hasWw(res, kSize) != (tc.expectAutoOn ? TRUE : FALSE)) {
                    std::fprintf(stderr, "FAIL: XMemVirtualAlloc hasWw mismatch for %s\n", tc.label);
                    caseOk = false;
                }
                if (caseOk && api.XMemVirtualAlloc(res, kPage64KiB, MEM_COMMIT, PAGE_READWRITE) != res) {
                    caseOk = false;
                }
                if (caseOk) {
                    res[3u * kPage4KiB + 7u] = 0x5Au;
                    void* dirty[16]{};
                    ULONG_PTR cnt = 16u;
                    const BOOL qok = queryWw(res, kSize, dirty, &cnt, TRUE);
                    if (tc.expectAutoOn) {
                        if (qok != TRUE || cnt != 1u || dirty[0] != res + 3u * kPage4KiB) {
                            std::fprintf(stderr, "FAIL: XMemVirtualAlloc auto dirty query failed for %s\n", tc.label);
                            caseOk = false;
                        }
                    } else if (qok != FALSE || cnt != 0u) {
                        std::fprintf(stderr, "FAIL: XMemVirtualAlloc unexpectedly watched for %s\n", tc.label);
                        caseOk = false;
                    }
                }
                VirtualFree(res, 0, MEM_RELEASE);
            }

            const ULONGLONG nonPhys64kAttrs = MakeXAllocAttributes(0u, 1u, 0u, 0u, 0u, true, 0u);
            auto* allocBuf = static_cast<uint8_t*>(api.XMemAlloc(kSize, nonPhys64kAttrs));
            if (!allocBuf) {
                caseOk = false;
            } else {
                if (hasWw(allocBuf, kSize) != (tc.expectAutoOn ? TRUE : FALSE)) {
                    std::fprintf(stderr, "FAIL: XMemAlloc hasWw mismatch for %s\n", tc.label);
                    caseOk = false;
                }
                if (caseOk) {
                    allocBuf[9u * kPage4KiB + 11u] = 0xA5u;
                    void* dirty[16]{};
                    ULONG_PTR cnt = 16u;
                    const BOOL qok = queryWw(allocBuf, kSize, dirty, &cnt, TRUE);
                    if (tc.expectAutoOn) {
                        if (qok != TRUE || cnt != 1u || dirty[0] != allocBuf + 9u * kPage4KiB) {
                            std::fprintf(stderr, "FAIL: XMemAlloc auto dirty query failed for %s\n", tc.label);
                            caseOk = false;
                        }
                    } else if (qok != FALSE || cnt != 0u) {
                        std::fprintf(stderr, "FAIL: XMemAlloc unexpectedly watched for %s\n", tc.label);
                        caseOk = false;
                    }
                }
                api.XMemFree(allocBuf, nonPhys64kAttrs);
            }

            // Explicit MEM_WRITE_WATCH passthrough must ALWAYS work regardless of env setting.
            auto* explicitBuf = static_cast<uint8_t*>(api.XMemVirtualAlloc(
                nullptr, kSize, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE));
            if (!explicitBuf) {
                caseOk = false;
            } else {
                explicitBuf[5u * kPage4KiB + 23u] = 0x7Eu;
                void* dirty[16]{};
                ULONG_PTR cnt = 16u;
                if (hasWw(explicitBuf, kSize) != TRUE ||
                    queryWw(explicitBuf, kSize, dirty, &cnt, TRUE) != TRUE ||
                    cnt != 1u ||
                    dirty[0] != explicitBuf + 5u * kPage4KiB) {
                    std::fprintf(stderr, "FAIL: Explicit MEM_WRITE_WATCH passthrough failed for %s\n", tc.label);
                    caseOk = false;
                }
                VirtualFree(explicitBuf, 0, MEM_RELEASE);
            }
        }

        FreeLibrary(mod);
        if (GetModuleHandleW(L"xmem.dll") != nullptr) {
            std::fprintf(stderr, "FAIL: xmem.dll stayed loaded after FreeLibrary for %s\n", tc.label);
            caseOk = false;
        }
        if (!caseOk) {
            allOk = false;
            break;
        }
    }

    restoreEnv();
    if (allOk) {
        std::puts("PASS: PC_COMPAT_XMEM_WRITE_WATCH default policy (default ON, 0/false OFF, 1/true/ON explicitly ON, explicit MEM_WRITE_WATCH always ON)");
    }
    return allOk;
}

} // namespace

int main() {
    if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        std::fprintf(stderr, "FAIL: SetDefaultDllDirectories failed (%lu)\n", GetLastError());
        return 1;
    }

    const std::wstring dllPath = GetSiblingDllPath();
    std::vector<uint8_t> clzeroRef64;
    std::vector<uint8_t> clzeroRef32;
    bool ok = TestClzeroSha256AndDetection();
    if (ok) ok = TestClzeroPlan1HotPatch(clzeroRef64, clzeroRef32);
    if (ok) ok = TestClzeroPlan2LiveVeh(dllPath, clzeroRef64, clzeroRef32);
    if (ok) ok = TestMwaitxPlan1AndPlan2Veh(dllPath);
    if (ok) ok = TestSse4aLiveVeh(dllPath);
    if (ok) ok = TestSse4aHotPatch();
    if (ok) ok = TestCpuIsaTlsCacheAndDynamicMwaitxPatch();
    if (!ok) {
        return 1;
    }

    const HMODULE xmem = LoadLibraryW(dllPath.c_str());
    if (!xmem) {
        std::fprintf(stderr, "FAIL: LoadLibraryW(%ls) failed (Win32 error %lu)\n",
                     dllPath.c_str(), GetLastError());
        return 1;
    }

    XMemExports api{};
    ok = ResolveAllExports(xmem, api);
    if (ok) ok = TestToolsMem(api);
    if (ok) ok = TestAllocFreeAndStats(api);
    if (ok) ok = TestTransferMemory(api);
    if (ok) ok = TestVirtualAllocAndQuery(api);
    if (ok) ok = TestVirtualAlloc40BitCeiling(api);
    if (ok) ok = TestExplicitPlaceholderMapping(api);
    if (ok) ok = TestPhysicalWriteCopy(api);
    if (ok) ok = TestPhysicalWriteCopyWithoutPlaceholder(api);
    if (ok) ok = TestPhysicalPagePool64KiB(api);
    if (ok) ok = TestPhysicalPagePoolLargeGranularities(api);
    if (ok) ok = TestConcurrency(api);
    if (ok) ok = TestCoalescedLargeMappingPartialUnmapAndErrors(api);
    if (ok) ok = TestNullPfnUnmapInMapAndScatter(api);
    if (ok) {
        // Concurrent scatter independence + coalesced partial-split VEH retry stress test.
        constexpr ULONG_PTR kPages = 16u;
        ULONG_PTR pfns[kPages]{};
        ULONG_PTR allocCount = kPages;
        CHECK(api.XMemAllocatePhysicalPages(0x380u, &allocCount, pfns) && allocCount == kPages,
              "Concurrent stress: XMemAllocatePhysicalPages failed");
        auto* base = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, kPages * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21u));
        CHECK(base != nullptr, "Concurrent stress: XMemVirtualAlloc failed");

        // Part A: Scatter-mapped pages must stay completely independent when neighbors unmap/remap.
        PVOID scatterVAs[kPages]{};
        for (ULONG_PTR i = 0; i < kPages; ++i) scatterVAs[i] = base + i * kPage64KiB;
        CHECK(api.XMemMapPhysicalPagesScatter(scatterVAs, kPages, pfns),
              "Concurrent stress: initial scatter map failed");

        std::atomic<bool> stopWriter{false};
        std::atomic<uint64_t> writesDone{0};
        auto* targetPage = base + 7u * kPage64KiB + 0x7E00u;
        std::thread writer([&]() {
            uint8_t pat[0x1CF]{};
            uint64_t iter = 0;
            while (!stopWriter.load(std::memory_order_relaxed)) {
                pat[0] = static_cast<uint8_t>(iter & 0xFFu);
                std::memcpy(targetPage, pat, sizeof(pat));
                ++iter;
            }
            writesDone.store(iter, std::memory_order_release);
        });
        for (int round = 0; round < 64; ++round) {
            PVOID unmapVa[1] = {base + static_cast<SIZE_T>(round % 6) * kPage64KiB};
            ULONG_PTR zeroPfn[1] = {0};
            ULONG_PTR restorePfn[1] = {pfns[round % 6]};
            CHECK(api.XMemMapPhysicalPagesScatter(unmapVa, 1u, zeroPfn), "Concurrent scatter neighbor unmap failed");
            CHECK(api.XMemMapPhysicalPagesScatter(unmapVa, 1u, restorePfn), "Concurrent scatter neighbor remap failed");
        }
        stopWriter.store(true, std::memory_order_release);
        writer.join();
        CHECK(writesDone.load(std::memory_order_acquire) > 0, "Concurrent scatter writer did not run");
        CHECK(api.XMemMapPhysicalPagesScatter(scatterVAs, kPages, nullptr), "Concurrent scatter cleanup unmap failed");

        // Part B: Contiguous coalesced mapping split while another thread writes a surviving page.
        stopWriter.store(false, std::memory_order_relaxed);
        writesDone.store(0, std::memory_order_relaxed);
        CHECK(api.XMemMapPhysicalPages(base, kPages, pfns), "Concurrent coalesced initial map failed");
        std::thread writerB([&]() {
            uint8_t pat[0x1CF]{};
            uint64_t iter = 0;
            while (!stopWriter.load(std::memory_order_relaxed)) {
                pat[0] = static_cast<uint8_t>(iter & 0xFFu);
                std::memcpy(targetPage, pat, sizeof(pat));
                ++iter;
            }
            writesDone.store(iter, std::memory_order_release);
        });
        // Progressively split off pages on both sides of page 7 without ever unmapping page 7.
        const ULONG_PTR splitOrder[] = {0, 15, 1, 14, 2, 13, 3, 12, 4, 11, 5, 10, 6, 9, 8};
        for (ULONG_PTR idx : splitOrder) {
            PVOID splitVa[1] = {base + idx * kPage64KiB};
            ULONG_PTR zeroPfn[1] = {0};
            CHECK(api.XMemMapPhysicalPagesScatter(splitVa, 1u, zeroPfn), "Concurrent coalesced split unmap failed");
            Sleep(1);
        }
        stopWriter.store(true, std::memory_order_release);
        writerB.join();
        CHECK(writesDone.load(std::memory_order_acquire) > 0, "Concurrent coalesced writer did not run");
        CHECK(api.XMemMapPhysicalPages(base, kPages, nullptr), "Concurrent coalesced final unmap failed");
        CHECK(VirtualFree(base, 0, MEM_RELEASE), "Concurrent stress VirtualFree failed");
        CHECK(api.XMemFreePhysicalPages(kPages, pfns), "Concurrent stress XMemFreePhysicalPages failed");
        std::puts("PASS: Concurrent scatter neighbor unmap & coalesced split VEH guard");
    }
    if (ok) ok = TestWriteCopyLargeSectionCommitCap(api);
    if (ok) {
        using QuerySpanFn = BOOL(WINAPI*)(const ULONG_PTR*, UINT16, SIZE_T, SIZE_T*);
        using WritePagesFn = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, const void*, SIZE_T);
        using ReadPagesFn = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, void*, SIZE_T);
        using TranslateAliasFn = UINT64(WINAPI*)(UINT64);
        auto qSpan = reinterpret_cast<QuerySpanFn>(GetProcAddress(xmem, "XMemCompatQueryPhysicalPageSpan"));
        auto wPages = reinterpret_cast<WritePagesFn>(GetProcAddress(xmem, "XMemCompatWritePhysicalPages"));
        auto rPages = reinterpret_cast<ReadPagesFn>(GetProcAddress(xmem, "XMemCompatReadPhysicalPages"));
        auto xlatAlias = reinterpret_cast<TranslateAliasFn>(GetProcAddress(xmem, "XMemCompatTranslateAliasAddress"));
        if (!qSpan || !wPages || !rPages || !xlatAlias) {
            std::fprintf(stderr, "FAIL: missing XMemCompat*PhysicalPages exports\n");
            ok = false;
        } else {
            ULONG_PTR count = 2;
            ULONG_PTR pfns[2]{};
            if (!api.XMemAllocatePhysicalPages(0x380u, &count, pfns) || count != 2) {
                std::fprintf(stderr, "FAIL: alloc 2 pages for compat transfer\n");
                ok = false;
            } else if ((pfns[0] & 0xFu) != 0u || pfns[1] != pfns[0] + 0x10u) {
                std::fprintf(stderr, "FAIL: expected 4 KiB-indexed 0x10-strided 64 KiB PFNs, got 0x%llX and 0x%llX\n",
                             static_cast<unsigned long long>(pfns[0]), static_cast<unsigned long long>(pfns[1]));
                ok = false;
            } else {
                SIZE_T spanCount = 0;
                const UINT16 off = 0xE000u;
                const SIZE_T len = 0x4000u; // spans page 0 tail (8 KiB) + page 1 head (8 KiB)
                std::vector<uint8_t> src(len), dst(len, 0);
                for (size_t i = 0; i < len; ++i) src[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
                if (!qSpan(pfns, off, len, &spanCount) || spanCount != 2) {
                    std::fprintf(stderr, "FAIL: XMemCompatQueryPhysicalPageSpan expected 2, got %zu\n", spanCount);
                    ok = false;
                } else if (!wPages(pfns, spanCount, off, src.data(), len)) {
                    std::fprintf(stderr, "FAIL: XMemCompatWritePhysicalPages failed\n");
                    ok = false;
                } else if (!rPages(pfns, spanCount, off, dst.data(), len) || dst != src) {
                    std::fprintf(stderr, "FAIL: XMemCompatReadPhysicalPages mismatch\n");
                    ok = false;
                } else {
                    constexpr SIZE_T kPoolBytes = 4u * 65536u;
                    void* poolA = api.XMemVirtualAlloc(nullptr, kPoolBytes, MEM_RESERVE | kXboxMem64kPages, 0x21u);
                    void* poolB = api.XMemVirtualAlloc(nullptr, kPoolBytes, MEM_RESERVE | kXboxMem64kPages, 0x03u);
                    if (!poolA || !poolB || !api.XMemMapPhysicalPages(static_cast<uint8_t*>(poolA) + 65536u, 2, pfns)) {
                        std::fprintf(stderr, "FAIL: XMemMapPhysicalPages after CompatWrite failed\n");
                        ok = false;
                    } else {
                        const UINT64 poolBAddr = reinterpret_cast<uintptr_t>(poolB) + 65536u + off;
                        const UINT64 poolAAddr = reinterpret_cast<uintptr_t>(poolA) + 65536u + off;
                        const UINT64 resolved = xlatAlias(poolBAddr);
                        if (resolved != poolAAddr) {
                            std::fprintf(stderr, "FAIL: XMemCompatTranslateAliasAddress expected 0x%llX, got 0x%llX\n",
                                         static_cast<unsigned long long>(poolAAddr),
                                         static_cast<unsigned long long>(resolved));
                            ok = false;
                        } else if (std::memcmp(reinterpret_cast<const void*>(static_cast<uintptr_t>(resolved)), src.data(), len) != 0) {
                            std::fprintf(stderr, "FAIL: mapped VA did not observe CompatWritePhysicalPages bytes\n");
                            ok = false;
                        } else {
                            std::puts("PASS: XMemCompat* (0x380 shared RW + CompatWritePhysPages + Pool B->A TranslateAlias)");
                        }
                        api.XMemMapPhysicalPages(static_cast<uint8_t*>(poolA) + 65536u, 2, nullptr);
                    }
                    if (poolA) VirtualFree(poolA, 0, MEM_RELEASE);
                    if (poolB) VirtualFree(poolB, 0, MEM_RELEASE);
                }
                api.XMemFreePhysicalPages(2, pfns);
            }
        }
    }
    if (ok) ok = TestCompatUpdateGpuPageMappings(xmem, api);
    if (ok) ok = TestCompatUpdateGpuPageMappingsCoalescing(xmem, api);
    if (ok) ok = TestFastUmaBitmapAndPersistentWrite(xmem, api);
    if (ok) ok = TestLargeDemandCommitPhysicalPool(xmem, api);
    if (ok) ok = TestPerf9LockDecompositionAndChunkTable(xmem, api);
    if (ok) ok = TestWriteWatchTrackingAndBenchmark(xmem, api);

    FreeLibrary(xmem);
    if (ok) ok = TestWriteWatchDefaultAndOverrideModes(dllPath);
    if (ok) {
        std::puts("ALL TESTS PASSED (24/24 exports verified).");
        return 0;
    }
    return 1;
}
