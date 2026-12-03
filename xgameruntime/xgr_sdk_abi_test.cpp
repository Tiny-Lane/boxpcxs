// Independent GDKX consumer: compile SDK declarations and load the built DLL.
#include "xgr_internal.h"
#include <XAsync.h>
#include <XSystem.h>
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
    FreeLibrary(mod);
    std::puts("[PASS] XGameRuntime GDKX SDK layouts, exports and typed XSystem calls");
    return 0;
}
