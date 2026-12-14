#pragma once

// Shared startup and test policy for PC_COMPAT_D3D12_PHASE_PROFILE.
// This is the sole authority for that variable across the repository:
// profiling is enabled only when the value is exactly the single character
// '1'. An unset, empty, '0', 'true', 'false', or multi-character value is
// treated as disabled.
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
    wchar_t buf[2]{};
    return ::GetEnvironmentVariableW(L"PC_COMPAT_D3D12_PHASE_PROFILE", buf, 2u) == 1u &&
        buf[0] == L'1';
}

} // namespace detail

// Returns true only when PC_COMPAT_D3D12_PHASE_PROFILE is exactly "1".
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
