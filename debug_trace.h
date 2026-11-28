#pragma once

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>

namespace pc_compat {

inline bool TraceEnabled() noexcept {
    static const bool enabled = [] {
        const DWORD lastError = GetLastError();
        wchar_t value[2]{};
        const bool requested = GetEnvironmentVariableW(L"PC_COMPAT_TRACE", value, 2) == 1 && value[0] == L'1';
        SetLastError(lastError);
        return requested;
    }();
    return enabled;
}

inline bool VerboseTraceEnabled() noexcept {
    static const bool enabled = [] {
        const DWORD lastError = GetLastError();
        wchar_t value[2]{};
        const bool requested = GetEnvironmentVariableW(L"PC_COMPAT_VERBOSE_TRACE", value, 2) == 1 && value[0] == L'1';
        SetLastError(lastError);
        return requested;
    }();
    return enabled;
}

inline bool ShouldSampleHotTrace(std::atomic<uint64_t>& counter, bool force = false) noexcept {
    if (!TraceEnabled()) return false;
    if (force || VerboseTraceEnabled()) return true;
    const uint64_t n = counter.fetch_add(1u, std::memory_order_relaxed) + 1u;
    return n <= 16u || (n & (n - 1u)) == 0u;
}

template<class... Args>
void Trace(const char* format, Args... args) noexcept {
    if (!TraceEnabled()) return;
    const DWORD lastError = GetLastError();
    char line[640]{};
    std::snprintf(line, sizeof(line), format, args...);
    OutputDebugStringA(line);
    SetLastError(lastError);
}

inline void TraceWords(const char* api, const void* address) noexcept {
    if (!TraceEnabled() || !address) return;
    const DWORD lastError = GetLastError();
    DWORD words[8]{};
    if (ReadProcessMemory(GetCurrentProcess(), address, words, sizeof(words), nullptr)) {
        Trace("[pc_compat] %s input=%p words=%08lX %08lX %08lX %08lX %08lX %08lX %08lX %08lX",
              api, address, words[0], words[1], words[2], words[3], words[4], words[5], words[6], words[7]);
    } else {
        Trace("[pc_compat] %s input=%p unreadable Win32=%lu", api, address, GetLastError());
    }
    SetLastError(lastError);
}

} // namespace pc_compat
