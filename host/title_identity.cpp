#include "title_identity.h"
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
}

HRESULT BindTitleIdentityImports(TitleMapping& mapping) noexcept
try
{
    const auto image = pc_compat::runtime_context::QueryImageRange(mapping.Query());
    if (!image || state) return E_UNEXPECTED;
    state = new Identity;
    state->title = &mapping;
    auto& pathA = state->pathA;
    const auto& path = mapping.originalPath;
    const int count = WideCharToMultiByte(CP_ACP, 0, path.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (count <= 0) return E_FAIL;
    pathA.resize(static_cast<size_t>(count));
    if (!WideCharToMultiByte(CP_ACP, 0, path.c_str(), -1, pathA.data(), count, nullptr, nullptr))
        return E_FAIL;
    pathA.pop_back();
    state->commandW = L"\"" + path + L"\"";
    state->commandA = "\"" + pathA + "\"";

    const auto* base = reinterpret_cast<const uint8_t*>(image.base);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT) return S_OK;
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    const auto fits = [&](uint64_t rva, size_t bytes) {
        return rva <= image.size && bytes <= image.size - static_cast<size_t>(rva);
    };
    const auto stringAt = [&](uint64_t rva) -> const char* {
        if (!fits(rva, 1)) return nullptr;
        const auto* str = reinterpret_cast<const char*>(base + rva);
        return std::memchr(str, 0, image.size - static_cast<size_t>(rva)) ? str : nullptr;
    };
    if (!dir.VirtualAddress && !dir.Size) return S_OK;
    if (!fits(dir.VirtualAddress, dir.Size)) return E_INVALIDARG;
    const auto* descriptors = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
    size_t bound = 0;
    for (size_t d = 0; d < dir.Size / sizeof(*descriptors); ++d) {
        const auto& desc = descriptors[d];
        if (!desc.Name) {
            std::printf("HOST_TITLE_IDENTITY imports=%zu\n", bound);
            std::fflush(stdout);
            return S_OK;
        }
        const auto* name = stringAt(desc.Name);
        if (!name) return E_INVALIDARG;
        if (!IsIdentityLibrary(name)) continue;
        // A bound IAT cannot serve as its own lookup-name table.
        if (!desc.OriginalFirstThunk || !desc.FirstThunk) continue;
        for (size_t i = 0;; ++i) {
            const uint64_t lookup = uint64_t(desc.OriginalFirstThunk) + i * sizeof(IMAGE_THUNK_DATA64);
            const uint64_t slotRva = uint64_t(desc.FirstThunk) + i * sizeof(IMAGE_THUNK_DATA64);
            if (!fits(lookup, sizeof(IMAGE_THUNK_DATA64)) || !fits(slotRva, sizeof(IMAGE_THUNK_DATA64)))
                return E_INVALIDARG;
            const auto* thunk = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + lookup);
            const auto entry = thunk->u1.AddressOfData;
            if (!entry) break;
            if (IMAGE_SNAP_BY_ORDINAL64(entry)) continue;
            if (!fits(entry, sizeof(WORD) + 1)) return E_INVALIDARG;
            const auto* fn = stringAt(entry + sizeof(WORD));
            if (!fn) return E_INVALIDARG;
            const auto target = Replacement(fn);
            if (!target) continue;
            auto* slot = reinterpret_cast<ULONGLONG*>(image.base + slotRva);
            DWORD protection = 0;
            if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection))
                return HRESULT_FROM_WIN32(GetLastError());
            *slot = reinterpret_cast<ULONGLONG>(target);
            DWORD ignored = 0;
            if (!VirtualProtect(slot, sizeof(*slot), protection, &ignored))
                return HRESULT_FROM_WIN32(GetLastError());
            ++bound;
        }
    }
    return E_INVALIDARG; // Import directory must include its terminator.
}
catch (...) { return E_FAIL; }
}
