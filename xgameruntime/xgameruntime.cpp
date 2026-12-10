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
#include "../debug_trace.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>

// Private runtime initialization options are forwarded unchanged.
struct _INITIALIZE_OPTIONS;

namespace xgr {

namespace {

using InitializeFn = HRESULT (WINAPI*)(std::uint64_t, std::uint64_t);
using InitializeExFn = HRESULT (WINAPI*)(std::uint64_t, std::uint64_t, std::uint64_t);
using InitializeEx2Fn = HRESULT (WINAPI*)(std::uint64_t, std::uint64_t, std::uint64_t, _INITIALIZE_OPTIONS*);
using UninitializeFn = void (WINAPI*)();
using ErrorReportFn = void (WINAPI*)(HRESULT, const char*);

HMODULE g_real = nullptr;
std::once_flag g_initOnce;

QueryApiFn g_query = nullptr;
InitializeFn g_init = nullptr;
InitializeExFn g_initEx = nullptr;
InitializeEx2Fn g_initEx2 = nullptr;
UninitializeFn g_uninit = nullptr;
ErrorReportFn g_errorReport = nullptr;

const char* StubTag(const GUID& iid) noexcept
{
    if (SameGuid(iid, kIidUsers)) {
        return "Users";
    }
    if (SameGuid(iid, kIidUsers2)) {
        return "Users2";
    }
    if (SameGuid(iid, kIidGameUi) || SameGuid(iid, kIidGameUiClass)) return "GameUI";
    if (SameGuid(iid, kIidPackage)) return "Package";
    if (SameGuid(iid, kIidGameAccessibility)) return "GameAccessibility";
    if (SameGuid(iid, kIidGameSave) || SameGuid(iid, kIidGameSaveProvider)) {
        return "GameSave";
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
    *out = nullptr;
    auto* object = static_cast<StubObject*>(
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(StubObject)));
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
    } else if (SameGuid(iid, kIidStore) || SameGuid(iid, kIidStore2)) {
        object->vtable = StoreVtable();
    } else if (SameGuid(iid, kIidAnalyticsInfo)) {
        object->vtable = AnalyticsInfoVtable();
    } else if (SameGuid(iid, kIidDisplayMode)) {
        object->vtable = DisplayModeVtable();
    } else if (SameGuid(iid, kIidGameUi) || SameGuid(iid, kIidGameUiClass)) {
        object->vtable = UiVtable();
    } else if (SameGuid(iid, kIidPackage)) {
        object->vtable = PackageVtable();
    } else if (SameGuid(iid, kIidGameAccessibility)) {
        object->vtable = StubVtable();
    } else {
        HeapFree(GetProcessHeap(), 0, object);
        return E_NOINTERFACE;
    }
    if (!object->vtable) {
        HeapFree(GetProcessHeap(), 0, object);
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
        if (TracingEnabled() && InterlockedCompareExchange(&s_hdrAllowedLogged, 1, 0) == 0) {
            Trace("DisplayMode::try_enable_hdr -> 1 (HDR allowed via PC_COMPAT_XGR_ALLOW_HDR)");
        }
        return 1u;
    }
    static volatile LONG s_hdrDisabledLogged = 0;
    if (TracingEnabled() && InterlockedCompareExchange(&s_hdrDisabledLogged, 1, 0) == 0) {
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

bool TracingEnabled() noexcept
{
    // These two diagnostic switches are supplied before the title starts.
    static const bool enabled = [] {
        if (!pc_compat::TraceEnabled()) return false;
        const DWORD lastError = GetLastError();
        const bool quiet = Enabled(L"PC_COMPAT_XGR_QUIET");
        SetLastError(lastError);
        return !quiet;
    }();
    return enabled;
}

void Trace(const char* format, ...) noexcept
{
    if (!TracingEnabled()) return;
    char body[512]{};
    va_list args;
    va_start(args, format);
    const int written = std::vsnprintf(body, sizeof(body), format, args);
    va_end(args);
    if (written <= 0) {
        return;
    }
    pc_compat::Trace("[pc_compat] XGR %s\n", body);
}

bool Enabled(const wchar_t* name) noexcept
{
    wchar_t value[2]{};
    return GetEnvironmentVariableW(name, value, 2) == 1 && value[0] == L'1';
}

bool EnsureReal() noexcept
{
    // Retry the deferred hosted-title installation outside loader attach.
    InitializeTitleHooks();
    std::call_once(g_initOnce, [] {
        wchar_t path[MAX_PATH]{};
        constexpr wchar_t suffix[] = L"\\xgameruntime.dll";
        const UINT size = GetSystemDirectoryW(path, MAX_PATH);
        if (!size || size >= MAX_PATH || size + _countof(suffix) > MAX_PATH) return;
        std::memcpy(path + size, suffix, sizeof(suffix));
        g_real = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!g_real) {
            Trace("real runtime load failed win32=%lu", GetLastError());
            return;
        }
        g_query = reinterpret_cast<QueryApiFn>(GetProcAddress(g_real, "QueryApiImpl"));
        g_init = reinterpret_cast<InitializeFn>(GetProcAddress(g_real, "InitializeApiImpl"));
        g_initEx = reinterpret_cast<InitializeExFn>(GetProcAddress(g_real, "InitializeApiImplEx"));
        g_initEx2 = reinterpret_cast<InitializeEx2Fn>(GetProcAddress(g_real, "InitializeApiImplEx2"));
        g_uninit = reinterpret_cast<UninitializeFn>(GetProcAddress(g_real, "UninitializeApiImpl"));
        g_errorReport = reinterpret_cast<ErrorReportFn>(GetProcAddress(g_real, "XErrorReport"));
    });
    return g_real != nullptr;
}

QueryApiFn GetRealQueryApi() noexcept
{
    return g_query;
}

} // namespace xgr

HRESULT WINAPI DllCanUnloadNow(void)
{
    return S_FALSE;
}

extern "C" {

void WINAPI BoxPcXsInitializeXgrTitleV1() noexcept
{
    xgr::InitializeTitleHooks();
}

// SDK 261000 static runtime library symbol signatures, not guessed register lists.
HRESULT WINAPI QueryApiImpl(const GUID& apiId, const GUID& iid, void** out)
{
    using namespace xgr;
    if (!out) return E_POINTER;
    *out = nullptr;
    InitializeTitleHooks();
    const bool probe = TracingEnabled();
    char iidText[80]{};
    if (probe) FormatIid(&iid, iidText, sizeof(iidText));
    const char* tag = MockEnabled() ? StubTag(iid) : nullptr;
    if (tag && SameGuid(iid, kIidPackage) && Enabled(L"PC_COMPAT_XGR_FORWARD_PACKAGE"))
        tag = nullptr;
    if (tag) {
        const HRESULT hr = BuildStub(iid, tag, out);
        if (probe) {
            static volatile LONG s_mockQueries = 0;
            const LONG hit = InterlockedIncrement(&s_mockQueries);
            if (hit <= 40 || (hit & (hit - 1)) == 0)
                Trace("QueryApiImpl %s local(%s) -> 0x%08lX (#%ld)", iidText, tag,
                      static_cast<DWORD>(hr), hit);
        }
        return hr;
    }
    if (!EnsureReal() || !g_query) return E_NOTIMPL;
    const HRESULT hr = g_query(apiId, iid, out);
    if (FAILED(hr)) *out = nullptr;
    if (probe) Trace("QueryApiImpl %s -> 0x%08lX", iidText, static_cast<DWORD>(hr));
    return hr;
}

HRESULT WINAPI InitializeApiImpl(std::uint64_t version, std::uint64_t flags)
{
    using namespace xgr;
    return EnsureReal() && g_init ? g_init(version, flags) : E_NOTIMPL;
}

HRESULT WINAPI InitializeApiImplEx(std::uint64_t version, std::uint64_t flags, std::uint64_t arg3)
{
    using namespace xgr;
    return EnsureReal() && g_initEx ? g_initEx(version, flags, arg3) : E_NOTIMPL;
}

HRESULT WINAPI InitializeApiImplEx2(std::uint64_t version, std::uint64_t flags,
                                    std::uint64_t arg3, _INITIALIZE_OPTIONS* options)
{
    using namespace xgr;
    if (!EnsureReal() || !g_initEx2) return E_NOTIMPL;
    const HRESULT hr = g_initEx2(version, flags, arg3, options);
    if (FAILED(hr) && MockEnabled()) {
        Trace("InitializeApiImplEx2 local compatibility -> S_OK (native=0x%08lX)", static_cast<unsigned long>(hr));
        return S_OK;
    }
    return hr;
}

void WINAPI UninitializeApiImpl(void)
{
    using namespace xgr;
    if (EnsureReal() && g_uninit) g_uninit();
}

void WINAPI XErrorReport(HRESULT error, const char* message)
{
    using namespace xgr;
    if (EnsureReal() && g_errorReport) g_errorReport(error, message);
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        xgr::InstallNativeSystemProfileOnAttach();
    } else if (reason == DLL_PROCESS_DETACH && reserved != nullptr) {
        xgr::TraceTitleHookSummary();
    }
    return TRUE;
}
