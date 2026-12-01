#include "xgr_internal.h"
#include "../common/runtime_context.h"
#include "../common/system_profile_hooks.h"

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace xgr {

struct XVersionLayout
{
    std::uint16_t major;
    std::uint16_t minor;
    std::uint16_t build;
    std::uint16_t revision;
};
static_assert(sizeof(XVersionLayout) == 8);

struct XSystemAnalyticsInfoLayout
{
    XVersionLayout osVersion;
    XVersionLayout hostingOsVersion;
    char family[64];
    char form[64];
};
static_assert(sizeof(XSystemAnalyticsInfoLayout) == 144);

struct XSystemRuntimeInfoLayout
{
    XVersionLayout runtimeVersion;
    XVersionLayout availableVersion;
};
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

bool AsciiEqualsIgnoreCase(const char* a, const char* b) noexcept
{
    if (!a || !b) {
        return false;
    }
    while (*a != '\0' && *b != '\0') {
        char ca = *a++;
        char cb = *b++;
        if (ca >= 'A' && ca <= 'Z') {
            ca = static_cast<char>(ca + ('a' - 'A'));
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = static_cast<char>(cb + ('a' - 'A'));
        }
        if (ca != cb) {
            return false;
        }
    }
    return *a == '\0' && *b == '\0';
}

bool AsciiStartsWithIgnoreCase(const char* str, const char* prefix) noexcept
{
    if (!str || !prefix) {
        return false;
    }
    while (*prefix != '\0') {
        if (*str == '\0') {
            return false;
        }
        char ca = *str++;
        char cb = *prefix++;
        if (ca >= 'A' && ca <= 'Z') {
            ca = static_cast<char>(ca + ('a' - 'A'));
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = static_cast<char>(cb + ('a' - 'A'));
        }
        if (ca != cb) {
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
            FARPROC realQuery = GetRealQueryApi();
            if (realQuery) {
                void* obj = nullptr;
                const auto fn = reinterpret_cast<Fn4>(realQuery);
                const std::uint64_t hr =
                    fn(reinterpret_cast<std::uint64_t>(&kIidAnalyticsInfo),
                       reinterpret_cast<std::uint64_t>(&kIidAnalyticsInfo),
                       reinterpret_cast<std::uint64_t>(&obj), 0);
                if (SUCCEEDED(static_cast<HRESULT>(hr)) && obj) {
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
    if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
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

struct IatSlotRecord
{
    void** slot;
    void* original;
};

constexpr std::size_t kMaxHookedSlots = 64;
IatSlotRecord g_hookedSlots[kMaxHookedSlots]{};
std::size_t g_hookedSlotCount = 0;
std::atomic<bool> g_hooksInstalled{false};
bool g_affinityHooksInstalled = false;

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
            !Enabled(L"PC_COMPAT_XGR_QUIET")) {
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
            !Enabled(L"PC_COMPAT_XGR_QUIET")) {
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

    if (!Enabled(L"PC_COMPAT_XGR_QUIET") && (calls <= 4 || calls == 16 || calls == 64)) {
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

    if (!Enabled(L"PC_COMPAT_XGR_QUIET") && (calls <= 4 || calls == 16 || calls == 64)) {
        Trace("AffinityHook SetThreadIdealProcessor tid=%lu req=cpu%lu -> applied=cpu%lu calls=%lld",
              static_cast<unsigned long>(GetThreadId(hThread)),
              static_cast<unsigned long>(dwIdealProcessor),
              static_cast<unsigned long>(chosenCpu),
              static_cast<long long>(calls));
    }
    return prev;
}

bool PatchIatSlot(void** slot, void* replacement, void** outOriginal) noexcept
{
    if (!slot || !replacement || g_hookedSlotCount >= kMaxHookedSlots) {
        return false;
    }
    void* current = *slot;
    if (!current || current == replacement) {
        return false;
    }
    DWORD oldProtect = 0;
    if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtect) == 0) {
        return false;
    }
    if (outOriginal && *outOriginal == nullptr) {
        *outOriginal = current;
    }
    *slot = replacement;
    DWORD ignored = 0;
    (void)VirtualProtect(slot, sizeof(void*), oldProtect, &ignored);
    g_hookedSlots[g_hookedSlotCount++] = IatSlotRecord{slot, current};
    return true;
}

bool IsThreadAffinityImportDll(const char* dllName) noexcept
{
    return AsciiEqualsIgnoreCase(dllName, "KERNEL32.dll") ||
           AsciiEqualsIgnoreCase(dllName, "KernelBase.dll") ||
           AsciiStartsWithIgnoreCase(dllName, "api-ms-win-core-processtopology-") ||
           AsciiStartsWithIgnoreCase(dllName, "api-ms-win-core-processthreads-");
}

struct AffinityInstallCounts
{
    std::size_t setGroup = 0;
    std::size_t setMask = 0;
    std::size_t setIdealEx = 0;
    std::size_t setIdeal = 0;
};

void PatchAffinityImports(HMODULE mod,
                    AffinityInstallCounts& affinityCounts) noexcept
{
    if (!mod) {
        return;
    }
    auto* base = reinterpret_cast<std::uint8_t*>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return;
    }
    const IMAGE_DATA_DIRECTORY& impDir =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (impDir.VirtualAddress == 0 || impDir.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
        return;
    }

    const auto* desc =
        reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + impDir.VirtualAddress);
    for (; desc->Name != 0; ++desc) {
        const char* dllName = reinterpret_cast<const char*>(base + desc->Name);
        if (!IsThreadAffinityImportDll(dllName)) {
            continue;
        }
        if (desc->OriginalFirstThunk == 0 || desc->FirstThunk == 0) {
            continue;
        }
        const auto* ilt =
            reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + desc->OriginalFirstThunk);
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + desc->FirstThunk);
        for (; ilt->u1.AddressOfData != 0; ++ilt, ++iat) {
            if (IMAGE_SNAP_BY_ORDINAL64(ilt->u1.Ordinal)) {
                continue;
            }
            const auto* importByName =
                reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + ilt->u1.AddressOfData);
            const char* fnName = reinterpret_cast<const char*>(importByName->Name);
            void** slot = reinterpret_cast<void**>(&iat->u1.Function);
            if (std::strcmp(fnName, "SetThreadGroupAffinity") == 0) {
                if (PatchIatSlot(slot, reinterpret_cast<void*>(&HookedSetThreadGroupAffinity),
                                 reinterpret_cast<void**>(&g_origSetThreadGroupAffinity))) {
                    ++affinityCounts.setGroup;
                }
            } else if (std::strcmp(fnName, "SetThreadAffinityMask") == 0) {
                if (PatchIatSlot(slot, reinterpret_cast<void*>(&HookedSetThreadAffinityMask),
                                 reinterpret_cast<void**>(&g_origSetThreadAffinityMask))) {
                    ++affinityCounts.setMask;
                }
            } else if (std::strcmp(fnName, "SetThreadIdealProcessorEx") == 0) {
                if (PatchIatSlot(slot,
                                 reinterpret_cast<void*>(&HookedSetThreadIdealProcessorEx),
                                 reinterpret_cast<void**>(&g_origSetThreadIdealProcessorEx))) {
                    ++affinityCounts.setIdealEx;
                }
            } else if (std::strcmp(fnName, "SetThreadIdealProcessor") == 0) {
                if (PatchIatSlot(slot, reinterpret_cast<void*>(&HookedSetThreadIdealProcessor),
                                 reinterpret_cast<void**>(&g_origSetThreadIdealProcessor))) {
                    ++affinityCounts.setIdeal;
                }
            }
        }
    }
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

void InstallSystemProfileHooks() noexcept
{
    if (g_hooksInstalled.load(std::memory_order_acquire)) return;
    const HMODULE mainMod = pc_compat::runtime_context::TitleModule();
    if (!mainMod) return; // Hosted module not yet mapped; retry after load.
    // Claim installation once; the first title API may arrive on several
    // threads when the initial DLL attach had no title image.
    if (g_hooksInstalled.exchange(true, std::memory_order_acq_rel)) return;
    using ProfileInstalledFn = BOOL(WINAPI*)();
    const HMODULE xmem = GetModuleHandleW(L"xmem.dll");
    const auto profileInstalled = xmem ? reinterpret_cast<ProfileInstalledFn>(
        GetProcAddress(xmem, "XMemCompatHasSystemProfileHooks")) : nullptr;
    if (!profileInstalled || !profileInstalled()) {
        pc_compat::system_profile::Install();
    }
    const bool wantAffinityHooks = !Enabled(L"PC_COMPAT_XGR_NO_AFFINITY_HOOKS");
    if (!wantAffinityHooks) {
        return;
    }
    AffinityInstallCounts affinityCounts{};
    PatchAffinityImports(mainMod, affinityCounts);

    const HMODULE binkMod = GetModuleHandleW(L"Bink2Scarlett.dll");
    if (binkMod && binkMod != mainMod) {
        PatchAffinityImports(binkMod, affinityCounts);
    }

    const std::size_t totalAffinitySlots = affinityCounts.setGroup + affinityCounts.setMask +
                                           affinityCounts.setIdealEx + affinityCounts.setIdeal;
    g_affinityHooksInstalled = (totalAffinitySlots > 0);
    if (g_affinityHooksInstalled) {
        WORD wideGroup = 0;
        KAFFINITY wideMask = 0;
        const bool haveWide = ResolveWideGroupAffinity(0, wideGroup, wideMask);
        // If the calling thread was already pinned to a narrow console mask before DLL attach,
        // release it to the full process affinity mask now.
        GROUP_AFFINITY curAff{};
        if (haveWide && GetThreadGroupAffinity(GetCurrentThread(), &curAff) != 0 &&
            (curAff.Group != wideGroup || ShouldWidenAffinityMask(curAff.Mask, wideMask))) {
            GROUP_AFFINITY widened{};
            widened.Mask = wideMask;
            widened.Group = wideGroup;
            (void)::SetThreadGroupAffinity(GetCurrentThread(), &widened, nullptr);
        }
        if (!Enabled(L"PC_COMPAT_XGR_QUIET")) {
            Trace("AffinityHooks installed slots=%zu (SetGroup=%zu SetMask=%zu SetIdealEx=%zu SetIdeal=%zu) procMask=0x%llX cpus=%u",
                  totalAffinitySlots, affinityCounts.setGroup, affinityCounts.setMask,
                  affinityCounts.setIdealEx, affinityCounts.setIdeal,
                  static_cast<unsigned long long>(wideMask),
                  static_cast<unsigned>(std::popcount(static_cast<std::uint64_t>(wideMask))));
        }
    }
}

void RemoveSystemProfileHooks() noexcept
{
    pc_compat::system_profile::Remove();
    if (g_affinityHooksInstalled && !Enabled(L"PC_COMPAT_XGR_QUIET")) {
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
    while (g_hookedSlotCount > 0) {
        const IatSlotRecord& rec = g_hookedSlots[--g_hookedSlotCount];
        if (!rec.slot || !rec.original) {
            continue;
        }
        DWORD oldProtect = 0;
        if (VirtualProtect(rec.slot, sizeof(void*), PAGE_READWRITE, &oldProtect) != 0) {
            *rec.slot = rec.original;
            DWORD ignored = 0;
            (void)VirtualProtect(rec.slot, sizeof(void*), oldProtect, &ignored);
        }
    }
    g_origSetThreadGroupAffinity = nullptr;
    g_origSetThreadAffinityMask = nullptr;
    g_origSetThreadIdealProcessorEx = nullptr;
    g_origSetThreadIdealProcessor = nullptr;
    g_affinityTelemetry.groupCalls = 0;
    g_affinityTelemetry.groupWidened = 0;
    g_affinityTelemetry.maskCalls = 0;
    g_affinityTelemetry.maskWidened = 0;
    g_affinityTelemetry.idealExCalls = 0;
    g_affinityTelemetry.idealCalls = 0;
    g_affinityTelemetry.idealRrCounter = 0;
    g_affinityTelemetry.seenCount = 0;
    std::memset(g_affinityTelemetry.seenKeys, 0, sizeof(g_affinityTelemetry.seenKeys));
    g_hooksInstalled = false;
    g_affinityHooksInstalled = false;
}

} // namespace xgr

extern "C" {

std::uint32_t WINAPI XSystemGetDeviceType(void)
{
    const pc_compat::ConsoleHardwareSpecs specs = pc_compat::GetActiveConsoleHardwareSpecs();
    return static_cast<std::uint32_t>(specs.deviceType);
}

xgr::XSystemAnalyticsInfoLayout WINAPI XSystemGetAnalyticsInfo(void)
{
    return xgr::BuildProfileAnalyticsInfo();
}

xgr::XSystemRuntimeInfoLayout WINAPI XSystemGetRuntimeInfo(void)
{
    xgr::XSystemRuntimeInfoLayout info{};
    xgr::ResolveBaseOsVersions(info.runtimeVersion, info.availableVersion);
    return info;
}

} // extern "C"
