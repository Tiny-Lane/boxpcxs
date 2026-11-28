// Probe shim for the system xgameruntime.dll (Windows Game Runtime).
//
// Titles resolve xgameruntime.dll dynamically (LoadLibraryW + GetProcAddress)
// and then obtain Xbox service
// object through the single QueryApiImpl entry point using packed API ids.
// System32 is searched before PATH, so a copy placed next to the executable
// wins without patching the original image.
//
// The title runs without an MSIX package identity, so the system runtime
// answers E_* with facility 0x924 (0x8924010D) for subsystems that require
// package identity (package, display mode, networking, persistent local
// storage, users, store, game UI, game save). Known service interfaces are
// served by modular local stubs in xgr_*.cpp; everything else is forwarded
// to C:\Windows\System32\xgameruntime.dll.

#include "xgr_internal.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace xgr {

namespace {

constexpr wchar_t kRealPath[] = L"C:\\Windows\\System32\\xgameruntime.dll";

HMODULE g_real = nullptr;
bool g_initDone = false;

FARPROC g_query = nullptr;
FARPROC g_init = nullptr;
FARPROC g_initEx = nullptr;
FARPROC g_initEx2 = nullptr;
FARPROC g_uninit = nullptr;
FARPROC g_errorReport = nullptr;

const char* StubTag(const GUID& iid) noexcept
{
    if (SameGuid(iid, kIidUsers)) {
        return "Users";
    }
    if (SameGuid(iid, kIidUsers2)) {
        return "Users2";
    }
    if (SameGuid(iid, kIidGameUi) || SameGuid(iid, kIidGameUiClass)) {
        return "GameUI";
    }
    if (SameGuid(iid, kIidGameSave) || SameGuid(iid, kIidGameSaveProvider)) {
        return "GameSave";
    }
    if (std::memcmp(&iid, &kIidPackage, sizeof(GUID)) == 0) {
        return "Package";
    }
    if (std::memcmp(&iid, &kIidDisplayMode, sizeof(GUID)) == 0) {
        return "DisplayMode";
    }
    if (std::memcmp(&iid, &kIidNetworking, sizeof(GUID)) == 0) {
        return "Networking";
    }
    if (std::memcmp(&iid, &kIidPersistentLocalStorage, sizeof(GUID)) == 0) {
        return "PersistentLocalStorage";
    }
    if (SameGuid(iid, kIidGameAccessibility)) {
        return "GameAccessibility";
    }
    if (SameGuid(iid, kIidStore) || SameGuid(iid, kIidStore2)) {
        return "Store";
    }
    if (SameGuid(iid, kIidAnalyticsInfo)) {
        return "AnalyticsInfo";
    }
    return nullptr;
}

HRESULT BuildStub(const GUID& iid, const char* tag, void** out) noexcept
{
    if (!out) {
        return E_POINTER;
    }
    auto* object = static_cast<StubObject*>(
        VirtualAlloc(nullptr, sizeof(StubObject), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!object) {
        return E_OUTOFMEMORY;
    }
    if (SameGuid(iid, kIidUsers)) {
        object->vtable = UsersVtable();
    } else if (SameGuid(iid, kIidUsers2)) {
        object->vtable = Users2Vtable();
    } else if (SameGuid(iid, kIidNetworking)) {
        object->vtable = NetworkingVtable();
    } else if (SameGuid(iid, kIidGameSave) || SameGuid(iid, kIidGameSaveProvider)) {
        object->vtable = GameSaveVtable();
    } else if (SameGuid(iid, kIidPersistentLocalStorage)) {
        object->vtable = PlsVtable();
    } else if (SameGuid(iid, kIidGameUi) || SameGuid(iid, kIidGameUiClass)) {
        object->vtable = UiVtable();
    } else if (SameGuid(iid, kIidStore) || SameGuid(iid, kIidStore2)) {
        object->vtable = StoreVtable();
    } else if (SameGuid(iid, kIidAnalyticsInfo)) {
        object->vtable = AnalyticsInfoVtable();
    } else if (SameGuid(iid, kIidDisplayMode)) {
        object->vtable = DisplayModeVtable();
    } else {
        object->vtable = StubVtable();
    }
    if (!object->vtable) {
        return E_OUTOFMEMORY;
    }
    object->iid = iid;
    object->refs = 1;
    object->tag = tag;
    *out = object;
    return S_OK;
}

void FormatIid(const void* iid, char* out, std::size_t bytes) noexcept
{
    out[0] = '\0';
    if (!iid) {
        std::snprintf(out, bytes, "iid=(null)");
        return;
    }
    const auto* guid = static_cast<const GUID*>(iid);
    std::snprintf(out, bytes, "iid=%08lX-%04X-%04X-%02X%02X%02X%02X%02X%02X%02X%02X",
                  static_cast<unsigned long>(guid->Data1), guid->Data2, guid->Data3,
                  guid->Data4[0], guid->Data4[1], guid->Data4[2], guid->Data4[3],
                  guid->Data4[4], guid->Data4[5], guid->Data4[6], guid->Data4[7]);
}

std::uint64_t WINAPI DisplayModeTryEnableHdr(StubObject* /*self*/, std::uint64_t a1,
                                             std::uint64_t a2, std::uint64_t a3)
{
    if (Enabled(L"PC_COMPAT_XGR_ALLOW_HDR")) {
        static volatile LONG s_hdrAllowedLogged = 0;
        if (InterlockedCompareExchange(&s_hdrAllowedLogged, 1, 0) == 0 &&
            !Enabled(L"PC_COMPAT_XGR_QUIET")) {
            Trace("DisplayMode::try_enable_hdr -> 1 (HDR allowed via PC_COMPAT_XGR_ALLOW_HDR)");
        }
        return 1u;
    }
    static volatile LONG s_hdrDisabledLogged = 0;
    if (InterlockedCompareExchange(&s_hdrDisabledLogged, 1, 0) == 0 &&
        !Enabled(L"PC_COMPAT_XGR_QUIET")) {
        Trace("DisplayMode::try_enable_hdr -> 2 (HDR disabled / SDR, a1=0x%llX a2=0x%llX a3=0x%llX)",
              static_cast<unsigned long long>(a1), static_cast<unsigned long long>(a2),
              static_cast<unsigned long long>(a3));
    }
    return 2u;
}

} // namespace

void** DisplayModeVtable() noexcept
{
    static void** table = []() noexcept -> void** {
        void** slots = AllocateTracedVtable();
        if (!slots) {
            return nullptr;
        }
        slots[0x20 / sizeof(void*)] = reinterpret_cast<void*>(&DisplayModeTryEnableHdr);
        FinalizeReadOnlyVtable(slots);
        return slots;
    }();
    return table;
}

bool MockEnabled() noexcept
{
    wchar_t value[2]{};
    if (GetEnvironmentVariableW(L"PC_COMPAT_XGR_MOCK", value, 2) == 1 && value[0] == L'0') {
        return false;
    }
    return true;
}

// Diagnostic switch: let the real runtime answer the Package interface while
// every other interface stays mocked, so the two paths can be compared.
bool PackageForwarded() noexcept
{
    wchar_t value[2]{};
    return GetEnvironmentVariableW(L"PC_COMPAT_XGR_FORWARD_PACKAGE", value, 2) == 1 &&
           value[0] == L'1';
}

void Trace(const char* format, ...) noexcept
{
    char body[512]{};
    va_list args;
    va_start(args, format);
    const int written = std::vsnprintf(body, sizeof(body), format, args);
    va_end(args);
    if (written <= 0) {
        return;
    }
    char line[560]{};
    std::snprintf(line, sizeof(line), "[pc_compat] XGR %s\n", body);
    OutputDebugStringA(line);
}

bool Enabled(const wchar_t* name) noexcept
{
    wchar_t value[2]{};
    return GetEnvironmentVariableW(name, value, 2) == 1 && value[0] == L'1';
}

bool EnsureReal() noexcept
{
    if (g_initDone) {
        return g_real != nullptr;
    }
    g_initDone = true;
    g_real = LoadLibraryExW(kRealPath, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!g_real) {
        Trace("real runtime load failed win32=%lu", GetLastError());
        return false;
    }
    g_query = GetProcAddress(g_real, "QueryApiImpl");
    g_init = GetProcAddress(g_real, "InitializeApiImpl");
    g_initEx = GetProcAddress(g_real, "InitializeApiImplEx");
    g_initEx2 = GetProcAddress(g_real, "InitializeApiImplEx2");
    g_uninit = GetProcAddress(g_real, "UninitializeApiImpl");
    g_errorReport = GetProcAddress(g_real, "XErrorReport");
    Trace("real runtime bound query=%d init=%d initEx=%d initEx2=%d errorReport=%d",
          g_query != nullptr, g_init != nullptr, g_initEx != nullptr, g_initEx2 != nullptr,
          g_errorReport != nullptr);
    return true;
}

FARPROC GetRealQueryApi() noexcept
{
    return g_query;
}

} // namespace xgr

HRESULT WINAPI DllCanUnloadNow(void)
{
    return S_FALSE;
}

extern "C" {

std::uint64_t WINAPI QueryApiImpl(std::uint64_t apiId, std::uint64_t arg2,
                                  std::uint64_t arg3, std::uint64_t arg4)
{
    using namespace xgr;
    const bool probe = !Enabled(L"PC_COMPAT_XGR_QUIET");
    char iidText[80]{};
    if (probe) {
        FormatIid(reinterpret_cast<const void*>(arg2), iidText, sizeof(iidText));
    }
    const char* tag = arg2 && MockEnabled() ? StubTag(*reinterpret_cast<const GUID*>(arg2)) : nullptr;
    if (tag && PackageForwarded() &&
        SameGuid(*reinterpret_cast<const GUID*>(arg2), kIidPackage)) {
        tag = nullptr;
    }
    if (tag) {
        const HRESULT stubHr = BuildStub(*reinterpret_cast<const GUID*>(arg2), tag,
                                         reinterpret_cast<void**>(arg3));
        if (probe) {
            static volatile LONG s_mockQueries = 0;
            const LONG qHit = InterlockedIncrement(&s_mockQueries);
            if (qHit <= 40 || (qHit & (qHit - 1)) == 0) {
                Trace("QueryApiImpl apiId=0x%llX %s MOCK(%s) -> 0x%08lX out=%p (#%ld)",
                      static_cast<unsigned long long>(apiId), iidText, tag,
                      static_cast<DWORD>(stubHr), reinterpret_cast<const void*>(arg3), qHit);
            }
        }
        return static_cast<std::uint64_t>(stubHr);
    }
    if (!EnsureReal() || !g_query) {
        if (arg2 && arg3 && MockEnabled()) {
            const HRESULT stubHr = BuildStub(*reinterpret_cast<const GUID*>(arg2), "FallbackNoReal",
                                             reinterpret_cast<void**>(arg3));
            if (probe) {
                Trace("QueryApiImpl apiId=0x%llX %s MOCK-FALLBACK(no-real) -> 0x%08lX",
                      static_cast<unsigned long long>(apiId), iidText, static_cast<DWORD>(stubHr));
            }
            return static_cast<std::uint64_t>(stubHr);
        }
        if (probe) {
            Trace("QueryApiImpl apiId=0x%llX %s -> E_NOTIMPL (no real)",
                  static_cast<unsigned long long>(apiId), iidText);
        }
        return static_cast<std::uint64_t>(E_NOTIMPL);
    }
    const auto fn = reinterpret_cast<Fn4>(g_query);
    const std::uint64_t hr = fn(apiId, arg2, arg3, arg4);
    if (FAILED(static_cast<HRESULT>(hr)) && arg2 && arg3 && MockEnabled()) {
        const HRESULT stubHr = BuildStub(*reinterpret_cast<const GUID*>(arg2), "FallbackOnFail",
                                         reinterpret_cast<void**>(arg3));
        if (probe) {
            Trace("QueryApiImpl apiId=0x%llX %s real=0x%08lX MOCK-FALLBACK -> 0x%08lX out=%p",
                  static_cast<unsigned long long>(apiId), iidText, static_cast<unsigned long>(hr),
                  static_cast<DWORD>(stubHr), reinterpret_cast<const void*>(arg3));
        }
        return static_cast<std::uint64_t>(stubHr);
    }
    if (probe) {
        Trace("QueryApiImpl apiId=0x%llX %s out=%p -> 0x%08lX",
              static_cast<unsigned long long>(apiId), iidText,
              reinterpret_cast<const void*>(arg3), static_cast<unsigned long>(hr));
    }
    return hr;
}

std::uint64_t WINAPI InitializeApiImpl(std::uint64_t apiId, std::uint64_t arg2,
                                       std::uint64_t arg3, std::uint64_t arg4)
{
    using namespace xgr;
    if (!EnsureReal() || !g_init) {
        Trace("InitializeApiImpl apiId=0x%llX -> E_NOTIMPL (no real)",
              static_cast<unsigned long long>(apiId));
        return static_cast<std::uint64_t>(E_NOTIMPL);
    }
    const std::uint64_t hr = reinterpret_cast<Fn4>(g_init)(apiId, arg2, arg3, arg4);
    Trace("InitializeApiImpl apiId=0x%llX -> 0x%08lX", static_cast<unsigned long long>(apiId),
          static_cast<unsigned long>(hr));
    return hr;
}

std::uint64_t WINAPI InitializeApiImplEx(std::uint64_t apiId, std::uint64_t arg2,
                                         std::uint64_t arg3, std::uint64_t arg4)
{
    using namespace xgr;
    if (!EnsureReal() || !g_initEx) {
        Trace("InitializeApiImplEx apiId=0x%llX -> E_NOTIMPL (no real)",
              static_cast<unsigned long long>(apiId));
        return static_cast<std::uint64_t>(E_NOTIMPL);
    }
    const std::uint64_t hr = reinterpret_cast<Fn4>(g_initEx)(apiId, arg2, arg3, arg4);
    Trace("InitializeApiImplEx apiId=0x%llX -> 0x%08lX", static_cast<unsigned long long>(apiId),
          static_cast<unsigned long>(hr));
    return hr;
}

std::uint64_t WINAPI InitializeApiImplEx2(std::uint64_t apiId, std::uint64_t arg2,
                                          std::uint64_t arg3, std::uint64_t arg4)
{
    using namespace xgr;
    if (!EnsureReal() || !g_initEx2) {
        Trace("InitializeApiImplEx2 apiId=0x%llX -> E_NOTIMPL (no real)",
              static_cast<unsigned long long>(apiId));
        return static_cast<std::uint64_t>(E_NOTIMPL);
    }
    const std::uint64_t hr = reinterpret_cast<Fn4>(g_initEx2)(apiId, arg2, arg3, arg4);
    Trace("InitializeApiImplEx2 apiId=0x%llX -> 0x%08lX", static_cast<unsigned long long>(apiId),
          static_cast<unsigned long>(hr));
    if (FAILED(static_cast<HRESULT>(hr)) && MockEnabled()) {
        Trace("InitializeApiImplEx2 MOCK -> S_OK");
        return S_OK;
    }
    return hr;
}

void WINAPI UninitializeApiImpl(void)
{
    using namespace xgr;
    if (!EnsureReal() || !g_uninit) {
        Trace("UninitializeApiImpl -> no real");
        return;
    }
    reinterpret_cast<Fn0>(g_uninit)();
    Trace("UninitializeApiImpl");
}

void WINAPI XErrorReport(std::uint64_t arg1, std::uint64_t arg2, std::uint64_t arg3,
                         std::uint64_t arg4)
{
    using namespace xgr;
    if (!EnsureReal() || !g_errorReport) {
        Trace("XErrorReport -> no real");
        return;
    }
    reinterpret_cast<Fn4>(g_errorReport)(arg1, arg2, arg3, arg4);
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        xgr::InstallSystemProfileHooks();
    } else if (reason == DLL_PROCESS_DETACH && reserved == nullptr) {
        xgr::RemoveSystemProfileHooks();
    }
    return TRUE;
}
