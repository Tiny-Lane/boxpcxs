// Independent GDKX consumer: compile SDK declarations and load the built DLL.
#include "xgr_internal.h"
#include "../common/win32_file_path.h"
#include <XAsync.h>
#include <XSystem.h>
#include <XPersistentLocalStorage.h>
#include <XNetworking.h>
#include <XUser.h>
#include <XPackage.h>
#include <algorithm>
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
    const auto local = std::filesystem::path(unique) / L"local";
    const auto transient = std::filesystem::path(unique) / L"transient";
    const auto legacy = transient / L"pc_compat_pls";
    CHECK(std::filesystem::create_directories(legacy));
    std::ofstream(legacy / L"old.bin", std::ios::binary) << "old";
    CHECK(SetEnvironmentVariableW(L"LOCALAPPDATA", local.c_str()));
    CHECK(SetEnvironmentVariableW(L"TEMP", transient.c_str()));
    CHECK(SetEnvironmentVariableW(L"TMP", transient.c_str()));
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_PLS_DIR", nullptr));
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_PACKAGE_ID", L"SDK_TEST"));
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_LEGACY_STORAGE_ROOT", transient.c_str()));
    size_t size = 0, used = 0;
    CHECK(pathSize(obj, &size) == S_OK && size > 0);
    std::vector<char> buf(size);
    CHECK(path(obj, size - 1, buf.data(), &used) == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));
    CHECK(used == size);
    CHECK(path(obj, size, buf.data(), &used) == S_OK && used == size);
    const auto storage = local / L"BoxPCXS" / L"SDK_TEST" / L"pls";
    CHECK(std::filesystem::is_directory(storage));
    CHECK(std::filesystem::is_regular_file(storage / L"old.bin"));
    CHECK(std::filesystem::is_regular_file(legacy / L"old.bin"));
    CHECK(std::filesystem::remove(legacy / L"old.bin"));
    struct { XPersistentLocalStorageSpaceInfo value; uint64_t guard; } info{{}, 0x12345678abcdefULL};
    CHECK(space(obj, &info.value) == S_OK && info.value.usedBytes == 3);
    {
        std::ofstream f(storage / L"fixture.bin", std::ios::binary);
        f.write("12345678", 8);
        CHECK(f.good());
    }
    CHECK(space(obj, &info.value) == S_OK && info.value.usedBytes == 11);
    CHECK(info.guard == 0x12345678abcdefULL);
    CHECK(info.value.availableFreeBytes == info.value.totalFreeBytes);
    CHECK(info.value.totalBytes == info.value.totalFreeBytes + info.value.usedBytes);
    // The same PLS object still resolves a new override and reports its usage.
    const auto overridePath = std::filesystem::path(unique) / L"override";
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_PLS_DIR", overridePath.c_str()));
    CHECK(space(obj, &info.value) == S_OK && info.value.usedBytes == 0);
    CHECK(std::filesystem::is_directory(overridePath));
    CHECK(pathSize(obj, &size) == S_OK);
    buf.resize(size);
    CHECK(path(obj, size, buf.data(), &used) == S_OK && used == size);
    CHECK(std::filesystem::path(std::u8string(
        reinterpret_cast<const char8_t*>(buf.data()), size - 1)) == overridePath);
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_PLS_DIR", nullptr));
    CHECK(space(obj, &info.value) == S_OK && info.value.usedBytes == 11);
    // Moves and deletes through the exported host path must update the live usage.
    const auto fixture = storage / L"fixture.bin";
    const auto moved = transient / L"fixture.bin";
    std::filesystem::rename(fixture, moved);
    CHECK(space(obj, &info.value) == S_OK && info.value.usedBytes == 3);
    std::filesystem::rename(moved, fixture);
    CHECK(space(obj, &info.value) == S_OK && info.value.usedBytes == 11);
    CHECK(std::filesystem::remove(fixture));
    CHECK(space(obj, &info.value) == S_OK && info.value.usedBytes == 3);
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
    const auto resultSize = Slot<HRESULT(WINAPI*)(void*, XAsyncBlock*, size_t*)>(api, 0x20);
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

    // SDK 261000 callers pass the real buffer size to slot 0x90.
    const auto picture = Slot<HRESULT(WINAPI*)(void*, XUserHandle, XUserGamerPictureSize, XAsyncBlock*)>(users, 0x80);
    const auto pictureSize = Slot<HRESULT(WINAPI*)(void*, XAsyncBlock*, size_t*)>(users, 0x88);
    const auto pictureResult = Slot<HRESULT(WINAPI*)(void*, XAsyncBlock*, size_t, void*, size_t*)>(users, 0x90);
    XAsyncBlock image{};
    image.queue = queue;
    CHECK(picture(users, user, XUserGamerPictureSize::Small, &image) == S_OK);
    size_t bytes = 17;
    CHECK(resultSize(api, &image, &bytes) == E_PENDING);
    CHECK(pictureSize(users, &image, &bytes) == E_PENDING && bytes == 0);
    CHECK(dispatch(api, queue, XTaskQueuePort::Work, 1000));
    CHECK(resultSize(api, &image, &bytes) == S_OK && bytes >= 33);
    size_t pictureBytes = 0;
    CHECK(pictureSize(users, &image, &pictureBytes) == S_OK && pictureBytes == bytes);
    std::vector<unsigned char> imageBytes(bytes + 1, 0xcc);
    size_t used = 1;
    CHECK(pictureResult(users, &image, bytes - 1, imageBytes.data(), &used) ==
          HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));
    CHECK(used == 0 && imageBytes.front() == 0xcc);
    CHECK(pictureResult(users, &image, bytes, imageBytes.data(), &used) == S_OK && used == bytes);
    constexpr std::array<unsigned char, 8> pngSignature{0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    CHECK(std::equal(pngSignature.begin(), pngSignature.end(), imageBytes.begin()));
    CHECK(!std::memcmp(imageBytes.data() + 12, "IHDR", 4));
    CHECK(imageBytes[19] == 32 && imageBytes[23] == 32 && imageBytes.back() == 0xcc);
    CHECK(pictureResult(users, &image, bytes, imageBytes.data(), &used) == E_INVALIDARG);
    close(api, queue);
    CHECK(Slot<ULONG(WINAPI*)(void*)>(users, 0x10)(users) == 0);
    Slot<ULONG(WINAPI*)(void*)>(api, 0x10)(api);
    return true;
}

bool CheckPackage(HMODULE mod)
{
    using QueryFn = HRESULT(WINAPI*)(const GUID&, const GUID&, void**);
    const auto query = reinterpret_cast<QueryFn>(GetProcAddress(mod, "QueryApiImpl"));
    constexpr GUID packageApi{0xaf406016,0xe850,0x4aa8,{0xa8,0x8d,0x2f,0x3d,0xcb,0x9d,0xac,0x7e}};
    void* obj = nullptr;
    CHECK(query(packageApi, xgr::kIidPackage, &obj) == S_OK && obj);
    const auto packaged = Slot<bool(WINAPI*)(void*)>(obj, 0x20);
    const auto packageId = Slot<HRESULT(WINAPI*)(void*, size_t, char*)>(obj, 0x18);
    const auto find = Slot<HRESULT(WINAPI*)(void*, const char*, uint32_t, XPackageChunkSelector*,
                                          XPackageChunkAvailability*)>(obj, 0x60);
    const auto mount = Slot<HRESULT(WINAPI*)(void*, const char*, XAsyncBlock*)>(obj, 0x128);
    const auto result = Slot<HRESULT(WINAPI*)(void*, XAsyncBlock*, XPackageMountHandle*)>(obj, 0x130);
    const auto pathSize = Slot<HRESULT(WINAPI*)(void*, XPackageMountHandle, size_t*)>(obj, 0xC0);
    const auto path = Slot<HRESULT(WINAPI*)(void*, XPackageMountHandle, size_t, char*)>(obj, 0xC8);
    const auto close = Slot<void(WINAPI*)(void*, XPackageMountHandle)>(obj, 0xD0);
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_PACKAGE_ROOT", nullptr));
    CHECK(!packaged(obj));
    const auto root = std::filesystem::current_path();
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_PACKAGE_ROOT", root.c_str()));
    char id[XPACKAGE_IDENTIFIER_MAX_LENGTH]{};

    // Exercise the SDK capacity including NUL and re-read each edit on the same object.
    const std::wstring maxId(sizeof(id) - 1, L'A');
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_PACKAGE_ID", maxId.c_str()));
    CHECK(packaged(obj));
    std::fill_n(id, sizeof(id), '*');
    CHECK(packageId(obj, sizeof(id) - 1, id) == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));
    CHECK(id[0] == '*');
    CHECK(packageId(obj, sizeof(id), id) == S_OK);
    CHECK(id[sizeof(id) - 1] == '\0' && std::string_view(id) == std::string(maxId.size(), 'A'));
    const std::wstring oversizedId(sizeof(id), L'A');
    const wchar_t* invalidIds[]{oversizedId.c_str(), L"invalid.id", L"cOm1", L"", nullptr};
    for (const auto* invalidId : invalidIds) {
        CHECK(SetEnvironmentVariableW(L"PC_COMPAT_PACKAGE_ID", invalidId));
        CHECK(!packaged(obj));
        CHECK(packageId(obj, sizeof(id), id) == HRESULT_FROM_WIN32(APPMODEL_ERROR_NO_PACKAGE));
        CHECK(id[0] == 'A');
    }
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_PACKAGE_ID", L"SDK_TEST"));
    CHECK(packaged(obj));
    CHECK(packageId(obj, 3, id) == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));
    CHECK(packageId(obj, sizeof(id), id) == S_OK && std::string_view(id) == "SDK_TEST");
    XPackageChunkSelector selector{};
    selector.type = XPackageChunkSelectorType::Chunk;
    XPackageChunkAvailability availability{};
    CHECK(find(obj, "missing", 1, &selector, &availability) == HRESULT_FROM_WIN32(ERROR_NOT_FOUND));
    CHECK(availability == XPackageChunkAvailability::Unavailable);
    CHECK(find(obj, "sdk_test", 1, &selector, &availability) == S_OK);
    CHECK(availability == XPackageChunkAvailability::Ready);
    const auto checkMountPath = [&](const std::filesystem::path& expectedRoot) {
        XAsyncBlock async{};
        XPackageMountHandle handle{};
        CHECK(mount(obj, id, &async) == S_OK);
        CHECK(result(obj, &async, &handle) == S_OK && handle);
        const auto expected = expectedRoot.u8string();
        size_t bytes = 0;
        CHECK(pathSize(obj, handle, &bytes) == S_OK && bytes == expected.size() + 1);
        std::u8string buffer(bytes, u8'\0');
        CHECK(path(obj, handle, bytes - 1, reinterpret_cast<char*>(buffer.data())) ==
              HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));
        CHECK(path(obj, handle, bytes, reinterpret_cast<char*>(buffer.data())) == S_OK);
        buffer.resize(bytes - 1);
        CHECK(buffer == expected);
        close(obj, handle);
        CHECK(pathSize(obj, handle, &bytes) == E_HANDLE);
        return true;
    };
    CHECK(checkMountPath(root));

    // Probe an ordinary Win32 spelling beyond MAX_PATH before returning it in UTF-8.
    // All fixture IO and cleanup use the extended path, never the caller's package.
    wchar_t unique[MAX_PATH]{};
    CHECK(GetTempFileNameW(root.c_str(), L"pkg", 0, unique));
    CHECK(DeleteFileW(unique) && CreateDirectoryW(unique, nullptr));
    std::error_code ec;
    const auto ioBase = pc_compat::ExtendedWin32FilePath(unique, ec);
    CHECK(!ec);
    struct PackageFixtureCleanup {
        const std::filesystem::path& path;
        ~PackageFixtureCleanup() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    } cleanup{ioBase};
    const auto longRoot = std::filesystem::path(unique) / std::wstring(100, L'a') /
        std::wstring(100, L'b') / std::wstring(100, L'\u5bb9');
    CHECK(longRoot.native().size() >= MAX_PATH);
    const auto ioRoot = pc_compat::ExtendedWin32FilePath(longRoot, ec);
    CHECK(!ec && std::filesystem::create_directories(ioRoot, ec) && !ec);
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_PACKAGE_ROOT", longRoot.c_str()));
    CHECK(packaged(obj));
    CHECK(checkMountPath(longRoot));
    CHECK(SetEnvironmentVariableW(L"PC_COMPAT_PACKAGE_ROOT", root.c_str()));
    CHECK(checkMountPath(root));
    CHECK(Slot<ULONG(WINAPI*)(void*)>(obj, 0x10)(obj) == 0);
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
    if (!CheckPackage(mod)) return 10;
    FreeLibrary(mod);
    std::puts("[PASS] XGameRuntime GDKX SDK layouts, exports and typed XSystem calls");
    return 0;
}
