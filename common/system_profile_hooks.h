#pragma once

#include "pc_compat_config.h"
#include "runtime_context.h"
#include "../debug_trace.h"

#include <iterator>

namespace pc_compat::system_profile {
namespace {

constexpr wchar_t kOemSubKey[] = L"Software\\Microsoft\\Windows NT\\CurrentVersion\\OEM";
constexpr wchar_t kConsoleModeValue[] = L"ConsoleMode";

using RegOpenKeyWFn = LSTATUS(WINAPI*)(HKEY, LPCWSTR, PHKEY);
using RegOpenKeyExWFn = LSTATUS(WINAPI*)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY);
using RegQueryValueExWFn = LSTATUS(WINAPI*)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
using RegCloseKeyFn = LSTATUS(WINAPI*)(HKEY);
using GlobalMemoryStatusExFn = BOOL(WINAPI*)(LPMEMORYSTATUSEX);
constexpr std::uintptr_t kVirtualOemKeyTag = 0x5847524F454D0001ULL;
inline HKEY VirtualOemKeyHandle() noexcept
{
    return reinterpret_cast<HKEY>(kVirtualOemKeyTag);
}

RegOpenKeyWFn g_origRegOpenKeyW = nullptr;
RegOpenKeyExWFn g_origRegOpenKeyExW = nullptr;
RegQueryValueExWFn g_origRegQueryValueExW = nullptr;
RegCloseKeyFn g_origRegCloseKey = nullptr;
GlobalMemoryStatusExFn g_origGlobalMemoryStatusEx = nullptr;
struct IatSlotRecord {
    void** slot;
    void* original;
    void* replacement;
};
constexpr std::size_t kMaxHookedSlots = 64;
IatSlotRecord g_hookedSlots[kMaxHookedSlots]{};
std::size_t g_hookedSlotCount = 0;

bool EnvironmentFlagEnabled(const wchar_t* name) noexcept
{
    wchar_t value[8]{};
    const DWORD count = GetEnvironmentVariableW(name, value, static_cast<DWORD>(std::size(value)));
    if (count == 0 || count >= std::size(value)) {
        return false;
    }
    const std::wstring_view text(value, count);
    return text == L"1" || detail::EqualsIgnoreCaseWide(text, L"true") ||
           detail::EqualsIgnoreCaseWide(text, L"yes") || detail::EqualsIgnoreCaseWide(text, L"on");
}

bool ProfileHooksQuiet() noexcept
{
    return EnvironmentFlagEnabled(L"PC_COMPAT_XGR_QUIET");
}

LSTATUS WINAPI HookedRegOpenKeyW(HKEY hKey, LPCWSTR lpSubKey, PHKEY phkResult)
{
    if (hKey == HKEY_LOCAL_MACHINE && lpSubKey && phkResult &&
        detail::EqualsIgnoreCaseWide(lpSubKey, kOemSubKey)) {
        *phkResult = VirtualOemKeyHandle();
        return ERROR_SUCCESS;
    }
    return g_origRegOpenKeyW ? g_origRegOpenKeyW(hKey, lpSubKey, phkResult) : ERROR_FILE_NOT_FOUND;
}

LSTATUS WINAPI HookedRegOpenKeyExW(HKEY hKey, LPCWSTR lpSubKey, DWORD ulOptions,
                                   REGSAM samDesired, PHKEY phkResult)
{
    if (hKey == HKEY_LOCAL_MACHINE && lpSubKey && phkResult &&
        detail::EqualsIgnoreCaseWide(lpSubKey, kOemSubKey)) {
        *phkResult = VirtualOemKeyHandle();
        return ERROR_SUCCESS;
    }
    return g_origRegOpenKeyExW
               ? g_origRegOpenKeyExW(hKey, lpSubKey, ulOptions, samDesired, phkResult)
               : ERROR_FILE_NOT_FOUND;
}

LSTATUS WINAPI HookedRegQueryValueExW(HKEY hKey, LPCWSTR lpValueName, LPDWORD lpReserved,
                                      LPDWORD lpType, LPBYTE lpData, LPDWORD lpcbData)
{
    if (hKey == VirtualOemKeyHandle()) {
        if (lpValueName && detail::EqualsIgnoreCaseWide(lpValueName, kConsoleModeValue)) {
            const pc_compat::ConsoleHardwareSpecs specs = pc_compat::GetActiveConsoleHardwareSpecs();
            const DWORD modeValue = static_cast<DWORD>(specs.consoleModeRegValue);
            if (lpType) {
                *lpType = REG_DWORD;
            }
            if (!lpcbData) {
                return ERROR_INVALID_PARAMETER;
            }
            if (!lpData) {
                *lpcbData = sizeof(DWORD);
                return ERROR_SUCCESS;
            }
            if (*lpcbData < sizeof(DWORD)) {
                *lpcbData = sizeof(DWORD);
                return ERROR_MORE_DATA;
            }
            std::memcpy(lpData, &modeValue, sizeof(DWORD));
            *lpcbData = sizeof(DWORD);
            if (!ProfileHooksQuiet()) {
                static volatile LONG s_hits = 0;
                if (InterlockedIncrement(&s_hits) <= 8) {
                    pc_compat::Trace("[pc_compat][console_profile] ConsoleMode query -> profile=%s (%s) reg=0x%lX deviceType=%u",
                          specs.profileName, specs.codename,
                          static_cast<unsigned long>(modeValue),
                          static_cast<unsigned>(specs.deviceType));
                }
            }
            return ERROR_SUCCESS;
        }
        return ERROR_FILE_NOT_FOUND;
    }
    return g_origRegQueryValueExW
               ? g_origRegQueryValueExW(hKey, lpValueName, lpReserved, lpType, lpData, lpcbData)
               : ERROR_FILE_NOT_FOUND;
}

LSTATUS WINAPI HookedRegCloseKey(HKEY hKey)
{
    if (hKey == VirtualOemKeyHandle()) {
        return ERROR_SUCCESS;
    }
    return g_origRegCloseKey ? g_origRegCloseKey(hKey) : ERROR_INVALID_HANDLE;
}

BOOL WINAPI HookedGlobalMemoryStatusEx(LPMEMORYSTATUSEX lpBuffer)
{
    const BOOL ok = g_origGlobalMemoryStatusEx ? g_origGlobalMemoryStatusEx(lpBuffer) : FALSE;
    if (!ok || !lpBuffer || lpBuffer->dwLength < sizeof(MEMORYSTATUSEX)) {
        return ok;
    }
    const pc_compat::ConsoleHardwareSpecs specs = pc_compat::GetActiveConsoleHardwareSpecs();
    const DWORDLONG realAvail = lpBuffer->ullAvailPhys;
    const DWORDLONG profileTotal = static_cast<DWORDLONG>(specs.totalMemoryBytes);
    const DWORDLONG profileAvailCap = static_cast<DWORDLONG>(specs.titleMemoryBytes);
    lpBuffer->ullTotalPhys = profileTotal;
    lpBuffer->ullAvailPhys = (realAvail < profileAvailCap) ? realAvail : profileAvailCap;
    if (lpBuffer->ullAvailPhys > profileTotal) {
        lpBuffer->ullAvailPhys = profileTotal;
    }
    if (lpBuffer->ullTotalPageFile < profileTotal) {
        lpBuffer->ullTotalPageFile = profileTotal;
    }
    if (lpBuffer->ullAvailPageFile > lpBuffer->ullTotalPageFile) {
        lpBuffer->ullAvailPageFile = lpBuffer->ullTotalPageFile;
    }
    if (profileTotal > 0) {
        const DWORDLONG used = profileTotal - lpBuffer->ullAvailPhys;
        lpBuffer->dwMemoryLoad = static_cast<DWORD>((used * 100ULL) / profileTotal);
    }
    if (!ProfileHooksQuiet()) {
        static volatile LONG s_hits = 0;
        if (InterlockedIncrement(&s_hits) <= 4) {
            pc_compat::Trace("[pc_compat][console_profile] GlobalMemoryStatusEx -> profile=%s totalPhys=%llu MiB availPhys=%llu MiB",
                  specs.profileName,
                  static_cast<unsigned long long>(lpBuffer->ullTotalPhys / (1024ULL * 1024ULL)),
                  static_cast<unsigned long long>(lpBuffer->ullAvailPhys / (1024ULL * 1024ULL)));
        }
    }
    return TRUE;
}

bool PatchIatSlot(void** slot, void* replacement, void** outOriginal) noexcept
{
    if (!slot || !replacement || g_hookedSlotCount >= kMaxHookedSlots) {
        return false;
    }
    void* current = *slot;
    if (!current || current == replacement) {
        return false;
    }
    DWORD oldProtect = 0;
    if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtect) == 0) {
        return false;
    }
    if (outOriginal && *outOriginal == nullptr) {
        *outOriginal = current;
    }
    *slot = replacement;
    DWORD ignored = 0;
    (void)VirtualProtect(slot, sizeof(void*), oldProtect, &ignored);
    g_hookedSlots[g_hookedSlotCount++] = IatSlotRecord{slot, current, replacement};
    return true;
}

bool IsRegistryImportDll(const char* dllName) noexcept
{
    return detail::EqualsIgnoreCaseAscii(dllName, "ADVAPI32.dll") ||
           detail::EqualsIgnoreCaseAscii(dllName, "api-ms-win-core-registry-l1-1-0.dll");
}

bool IsSysInfoImportDll(const char* dllName) noexcept
{
    return detail::EqualsIgnoreCaseAscii(dllName, "KERNEL32.dll") ||
           detail::EqualsIgnoreCaseAscii(dllName, "KernelBase.dll") ||
           detail::EqualsIgnoreCaseAscii(dllName, "api-ms-win-core-sysinfo-l1-1-0.dll");
}

} // namespace

// Only the already-mapped main image is touched during DLL_PROCESS_ATTACH.
inline void Install() noexcept
{
    if (g_hookedSlotCount != 0 || EnvironmentFlagEnabled(L"PC_COMPAT_XGR_NO_SYSTEM_HOOKS")) {
        return;
    }
    const HMODULE mod = runtime_context::TitleModule();
    if (!mod) {
        return;
    }
    auto* base = reinterpret_cast<std::uint8_t*>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return;
    }
    const IMAGE_DATA_DIRECTORY& impDir =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (impDir.VirtualAddress == 0 || impDir.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
        return;
    }

    const auto* desc =
        reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + impDir.VirtualAddress);
    for (; desc->Name != 0; ++desc) {
        const char* dllName = reinterpret_cast<const char*>(base + desc->Name);
        if (desc->OriginalFirstThunk == 0 || desc->FirstThunk == 0) {
            continue;
        }
        const auto* ilt =
            reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + desc->OriginalFirstThunk);
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + desc->FirstThunk);
        for (; ilt->u1.AddressOfData != 0; ++ilt, ++iat) {
            if (IMAGE_SNAP_BY_ORDINAL64(ilt->u1.Ordinal)) {
                continue;
            }
            const auto* importByName =
                reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + ilt->u1.AddressOfData);
            const char* fnName = reinterpret_cast<const char*>(importByName->Name);
            void** slot = reinterpret_cast<void**>(&iat->u1.Function);
            if (IsRegistryImportDll(dllName)) {
                if (std::strcmp(fnName, "RegOpenKeyW") == 0) {
                    (void)PatchIatSlot(slot, reinterpret_cast<void*>(&HookedRegOpenKeyW),
                                       reinterpret_cast<void**>(&g_origRegOpenKeyW));
                } else if (std::strcmp(fnName, "RegOpenKeyExW") == 0) {
                    (void)PatchIatSlot(slot, reinterpret_cast<void*>(&HookedRegOpenKeyExW),
                                       reinterpret_cast<void**>(&g_origRegOpenKeyExW));
                } else if (std::strcmp(fnName, "RegQueryValueExW") == 0) {
                    (void)PatchIatSlot(slot, reinterpret_cast<void*>(&HookedRegQueryValueExW),
                                       reinterpret_cast<void**>(&g_origRegQueryValueExW));
                } else if (std::strcmp(fnName, "RegCloseKey") == 0) {
                    (void)PatchIatSlot(slot, reinterpret_cast<void*>(&HookedRegCloseKey),
                                       reinterpret_cast<void**>(&g_origRegCloseKey));
                }
            }
            if (IsSysInfoImportDll(dllName)) {
                if (std::strcmp(fnName, "GlobalMemoryStatusEx") == 0) {
                    (void)PatchIatSlot(slot, reinterpret_cast<void*>(&HookedGlobalMemoryStatusEx),
                                       reinterpret_cast<void**>(&g_origGlobalMemoryStatusEx));
                }
            }
        }
    }
}

inline bool Installed() noexcept
{
    return g_hookedSlotCount != 0;
}

inline void Remove() noexcept
{
    while (g_hookedSlotCount > 0) {
        const IatSlotRecord& rec = g_hookedSlots[--g_hookedSlotCount];
        if (!rec.slot || !rec.original) {
            continue;
        }
        DWORD oldProtect = 0;
        if (VirtualProtect(rec.slot, sizeof(void*), PAGE_READWRITE, &oldProtect) != 0) {
            if (*rec.slot == rec.replacement) {
                *rec.slot = rec.original;
            }
            DWORD ignored = 0;
            (void)VirtualProtect(rec.slot, sizeof(void*), oldProtect, &ignored);
        }
    }
    g_origRegOpenKeyW = nullptr;
    g_origRegOpenKeyExW = nullptr;
    g_origRegQueryValueExW = nullptr;
    g_origRegCloseKey = nullptr;
    g_origGlobalMemoryStatusEx = nullptr;
}

} // namespace pc_compat::system_profile
