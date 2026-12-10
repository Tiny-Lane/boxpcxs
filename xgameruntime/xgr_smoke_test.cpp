#include <windows.h>
#include "../common/pc_compat_config.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace {

constexpr GUID kIidUsers{0x01ACD177, 0x91F9, 0x4763,
                         {0xA3, 0x8E, 0xCC, 0xBB, 0x55, 0xCE, 0x32, 0xE0}};
constexpr GUID kIidUsers2{0xCEF4FAC0, 0x7676, 0x4A94,
                          {0xA1, 0x19, 0x4C, 0x43, 0xF9, 0xEB, 0x5B, 0x74}};
constexpr GUID kIidGameUi{0xEAF669DF, 0x5542, 0x4590,
                          {0x99, 0xA3, 0x8D, 0xC0, 0x61, 0xF8, 0x37, 0xCC}};
constexpr GUID kIidPackage{0x0B9D556E, 0xAB70, 0x43F4,
                           {0xBA, 0xA0, 0x99, 0x99, 0xAC, 0x4C, 0xB0, 0x40}};
constexpr GUID kIidNetworking{0xBF2346B2, 0x39AF, 0x4658,
                              {0xB5, 0xEA, 0x44, 0x71, 0x3C, 0x7E, 0x83, 0xB3}};
constexpr GUID kIidPls{0x41A4E10C, 0x5A7E, 0x41D9,
                       {0x8C, 0x37, 0x37, 0xBD, 0xE6, 0x2A, 0x07, 0xD6}};
constexpr GUID kIidAccessibility{0xD722B373, 0x8C4D, 0x4692,
                                 {0x9E, 0x51, 0xD6, 0xAD, 0x9B, 0x37, 0xAA, 0x7D}};
constexpr GUID kIidStore{0xB09D803C, 0x2414, 0x4A05,
                         {0x82, 0xC6, 0x66, 0xDF, 0xDC, 0x9E, 0x9A, 0x44}};
constexpr GUID kIidStore2{0x2D42FEA5, 0xE71D, 0x4B76,
                          {0x97, 0xCD, 0xC5, 0x0A, 0xFB, 0xB3, 0xAE, 0x5D}};
constexpr GUID kIidAnalyticsInfo{0xB884675D, 0xB738, 0x4A9C,
                                 {0x81, 0x5D, 0x9A, 0x9A, 0x1E, 0x0C, 0x6C, 0x9B}};

struct XVersionTest
{
    std::uint16_t major;
    std::uint16_t minor;
    std::uint16_t build;
    std::uint16_t revision;
};

struct XSystemAnalyticsInfoTest
{
    XVersionTest osVersion;
    XVersionTest hostingOsVersion;
    char family[64];
    char form[64];
};

struct XSystemRuntimeInfoTest
{
    XVersionTest runtimeVersion;
    XVersionTest availableVersion;
};

struct XAsyncBlock
{
    void* queue{nullptr};
    void* context{nullptr};
    void(WINAPI* callback)(XAsyncBlock*){nullptr};
    unsigned char internal[32]{};
};

struct TokenAndSig
{
    std::size_t tokenSize;
    std::size_t signatureSize;
    const char* token;
    const char* signature;
};

struct ConnectivityHint
{
    std::uint32_t connectivityLevel;
    std::uint32_t connectivityCost;
    std::uint32_t ianaInterfaceType;
    std::uint8_t networkInitialized;
    std::uint8_t approachedDataLimit;
    std::uint8_t overDataLimit;
    std::uint8_t reserved;
};

struct StoreGameLicense
{
    char skuStoreId[18];
    bool isActive;
    bool isTrialOwnedByThisUser;
    bool isDiscLicense;
    bool isTrial;
    std::uint8_t pad0[2];
    std::uint32_t trialTimeRemainingInSeconds;
    char trialUniqueId[64];
    std::int64_t expirationDate;
};

using QueryApiImplFn = HRESULT(WINAPI*)(const GUID&, const GUID&, void**);

template <typename Fn>
Fn Slot(void* obj, std::size_t byteOffset)
{
    auto** vt = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<Fn>(vt[byteOffset / sizeof(void*)]);
}

void WINAPI SignalEventCb(XAsyncBlock* async)
{
    SetEvent(static_cast<HANDLE>(async->context));
}

bool WaitEvent(HANDLE ev)
{
    const DWORD w = WaitForSingleObject(ev, 5000);
    ResetEvent(ev);
    return w == WAIT_OBJECT_0;
}

#define CHECK(expr)                                                                            \
    do {                                                                                       \
        if (!(expr)) {                                                                         \
            std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr);                       \
            return 1;                                                                          \
        }                                                                                      \
    } while (0)

} // namespace

int main()
{
    SetEnvironmentVariableW(L"PC_COMPAT_XGR_QUIET", L"1");
    const auto tempIni = std::filesystem::temp_directory_path() / L"pc_compat_cfg_smoke" /
                         L"pc_compat_settings.ini";
    std::error_code ec;
    std::filesystem::remove_all(tempIni.parent_path(), ec);
    const std::wstring tempIniPath = tempIni.wstring();
    SetEnvironmentVariableW(L"PC_COMPAT_CONFIG_PATH", tempIniPath.c_str());
    SetEnvironmentVariableW(L"PC_COMPAT_CONSOLE_PROFILE", nullptr);

    // 0. Verify pc_compat_config.h atomic Save/Load round-trip and env override
    {
        pc_compat::RuntimeConfig saved{};
        saved.consoleProfile = pc_compat::ConsoleProfile::XSS;
        saved.upscalerMode = pc_compat::UpscalerMode::FSR;
        saved.upscalerQuality = pc_compat::UpscalerQuality::Balanced;
        saved.overlayEnabled = false;
        saved.overlayShowPerfGraph = false;
        saved.overlayShowCpuGpu = true;
        saved.overlayShowDraws = false;
        saved.overlayShowVram = true;
        saved.overlayShowProcessMem = false;
        saved.overlayShowUmaStats = true;
        saved.overlayShowUpscaler = false;
        saved.overlayShowConsoleProfile = true;
        CHECK(pc_compat::SaveConfig(saved, &tempIniPath));
        CHECK(std::filesystem::is_regular_file(tempIni));

        pc_compat::RuntimeConfig loaded{};
        CHECK(pc_compat::LoadConfig(loaded, &tempIniPath, false));
        CHECK(loaded.consoleProfile == pc_compat::ConsoleProfile::XSS);
        CHECK(loaded.upscalerMode == pc_compat::UpscalerMode::FSR);
        CHECK(loaded.upscalerQuality == pc_compat::UpscalerQuality::Balanced);
        CHECK(!loaded.overlayEnabled && !loaded.overlayShowPerfGraph && loaded.overlayShowCpuGpu);
        CHECK(!loaded.overlayShowDraws && loaded.overlayShowVram && !loaded.overlayShowProcessMem);
        CHECK(loaded.overlayShowUmaStats && !loaded.overlayShowUpscaler &&
              loaded.overlayShowConsoleProfile);

        SetEnvironmentVariableW(L"PC_COMPAT_CONSOLE_PROFILE", L"XSX");
        CHECK(pc_compat::LoadConfig(loaded, &tempIniPath, true));
        CHECK(loaded.consoleProfile == pc_compat::ConsoleProfile::XSX);
        SetEnvironmentVariableW(L"PC_COMPAT_CONSOLE_PROFILE", nullptr);
    }

    HMODULE mod = LoadLibraryW(L"xgameruntime.dll");
    CHECK(mod != nullptr);

    // 1. Verify all 7 exports exist and DllCanUnloadNow returns S_FALSE
    auto dllCanUnload = reinterpret_cast<HRESULT(WINAPI*)()>(GetProcAddress(mod, "DllCanUnloadNow"));
    auto queryApi = reinterpret_cast<QueryApiImplFn>(GetProcAddress(mod, "QueryApiImpl"));
    CHECK(dllCanUnload != nullptr);
    CHECK(queryApi != nullptr);
    CHECK(GetProcAddress(mod, "InitializeApiImpl") != nullptr);
    CHECK(GetProcAddress(mod, "InitializeApiImplEx") != nullptr);
    CHECK(GetProcAddress(mod, "InitializeApiImplEx2") != nullptr);
    CHECK(GetProcAddress(mod, "UninitializeApiImpl") != nullptr);
    CHECK(GetProcAddress(mod, "XErrorReport") != nullptr);
    CHECK(dllCanUnload() == S_FALSE);

    auto queryIid = [&](const GUID& iid) -> void* {
        void* out = nullptr;
        const HRESULT hr = queryApi(iid, iid, &out);
        return SUCCEEDED(hr) ? out : nullptr;
    };

    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    CHECK(ev != nullptr);

    // 2. Users + Users2 + IUnknown
    void* users = queryIid(kIidUsers);
    void* users2 = queryIid(kIidUsers2);
    CHECK(users != nullptr && users2 != nullptr);

    using FnQI = HRESULT(WINAPI*)(void*, const GUID*, void**);
    using FnRef = ULONG(WINAPI*)(void*);
    void* qiOut = nullptr;
    CHECK(Slot<FnQI>(users, 0x00)(users, &kIidUsers, &qiOut) == S_OK);
    CHECK(qiOut == users);
    CHECK(Slot<FnRef>(users, 0x08)(users) == 3);
    CHECK(Slot<FnRef>(users, 0x10)(users) == 2);
    CHECK(Slot<FnRef>(users, 0x10)(users) == 1); // balance QueryInterface
    const GUID unknown{0xDEADBEEF, 0xBAAD, 0x4BAD, {0x88, 0x11, 2, 3, 4, 5, 6, 7}};
    qiOut = users;
    CHECK(Slot<FnQI>(users, 0x00)(users, &unknown, &qiOut) == E_NOINTERFACE);
    CHECK(qiOut == nullptr);
    CHECK(Slot<FnQI>(users, 0x00)(users, &kIidUsers, nullptr) == E_POINTER);
    CHECK(Slot<FnQI>(users, 0x00)(users, &__uuidof(IUnknown), &qiOut) == S_OK);
    CHECK(qiOut == users);
    CHECK(Slot<FnRef>(users, 0x10)(users) == 1);
    void* unknownOut = users;
    CHECK(FAILED(queryApi(unknown, unknown, &unknownOut)));
    CHECK(unknownOut == nullptr);
    for (int i = 0; i < 100; ++i) {
        void* temporary = queryIid(kIidUsers);
        CHECK(temporary != nullptr);
        CHECK(Slot<FnRef>(temporary, 0x10)(temporary) == 0);
    }

    void* userHandle = nullptr;
    {
        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCb;
        using FnAddAsync = HRESULT(WINAPI*)(void*, std::uint32_t, XAsyncBlock*);
        using FnAddResult = HRESULT(WINAPI*)(void*, XAsyncBlock*, void**);
        CHECK(Slot<FnAddAsync>(users, 0x38)(users, 0, &ab) == S_OK);
        CHECK(WaitEvent(ev));
        CHECK(Slot<FnAddResult>(users, 0x40)(users, &ab, &userHandle) == S_OK);
        CHECK(userHandle != nullptr);
    }

    std::uint64_t xuid = 0;
    std::uint64_t localId = 0;
    bool isGuest = true;
    std::uint32_t state = 99;
    std::uint32_t age = 0;
    bool hasPriv = false;
    std::uint32_t denyReason = 99;
    CHECK(Slot<HRESULT(WINAPI*)(void*, void*, std::uint64_t*)>(users, 0x58)(users, userHandle, &xuid) == S_OK);
    CHECK(xuid == 0x000901F012345678ULL);
    CHECK(Slot<HRESULT(WINAPI*)(void*, void*, std::uint64_t*)>(users, 0x48)(users, userHandle, &localId) == S_OK);
    CHECK(localId == 0x0000000100000001ULL);
    void* foundUser = nullptr;
    using FindUser = HRESULT(WINAPI*)(void*, std::uint64_t, void**);
    CHECK(Slot<FindUser>(users, 0x50)(users, localId, &foundUser) == S_OK && foundUser == userHandle);
    CHECK(Slot<FindUser>(users, 0x60)(users, xuid, &foundUser) == S_OK && foundUser == userHandle);
    CHECK(FAILED(Slot<FindUser>(users, 0x60)(users, 0, &foundUser)) && foundUser == nullptr);
    CHECK(Slot<HRESULT(WINAPI*)(void*, void*, bool*)>(users, 0x68)(users, userHandle, &isGuest) == S_OK);
    CHECK(!isGuest);
    CHECK(Slot<HRESULT(WINAPI*)(void*, void*, std::uint32_t*)>(users, 0x70)(users, userHandle, &state) == S_OK);
    CHECK(state == 0);
    CHECK(Slot<HRESULT(WINAPI*)(void*, void*, std::uint32_t*)>(users, 0x98)(users, userHandle, &age) == S_OK);
    CHECK(age == 3);
    CHECK(Slot<HRESULT(WINAPI*)(void*, void*, std::uint32_t, std::uint32_t, bool*, std::uint32_t*)>(
              users, 0xA0)(users, userHandle, 0, 254, &hasPriv, &denyReason) == S_OK);
    CHECK(hasPriv && denyReason == 0);

    // Gamer picture
    {
        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCb;
        CHECK(Slot<HRESULT(WINAPI*)(void*, void*, std::uint32_t, std::uint32_t, XAsyncBlock*)>(
                  users, 0x80)(users, userHandle, 0, 0, &ab) == S_OK);
        CHECK(WaitEvent(ev));
        std::size_t picBytes = 0;
        CHECK(Slot<HRESULT(WINAPI*)(void*, XAsyncBlock*, std::size_t*)>(users, 0x88)(users, &ab, &picBytes) == S_OK);
        CHECK(picBytes == 32u * 32u * 4u);
        std::vector<std::uint8_t> pixels(picBytes);
        std::uint32_t fmt = 99;
        std::uint32_t w = 0;
        std::uint32_t h = 0;
        CHECK(Slot<HRESULT(WINAPI*)(void*, XAsyncBlock*, void*, std::uint32_t*, std::uint32_t*, void*)>(
                  users, 0x90)(users, &ab, &fmt, &w, &h, pixels.data()) == S_OK);
        CHECK(fmt == 0 && w == 32 && h == 32 && pixels[0] == 236 && pixels[3] == 255);
    }

    // Token & signature
    {
        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCb;
        CHECK(Slot<HRESULT(WINAPI*)(void*, void*, std::uint32_t, const char*, const char*, std::size_t,
                                    const void*, std::size_t, const void*, XAsyncBlock*)>(
                  users, 0xB8)(users, userHandle, 0, "GET", "https://example.invalid", 0, nullptr,
                               0, nullptr, &ab) == S_OK);
        CHECK(WaitEvent(ev));
        std::size_t sz = 0;
        CHECK(Slot<HRESULT(WINAPI*)(void*, XAsyncBlock*, std::size_t*)>(users, 0xC0)(users, &ab, &sz) == S_OK);
        std::vector<std::uint8_t> buf(sz);
        void* ptr = nullptr;
        std::size_t used = 0;
        CHECK(Slot<HRESULT(WINAPI*)(void*, XAsyncBlock*, std::size_t, void*, void**, std::size_t*)>(
                  users, 0xC8)(users, &ab, buf.size(), buf.data(), &ptr, &used) == S_OK);
        auto* ts = static_cast<TokenAndSig*>(ptr);
        CHECK(used == sz && ts && std::strstr(ts->token, "XBL3.0") != nullptr);
    }

    // Gamertag via Users2
    {
        char tag[32]{};
        std::size_t used = 0;
        CHECK(Slot<HRESULT(WINAPI*)(void*, void*, std::uint32_t, std::size_t, char*, std::size_t*)>(
                  users2, 0x18)(users2, userHandle, 0, sizeof(tag), tag, &used) == S_OK);
        CHECK(std::string(tag) == "Player" && used == 7);
    }

    // 3. Networking
    void* net = queryIid(kIidNetworking);
    CHECK(net != nullptr);
    {
        SetEnvironmentVariableW(L"PC_COMPAT_NET_LEVEL", nullptr);
        ConnectivityHint hint{};
        CHECK(Slot<HRESULT(WINAPI*)(void*, ConnectivityHint*)>(net, 0x78)(net, &hint) == S_OK);
        CHECK(hint.connectivityLevel == 1 && hint.networkInitialized == 1);
        SetEnvironmentVariableW(L"PC_COMPAT_NET_LEVEL", L"3");
        CHECK(Slot<HRESULT(WINAPI*)(void*, ConnectivityHint*)>(net, 0x78)(net, &hint) == S_OK);
        CHECK(hint.connectivityLevel == 3 && hint.ianaInterfaceType == 0);
        SetEnvironmentVariableW(L"PC_COMPAT_NET_LEVEL", nullptr);
        // SDK slot 0x70 is certificate verification with two arguments.
        CHECK(Slot<HRESULT(WINAPI*)(void*, void*, const void*)>(
                  net, 0x70)(net, nullptr, nullptr) == E_NOTIMPL);
        std::uint64_t tok = 99;
        CHECK(Slot<HRESULT(WINAPI*)(void*, void*, void*, void*, std::uint64_t*)>(
                  net, 0x80)(net, nullptr, nullptr, nullptr, &tok) == E_INVALIDARG);
        CHECK(tok == 0);
        CHECK(!Slot<bool(WINAPI*)(void*, std::uint64_t, bool)>(
                  net, 0x88)(net, tok, true));
    }

    // 4. PersistentLocalStorage
    void* pls = queryIid(kIidPls);
    CHECK(pls != nullptr);
    {
        std::size_t used = 0;
        CHECK(Slot<HRESULT(WINAPI*)(void*, std::size_t, char*, std::size_t*)>(
                  pls, 0x20)(pls, 0, nullptr, &used) ==
              HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));
        CHECK(used > 4);
        std::string pathBuf(used, '\0');
        CHECK(Slot<HRESULT(WINAPI*)(void*, std::size_t, char*, std::size_t*)>(
                  pls, 0x20)(pls, pathBuf.size(), pathBuf.data(), &used) == S_OK);
        CHECK(std::filesystem::is_directory(pathBuf.c_str()));
        std::size_t required = 0;
        CHECK(Slot<HRESULT(WINAPI*)(void*, std::size_t*)>(pls, 0x18)(pls, &required) == S_OK);
        CHECK(required == used);
        struct SpaceInfo { std::uint64_t available, free, used, total; };
        struct { SpaceInfo space; std::uint64_t guard; } result{{}, 0x12345678abcdefULL};
        CHECK(Slot<HRESULT(WINAPI*)(void*, SpaceInfo*)>(pls, 0x28)(pls, &result.space) == S_OK);
        CHECK(result.guard == 0x12345678abcdefULL);
        CHECK(result.space.available == result.space.free);
        CHECK(result.space.total == result.space.used + result.space.free);
    }

    // 5. Store + Store2
    void* store = queryIid(kIidStore);
    void* store2 = queryIid(kIidStore2);
    CHECK(store != nullptr && store2 != nullptr);
    {
        void* ctx = nullptr;
        CHECK(Slot<HRESULT(WINAPI*)(void*, void*, void**)>(store, 0x18)(store, userHandle, &ctx) == S_OK);
        CHECK(ctx != nullptr);
        CHECK(Slot<std::uint64_t(WINAPI*)(void*, void*)>(store, 0x80)(store, ctx) == 0);

        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCb;
        CHECK(Slot<HRESULT(WINAPI*)(void*, void*, const char*, XAsyncBlock*)>(
                  store, 0xA0)(store, ctx, "PKG_TEST", &ab) == S_OK);
        CHECK(WaitEvent(ev));
        void* lic = nullptr;
        CHECK(Slot<HRESULT(WINAPI*)(void*, XAsyncBlock*, void**)>(store, 0xA8)(store, &ab, &lic) == S_OK);
        CHECK(lic != nullptr);
        CHECK(Slot<std::uint64_t(WINAPI*)(void*, void*)>(store, 0xB0)(store, lic) == 1);
        CHECK(Slot<std::uint64_t(WINAPI*)(void*, void*)>(store, 0xB0)(store, nullptr) == 0);

        XAsyncBlock ab2{};
        ab2.context = ev;
        ab2.callback = &SignalEventCb;
        CHECK(Slot<HRESULT(WINAPI*)(void*, void*, XAsyncBlock*)>(store2, 0xE0)(store2, ctx, &ab2) == S_OK);
        CHECK(WaitEvent(ev));
        StoreGameLicense gl{};
        CHECK(Slot<HRESULT(WINAPI*)(void*, XAsyncBlock*, StoreGameLicense*)>(
                  store2, 0xE8)(store2, &ab2, &gl) == S_OK);
        CHECK(gl.isActive && std::string(gl.skuStoreId) == "0001");

        char pkgBuf[64]{};
        SetEnvironmentVariableA("PC_COMPAT_PACKAGE_ID", nullptr);
        CHECK(Slot<HRESULT(WINAPI*)(void*, const char*, std::size_t, char*)>(
                  store, 0x208)(store, "", sizeof(pkgBuf), pkgBuf) == S_OK);
        CHECK(std::string(pkgBuf) == "BOXPCXS_BASE_PKG");

        SetEnvironmentVariableA("PC_COMPAT_PACKAGE_ID", "CUSTOM_TITLE_PKG");
        CHECK(Slot<HRESULT(WINAPI*)(void*, const char*, std::size_t, char*)>(
                  store, 0x208)(store, "", sizeof(pkgBuf), pkgBuf) == S_OK);
        CHECK(std::string(pkgBuf) == "CUSTOM_TITLE_PKG");
        SetEnvironmentVariableA("PC_COMPAT_PACKAGE_ID", nullptr);

        std::uint64_t tok = 0;
        CHECK(Slot<HRESULT(WINAPI*)(void*, void*, void*, void*, void*, std::uint64_t*)>(
                  store, 0x210)(store, lic, nullptr, nullptr, nullptr, &tok) == S_OK);
        CHECK(tok > 100);
    }

    // 6. Preserve the title's headless compatibility routes in mock mode.
    {
        void* gameUi = queryIid(kIidGameUi);
        void* pkg = queryIid(kIidPackage);
        void* acc = queryIid(kIidAccessibility);
        CHECK(gameUi && pkg && acc);
        XAsyncBlock ab{};
        ab.context = ev;
        ab.callback = &SignalEventCb;
        ResetEvent(ev);
        // 0x70/0x78 are ErrorDialog Begin/Result, not a generic async scan.
        CHECK(Slot<HRESULT(WINAPI*)(void*, XAsyncBlock*, HRESULT, const char*)>(
                  gameUi, 0x70)(gameUi, &ab, E_FAIL, nullptr) == S_OK);
        CHECK(WaitEvent(ev));
        CHECK(Slot<HRESULT(WINAPI*)(void*, XAsyncBlock*)>(
                  gameUi, 0x78)(gameUi, &ab) == S_OK);
        SetEnvironmentVariableW(L"PC_COMPAT_XGR_UI_ABORT", L"1");
        XAsyncBlock aborted{};
        CHECK(Slot<HRESULT(WINAPI*)(void*, XAsyncBlock*, HRESULT, const char*)>(
                  gameUi, 0x70)(gameUi, &aborted, E_FAIL, nullptr) == E_ABORT);
        SetEnvironmentVariableW(L"PC_COMPAT_XGR_UI_ABORT", nullptr);
        // Unassigned slots fail visibly instead of reporting stub success.
        CHECK(Slot<HRESULT(WINAPI*)(void*, std::uint64_t, std::uint64_t, std::uint64_t)>(
                  pkg, 0x18)(pkg, 0, 0, 0) == E_NOTIMPL);
        CHECK(Slot<HRESULT(WINAPI*)(void*, std::uint64_t, std::uint64_t, std::uint64_t)>(
                  acc, 0x18)(acc, 0, 0, 0) == E_NOTIMPL);
        CHECK(Slot<FnRef>(gameUi, 0x10)(gameUi) == 0);
        CHECK(Slot<FnRef>(pkg, 0x10)(pkg) == 0);
        CHECK(Slot<FnRef>(acc, 0x10)(acc) == 0);
    }

    // Mock-disabled mode retains native HRESULT and output semantics.
    {
        SetEnvironmentVariableW(L"PC_COMPAT_XGR_MOCK", L"0");
        wchar_t systemPath[MAX_PATH]{};
        CHECK(GetSystemDirectoryW(systemPath, MAX_PATH) != 0);
        const std::wstring runtimePath = std::wstring(systemPath) + L"\\xgameruntime.dll";
        HMODULE native = LoadLibraryExW(runtimePath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        CHECK(native != nullptr && native != mod);
        auto nativeQuery = reinterpret_cast<QueryApiImplFn>(GetProcAddress(native, "QueryApiImpl"));
        CHECK(nativeQuery != nullptr);
        for (const GUID& iid : {kIidGameUi, kIidPackage, kIidAccessibility}) {
            void* expected = nullptr;
            void* actual = nullptr;
            const HRESULT expectedHr = nativeQuery(iid, iid, &expected);
            const HRESULT actualHr = queryApi(iid, iid, &actual);
            CHECK(actualHr == expectedHr);
            if (SUCCEEDED(actualHr)) {
                CHECK(expected != nullptr && actual != nullptr);
                Slot<FnRef>(expected, 0x10)(expected);
                Slot<FnRef>(actual, 0x10)(actual);
            } else {
                CHECK(actual == nullptr);
            }
        }
        FreeLibrary(native);
        SetEnvironmentVariableW(L"PC_COMPAT_XGR_MOCK", L"1");
    }

    // 7. XSystem device/analytics/runtime/memory profile reporting (XSX Anaconda vs XSS Lockhart)
    {
        auto getDeviceType =
            reinterpret_cast<std::uint32_t(WINAPI*)()>(GetProcAddress(mod, "XSystemGetDeviceType"));
        auto getAnalytics = reinterpret_cast<XSystemAnalyticsInfoTest(WINAPI*)()>(
            GetProcAddress(mod, "XSystemGetAnalyticsInfo"));
        auto getRuntime = reinterpret_cast<XSystemRuntimeInfoTest(WINAPI*)()>(
            GetProcAddress(mod, "XSystemGetRuntimeInfo"));
        CHECK(getDeviceType != nullptr && getAnalytics != nullptr && getRuntime != nullptr);

        void* analyticsObj = queryIid(kIidAnalyticsInfo);
        CHECK(analyticsObj != nullptr);
        using FnGetAnalytics =
            XSystemAnalyticsInfoTest*(WINAPI*)(void*, XSystemAnalyticsInfoTest*);

        auto verifyProfile = [&](const wchar_t* envVal, std::uint32_t expectDevType,
                                 DWORD expectRegMode, const char* expectForm,
                                 std::uint64_t expectTotalMem) -> bool {
            SetEnvironmentVariableW(L"PC_COMPAT_CONSOLE_PROFILE", envVal);
            if (getDeviceType() != expectDevType) {
                return false;
            }
            const XSystemAnalyticsInfoTest directInfo = getAnalytics();
            if (std::string(directInfo.family) != "Windows.Xbox" ||
                std::string(directInfo.form) != expectForm ||
                directInfo.hostingOsVersion.major < 10 ||
                directInfo.hostingOsVersion.build < 26100) {
                return false;
            }
            XSystemAnalyticsInfoTest comInfo{};
            XSystemAnalyticsInfoTest* retPtr =
                Slot<FnGetAnalytics>(analyticsObj, 0x18)(analyticsObj, &comInfo);
            if (retPtr != &comInfo || std::string(comInfo.form) != expectForm) {
                return false;
            }
            HKEY hKey = nullptr;
            if (RegOpenKeyW(HKEY_LOCAL_MACHINE,
                            L"Software\\Microsoft\\Windows NT\\CurrentVersion\\OEM",
                            &hKey) != ERROR_SUCCESS ||
                !hKey) {
                return false;
            }
            DWORD regMode = 0;
            DWORD regType = 0;
            DWORD regSize = sizeof(regMode);
            const LSTATUS q = RegQueryValueExW(hKey, L"ConsoleMode", nullptr, &regType,
                                               reinterpret_cast<LPBYTE>(&regMode), &regSize);
            const LSTATUS c = RegCloseKey(hKey);
            if (q != ERROR_SUCCESS || c != ERROR_SUCCESS || regType != REG_DWORD ||
                regMode != expectRegMode) {
                return false;
            }
            MEMORYSTATUSEX ms{};
            ms.dwLength = sizeof(ms);
            if (GlobalMemoryStatusEx(&ms) == 0 || ms.ullTotalPhys != expectTotalMem ||
                ms.ullAvailPhys > ms.ullTotalPhys) {
                return false;
            }
            return true;
        };

        // From saved INI (XSS) with no env override:
        CHECK(verifyProfile(nullptr, 6u, 0x60u, "Xbox Series S",
                            10ULL * 1024ULL * 1024ULL * 1024ULL));
        // Env override -> XSX (Anaconda, 16 GiB):
        CHECK(verifyProfile(L"XSX", 7u, 0x64u, "Xbox Series X",
                            16ULL * 1024ULL * 1024ULL * 1024ULL));
        // Env override -> XSS (Lockhart, 10 GiB):
        CHECK(verifyProfile(L"XSS", 6u, 0x60u, "Xbox Series S",
                            10ULL * 1024ULL * 1024ULL * 1024ULL));

        const XSystemRuntimeInfoTest rtInfo = getRuntime();
        CHECK(rtInfo.runtimeVersion.major >= 10 && rtInfo.runtimeVersion.build >= 26100);

        SetEnvironmentVariableW(L"PC_COMPAT_CONSOLE_PROFILE", nullptr);
    }

    CloseHandle(ev);
    FreeLibrary(mod);
    SetEnvironmentVariableW(L"PC_COMPAT_CONFIG_PATH", nullptr);
    std::filesystem::remove_all(tempIni.parent_path(), ec);
    std::printf("ALL XGR modular smoke tests PASSED.\n");
    return 0;
}
