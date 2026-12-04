#pragma once

// Shared high-resolution QPC clock and PC_COMPAT_D3D12_PHASE_PROFILE helpers.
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

[[nodiscard]] inline uint64_t QpcNow() noexcept
{
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return (li.QuadPart > 0) ? static_cast<uint64_t>(li.QuadPart) : 0ull;
}

[[nodiscard]] inline int64_t QpcNowSigned() noexcept
{
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return li.QuadPart;
}

[[nodiscard]] inline uint64_t QpcFrequency() noexcept
{
    static const uint64_t s_freq = []() noexcept -> uint64_t {
        LARGE_INTEGER freq{};
        return (::QueryPerformanceFrequency(&freq) && freq.QuadPart > 0)
            ? static_cast<uint64_t>(freq.QuadPart)
            : 10000000ull;
    }();
    return s_freq;
}

// Converts tenths of a millisecond (0.1 ms units) into QPC ticks without overflow.
[[nodiscard]] inline int64_t QpcTicksForTenthMs(int64_t tenthsMs) noexcept
{
    if (tenthsMs <= 0) {
        return 0;
    }
    const int64_t freq = static_cast<int64_t>(QpcFrequency());
    return (freq / 10000) * tenthsMs + ((freq % 10000) * tenthsMs) / 10000;
}

[[nodiscard]] inline double QpcTicksToMs(uint64_t ticks) noexcept
{
    return (static_cast<double>(ticks) * 1000.0) / static_cast<double>(QpcFrequency());
}

// Lightweight RAII QPC scope timer that accumulates elapsed ticks (and an
// optional call count) into relaxed atomics only when profiling is enabled.
class ScopedQpcAdder {
public:
    explicit ScopedQpcAdder(
        std::atomic<uint64_t>& tickCounter,
        std::atomic<uint64_t>* callCounter = nullptr,
        bool enabled = PhaseProfileEnabled()) noexcept
        : enabled_(enabled),
          tickCounter_(&tickCounter),
          callCounter_(callCounter)
    {
        if (enabled_) {
            start_ = QpcNow();
        }
    }

    ~ScopedQpcAdder() noexcept
    {
        Stop();
    }

    ScopedQpcAdder(const ScopedQpcAdder&) = delete;
    ScopedQpcAdder& operator=(const ScopedQpcAdder&) = delete;
    ScopedQpcAdder(ScopedQpcAdder&&) = delete;
    ScopedQpcAdder& operator=(ScopedQpcAdder&&) = delete;

    void Stop() noexcept
    {
        if (!enabled_) {
            return;
        }
        enabled_ = false;
        const uint64_t end = QpcNow();
        if (end >= start_ && tickCounter_) {
            tickCounter_->fetch_add(end - start_, std::memory_order_relaxed);
        }
        if (callCounter_) {
            callCounter_->fetch_add(1ull, std::memory_order_relaxed);
        }
    }

private:
    bool enabled_ = false;
    uint64_t start_ = 0ull;
    std::atomic<uint64_t>* tickCounter_ = nullptr;
    std::atomic<uint64_t>* callCounter_ = nullptr;
};

} // namespace pc_compat
