#pragma once
#include <windows.h>
#include <cstdio>

namespace boxpcxs::host {
inline int ReportFailure(const wchar_t* operation, HRESULT hr) noexcept
{
    std::fwprintf(stderr, L"%ls failed (0x%08lX)\n", operation, static_cast<unsigned long>(hr));
    return 1;
}
inline HRESULT Win32Failure() noexcept
{
    const auto error = GetLastError();
    return HRESULT_FROM_WIN32(error ? error : ERROR_GEN_FAILURE);
}
}
