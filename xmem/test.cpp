#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include "xmem_write_watch.h"
#include "xmem_region_metadata.h"
#include "xmem_defer_unmap.h"
#include "../common/scarlett_page_mapping_abi.h"
#include "../common/pc_compat_config.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr SIZE_T kPage4KiB = 4u * 1024u;
constexpr SIZE_T kPage64KiB = 64u * 1024u;
constexpr SIZE_T kPage512KiB = 512u * 1024u;
constexpr SIZE_T kPage2MiB = 2u * 1024u * 1024u;
constexpr SIZE_T kPage4MiB = 4u * 1024u * 1024u;

constexpr DWORD kXboxMemTitleOverride = 0x04000000u;
constexpr DWORD kXboxMemGraphics = 0x10000000u;
constexpr DWORD kXboxMem2MbPages = 0x20000000u;                     // GDKX MEM_2MB_PAGES
constexpr DWORD kXboxMem64kPages = kXboxMem2MbPages | MEM_PHYSICAL; // GDKX MEM_64K_PAGES (0x20400000)
constexpr DWORD kXboxMem4MbPages = MEM_4MB_PAGES;                   // Legacy ERA 4 MiB (0x80000000)
constexpr DWORD kXboxPageGpuReadOnly = PAGE_GRAPHICS_READONLY;
constexpr DWORD kXboxPageGpuReadWrite = PAGE_GRAPHICS_READWRITE;
constexpr DWORD kXboxPageGpuExecuteRead = PAGE_GRAPHICS_EXECUTE_READ;
constexpr DWORD kXboxPageGpuCoherent = PAGE_GRAPHICS_COHERENT;
constexpr DWORD kXboxPageGpuNoCache = 0x40000u; // GDKX PAGE_GRAPHICS_NOCACHE

constexpr ULONGLONG kXboxXMemCpu = 0x00000001ull;
constexpr ULONGLONG kXboxXMemGraphics = 0x00000003ull;
constexpr ULONGLONG kXboxXMemGraphics32Bit = 0x00000007ull;
constexpr ULONGLONG kXboxXMem2MbAlign = 0x00000040ull;
constexpr ULONGLONG kXboxXMemStdBwReq = 0x00000080ull;
constexpr ULONGLONG kXboxXMemStdBwPref = 0x00000180ull;
constexpr ULONGLONG kXboxXMemGpuOptBwReq = 0x00000280ull;
constexpr ULONGLONG kXboxXMemGpuOptBwPref = 0x00000380ull;

constexpr uint32_t kXAllocPageSize4Kb = 0u;
constexpr uint32_t kXAllocPageSize64Kb = 1u;
constexpr uint32_t kXAllocPageSize2Mb = 2u;

constexpr uint32_t kXAllocMemTypeHeapCacheable = 0x0u;
constexpr uint32_t kXAllocMemTypeGraphicsWriteCombine = 0x1u;
constexpr uint32_t kXAllocMemTypeGraphicsWriteCombineGpuReadOnly = 0x2u;
constexpr uint32_t kXAllocMemTypeGraphicsCacheable = 0x3u;
constexpr uint32_t kXAllocMemTypeGraphicsCacheableNonCoherentGpuReadOnly = 0x4u;
constexpr uint32_t kXAllocMemTypeGraphicsCommandBufferWriteCombine = 0x5u;
constexpr uint32_t kXAllocMemTypeGraphicsCommandBufferCacheable = 0x6u;
constexpr uint32_t kXAllocMemTypePhysicalCacheable = 0x7u;
constexpr uint32_t kXAllocMemTypePhysicalWriteCombine = 0x8u;
constexpr uint32_t kXAllocMemTypePhysicalUncached = 0x9u;
constexpr uint32_t kXAllocMemTypeGraphicsGpuUncached = 0xAu;
constexpr uint32_t kXAllocMemTypeGraphicsShaderCacheableNonCoherent = 0xBu;
constexpr uint32_t kXAllocMemTypeGraphicsExecutableWriteCombine = 0xCu;

constexpr uint32_t kXAllocAlignmentAny = 0x0u;
constexpr uint32_t kXAllocAlignment4 = 0x2u;
constexpr uint32_t kXAllocAlignment64 = 0x6u;
constexpr uint32_t kXAllocAlignment4K = 0xCu;
constexpr uint32_t kXAllocAlignment64K = 0x10u;
constexpr uint32_t kXAllocAlignment512K = 0x13u;

static_assert(kXboxMem2MbPages == 0x20000000u, "GDKX MEM_2MB_PAGES mismatch");
static_assert(kXboxMem64kPages == 0x20400000u, "GDKX MEM_64K_PAGES mismatch");
static_assert(kXboxMem4MbPages == 0x80000000u, "GDKX MEM_4MB_PAGES mismatch");

constexpr DWORD kXMemWorkingSetTitle = 0x20000001u;
constexpr DWORD kXMemWorkingSetAll = 0x2000001Fu;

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

using namespace pc_compat::page_mapping;

// Official GDKX 261000 MAKE_XALLOC_ATTRIBUTES bit layout (xbox/include/xmem.h):
//   ObjectType[13:0], PageSize[15:14], AllocatorId[23:16],
//   Alignment[28:24], MemoryType[32:29], Address32BitMapping[33].
constexpr ULONGLONG MakeXAllocAttributes(
    uint32_t allocatorId,
    uint32_t objectType,
    uint32_t memType,
    uint32_t pageSizeCode,
    uint32_t alignCode,
    bool address32BitMapping) noexcept {
    return (static_cast<ULONGLONG>(objectType & 0x3FFFu) << 0u) |
           (static_cast<ULONGLONG>(pageSizeCode & 0x3u) << 14u) |
           (static_cast<ULONGLONG>(allocatorId & 0xFFu) << 16u) |
           (static_cast<ULONGLONG>(alignCode & 0x1Fu) << 24u) |
           (static_cast<ULONGLONG>(memType & 0xFu) << 29u) |
           (static_cast<ULONGLONG>(address32BitMapping ? 1u : 0u) << 33u);
}

static_assert(MakeXAllocAttributes(0u, 0x3FFFu, 0u, 0u, 0u, false) == 0x0000000000003FFFull,
              "GDKX ObjectType occupies bits [13:0]");
static_assert(MakeXAllocAttributes(0u, 0u, 0u, kXAllocPageSize2Mb, 0u, false) == (2ull << 14u),
              "GDKX PageSize occupies bits [15:14]");
static_assert(MakeXAllocAttributes(0x80u, 0u, 0u, 0u, 0u, false) == (0x80ull << 16u),
              "GDKX AllocatorId occupies bits [23:16]");
static_assert(MakeXAllocAttributes(0u, 0u, 0u, 0u, kXAllocAlignment64K, false) == (0x10ull << 24u),
              "GDKX Alignment occupies 5 bits [28:24]");
static_assert(MakeXAllocAttributes(0u, 0u, kXAllocMemTypeGraphicsWriteCombineGpuReadOnly, 0u, 0u, false) ==
                  (0x2ull << 29u),
              "GDKX MemoryType occupies 4 bits [32:29]");
static_assert(MakeXAllocAttributes(0u, 0u, 0u, 0u, 0u, true) == (1ull << 33u),
              "GDKX Address32BitMapping occupies bit [33]");

struct XMemBasicInformation {
    PVOID BaseAddress, AllocationBase;
    DWORD AllocationProtect;
    SIZE_T RegionSize;
    DWORD State, Protect, Type;
    ULONGLONG XMemFlags;
    DWORD TagCode;
    CHAR TagFourCC[4];
};
static_assert(sizeof(XMemBasicInformation) == 64);
static_assert(offsetof(XMemBasicInformation, XMemFlags) == 48);

struct XMemExports {
    PVOID(WINAPI* XMemAlloc)(SIZE_T, ULONGLONG) = nullptr;
    PVOID(WINAPI* XMemAllocDefault)(SIZE_T, ULONGLONG) = nullptr;
    BOOL(WINAPI* XMemAllocatePhysicalPages)(ULONGLONG, PULONG_PTR, PULONG_PTR) = nullptr;
    VOID(WINAPI* XMemFree)(PVOID, ULONGLONG) = nullptr;
    VOID(WINAPI* XMemFreeDefault)(PVOID, ULONGLONG) = nullptr;
    BOOL(WINAPI* XMemFreePhysicalPages)(ULONG_PTR, PULONG_PTR) = nullptr;
    BOOL(WINAPI* XMemGetWorkingSetStatistics)(DWORD, XMemWorkingSetStatistics*) = nullptr;
    BOOL(WINAPI* XMemIsToolsMemAvailable)(VOID) = nullptr;
    PVOID(WINAPI* XMemMapPhysicalPages)(PVOID, ULONG_PTR, PULONG_PTR) = nullptr;
    BOOL(WINAPI* XMemMapPhysicalPagesScatter)(PVOID*, ULONG_PTR, PULONG_PTR) = nullptr;
    BOOL(WINAPI* XMemTransferMemory)(XMemTransferType, SIZE_T) = nullptr;
    PVOID(WINAPI* XMemVirtualAlloc)(PVOID, SIZE_T, DWORD, ULONGLONG, DWORD) = nullptr;
    BOOL(WINAPI* XMemVirtualQuery)(HANDLE, PVOID, XMemBasicInformation*) = nullptr;
};

#define CHECK(cond, msg)                                                         \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL [%s:%d]: %s (err=%lu)\n",                \
                         __FILE__, __LINE__, (msg), GetLastError());             \
            return false;                                                        \
        }                                                                        \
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
    if (ok) std::puts("PASS: resolved all 13 standard xmem.dll exports");
    return ok;
}

std::wstring GetSiblingDllPath() {
    wchar_t exePath[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len == 0u || len >= MAX_PATH) return L"xmem.dll";
    std::wstring path(exePath, len);
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return L"xmem.dll";
    path.resize(slash + 1u);
    path += L"xmem.dll";
    return path;
}

using RawClzeroCallerFn = void (*)(void* targetLine, const void* clzeroStub);
DWORD InvokeClzeroCatchSeh(RawClzeroCallerFn fn, void* target, const void* stub) noexcept {
    __try {
        fn(target, stub);
        return 0u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
}

bool TestClzeroVehFromDll(const std::wstring& dllPath) {
    // Live CLZERO VEH smoke: load xmem.dll, execute {0F 01 FC C3} on 64B line, unload cleanly.
    auto* code = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    auto* data = static_cast<uint8_t*>(VirtualAlloc(nullptr, 256u, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(code && data, "VirtualAlloc for CLZERO smoke failed");
    constexpr uint8_t kClzeroRet[4] = {0x0Fu, 0x01u, 0xFCu, 0xC3u};
    constexpr uint8_t kCallWithRax[5] = {0x48u, 0x89u, 0xC8u, 0xFFu, 0xE2u};
    std::memcpy(code, kClzeroRet, sizeof(kClzeroRet));
    std::memcpy(code + 0x20u, kCallWithRax, sizeof(kCallWithRax));
    DWORD oldProt = 0u;
    VirtualProtect(code, 4096u, PAGE_EXECUTE_READ, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), code, 4096u);
    auto caller = std::bit_cast<RawClzeroCallerFn>(code + 0x20u);

    std::memset(data, 0xA5, 256u);
    const HMODULE mod = LoadLibraryW(dllPath.c_str());
    CHECK(mod != nullptr, "LoadLibraryW(xmem.dll) for CLZERO VEH smoke failed");
    const DWORD ex = InvokeClzeroCatchSeh(caller, data + 64u + 13u, code);
    FreeLibrary(mod);
    bool clearedOk = (ex == 0u);
    for (size_t i = 0u; i < 64u && clearedOk; ++i) {
        clearedOk = (data[i] == 0xA5u) && (data[64u + i] == 0u) && (data[128u + i] == 0xA5u);
    }
    VirtualFree(data, 0, MEM_RELEASE);
    VirtualFree(code, 0, MEM_RELEASE);
    CHECK(clearedOk, "Live CLZERO VEH failed to zero exact 64B cache line");
    std::puts("PASS: xmem.dll installs the live CLZERO VEH and clears the exact cache line");
    return true;
}

bool TestAllocStatsTransferAndVirtualAlloc(const XMemExports& api) {
    CHECK(api.XMemIsToolsMemAvailable() == FALSE, "XMemIsToolsMemAvailable must be FALSE");
    api.XMemFree(nullptr, 0);
    api.XMemFreeDefault(nullptr, 0);

    struct Case { SIZE_T size; ULONGLONG attrs; SIZE_T align; };
    const Case cases[] = {
        {512u,    MakeXAllocAttributes(1u, 1u, kXAllocMemTypeHeapCacheable, kXAllocPageSize4Kb, kXAllocAlignmentAny, false), 64u},
        {8192u,   MakeXAllocAttributes(1u, 3u, kXAllocMemTypeHeapCacheable, kXAllocPageSize4Kb, kXAllocAlignment4K, false), kPage4KiB},
        {16384u,  MakeXAllocAttributes(1u, 4u, kXAllocMemTypeHeapCacheable, kXAllocPageSize64Kb, kXAllocAlignmentAny, false), kPage64KiB},
        {32768u,  MakeXAllocAttributes(1u, 5u, kXAllocMemTypeGraphicsWriteCombine, kXAllocPageSize4Kb, kXAllocAlignment512K, false), kPage512KiB},
        {131072u, MakeXAllocAttributes(1u, 6u, kXAllocMemTypeGraphicsWriteCombineGpuReadOnly, kXAllocPageSize2Mb, kXAllocAlignment64K, false), kPage2MiB},
    };
    std::vector<std::pair<void*, ULONGLONG>> live;
    for (size_t i = 0u; i < std::size(cases); ++i) {
        const auto& c = cases[i];
        void* p = (i % 2u == 0u) ? api.XMemAlloc(c.size, c.attrs) : api.XMemAllocDefault(c.size, c.attrs);
        CHECK(p != nullptr && (reinterpret_cast<uintptr_t>(p) % c.align) == 0u, "XMemAlloc alignment");
        live.emplace_back(p, c.attrs);
    }

    XMemWorkingSetStatistics stats{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &stats) == TRUE &&
          stats.GameLimit > 64u * 1024u * 1024u && stats.GameUsed >= 131072u &&
          stats.GameUsedPeak >= stats.GameUsed && stats.ToolsLimit == 0u &&
          stats.reserved1[0] == 0u && stats.reserved1[1] == 0u,
          "XMemGetWorkingSetStatistics GDKX layout/accounting");
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, nullptr) == FALSE &&
          api.XMemGetWorkingSetStatistics(0u, &stats) == FALSE,
          "XMemGetWorkingSetStatistics invalid args");
    XMemWorkingSetStatistics titleOnly{};
    std::memset(&titleOnly, 0xCC, sizeof(titleOnly));
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetTitle, &titleOnly) == TRUE &&
          titleOnly.StackUsed == 0u && titleOnly.CpuPageTableSize == 0u,
          "XMemGetWorkingSetStatistics title-only flag filtering");

    for (size_t i = 0u; i < live.size(); ++i) {
        if (i % 2u == 0u) api.XMemFreeDefault(live[i].first, live[i].second);
        else api.XMemFree(live[i].first, live[i].second);
    }

    constexpr SIZE_T kTransfer = 64u * 1024u * 1024u;
    CHECK(api.XMemTransferMemory(static_cast<XMemTransferType>(3), kPage64KiB) == FALSE &&
          api.XMemTransferMemory(kXMemTransferToolsToSystem, kPage64KiB) == FALSE &&
          api.XMemTransferMemory(kXMemTransferTitleToSystem, kTransfer) == TRUE,
          "XMemTransferMemory ABI checks");
    XMemWorkingSetStatistics afterXfer{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetAll, &afterXfer) == TRUE &&
          afterXfer.GameLimit == stats.GameLimit - kTransfer,
          "XMemTransferMemory GameLimit decrement");

    constexpr uintptr_t kVaCeiling128GiB = 1ULL << 37u;
    constexpr uintptr_t kVaCeiling40Bit = 1ULL << 40u;
    void* v64 = api.XMemVirtualAlloc(
        nullptr, 256u * 1024u,
        MEM_RESERVE | MEM_COMMIT | kXboxMemGraphics | kXboxMem64kPages | kXboxMemTitleOverride,
        0x7003ull, PAGE_READWRITE | kXboxPageGpuCoherent | kXboxPageGpuReadOnly);
    CHECK(v64 != nullptr && (reinterpret_cast<uintptr_t>(v64) % kPage64KiB) == 0u &&
          reinterpret_cast<uintptr_t>(v64) + 256u * 1024u <= kVaCeiling128GiB &&
          reinterpret_cast<uintptr_t>(v64) + 256u * 1024u <= kVaCeiling40Bit,
          "XMemVirtualAlloc 64KiB align & 128 GiB page-directory VA ceiling");
    void* vTopDown = api.XMemVirtualAlloc(
        nullptr, 256u * 1024u,
        MEM_RESERVE | MEM_COMMIT | MEM_TOP_DOWN,
        kXboxXMemGraphics, PAGE_READWRITE | kXboxPageGpuReadWrite);
    CHECK(vTopDown != nullptr &&
          reinterpret_cast<uintptr_t>(vTopDown) >= 0x100000000ull &&
          reinterpret_cast<uintptr_t>(vTopDown) + 256u * 1024u <= kVaCeiling128GiB,
          "MEM_TOP_DOWN graphics allocation must remain below 128 GiB directory ceiling");
    CHECK(VirtualFree(vTopDown, 0, MEM_RELEASE), "release top-down graphics VA");
    XMemBasicInformation mbi{};
    CHECK(api.XMemVirtualQuery(GetCurrentProcess(), v64, &mbi) && mbi.State == MEM_COMMIT &&
          mbi.XMemFlags == 0x7003ull && (mbi.Protect & 0xffu) == PAGE_READWRITE &&
          (mbi.Protect & kXboxPageGpuCoherent), "XMemVirtualQuery ABI/protection");
    void* low = api.XMemVirtualAlloc(nullptr, kPage64KiB, MEM_RESERVE | MEM_COMMIT, 7ull, PAGE_READWRITE);
    CHECK(low && reinterpret_cast<uintptr_t>(low) + kPage64KiB <= 0x100000000ull,
          "32-bit graphics address range");
    CHECK(VirtualFree(low, 0, MEM_RELEASE), "release low VA");
    CHECK(!api.XMemVirtualAlloc(reinterpret_cast<void*>(0x100000000ull), kPage64KiB,
          MEM_RESERVE, 7ull, PAGE_READWRITE), "reject out-of-range fixed graphics VA");
    VirtualFree(v64, 0, MEM_RELEASE);

    // Streaming allocators may commit an already committed range or decommit
    // through Win32. Working set accounting must report actual backing bytes.
    XMemWorkingSetStatistics baseline{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetTitle, &baseline), "commit baseline");
    auto* reserve = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, 4u * kPage64KiB, MEM_RESERVE, 1ull, PAGE_READWRITE));
    CHECK(reserve != nullptr, "reserve for commit accounting");
    CHECK(api.XMemVirtualAlloc(reserve, 2u * kPage64KiB, MEM_COMMIT, 1ull, PAGE_READWRITE) == reserve,
          "initial commit");
    CHECK(api.XMemVirtualAlloc(reserve + kPage64KiB, 2u * kPage64KiB, MEM_COMMIT, 1ull, PAGE_READWRITE) ==
          reserve + kPage64KiB, "overlapping commit");
    XMemWorkingSetStatistics committed{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetTitle, &committed) &&
          committed.GameUsed == baseline.GameUsed + 3u * kPage64KiB,
          "overlapping commits counted more than once");
    CHECK(VirtualFree(reserve + kPage64KiB, kPage64KiB, MEM_DECOMMIT), "native decommit");
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetTitle, &committed) &&
          committed.GameUsed == baseline.GameUsed + 2u * kPage64KiB,
          "decommitted memory still counted");
    CHECK(VirtualFree(reserve, 0, MEM_RELEASE), "release reservation");
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetTitle, &committed) &&
          committed.GameUsed == baseline.GameUsed, "released memory still counted");

    std::puts("PASS: XMemAlloc/Free, WorkingSetStatistics, TransferMemory, and VirtualAlloc/Query verified");
    return true;
}

// Match the title's 32-bit graphics pool: reserve, split, retype, map one PFN array.
bool TestSplitGraphicsPool(HMODULE xmem, const XMemExports& api) {
    using OpenStaticFn = PVOID(WINAPI*)(UINT64, SIZE_T);
    const auto openStatic = std::bit_cast<OpenStaticFn>(
        GetProcAddress(xmem, "XMemCompatOpenStaticGraphicsView"));
    CHECK(openStatic, "resolve independent static graphics view");
    constexpr DWORD reservePlaceholder = 0x40000u;
    constexpr DWORD replacePlaceholder = 0x4000u;
    constexpr DWORD preservePlaceholder = 2u;
    constexpr size_t count = 5;
    constexpr DWORD protects[count] = {
        0x1004u, 0x1404u, 0x8404u, 0x2404u, 0x2004u};
    auto* base = static_cast<uint8_t*>(api.XMemVirtualAlloc(nullptr, count * kPage64KiB,
        MEM_RESERVE | reservePlaceholder, 7ull, PAGE_NOACCESS));
    CHECK(base && reinterpret_cast<uintptr_t>(base) + count * kPage64KiB <= 0x100000000ull,
          "split graphics pool reservation");
    for (size_t i = 0; i + 1 < count; ++i) {
        CHECK(VirtualFree(base + i * kPage64KiB, kPage64KiB, MEM_RELEASE | preservePlaceholder),
              "split graphics placeholder");
    }
    ULONG_PTR pfns[count]{}, pages = count;
    CHECK(api.XMemAllocatePhysicalPages(0x280ull, &pages, pfns) && pages == count, "graphics PFNs");
    for (size_t i = 0; i < count; ++i) {
        auto* address = base + i * kPage64KiB;
        CHECK(api.XMemVirtualAlloc(address, kPage64KiB,
              MEM_RESERVE | replacePlaceholder | kXboxMem64kPages, 0x27ull, protects[i]) == address,
              "graphics placeholder retype");
        CHECK(api.XMemMapPhysicalPages(address, 1, pfns + i) == address, "graphics map pointer");
        address[0] = static_cast<uint8_t>(i + 1);
        XMemBasicInformation mbi{};
        CHECK(api.XMemVirtualQuery(GetCurrentProcess(), address, &mbi) &&
              mbi.XMemFlags == 0x27ull && mbi.AllocationProtect == protects[i],
              "graphics region metadata");
    }
    XMemWorkingSetStatistics beforeAlias{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetTitle, &beforeAlias), "PFN accounting before alias");
    auto* alias = static_cast<uint8_t*>(api.XMemVirtualAlloc(nullptr, count * kPage64KiB,
        MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    CHECK(alias && api.XMemMapPhysicalPages(alias, count, pfns) == alias, "graphics CPU alias");
    XMemWorkingSetStatistics afterAlias{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetTitle, &afterAlias) &&
          afterAlias.GameUsed == beforeAlias.GameUsed &&
          afterAlias.GameAllocatedPhysicalPageCount == beforeAlias.GameAllocatedPhysicalPageCount,
          "alias VA must not duplicate logical PFN bytes or count");
    for (size_t i = 0; i < count; ++i) {
        CHECK(alias[i * kPage64KiB] == static_cast<uint8_t>(i + 1), "distinct shared PFN backing");
    }
    auto* nativeView = static_cast<uint8_t*>(openStatic(reinterpret_cast<UINT64>(base),
        count * kPage64KiB));
    CHECK(nativeView && nativeView != base, "independent contiguous view");
    XMemWorkingSetStatistics afterLease{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetTitle, &afterLease) &&
          afterLease.GameUsed == beforeAlias.GameUsed &&
          afterLease.GameAllocatedPhysicalPageCount == beforeAlias.GameAllocatedPhysicalPageCount,
          "independent section view must not duplicate title PFN accounting");
    CHECK(!openStatic(reinterpret_cast<UINT64>(alias), count * kPage64KiB),
          "reject non-32-bit streaming alias");
    CHECK(!openStatic(reinterpret_cast<UINT64>(base) + 1, kPage64KiB),
          "reject unaligned span");
    for (size_t i = 0; i < count; ++i) {
        CHECK(nativeView[i * kPage64KiB] == static_cast<uint8_t>(i + 1),
              "view crosses split title placeholders");
        nativeView[i * kPage64KiB + 1] = static_cast<uint8_t>(i + 10);
        CHECK(base[i * kPage64KiB + 1] == static_cast<uint8_t>(i + 10),
              "native view writes visible to title");
    }
    // Remapping a title view does not retarget the independent native view.
    // New imports of holes or physically discontinuous ranges must fail.
    CHECK(api.XMemMapPhysicalPages(base, 1, nullptr) == base, "temporarily unmap first page");
    CHECK(!openStatic(reinterpret_cast<UINT64>(base), count * kPage64KiB),
          "reject holes");
    CHECK(api.XMemMapPhysicalPages(base, 1, pfns + 1) == base, "remap wrong first PFN");
    CHECK(!openStatic(reinterpret_cast<UINT64>(base), count * kPage64KiB),
          "reject discontinuous section offsets");
    CHECK(nativeView[0] == 1 && base[0] == 2, "independent view retains original physical page");
    CHECK(api.XMemMapPhysicalPages(base, 1, pfns) == base, "restore first page");
    CHECK(api.XMemMapPhysicalPages(alias, count, nullptr) == alias, "unmap graphics alias");
    CHECK(VirtualFree(alias, 0, MEM_RELEASE), "release graphics alias");
    for (size_t i = 0; i < count; ++i) {
        auto* address = base + i * kPage64KiB;
        CHECK(api.XMemMapPhysicalPages(address, 1, nullptr) == address, "unmap graphics placeholder");
        CHECK(VirtualFree(address, 0, MEM_RELEASE), "release graphics placeholder");
    }
    CHECK(api.XMemFreePhysicalPages(count, pfns), "free graphics PFNs");
    CHECK(nativeView[0] == 1 && nativeView[1] == 10,
          "native alias survives title VA and PFN retirement");
    CHECK(!openStatic(reinterpret_cast<UINT64>(base), count * kPage64KiB),
          "reject retired title pool");
    CHECK(UnmapViewOfFile(nativeView), "release independent native view");
    std::puts("PASS: 32-bit split graphics pool and independent native shared backing");
    return true;
}

bool TestPhysicalPagesAndCompatBridge(HMODULE xmem, const XMemExports& api) {
    using QuerySpanFn = BOOL(WINAPI*)(const ULONG_PTR*, UINT16, SIZE_T, SIZE_T*);
    using WritePagesFn = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, const void*, SIZE_T);
    using ReadPagesFn = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, void*, SIZE_T);
    using TranslateAliasFn = UINT64(WINAPI*)(UINT64);
    using UpdateGpuMapFn = UpdateGpuPageMappingsFn;
    using QueryUmaRangeFn = DWORD(WINAPI*)(UINT64, SIZE_T, UINT64*);
    using GetMapGenFn = UINT64(WINAPI*)();
    using QueryIdentityFn = int(WINAPI*)(UINT64, UINT64, SIZE_T, UINT64*);
    using WriteCheckedFn = BOOL(WINAPI*)(UINT64, UINT64, UINT64, const void*, SIZE_T);
    using EnumCb = void(WINAPI*)(UINT64, UINT64, void*);
    using EnumFn = BOOL(WINAPI*)(const ULONG_PTR*, SIZE_T, UINT16, SIZE_T, EnumCb, void*);
    struct EnumHits { UINT64 va[8]{}; UINT64 bytes[8]{}; size_t n = 0; };
    EnumFn enumRanges = nullptr;
    QueryIdentityFn queryIdentity = nullptr;
    WriteCheckedFn writeChecked = nullptr;

    QuerySpanFn qSpan = nullptr;
    WritePagesFn wPages = nullptr;
    ReadPagesFn rPages = nullptr;
    TranslateAliasFn xlatAlias = nullptr;
    UpdateGpuMapFn updateGpuMap = nullptr;
    QueryUmaRangeFn queryUma = nullptr;
    GetMapGenFn getGen = nullptr;
    decltype(&XMemCompatTryGetStableMappingGeneration) tryGetStableGen = nullptr;
    decltype(&XMemCompatQueryPhysicalLayoutBatch) queryPhysicalLayout = nullptr;
    CHECK(ResolveSymbol(xmem, "XMemCompatQueryPhysicalPageSpan", qSpan) &&
          ResolveSymbol(xmem, "XMemCompatWritePhysicalPages", wPages) &&
          ResolveSymbol(xmem, "XMemCompatReadPhysicalPages", rPages) &&
          ResolveSymbol(xmem, "XMemCompatTranslateAliasAddress", xlatAlias) &&
          ResolveSymbol(xmem, "XMemCompatUpdateGpuPageMappingsV2", updateGpuMap) &&
          ResolveSymbol(xmem, "XMemCompatQueryUmaRange", queryUma) &&
          ResolveSymbol(xmem, "XMemCompatGetMappingGeneration", getGen) &&
          ResolveSymbol(xmem, "XMemCompatTryGetStableMappingGeneration", tryGetStableGen) &&
          ResolveSymbol(xmem, "XMemCompatQueryPhysicalLayoutBatch", queryPhysicalLayout) &&
          ResolveSymbol(xmem, "XMemCompatQueryMappedIdentity", queryIdentity) &&
          ResolveSymbol(xmem, "XMemCompatWriteMappedChecked", writeChecked),
          "missing XMemCompat* bridge exports");
    CHECK(ResolveSymbol(xmem, "XMemCompatEnumMappedRangesForPhysicalPages", enumRanges),
          "missing XMemCompatEnumMappedRangesForPhysicalPages");

    constexpr ULONG_PTR kPages = 8u;
    ULONG_PTR pfns[kPages]{};
    ULONG_PTR count = kPages;
    CHECK(api.XMemAllocatePhysicalPages(0x380u, &count, pfns) && count == kPages &&
          (pfns[0] & 0xFu) == 0u && pfns[1] == pfns[0] + 0x10u,
          "XMemAllocatePhysicalPages 64KiB failed");

    SIZE_T spanCount = 0u;
    constexpr UINT16 kOff = 0xE000u;
    constexpr SIZE_T kLen = 0x4000u;
    std::vector<uint8_t> src(kLen), dst(kLen, 0u);
    for (size_t i = 0u; i < kLen; ++i) src[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
    CHECK(qSpan(pfns, kOff, kLen, &spanCount) && spanCount == 2u &&
          wPages(pfns, spanCount, kOff, src.data(), kLen) &&
          rPages(pfns, spanCount, kOff, dst.data(), kLen) && dst == src,
          "XMemCompatWrite/ReadPhysicalPages cross-page span mismatch");

    auto* poolA = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPages * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    auto* poolB = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPages * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x03ull, PAGE_READWRITE | PAGE_GRAPHICS_READWRITE));
    CHECK(poolA && poolB, "Pool A/B reserve failed");

    const UINT64 gen0 = getGen();
    CHECK(api.XMemMapPhysicalPages(poolA, kPages, pfns) == poolA && getGen() > gen0,
          "XMemMapPhysicalPages Pool A failed");
    CHECK(enumRanges(nullptr, 0u, 0u, 0u, nullptr, nullptr) &&
          !enumRanges(pfns, 1u, 0u, 1u, nullptr, nullptr) && GetLastError() == ERROR_INVALID_PARAMETER,
          "Mapped-range enumeration requires a callback only for nonempty ranges");
    {
        auto* guarded = static_cast<ULONG_PTR*>(VirtualAlloc(nullptr, 2u * kPage4KiB,
            MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        CHECK(guarded != nullptr, "PFN array boundary allocation failed");
        auto* validPrefix = guarded + kPage4KiB / sizeof(ULONG_PTR) - 1u;
        *validPrefix = pfns[0];
        DWORD oldProtection = 0u;
        CHECK(VirtualProtect(validPrefix + 1u, kPage4KiB, PAGE_NOACCESS, &oldProtection),
              "PFN array tail protection failed");
        const auto cb = [](UINT64, UINT64, void* ctx) { ++*static_cast<size_t*>(ctx); };
        size_t callbacks = 0u;
        const std::vector<uint8_t> untouched(kLen, 0xA5u);
        dst = untouched;
        CHECK(!rPages(validPrefix, spanCount, kOff, dst.data(), kLen) &&
              GetLastError() == ERROR_INVALID_PARAMETER && dst == untouched,
              "Physical read must reject the unreadable PFN before touching the output");
        CHECK(!wPages(validPrefix, spanCount, kOff, untouched.data(), kLen) &&
              GetLastError() == ERROR_INVALID_PARAMETER &&
              std::memcmp(poolA + kOff, src.data(), kLen) == 0,
              "Physical write must reject the unreadable PFN before touching the mapping");
        CHECK(!enumRanges(validPrefix, spanCount, kOff, kLen, cb, &callbacks) &&
              GetLastError() == ERROR_INVALID_PARAMETER && callbacks == 0u,
              "Mapped-range enumeration must reject the unreadable PFN before callbacks");
        constexpr SIZE_T kPrefixBytes = kPage64KiB - kOff;
        CHECK(rPages(validPrefix, spanCount, kOff, dst.data(), kPrefixBytes) &&
              std::memcmp(dst.data(), src.data(), kPrefixBytes) == 0,
              "Physical read must not access PFNs beyond the requested bytes");
        CHECK(VirtualFree(guarded, 0u, MEM_RELEASE), "PFN array boundary release failed");
    }
    const UINT64 resolved = xlatAlias(reinterpret_cast<uintptr_t>(poolB) + kOff);
    CHECK(resolved == reinterpret_cast<uintptr_t>(poolA) + kOff &&
          std::memcmp(reinterpret_cast<const void*>(static_cast<uintptr_t>(resolved)), src.data(), kLen) == 0,
          "Pool B -> Pool A alias translation mismatch");

    UINT64 umaCpuVa = 0u;
    CHECK(queryUma(reinterpret_cast<uintptr_t>(poolA), kPage64KiB, &umaCpuVa) != 0u &&
          umaCpuVa == reinterpret_cast<uintptr_t>(poolA),
          "XMemCompatQueryUmaRange mapped check failed");
    const auto expectUma = [&](const void* address, const void* resolvedAddress) {
        UINT64 cpu = 0ull;
        return queryUma(reinterpret_cast<UINT64>(address), 4u, &cpu) == MEM_COMMIT &&
            cpu == reinterpret_cast<UINT64>(resolvedAddress);
    };
    const auto checkAlternatingPools = [&](SIZE_T offset, const void* resolvedB) {
        for (unsigned repeat = 0u; repeat < 4u; ++repeat) {
            if (!expectUma(poolA + offset, poolA + offset) ||
                !expectUma(poolB + offset, resolvedB)) return false;
        }
        return true;
    };
    CHECK(checkAlternatingPools(kOff, poolA + kOff), "Alternating pools lost a logical alias");

    UINT64 aliasIdentity = 0;
    CHECK(queryIdentity(reinterpret_cast<UINT64>(poolB) + kOff, resolved, 4, &aliasIdentity) == 1 &&
          aliasIdentity == pfns[0] + kOff / 4096, "Alias physical identity mismatch");
    const XMemCompatPhysicalAliasQuery logicalAlias{reinterpret_cast<UINT64>(poolB) + kOff, kLen};
    XMemCompatPhysicalLayoutSpan logicalSpan{};
    XMemCompatPhysicalAliasSlice logicalSlice{};
    UINT32 logicalCount = 0u;
    UINT64 logicalGen = 0ull;
    CHECK(queryPhysicalLayout(&logicalAlias, 1u, &logicalSpan, 1u, &logicalSlice, &logicalCount, &logicalGen) &&
          logicalCount == 1u && logicalGen == getGen() && logicalSpan.sourceOffset == 0ull &&
          logicalSpan.cpuVa == resolved && logicalSpan.bytes == kLen && logicalSpan.firstPfn == aliasIdentity,
          "Physical layout must follow a logical pool alias to the resolved VA");
    const ScarlettVmMappingOp mapOps[] = {{kIncrementing, 0u, 4u}};
    const ScarlettVmRange mapRange = {reinterpret_cast<uintptr_t>(poolB), 1u, 0u, mapOps};
    UINT64 mapped = 0u, unmapped = 0u;
    struct ChangedRanges {
        struct Range {
            UINT64 begin, end;
            bool map;
            UINT64 publicGeneration = 0ull;
            UINT64 stableGeneration = UINT64_MAX;
            BOOL stable = FALSE;
            bool rejectedPhysicalLayout = false;
            bool unrelatedVirtualQuery = false;
        };
        GetMapGenFn getGen;
        decltype(&XMemCompatTryGetStableMappingGeneration) tryGetStableGen;
        decltype(&XMemCompatQueryPhysicalLayoutBatch) queryPhysicalLayout;
        decltype(XMemExports::XMemVirtualQuery) queryVirtual;
        void* unrelatedPool;
        Range ranges[8]{};
        size_t count = 0;
        static void Report(void* ctx, uint64_t begin, uint64_t end, bool map) noexcept {
            auto& self = *static_cast<ChangedRanges*>(ctx);
            if (self.count < 8u) {
                auto& report = self.ranges[self.count++];
                report = {begin, end, map};
                // The XMem batch still owns mappingLock during this callback.
                report.publicGeneration = self.getGen();
                report.stable = self.tryGetStableGen(&report.stableGeneration);
                const XMemCompatPhysicalAliasQuery query{begin, static_cast<SIZE_T>(end - begin)};
                XMemCompatPhysicalAliasSlice slice{7u, 11u};
                UINT32 required = 1u;
                UINT64 generation = UINT64_MAX;
                report.rejectedPhysicalLayout =
                    !self.queryPhysicalLayout(&query, 1u, nullptr, 0u, &slice, &required, &generation) &&
                    required == 0u && generation == 0ull && slice.firstSpan == 7u && slice.spanCount == 11u;
                // The unrelated virtual metadata lookup does not need to
                // acquire the mapping lock that owns this callback.
                XMemBasicInformation mbi{};
                report.unrelatedVirtualQuery =
                    self.queryVirtual(GetCurrentProcess(), self.unrelatedPool, &mbi) &&
                    mbi.State == MEM_COMMIT && mbi.XMemFlags == 0x21ull;
            }
        }
    } changed{getGen, tryGetStableGen, queryPhysicalLayout, api.XMemVirtualQuery, poolA};
    const UINT64 beforeMapGen = getGen();
    UINT64 stableGen = 0ull;
    CHECK(tryGetStableGen(&stableGen) && stableGen == beforeMapGen,
          "Stable generation must match the public generation outside a batch");
    CHECK(updateGpuMap(1u, &mapRange, reinterpret_cast<uintptr_t>(poolA),
                       static_cast<UINT32>(kPages), 0u, &mapped, &unmapped, &ChangedRanges::Report, &changed) &&
          mapped == 4u && unmapped == 0u &&
          std::memcmp(poolB + kOff, src.data(), kLen) == 0,
          "XMemCompatUpdateGpuPageMappings coalesced MAP failed");
    CHECK(changed.count == 1u && changed.ranges[0].map &&
          changed.ranges[0].begin == reinterpret_cast<UINT64>(poolB) &&
          changed.ranges[0].end == reinterpret_cast<UINT64>(poolB) + 4u * kPage64KiB,
          "Publication must report the coalesced backing span");
    CHECK(changed.ranges[0].publicGeneration == beforeMapGen &&
          !changed.ranges[0].stable && changed.ranges[0].stableGeneration == 0ull &&
          changed.ranges[0].rejectedPhysicalLayout,
          "A published map must not validate cache hits with the active batch's frozen generation");
    CHECK(changed.ranges[0].unrelatedVirtualQuery,
          "Virtual metadata lookup failed inside an unrelated mapping publication");
    CHECK(checkAlternatingPools(kOff, poolB + kOff), "Alternating pools ignored a direct remap");
    CHECK(tryGetStableGen(&stableGen) && stableGen == getGen() && stableGen == beforeMapGen + 1ull,
          "The coalesced MAP batch must publish exactly one new generation");

    // Reverse section index: one PFN mapped at Pool A page 1 and Pool B page 1
    // must report both CPU aliases (DirectStorage write notification fan-out).
    {
        EnumHits hits{};
        const EnumCb cb = [](UINT64 va, UINT64 bytes, void* ctx) {
            auto* h = static_cast<EnumHits*>(ctx);
            if (h->n < 8u) { h->va[h->n] = va; h->bytes[h->n] = bytes; ++h->n; }
        };
        CHECK(enumRanges(pfns + 1, 1u, 0x100u, 0x200u, cb, &hits), "EnumMappedRanges failed");
        const UINT64 wantA = reinterpret_cast<UINT64>(poolA) + kPage64KiB + 0x100u;
        const UINT64 wantB = reinterpret_cast<UINT64>(poolB) + kPage64KiB + 0x100u;
        bool sawA = false, sawB = false;
        for (size_t i = 0u; i < hits.n; ++i) {
            sawA |= hits.va[i] == wantA && hits.bytes[i] == 0x200u;
            sawB |= hits.va[i] == wantB && hits.bytes[i] == 0x200u;
        }
        CHECK(sawA && sawB && hits.n == 2u, "EnumMappedRanges must report both Pool A/B aliases");
    }

    const ScarlettVmMappingOp unmapMid = {kNull, 0u, 1u};
    const ScarlettVmRange unmapRange = {reinterpret_cast<uintptr_t>(poolB) + kPage64KiB, 1u, 0u, &unmapMid};
    CHECK(updateGpuMap(1u, &unmapRange, reinterpret_cast<uintptr_t>(poolA),
                       static_cast<UINT32>(kPages), 0u, &mapped, &unmapped, nullptr, nullptr) &&
          mapped == 0u && unmapped == 1u,
          "XMemCompatUpdateGpuPageMappings mid-view UNMAP failed");
    CHECK(checkAlternatingPools(kPage64KiB, poolA + kPage64KiB),
          "Alternating pools kept a direct mapping after unmap");
    {
        EnumHits hits{};
        const EnumCb cb = [](UINT64 va, UINT64 bytes, void* ctx) {
            auto* h = static_cast<EnumHits*>(ctx);
            if (h->n < 8u) { h->va[h->n] = va; h->bytes[h->n] = bytes; ++h->n; }
        };
        CHECK(enumRanges(pfns + 1, 1u, 0x100u, 0x200u, cb, &hits),
              "EnumMappedRanges after UNMAP failed");
        const UINT64 wantA = reinterpret_cast<UINT64>(poolA) + kPage64KiB + 0x100u;
        CHECK(hits.n == 1u && hits.va[0] == wantA && hits.bytes[0] == 0x200u,
              "EnumMappedRanges retained an unmapped alias");
    }

    // Constant repeats the physical page; SKIP must preserve the preceding mapping.
    const ScarlettVmMappingOp repeatOps[] = {{kSkip, 0u, 1u}, {kConstant, 3u, 2u}};
    const ScarlettVmRange repeatRange = {reinterpret_cast<UINT64>(poolB), 2u, 0u, repeatOps};
    poolA[3u * kPage64KiB] = 0x6Bu;
    changed.count = 0u;
    const UINT64 beforeRemapGen = getGen();
    CHECK(updateGpuMap(1u, &repeatRange, reinterpret_cast<UINT64>(poolA),
                       static_cast<UINT32>(kPages), kNoHazard, &mapped, &unmapped,
                       &ChangedRanges::Report, &changed) &&
          mapped == 2u && unmapped == 0u &&
          poolB[kPage64KiB] == 0x6Bu && poolB[2u * kPage64KiB] == 0x6Bu,
          "Constant page index or skip failed");
    CHECK(changed.count == 2u, "The repeated PFN must be mapped in two runs");
    for (size_t i = 0u; i < changed.count; ++i) {
        const auto& report = changed.ranges[i];
        CHECK(report.map && report.publicGeneration == beforeRemapGen &&
              !report.stable && report.stableGeneration == 0ull,
              "Every real remap callback must see the same frozen public generation and reject a stable sample");
    }
    const UINT64 afterRemapGen = getGen();
    CHECK(tryGetStableGen(&stableGen) && stableGen == afterRemapGen && afterRemapGen == beforeRemapGen + 1ull,
          "Multiple remap runs must publish one public generation for the batch");
    CHECK(updateGpuMap(1u, &repeatRange, reinterpret_cast<UINT64>(poolA),
                       static_cast<UINT32>(kPages), kNoHazard, &mapped, &unmapped, nullptr, nullptr) &&
          tryGetStableGen(&stableGen) && stableGen == afterRemapGen && getGen() == afterRemapGen,
          "An identical remap must leave the public and stable generation unchanged");
    // Different virtual pointers can alias a physical page; force fresh loads.
    static_cast<volatile uint8_t*>(poolB)[2u * kPage64KiB] = 0x7Cu;
    CHECK(static_cast<volatile uint8_t*>(poolB)[kPage64KiB] == 0x7Cu &&
          static_cast<volatile uint8_t*>(poolA)[3u * kPage64KiB] == 0x7Cu,
          "Constant page aliases must share writes");
    const ScarlettVmMappingOp badOp = {kIncrementing, static_cast<UINT32>(kPages), 1u};
    const ScarlettVmRange badRange = {reinterpret_cast<UINT64>(poolB), 1u, 0u, &badOp};
    changed.count = 0;
    CHECK(!updateGpuMap(1u, &badRange, reinterpret_cast<UINT64>(poolA),
                        static_cast<UINT32>(kPages), 0u, &mapped, &unmapped, &ChangedRanges::Report, &changed) &&
          GetLastError() == ERROR_INVALID_PARAMETER && mapped == 0u && unmapped == 0u &&
          changed.count == 0u && poolB[kPage64KiB] == 0x7Cu, "Out-of-range source must fail without changing mappings");

    PVOID midVa[1] = {poolA + 2u * kPage64KiB};
    ULONG_PTR zeroPfn[1] = {0u};
    CHECK(api.XMemMapPhysicalPagesScatter(midVa, 1u, zeroPfn) &&
          api.XMemMapPhysicalPagesScatter(midVa, 1u, zeroPfn),
          "pfn==0 scatter unmap & idempotency failed");

    // A range containing one alias-only page and one directly mapped page
    // cannot be represented by a single translated CPU VA. Pool B page 5
    // intentionally names a different PFN than the same offset in pool A.
    CHECK(api.XMemMapPhysicalPages(poolB + 5 * kPage64KiB, 1, pfns + 7),
          "Mixed direct/alias mapping failed");
    poolA[5 * kPage64KiB] = 0x19u;
    poolB[5 * kPage64KiB] = 0x73u;
    const UINT64 mixedStart = reinterpret_cast<UINT64>(poolB + 4 * kPage64KiB);
    UINT64 mixedCpu = 0;
    CHECK(queryUma(mixedStart, 2 * kPage64KiB, &mixedCpu) == MEM_RESERVE,
          "Mixed UMA range must not select a single peer");
    CHECK(queryUma(mixedStart, kPage64KiB, &mixedCpu) == MEM_COMMIT &&
          mixedCpu == reinterpret_cast<UINT64>(poolA + 4 * kPage64KiB),
          "Alias-only page resolution failed");
    CHECK(queryUma(mixedStart + kPage64KiB, kPage64KiB, &mixedCpu) == MEM_COMMIT &&
          mixedCpu == mixedStart + kPage64KiB &&
          *reinterpret_cast<const uint8_t*>(mixedCpu) == 0x73u,
          "Direct page must take precedence over peer PFN");
    CHECK(queryUma(mixedStart, 2 * kPage64KiB, &mixedCpu) == MEM_RESERVE &&
          poolA[5 * kPage64KiB] == 0x19u,
          "Warm UMA cache must preserve mixed mapping semantics");

    api.XMemMapPhysicalPages(poolB, kPages, nullptr);
    api.XMemMapPhysicalPages(poolA, kPages, nullptr);
    VirtualFree(poolB, 0, MEM_RELEASE);
    VirtualFree(poolA, 0, MEM_RELEASE);

    auto* streamPool = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, 3u * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    CHECK(streamPool &&
          api.XMemMapPhysicalPages(streamPool + 2u * kPage64KiB, 1u, pfns + 2u) &&
          api.XMemMapPhysicalPages(streamPool, 1u, pfns) &&
          api.XMemMapPhysicalPages(streamPool, 1u, nullptr), "Streaming slot setup failed");
    // A later VA query drains any deferred unmap. The 64 KiB slot stays
    // isolated while a neighboring view keeps the reservation active.
    XMemBasicInformation streamInfo{};
    MEMORY_BASIC_INFORMATION streamNative{};
    CHECK(api.XMemVirtualQuery(GetCurrentProcess(), streamPool, &streamInfo) &&
          VirtualQuery(streamPool, &streamNative, sizeof(streamNative)) &&
          streamNative.State == MEM_RESERVE && streamNative.RegionSize == kPage64KiB,
          "Streaming slot must stay isolated after unmap and drain");
    CHECK(api.XMemMapPhysicalPages(streamPool, 2u, pfns) &&
          api.XMemMapPhysicalPages(streamPool, 3u, nullptr) &&
          VirtualFree(streamPool, 0u, MEM_RELEASE),
          "Larger mapping must rejoin slots and final unmap must restore whole release");

    CHECK(api.XMemFreePhysicalPages(kPages, pfns), "XMemFreePhysicalPages failed");

    // Exhaust the fixed fast-pool table with live reservations; the slow
    // resolver must preserve the same mixed direct/alias semantics.
    PVOID filler[32]{}; // kMaxFastPlaceholderPools
    for (auto& ptr : filler) {
        ptr = api.XMemVirtualAlloc(nullptr, 3 * kPage64KiB,
            MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE);
        CHECK(ptr, "Fast pool filler allocation failed");
    }
    ULONG_PTR slowPfns[3]{}, slowCount = 3;
    CHECK(api.XMemAllocatePhysicalPages(kXboxMem64kPages | PAGE_READWRITE, &slowCount, slowPfns) &&
          slowCount == 3, "Slow pool PFN allocation failed");
    auto* slowA = static_cast<uint8_t*>(api.XMemVirtualAlloc(nullptr, 2 * kPage64KiB,
        MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    auto* slowB = static_cast<uint8_t*>(api.XMemVirtualAlloc(nullptr, 2 * kPage64KiB,
        MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    CHECK(slowA && slowB && api.XMemMapPhysicalPages(slowA, 2, slowPfns) &&
          api.XMemMapPhysicalPages(slowB + kPage64KiB, 1, slowPfns + 2),
          "Slow pool mapping failed");
    const auto slowVa = reinterpret_cast<UINT64>(slowB);
    CHECK(queryUma(slowVa, 2 * kPage64KiB, &umaCpuVa) == MEM_RESERVE,
          "Slow pool must reject a contiguous mixed mapping");
    CHECK(queryUma(slowVa, kPage64KiB, &umaCpuVa) == MEM_COMMIT &&
          umaCpuVa == reinterpret_cast<UINT64>(slowA) && xlatAlias(slowVa) == umaCpuVa,
          "Slow pool alias resolution differs between bridge exports");
    CHECK(queryUma(slowVa + kPage64KiB, kPage64KiB, &umaCpuVa) == MEM_COMMIT &&
          umaCpuVa == slowVa + kPage64KiB, "Slow pool direct mapping lost precedence");
    CHECK(api.XMemMapPhysicalPages(slowB, 2, nullptr) &&
          api.XMemMapPhysicalPages(slowA, 2, nullptr) &&
          VirtualFree(slowB, 0, MEM_RELEASE) && VirtualFree(slowA, 0, MEM_RELEASE) &&
          api.XMemFreePhysicalPages(3, slowPfns), "Slow pool cleanup failed");
    for (auto ptr : filler) CHECK(VirtualFree(ptr, 0, MEM_RELEASE), "Fast pool filler cleanup failed");
    std::puts("PASS: fast-pool overflow uses the same UMA alias and mixed-range rules");

    ULONG_PTR pfn2m = 0u, cnt2m = 1u;
    CHECK(api.XMemAllocatePhysicalPages(kXboxMem2MbPages | PAGE_READWRITE, &cnt2m, &pfn2m) && cnt2m == 1u,
          "2 MiB XMemAllocatePhysicalPages failed");
    auto* va2m = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPage2MiB, MEM_RESERVE | kXboxMem2MbPages, 0x23ull, PAGE_READWRITE));
    CHECK(va2m && api.XMemMapPhysicalPages(va2m, 1u, &pfn2m), "2 MiB XMemMapPhysicalPages failed");
    va2m[0] = 0x5Au;
    va2m[kPage2MiB - 1u] = 0xA5u;
    auto* gpu2m = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, 2u * kPage2MiB, MEM_RESERVE | kXboxMem2MbPages, 0x23ull,
        PAGE_READWRITE | PAGE_GRAPHICS_READWRITE));
    CHECK(gpu2m, "2 MiB destination reserve");
    const ScarlettVmMappingOp map2m = {kConstant, 0u, 2u};
    const ScarlettVmRange range2m = {reinterpret_cast<UINT64>(gpu2m), 1u, 0u, &map2m};
    CHECK(updateGpuMap(1u, &range2m, reinterpret_cast<UINT64>(va2m), 1u,
                       k2MiB, &mapped, &unmapped, nullptr, nullptr) && mapped == 64u && unmapped == 0u,
          "2 MiB constant mapping");
    CHECK(gpu2m[0] == 0x5Au && gpu2m[kPage2MiB - 1u] == 0xA5u &&
          gpu2m[kPage2MiB] == 0x5Au && gpu2m[2u * kPage2MiB - 1u] == 0xA5u,
          "2 MiB mapping must repeat the whole page");
    static_cast<volatile uint8_t*>(gpu2m)[2u * kPage2MiB - 1u] = 0x4Bu;
    CHECK(static_cast<volatile uint8_t*>(va2m)[kPage2MiB - 1u] == 0x4Bu &&
          static_cast<volatile uint8_t*>(gpu2m)[kPage2MiB - 1u] == 0x4Bu,
          "2 MiB mapping CPU coherency");
    const ScarlettVmMappingOp unmap2m = {kNull, 0u, 2u};
    const ScarlettVmRange clear2m = {reinterpret_cast<UINT64>(gpu2m), 1u, 0u, &unmap2m};
    CHECK(updateGpuMap(1u, &clear2m, 0u, 0u, k2MiB, &mapped, &unmapped, nullptr, nullptr) &&
          mapped == 0u && unmapped == 64u && VirtualFree(gpu2m, 0, MEM_RELEASE),
          "2 MiB null mapping without source pool");
    CHECK(api.XMemMapPhysicalPages(va2m, 1u, nullptr) && VirtualFree(va2m, 0, MEM_RELEASE) &&
          api.XMemFreePhysicalPages(1u, &pfn2m), "2 MiB cleanup failed");

    // Same virtual address, different live physical allocation.
    ULONG_PTR ids[2]{}, idCount = 2;
    CHECK(api.XMemAllocatePhysicalPages(kXboxMem64kPages | PAGE_READWRITE, &idCount, ids) && idCount == 2,
          "Identity test allocation failed");
    auto* page = static_cast<uint8_t*>(api.XMemVirtualAlloc(nullptr, kPage64KiB,
        MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    CHECK(page && api.XMemMapPhysicalPages(page, 1, ids), "Identity test map failed");
    const UINT64 addr = reinterpret_cast<UINT64>(page);
    UINT64 oldIdentity = 0, newIdentity = 0;
    CHECK(queryIdentity(addr + 4096, addr + 4096, 4, &oldIdentity) == 1 &&
          oldIdentity == ids[0] + 1, "Initial physical identity incorrect");
    const UINT32 value = 0x12345678u;
    CHECK(writeChecked(addr + 4096, addr + 4096, oldIdentity, &value, sizeof(value)) &&
          *reinterpret_cast<UINT32*>(page + 4096) == value, "Checked physical write failed");
    CHECK(api.XMemMapPhysicalPages(page, 1, nullptr) &&
          api.XMemMapPhysicalPages(page, 1, ids + 1), "Identity test remap failed");
    CHECK(queryIdentity(addr + 4096, addr + 4096, 4, &newIdentity) == 1 &&
          newIdentity != oldIdentity, "Same-address remap must change identity");
    const UINT32 sentinel = 0xaabbccddu;
    *reinterpret_cast<UINT32*>(page + 4096) = sentinel;
    CHECK(!writeChecked(addr + 4096, addr + 4096, oldIdentity, &value, sizeof(value)) &&
          *reinterpret_cast<UINT32*>(page + 4096) == sentinel, "Stale publication corrupted replacement page");
    CHECK(api.XMemFreePhysicalPages(1, ids + 1), "Free mapped physical page failed");
    CHECK(queryIdentity(addr + 4096, addr + 4096, 4, &newIdentity) == -1 &&
          !writeChecked(addr + 4096, addr + 4096, ids[1] + 1, &value, sizeof(value)),
          "Freed PFN accepted through retained OS view");
    const XMemCompatPhysicalAliasQuery staleWindow{addr, kPage64KiB};
    CHECK(queryPhysicalLayout(&staleWindow, 1u, &logicalSpan, 1u, &logicalSlice, &logicalCount, &logicalGen) &&
          logicalCount == 1u && logicalSpan.bytes == kPage64KiB && !logicalSpan.firstPfn && !logicalSpan.cpuVa,
          "Physical layout must leave a hole for a freed PFN behind a retained OS view");
    CHECK(api.XMemMapPhysicalPages(page, 1, nullptr) && VirtualFree(page, 0, MEM_RELEASE) &&
          api.XMemFreePhysicalPages(1, ids), "Identity test cleanup failed");
    std::puts("PASS: stale GPU write rejected after same-VA physical remap and PFN free");

    // Physical backing identity must survive a change in OS view shape.
    // Explicitly map two adjacent PFNs separately, then alias them in one view.
    ULONG_PTR contiguous[3]{}, contiguousCount = 3;
    CHECK(api.XMemAllocatePhysicalPages(kXboxMem64kPages | PAGE_READWRITE,
              &contiguousCount, contiguous) && contiguousCount == 3,
          "Contiguous identity allocation failed");
    auto reserveSpan = [&]() {
        return static_cast<uint8_t*>(api.XMemVirtualAlloc(nullptr, 2 * kPage64KiB,
            MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    };
    auto* split = reserveSpan();
    auto* aliasSpan = reserveSpan();
    CHECK(split && aliasSpan, "Contiguous identity reserve failed");
    CHECK(api.XMemMapPhysicalPages(split, 1, contiguous) == split &&
          api.XMemMapPhysicalPages(split + kPage64KiB, 1, contiguous + 1) == split + kPage64KiB &&
          api.XMemMapPhysicalPages(aliasSpan, 2, contiguous) == aliasSpan,
          "Contiguous identity map failed");
    const UINT64 splitVa = reinterpret_cast<UINT64>(split);
    const UINT64 aliasVa = reinterpret_cast<UINT64>(aliasSpan);
    UINT64 splitIdentity = 0, contiguousAliasIdentity = 0;
    CHECK(queryIdentity(splitVa, splitVa, 2 * kPage64KiB, &splitIdentity) == 1 &&
          queryIdentity(aliasVa, aliasVa, 2 * kPage64KiB, &contiguousAliasIdentity) == 1 &&
          splitIdentity == contiguous[0] && contiguousAliasIdentity == splitIdentity,
          "Identical physical span across split views and direct alias");
    const UINT64 crossVa = splitVa + kPage64KiB - 4;
    UINT64 crossIdentity = 0;
    CHECK(queryIdentity(crossVa, crossVa, 8, &crossIdentity) == 1,
          "Cross-view identity failed");
    const UINT32 crossWords[2]{0x13579bdfu, 0x2468ace0u};
    CHECK(writeChecked(crossVa, crossVa, crossIdentity, crossWords, sizeof(crossWords)) &&
          std::memcmp(aliasSpan + kPage64KiB - 4, crossWords, sizeof(crossWords)) == 0,
          "Cross-view write must reach same physical backing");
    // A matching first PFN is insufficient when the second page changes.
    CHECK(api.XMemMapPhysicalPages(split + kPage64KiB, 1, nullptr) == split + kPage64KiB,
          "Split unmap failed");
    CHECK(queryIdentity(splitVa, splitVa, 2 * kPage64KiB, &splitIdentity) == -1,
          "Hole accepted as contiguous physical backing");
    CHECK(api.XMemMapPhysicalPages(split + kPage64KiB, 1, contiguous + 2) == split + kPage64KiB,
          "Split remap failed");
    CHECK(queryIdentity(splitVa, splitVa, 2 * kPage64KiB, &splitIdentity) == -1 &&
          !writeChecked(crossVa, crossVa, crossIdentity, crossWords, sizeof(crossWords)),
          "Discontinuous PFNs accepted with matching first page");
    CHECK(api.XMemMapPhysicalPages(split, 2, nullptr) &&
          api.XMemMapPhysicalPages(aliasSpan, 2, nullptr) &&
          VirtualFree(split, 0, MEM_RELEASE) && VirtualFree(aliasSpan, 0, MEM_RELEASE) &&
          api.XMemFreePhysicalPages(3, contiguous), "Contiguous identity cleanup failed");
    std::puts("PASS: canonical physical span across split views, aliases, holes and remaps");
    std::puts("PASS: Physical pages (64KiB/2MiB), scatter/pfn==0 unmap, CompatUpdateGpuPageMappings, and UMA bridge verified");
    return true;
}

bool TestPhysicalMapBatchRollback(const XMemExports& api) {
    // The final failing slot follows both inline and overflow journal entries.
    constexpr ULONG_PTR kPages = 66u;
    constexpr UINT64 kSentinel = 0x94A50DF8BB6288C1ull;
    ULONG_PTR firstPfn = 0u;
    ULONG_PTR secondPfn = 0u;
    ULONG_PTR count = 1u;
    CHECK(api.XMemAllocatePhysicalPages(kXboxXMemStdBwPref, &count, &firstPfn) && count == 1u,
          "Batch rollback primary page allocation failed");
    count = 1u;
    CHECK(api.XMemAllocatePhysicalPages(kXboxXMemStdBwPref, &count, &secondPfn) && count == 1u,
          "Batch rollback second section allocation failed");

    auto* base = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPages * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    CHECK(base && api.XMemMapPhysicalPages(base, 1u, &secondPfn) == base,
          "Batch rollback sentinel mapping failed");
    auto* sentinel = reinterpret_cast<volatile UINT64*>(base);
    *sentinel = kSentinel;

    PVOID addresses[kPages]{};
    ULONG_PTR pfns[kPages]{};
    for (ULONG_PTR i = 0u; i < kPages; ++i) {
        addresses[i] = base + i * kPage64KiB;
        pfns[i] = (i % 2u == 0u) ? firstPfn : secondPfn;
    }
    const auto isReserved = [](PVOID address) noexcept {
        MEMORY_BASIC_INFORMATION info{};
        return VirtualQuery(address, &info, sizeof(info)) == sizeof(info) && info.State == MEM_RESERVE;
    };
    pfns[kPages - 1u] = (std::numeric_limits<ULONG_PTR>::max)();
    CHECK(!api.XMemMapPhysicalPages(base, kPages, pfns) && GetLastError() == ERROR_INVALID_PARAMETER &&
          *sentinel == kSentinel && isReserved(addresses[1]),
          "Contiguous invalid tail PFN replaced an existing view");
    CHECK(!api.XMemMapPhysicalPagesScatter(addresses, kPages, pfns) &&
          GetLastError() == ERROR_INVALID_PARAMETER && *sentinel == kSentinel && isReserved(addresses[1]),
          "Scatter invalid tail PFN replaced an existing view");

    CHECK(api.XMemMapPhysicalPages(base, 1u, nullptr) == base, "Batch rollback sentinel unmap failed");
    pfns[kPages - 1u] = secondPfn;
    auto* lastAddress = base + (kPages - 1u) * kPage64KiB;
    addresses[kPages - 1u] = lastAddress + 1u;
    CHECK(!api.XMemMapPhysicalPagesScatter(addresses, kPages, pfns) && GetLastError() == ERROR_INVALID_ADDRESS,
          "Scatter did not report the failing misaligned tail view");
    addresses[kPages - 1u] = lastAddress;
    CHECK(std::all_of(addresses, addresses + kPages, isReserved),
          "Scatter left mapped views after rollback past the inline journal");

    pfns[1] = firstPfn;
    pfns[2] = 0u;
    CHECK(api.XMemMapPhysicalPagesScatter(addresses, 3u, pfns) && isReserved(addresses[2]),
          "Scatter retry with repeated and zero PFNs failed");
    *sentinel = kSentinel;
    CHECK(*reinterpret_cast<volatile UINT64*>(addresses[1]) == kSentinel,
          "Repeated PFNs did not share their backing after rollback");
    CHECK(api.XMemMapPhysicalPagesScatter(addresses, 3u, nullptr) && VirtualFree(base, 0u, MEM_RELEASE) &&
          api.XMemFreePhysicalPages(1u, &firstPfn) && api.XMemFreePhysicalPages(1u, &secondPfn),
          "Batch rollback test cleanup failed");
    std::puts("PASS: Contiguous and scatter invalid tails, large scatter rollback, aliases and zero PFNs");
    return true;
}

bool TestWriteWatch(HMODULE xmem, const XMemExports& api) {
    PfnXMemCompatQueryWriteWatch queryWw = nullptr;
    PfnXMemCompatHasWriteWatch hasWw = nullptr;
    CHECK(ResolveSymbol(xmem, "XMemCompatQueryWriteWatch", queryWw) &&
          ResolveSymbol(xmem, "XMemCompatHasWriteWatch", hasWw),
          "missing XMemCompat*WriteWatch exports");

    void* dirty[16]{};
    const auto drainAndReset = [&](const void* addr, SIZE_T sz) -> bool {
        for (size_t iter = 0u; iter < 64u; ++iter) {
            ULONG_PTR n = std::size(dirty);
            if (queryWw(addr, sz, dirty, &n, TRUE) == FALSE) {
                return false;
            }
            if (n < std::size(dirty)) {
                return true;
            }
        }
        return false;
    };

    ULONG_PTR cnt = 16u;
    CHECK(hasWw(nullptr, kPage4KiB) == FALSE &&
          queryWw(nullptr, kPage4KiB, dirty, &cnt, FALSE) == FALSE && cnt == 0u,
          "WriteWatch null argument safety");

    auto* buf = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, 16u * kPage4KiB, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, 1ull, PAGE_READWRITE));
    CHECK(buf != nullptr && hasWw(buf, 16u * kPage4KiB) == TRUE, "MEM_WRITE_WATCH registration failed");
    CHECK(drainAndReset(buf, 16u * kPage4KiB), "initial WriteWatch reset failed");
    cnt = 16u;
    CHECK(queryWw(buf, 16u * kPage4KiB, dirty, &cnt, FALSE) == TRUE && cnt == 0u,
          "expected 0 dirty pages after reset");

    buf[2u * kPage4KiB + 7u] = 0x11u;
    buf[11u * kPage4KiB + 3u] = 0x22u;
    void* nativePage = nullptr;
    ULONG_PTR nativeCount = 1u;
    DWORD granularity = 0u;
    cnt = 1u;
    CHECK(GetWriteWatch(0u, buf, 16u * kPage4KiB, &nativePage, &nativeCount, &granularity) == 0u &&
          nativeCount == 1u && granularity == kPage4KiB &&
          queryWw(buf, 16u * kPage4KiB, dirty, &cnt, FALSE) &&
          cnt == nativeCount && dirty[0] == nativePage,
          "A full write-watch buffer must preserve the OS partial success result");
    cnt = 16u;
    CHECK(queryWw(buf, 16u * kPage4KiB, dirty, &cnt, TRUE) == TRUE && cnt == 2u &&
          dirty[0] == buf + 2u * kPage4KiB && dirty[1] == buf + 11u * kPage4KiB,
          "expected exact 2 dirty 4KiB pages");
    cnt = 16u;
    CHECK(queryWw(buf, 16u * kPage4KiB, dirty, &cnt, FALSE) == TRUE && cnt == 0u,
          "resetAfterQuery=TRUE did not clear dirty pages");
    buf[2u * kPage4KiB + 7u] = 0x33u;
    buf[11u * kPage4KiB + 3u] = 0x44u;
    cnt = 1u;
    CHECK(queryWw(buf, 16u * kPage4KiB, dirty, &cnt, TRUE) &&
          cnt == 1u && dirty[0] == buf + 2u * kPage4KiB,
          "A full reset query must return the first dirty page");
    cnt = 16u;
    CHECK(queryWw(buf, 16u * kPage4KiB, dirty, &cnt, TRUE) &&
          cnt == 1u && dirty[0] == buf + 11u * kPage4KiB,
          "A later query must retain the dirty page omitted by the full reset");
    VirtualFree(buf, 0, MEM_RELEASE);

    auto* plain = static_cast<uint8_t*>(VirtualAlloc(nullptr, kPage4KiB, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(plain != nullptr && hasWw(plain, kPage4KiB) == FALSE, "non-watched buffer must report FALSE");
    VirtualFree(plain, 0, MEM_RELEASE);

    // Auto-WriteWatch coverage for write-combined, 64 KiB mappable private commit,
    // MEM_REPLACE_PLACEHOLDER private pages, and physical 64 KiB XMemAlloc.
    auto* wcBuf = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, 4u * kPage4KiB, MEM_RESERVE | MEM_COMMIT, 1ull, PAGE_READWRITE | PAGE_WRITECOMBINE));
    CHECK(wcBuf != nullptr && hasWw(wcBuf, 4u * kPage4KiB) == TRUE && drainAndReset(wcBuf, 4u * kPage4KiB),
          "WC XMemVirtualAlloc auto write-watch failed");
    wcBuf[kPage4KiB] = 0x5Au;
    cnt = 16u;
    CHECK(queryWw(wcBuf, 4u * kPage4KiB, dirty, &cnt, TRUE) == TRUE && cnt == 1u &&
          dirty[0] == wcBuf + kPage4KiB,
          "WC XMemVirtualAlloc dirty detection failed");
    VirtualFree(wcBuf, 0, MEM_RELEASE);

    constexpr ULONGLONG kXboxXMemMappable = 0x00000020ull;
    auto* mappable64k = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPage64KiB, MEM_RESERVE | MEM_COMMIT | kXboxMem64kPages,
        1ull | kXboxXMemMappable, PAGE_READWRITE));
    CHECK(mappable64k != nullptr && hasWw(mappable64k, kPage64KiB) == TRUE && drainAndReset(mappable64k, kPage64KiB),
          "64KiB committed XMEM_MAPPABLE auto write-watch failed");
    mappable64k[3u * kPage4KiB] = 0x33u;
    cnt = 16u;
    CHECK(queryWw(mappable64k, kPage64KiB, dirty, &cnt, TRUE) == TRUE && cnt == 1u &&
          dirty[0] == mappable64k + 3u * kPage4KiB,
          "64KiB committed XMEM_MAPPABLE dirty detection failed");
    VirtualFree(mappable64k, 0, MEM_RELEASE);

    void* phBase = api.XMemVirtualAlloc(
        nullptr, kPage64KiB, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, 1ull, PAGE_NOACCESS);
    CHECK(phBase != nullptr, "placeholder reserve for write-watch test failed");
    auto* replaced = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        phBase, kPage64KiB, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER | MEM_COMMIT, 1ull, PAGE_READWRITE));
    CHECK(replaced == phBase && hasWw(replaced, kPage64KiB) == TRUE && drainAndReset(replaced, kPage64KiB),
          "MEM_REPLACE_PLACEHOLDER auto write-watch failed");
    replaced[5u * kPage4KiB] = 0x77u;
    cnt = 16u;
    CHECK(queryWw(replaced, kPage64KiB, dirty, &cnt, TRUE) == TRUE && cnt == 1u &&
          dirty[0] == replaced + 5u * kPage4KiB,
          "MEM_REPLACE_PLACEHOLDER dirty detection failed");
    CHECK(VirtualFree(replaced, kPage64KiB, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != FALSE,
          "MEM_PRESERVE_PLACEHOLDER release failed");
    cnt = 16u;
    CHECK(queryWw(replaced, kPage64KiB, dirty, &cnt, FALSE) == FALSE &&
          hasWw(replaced, kPage64KiB) == FALSE,
          "stale replaced placeholder write-watch region was not pruned");
    VirtualFree(phBase, 0, MEM_RELEASE);

    const ULONGLONG phys64kAttrs = MakeXAllocAttributes(
        1u, 6u, kXAllocMemTypeGraphicsWriteCombine, kXAllocPageSize64Kb, kXAllocAlignmentAny, false);
    auto* physAlloc = static_cast<uint8_t*>(api.XMemAlloc(kPage64KiB, phys64kAttrs));
    CHECK(physAlloc != nullptr && hasWw(physAlloc, kPage64KiB) == TRUE && drainAndReset(physAlloc, kPage64KiB),
          "physical 64KiB XMemAlloc auto write-watch failed");
    physAlloc[kPage4KiB] = 0x99u;
    cnt = 16u;
    CHECK(queryWw(physAlloc, kPage64KiB, dirty, &cnt, TRUE) == TRUE && cnt == 1u &&
          dirty[0] == physAlloc + kPage4KiB,
          "physical 64KiB XMemAlloc dirty detection failed");
    int(WINAPI* queryIdentity)(UINT64, UINT64, SIZE_T, UINT64*) = nullptr;
    UINT64 privId = 0xDEADBEEFull;
    const UINT64 privVa = reinterpret_cast<UINT64>(physAlloc);
    CHECK(ResolveSymbol(xmem, "XMemCompatQueryMappedIdentity", queryIdentity) &&
          queryIdentity(privVa, privVa, kPage4KiB, &privId) == 0 && privId == 0ull,
          "XMemCompatQueryMappedIdentity kind=0 check failed");
    api.XMemFree(physAlloc, phys64kAttrs);

    std::puts("PASS: XMemCompat*WriteWatch (dirty 4KiB detection, reset-on-query, non-watched FALSE fallback) verified");
    return true;
}

bool TestGdkxAttributesAndRegionMetadata(HMODULE xmem, const XMemExports& api) {
    PfnXMemCompatQueryRegionMetadata queryMeta = nullptr;
    CHECK(ResolveSymbol(xmem, "XMemCompatQueryRegionMetadata", queryMeta),
          "missing XMemCompatQueryRegionMetadata export");

    XMEM_COMPAT_REGION_METADATA meta{};
    CHECK(queryMeta(0ull, nullptr) == FALSE, "null outMetadata must fail");
    meta.structSize = 4u;
    CHECK(queryMeta(0x10000ull, &meta) == FALSE, "undersized structSize must fail");
    meta = {};
    CHECK(queryMeta(0ull, &meta) == FALSE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_UNKNOWN &&
          meta.memoryType == XMEM_COMPAT_MEMORY_TYPE_NONE,
          "zero address must return UNKNOWN");

    auto* untracked = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, kPage4KiB, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(untracked != nullptr, "plain VirtualAlloc failed");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(untracked), &meta) == FALSE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_UNKNOWN &&
          meta.memoryType == XMEM_COMPAT_MEMORY_TYPE_NONE,
          "untracked VirtualAlloc must return FALSE/UNKNOWN");
    VirtualFree(untracked, 0, MEM_RELEASE);

    // 1) GDKX XMemAlloc heap vs graphics/physical memory types, alignments, and 32-bit mapping.
    const ULONGLONG heapAttrs = MakeXAllocAttributes(
        128u, 0x2AAAu, kXAllocMemTypeHeapCacheable, kXAllocPageSize4Kb, kXAllocAlignment64, false);
    auto* heapPtr = static_cast<uint8_t*>(api.XMemAlloc(512u, heapAttrs));
    CHECK(heapPtr != nullptr && (reinterpret_cast<uintptr_t>(heapPtr) % 64u) == 0u,
          "GDKX heap allocation failed");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(heapPtr), &meta) == TRUE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_XMEM_ALLOC_HEAP &&
          meta.memoryType == kXAllocMemTypeHeapCacheable &&
          meta.xmemFlags == kXboxXMemCpu &&
          meta.originalProtect == PAGE_READWRITE &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_COMMITTED) != 0u &&
          meta.regionBase == reinterpret_cast<UINT64>(heapPtr) &&
          meta.regionSize == 512u,
          "heap XMemAlloc region metadata mismatch");
    api.XMemFree(heapPtr, heapAttrs);
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(heapPtr), &meta) == FALSE,
          "freed heap XMemAlloc must not remain queryable");

    struct MemTypeCase {
        uint32_t memType;
        uint32_t pageSizeCode;
        uint32_t alignCode;
        bool addr32Bit;
        ULONGLONG upperReservedBits;
        SIZE_T expectedAlign;
        ULONGLONG expectedXMemFlags;
        DWORD expectedProtect;
    };
    const MemTypeCase mtCases[] = {
        // Graphics memory types (0x1..0x6, 0xA..0xC) -> XMEM_GRAPHICS + exact protection semantics.
        {kXAllocMemTypeGraphicsWriteCombine, kXAllocPageSize4Kb, kXAllocAlignment4K, false, 0ull,
         kPage4KiB, kXboxXMemGraphics, PAGE_READWRITE | PAGE_WRITECOMBINE | kXboxPageGpuReadWrite},
        {kXAllocMemTypeGraphicsWriteCombineGpuReadOnly, kXAllocPageSize4Kb, kXAllocAlignment4K, false, 0ull,
         kPage4KiB, kXboxXMemGraphics, PAGE_READWRITE | PAGE_WRITECOMBINE | kXboxPageGpuReadOnly},
        {kXAllocMemTypeGraphicsCacheable, kXAllocPageSize4Kb, kXAllocAlignment64K, false, 0ull,
         kPage64KiB, kXboxXMemGraphics, PAGE_READWRITE | kXboxPageGpuReadWrite | kXboxPageGpuCoherent},
        {kXAllocMemTypeGraphicsCacheableNonCoherentGpuReadOnly, kXAllocPageSize4Kb, kXAllocAlignment64K, false, 0ull,
         kPage64KiB, kXboxXMemGraphics, PAGE_READWRITE | kXboxPageGpuReadOnly},
        {kXAllocMemTypeGraphicsCommandBufferWriteCombine, kXAllocPageSize4Kb, kXAllocAlignment4K, false, 0ull,
         kPage4KiB, kXboxXMemGraphics, PAGE_READWRITE | PAGE_WRITECOMBINE | kXboxPageGpuExecuteRead},
        {kXAllocMemTypeGraphicsCommandBufferCacheable, kXAllocPageSize4Kb, kXAllocAlignment4K, false, 0ull,
         kPage4KiB, kXboxXMemGraphics, PAGE_READWRITE | kXboxPageGpuExecuteRead | kXboxPageGpuCoherent},
        {kXAllocMemTypeGraphicsGpuUncached, kXAllocPageSize4Kb, kXAllocAlignment4K, false, 0ull,
         kPage4KiB, kXboxXMemGraphics, PAGE_READWRITE | kXboxPageGpuReadWrite | kXboxPageGpuNoCache},
        {kXAllocMemTypeGraphicsShaderCacheableNonCoherent, kXAllocPageSize4Kb, kXAllocAlignment4K, false, 0ull,
         kPage4KiB, kXboxXMemGraphics, PAGE_READWRITE | kXboxPageGpuReadWrite},
        {kXAllocMemTypeGraphicsExecutableWriteCombine, kXAllocPageSize2Mb, kXAllocAlignment4, false, 0ull,
         kPage2MiB, kXboxXMemGraphics | kXboxXMem2MbAlign, PAGE_READWRITE | PAGE_WRITECOMBINE | kXboxPageGpuExecuteRead},
        // Physical CPU memory types (0x7..0x9) -> XMEM_CPU (NOT XMEM_GRAPHICS) + WC/NC preserved.
        {kXAllocMemTypePhysicalCacheable, kXAllocPageSize4Kb, kXAllocAlignment512K, false, 0ull,
         kPage512KiB, kXboxXMemCpu, PAGE_READWRITE},
        {kXAllocMemTypePhysicalWriteCombine, kXAllocPageSize4Kb, kXAllocAlignment64K, false, 0ull,
         kPage64KiB, kXboxXMemCpu, PAGE_READWRITE | PAGE_WRITECOMBINE},
        {kXAllocMemTypePhysicalUncached, kXAllocPageSize4Kb, kXAllocAlignment4K, false, 0ull,
         kPage4KiB, kXboxXMemCpu, PAGE_READWRITE | PAGE_NOCACHE},
        // Reserved memory types (0xD, 0xF) -> XMEM_CPU (NOT XMEM_GRAPHICS).
        {0xDu, kXAllocPageSize4Kb, kXAllocAlignment4K, false, 0ull,
         kPage4KiB, kXboxXMemCpu, PAGE_READWRITE},
        {0xFu, 3u, 1u, false, 0x3FFFFFFFull << 34u,
         kPage4KiB, kXboxXMemCpu, PAGE_READWRITE},
        // Out-of-range alignCode (0x15, 0x1F) clamped to 2 MiB must NOT falsely set XMEM_2MB_ALIGN.
        {kXAllocMemTypeHeapCacheable, kXAllocPageSize4Kb, 0x15u, false, 0ull,
         kPage2MiB, kXboxXMemCpu, PAGE_READWRITE},
        {kXAllocMemTypeGraphicsWriteCombine, kXAllocPageSize4Kb, 0x1Fu, false, 0ull,
         kPage2MiB, kXboxXMemGraphics, PAGE_READWRITE | PAGE_WRITECOMBINE | kXboxPageGpuReadWrite},
        // 32-bit address mapping cases.
        {kXAllocMemTypeHeapCacheable, kXAllocPageSize4Kb, kXAllocAlignmentAny, true, 0ull,
         kPage64KiB, kXboxXMemGraphics32Bit, PAGE_READWRITE},
        {kXAllocMemTypeGraphicsWriteCombineGpuReadOnly, kXAllocPageSize4Kb, kXAllocAlignment4K, true, 0ull,
         kPage64KiB, kXboxXMemGraphics32Bit, PAGE_READWRITE | PAGE_WRITECOMBINE | kXboxPageGpuReadOnly},
    };
    constexpr uintptr_t kLimit32Bit = 0x100000000ull;
    constexpr uintptr_t kLimit40Bit = 1ull << 40u;
    for (const auto& tc : mtCases) {
        const ULONGLONG attrs = MakeXAllocAttributes(
            0xFFu, 0x3FFFu, tc.memType, tc.pageSizeCode, tc.alignCode, tc.addr32Bit) |
            tc.upperReservedBits;
        constexpr SIZE_T kAllocBytes = 12288u;
        auto* p = static_cast<uint8_t*>(api.XMemAlloc(kAllocBytes, attrs));
        CHECK(p != nullptr, "GDKX XMemAlloc virtual-backed case failed");
        const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
        CHECK((addr % tc.expectedAlign) == 0u, "GDKX XMemAlloc alignment mismatch");
        if (tc.addr32Bit) {
            CHECK(addr + kAllocBytes <= kLimit32Bit, "GDKX Address32BitMapping exceeded 4 GiB");
        } else {
            CHECK(addr + kAllocBytes <= kLimit40Bit, "GDKX graphics/physical alloc exceeded 40-bit VA ceiling");
        }
        // Query both base and interior offset.
        for (const SIZE_T offset : {SIZE_T{0u}, SIZE_T{4100u}}) {
            meta = {};
            meta.structSize = sizeof(meta);
            CHECK(queryMeta(static_cast<UINT64>(addr + offset), &meta) == TRUE &&
                  meta.mappingCategory == XMEM_COMPAT_MAPPING_XMEM_ALLOC_VIRTUAL &&
                  meta.memoryType == tc.memType &&
                  meta.originalProtect == tc.expectedProtect &&
                  meta.xmemFlags == tc.expectedXMemFlags &&
                  meta.regionBase == static_cast<UINT64>(addr) &&
                  meta.regionSize >= kAllocBytes &&
                  (meta.flags & XMEM_COMPAT_REGION_FLAG_COMMITTED) != 0u &&
                  (meta.flags & XMEM_COMPAT_REGION_FLAG_HAS_WRITE_WATCH) != 0u &&
                  (((meta.flags & XMEM_COMPAT_REGION_FLAG_ADDRESS_32BIT) != 0u) == tc.addr32Bit),
                  "GDKX XMemAlloc virtual metadata mismatch");
        }
        XMemBasicInformation mbi{};
        CHECK(api.XMemVirtualQuery(GetCurrentProcess(), p, &mbi) == TRUE &&
              mbi.State == MEM_COMMIT &&
              mbi.XMemFlags == tc.expectedXMemFlags &&
              mbi.AllocationProtect == tc.expectedProtect,
              "XMemVirtualQuery on virtual-backed XMemAlloc failed");
        api.XMemFree(p, attrs);
        meta = {};
        CHECK(queryMeta(static_cast<UINT64>(addr), &meta) == FALSE &&
              meta.mappingCategory == XMEM_COMPAT_MAPPING_UNKNOWN,
              "freed virtual-backed XMemAlloc remained queryable");
    }

    // 2) Bandwidth flags (0x380/0x280 GPU_OPTIMAL vs 0x080/0x180 standard), MEM_RESERVE,
    //    MEM_DECOMMIT, MEM_RELEASE + address reuse (shifted AllocationBase and MEM_MAPPED),
    //    and non-physical MEM_REPLACE_PLACEHOLDER tracking.
    struct BwCase {
        ULONGLONG bwFlag;
        bool expectGpuOptimal;
    };
    const BwCase bwCases[] = {
        {kXboxXMemStdBwReq, false},
        {kXboxXMemStdBwPref, false},
        {kXboxXMemGpuOptBwReq, true},
        {kXboxXMemGpuOptBwPref, true},
    };
    constexpr DWORD kPrivProtect = PAGE_READWRITE | kXboxPageGpuReadOnly | kXboxPageGpuCoherent | kXboxPageGpuNoCache;
    for (const auto& bc : bwCases) {
        const ULONGLONG flags = 0x7003ull | bc.bwFlag;
        auto* privVirt = static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, 2u * kPage64KiB, MEM_RESERVE | MEM_COMMIT | kXboxMem64kPages, flags, kPrivProtect));
        CHECK(privVirt != nullptr, "private XMemVirtualAlloc for bandwidth metadata test failed");
        meta = {};
        CHECK(queryMeta(reinterpret_cast<UINT64>(privVirt + 8192u), &meta) == TRUE &&
              meta.mappingCategory == XMEM_COMPAT_MAPPING_PRIVATE_VIRTUAL &&
              meta.memoryType == XMEM_COMPAT_MEMORY_TYPE_NONE &&
              meta.xmemFlags == flags &&
              meta.originalProtect == kPrivProtect &&
              (meta.flags & XMEM_COMPAT_REGION_FLAG_COMMITTED) != 0u &&
              (((meta.flags & XMEM_COMPAT_REGION_FLAG_GPU_OPTIMAL) != 0u) == bc.expectGpuOptimal) &&
              meta.regionBase == reinterpret_cast<UINT64>(privVirt) &&
              meta.regionSize == 2u * kPage64KiB,
              "private XMemVirtualAlloc bandwidth metadata mismatch");
        CHECK(VirtualFree(privVirt, 0, MEM_RELEASE) != FALSE, "VirtualFree private region failed");
        meta = {};
        CHECK(queryMeta(reinterpret_cast<UINT64>(privVirt + 8192u), &meta) == FALSE &&
              meta.mappingCategory == XMEM_COMPAT_MAPPING_UNKNOWN,
              "VirtualFree'd private region must report FALSE/UNKNOWN");
    }

    // MEM_RESERVE -> partial MEM_COMMIT -> MEM_DECOMMIT -> MEM_RELEASE + address reuse checks.
    constexpr ULONGLONG kResFlags = kXboxXMemGraphics | kXboxXMemGpuOptBwPref;
    auto* resVirt = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, 4u * kPage64KiB, MEM_RESERVE, kResFlags, kPrivProtect));
    CHECK(resVirt != nullptr, "MEM_RESERVE XMemVirtualAlloc failed");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(resVirt + 4096u), &meta) == TRUE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_PRIVATE_RESERVED &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_COMMITTED) == 0u &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_GPU_OPTIMAL) != 0u &&
          meta.xmemFlags == kResFlags &&
          meta.originalProtect == kPrivProtect,
          "MEM_RESERVE region must report PRIVATE_RESERVED without COMMITTED");
    CHECK(api.XMemVirtualAlloc(resVirt, kPage64KiB, MEM_COMMIT, kResFlags, kPrivProtect) == resVirt,
          "MEM_COMMIT on first 64KiB failed");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(resVirt + 4096u), &meta) == TRUE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_PRIVATE_VIRTUAL &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_COMMITTED) != 0u,
          "committed subrange must report PRIVATE_VIRTUAL + COMMITTED");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(resVirt + kPage64KiB + 4096u), &meta) == TRUE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_PRIVATE_RESERVED &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_COMMITTED) == 0u,
          "uncommitted subrange must remain PRIVATE_RESERVED");
    CHECK(VirtualFree(resVirt, kPage64KiB, MEM_DECOMMIT) != FALSE, "MEM_DECOMMIT failed");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(resVirt + 4096u), &meta) == TRUE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_PRIVATE_RESERVED &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_COMMITTED) == 0u,
          "MEM_DECOMMIT subrange must revert to PRIVATE_RESERVED without COMMITTED");

    // Release via native VirtualFree(MEM_RELEASE) and reuse interior VA with shifted AllocationBase.
    uint8_t* const shiftedReuseAddr = resVirt + kPage64KiB;
    CHECK(VirtualFree(resVirt, 0, MEM_RELEASE) != FALSE, "MEM_RELEASE failed");
    void* shiftedReuse = VirtualAlloc(
        shiftedReuseAddr, kPage64KiB, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(shiftedReuse == shiftedReuseAddr, "shifted-base VirtualAlloc reuse failed");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(shiftedReuseAddr), &meta) == FALSE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_UNKNOWN,
          "shifted AllocationBase address reuse must NOT hit stale virtualRegions");
    CHECK(VirtualFree(shiftedReuse, 0, MEM_RELEASE) != FALSE, "shifted reuse cleanup failed");

    // Release via native VirtualFree(MEM_RELEASE) and reuse exact base with MEM_MAPPED section view.
    auto* mapReuseBase = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPage64KiB, MEM_RESERVE | MEM_COMMIT, kResFlags, kPrivProtect));
    CHECK(mapReuseBase != nullptr, "XMemVirtualAlloc for MEM_MAPPED reuse test failed");
    CHECK(VirtualFree(mapReuseBase, 0, MEM_RELEASE) != FALSE, "MEM_RELEASE for MEM_MAPPED reuse failed");
    HANDLE reuseSec = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, static_cast<DWORD>(kPage64KiB), nullptr);
    CHECK(reuseSec != nullptr, "CreateFileMappingW for reuse test failed");
    void* mappedReuse = MapViewOfFileEx(reuseSec, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, kPage64KiB, mapReuseBase);
    CHECK(mappedReuse == mapReuseBase, "MapViewOfFileEx exact-base reuse failed");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(mapReuseBase), &meta) == FALSE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_UNKNOWN,
          "MEM_MAPPED address reuse at exact base must NOT hit stale virtualRegions");
    CHECK(UnmapViewOfFile(mappedReuse) != FALSE && CloseHandle(reuseSec) != FALSE,
          "MEM_MAPPED reuse cleanup failed");

    // Non-physical MEM_REPLACE_PLACEHOLDER must be recorded in virtualRegions and invalidated on preserve-release.
    constexpr DWORD kReservePlaceholder = 0x40000u;
    constexpr DWORD kReplacePlaceholder = 0x4000u;
    constexpr DWORD kStaticProtect = PAGE_READWRITE | kXboxPageGpuReadOnly;
    auto* nonPhysPh = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPage64KiB, MEM_RESERVE | kReservePlaceholder, kXboxXMemGraphics32Bit, PAGE_NOACCESS));
    CHECK(nonPhysPh != nullptr, "placeholder reserve for non-physical replace failed");
    constexpr ULONGLONG kReplaceFlags = kXboxXMemGraphics32Bit | kXboxXMemStdBwPref;
    auto* nonPhysReplaced = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nonPhysPh, kPage64KiB, MEM_RESERVE | kReplacePlaceholder | MEM_COMMIT, kReplaceFlags, kStaticProtect));
    CHECK(nonPhysReplaced == nonPhysPh, "non-physical MEM_REPLACE_PLACEHOLDER failed");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(nonPhysReplaced + 256u), &meta) == TRUE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_PRIVATE_VIRTUAL &&
          meta.xmemFlags == kReplaceFlags &&
          meta.originalProtect == kStaticProtect &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_COMMITTED) != 0u &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_HAS_WRITE_WATCH) != 0u &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_ADDRESS_32BIT) != 0u &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_GPU_OPTIMAL) == 0u,
          "non-physical MEM_REPLACE_PLACEHOLDER metadata mismatch");
    CHECK(VirtualFree(nonPhysReplaced, kPage64KiB, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != FALSE,
          "MEM_PRESERVE_PLACEHOLDER release for metadata test failed");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(nonPhysReplaced + 256u), &meta) == FALSE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_UNKNOWN,
          "preserved placeholder after non-physical replace must not hit stale virtualRegions");
    CHECK(VirtualFree(nonPhysPh, 0, MEM_RELEASE) != FALSE, "non-physical placeholder cleanup failed");

    // 3) External split placeholder (32-bit static graphics pool) + managed pool direct/alias/unmapped.
    auto* extBase = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPage64KiB, MEM_RESERVE | kReservePlaceholder, 0x7ull, PAGE_NOACCESS));
    CHECK(extBase != nullptr, "external placeholder reserve failed");
    CHECK(api.XMemVirtualAlloc(
              extBase, kPage64KiB, MEM_RESERVE | kReplacePlaceholder | kXboxMem64kPages,
              0x27ull, kStaticProtect) == extBase,
          "external placeholder retype failed");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(extBase + 128u), &meta) == TRUE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_PLACEHOLDER_UNMAPPED &&
          meta.xmemFlags == 0x27ull &&
          meta.originalProtect == kStaticProtect &&
          meta.physicalFlags == 0ull &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_ADDRESS_32BIT) != 0u,
          "unmapped external placeholder metadata mismatch");
    ULONG_PTR pfns[2]{};
    ULONG_PTR pfnCount = 2u;
    CHECK(api.XMemAllocatePhysicalPages(0x280ull, &pfnCount, pfns) && pfnCount == 2u,
          "physical alloc for metadata test failed");
    CHECK(api.XMemMapPhysicalPages(extBase, 1u, pfns) == extBase, "external placeholder map failed");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(extBase + 256u), &meta) == TRUE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_EXTERNAL_PLACEHOLDER_DIRECT &&
          meta.memoryType == XMEM_COMPAT_MEMORY_TYPE_NONE &&
          meta.xmemFlags == 0x27ull &&
          meta.originalProtect == kStaticProtect &&
          meta.physicalFlags == 0x280ull &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_ADDRESS_32BIT) != 0u &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_COMMITTED) != 0u &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_GPU_OPTIMAL) != 0u,
          "mapped external placeholder metadata mismatch");
    CHECK(api.XMemMapPhysicalPages(extBase, 1u, nullptr) == extBase, "external placeholder unmap failed");
    CHECK(VirtualFree(extBase, 0, MEM_RELEASE) != FALSE, "external placeholder release failed");

    // Physical MEM_REPLACE_PLACEHOLDER may cover a subrange of an external
    // placeholder: the surrounding segments are split off and preserved.
    auto* subBase = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, 2u * kPage64KiB, MEM_RESERVE | kReservePlaceholder, 0x7ull, PAGE_NOACCESS));
    CHECK(subBase != nullptr, "subrange placeholder reserve failed");
    uint8_t* const subSecond = subBase + kPage64KiB;
    CHECK(api.XMemVirtualAlloc(
              subSecond, kPage64KiB, MEM_RESERVE | kReplacePlaceholder | kXboxMem64kPages,
              0x27ull, kStaticProtect) == subSecond,
          "external placeholder subrange replace failed");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(subSecond + 128u), &meta) == TRUE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_PLACEHOLDER_UNMAPPED &&
          meta.xmemFlags == 0x27ull,
          "subrange placeholder metadata mismatch");
    CHECK(api.XMemVirtualAlloc(
              subBase + 2u * kPage64KiB, kPage64KiB,
              MEM_RESERVE | kReplacePlaceholder | kXboxMem64kPages, 0x27ull, kStaticProtect) == nullptr &&
          GetLastError() == ERROR_INVALID_ADDRESS,
          "placeholder replace outside the reservation must fail");
    CHECK(VirtualFree(subBase, 0, MEM_RELEASE) != FALSE,
          "subrange placeholder cleanup failed");

    auto* poolA = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, 2u * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    auto* poolB = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, 2u * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x23ull, kStaticProtect));
    CHECK(poolA && poolB && api.XMemMapPhysicalPages(poolA, 1u, pfns + 1u) == poolA,
          "managed pool setup for metadata test failed");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(poolA + 512u), &meta) == TRUE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_MANAGED_POOL_DIRECT &&
          meta.xmemFlags == 0x21ull &&
          meta.originalProtect == PAGE_READWRITE &&
          meta.physicalFlags == 0x280ull &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_COMMITTED) != 0u &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_GPU_OPTIMAL) != 0u,
          "managed pool direct metadata mismatch");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(poolB + 512u), &meta) == TRUE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_MANAGED_POOL_ALIAS &&
          meta.xmemFlags == 0x23ull &&
          meta.originalProtect == kStaticProtect &&
          meta.physicalFlags == 0x280ull &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_COMMITTED) != 0u &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_GPU_OPTIMAL) != 0u,
          "managed pool alias metadata mismatch");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(poolB + kPage64KiB + 512u), &meta) == TRUE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_PLACEHOLDER_UNMAPPED &&
          meta.xmemFlags == 0x23ull &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_COMMITTED) == 0u &&
          meta.physicalFlags == 0ull,
          "managed pool unmapped page metadata mismatch");
    CHECK(api.XMemMapPhysicalPages(poolA, 1u, nullptr) == poolA &&
          VirtualFree(poolB, 0, MEM_RELEASE) != FALSE &&
          VirtualFree(poolA, 0, MEM_RELEASE) != FALSE &&
          api.XMemFreePhysicalPages(2u, pfns) != FALSE,
          "managed pool cleanup failed");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(poolB + 512u), &meta) == FALSE,
          "released managed pool must return FALSE");

    // 4) Demand-commit physical section (256 MiB SEC_RESERVE) sets XMEM_COMPAT_REGION_FLAG_DEMAND_COMMIT
    //    and verifies standard-bandwidth 0x180 does NOT set GPU_OPTIMAL on direct or alias views.
    constexpr ULONG_PTR kDemandPages = 4096u; // 4096 * 64 KiB = 256 MiB (>= demand-commit threshold)
    std::vector<ULONG_PTR> demandPfns(kDemandPages, 0u);
    ULONG_PTR gotDemand = kDemandPages;
    CHECK(api.XMemAllocatePhysicalPages(kXboxXMemStdBwPref, &gotDemand, demandPfns.data()) &&
          gotDemand == kDemandPages,
          "256 MiB demand-commit physical allocation failed");
    auto* dcPoolA = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    auto* dcPoolB = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x23ull, kStaticProtect));
    CHECK(dcPoolA && dcPoolB && api.XMemMapPhysicalPages(dcPoolA, 1u, demandPfns.data()) == dcPoolA,
          "demand-commit pool setup failed");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(dcPoolA + 64u), &meta) == TRUE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_MANAGED_POOL_DIRECT &&
          meta.physicalFlags == kXboxXMemStdBwPref &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_DEMAND_COMMIT) != 0u &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_COMMITTED) != 0u &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_GPU_OPTIMAL) == 0u,
          "demand-commit direct pool metadata mismatch");
    meta = {};
    CHECK(queryMeta(reinterpret_cast<UINT64>(dcPoolB + 64u), &meta) == TRUE &&
          meta.mappingCategory == XMEM_COMPAT_MAPPING_MANAGED_POOL_ALIAS &&
          meta.physicalFlags == kXboxXMemStdBwPref &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_DEMAND_COMMIT) != 0u &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_COMMITTED) != 0u &&
          (meta.flags & XMEM_COMPAT_REGION_FLAG_GPU_OPTIMAL) == 0u,
          "demand-commit alias pool metadata mismatch");
    CHECK(api.XMemMapPhysicalPages(dcPoolA, 1u, nullptr) == dcPoolA &&
          VirtualFree(dcPoolB, 0, MEM_RELEASE) != FALSE &&
          VirtualFree(dcPoolA, 0, MEM_RELEASE) != FALSE &&
          api.XMemFreePhysicalPages(kDemandPages, demandPfns.data()) != FALSE,
          "demand-commit cleanup failed");

    // 5) Pool B alias PENDING_UNMAP detection when paired Pool A has deferred unmaps in flight.
    constexpr ULONG_PTR kBurstPages = 128u;
    std::vector<ULONG_PTR> burstPfns(kBurstPages, 0u);
    ULONG_PTR gotBurst = kBurstPages;
    CHECK(api.XMemAllocatePhysicalPages(kXboxXMemGpuOptBwPref, &gotBurst, burstPfns.data()) &&
          gotBurst == kBurstPages,
          "burst physical allocation for Pool B PENDING_UNMAP test failed");
    // Reverse PFN order so pages cannot coalesce into a single view, producing 128 FIFO deferred unmaps.
    std::vector<ULONG_PTR> revPfns(burstPfns.rbegin(), burstPfns.rend());
    const SIZE_T burstBytes = static_cast<SIZE_T>(kBurstPages) * kPage64KiB;
    auto* deferPoolA = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, burstBytes, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    auto* deferPoolB = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, burstBytes, MEM_RESERVE | kXboxMem64kPages, 0x23ull, kStaticProtect));
    CHECK(deferPoolA && deferPoolB, "deferred unmap test pools reserve failed");

    bool observedPoolBPendingUnmap = false;
    for (int attempt = 0; attempt < 4 && !observedPoolBPendingUnmap; ++attempt) {
        CHECK(api.XMemMapPhysicalPages(deferPoolA, kBurstPages, revPfns.data()) == deferPoolA,
              "burst map into Pool A failed");
        meta = {};
        CHECK(queryMeta(reinterpret_cast<UINT64>(deferPoolB + (kBurstPages - 1u) * kPage64KiB + 128u), &meta) == TRUE &&
              meta.mappingCategory == XMEM_COMPAT_MAPPING_MANAGED_POOL_ALIAS &&
              (meta.flags & XMEM_COMPAT_REGION_FLAG_GPU_OPTIMAL) != 0u &&
              (meta.flags & XMEM_COMPAT_REGION_FLAG_PENDING_UNMAP) == 0u,
              "Pool B pre-unmap alias metadata mismatch");

        // Keep page 0 mapped so finalizing empty regions does not synchronously
        // drain the entire pool before returning; pages 1..kBurstPages-1 unmap asynchronously.
        CHECK(api.XMemMapPhysicalPages(deferPoolA + kPage64KiB, kBurstPages - 1u, nullptr) == deferPoolA + kPage64KiB,
              "burst deferred unmap on Pool A failed");
        // Inspect from the tail of the FIFO queue so the worker is still draining earlier views.
        for (ULONG_PTR i = kBurstPages; i > 1u; --i) {
            meta = {};
            if (queryMeta(reinterpret_cast<UINT64>(deferPoolB + (i - 1u) * kPage64KiB + 128u), &meta) == TRUE &&
                (meta.flags & XMEM_COMPAT_REGION_FLAG_PENDING_UNMAP) != 0u) {
                observedPoolBPendingUnmap = true;
                break;
            }
        }
        // Page 0 remains mapped on Pool A, so Pool B page 0 stays MANAGED_POOL_ALIAS without PENDING_UNMAP.
        meta = {};
        CHECK(queryMeta(reinterpret_cast<UINT64>(deferPoolB + 128u), &meta) == TRUE &&
              meta.mappingCategory == XMEM_COMPAT_MAPPING_MANAGED_POOL_ALIAS &&
              (meta.flags & XMEM_COMPAT_REGION_FLAG_PENDING_UNMAP) == 0u,
              "Pool B mapped page 0 should remain MANAGED_POOL_ALIAS without PENDING_UNMAP");
        // Drain all pending unmaps via XMemGetWorkingSetStatistics before checking cleared state.
        XMemWorkingSetStatistics ws{};
        CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetTitle, &ws) == TRUE,
              "XMemGetWorkingSetStatistics drain failed");
        meta = {};
        CHECK(queryMeta(reinterpret_cast<UINT64>(deferPoolB + (kBurstPages - 1u) * kPage64KiB + 128u), &meta) == TRUE &&
              meta.mappingCategory == XMEM_COMPAT_MAPPING_PLACEHOLDER_UNMAPPED &&
              (meta.flags & XMEM_COMPAT_REGION_FLAG_PENDING_UNMAP) == 0u,
              "Pool B PENDING_UNMAP did not clear after deferred-unmap drain");
        CHECK(api.XMemMapPhysicalPages(deferPoolA, 1u, nullptr) == deferPoolA,
              "unmap Pool A page 0 failed");
    }
    CHECK(observedPoolBPendingUnmap,
          "Pool B alias failed to observe XMEM_COMPAT_REGION_FLAG_PENDING_UNMAP during Pool A deferred unmap");
    CHECK(VirtualFree(deferPoolB, 0, MEM_RELEASE) != FALSE &&
          VirtualFree(deferPoolA, 0, MEM_RELEASE) != FALSE &&
          api.XMemFreePhysicalPages(kBurstPages, burstPfns.data()) != FALSE,
          "Pool B PENDING_UNMAP test cleanup failed");

    std::puts("PASS: GDKX 261000 XALLOC_ATTRIBUTES bit encodings and XMemCompatQueryRegionMetadata verified");
    return true;
}

} // namespace

static bool TestPhysicalSectionAccounting(HMODULE dll, const XMemExports& api) {
    using QueryFn = BOOL (WINAPI*)(XMEM_COMPAT_MEMORY_ACCOUNTING*);
    const auto query = reinterpret_cast<QueryFn>(GetProcAddress(dll, "XMemCompatQueryMemoryAccounting"));
    CHECK(query, "physical accounting export missing");
    XMEM_COMPAT_MEMORY_ACCOUNTING before{}, allocated{}, partial{}, released{};
    CHECK(query(&before), "initial accounting snapshot");
    ULONG_PTR pfns[2]{}, count = 2;
    CHECK(api.XMemAllocatePhysicalPages(kXboxXMemGpuOptBwReq, &count, pfns) && count == 2,
          "accounting allocation");
    CHECK(query(&allocated) && allocated.sectionCount == before.sectionCount + 1 &&
          allocated.sectionBytes == before.sectionBytes + 2 * kPage64KiB &&
          allocated.sectionCommittedBytes == before.sectionCommittedBytes &&
          allocated.physicalBytes == before.physicalBytes + 2 * kPage64KiB,
          "small multi-PFN section starts reserved");
    auto* both = api.XMemVirtualAlloc(nullptr, 2 * kPage64KiB, MEM_RESERVE | kXboxMem64kPages,
                                      0x21ull, PAGE_READWRITE);
    CHECK(both && api.XMemMapPhysicalPages(both, 2, pfns) == both &&
          query(&allocated) && allocated.sectionCommittedBytes == before.sectionCommittedBytes + 2 * kPage64KiB,
          "mapping commits both live pages");
    CHECK(api.XMemMapPhysicalPages(both, 2, nullptr) == both && VirtualFree(both, 0, MEM_RELEASE),
          "unmap both pages");
    CHECK(api.XMemFreePhysicalPages(1, pfns) && query(&partial) &&
          partial.physicalBytes == before.physicalBytes + kPage64KiB &&
          partial.sectionCommittedBytes == allocated.sectionCommittedBytes &&
          partial.sectionCount == allocated.sectionCount,
          "partial physical free retains whole section commitment");
    CHECK(api.XMemFreePhysicalPages(1, pfns + 1) && query(&released) &&
          released.sectionCommittedBytes == before.sectionCommittedBytes &&
          released.sectionBytes == before.sectionBytes && released.sectionCount == before.sectionCount &&
          released.physicalBytes == before.physicalBytes, "last PFN releases section charge");

    // Single-PFN allocations still commit immediately.
    count = 1;
    CHECK(api.XMemAllocatePhysicalPages(kXboxXMemGpuOptBwReq, &count, pfns) && count == 1 &&
          query(&allocated) && allocated.sectionCommittedBytes == before.sectionCommittedBytes + kPage64KiB,
          "single PFN remains eager");
    CHECK(api.XMemFreePhysicalPages(1, pfns) && query(&released) &&
          released.sectionCommittedBytes == before.sectionCommittedBytes, "single PFN final free");

    constexpr ULONG_PTR n = 4096;
    std::vector<ULONG_PTR> pages(n);
    count = n;
    CHECK(api.XMemAllocatePhysicalPages(kXboxXMemStdBwPref, &count, pages.data()) && count == n,
          "demand accounting allocation");
    CHECK(query(&allocated) && allocated.demandSectionBytes == before.demandSectionBytes + n * kPage64KiB &&
          allocated.demandCommittedBytes == before.demandCommittedBytes,
          "reserved physical pages do not commit host backing");
    auto* a = api.XMemVirtualAlloc(nullptr, kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE);
    auto* b = api.XMemVirtualAlloc(nullptr, kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE);
    CHECK(a && b && api.XMemMapPhysicalPages(a, 1, pages.data()) == a &&
          query(&partial) && partial.demandCommittedBytes == before.demandCommittedBytes + kPage64KiB,
          "single mapped physical page commits one page");
    CHECK(api.XMemMapPhysicalPages(b, 1, pages.data()) == b &&
          query(&released) && released.sectionCommittedBytes == partial.sectionCommittedBytes &&
          released.sectionCount == partial.sectionCount, "alias does not duplicate section commitment");
    CHECK(api.XMemMapPhysicalPages(a, 1, nullptr) == a &&
          api.XMemMapPhysicalPages(b, 1, nullptr) == b &&
          VirtualFree(a, 0, MEM_RELEASE) && VirtualFree(b, 0, MEM_RELEASE) &&
          api.XMemFreePhysicalPages(n, pages.data()), "accounting demand cleanup");
    CHECK(query(&released) && released.sectionCount == before.sectionCount &&
          released.demandSectionBytes == before.demandSectionBytes &&
          released.demandCommittedBytes == before.demandCommittedBytes,
          "demand section final release");
    std::puts("PASS: physical section commitment, partial free, demand reserve and alias accounting");
    return true;
}

static bool TestPhase10aBatchedCompatExports(HMODULE xmem, const XMemExports& api) {
    using QueryIdentityFn = decltype(&XMemCompatQueryMappedIdentity);
    using WriteRunsFn = decltype(&XMemCompatWriteMappedCheckedRuns);
    using CommitRangeFn = decltype(&XMemCompatCommitMappedRange);
    using QueryPgExFn = decltype(&XMemCompatQueryPageGuardInfoEx);
    using QueryPgBatchFn = decltype(&XMemCompatQueryPageGuardInfoBatchV2);
    using QueryAcctFn = BOOL(WINAPI*)(XMEM_COMPAT_MEMORY_ACCOUNTING*);

    QueryIdentityFn queryIdentity = nullptr;
    WriteRunsFn writeRuns = nullptr;
    CommitRangeFn commitRange = nullptr;
    QueryPgExFn queryPgEx = nullptr;
    QueryPgBatchFn queryPgBatch = nullptr;
    QueryAcctFn queryAcct = nullptr;
    CHECK(ResolveSymbol(xmem, "XMemCompatQueryMappedIdentity", queryIdentity) &&
          ResolveSymbol(xmem, "XMemCompatWriteMappedCheckedRuns", writeRuns) &&
          ResolveSymbol(xmem, "XMemCompatCommitMappedRange", commitRange) &&
          ResolveSymbol(xmem, "XMemCompatQueryPageGuardInfoEx", queryPgEx) &&
          ResolveSymbol(xmem, "XMemCompatQueryPageGuardInfoBatchV2", queryPgBatch) &&
          ResolveSymbol(xmem, "XMemCompatQueryMemoryAccounting", queryAcct),
          "missing Phase 10A xmem compat exports");

    // 1) XMemCompatWriteMappedCheckedRuns: multi-run atomic write + untouched gap preservation + remap reject.
    constexpr ULONG_PTR kPages = 4u;
    ULONG_PTR pfns[kPages]{};
    ULONG_PTR count = kPages;
    CHECK(api.XMemAllocatePhysicalPages(0x380u, &count, pfns) && count == kPages,
          "Phase 10A physical alloc failed");
    auto* base = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPages * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    CHECK(base != nullptr && api.XMemMapPhysicalPages(base, kPages, pfns) == base,
          "Phase 10A map 4 pages failed");
    std::memset(base, 0x5Au, kPage64KiB);

    const UINT64 va0 = reinterpret_cast<UINT64>(base);
    UINT64 id0 = 0ull;
    CHECK(queryIdentity(va0, va0, kPage64KiB, &id0) == 1 && id0 == static_cast<UINT64>(pfns[0]),
          "Phase 10A identity query failed");
    const uint32_t w0 = 0x11223344u;
    const uint32_t w1 = 0x55667788u;
    const uint32_t w2 = 0x99AABBCCu;
    const XMemCompatWriteRun runs[3] = {
        {0u, &w0, sizeof(w0)},
        {64u, &w1, sizeof(w1)},
        {kPage64KiB - 4u, &w2, sizeof(w2)},
    };
    CHECK(writeRuns(va0, va0, id0, kPage64KiB, runs, 3u) == TRUE,
          "XMemCompatWriteMappedCheckedRuns valid multi-run failed");
    uint32_t got0 = 0u, got1 = 0u, got2 = 0u;
    std::memcpy(&got0, base + 0u, sizeof(got0));
    std::memcpy(&got1, base + 64u, sizeof(got1));
    std::memcpy(&got2, base + kPage64KiB - 4u, sizeof(got2));
    CHECK(got0 == w0 && got1 == w1 && got2 == w2 && base[4u] == 0x5Au && base[60u] == 0x5Au &&
          base[68u] == 0x5Au && base[kPage64KiB - 8u] == 0x5Au,
          "XMemCompatWriteMappedCheckedRuns corrupted untouched gap bytes");

    // Out-of-bounds run must reject atomically before writing any run.
    const uint32_t badVal = 0xDEADBEEFu;
    const XMemCompatWriteRun badRuns[2] = {
        {16u, &badVal, sizeof(badVal)},
        {kPage64KiB - 2u, &badVal, sizeof(badVal)},
    };
    CHECK(writeRuns(va0, va0, id0, kPage64KiB, badRuns, 2u) == FALSE && base[16u] == 0x5Au,
          "XMemCompatWriteMappedCheckedRuns must reject OOB run atomically");

    // 2) Batch V2 matches the full-alias query for the single-alias pages.
    XMemCompatPageGuardBatchEntryV2 batchEntries[kPages]{};
    UINT32 batchCount = 0u;
    UINT64 batchGen = 0ull;
    CHECK(queryPgBatch(va0, static_cast<UINT32>(kPages), batchEntries, &batchCount, &batchGen) == TRUE &&
          batchCount == kPages && batchGen != 0ull,
          "XMemCompatQueryPageGuardInfoBatchV2 single-alias query failed");
    for (ULONG_PTR i = 0u; i < kPages; ++i) {
        UINT64 exPhys = 0ull, exSecEp = 0ull, exGen = 0ull;
        UINT64 exAliases[4]{};
        UINT32 exCount = 0u, exFail = 0u;
        CHECK(queryPgEx(va0 + i * kPage64KiB, &exPhys, exAliases, 4u, &exCount, &exSecEp, &exGen, &exFail) == TRUE,
              "XMemCompatQueryPageGuardInfoEx failed");
        CHECK(batchEntries[i].physicalId == exPhys &&
              batchEntries[i].sectionMapEpoch == exSecEp &&
              batchEntries[i].writableAliasCount == 1u &&
              exCount == 1u,
              "XMemCompatQueryPageGuardInfoBatchV2 single-alias mismatch vs Ex");
    }

    // Add a second alias on page 2 and verify batch reports aliasCount == 2 on page 2 only.
    auto* alias2 = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    CHECK(alias2 != nullptr && api.XMemMapPhysicalPages(alias2, 1u, pfns + 2u) == alias2,
          "Phase 10A alias2 map failed");
    batchCount = 0u;
    CHECK(queryPgBatch(va0, static_cast<UINT32>(kPages), batchEntries, &batchCount, &batchGen) == TRUE &&
          batchCount == kPages &&
          batchEntries[0].writableAliasCount == 1u &&
          batchEntries[1].writableAliasCount == 1u &&
          batchEntries[2].writableAliasCount == 2u &&
          batchEntries[3].writableAliasCount == 1u,
          "XMemCompatQueryPageGuardInfoBatchV2 mixed-alias count mismatch");

    // Remap page 0 to pfns[1] and confirm stale id0 WriteMappedCheckedRuns rejects cleanly.
    CHECK(api.XMemMapPhysicalPages(base, 1u, pfns + 1u) == base, "Phase 10A remap page 0 failed");
    base[0u] = 0x33u;
    CHECK(writeRuns(va0, va0, id0, kPage64KiB, runs, 3u) == FALSE && base[0u] == 0x33u,
          "XMemCompatWriteMappedCheckedRuns must reject stale PFN after remap");

    CHECK(api.XMemMapPhysicalPages(alias2, 1u, nullptr) == alias2 &&
          api.XMemMapPhysicalPages(base, kPages, nullptr) == base &&
          VirtualFree(alias2, 0, MEM_RELEASE) &&
          VirtualFree(base, 0, MEM_RELEASE) &&
          api.XMemFreePhysicalPages(kPages, pfns),
          "Phase 10A batched runs/pg cleanup failed");

    // 3) XMemCompatCommitMappedRange commits ONLY the exact requested page of a >= 128 MiB
    //    bulk-mapped SEC_RESERVE demand-commit pool so QueryMappedIdentity succeeds cleanly.
    constexpr ULONG_PTR kBulkPages = 2048u; // 128 MiB (>= kDemandCommitBulkMapThresholdBytes)
    std::vector<ULONG_PTR> bulkPfns(kBulkPages, 0u);
    ULONG_PTR bulkGot = kBulkPages;
    CHECK(api.XMemAllocatePhysicalPages(kXboxXMemStdBwPref, &bulkGot, bulkPfns.data()) &&
          bulkGot == kBulkPages,
          "Phase 10A 128 MiB demand-commit alloc failed");
    auto* bulkVa = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kBulkPages * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    CHECK(bulkVa != nullptr && api.XMemMapPhysicalPages(bulkVa, kBulkPages, bulkPfns.data()) == bulkVa,
          "Phase 10A 128 MiB bulk map failed");
    XMEM_COMPAT_MEMORY_ACCOUNTING beforeCommit{}, afterCommit{};
    CHECK(queryAcct(&beforeCommit), "Phase 10A accounting before commit failed");
    const UINT64 bulkPage0 = reinterpret_cast<UINT64>(bulkVa);
    UINT64 bulkId = 0ull;
    CHECK(queryIdentity(bulkPage0, bulkPage0, kPage64KiB, &bulkId) == -1,
          "uncommitted bulk SEC_RESERVE page must fail strict QueryMappedIdentity before commit");
    CHECK(commitRange(bulkPage0, kPage64KiB) == TRUE,
          "XMemCompatCommitMappedRange failed on bulk SEC_RESERVE page");
    CHECK(queryAcct(&afterCommit) &&
          afterCommit.demandCommittedBytes == beforeCommit.demandCommittedBytes + kPage64KiB,
          "XMemCompatCommitMappedRange must commit only the requested 64 KiB page");
    CHECK(queryIdentity(bulkPage0, bulkPage0, kPage64KiB, &bulkId) == 1 &&
          bulkId == static_cast<UINT64>(bulkPfns[0]),
          "QueryMappedIdentity must succeed after XMemCompatCommitMappedRange");
    decltype(&XMemCompatQueryPhysicalLayoutBatch) queryLayout = nullptr;
    CHECK(ResolveSymbol(xmem, "XMemCompatQueryPhysicalLayoutBatch", queryLayout),
          "Physical layout batch export missing");
    const XMemCompatPhysicalAliasQuery boundary{bulkPage0 + kPage64KiB - 32u, 64u};
    XMemCompatPhysicalLayoutSpan layout[2]{};
    XMemCompatPhysicalAliasSlice layoutSlice{};
    UINT32 layoutCount = 0u;
    UINT64 layoutGen = 0ull;
    CHECK(queryLayout(&boundary, 1u, layout, 2u, &layoutSlice, &layoutCount, &layoutGen) &&
          layoutCount == 2u && layoutGen != 0ull &&
          layoutSlice.firstSpan == 0u && layoutSlice.spanCount == 2u &&
          layout[0].sourceOffset == 0ull && layout[0].bytes == 32ull &&
          layout[0].cpuVa == boundary.startTitleVa && layout[0].firstPfn == bulkPfns[0] + 15ull &&
          layout[0].flags == XMEM_COMPAT_PHYSICAL_LAYOUT_CPU_COMMITTED &&
          layout[1].sourceOffset == 32ull && layout[1].bytes == 32ull &&
          layout[1].cpuVa == bulkPage0 + kPage64KiB && layout[1].firstPfn == bulkPfns[1] &&
          layout[1].sectionSlotId == layout[0].sectionSlotId &&
          layout[1].sectionOffset == layout[0].sectionOffset + 32ull && layout[1].flags == 0u,
          "Physical layout must preserve the PFN of a live, uncommitted CPU page");
    CHECK(api.XMemMapPhysicalPages(bulkVa, kBulkPages, nullptr) == bulkVa &&
          VirtualFree(bulkVa, 0, MEM_RELEASE) &&
          api.XMemFreePhysicalPages(kBulkPages, bulkPfns.data()),
          "Phase 10A bulk SEC_RESERVE cleanup failed");

    std::puts("PASS: Phase 10A XMemCompatWriteMappedCheckedRuns, QueryPageGuardInfoBatchV2, and CommitMappedRange");
    return true;
}

bool TestPhase11aBatchedIdentityAndPageGuardV2(HMODULE xmem, const XMemExports& api) {
    using QueryIdentityRangeFn = decltype(&XMemCompatQueryMappedIdentityRange);
    using QueryPgBatchV2Fn = decltype(&XMemCompatQueryPageGuardInfoBatchV2);
    using QueryPgExFn = decltype(&XMemCompatQueryPageGuardInfoEx);
    using GetGenFn = decltype(&XMemCompatGetMappingGeneration);

    QueryIdentityRangeFn queryIdRange = nullptr;
    QueryPgBatchV2Fn queryPgBatchV2 = nullptr;
    QueryPgExFn queryPgEx = nullptr;
    GetGenFn getGen = nullptr;
    CHECK(ResolveSymbol(xmem, "XMemCompatQueryMappedIdentityRange", queryIdRange) &&
          ResolveSymbol(xmem, "XMemCompatQueryPageGuardInfoBatchV2", queryPgBatchV2) &&
          ResolveSymbol(xmem, "XMemCompatQueryPageGuardInfoEx", queryPgEx) &&
          ResolveSymbol(xmem, "XMemCompatGetMappingGeneration", getGen),
          "missing Phase 11A XMemCompat* exports");

    // 1) Null / invalid argument checks.
    XMemCompatPageIdentityEntry idBuf[8]{};
    UINT32 pageCount = 0u;
    UINT64 mapGen = 0ull;
    CHECK(queryIdRange(0ull, kPage64KiB, idBuf, 8u, &pageCount, &mapGen) == FALSE && pageCount == 0u,
          "XMemCompatQueryMappedIdentityRange must reject zero VA");
    CHECK(queryIdRange(0x10000ull, 0u, idBuf, 8u, &pageCount, &mapGen) == FALSE,
          "XMemCompatQueryMappedIdentityRange must reject zero size");
    CHECK(queryIdRange(0x10000ull, 4u * kPage64KiB, idBuf, 2u, &pageCount, &mapGen) == FALSE,
          "XMemCompatQueryMappedIdentityRange must reject undersized maxPages");

    // 2) Lock-free non-pool MEM_PRIVATE multi-page query.
    auto* privBuf = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 3u * kPage64KiB, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(privBuf != nullptr, "Phase 11A private alloc failed");
    const UINT64 privStart = reinterpret_cast<UINT64>(privBuf) + 0x1234u;
    const SIZE_T privLen = 2u * kPage64KiB;
    CHECK(queryIdRange(privStart, privLen, idBuf, 8u, &pageCount, &mapGen) == TRUE &&
          pageCount == 3u &&
          idBuf[0].cpuVa == privStart && idBuf[0].physicalPfn == 0ull &&
          idBuf[1].cpuVa == reinterpret_cast<UINT64>(privBuf) + kPage64KiB && idBuf[1].physicalPfn == 0ull &&
          idBuf[2].cpuVa == reinterpret_cast<UINT64>(privBuf) + 2u * kPage64KiB && idBuf[2].physicalPfn == 0ull,
          "XMemCompatQueryMappedIdentityRange lock-free MEM_PRIVATE mismatch");
    VirtualFree(privBuf, 0, MEM_RELEASE);

    // 3) Single-lock batched physical pool range query + hole rejection.
    constexpr ULONG_PTR kPages = 4u;
    ULONG_PTR pfns[kPages]{};
    ULONG_PTR got = kPages;
    CHECK(api.XMemAllocatePhysicalPages(kXboxMem64kPages | PAGE_READWRITE, &got, pfns) && got == kPages,
          "Phase 11A PFN alloc failed");
    auto* base = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPages * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    CHECK(base != nullptr && api.XMemMapPhysicalPages(base, kPages, pfns) == base,
          "Phase 11A map failed");
    const UINT64 va0 = reinterpret_cast<UINT64>(base);
    const UINT64 curGen = getGen();
    CHECK(queryIdRange(va0 + 4096ull, 3u * kPage64KiB, idBuf, 8u, &pageCount, &mapGen) == TRUE &&
          pageCount == 4u && mapGen == curGen &&
          idBuf[0].cpuVa == va0 + 4096ull && idBuf[0].physicalPfn == static_cast<UINT64>(pfns[0]) + 1ull &&
          idBuf[1].cpuVa == va0 + kPage64KiB && idBuf[1].physicalPfn == static_cast<UINT64>(pfns[1]) &&
          idBuf[2].cpuVa == va0 + 2u * kPage64KiB && idBuf[2].physicalPfn == static_cast<UINT64>(pfns[2]) &&
          idBuf[3].cpuVa == va0 + 3u * kPage64KiB && idBuf[3].physicalPfn == static_cast<UINT64>(pfns[3]),
          "XMemCompatQueryMappedIdentityRange physical pool mismatch");

    // 4) XMemCompatQueryPageGuardInfoBatchV2 returns exact peerPageVa64k for 2-alias pages.
    auto* alias2 = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    auto* alias3 = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    CHECK(alias2 != nullptr && alias3 != nullptr &&
          api.XMemMapPhysicalPages(alias2, 1u, pfns + 1u) == alias2 &&
          api.XMemMapPhysicalPages(alias3, 1u, pfns + 2u) == alias3,
          "Phase 11A alias map failed");
    // Map a third alias onto pfns[2] using another 64 KiB placeholder to test aliasCount == 3.
    auto* alias3b = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    CHECK(alias3b != nullptr && api.XMemMapPhysicalPages(alias3b, 1u, pfns + 2u) == alias3b,
          "Phase 11A 3rd alias map failed");

    XMemCompatPageGuardBatchEntryV2 v2Entries[kPages]{};
    UINT32 v2Count = 0u;
    UINT64 v2Gen = 0ull;
    CHECK(queryPgBatchV2(va0, static_cast<UINT32>(kPages), v2Entries, &v2Count, &v2Gen) == TRUE &&
          v2Count == kPages && v2Gen != 0ull,
          "XMemCompatQueryPageGuardInfoBatchV2 query failed");
    CHECK(v2Entries[0].writableAliasCount == 1u && v2Entries[0].peerPageVa64k == 0ull &&
          v2Entries[1].writableAliasCount == 2u &&
          v2Entries[1].peerPageVa64k == reinterpret_cast<UINT64>(alias2) &&
          v2Entries[2].writableAliasCount == 3u && v2Entries[2].peerPageVa64k == 0ull &&
          v2Entries[3].writableAliasCount == 1u && v2Entries[3].peerPageVa64k == 0ull,
          "XMemCompatQueryPageGuardInfoBatchV2 1/2/3-alias peerPageVa64k mismatch");

    // Verify physicalId and sectionMapEpoch match QueryPageGuardInfoEx on 2-alias page.
    UINT64 exPhys = 0ull, exSecEp = 0ull, exGen = 0ull;
    UINT64 exAliases[4]{};
    UINT32 exCount = 0u, exFail = 0u;
    CHECK(queryPgEx(va0 + kPage64KiB, &exPhys, exAliases, 4u, &exCount, &exSecEp, &exGen, &exFail) == TRUE &&
          exCount == 2u && v2Entries[1].physicalId == exPhys &&
          v2Entries[1].sectionMapEpoch == exSecEp,
          "XMemCompatQueryPageGuardInfoBatchV2 2-alias metadata mismatch vs Ex");

    // Start inside one mapped page and end inside the following page. Both
    // ends must be clipped, and the second page has two independent aliases.
    decltype(&XMemCompatQueryPhysicalAliases) queryPhysicalAliases = nullptr;
    CHECK(ResolveSymbol(xmem, "XMemCompatQueryPhysicalAliases", queryPhysicalAliases),
          "XMemCompatQueryPhysicalAliases missing");
    constexpr SIZE_T kEdgeBytes = 4096u;
    constexpr SIZE_T kAliasedBytes = 2u * (kPage64KiB - kEdgeBytes);
    const UINT64 startVa = va0 + kPage64KiB + kEdgeBytes;
    UINT64 aliasGen = 0ull;
    UINT32 required = 0u;
    XMemCompatPhysicalAliasSpan shortResult{7ull, 11ull, 13ull};
    CHECK(!queryPhysicalAliases(startVa, kAliasedBytes, &shortResult, 1u, &required, &aliasGen) &&
          required >= 2u && aliasGen == getGen() && shortResult.aliasVa == 11ull,
          "Physical aliases must report insufficient capacity without truncating the result");
    std::vector<XMemCompatPhysicalAliasSpan> physicalAliases(required);
    const auto captureAliases = [&] {
        return queryPhysicalAliases(startVa, kAliasedBytes, physicalAliases.data(),
                                    static_cast<UINT32>(physicalAliases.size()), &required, &aliasGen) &&
               required <= physicalAliases.size() && aliasGen == getGen() &&
               std::all_of(physicalAliases.begin(), physicalAliases.begin() + required, [](const auto& span) {
                   return span.sourceOffset < kAliasedBytes && span.bytes != 0ull &&
                          span.bytes <= kAliasedBytes - span.sourceOffset;
               });
    };
    const auto hasAlias = [&](UINT64 srcOffset, UINT64 aliasVa) {
        return std::any_of(physicalAliases.begin(), physicalAliases.begin() + required, [&](const auto& span) {
            if (span.sourceOffset > srcOffset) return false;
            const UINT64 delta = srcOffset - span.sourceOffset;
            return delta < span.bytes && span.aliasVa + delta == aliasVa &&
                   kPage64KiB - kEdgeBytes <= span.bytes - delta;
        });
    };
    const auto touchesAliasPage = [&](UINT64 aliasVa) {
        return std::any_of(physicalAliases.begin(), physicalAliases.begin() + required, [&](const auto& span) {
            return span.aliasVa < aliasVa + kPage64KiB && span.aliasVa + span.bytes > aliasVa;
        });
    };
    const auto tailAliasVa = reinterpret_cast<UINT64>(alias3b);
    constexpr UINT64 kTailOffset = kPage64KiB - kEdgeBytes;
    CHECK(captureAliases() &&
          hasAlias(0ull, reinterpret_cast<UINT64>(alias2) + kEdgeBytes) &&
          hasAlias(kTailOffset, reinterpret_cast<UINT64>(alias3)) &&
          hasAlias(kTailOffset, tailAliasVa),
          "Physical aliases must cover the exact intersections of the two pages");

    decltype(&XMemCompatQueryPhysicalAliasesBatch) queryAliasBatch = nullptr;
    CHECK(ResolveSymbol(xmem, "XMemCompatQueryPhysicalAliasesBatch", queryAliasBatch),
          "XMemCompatQueryPhysicalAliasesBatch missing");
    const XMemCompatPhysicalAliasQuery aliasQueries[]{
        {va0 + kEdgeBytes, kPage64KiB - 2u * kEdgeBytes},
        {startVa, kAliasedBytes},
    };
    XMemCompatPhysicalAliasSlice aliasSlices[]{{7u, 11u}, {13u, 17u}};
    UINT32 batchCount = 0u;
    UINT64 batchGen = 0ull;
    CHECK(!queryAliasBatch(aliasQueries, 2u, &shortResult, 1u, aliasSlices, &batchCount, &batchGen) &&
          batchCount == required && batchGen == aliasGen && shortResult.aliasVa == 11ull &&
          aliasSlices[0].firstSpan == 7u && aliasSlices[1].spanCount == 17u,
          "Physical alias batch must leave both output arrays intact on insufficient capacity");
    std::vector<XMemCompatPhysicalAliasSpan> batchSpans(static_cast<size_t>(batchCount) + 1u);
    const auto captureBatch = [&] {
        return queryAliasBatch(aliasQueries, 2u, batchSpans.data(),
                              static_cast<UINT32>(batchSpans.size()), aliasSlices, &batchCount, &batchGen) &&
               batchGen == aliasGen && aliasSlices[0].firstSpan == 0u &&
               aliasSlices[1].firstSpan == aliasSlices[0].spanCount &&
               batchCount >= aliasSlices[1].firstSpan &&
               batchCount - aliasSlices[1].firstSpan == required &&
               aliasSlices[1].spanCount == required &&
               std::equal(physicalAliases.begin(), physicalAliases.begin() + required,
                          batchSpans.begin() + aliasSlices[1].firstSpan, [](const auto& a, const auto& b) {
                              return a.sourceOffset == b.sourceOffset && a.aliasVa == b.aliasVa &&
                                     a.bytes == b.bytes;
                          });
    };
    CHECK(captureBatch() && aliasSlices[0].spanCount == 0u,
          "Physical alias batch must preserve an empty slice before nonempty slice");

    const UINT64 originalAliasGen = aliasGen;
    CHECK(api.XMemMapPhysicalPages(alias3b, 1u, nullptr) == alias3b &&
          api.XMemMapPhysicalPages(alias3b, 1u, pfns) == alias3b,
          "Physical alias remap to different PFN failed");
    CHECK(captureAliases() && aliasGen > originalAliasGen &&
          hasAlias(0ull, reinterpret_cast<UINT64>(alias2) + kEdgeBytes) &&
          hasAlias(kTailOffset, reinterpret_cast<UINT64>(alias3)) &&
          !touchesAliasPage(tailAliasVa),
          "Remapping a tail alias must remove only its stale physical intersection");
    CHECK(captureBatch() && aliasSlices[0].spanCount == 1u &&
          batchSpans[0].sourceOffset == 0u && batchSpans[0].aliasVa == tailAliasVa + kEdgeBytes &&
          batchSpans[0].bytes == aliasQueries[0].totalBytes,
          "Batched snapshot must observe both sides of a tail alias remap at one generation");
    const UINT64 remappedAliasGen = aliasGen;
    CHECK(api.XMemMapPhysicalPages(alias3b, 1u, nullptr) == alias3b &&
          api.XMemMapPhysicalPages(alias3b, 1u, pfns + 2u) == alias3b &&
          captureAliases() && aliasGen > remappedAliasGen && hasAlias(kTailOffset, tailAliasVa),
          "Physical aliases must reappear with a new generation after restoring their mapping");

    // Unmap page 2 and verify QueryMappedIdentityRange rejects the hole cleanly.
    CHECK(api.XMemMapPhysicalPages(base + 2u * kPage64KiB, 1u, nullptr) == base + 2u * kPage64KiB,
          "Phase 11A hole unmap failed");
    CHECK(queryIdRange(va0, kPages * kPage64KiB, idBuf, 8u, &pageCount, &mapGen) == FALSE,
          "XMemCompatQueryMappedIdentityRange must reject unmapped hole");
    CHECK(captureAliases() &&
          hasAlias(0ull, reinterpret_cast<UINT64>(alias2) + kEdgeBytes) &&
          !touchesAliasPage(reinterpret_cast<UINT64>(alias3)) &&
          !touchesAliasPage(tailAliasVa),
          "Physical alias enumeration must preserve valid intersections before an unmapped hole");

    // A full window can contain a live PFN twice, with an unmapped hole
    // between those offsets. A second query must preserve the independent VA.
    CHECK(api.XMemMapPhysicalPages(base + kPage64KiB, 1u, nullptr) == base + kPage64KiB &&
          api.XMemMapPhysicalPages(base + kPage64KiB, 1u, pfns + 3u) == base + kPage64KiB,
          "Physical layout repeated PFN remap failed");
    decltype(&XMemCompatQueryPhysicalLayoutBatch) queryLayout = nullptr;
    CHECK(ResolveSymbol(xmem, "XMemCompatQueryPhysicalLayoutBatch", queryLayout),
          "Physical layout batch export missing");
    const XMemCompatPhysicalAliasQuery layoutQueries[]{
        {va0 + kEdgeBytes, 4u * kPage64KiB - 2u * kEdgeBytes},
        {reinterpret_cast<UINT64>(alias2), kPage64KiB},
    };
    XMemCompatPhysicalLayoutSpan layout[5]{};
    XMemCompatPhysicalAliasSlice layoutSlices[]{{7u, 11u}, {13u, 17u}};
    UINT32 layoutCount = 0u;
    UINT64 layoutGen = 0ull;
    layout[0].cpuVa = 0xCAFEull;
    CHECK(!queryLayout(layoutQueries, 2u, layout, 1u, layoutSlices, &layoutCount, &layoutGen) &&
          layoutCount == 5u && layoutGen == getGen() && layout[0].cpuVa == 0xCAFEull &&
          layoutSlices[0].firstSpan == 7u && layoutSlices[1].spanCount == 17u,
          "Physical layout must report required capacity without writing the arrays");
    CHECK(queryLayout(layoutQueries, 2u, layout, 5u, layoutSlices, &layoutCount, &layoutGen) &&
          layoutCount == 5u && layoutGen == getGen() &&
          layoutSlices[0].firstSpan == 0u && layoutSlices[0].spanCount == 4u &&
          layoutSlices[1].firstSpan == 4u && layoutSlices[1].spanCount == 1u &&
          layout[0].sourceOffset == 0ull && layout[0].cpuVa == va0 + kEdgeBytes &&
          layout[0].firstPfn == pfns[0] + kEdgeBytes / 4096u && layout[0].bytes == kPage64KiB - kEdgeBytes &&
          layout[1].sourceOffset == kPage64KiB - kEdgeBytes && layout[1].firstPfn == pfns[3] &&
          layout[1].bytes == kPage64KiB &&
          layout[2].sourceOffset == 2u * kPage64KiB - kEdgeBytes && layout[2].bytes == kPage64KiB &&
          layout[2].cpuVa == 0ull && layout[2].firstPfn == 0ull &&
          layout[3].sourceOffset == 3u * kPage64KiB - kEdgeBytes && layout[3].firstPfn == pfns[3] &&
          layout[3].bytes == kPage64KiB - kEdgeBytes &&
          layout[4].sourceOffset == 0ull && layout[4].cpuVa == reinterpret_cast<UINT64>(alias2) &&
          layout[4].firstPfn == pfns[1] && layout[4].bytes == kPage64KiB,
          "Physical layout must preserve clipped windows, holes, repeated PFNs and direct alias VAs");

    CHECK(api.XMemMapPhysicalPages(alias3b, 1u, nullptr) == alias3b &&
          api.XMemMapPhysicalPages(alias3, 1u, nullptr) == alias3 &&
          api.XMemMapPhysicalPages(alias2, 1u, nullptr) == alias2 &&
          api.XMemMapPhysicalPages(base, kPages, nullptr) == base &&
          VirtualFree(alias3b, 0, MEM_RELEASE) &&
          VirtualFree(alias3, 0, MEM_RELEASE) &&
          VirtualFree(alias2, 0, MEM_RELEASE) &&
          VirtualFree(base, 0, MEM_RELEASE) &&
          api.XMemFreePhysicalPages(kPages, pfns),
          "Phase 11A cleanup failed");

    std::puts("PASS: Phase 11A batched identity, page guard metadata, and single/batched physical aliases with remap");
    return true;
}

bool TestPhase12aLockFreeSectionChunkEpochs(HMODULE xmem, const XMemExports& api) {
    using QuerySectionRangeEpochFn = decltype(&XMemCompatQuerySectionRangeEpoch);
    using IsSectionRangeUnchangedFn = decltype(&XMemCompatIsSectionRangeUnchanged);
    using GetMappingGenFn = UINT64(WINAPI*)();

    QuerySectionRangeEpochFn querySecEpoch = nullptr;
    IsSectionRangeUnchangedFn isSecUnchanged = nullptr;
    GetMappingGenFn getMapGen = nullptr;
    UpdateGpuPageMappingsFn updateGpuMap = nullptr;
    CHECK(ResolveSymbol(xmem, "XMemCompatQuerySectionRangeEpoch", querySecEpoch) &&
          ResolveSymbol(xmem, "XMemCompatIsSectionRangeUnchanged", isSecUnchanged) &&
          ResolveSymbol(xmem, "XMemCompatGetMappingGeneration", getMapGen) &&
          ResolveSymbol(xmem, "XMemCompatUpdateGpuPageMappingsV2", updateGpuMap),
          "Phase 12A section-chunk epoch exports missing");

    constexpr ULONG_PTR kPagesA = 2u;
    constexpr ULONG_PTR kPagesB = 2u;
    ULONG_PTR pfnsA[kPagesA]{};
    ULONG_PTR pfnsB[kPagesB]{};
    ULONG_PTR countA = kPagesA;
    ULONG_PTR countB = kPagesB;
    CHECK(api.XMemAllocatePhysicalPages(kXboxMem64kPages | PAGE_READWRITE, &countA, pfnsA) && countA == kPagesA &&
          api.XMemAllocatePhysicalPages(kXboxMem64kPages | PAGE_READWRITE, &countB, pfnsB) && countB == kPagesB,
          "Phase 12A physical alloc failed");

    auto* baseA = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPagesA * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    auto* baseB = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPagesB * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    auto* aliasA = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    CHECK(baseA != nullptr && baseB != nullptr && aliasA != nullptr,
          "Phase 12A placeholder reserve failed");
    CHECK(api.XMemMapPhysicalPages(baseA, kPagesA, pfnsA) == baseA &&
          api.XMemMapPhysicalPages(baseB, kPagesB, pfnsB) == baseB,
          "Phase 12A initial map failed");

    const UINT64 vaA = reinterpret_cast<UINT64>(baseA);
    XMemCompatSectionRangeEpoch tokA{};
    CHECK(querySecEpoch(0ull, kPage64KiB, &tokA) == FALSE &&
          querySecEpoch(vaA, 0u, &tokA) == FALSE &&
          isSecUnchanged(nullptr) == FALSE &&
          isSecUnchanged(&tokA) == FALSE,
          "Phase 12A section epoch invalid args must fail closed");

    CHECK(querySecEpoch(vaA, kPagesA * kPage64KiB, &tokA) == TRUE &&
          tokA.sectionSlotId != 0u && tokA.chunkCount >= 1u &&
          isSecUnchanged(&tokA) == TRUE,
          "Phase 12A section epoch initial capture failed");

    // Unrelated remap in a separate SectionBlock (baseB) advances global mappingGen
    // WITHOUT invalidating tokA's lock-free section-chunk epoch!
    const UINT64 genBeforeB = getMapGen();
    CHECK(api.XMemMapPhysicalPages(baseB, kPagesB, nullptr) == baseB &&
          api.XMemMapPhysicalPages(baseB, kPagesB, pfnsB) == baseB,
          "Phase 12A unrelated baseB remap failed");
    CHECK(getMapGen() > genBeforeB && isSecUnchanged(&tokA) == TRUE,
          "Phase 12A unrelated section remap must not invalidate tokA");

    // Keep enough independent sections alive to exceed the old modulo-64 registry twice.
    ULONG_PTR unrelatedPfns[129]{};
    for (auto& pfn : unrelatedPfns) {
        ULONG_PTR one = 1u;
        CHECK(api.XMemAllocatePhysicalPages(kXboxMem64kPages | PAGE_READWRITE, &one, &pfn) && one == 1u,
              "Phase 12A unrelated live section allocation failed");
    }
    for (auto& pfn : unrelatedPfns) {
        void* address = aliasA;
        CHECK(api.XMemMapPhysicalPagesScatter(&address, 1u, &pfn) && isSecUnchanged(&tokA) &&
              api.XMemMapPhysicalPagesScatter(&address, 1u, nullptr) && isSecUnchanged(&tokA) &&
              api.XMemFreePhysicalPages(1u, &pfn) && isSecUnchanged(&tokA),
              "Phase 12A independent SectionBlock invalidated a live token");
    }

    // Capture the current public generation so the old fast path would hit
    // during the callback, after the new alias is installed but before commit.
    CHECK(querySecEpoch(vaA, kPagesA * kPage64KiB, &tokA) &&
          tokA.mappingGen == getMapGen() && isSecUnchanged(&tokA),
          "Phase 12A re-capture before batch failed");
    struct BatchObservation {
        const XMemCompatSectionRangeEpoch* token;
        IsSectionRangeUnchangedFn isUnchanged;
        GetMappingGenFn getGen;
        UINT64 callbackBegin = 0ull;
        UINT64 publicGeneration = 0ull;
        BOOL unchanged = TRUE;
        bool mapped = false;
    } observation{&tokA, isSecUnchanged, getMapGen};
    const auto observe = [](void* context, uint64_t begin, uint64_t, bool mapped) noexcept {
        auto& captured = *static_cast<BatchObservation*>(context);
        captured.callbackBegin = begin;
        captured.mapped = mapped;
        captured.publicGeneration = captured.getGen();
        captured.unchanged = captured.isUnchanged(captured.token);
    };
    const ScarlettVmMappingOp aliasOp = {kIncrementing, 0u, 1u};
    const UINT64 vaAlias = reinterpret_cast<UINT64>(aliasA);
    const ScarlettVmRange aliasRange = {vaAlias, 1u, 0u, &aliasOp};
    UINT64 mappedPages = 0ull, unmappedPages = 0ull;
    CHECK(updateGpuMap(1u, &aliasRange, vaA, static_cast<UINT32>(kPagesA), 0u,
                       &mappedPages, &unmappedPages, observe, &observation) &&
          mappedPages == 1ull && unmappedPages == 0ull,
          "Phase 12A aliasA batch map failed");
    CHECK(observation.mapped && observation.callbackBegin == vaAlias &&
          observation.publicGeneration == tokA.mappingGen && observation.unchanged == FALSE,
          "Phase 12A section epoch must reject a changed mapping while the public generation is frozen");
    CHECK(isSecUnchanged(&tokA) == FALSE,
          "Phase 12A adding alias to baseA section chunk must invalidate tokA");
    // Match the published generation with an older section sum, as in a
    // snapshot assembled across a section update. The sum must still win.
    auto inconsistentEpoch = tokA;
    inconsistentEpoch.mappingGen = getMapGen();
    CHECK(!isSecUnchanged(&inconsistentEpoch),
          "Phase 12A matching global generation must not hide a stale section epoch");

    // Re-capture tokA after alias map, then unmap aliasA -> must invalidate again!
    CHECK(querySecEpoch(vaA, kPagesA * kPage64KiB, &tokA) == TRUE &&
          isSecUnchanged(&tokA) == TRUE,
          "Phase 12A re-capture after alias failed");
    CHECK(api.XMemMapPhysicalPages(aliasA, 1u, nullptr) == aliasA,
          "Phase 12A aliasA unmap failed");
    CHECK(isSecUnchanged(&tokA) == FALSE,
          "Phase 12A unmapping aliasA must invalidate tokA");

    // Re-capture tokA, unmap baseA -> querySecEpoch rejects unmapped VA and tokA invalidates.
    CHECK(querySecEpoch(vaA, kPagesA * kPage64KiB, &tokA) == TRUE &&
          isSecUnchanged(&tokA) == TRUE,
          "Phase 12A second re-capture failed");
    CHECK(api.XMemMapPhysicalPages(baseA, kPagesA, nullptr) == baseA,
          "Phase 12A baseA unmap failed");
    CHECK(isSecUnchanged(&tokA) == FALSE,
          "Phase 12A unmapping baseA must invalidate tokA");
    XMemCompatSectionRangeEpoch unmappedTok{};
    CHECK(querySecEpoch(vaA, kPagesA * kPage64KiB, &unmappedTok) == FALSE,
          "Phase 12A querySecEpoch must reject unmapped range");

    const UINT64 vaB = reinterpret_cast<UINT64>(baseB);
    XMemCompatSectionRangeEpoch tokB{};
    CHECK(querySecEpoch(vaB, kPagesB * kPage64KiB, &tokB) &&
          isSecUnchanged(&tokB) && api.XMemFreePhysicalPages(1u, pfnsB),
          "Phase 12A physical withdrawal test setup failed");
    XMemCompatSectionRangeEpoch liveTok{}, freedTok{};
    CHECK(!isSecUnchanged(&tokB) && !querySecEpoch(vaB, kPage64KiB, &freedTok) &&
          querySecEpoch(vaB + kPage64KiB, kPage64KiB, &liveTok) && isSecUnchanged(&liveTok),
          "Phase 12A capture must reject a freed PFN even when its OS view remains mapped");

    CHECK(api.XMemMapPhysicalPages(baseB, kPagesB, nullptr) == baseB &&
          VirtualFree(aliasA, 0, MEM_RELEASE) &&
          VirtualFree(baseB, 0, MEM_RELEASE) &&
          VirtualFree(baseA, 0, MEM_RELEASE) &&
          api.XMemFreePhysicalPages(1u, pfnsB + 1u) &&
          api.XMemFreePhysicalPages(kPagesA, pfnsA),
          "Phase 12A cleanup failed");

    std::puts("PASS: Phase 12A XMemCompatQuerySectionRangeEpoch and lock-free XMemCompatIsSectionRangeUnchanged");
    return true;
}

bool TestDirectPhysicalLayoutLease(HMODULE xmem, const XMemExports& api) {
    decltype(&XMemCompatTryGetStableMappingGeneration) getGeneration = nullptr;
    decltype(&XMemCompatAcquireDirectPhysicalLayoutLease) acquire = nullptr;
    decltype(&XMemCompatWithPhysicalLayoutLeases) submit = nullptr;
    decltype(&XMemCompatWriteLeasedPhysicalRangeRuns) write = nullptr;
    decltype(&XMemCompatReleasePhysicalLayoutLease) release = nullptr;
    decltype(&XMemCompatQueryMemoryAccounting) accounting = nullptr;
    UpdateGpuPageMappingsFn update = nullptr;
    CHECK(ResolveSymbol(xmem, "XMemCompatTryGetStableMappingGeneration", getGeneration) &&
          ResolveSymbol(xmem, "XMemCompatAcquireDirectPhysicalLayoutLease", acquire) &&
          ResolveSymbol(xmem, "XMemCompatWithPhysicalLayoutLeases", submit) &&
          ResolveSymbol(xmem, "XMemCompatWriteLeasedPhysicalRangeRuns", write) &&
          ResolveSymbol(xmem, "XMemCompatReleasePhysicalLayoutLease", release) &&
          ResolveSymbol(xmem, "XMemCompatQueryMemoryAccounting", accounting) &&
          ResolveSymbol(xmem, "XMemCompatUpdateGpuPageMappingsV2", update),
          "Physical layout lease exports missing");

    using Lease = std::unique_ptr<XMemCompatPhysicalLayoutLease, decltype(release)>;
    constexpr ULONG_PTR kPages = 4u;
    ULONG_PTR primary[kPages]{}, other[1]{};
    ULONG_PTR count = kPages, otherCount = 1u;
    const DWORD flags = kXboxMem64kPages | PAGE_READWRITE;
    CHECK(api.XMemAllocatePhysicalPages(flags, &count, primary) && count == kPages &&
          api.XMemAllocatePhysicalPages(flags, &otherCount, other) && otherCount == 1u,
          "Physical layout lease PFN allocations failed");
    const auto reserve = [&](SIZE_T pages) {
        return static_cast<uint8_t*>(api.XMemVirtualAlloc(
            nullptr, pages * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    };
    auto* const writer = reserve(3u);
    auto* const peer = reserve(2u);
    auto* const unrelated = reserve(1u);
    CHECK(writer && peer && unrelated, "Physical layout lease reservations failed");
    ULONG_PTR scattered[]{primary[0], primary[2], primary[3]};
    CHECK(api.XMemMapPhysicalPages(writer, 3u, scattered) == writer &&
          api.XMemMapPhysicalPages(peer, 2u, primary + 2u) == peer &&
          api.XMemMapPhysicalPages(unrelated, 1u, other) == unrelated,
          "Physical layout lease scatter/alias maps failed");

    const XMemCompatPhysicalAliasQuery windows[]{
        {reinterpret_cast<UINT64>(writer) + 16u, 3u * kPage64KiB - 16u},
        {reinterpret_cast<UINT64>(peer), 2u * kPage64KiB}};
    UINT64 generation = 0ull;
    const auto capture = [&](UINT64 version, Lease& lease) {
        XMemCompatPhysicalLayoutLease* result = nullptr;
        const HRESULT hr = acquire(windows, 2u, version, &result);
        lease.reset(result);
        return hr;
    };
    Lease initial(nullptr, release), current(nullptr, release);
    CHECK(getGeneration(&generation) && capture(generation, initial) == S_OK && initial,
          "Could not lease both overlapping windows with scattered PFNs");

    struct SubmitProbe {
        static HRESULT WINAPI Count(void* ctx) {
            ++*static_cast<UINT*>(ctx);
            return S_FALSE;
        }
    };
    UINT callbacks = 0u;
    const auto enqueue = [&](const Lease& lease) {
        const auto* ptr = lease.get();
        return submit(&ptr, 1u, &SubmitProbe::Count, &callbacks);
    };
    CHECK(api.XMemMapPhysicalPages(unrelated, 1u, nullptr) == unrelated &&
          api.XMemMapPhysicalPages(unrelated, 1u, other) == unrelated &&
          capture(generation, current) == HRESULT_FROM_WIN32(ERROR_RETRY) && !current &&
          enqueue(initial) == S_FALSE && callbacks == 1u,
          "Unrelated remap changed an existing lease or admitted an old acquisition snapshot");

    // A real V2 callback runs with the mapping lock exclusively held. An
    // enqueue from that scope must fail without waiting for its own lock.
    struct BatchProbe {
        decltype(submit) submitFn;
        const XMemCompatPhysicalLayoutLease* lease;
        UINT* callbacks;
        HRESULT observed = E_FAIL;
        static void Report(void* ctx, UINT64, UINT64, bool) noexcept {
            auto& probe = *static_cast<BatchProbe*>(ctx);
            probe.observed = probe.submitFn(&probe.lease, 1u, &SubmitProbe::Count, probe.callbacks);
        }
    } probe{submit, initial.get(), &callbacks};
    const ScarlettVmMappingOp replace{kIncrementing, 0u, 1u};
    const ScarlettVmRange remap{reinterpret_cast<UINT64>(writer + kPage64KiB), 1u, 0u, &replace};
    CHECK(update(1u, &remap, reinterpret_cast<UINT64>(unrelated), 1u, 0u,
                 nullptr, nullptr, &BatchProbe::Report, &probe) &&
          probe.observed == HRESULT_FROM_WIN32(ERROR_BUSY) && callbacks == 1u &&
          api.XMemMapPhysicalPages(writer + kPage64KiB, 1u, primary + 2u) == writer + kPage64KiB &&
          enqueue(initial) == HRESULT_FROM_WIN32(ERROR_RETRY) && callbacks == 1u,
          "A-B-A remap incorrectly admitted the old view");
    initial.reset();
    CHECK(getGeneration(&generation) && capture(generation, current) == S_OK && current,
          "Could not lease restored physical family");

    // Freeing an unbound PFN in the same section does not retire a live view.
    CHECK(api.XMemFreePhysicalPages(1u, primary + 1u) && enqueue(current) == S_FALSE && callbacks == 2u,
          "Freeing an unrelated PFN in the same section rejected the live views");

    // A concurrent remap cannot finish between validation and the callback.
    using Event = std::unique_ptr<void, decltype(&CloseHandle)>;
    Event remapStart(CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
    Event remapDone(CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle);
    CHECK(remapStart && remapDone, "Physical layout lease events failed");
    bool remapSucceeded = false;
    std::thread remapper([&] {
        if (WaitForSingleObject(remapStart.get(), 5000u) != WAIT_OBJECT_0) return;
        remapSucceeded = api.XMemMapPhysicalPages(writer, 1u, other) == writer;
        SetEvent(remapDone.get());
    });
    struct EnqueueProbe {
        HANDLE start;
        HANDLE done;
        static HRESULT WINAPI Check(void* ctx) {
            const auto& probe = *static_cast<const EnqueueProbe*>(ctx);
            return SetEvent(probe.start) && WaitForSingleObject(probe.done, 60u) == WAIT_TIMEOUT ? S_OK : E_FAIL;
        }
    } admission{remapStart.get(), remapDone.get()};
    const auto* observed = current.get();
    const HRESULT admitted = submit(&observed, 1u, &EnqueueProbe::Check, &admission);
    remapper.join();
    CHECK(admitted == S_OK && remapSucceeded && enqueue(current) == HRESULT_FROM_WIN32(ERROR_RETRY),
          "Direct remap crossed the submission admission boundary");
    constexpr SIZE_T kCrossingOffset = kPage64KiB - 16u - 4u;
    const uint8_t kCompletedGpuBytes[]{0xA9u, 0xBAu, 0xCBu, 0xDCu, 0xEDu, 0xFEu, 0x21u, 0x32u};
    const XMemCompatLeasedPhysicalWriteRun mixedRuns[]{
        {0u, kCompletedGpuBytes, sizeof(kCompletedGpuBytes)}, {12u, kCompletedGpuBytes, 4u}};
    std::memset(writer + kPage64KiB - 4u, 0x17, 4u);
    peer[4] = 0xE3u;
    CHECK(write(current.get(), windows[0].startTitleVa, kCrossingOffset, 16u, mixedRuns, 2u) == S_OK &&
          std::memcmp(writer + kPage64KiB - 4u, "\x17\x17\x17\x17", 4u) == 0 &&
          std::memcmp(peer, kCompletedGpuBytes + 4u, 4u) == 0 && peer[4] == 0xE3u &&
          std::memcmp(peer + 8u, kCompletedGpuBytes, 4u) == 0,
          "Cross-page publication after remap must update the captured Section and peer only");
    current.reset();
    CHECK(api.XMemMapPhysicalPages(writer, 1u, primary) == writer &&
          std::memcmp(writer + kPage64KiB - 4u, kCompletedGpuBytes, 4u) == 0 &&
          getGeneration(&generation) && capture(generation, current) == S_OK && current,
          "Could not recapture after the concurrent remap");

    // Retiring a mapped PFN leaves its OS view intact until explicit unmap.
    CHECK(api.XMemFreePhysicalPages(1u, primary + 2u) &&
          enqueue(current) == HRESULT_FROM_WIN32(ERROR_RETRY) && callbacks == 2u,
          "Retired PFN remained admissible through its old OS mapping");
    const uint8_t kRetiredGpuBytes[4]{};
    const XMemCompatLeasedPhysicalWriteRun retiredRuns[]{
        {0u, kRetiredGpuBytes, sizeof(kRetiredGpuBytes)}, {12u, kRetiredGpuBytes, sizeof(kRetiredGpuBytes)}};
    CHECK(write(current.get(), windows[0].startTitleVa, kCrossingOffset, 16u, retiredRuns, 2u) ==
              HRESULT_FROM_WIN32(ERROR_RETRY) &&
          std::memcmp(writer + kPage64KiB - 4u, kCompletedGpuBytes, 4u) == 0,
          "Retirement of the last PFN must reject the upload before writing the first");
    CHECK(api.XMemMapPhysicalPages(writer, 3u, nullptr) == writer &&
          api.XMemMapPhysicalPages(peer, 2u, nullptr) == peer &&
          api.XMemFreePhysicalPages(1u, primary) &&
          api.XMemFreePhysicalPages(1u, primary + 3u),
          "Failed to retire the old alias family");
    XMEM_COMPAT_MEMORY_ACCOUNTING retained{}, retired{};
    CHECK(accounting(&retained), "Could not sample the retained section");
    current.reset();
    CHECK(accounting(&retired) && retired.sectionCount + 1u == retained.sectionCount &&
          retired.sectionBytes < retained.sectionBytes,
          "The old section must survive unmap/free and retire when its lease is released");
    CHECK(api.XMemMapPhysicalPages(unrelated, 1u, nullptr) == unrelated &&
          VirtualFree(unrelated, 0u, MEM_RELEASE) && VirtualFree(peer, 0u, MEM_RELEASE) &&
          VirtualFree(writer, 0u, MEM_RELEASE) && api.XMemFreePhysicalPages(1u, other),
          "Physical layout lease cleanup failed");
    std::puts("PASS: Physical layout leases admit exact views, publish to old physical pages, and reject retired PFNs");
    return true;
}

bool TestPhase13aExternalMappingBoundsLockFree(HMODULE xmem, const XMemExports& api) {
    using QueryIdentityRangeFn = decltype(&XMemCompatQueryMappedIdentityRange);

    QueryIdentityRangeFn queryIdRange = nullptr;
    CHECK(ResolveSymbol(xmem, "XMemCompatQueryMappedIdentityRange", queryIdRange),
          "Phase 13A XMemCompatQueryMappedIdentityRange missing");

    ULONG_PTR pfn = 0u;
    ULONG_PTR count = 1u;
    CHECK(api.XMemAllocatePhysicalPages(kXboxMem64kPages | PAGE_READWRITE, &count, &pfn) && count == 1u,
          "Phase 13A physical alloc failed");

    // Reserve and release a 64 KiB VA outside any XMem placeholder pool to create an
    // external active mapping (ownerRegionBase == 0).
    void* probeVa = VirtualAlloc(nullptr, kPage64KiB, MEM_RESERVE, PAGE_NOACCESS);
    CHECK(probeVa != nullptr && VirtualFree(probeVa, 0, MEM_RELEASE),
          "Phase 13A probe VA selection failed");
    void* extMapped = api.XMemMapPhysicalPages(probeVa, 1u, &pfn);
    CHECK(extMapped == probeVa, "Phase 13A external physical map failed");

    void* privMem = VirtualAlloc(nullptr, 2u * kPage64KiB, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    CHECK(privMem != nullptr, "Phase 13A MEM_PRIVATE alloc failed");

    // 1. Overlapping the external active mapping MUST resolve its physical PFN accurately.
    XMemCompatPageIdentityEntry idBuf[4]{};
    UINT32 pageCount = 0u;
    UINT64 mapGen = 0ull;
    const UINT64 extVa = reinterpret_cast<UINT64>(extMapped);
    CHECK(queryIdRange(extVa, kPage64KiB, idBuf, 4u, &pageCount, &mapGen) == TRUE &&
          pageCount == 1u && idBuf[0].cpuVa == extVa && idBuf[0].physicalPfn == pfn,
          "Phase 13A external mapping identity mismatch");

    // 2. Disjoint MEM_PRIVATE range resolves lock-free with physicalPfn == 0 while external map is active.
    const UINT64 privVa = reinterpret_cast<UINT64>(privMem);
    CHECK(queryIdRange(privVa, 2u * kPage64KiB, idBuf, 4u, &pageCount, &mapGen) == TRUE &&
          pageCount == 2u &&
          idBuf[0].cpuVa == privVa && idBuf[0].physicalPfn == 0ull &&
          idBuf[1].cpuVa == privVa + kPage64KiB && idBuf[1].physicalPfn == 0ull,
          "Phase 13A disjoint MEM_PRIVATE identity mismatch with active external mapping");

    // 3. Unmap external mapping (tightening external bounds) and re-verify disjoint MEM_PRIVATE.
    CHECK(api.XMemMapPhysicalPages(extMapped, 1u, nullptr) == extMapped,
          "Phase 13A external unmap failed");
    CHECK(queryIdRange(privVa, 2u * kPage64KiB, idBuf, 4u, &pageCount, &mapGen) == TRUE &&
          pageCount == 2u && idBuf[0].cpuVa == privVa && idBuf[0].physicalPfn == 0ull,
          "Phase 13A MEM_PRIVATE identity mismatch after external unmap");

    CHECK(VirtualFree(privMem, 0, MEM_RELEASE) && api.XMemFreePhysicalPages(1u, &pfn),
          "Phase 13A cleanup failed");

    std::puts("PASS: Phase 13A lock-free external active mapping bounds verified");
    return true;
}

bool TestPhase21LogicalPoolPeerGenAndContiguousIdentity(HMODULE xmem, const XMemExports& api) {
    using QueryIdentityRangeFn = decltype(&XMemCompatQueryMappedIdentityRange);
    using QueryMetaFn = PfnXMemCompatQueryRegionMetadata;
    using PeerGenFn = PfnXMemCompatGetLogicalPoolPeerGeneration;

    QueryIdentityRangeFn queryIdRange = nullptr;
    QueryMetaFn queryMeta = nullptr;
    PeerGenFn peerGen = nullptr;
    CHECK(ResolveSymbol(xmem, "XMemCompatQueryMappedIdentityRange", queryIdRange) &&
          ResolveSymbol(xmem, "XMemCompatQueryRegionMetadata", queryMeta) &&
          ResolveSymbol(xmem, "XMemCompatGetLogicalPoolPeerGeneration", peerGen),
          "Phase 21 missing XMemCompatGetLogicalPoolPeerGeneration / metadata / identity exports");

    constexpr ULONG_PTR kPoolPages = 5u;
    constexpr ULONG_PTR kOtherPages = 7u;
    ULONG_PTR pfnsA[kPoolPages]{};
    ULONG_PTR pfnsB[2]{};
    ULONG_PTR pfnsC[2]{};
    ULONG_PTR gotA = kPoolPages, gotB = 2u, gotC = 2u;
    CHECK(api.XMemAllocatePhysicalPages(kXboxMem64kPages | PAGE_READWRITE, &gotA, pfnsA) && gotA == kPoolPages &&
          api.XMemAllocatePhysicalPages(kXboxMem64kPages | PAGE_READWRITE, &gotB, pfnsB) && gotB == 2u &&
          api.XMemAllocatePhysicalPages(kXboxMem64kPages | PAGE_READWRITE, &gotC, pfnsC) && gotC == 2u,
          "Phase 21 physical page allocations failed");

    auto* poolA = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPoolPages * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    auto* poolB = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kPoolPages * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x03ull, PAGE_READWRITE));
    auto* poolC = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, kOtherPages * kPage64KiB, MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    CHECK(poolA && poolB && poolC, "Phase 21 placeholder pool reservations failed");

    const UINT64 vaA = reinterpret_cast<UINT64>(poolA);
    const UINT64 vaB = reinterpret_cast<UINT64>(poolB);
    const UINT64 vaC = reinterpret_cast<UINT64>(poolC);

    // 1. Metadata flag XMEM_COMPAT_REGION_FLAG_HAS_LOGICAL_POOL_PEER distinguishes same-size peer pools.
    XMEM_COMPAT_REGION_METADATA metaA{sizeof(metaA)}, metaB{sizeof(metaB)}, metaC{sizeof(metaC)};
    CHECK(queryMeta(vaA, &metaA) == TRUE && (metaA.flags & XMEM_COMPAT_REGION_FLAG_HAS_LOGICAL_POOL_PEER) != 0u &&
          queryMeta(vaB, &metaB) == TRUE && (metaB.flags & XMEM_COMPAT_REGION_FLAG_HAS_LOGICAL_POOL_PEER) != 0u &&
          queryMeta(vaC, &metaC) == TRUE && (metaC.flags & XMEM_COMPAT_REGION_FLAG_HAS_LOGICAL_POOL_PEER) == 0u,
          "Phase 21 HAS_LOGICAL_POOL_PEER metadata flag mismatch");

    // 2. Peer generation ignores unrelated-size pools and own-pool maps, but bumps on peer map/unmap.
    CHECK(api.XMemMapPhysicalPages(poolA, kPoolPages, pfnsA) == poolA, "Phase 21 poolA map failed");
    const UINT64 genA0 = peerGen(vaA);
    const UINT64 genB0 = peerGen(vaB);
    CHECK(genA0 != 0ull && genB0 != 0ull, "Phase 21 peerGen returned zero while stable");

    // Different-size pool C mapping/unmapping must NOT bump poolA's peer generation.
    CHECK(api.XMemMapPhysicalPages(poolC, 2u, pfnsC) == poolC, "Phase 21 poolC map failed");
    CHECK(peerGen(vaA) == genA0, "Phase 21 unrelated-size poolC map bumped poolA peerGen");
    CHECK(api.XMemMapPhysicalPages(poolC, 2u, nullptr) == poolC, "Phase 21 poolC unmap failed");
    CHECK(peerGen(vaA) == genA0, "Phase 21 unrelated-size poolC unmap bumped poolA peerGen");

    // Same-size peer poolB mapping MUST bump poolA's peerGen without bumping poolB's own peerGen.
    CHECK(api.XMemMapPhysicalPages(poolB, 2u, pfnsB) == poolB, "Phase 21 poolB map failed");
    const UINT64 genA1 = peerGen(vaA);
    CHECK(genA1 != 0ull && genA1 != genA0, "Phase 21 peer poolB map did not bump poolA peerGen");
    CHECK(peerGen(vaB) == genB0, "Phase 21 own poolB map unexpectedly bumped poolB peerGen");

    // Unmapping peer poolB MUST bump poolA's peerGen again.
    CHECK(api.XMemMapPhysicalPages(poolB, 2u, nullptr) == poolB, "Phase 21 poolB unmap failed");
    const UINT64 genA2 = peerGen(vaA);
    CHECK(genA2 != 0ull && genA2 != genA1, "Phase 21 peer poolB unmap did not bump poolA peerGen");

    // 2b. R24 soundness: cross-size alias, intra-pool double-alias, and external non-placeholder
    //     views MUST bump poolA's peerGen, while unaliased own-pool maps MUST NOT false-bump it.
    CHECK(api.XMemMapPhysicalPages(poolC, 1u, &pfnsA[0]) == poolC, "Phase 21 cross-size alias map failed");
    const UINT64 genA3 = peerGen(vaA);
    CHECK(genA3 != 0ull && genA3 != genA2, "Phase 21 cross-size poolC alias of pfnsA[0] did not bump poolA peerGen");
    CHECK(api.XMemMapPhysicalPages(poolC, 1u, nullptr) == poolC, "Phase 21 cross-size alias unmap failed");
    const UINT64 genA4 = peerGen(vaA);
    CHECK(genA4 != 0ull && genA4 != genA3, "Phase 21 cross-size poolC alias unmap did not bump poolA peerGen");

    // Unmap poolA[4] (distinct PFN) and map unaliased pfnsB[0] at poolA[4]: zero false bump.
    CHECK(api.XMemMapPhysicalPages(poolA + 4u * kPage64KiB, 1u, nullptr) == poolA + 4u * kPage64KiB,
          "Phase 21 poolA[4] unmap failed");
    CHECK(peerGen(vaA) == genA4, "Phase 21 unaliased own-pool unmap unexpectedly bumped poolA peerGen");
    CHECK(api.XMemMapPhysicalPages(poolA + 4u * kPage64KiB, 1u, &pfnsB[0]) == poolA + 4u * kPage64KiB,
          "Phase 21 poolA[4] distinct map failed");
    CHECK(peerGen(vaA) == genA4, "Phase 21 unaliased own-pool map unexpectedly bumped poolA peerGen");

    // Intra-pool double-alias: map pfnsA[0] at poolA[4] while also mapped at poolA[0].
    CHECK(api.XMemMapPhysicalPages(poolA + 4u * kPage64KiB, 1u, &pfnsA[0]) == poolA + 4u * kPage64KiB,
          "Phase 21 intra-pool double-alias map failed");
    const UINT64 genA5 = peerGen(vaA);
    CHECK(genA5 != 0ull && genA5 != genA4, "Phase 21 intra-pool double-alias map did not bump poolA peerGen");
    CHECK(api.XMemMapPhysicalPages(poolA + 4u * kPage64KiB, 1u, nullptr) == poolA + 4u * kPage64KiB,
          "Phase 21 intra-pool double-alias unmap failed");
    const UINT64 genA6 = peerGen(vaA);
    CHECK(genA6 != 0ull && genA6 != genA5, "Phase 21 intra-pool double-alias unmap did not bump poolA peerGen");

    // Restore poolA[4] -> pfnsA[4] so contiguous identity check below sees all 5 pages.
    CHECK(api.XMemMapPhysicalPages(poolA + 4u * kPage64KiB, 1u, &pfnsA[4]) == poolA + 4u * kPage64KiB,
          "Phase 21 poolA[4] restore failed");
    CHECK(peerGen(vaA) == genA6, "Phase 21 unaliased own-pool restore unexpectedly bumped poolA peerGen");

    // External non-placeholder view (ownerRegionBase == 0) MUST bump poolA's peerGen on map & unmap.
    void* extPh = api.XMemVirtualAlloc(
        nullptr, kPage64KiB, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, 1ull, PAGE_NOACCESS);
    CHECK(extPh != nullptr, "Phase 21 external placeholder reserve failed");
    CHECK(api.XMemMapPhysicalPages(extPh, 1u, &pfnsA[0]) == extPh, "Phase 21 external alias map failed");
    const UINT64 genA7 = peerGen(vaA);
    CHECK(genA7 != 0ull && genA7 != genA6, "Phase 21 external view map did not bump poolA peerGen");
    CHECK(api.XMemMapPhysicalPages(extPh, 1u, nullptr) == extPh, "Phase 21 external alias unmap failed");
    const UINT64 genA8 = peerGen(vaA);
    CHECK(genA8 != 0ull && genA8 != genA7, "Phase 21 external view unmap did not bump poolA peerGen");
    CHECK(VirtualFree(extPh, 0u, MEM_RELEASE) == TRUE, "Phase 21 external placeholder release failed");

    // 3. Contiguous direct-mapping fast path in XMemCompatQueryMappedIdentityRange (aligned + sub-page).
    XMemCompatPageIdentityEntry idBuf[8]{};
    UINT32 pageCount = 0u;
    UINT64 mapGen = 0ull;
    CHECK(queryIdRange(vaA + 0x1234ull, 3u * kPage64KiB, idBuf, 8u, &pageCount, &mapGen) == TRUE &&
          pageCount == 4u &&
          idBuf[0].cpuVa == vaA + 0x1234ull && idBuf[0].physicalPfn == static_cast<UINT64>(pfnsA[0]) + 1ull &&
          idBuf[1].cpuVa == vaA + kPage64KiB && idBuf[1].physicalPfn == static_cast<UINT64>(pfnsA[1]) &&
          idBuf[2].cpuVa == vaA + 2u * kPage64KiB && idBuf[2].physicalPfn == static_cast<UINT64>(pfnsA[2]) &&
          idBuf[3].cpuVa == vaA + 3u * kPage64KiB && idBuf[3].physicalPfn == static_cast<UINT64>(pfnsA[3]),
          "Phase 21 contiguous direct XMemCompatQueryMappedIdentityRange mismatch");

    // 4. Releasing peer poolB (and reconciling via working-set query) clears
    //    HAS_LOGICAL_POOL_PEER on poolA and bumps poolA's peerGen.
    CHECK(VirtualFree(poolB, 0u, MEM_RELEASE) == TRUE, "Phase 21 poolB release failed");
    XMemWorkingSetStatistics ws{};
    CHECK(api.XMemGetWorkingSetStatistics(kXMemWorkingSetTitle, &ws) == TRUE,
          "Phase 21 working-set reconciliation failed");
    XMEM_COMPAT_REGION_METADATA metaAAfter{sizeof(metaAAfter)};
    CHECK(queryMeta(vaA, &metaAAfter) == TRUE &&
          (metaAAfter.flags & XMEM_COMPAT_REGION_FLAG_HAS_LOGICAL_POOL_PEER) == 0u,
          "Phase 21 HAS_LOGICAL_POOL_PEER did not clear after peer release");
    CHECK(peerGen(vaA) != genA2, "Phase 21 peer release did not bump poolA peerGen");

    CHECK(api.XMemMapPhysicalPages(poolA, kPoolPages, nullptr) == poolA &&
          VirtualFree(poolA, 0u, MEM_RELEASE) == TRUE &&
          VirtualFree(poolC, 0u, MEM_RELEASE) == TRUE &&
          api.XMemFreePhysicalPages(kPoolPages, pfnsA) == TRUE &&
          api.XMemFreePhysicalPages(2u, pfnsB) == TRUE &&
          api.XMemFreePhysicalPages(2u, pfnsC) == TRUE,
          "Phase 21 cleanup failed");

    std::puts("PASS: Phase 21 XMemCompatGetLogicalPoolPeerGeneration, HAS_LOGICAL_POOL_PEER, and contiguous identity range verified");
    return true;
}

bool TestM1XssSpecsAndDeferCap() {
    constexpr auto xss = pc_compat::GetConsoleHardwareSpecs(pc_compat::ConsoleProfile::XSS);
    static_assert(xss.totalMemoryBytes == 10ULL * 1024ULL * 1024ULL * 1024ULL);
    static_assert(xss.titleMemoryBytes == 8ULL * 1024ULL * 1024ULL * 1024ULL);
    static_assert(xss.gpuComputeUnits == 20u);
    static_assert(xss.defaultRenderWidth == 1280u && xss.defaultRenderHeight == 720u);
    static_assert(pc_compat::xmem::kDefaultDeferUnmapMaxPendingBytes == 64u * 1024u * 1024u);
    pc_compat::RuntimeConfig defaultCfg{};
    CHECK(defaultCfg.consoleProfile == pc_compat::ConsoleProfile::XSS,
          "Default RuntimeConfig consoleProfile must be XSS");
    std::puts("PASS: M1 XSS hardware specs and 64 MiB deferred-unmap backlog cap verified");
    return true;
}

int main() {
    if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        std::fprintf(stderr, "FAIL: SetDefaultDllDirectories err=%lu\n", GetLastError());
        return 1;
    }

    const std::wstring dllPath = GetSiblingDllPath();
    if (!TestClzeroVehFromDll(dllPath)) return 1;

    const HMODULE xmem = LoadLibraryW(dllPath.c_str());
    if (!xmem) {
        std::fprintf(stderr, "FAIL: LoadLibraryW(%ls) err=%lu\n", dllPath.c_str(), GetLastError());
        return 1;
    }

    XMemExports api{};
    const bool ok =
        ResolveAllExports(xmem, api) &&
        TestAllocStatsTransferAndVirtualAlloc(api) &&
        TestSplitGraphicsPool(xmem, api) &&
        TestPhysicalPagesAndCompatBridge(xmem, api) &&
        TestPhysicalMapBatchRollback(api) &&
        TestWriteWatch(xmem, api) &&
        TestGdkxAttributesAndRegionMetadata(xmem, api) &&
        TestPhysicalSectionAccounting(xmem, api) &&
        TestPhase10aBatchedCompatExports(xmem, api) &&
        TestPhase11aBatchedIdentityAndPageGuardV2(xmem, api) &&
        TestPhase12aLockFreeSectionChunkEpochs(xmem, api) &&
        TestDirectPhysicalLayoutLease(xmem, api) &&
        TestPhase13aExternalMappingBoundsLockFree(xmem, api) &&
        TestPhase21LogicalPoolPeerGenAndContiguousIdentity(xmem, api) &&
        TestM1XssSpecsAndDeferCap();
    FreeLibrary(xmem);
    if (ok) {
        std::puts("ALL XMEM TESTS PASSED");
        return 0;
    }
    return 1;
}
