#pragma once

#include "iat_patch.h"
#include "pc_compat_config.h"
#include "runtime_context.h"
#include "win32_module_pinning.h"
#include "../debug_trace.h"

#include <atomic>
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
iat_patch::PatchTable<64> g_hookedSlots{};
std::atomic<bool> g_profileInstalled{false};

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

// Claim process-wide ownership without waiting under the loader lock. The event's
// creator owns the IAT for the process lifetime, including late DLL attachment.
inline void Install() noexcept
{
    if (EnvironmentFlagEnabled(L"PC_COMPAT_XGR_NO_SYSTEM_HOOKS")) {
        return;
    }
    const HMODULE mod = runtime_context::TitleModule();
    if (!mod) {
        return;
    }
    wchar_t ownerName[64]{};
    std::swprintf(ownerName, std::size(ownerName), L"Local\\BoxPcXs.SystemProfile.%lu",
                  static_cast<unsigned long>(GetCurrentProcessId()));
    const HANDLE owner = CreateEventW(nullptr, TRUE, FALSE, ownerName);
    if (!owner) return;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(owner);
        return;
    }
    bool pinned = false;
    const auto patch = [&](void** slot, void* replacement, void** original) noexcept {
        if (!pinned) pinned = PinModuleContainingAddress(&g_hookedSlots);
        if (pinned) (void)g_hookedSlots.PatchSlot(slot, replacement, original);
    };
    const HRESULT walk = iat_patch::WalkModuleImports(
        mod,
        [](const char* dllName) noexcept {
            return IsRegistryImportDll(dllName) || IsSysInfoImportDll(dllName);
        },
        [&](const char* dllName, const char* fnName, void** slot) noexcept -> HRESULT {
            if (IsRegistryImportDll(dllName)) {
                if (std::strcmp(fnName, "RegOpenKeyW") == 0) {
                    patch(slot, reinterpret_cast<void*>(&HookedRegOpenKeyW),
                          reinterpret_cast<void**>(&g_origRegOpenKeyW));
                } else if (std::strcmp(fnName, "RegOpenKeyExW") == 0) {
                    patch(slot, reinterpret_cast<void*>(&HookedRegOpenKeyExW),
                          reinterpret_cast<void**>(&g_origRegOpenKeyExW));
                } else if (std::strcmp(fnName, "RegQueryValueExW") == 0) {
                    patch(slot, reinterpret_cast<void*>(&HookedRegQueryValueExW),
                          reinterpret_cast<void**>(&g_origRegQueryValueExW));
                } else if (std::strcmp(fnName, "RegCloseKey") == 0) {
                    patch(slot, reinterpret_cast<void*>(&HookedRegCloseKey),
                          reinterpret_cast<void**>(&g_origRegCloseKey));
                }
            }
            if (IsSysInfoImportDll(dllName)) {
                if (std::strcmp(fnName, "GlobalMemoryStatusEx") == 0) {
                    patch(slot, reinterpret_cast<void*>(&HookedGlobalMemoryStatusEx),
                          reinterpret_cast<void**>(&g_origGlobalMemoryStatusEx));
                }
            }
            return S_OK;
        });
    if (FAILED(walk)) {
        // RestoreAll unwinds slots in reverse PatchSlot order. It runs
        // before releasing the ownership claim so no other installer can
        // claim the title IAT while this rollback is still in flight.
        g_hookedSlots.RestoreAll();
        CloseHandle(owner);
        return;
    }
    // Keep the ownership handle only when an IAT slot retains this module.
    if (g_hookedSlots.Empty()) CloseHandle(owner);
    else g_profileInstalled.store(true, std::memory_order_release);
}

inline bool Installed() noexcept
{
    return g_profileInstalled.load(std::memory_order_acquire);
}

} // namespace pc_compat::system_profile
