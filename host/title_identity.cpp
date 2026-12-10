#include "title_identity.h"
#include "../common/iat_patch.h"
#include "../common/runtime_context.h"
#include <algorithm>
#include <cstring>
#include <cwchar>
#include <cstdio>
#include <string>

namespace boxpcxs::host {
namespace {
struct Identity {
    TitleMapping* title = nullptr;
    std::wstring commandW;
    std::string pathA, commandA;
};
// Like TitleMapping, identity strings must outlive CRT/TLS detach.
Identity* state = nullptr;

HMODULE WINAPI TitleModuleW(LPCWSTR name)
{
    return name ? GetModuleHandleW(name) : state->title->Query();
}
HMODULE WINAPI TitleModuleA(LPCSTR name)
{
    return name ? GetModuleHandleA(name) : state->title->Query();
}
DWORD WINAPI TitleFileW(HMODULE module, LPWSTR buffer, DWORD capacity)
{
    if (module && module != state->title->Query())
        return GetModuleFileNameW(module, buffer, capacity);
    if (!buffer || !capacity) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    return state->title->QueryPath(buffer, capacity);
}
DWORD WINAPI TitleFileA(HMODULE module, LPSTR buffer, DWORD capacity)
{
    if (module && module != state->title->Query())
        return GetModuleFileNameA(module, buffer, capacity);
    if (!buffer || !capacity) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    const auto& pathA = state->pathA;
    const size_t count = (std::min)(pathA.size(), size_t(capacity - 1));
    std::memcpy(buffer, pathA.data(), count);
    buffer[count] = 0;
    if (count != pathA.size()) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return capacity;
    }
    SetLastError(ERROR_SUCCESS);
    return static_cast<DWORD>(count);
}
LPWSTR WINAPI TitleCommandW() { return state->commandW.data(); }
LPSTR WINAPI TitleCommandA() { return state->commandA.data(); }

bool IsIdentityLibrary(const char* name) noexcept
{
    return _stricmp(name, "kernel32.dll") == 0 ||
        _stricmp(name, "kernelbase.dll") == 0 ||
        _strnicmp(name, "api-ms-win-core-libraryloader-", 30) == 0 ||
        _strnicmp(name, "api-ms-win-core-processenvironment-", sizeof("api-ms-win-core-processenvironment-") - 1) == 0;
}
FARPROC Replacement(const char* name) noexcept
{
    if (!std::strcmp(name, "GetModuleHandleW")) return reinterpret_cast<FARPROC>(&TitleModuleW);
    if (!std::strcmp(name, "GetModuleHandleA")) return reinterpret_cast<FARPROC>(&TitleModuleA);
    if (!std::strcmp(name, "GetModuleFileNameW")) return reinterpret_cast<FARPROC>(&TitleFileW);
    if (!std::strcmp(name, "GetModuleFileNameA")) return reinterpret_cast<FARPROC>(&TitleFileA);
    if (!std::strcmp(name, "GetCommandLineW")) return reinterpret_cast<FARPROC>(&TitleCommandW);
    if (!std::strcmp(name, "GetCommandLineA")) return reinterpret_cast<FARPROC>(&TitleCommandA);
    return nullptr;
}

bool ToAnsi(const std::wstring& wide, std::string& ansi)
{
    const int length = WideCharToMultiByte(CP_ACP, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (length <= 0) return false;
    ansi.resize(static_cast<size_t>(length));
    if (!WideCharToMultiByte(CP_ACP, 0, wide.c_str(), -1, ansi.data(), length, nullptr, nullptr)) return false;
    ansi.pop_back();
    return true;
}
}

HRESULT BindTitleIdentityImports(TitleMapping& mapping, TitleArguments arguments) noexcept
try
{
    const HMODULE module = mapping.Query();
    if (!module || state) return E_UNEXPECTED;
    state = new Identity;
    state->title = &mapping;
    state->commandW = QuoteWindowsArgument(mapping.originalPath);
    for (const auto* argument : arguments) {
        state->commandW.append(L" ").append(QuoteWindowsArgument(argument));
    }
    if (!ToAnsi(mapping.originalPath, state->pathA) || !ToAnsi(state->commandW, state->commandA)) return E_FAIL;

    size_t bound = 0;
    const HRESULT result = pc_compat::iat_patch::WalkModuleImports(module, IsIdentityLibrary,
        [&](const char*, const char* fn, void** slot) noexcept -> HRESULT {
            const auto target = Replacement(fn);
            if (!target) return S_OK;
            DWORD protection = 0;
            if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection))
                return HRESULT_FROM_WIN32(GetLastError());
            *slot = reinterpret_cast<void*>(target);
            DWORD ignored = 0;
            if (!VirtualProtect(slot, sizeof(*slot), protection, &ignored))
                return HRESULT_FROM_WIN32(GetLastError());
            ++bound;
            return S_OK;
        });
    if (SUCCEEDED(result)) {
        std::printf("HOST_TITLE_IDENTITY imports=%zu\n", bound);
        std::fflush(stdout);
    }
    return result;
}
catch (...) { return E_FAIL; }
}
