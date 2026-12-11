#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <string>

namespace pc_compat::test_fixtures {

// False means a standalone test can still search its local workspace. A gate
// has an authoritative path even when the module is absent or cannot be loaded.
inline bool TryLoadGateXMemModule(HMODULE& module)
{
    constexpr wchar_t name[] = L"BOXPCXS_D3D12_TEST_XMEM_DLL";
    module = nullptr;
    ::SetLastError(ERROR_SUCCESS);
    const DWORD required = ::GetEnvironmentVariableW(name, nullptr, 0u);
    if (required == 0u) {
        return ::GetLastError() != ERROR_ENVVAR_NOT_FOUND;
    }

    std::wstring path(required, L'\0');
    const DWORD length = ::GetEnvironmentVariableW(name, path.data(), required);
    if (length != 0u && length < required) {
        if (const HMODULE existing = ::GetModuleHandleW(L"xmem.dll")) {
            // The shim resolves XMem exports by basename. Do not allow a
            // second module with that basename to obscure fixture provenance.
            if (::GetModuleHandleW(path.c_str()) == existing) module = existing;
        } else {
            module = ::LoadLibraryW(path.c_str());
        }
    }
    return true;
}

} // namespace pc_compat::test_fixtures
