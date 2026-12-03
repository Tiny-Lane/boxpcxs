// Independent GDKX consumer: compile SDK declarations and load the built DLL.
#include "xgr_internal.h"
#include <XAsync.h>
#include <XSystem.h>
#include <XPersistentLocalStorage.h>
#include <XNetworking.h>
#include <XUser.h>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <vector>
#include <array>
#include <cstdio>
#include <cwchar>

static_assert(sizeof(XAsyncBlock) == sizeof(xgr::XAsyncBlockLayout));
static_assert(alignof(XAsyncBlock) == alignof(xgr::XAsyncBlockLayout));
static_assert(offsetof(XAsyncBlock, queue) == offsetof(xgr::XAsyncBlockLayout, queue));
static_assert(offsetof(XAsyncBlock, context) == offsetof(xgr::XAsyncBlockLayout, context));
static_assert(offsetof(XAsyncBlock, callback) == offsetof(xgr::XAsyncBlockLayout, callback));
static_assert(offsetof(XAsyncBlock, internal) == offsetof(xgr::XAsyncBlockLayout, internal));
static_assert(sizeof(XSystemAnalyticsInfo) == 144);
static_assert(sizeof(XSystemRuntimeInfo) == 16);
static_assert(sizeof(XSystemDeviceType) == 4);
static_assert(static_cast<unsigned>(XSystemDeviceType::XboxScarlettLockhart) == 6);
static_assert(static_cast<unsigned>(XSystemDeviceType::XboxScarlettAnaconda) == 7);

static_assert(sizeof(XPersistentLocalStorageSpaceInfo) == 32);
static_assert(sizeof(XNetworkingConnectivityHint) == 16);
static_assert(offsetof(XNetworkingConnectivityHint, roaming) == 15);

template<typename Fn>
Fn Slot(void* obj, size_t offset)
{
    return reinterpret_cast<Fn>((*reinterpret_cast<void***>(obj))[offset / sizeof(void*)]);
}

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "SDK ABI check failed at line %d: %s\n", __LINE__, #expr); return false; } } while (0)

bool CheckStorageAndNetworking(HMODULE mod)
{
    using QueryFn = HRESULT(WINAPI*)(const GUID&, const GUID&, void**);
    const auto query = reinterpret_cast<QueryFn>(GetProcAddress(mod, "QueryApiImpl"));
    CHECK(query);
    constexpr GUID plsApi{0xf4faf4d4, 0x2d04, 0x4fce, {0xb3,0xe0,0x47,0x4a,0x71,0x3a,0x3e,0x84}};
    constexpr GUID plsIid{0x41a4e10c, 0x5a7e, 0x41d9, {0x8c,0x37,0x37,0xbd,0xe6,0x2a,0x07,0xd6}};
    constexpr GUID netApi{0x37e56907, 0x2f10, 0x41e8, {0xb7,0x2f,0x36,0xed,0xb1,0x85,0x33,0x1a}};
    constexpr GUID netIid{0xbf2346b2, 0x39af, 0x4658, {0xb5,0xea,0x44,0x71,0x3c,0x7e,0x83,0xb3}};
    void* obj = nullptr;
    CHECK(query(plsApi, plsIid, &obj) == S_OK && obj);
    const auto pathSize = Slot<HRESULT(WINAPI*)(void*, size_t*)>(obj, 0x18);
    const auto path = Slot<HRESULT(WINAPI*)(void*, size_t, char*, size_t*)>(obj, 0x20);
    const auto space = Slot<HRESULT(WINAPI*)(void*, XPersistentLocalStorageSpaceInfo*)>(obj, 0x28);

    // Isolate the directory in this process; never touch existing title data.
    wchar_t tmp[MAX_PATH]{}, unique[MAX_PATH]{};
    CHECK(GetTempPathW(MAX_PATH, tmp) > 0);
    CHECK(GetTempFileNameW(tmp, L"bpx", 0, unique) != 0);
    CHECK(DeleteFileW(unique) && CreateDirectoryW(unique, nullptr));
    struct Cleanup {
        const wchar_t* path;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(path, ec); }
    } cleanup{unique};
    CHECK(SetEnvironmentVariableW(L"TMP", unique));
    CHECK(SetEnvironmentVariableW(L"TEMP", unique));
    size_t size = 0, used = 0;
    CHECK(pathSize(obj, &size) == S_OK && size > 0);
    std::vector<char> buf(size);
    CHECK(path(obj, size - 1, buf.data(), &used) == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));
    CHECK(used == size);
    CHECK(path(obj, size, buf.data(), &used) == S_OK && used == size);
    const auto storage = std::filesystem::path(unique) / L"pc_compat_pls";
    CHECK(std::filesystem::is_directory(storage));
    struct { XPersistentLocalStorageSpaceInfo value; uint64_t guard; } info{{}, 0x12345678abcdefULL};
    CHECK(space(obj, &info.value) == S_OK && info.value.usedBytes == 0);
    {
        std::ofstream f(storage / L"fixture.bin", std::ios::binary);
        f.write("12345678", 8);
        CHECK(f.good());
    }
    CHECK(space(obj, &info.value) == S_OK && info.value.usedBytes == 8);
    CHECK(info.guard == 0x12345678abcdefULL);
    CHECK(info.value.availableFreeBytes == info.value.totalFreeBytes);
    CHECK(info.value.totalBytes == info.value.totalFreeBytes + info.value.usedBytes);
    CHECK(space(obj, nullptr) == E_POINTER);
    CHECK(Slot<ULONG(WINAPI*)(void*)>(obj, 0x10)(obj) == 0);

    obj = nullptr;
    CHECK(query(netApi, netIid, &obj) == S_OK && obj);
    XNetworkingConnectivityHint hint{};
    CHECK(Slot<HRESULT(WINAPI*)(void*, XNetworkingConnectivityHint*)>(obj, 0x78)(obj, &hint) == S_OK);
    CHECK(hint.networkInitialized && !hint.roaming);
    CHECK(Slot<HRESULT(WINAPI*)(void*, void*, const XNetworkingSecurityInformation*)>(
        obj, 0x70)(obj, nullptr, nullptr) == E_NOTIMPL);
    XTaskQueueRegistrationToken token{99};
    const auto callback = +[](void*, const XNetworkingConnectivityHint*) {};
    CHECK(Slot<HRESULT(WINAPI*)(void*, XTaskQueueHandle, void*, XNetworkingConnectivityHintChangedCallback*, XTaskQueueRegistrationToken*)>(
        obj, 0x80)(obj, nullptr, nullptr, callback, &token) == S_OK);
    CHECK(token.token != 0);
    CHECK(Slot<bool(WINAPI*)(void*, XTaskQueueRegistrationToken, bool)>(obj, 0x88)(obj, token, true));
    CHECK(!Slot<bool(WINAPI*)(void*, XTaskQueueRegistrationToken, bool)>(obj, 0x88)(obj, token, true));
    CHECK(Slot<ULONG(WINAPI*)(void*)>(obj, 0x10)(obj) == 0);
    return true;
}

void CALLBACK CountCompletion(XAsyncBlock* block)
{
    static_cast<std::atomic<unsigned>*>(block->context)->fetch_add(1);
}

bool CheckAsyncQueue(HMODULE mod)
{
    using QueryFn = HRESULT(WINAPI*)(const GUID&, const GUID&, void**);
    const auto query = reinterpret_cast<QueryFn>(GetProcAddress(mod, "QueryApiImpl"));
    constexpr GUID asyncIid{0x073b7dcb,0x1fcf,0x4030,{0x94,0xbe,0xe3,0xc9,0xeb,0x62,0x34,0x28}};
    constexpr GUID usersIid{0x01acd177,0x91f9,0x4763,{0xa3,0x8e,0xcc,0xbb,0x55,0xce,0x32,0xe0}};
    void* api = nullptr;
    void* users = nullptr;
    CHECK(query(asyncIid, asyncIid, &api) == S_OK && api);
    CHECK(query(usersIid, usersIid, &users) == S_OK && users);
    const auto create = Slot<HRESULT(WINAPI*)(void*, XTaskQueueDispatchMode, XTaskQueueDispatchMode, XTaskQueueHandle*)>(api, 0x60);
    const auto dispatch = Slot<bool(WINAPI*)(void*, XTaskQueueHandle, XTaskQueuePort, uint32_t)>(api, 0x80);
    const auto close = Slot<void(WINAPI*)(void*, XTaskQueueHandle)>(api, 0x88);
    const auto status = Slot<HRESULT(WINAPI*)(void*, XAsyncBlock*, bool)>(api, 0x18);
    const auto add = Slot<HRESULT(WINAPI*)(void*, XUserAddOptions, XAsyncBlock*)>(users, 0x38);
    const auto result = Slot<HRESULT(WINAPI*)(void*, XAsyncBlock*, XUserHandle*)>(users, 0x40);
    XTaskQueueHandle queue{};
    CHECK(create(api, XTaskQueueDispatchMode::Manual, XTaskQueueDispatchMode::Manual, &queue) == S_OK);
    std::atomic<unsigned> callbacks{0};
    XAsyncBlock block{};
    block.queue = queue;
    block.context = &callbacks;
    block.callback = &CountCompletion;
    CHECK(add(users, static_cast<XUserAddOptions>(0), &block) == S_OK);
    CHECK(status(api, &block, false) == S_OK);
    CHECK(callbacks.load() == 0);
    CHECK(dispatch(api, queue, XTaskQueuePort::Completion, 1000));
    CHECK(callbacks.load() == 1);
    CHECK(!dispatch(api, queue, XTaskQueuePort::Completion, 0));
    XUserHandle user{};
    CHECK(result(users, &block, &user) == S_OK && user);
    // Completion must also establish native XAsync status without a callback.
    XAsyncBlock pollOnly{};
    pollOnly.queue = queue;
    CHECK(add(users, static_cast<XUserAddOptions>(0), &pollOnly) == S_OK);
    CHECK(status(api, &pollOnly, false) == S_OK);
    CHECK(result(users, &pollOnly, &user) == S_OK);
    close(api, queue);
    CHECK(Slot<ULONG(WINAPI*)(void*)>(users, 0x10)(users) == 0);
    Slot<ULONG(WINAPI*)(void*)>(api, 0x10)(api);
    return true;
}

int main()
{
    wchar_t path[MAX_PATH]{};
    if (!GetFullPathNameW(L"xgameruntime.dll", MAX_PATH, path, nullptr)) return 1;
    HMODULE mod = LoadLibraryW(path);
    if (!mod) return 2;
    wchar_t actual[MAX_PATH]{};
    if (!GetModuleFileNameW(mod, actual, MAX_PATH) || _wcsicmp(actual, path) != 0) return 3;
    // First seven are native runtime exports; the remaining three are host extensions.
    constexpr std::array names{
        "DllCanUnloadNow", "InitializeApiImpl", "InitializeApiImplEx",
        "InitializeApiImplEx2", "QueryApiImpl", "UninitializeApiImpl",
        "XErrorReport", "XSystemGetAnalyticsInfo", "XSystemGetDeviceType",
        "XSystemGetRuntimeInfo"
    };
    for (size_t i = 0; i < names.size(); ++i) {
        auto byName = GetProcAddress(mod, names[i]);
        auto byOrdinal = GetProcAddress(mod, MAKEINTRESOURCEA(static_cast<WORD>(i + 1)));
        if (!byName || byName != byOrdinal) {
            std::fprintf(stderr, "Export mismatch: %s @%zu\n", names[i], i + 1);
            return 4;
        }
    }
    const auto getDevice = reinterpret_cast<decltype(&XSystemGetDeviceType)>(GetProcAddress(mod, names[8]));
    const auto getAnalytics = reinterpret_cast<decltype(&XSystemGetAnalyticsInfo)>(GetProcAddress(mod, names[7]));
    const auto getRuntime = reinterpret_cast<decltype(&XSystemGetRuntimeInfo)>(GetProcAddress(mod, names[9]));
    const auto device = getDevice();
    if (device != XSystemDeviceType::XboxScarlettAnaconda &&
        device != XSystemDeviceType::XboxScarlettLockhart) return 5;
    const auto analytics = getAnalytics();
    if (!analytics.osVersion.major || !analytics.hostingOsVersion.major ||
        !std::memchr(analytics.family, 0, sizeof(analytics.family)) ||
        !std::memchr(analytics.form, 0, sizeof(analytics.form))) return 6;
    const auto runtime = getRuntime();
    if (!runtime.runtimeVersion.major || !runtime.availableVersion.major) return 7;
    if (!CheckStorageAndNetworking(mod)) return 8;
    if (!CheckAsyncQueue(mod)) return 9;
    FreeLibrary(mod);
    std::puts("[PASS] XGameRuntime GDKX SDK layouts, exports and typed XSystem calls");
    return 0;
}
