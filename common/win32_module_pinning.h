#pragma once

#include <windows.h>

#include <cstddef>
#include <cstring>

namespace pc_compat {

[[nodiscard]] inline bool PinModuleContainingAddress(const void* address) noexcept
{
    HMODULE pinned = nullptr;
    return ::GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(address), &pinned) != FALSE;
}

// Loads a System32 module by suffix (including the leading backslash and the
// null terminator) via LOAD_LIBRARY_SEARCH_SYSTEM32 and pins it so it cannot
// be unloaded. Dynamic loading only; no static import is introduced.
[[nodiscard]] inline HRESULT LoadPinnedSystem32Module(
    const wchar_t* suffix,
    size_t suffixCharsWithNull,
    HMODULE& outModule) noexcept
{
    outModule = nullptr;
    wchar_t path[MAX_PATH]{};
    const UINT dirLen = ::GetSystemDirectoryW(path, MAX_PATH);
    if (dirLen == 0u || dirLen + suffixCharsWithNull > MAX_PATH) {
        return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
    }
    std::memcpy(path + dirLen, suffix, suffixCharsWithNull * sizeof(wchar_t));
    HMODULE loaded = ::LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!loaded) {
        return HRESULT_FROM_WIN32(::GetLastError());
    }
    HMODULE pinned = nullptr;
    if (!::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(loaded),
            &pinned)) {
        const HRESULT hr = HRESULT_FROM_WIN32(::GetLastError());
        ::FreeLibrary(loaded);
        return hr;
    }
    ::FreeLibrary(loaded);
    outModule = pinned;
    return S_OK;
}

} // namespace pc_compat
