#include "xgr_internal.h"
#include <XSystem.h>
#include "../common/iat_patch.h"
#include "../common/runtime_context.h"
#include "../common/srw_lock.h"
#include "../common/system_profile_hooks.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <type_traits>

namespace xgr {

using XVersionLayout = XVersion;
using XSystemAnalyticsInfoLayout = XSystemAnalyticsInfo;
using XSystemRuntimeInfoLayout = XSystemRuntimeInfo;
static_assert(sizeof(XVersionLayout) == 8);
static_assert(sizeof(XSystemAnalyticsInfoLayout) == 144);
static_assert(sizeof(XSystemRuntimeInfoLayout) == 16);

namespace {

constexpr std::uint64_t PackVersion(const XVersionLayout& v) noexcept
{
    return (static_cast<std::uint64_t>(v.major) << 48) |
           (static_cast<std::uint64_t>(v.minor) << 32) |
           (static_cast<std::uint64_t>(v.build) << 16) |
           static_cast<std::uint64_t>(v.revision);
}

// Title startup checks hostingOsVersion >= 10.0.26100.9628.
constexpr XVersionLayout kMinScarlettOsVersion{10u, 0u, 26100u, 9999u};

bool AsciiStartsWithIgnoreCase(const char* str, const char* prefix) noexcept
{
    if (!str || !prefix) {
        return false;
    }
    while (*prefix != '\0') {
        if (*str == '\0') {
            return false;
        }
        if (pc_compat::detail::AsciiLower(*str++) != pc_compat::detail::AsciiLower(*prefix++)) {
            return false;
        }
    }
    return true;
}

void CopyFixedAscii(char (&dst)[64], const char* src) noexcept
{
    std::memset(dst, 0, sizeof(dst));
    if (!src) {
        return;
    }
    std::size_t n = std::strlen(src);
    if (n >= sizeof(dst)) {
        n = sizeof(dst) - 1;
    }
    std::memcpy(dst, src, n);
}

void ResolveBaseOsVersions(XVersionLayout& outOs, XVersionLayout& outHost) noexcept
{
    struct CachedVersions
    {
        XVersionLayout os;
        XVersionLayout host;
    };
    static const CachedVersions s_versions = []() noexcept -> CachedVersions {
        CachedVersions res{kMinScarlettOsVersion, kMinScarlettOsVersion};
        if (EnsureReal()) {
            const auto realQuery = GetRealQueryApi();
            if (realQuery) {
                void* obj = nullptr;
                const HRESULT hr = realQuery(kIidAnalyticsInfo, kIidAnalyticsInfo, &obj);
                if (SUCCEEDED(hr) && obj) {
                    using GetInfoFn =
                        XSystemAnalyticsInfoLayout*(WINAPI*)(void*, XSystemAnalyticsInfoLayout*);
                    using ReleaseFn = ULONG(WINAPI*)(void*);
                    auto** vt = *reinterpret_cast<void***>(obj);
                    const auto getInfo = reinterpret_cast<GetInfoFn>(vt[0x18 / sizeof(void*)]);
                    const auto release = reinterpret_cast<ReleaseFn>(vt[0x10 / sizeof(void*)]);
                    XSystemAnalyticsInfoLayout realInfo{};
                    (void)getInfo(obj, &realInfo);
                    if (PackVersion(realInfo.osVersion) >= PackVersion(kMinScarlettOsVersion)) {
                        res.os = realInfo.osVersion;
                    }
                    if (PackVersion(realInfo.hostingOsVersion) >=
                        PackVersion(kMinScarlettOsVersion)) {
                        res.host = realInfo.hostingOsVersion;
                    }
                    release(obj);
                }
            }
        }
        return res;
    }();
    outOs = s_versions.os;
    outHost = s_versions.host;
}

XSystemAnalyticsInfoLayout BuildProfileAnalyticsInfo()
{
    XSystemAnalyticsInfoLayout info{};
    ResolveBaseOsVersions(info.osVersion, info.hostingOsVersion);
    const pc_compat::ConsoleHardwareSpecs specs = pc_compat::GetActiveConsoleHardwareSpecs();
    CopyFixedAscii(info.family, specs.analyticsFamily);
    CopyFixedAscii(info.form, specs.analyticsForm);
    return info;
}

// x64 MSVC struct-by-value COM slot: writes into *outInfo and returns outInfo in RAX.
XSystemAnalyticsInfoLayout* WINAPI AnalyticsInfoGet(StubObject*,
                                                    XSystemAnalyticsInfoLayout* outInfo)
{
    if (!outInfo) {
        return nullptr;
    }
    *outInfo = BuildProfileAnalyticsInfo();
    if (TracingEnabled()) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 8) {
            Trace("AnalyticsInfo::Get -> family=%s form=%s os=%u.%u.%u.%u", outInfo->family,
                  outInfo->form, outInfo->hostingOsVersion.major, outInfo->hostingOsVersion.minor,
                  outInfo->hostingOsVersion.build, outInfo->hostingOsVersion.revision);
        }
    }
    return outInfo;
}


// ---------------------------------------------------------------------------
// Widen thread affinity requests made for Scarlett console core masks.
// ---------------------------------------------------------------------------

using SetThreadGroupAffinityFn = BOOL(WINAPI*)(HANDLE, const GROUP_AFFINITY*, PGROUP_AFFINITY);
using SetThreadAffinityMaskFn = DWORD_PTR(WINAPI*)(HANDLE, DWORD_PTR);
using SetThreadIdealProcessorExFn = BOOL(WINAPI*)(HANDLE, PPROCESSOR_NUMBER, PPROCESSOR_NUMBER);
using SetThreadIdealProcessorFn = DWORD(WINAPI*)(HANDLE, DWORD);

static_assert(std::is_same_v<decltype(&::SetThreadGroupAffinity), SetThreadGroupAffinityFn>);
static_assert(std::is_same_v<decltype(&::SetThreadAffinityMask), SetThreadAffinityMaskFn>);
static_assert(std::is_same_v<decltype(&::SetThreadIdealProcessorEx), SetThreadIdealProcessorExFn>);
static_assert(std::is_same_v<decltype(&::SetThreadIdealProcessor), SetThreadIdealProcessorFn>);

constexpr wchar_t kBinkModuleName[] = L"Bink2Scarlett.dll";
SRWLOCK g_affinityPatchLock = SRWLOCK_INIT;

SetThreadGroupAffinityFn g_origSetThreadGroupAffinity = nullptr;
SetThreadAffinityMaskFn g_origSetThreadAffinityMask = nullptr;
SetThreadIdealProcessorExFn g_origSetThreadIdealProcessorEx = nullptr;
SetThreadIdealProcessorFn g_origSetThreadIdealProcessor = nullptr;

struct AffinityTelemetryState
{
    volatile LONG64 groupCalls = 0;
    volatile LONG64 groupWidened = 0;
    volatile LONG64 maskCalls = 0;
    volatile LONG64 maskWidened = 0;
    volatile LONG64 idealExCalls = 0;
    volatile LONG64 idealCalls = 0;
    volatile LONG idealRrCounter = 0;
    SRWLOCK uniqueLock = SRWLOCK_INIT;
    std::uint64_t seenKeys[16]{};
    std::size_t seenCount = 0;
};

AffinityTelemetryState g_affinityTelemetry{};

bool RecordUniqueAffinityKey(std::uint8_t apiKind, std::uint64_t reqMask) noexcept
{
    const std::uint64_t key =
        (static_cast<std::uint64_t>(apiKind) << 60) | (reqMask & 0x0FFFFFFFFFFFFFFFULL);
    AcquireSRWLockExclusive(&g_affinityTelemetry.uniqueLock);
    bool isNew = false;
    if (g_affinityTelemetry.seenCount < std::size(g_affinityTelemetry.seenKeys)) {
        bool found = false;
        for (std::size_t i = 0; i < g_affinityTelemetry.seenCount; ++i) {
            if (g_affinityTelemetry.seenKeys[i] == key) {
                found = true;
                break;
            }
        }
        if (!found) {
            g_affinityTelemetry.seenKeys[g_affinityTelemetry.seenCount++] = key;
            isNew = true;
        }
    }
    ReleaseSRWLockExclusive(&g_affinityTelemetry.uniqueLock);
    return isNew;
}

bool ResolveWideGroupAffinity(WORD requestedGroup, WORD& outGroup, KAFFINITY& outMask) noexcept
{
    DWORD_PTR procMask = 0;
    DWORD_PTR sysMask = 0;
    const BOOL gotProc = GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask);
    const WORD activeGroups = GetActiveProcessorGroupCount();

    if (requestedGroup == 0 || (activeGroups > 0 && requestedGroup >= activeGroups)) {
        if (gotProc && procMask != 0) {
            outGroup = 0;
            outMask = static_cast<KAFFINITY>(procMask);
            return true;
        }
        const DWORD cnt = GetActiveProcessorCount(0);
        if (cnt > 0) {
            outGroup = 0;
            outMask = (cnt >= 64u) ? ~static_cast<KAFFINITY>(0)
                                   : ((static_cast<KAFFINITY>(1) << cnt) - 1u);
            return true;
        }
        return false;
    }

    const DWORD cnt = GetActiveProcessorCount(requestedGroup);
    if (cnt > 0) {
        outGroup = requestedGroup;
        outMask = (cnt >= 64u) ? ~static_cast<KAFFINITY>(0)
                               : ((static_cast<KAFFINITY>(1) << cnt) - 1u);
        return true;
    }
    if (gotProc && procMask != 0) {
        outGroup = 0;
        outMask = static_cast<KAFFINITY>(procMask);
        return true;
    }
    return false;
}

bool ShouldWidenAffinityMask(KAFFINITY requestedMask, KAFFINITY wideMask) noexcept
{
    if (requestedMask == 0 || wideMask == 0) {
        return false;
    }
    // Clamp/widen if any requested bit falls outside the host process affinity mask.
    if ((requestedMask & ~wideMask) != 0) {
        return true;
    }
    if (requestedMask == wideMask) {
        return false;
    }
    const std::uint32_t reqBits = static_cast<std::uint32_t>(
        std::popcount(static_cast<std::uint64_t>(requestedMask)));
    const std::uint32_t wideBits = static_cast<std::uint32_t>(
        std::popcount(static_cast<std::uint64_t>(wideMask)));
    // Expand narrow console masks (<= 8 logical CPUs such as 0x1f00 or single-core pins)
    // and Scarlett 14-thread masks (within 0x3FFF) when the host exposes more logical CPUs.
    if (reqBits <= 8u) {
        return true;
    }
    if (wideBits > reqBits && (requestedMask & ~static_cast<KAFFINITY>(0x3FFFULL)) == 0) {
        return true;
    }
    return false;
}

BYTE PickRoundRobinCpu(KAFFINITY mask, std::uint32_t ticket) noexcept
{
    const std::uint64_t bits = static_cast<std::uint64_t>(mask);
    if (bits == 0) {
        return 0;
    }
    const std::uint32_t count = static_cast<std::uint32_t>(std::popcount(bits));
    std::uint32_t target = ticket % count;
    for (std::uint32_t cpu = 0; cpu < 64u; ++cpu) {
        if ((bits & (1ULL << cpu)) != 0) {
            if (target == 0) {
                return static_cast<BYTE>(cpu);
            }
            --target;
        }
    }
    return 0;
}

BOOL WINAPI HookedSetThreadGroupAffinity(HANDLE hThread, const GROUP_AFFINITY* GroupAffinity,
                                         PGROUP_AFFINITY PreviousGroupAffinity)
{
    if (!g_origSetThreadGroupAffinity) {
        return FALSE;
    }
    const LONG64 calls = InterlockedIncrement64(&g_affinityTelemetry.groupCalls);
    if (!GroupAffinity || GroupAffinity->Mask == 0) {
        return g_origSetThreadGroupAffinity(hThread, GroupAffinity, PreviousGroupAffinity);
    }

    WORD wideGroup = 0;
    KAFFINITY wideMask = 0;
    if (ResolveWideGroupAffinity(GroupAffinity->Group, wideGroup, wideMask) &&
        (GroupAffinity->Group != wideGroup ||
         ShouldWidenAffinityMask(GroupAffinity->Mask, wideMask))) {
        GROUP_AFFINITY widened{};
        widened.Mask = wideMask;
        widened.Group = wideGroup;
        const BOOL ok = g_origSetThreadGroupAffinity(hThread, &widened, PreviousGroupAffinity);
        const LONG64 widenedCount = InterlockedIncrement64(&g_affinityTelemetry.groupWidened);
        if (RecordUniqueAffinityKey(1u, static_cast<std::uint64_t>(GroupAffinity->Mask)) &&
            TracingEnabled()) {
            Trace("AffinityHook SetThreadGroupAffinity tid=%lu req=0x%llX(g%u) -> applied=0x%llX(g%u) ok=%d widened=%lld/%lld",
                  static_cast<unsigned long>(GetThreadId(hThread)),
                  static_cast<unsigned long long>(GroupAffinity->Mask),
                  static_cast<unsigned>(GroupAffinity->Group),
                  static_cast<unsigned long long>(widened.Mask),
                  static_cast<unsigned>(widened.Group),
                  ok ? 1 : 0,
                  static_cast<long long>(widenedCount),
                  static_cast<long long>(calls));
        }
        return ok;
    }

    return g_origSetThreadGroupAffinity(hThread, GroupAffinity, PreviousGroupAffinity);
}

DWORD_PTR WINAPI HookedSetThreadAffinityMask(HANDLE hThread, DWORD_PTR dwThreadAffinityMask)
{
    if (!g_origSetThreadAffinityMask) {
        return 0;
    }
    const LONG64 calls = InterlockedIncrement64(&g_affinityTelemetry.maskCalls);
    if (dwThreadAffinityMask == 0) {
        return g_origSetThreadAffinityMask(hThread, dwThreadAffinityMask);
    }

    WORD wideGroup = 0;
    KAFFINITY wideMask = 0;
    if (ResolveWideGroupAffinity(0, wideGroup, wideMask) &&
        ShouldWidenAffinityMask(static_cast<KAFFINITY>(dwThreadAffinityMask), wideMask)) {
        const DWORD_PTR applied = static_cast<DWORD_PTR>(wideMask);
        const DWORD_PTR prev = g_origSetThreadAffinityMask(hThread, applied);
        const LONG64 widenedCount = InterlockedIncrement64(&g_affinityTelemetry.maskWidened);
        if (RecordUniqueAffinityKey(2u, static_cast<std::uint64_t>(dwThreadAffinityMask)) &&
            TracingEnabled()) {
            Trace("AffinityHook SetThreadAffinityMask tid=%lu req=0x%llX -> applied=0x%llX prev=0x%llX widened=%lld/%lld",
                  static_cast<unsigned long>(GetThreadId(hThread)),
                  static_cast<unsigned long long>(dwThreadAffinityMask),
                  static_cast<unsigned long long>(applied),
                  static_cast<unsigned long long>(prev),
                  static_cast<long long>(widenedCount),
                  static_cast<long long>(calls));
        }
        return prev;
    }

    return g_origSetThreadAffinityMask(hThread, dwThreadAffinityMask);
}

BOOL WINAPI HookedSetThreadIdealProcessorEx(HANDLE hThread, PPROCESSOR_NUMBER lpIdealProcessor,
                                            PPROCESSOR_NUMBER lpPreviousIdealProcessor)
{
    if (!g_origSetThreadIdealProcessorEx) {
        return FALSE;
    }
    const LONG64 calls = InterlockedIncrement64(&g_affinityTelemetry.idealExCalls);
    if (!lpIdealProcessor) {
        return g_origSetThreadIdealProcessorEx(hThread, lpIdealProcessor, lpPreviousIdealProcessor);
    }

    WORD wideGroup = 0;
    KAFFINITY wideMask = 0;
    if (!ResolveWideGroupAffinity(lpIdealProcessor->Group, wideGroup, wideMask) || wideMask == 0) {
        return g_origSetThreadIdealProcessorEx(hThread, lpIdealProcessor, lpPreviousIdealProcessor);
    }

    const std::uint32_t ticket =
        static_cast<std::uint32_t>(InterlockedIncrement(&g_affinityTelemetry.idealRrCounter) - 1);
    PROCESSOR_NUMBER spread{};
    spread.Group = wideGroup;
    spread.Number = PickRoundRobinCpu(wideMask, ticket);
    spread.Reserved = 0;

    BOOL ok = g_origSetThreadIdealProcessorEx(hThread, &spread, lpPreviousIdealProcessor);
    if (!ok) {
        ok = g_origSetThreadIdealProcessorEx(hThread, lpIdealProcessor, lpPreviousIdealProcessor);
        if (!ok && hThread != nullptr) {
            if (lpPreviousIdealProcessor) {
                if (!GetThreadIdealProcessorEx(hThread, lpPreviousIdealProcessor)) {
                    *lpPreviousIdealProcessor = spread;
                }
            }
            ok = TRUE;
        }
    }

    if (TracingEnabled() && (calls <= 4 || calls == 16 || calls == 64)) {
        Trace("AffinityHook SetThreadIdealProcessorEx tid=%lu req=(g%u,cpu%u) -> applied=(g%u,cpu%u) calls=%lld",
              static_cast<unsigned long>(GetThreadId(hThread)),
              static_cast<unsigned>(lpIdealProcessor->Group),
              static_cast<unsigned>(lpIdealProcessor->Number),
              static_cast<unsigned>(spread.Group),
              static_cast<unsigned>(spread.Number),
              static_cast<long long>(calls));
    }
    return ok;
}

DWORD WINAPI HookedSetThreadIdealProcessor(HANDLE hThread, DWORD dwIdealProcessor)
{
    if (!g_origSetThreadIdealProcessor) {
        return static_cast<DWORD>(-1);
    }
    const LONG64 calls = InterlockedIncrement64(&g_affinityTelemetry.idealCalls);
    if (dwIdealProcessor == MAXIMUM_PROCESSORS) {
        return g_origSetThreadIdealProcessor(hThread, dwIdealProcessor);
    }

    WORD wideGroup = 0;
    KAFFINITY wideMask = 0;
    if (!ResolveWideGroupAffinity(0, wideGroup, wideMask) || wideMask == 0) {
        return g_origSetThreadIdealProcessor(hThread, dwIdealProcessor);
    }

    const std::uint32_t ticket =
        static_cast<std::uint32_t>(InterlockedIncrement(&g_affinityTelemetry.idealRrCounter) - 1);
    const DWORD chosenCpu = static_cast<DWORD>(PickRoundRobinCpu(wideMask, ticket));
    DWORD prev = g_origSetThreadIdealProcessor(hThread, chosenCpu);
    if (prev == static_cast<DWORD>(-1)) {
        prev = g_origSetThreadIdealProcessor(hThread, dwIdealProcessor);
        if (prev == static_cast<DWORD>(-1) && hThread != nullptr) {
            prev = chosenCpu;
        }
    }

    if (TracingEnabled() && (calls <= 4 || calls == 16 || calls == 64)) {
        Trace("AffinityHook SetThreadIdealProcessor tid=%lu req=cpu%lu -> applied=cpu%lu calls=%lld",
              static_cast<unsigned long>(GetThreadId(hThread)),
              static_cast<unsigned long>(dwIdealProcessor),
              static_cast<unsigned long>(chosenCpu),
              static_cast<long long>(calls));
    }
    return prev;
}

bool IsThreadAffinityImportDll(const char* dllName) noexcept
{
    return pc_compat::detail::EqualsIgnoreCaseAscii(dllName, "KERNEL32.dll") ||
           pc_compat::detail::EqualsIgnoreCaseAscii(dllName, "KernelBase.dll") ||
           AsciiStartsWithIgnoreCase(dllName, "api-ms-win-core-processtopology-") ||
           AsciiStartsWithIgnoreCase(dllName, "api-ms-win-core-processthreads-");
}

struct AffinityInstallCounts
{
    std::size_t setGroup = 0;
    std::size_t setMask = 0;
    std::size_t setIdealEx = 0;
    std::size_t setIdeal = 0;
    bool hasStaticBinkImport = false;
};

void PatchAffinityImports(HMODULE mod,
                          AffinityInstallCounts& affinityCounts) noexcept
{
    // Separate LoadLibrary calls can return the same live module concurrently.
    // Keep the slot records local so an unloaded Bink leaves no retained IAT addresses.
    const pc_compat::SrwExclusiveGuard guard(g_affinityPatchLock);
    pc_compat::iat_patch::PatchTable<64> slots;
    const auto patchBound = [&](void** slot, auto replacement, auto* original) noexcept {
        // An image previously opened with DONT_RESOLVE_DLL_REFERENCES can be
        // visible by name while its IAT still contains RVAs, not callable addresses.
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(*slot, &region, sizeof(region)) || region.State != MEM_COMMIT ||
            (region.Protect & PAGE_GUARD) != 0) {
            return false;
        }
        const DWORD protection = region.Protect & 0xffu;
        if (protection != PAGE_EXECUTE && protection != PAGE_EXECUTE_READ &&
            protection != PAGE_EXECUTE_READWRITE && protection != PAGE_EXECUTE_WRITECOPY) {
            return false;
        }
        return slots.PatchSlot(slot, reinterpret_cast<void*>(replacement),
                               reinterpret_cast<void**>(original));
    };
    pc_compat::iat_patch::WalkModuleImports(
        mod,
        [&](const char* dllName) noexcept {
            affinityCounts.hasStaticBinkImport |=
                pc_compat::detail::EqualsIgnoreCaseAscii(dllName, "Bink2Scarlett.dll");
            return IsThreadAffinityImportDll(dllName);
        },
        [&](const char*, const char* fnName, void** slot) noexcept -> HRESULT {
            if (std::strcmp(fnName, "SetThreadGroupAffinity") == 0) {
                if (patchBound(slot, &HookedSetThreadGroupAffinity, &g_origSetThreadGroupAffinity)) {
                    ++affinityCounts.setGroup;
                }
            } else if (std::strcmp(fnName, "SetThreadAffinityMask") == 0) {
                if (patchBound(slot, &HookedSetThreadAffinityMask, &g_origSetThreadAffinityMask)) {
                    ++affinityCounts.setMask;
                }
            } else if (std::strcmp(fnName, "SetThreadIdealProcessorEx") == 0) {
                if (patchBound(slot, &HookedSetThreadIdealProcessorEx, &g_origSetThreadIdealProcessorEx)) {
                    ++affinityCounts.setIdealEx;
                }
            } else if (std::strcmp(fnName, "SetThreadIdealProcessor") == 0) {
                if (patchBound(slot, &HookedSetThreadIdealProcessor, &g_origSetThreadIdealProcessor)) {
                    ++affinityCounts.setIdeal;
                }
            }
            return S_OK;
        });
}

bool PatchMappedBink(HMODULE title, AffinityInstallCounts& counts) noexcept
{
    // Acquire a reference before walking a module found by name.
    HMODULE bink = nullptr;
    if (!GetModuleHandleExW(0, kBinkModuleName, &bink)) {
        return false;
    }
    if (bink != title) {
        PatchAffinityImports(bink, counts);
    }
    (void)FreeLibrary(bink);
    return true;
}

bool IsBinkImage(HMODULE module) noexcept
{
    // Resolve the returned handle's file name. Comparing only with a process
    // name lookup would miss a second copy loaded by explicit path.
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return GetModuleHandleW(kBinkModuleName) == module;
    }
    const wchar_t* slash = std::wcsrchr(path, L'\\');
    const wchar_t* fileName = slash ? slash + 1 : path;
    return CompareStringOrdinal(fileName, -1, kBinkModuleName, -1, TRUE) == CSTR_EQUAL;
}

HMODULE FinishTitleLoad(HMODULE module, DWORD flags = 0) noexcept
{
    constexpr DWORD kNonExecutableFlags = DONT_RESOLVE_DLL_REFERENCES |
        LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE;
    if (!module || (flags & kNonExecutableFlags) != 0) {
        return module;
    }
    const DWORD lastError = GetLastError();
    if (IsBinkImage(module)) {
        // This handle already owns a reference. Normal LoadLibrary has bound
        // the imports by now, and the title has yet to receive the module.
        AffinityInstallCounts counts{};
        PatchAffinityImports(module, counts);
    }
    SetLastError(lastError);
    return module;
}

HMODULE WINAPI HookedLoadLibraryA(LPCSTR name)
{
    return FinishTitleLoad(::LoadLibraryA(name));
}

HMODULE WINAPI HookedLoadLibraryW(LPCWSTR name)
{
    return FinishTitleLoad(::LoadLibraryW(name));
}

HMODULE WINAPI HookedLoadLibraryExA(LPCSTR name, HANDLE file, DWORD flags)
{
    return FinishTitleLoad(::LoadLibraryExA(name, file, flags), flags);
}

HMODULE WINAPI HookedLoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags)
{
    return FinishTitleLoad(::LoadLibraryExW(name, file, flags), flags);
}

template<class Char>
HMODULE (WINAPI* g_kernelBaseLoadLibrary)(const Char*) = nullptr;

template<class Char>
HMODULE (WINAPI* g_kernelBaseLoadLibraryEx)(const Char*, HANDLE, DWORD) = nullptr;

template<class Char>
HMODULE WINAPI HookedKernelBaseLoadLibrary(const Char* name)
{
    return FinishTitleLoad(g_kernelBaseLoadLibrary<Char>(name));
}

template<class Char>
HMODULE WINAPI HookedKernelBaseLoadLibraryEx(const Char* name, HANDLE file, DWORD flags)
{
    return FinishTitleLoad(g_kernelBaseLoadLibraryEx<Char>(name, file, flags), flags);
}

void PatchTitleBinkLoaderImports(HMODULE title) noexcept
{
    pc_compat::iat_patch::PatchTable<64> slots;
    const HMODULE kernelBase = GetModuleHandleW(L"KernelBase.dll");
    const auto patchNative = [&](void** slot, const char* name, auto kernel32, auto kernel32Hook,
                                 auto* baseOriginal, auto baseHook) noexcept {
        // API-set imports may bind directly to KernelBase rather than the
        // Kernel32 wrapper. Keep both exact call targets and leave any other
        // loader redirection intact.
        if (*slot == reinterpret_cast<void*>(kernel32)) {
            (void)slots.PatchSlot(slot, reinterpret_cast<void*>(kernel32Hook), nullptr);
            return;
        }
        const auto base = kernelBase ? GetProcAddress(kernelBase, name) : nullptr;
        if (base && *slot == reinterpret_cast<void*>(base)) {
            (void)slots.PatchSlot(slot, reinterpret_cast<void*>(baseHook),
                                  reinterpret_cast<void**>(baseOriginal));
        }
    };
    pc_compat::iat_patch::WalkModuleImports(
        title,
        [](const char* dllName) noexcept {
            return pc_compat::detail::EqualsIgnoreCaseAscii(dllName, "KERNEL32.dll") ||
                   pc_compat::detail::EqualsIgnoreCaseAscii(dllName, "KernelBase.dll") ||
                   AsciiStartsWithIgnoreCase(dllName, "api-ms-win-core-libraryloader-");
        },
        [&](const char*, const char* fnName, void** slot) noexcept -> HRESULT {
            if (std::strcmp(fnName, "LoadLibraryA") == 0) {
                patchNative(slot, fnName, &::LoadLibraryA, &HookedLoadLibraryA,
                            &g_kernelBaseLoadLibrary<char>, &HookedKernelBaseLoadLibrary<char>);
            } else if (std::strcmp(fnName, "LoadLibraryW") == 0) {
                patchNative(slot, fnName, &::LoadLibraryW, &HookedLoadLibraryW,
                            &g_kernelBaseLoadLibrary<wchar_t>, &HookedKernelBaseLoadLibrary<wchar_t>);
            } else if (std::strcmp(fnName, "LoadLibraryExA") == 0) {
                patchNative(slot, fnName, &::LoadLibraryExA, &HookedLoadLibraryExA,
                            &g_kernelBaseLoadLibraryEx<char>, &HookedKernelBaseLoadLibraryEx<char>);
            } else if (std::strcmp(fnName, "LoadLibraryExW") == 0) {
                patchNative(slot, fnName, &::LoadLibraryExW, &HookedLoadLibraryExW,
                            &g_kernelBaseLoadLibraryEx<wchar_t>, &HookedKernelBaseLoadLibraryEx<wchar_t>);
            }
            return S_OK;
        });
}

} // namespace

void** AnalyticsInfoVtable() noexcept
{
    static void** table = []() noexcept -> void** {
        void** slots = AllocateTracedVtable();
        if (!slots) {
            return nullptr;
        }
        slots[0x18 / sizeof(void*)] = reinterpret_cast<void*>(&AnalyticsInfoGet);
        FinalizeReadOnlyVtable(slots);
        return slots;
    }();
    return table;
}

void InstallNativeSystemProfileOnAttach() noexcept
{
    if (!pc_compat::runtime_context::HostQuery()) {
        pc_compat::system_profile::Install();
    }
}

void InitializeTitleHooks() noexcept
{
    const HMODULE mainMod = pc_compat::runtime_context::TitleModule();
    if (!mainMod) return; // Hosted module not yet mapped; retry after load.

    // Hosted entry and first-API paths share this completion barrier. The loader
    // attach path only installs the profile and never waits for this initializer.
    static const bool initialized = [mainMod]() noexcept {
        pc_compat::system_profile::Install();
        if (Enabled(L"PC_COMPAT_XGR_NO_AFFINITY_HOOKS") ||
            !pc_compat::PinModuleContainingAddress(&g_affinityPatchLock)) {
            return true;
        }
        AffinityInstallCounts affinityCounts{};
        PatchAffinityImports(mainMod, affinityCounts);

        const bool binkIsStatic = affinityCounts.hasStaticBinkImport;
        const bool binkWasLoaded = PatchMappedBink(mainMod, affinityCounts);
        if (!binkIsStatic || !binkWasLoaded) {
            // A normal import keeps Bink mapped with the title. Other titles can
            // load or reload it after this initializer. Patch on the loader's
            // return, when the import table is ready for the caller.
            PatchTitleBinkLoaderImports(mainMod);
            if (!binkWasLoaded) {
                (void)PatchMappedBink(mainMod, affinityCounts);
            }
        }

        const std::size_t totalAffinitySlots = affinityCounts.setGroup + affinityCounts.setMask +
                                               affinityCounts.setIdealEx + affinityCounts.setIdeal;
        if (totalAffinitySlots != 0) {
            WORD wideGroup = 0;
            KAFFINITY wideMask = 0;
            const bool haveWide = ResolveWideGroupAffinity(0, wideGroup, wideMask);
            // Release any console-width mask the title put on the calling thread.
            GROUP_AFFINITY curAff{};
            if (haveWide && GetThreadGroupAffinity(GetCurrentThread(), &curAff) != 0 &&
                (curAff.Group != wideGroup || ShouldWidenAffinityMask(curAff.Mask, wideMask))) {
                GROUP_AFFINITY widened{};
                widened.Mask = wideMask;
                widened.Group = wideGroup;
                (void)::SetThreadGroupAffinity(GetCurrentThread(), &widened, nullptr);
            }
            if (TracingEnabled()) {
                Trace("AffinityHooks installed slots=%zu (SetGroup=%zu SetMask=%zu SetIdealEx=%zu SetIdeal=%zu) procMask=0x%llX cpus=%u",
                      totalAffinitySlots, affinityCounts.setGroup, affinityCounts.setMask,
                      affinityCounts.setIdealEx, affinityCounts.setIdeal,
                      static_cast<unsigned long long>(wideMask),
                      static_cast<unsigned>(std::popcount(static_cast<std::uint64_t>(wideMask))));
            }
        }
        return true;
    }();
    (void)initialized;
}

void TraceTitleHookSummary() noexcept
{
    if (TracingEnabled()) {
        const LONG64 gc = g_affinityTelemetry.groupCalls;
        const LONG64 gw = g_affinityTelemetry.groupWidened;
        const LONG64 mc = g_affinityTelemetry.maskCalls;
        const LONG64 mw = g_affinityTelemetry.maskWidened;
        const LONG64 iec = g_affinityTelemetry.idealExCalls;
        const LONG64 ic = g_affinityTelemetry.idealCalls;
        if (gc > 0 || mc > 0 || iec > 0 || ic > 0) {
            Trace("AffinityHooks summary group=%lld/%lld mask=%lld/%lld idealEx=%lld ideal=%lld",
                  static_cast<long long>(gw), static_cast<long long>(gc),
                  static_cast<long long>(mw), static_cast<long long>(mc),
                  static_cast<long long>(iec), static_cast<long long>(ic));
        }
    }
}

} // namespace xgr

extern "C" {

XSystemDeviceType WINAPI XSystemGetDeviceType(void) noexcept
{
    const pc_compat::ConsoleHardwareSpecs specs = pc_compat::GetActiveConsoleHardwareSpecs();
    return static_cast<XSystemDeviceType>(specs.deviceType);
}

XSystemAnalyticsInfo WINAPI XSystemGetAnalyticsInfo(void) noexcept
{
    return xgr::BuildProfileAnalyticsInfo();
}

XSystemRuntimeInfo WINAPI XSystemGetRuntimeInfo(void) noexcept
{
    xgr::XSystemRuntimeInfoLayout info{};
    xgr::ResolveBaseOsVersions(info.runtimeVersion, info.availableVersion);
    return info;
}

} // extern "C"
