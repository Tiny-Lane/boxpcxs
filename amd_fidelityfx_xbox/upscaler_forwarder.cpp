#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>

#include "ffx_xbox_abi.h"

namespace {

struct LoaderApi {
    HMODULE module = nullptr;
    PfnFfxConfigure configure = nullptr;
    PfnFfxCreateContext createContext = nullptr;
    PfnFfxDestroyContext destroyContext = nullptr;
    PfnFfxDispatch dispatch = nullptr;
    PfnFfxQuery query = nullptr;
};

std::mutex g_loaderMutex;
LoaderApi g_loaderApi{};
HMODULE g_ownedLoaderModule = nullptr;
std::atomic<bool> g_loaderReady{false};

bool BuildSiblingLoaderPath(wchar_t* outBuf, size_t outCap) noexcept
{
    if (!outBuf || outCap == 0u) {
        return false;
    }
    HMODULE self = nullptr;
    if (!::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&BuildSiblingLoaderPath),
            &self) || !self) {
        return false;
    }
    const DWORD len = ::GetModuleFileNameW(self, outBuf, static_cast<DWORD>(outCap));
    if (len == 0u || len >= outCap) {
        return false;
    }
    size_t dirLen = 0u;
    for (size_t i = len; i > 0u; --i) {
        const wchar_t ch = outBuf[i - 1u];
        if (ch == L'\\' || ch == L'/') {
            dirLen = i;
            break;
        }
    }
    if (dirLen == 0u) {
        return false;
    }
    constexpr wchar_t kLoaderDll[] = L"amd_fidelityfx_loader_xbox.dll";
    constexpr size_t kLoaderLen = ARRAYSIZE(kLoaderDll); // includes null terminator
    if (dirLen + kLoaderLen > outCap) {
        return false;
    }
    std::memcpy(outBuf + dirLen, kLoaderDll, kLoaderLen * sizeof(wchar_t));
    return true;
}

const LoaderApi* EnsureLoaderApi() noexcept
{
    if (g_loaderReady.load(std::memory_order_acquire)) {
        return &g_loaderApi;
    }

    std::lock_guard<std::mutex> lock(g_loaderMutex);
    if (g_loaderReady.load(std::memory_order_relaxed)) {
        return &g_loaderApi;
    }

    HMODULE mod = ::GetModuleHandleW(L"amd_fidelityfx_loader_xbox.dll");
    bool loadedByUs = false;
    if (!mod) {
        wchar_t candidate[1024]{};
        if (BuildSiblingLoaderPath(candidate, ARRAYSIZE(candidate))) {
            mod = ::LoadLibraryExW(candidate, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            loadedByUs = (mod != nullptr);
        }
    }
    if (!mod) {
        mod = ::LoadLibraryW(L"amd_fidelityfx_loader_xbox.dll");
        loadedByUs = (mod != nullptr);
    }
    if (!mod) {
        return nullptr;
    }

    LoaderApi api{};
    api.module = mod;
    api.configure = reinterpret_cast<PfnFfxConfigure>(::GetProcAddress(mod, "ffxConfigure"));
    api.createContext = reinterpret_cast<PfnFfxCreateContext>(::GetProcAddress(mod, "ffxCreateContext"));
    api.destroyContext = reinterpret_cast<PfnFfxDestroyContext>(::GetProcAddress(mod, "ffxDestroyContext"));
    api.dispatch = reinterpret_cast<PfnFfxDispatch>(::GetProcAddress(mod, "ffxDispatch"));
    api.query = reinterpret_cast<PfnFfxQuery>(::GetProcAddress(mod, "ffxQuery"));
    if (!api.configure || !api.createContext || !api.destroyContext || !api.dispatch || !api.query) {
        if (loadedByUs) {
            ::FreeLibrary(mod);
        }
        return nullptr;
    }

    g_loaderApi = api;
    if (loadedByUs) {
        g_ownedLoaderModule = mod;
    }
    g_loaderReady.store(true, std::memory_order_release);
    return &g_loaderApi;
}

} // namespace

extern "C" {

ffxReturnCode_t ffxConfigure(ffxContext* context, const ffxConfigureDescHeader* desc)
{
    const LoaderApi* api = EnsureLoaderApi();
    return api ? api->configure(context, desc) : FFX_API_RETURN_NO_PROVIDER;
}

ffxReturnCode_t ffxCreateContext(
    ffxContext* context,
    ffxCreateContextDescHeader* desc,
    const ffxAllocationCallbacks* memCb)
{
    const LoaderApi* api = EnsureLoaderApi();
    return api ? api->createContext(context, desc, memCb) : FFX_API_RETURN_NO_PROVIDER;
}

ffxReturnCode_t ffxDestroyContext(ffxContext* context, const ffxAllocationCallbacks* memCb)
{
    const LoaderApi* api = EnsureLoaderApi();
    return api ? api->destroyContext(context, memCb) : FFX_API_RETURN_NO_PROVIDER;
}

ffxReturnCode_t ffxDispatch(ffxContext* context, const ffxDispatchDescHeader* desc)
{
    const LoaderApi* api = EnsureLoaderApi();
    return api ? api->dispatch(context, desc) : FFX_API_RETURN_NO_PROVIDER;
}

ffxReturnCode_t ffxQuery(ffxContext* context, ffxQueryDescHeader* desc)
{
    const LoaderApi* api = EnsureLoaderApi();
    return api ? api->query(context, desc) : FFX_API_RETURN_NO_PROVIDER;
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        ::DisableThreadLibraryCalls(instance);
    } else if (reason == DLL_PROCESS_DETACH && reserved == nullptr) {
        if (g_ownedLoaderModule != nullptr) {
            ::FreeLibrary(g_ownedLoaderModule);
            g_ownedLoaderModule = nullptr;
            g_loaderReady.store(false, std::memory_order_release);
        }
    }
    return TRUE;
}

