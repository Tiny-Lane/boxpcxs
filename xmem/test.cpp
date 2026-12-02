#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include "../cpu_isa_compat/cpu_isa_compat.h"
#include "xmem_write_watch.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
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
constexpr DWORD kXboxPageGpuReadOnly = PAGE_GRAPHICS_READONLY;
constexpr DWORD kXboxPageGpuCoherent = PAGE_GRAPHICS_COHERENT;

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

constexpr ULONGLONG MakeXAllocAttributes(
    uint32_t objectType, uint32_t pageSizeCode, uint32_t allocatorId,
    uint32_t alignCode, uint32_t memProtect, bool zeroInit, uint32_t memType) noexcept {
    return (static_cast<ULONGLONG>(objectType & 0x1FFFu) << 0u) |
           (static_cast<ULONGLONG>(pageSizeCode & 0x3u) << 14u) |
           (static_cast<ULONGLONG>(allocatorId & 0xFFu) << 16u) |
           (static_cast<ULONGLONG>(alignCode & 0xFu) << 24u) |
           (static_cast<ULONGLONG>(memProtect & 0x3u) << 28u) |
           (static_cast<ULONGLONG>(zeroInit ? 1u : 0u) << 30u) |
           (static_cast<ULONGLONG>(memType & 0xFu) << 31u);
}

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

bool TestCpuIsaCompatSmoke(const std::wstring& dllPath) {
    using namespace pc_compat::clzero;
    const uint8_t abc[3] = {'a', 'b', 'c'};
    constexpr std::array<uint8_t, 32> kAbcSha256 = {
        0xBAu, 0x78u, 0x16u, 0xBFu, 0x8Fu, 0x01u, 0xCFu, 0xEAu,
        0x41u, 0x41u, 0x40u, 0xDEu, 0x5Du, 0xAEu, 0x22u, 0x23u,
        0xB0u, 0x03u, 0x61u, 0xA3u, 0x96u, 0x17u, 0x7Au, 0x9Cu,
        0xB4u, 0x10u, 0xFFu, 0x61u, 0xF2u, 0x00u, 0x15u, 0xADu,
    };
    CHECK(Sha256(abc, 3u) == kAbcSha256, "SHA-256 'abc' vector mismatch");
    const CpuFeatures cpu = DetectCpuFeatures();
    if (cpu.bestIsa == IsaKind::Avx2) CHECK(cpu.hasAvx && cpu.osYmmEnabled && cpu.hasAvx2, "AVX2 CPUID mismatch");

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
    std::printf("PASS: CPU ISA compat smoke (SHA-256, hasClzero=%d, isa=%s, live CLZERO VEH)\n",
                cpu.hasClzero ? 1 : 0, IsaHotPatchLabel(cpu.bestIsa));
    return true;
}

bool TestAllocStatsTransferAndVirtualAlloc(const XMemExports& api) {
    CHECK(api.XMemIsToolsMemAvailable() == FALSE, "XMemIsToolsMemAvailable must be FALSE");
    api.XMemFree(nullptr, 0);
    api.XMemFreeDefault(nullptr, 0);

    struct Case { SIZE_T size; ULONGLONG attrs; SIZE_T align; };
    const Case cases[] = {
        {512u,    MakeXAllocAttributes(1, 0, 1, 0,  1, false, 0), 64u},
        {8192u,   MakeXAllocAttributes(3, 0, 1, 11, 1, true,  0), 4096u},
        {16384u,  MakeXAllocAttributes(4, 1, 1, 0,  1, true,  0), kPage64KiB},
        {65536u,  MakeXAllocAttributes(5, 2, 1, 0,  1, true,  0), kPage2MiB},
        {131072u, MakeXAllocAttributes(6, 3, 1, 0,  1, true,  1), kPage4MiB},
    };
    std::vector<std::pair<void*, ULONGLONG>> live;
    for (size_t i = 0u; i < std::size(cases); ++i) {
        const auto& c = cases[i];
        void* p = (i % 2u == 0u) ? api.XMemAlloc(c.size, c.attrs) : api.XMemAllocDefault(c.size, c.attrs);
        CHECK(p != nullptr && (reinterpret_cast<uintptr_t>(p) % c.align) == 0u, "XMemAlloc alignment");
        if (((c.attrs >> 30u) & 1ULL) != 0u) {
            CHECK(static_cast<const uint8_t*>(p)[0] == 0u &&
                  static_cast<const uint8_t*>(p)[c.size - 1u] == 0u, "zero-init check");
        }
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

    constexpr uintptr_t kVaCeiling40Bit = 1ULL << 40u;
    void* v64 = api.XMemVirtualAlloc(
        nullptr, 256u * 1024u,
        MEM_RESERVE | MEM_COMMIT | kXboxMemGraphics | kXboxMem64kPages | kXboxMemTitleOverride,
        0x7003ull, PAGE_READWRITE | kXboxPageGpuCoherent | kXboxPageGpuReadOnly);
    CHECK(v64 != nullptr && (reinterpret_cast<uintptr_t>(v64) % kPage64KiB) == 0u &&
          reinterpret_cast<uintptr_t>(v64) + 256u * 1024u <= kVaCeiling40Bit,
          "XMemVirtualAlloc 64KiB align & 40-bit VA ceiling");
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
    auto* alias = static_cast<uint8_t*>(api.XMemVirtualAlloc(nullptr, count * kPage64KiB,
        MEM_RESERVE | kXboxMem64kPages, 0x21ull, PAGE_READWRITE));
    CHECK(alias && api.XMemMapPhysicalPages(alias, count, pfns) == alias, "graphics CPU alias");
    for (size_t i = 0; i < count; ++i) {
        CHECK(alias[i * kPage64KiB] == static_cast<uint8_t>(i + 1), "distinct shared PFN backing");
    }
    auto* nativeView = static_cast<uint8_t*>(openStatic(reinterpret_cast<UINT64>(base),
        count * kPage64KiB));
    CHECK(nativeView && nativeView != base, "independent contiguous view");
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
    using UpdateGpuMapFn = BOOL(WINAPI*)(UINT32, const void*, UINT64, UINT32, UINT64*, UINT64*);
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
    CHECK(ResolveSymbol(xmem, "XMemCompatQueryPhysicalPageSpan", qSpan) &&
          ResolveSymbol(xmem, "XMemCompatWritePhysicalPages", wPages) &&
          ResolveSymbol(xmem, "XMemCompatReadPhysicalPages", rPages) &&
          ResolveSymbol(xmem, "XMemCompatTranslateAliasAddress", xlatAlias) &&
          ResolveSymbol(xmem, "XMemCompatUpdateGpuPageMappings", updateGpuMap) &&
          ResolveSymbol(xmem, "XMemCompatQueryUmaRange", queryUma) &&
          ResolveSymbol(xmem, "XMemCompatGetMappingGeneration", getGen) &&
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
    const UINT64 resolved = xlatAlias(reinterpret_cast<uintptr_t>(poolB) + kOff);
    CHECK(resolved == reinterpret_cast<uintptr_t>(poolA) + kOff &&
          std::memcmp(reinterpret_cast<const void*>(static_cast<uintptr_t>(resolved)), src.data(), kLen) == 0,
          "Pool B -> Pool A alias translation mismatch");

    UINT64 umaCpuVa = 0u;
    CHECK(queryUma(reinterpret_cast<uintptr_t>(poolA), kPage64KiB, &umaCpuVa) != 0u &&
          umaCpuVa == reinterpret_cast<uintptr_t>(poolA),
          "XMemCompatQueryUmaRange mapped check failed");

    UINT64 aliasIdentity = 0;
    CHECK(queryIdentity(reinterpret_cast<UINT64>(poolB) + kOff, resolved, 4, &aliasIdentity) == 1 &&
          aliasIdentity == pfns[0] + kOff / 4096, "Alias physical identity mismatch");
    const ScarlettVmMappingOp mapOps[] = {{1u, 0u, 4u}};
    const ScarlettVmRange mapRange = {reinterpret_cast<uintptr_t>(poolB), 1u, 0u, mapOps};
    UINT64 mapped = 0u, unmapped = 0u;
    CHECK(updateGpuMap(1u, &mapRange, reinterpret_cast<uintptr_t>(poolA),
                       static_cast<UINT32>(kPages), &mapped, &unmapped) &&
          mapped == 4u && unmapped == 0u &&
          std::memcmp(poolB + kOff, src.data(), kLen) == 0,
          "XMemCompatUpdateGpuPageMappings coalesced MAP failed");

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

    const ScarlettVmMappingOp unmapMid = {2u, 0u, 1u};
    const ScarlettVmRange unmapRange = {reinterpret_cast<uintptr_t>(poolB) + kPage64KiB, 1u, 0u, &unmapMid};
    CHECK(updateGpuMap(1u, &unmapRange, reinterpret_cast<uintptr_t>(poolA),
                       static_cast<UINT32>(kPages), &mapped, &unmapped) &&
          mapped == 0u && unmapped == 1u,
          "XMemCompatUpdateGpuPageMappings mid-view UNMAP failed");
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
    CHECK(api.XMemMapPhysicalPages(page, 1, nullptr) && VirtualFree(page, 0, MEM_RELEASE) &&
          api.XMemFreePhysicalPages(1, ids), "Identity test cleanup failed");
    std::puts("PASS: stale GPU write rejected after same-VA physical remap and PFN free");
    std::puts("PASS: Physical pages (64KiB/2MiB), scatter/pfn==0 unmap, CompatUpdateGpuPageMappings, and UMA bridge verified");
    return true;
}

bool TestWriteWatch(HMODULE xmem, const XMemExports& api) {
    PfnXMemCompatQueryWriteWatch queryWw = nullptr;
    PfnXMemCompatResetWriteWatch resetWw = nullptr;
    PfnXMemCompatHasWriteWatch hasWw = nullptr;
    CHECK(ResolveSymbol(xmem, "XMemCompatQueryWriteWatch", queryWw) &&
          ResolveSymbol(xmem, "XMemCompatResetWriteWatch", resetWw) &&
          ResolveSymbol(xmem, "XMemCompatHasWriteWatch", hasWw),
          "missing XMemCompat*WriteWatch exports");

    void* dirty[16]{};
    ULONG_PTR cnt = 16u;
    CHECK(hasWw(nullptr, kPage4KiB) == FALSE &&
          queryWw(nullptr, kPage4KiB, dirty, &cnt, FALSE) == FALSE && cnt == 0u &&
          resetWw(nullptr, kPage4KiB) == FALSE,
          "WriteWatch null argument safety");

    auto* buf = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, 16u * kPage4KiB, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, 1ull, PAGE_READWRITE));
    CHECK(buf != nullptr && hasWw(buf, 16u * kPage4KiB) == TRUE, "MEM_WRITE_WATCH registration failed");
    CHECK(resetWw(buf, 16u * kPage4KiB) == TRUE, "ResetWriteWatch failed");
    cnt = 16u;
    CHECK(queryWw(buf, 16u * kPage4KiB, dirty, &cnt, FALSE) == TRUE && cnt == 0u,
          "expected 0 dirty pages after reset");

    buf[2u * kPage4KiB + 7u] = 0x11u;
    buf[11u * kPage4KiB + 3u] = 0x22u;
    cnt = 16u;
    CHECK(queryWw(buf, 16u * kPage4KiB, dirty, &cnt, TRUE) == TRUE && cnt == 2u &&
          dirty[0] == buf + 2u * kPage4KiB && dirty[1] == buf + 11u * kPage4KiB,
          "expected exact 2 dirty 4KiB pages");
    cnt = 16u;
    CHECK(queryWw(buf, 16u * kPage4KiB, dirty, &cnt, FALSE) == TRUE && cnt == 0u,
          "resetAfterQuery=TRUE did not clear dirty pages");
    VirtualFree(buf, 0, MEM_RELEASE);

    auto* plain = static_cast<uint8_t*>(VirtualAlloc(nullptr, kPage4KiB, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(plain != nullptr && hasWw(plain, kPage4KiB) == FALSE, "non-watched buffer must report FALSE");
    VirtualFree(plain, 0, MEM_RELEASE);

    // Auto-WriteWatch coverage for write-combined, 64 KiB mappable private commit,
    // MEM_REPLACE_PLACEHOLDER private pages, and physical 64 KiB XMemAlloc.
    auto* wcBuf = static_cast<uint8_t*>(api.XMemVirtualAlloc(
        nullptr, 4u * kPage4KiB, MEM_RESERVE | MEM_COMMIT, 1ull, PAGE_READWRITE | PAGE_WRITECOMBINE));
    CHECK(wcBuf != nullptr && hasWw(wcBuf, 4u * kPage4KiB) == TRUE && resetWw(wcBuf, 4u * kPage4KiB) == TRUE,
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
    CHECK(mappable64k != nullptr && hasWw(mappable64k, kPage64KiB) == TRUE && resetWw(mappable64k, kPage64KiB) == TRUE,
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
    CHECK(replaced == phBase && hasWw(replaced, kPage64KiB) == TRUE && resetWw(replaced, kPage64KiB) == TRUE,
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

    const ULONGLONG phys64kAttrs = MakeXAllocAttributes(6, 1, 1, 0, 1, true, 1);
    auto* physAlloc = static_cast<uint8_t*>(api.XMemAlloc(kPage64KiB, phys64kAttrs));
    CHECK(physAlloc != nullptr && hasWw(physAlloc, kPage64KiB) == TRUE && resetWw(physAlloc, kPage64KiB) == TRUE,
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

    std::puts("PASS: XMemCompat*WriteWatch (dirty 4KiB detection, reset, non-watched FALSE fallback) verified");
    return true;
}

} // namespace

int main() {
    if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        std::fprintf(stderr, "FAIL: SetDefaultDllDirectories err=%lu\n", GetLastError());
        return 1;
    }

    const std::wstring dllPath = GetSiblingDllPath();
    if (!TestCpuIsaCompatSmoke(dllPath)) return 1;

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
        TestWriteWatch(xmem, api);
    FreeLibrary(xmem);
    if (ok) {
        std::puts("ALL XMEM TESTS PASSED");
        return 0;
    }
    return 1;
}
