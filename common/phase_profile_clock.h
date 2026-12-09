#pragma once

// Shared startup and test policy for PC_COMPAT_D3D12_PHASE_PROFILE.
// Pure C++20 + Win32 (kernel32 only), strict 7-bit ASCII, zero D3D12 imports.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "runtime_context.h"

#include <atomic>
#include <cstdint>
#include <iterator>

namespace pc_compat {

namespace detail {

[[nodiscard]] inline bool ReadPhaseProfileEnvUncached() noexcept
{
    wchar_t buf[16]{};
    const DWORD len = ::GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_PHASE_PROFILE", buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0u || len >= static_cast<DWORD>(std::size(buf))) {
        return false;
    }
    const wchar_t c = buf[0];
    return c != L'0' && c != L'f' && c != L'F' && c != L'n' && c != L'N';
}

} // namespace detail

// Returns true when PC_COMPAT_D3D12_PHASE_PROFILE is enabled.
// Cached once in production processes to avoid PEB-lock contention; evaluated
// dynamically in *_test.exe processes so unit tests may toggle env vars live.
[[nodiscard]] inline bool PhaseProfileEnabled() noexcept
{
    if (runtime_context::IsTestProcess()) {
        return detail::ReadPhaseProfileEnvUncached();
    }
    static const bool s_enabled = detail::ReadPhaseProfileEnvUncached();
    return s_enabled;
}

} // namespace pc_compat
