#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

namespace pc_compat::test_fixtures {

// Generic RAII scope exit guard for deterministic teardown cleanup.
template <typename Fn>
class ScopeExit final {
public:
    explicit ScopeExit(Fn fn) noexcept : fn_(std::move(fn)), active_(true) {}
    ~ScopeExit() noexcept
    {
        if (active_) {
            fn_();
        }
    }

    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;

    ScopeExit(ScopeExit&& other) noexcept
        : fn_(std::move(other.fn_)), active_(std::exchange(other.active_, false)) {}

    void Dismiss() noexcept { active_ = false; }

private:
    Fn fn_;
    bool active_ = false;
};

template <typename Fn>
[[nodiscard]] ScopeExit<Fn> MakeScopeExit(Fn fn) noexcept
{
    return ScopeExit<Fn>(std::move(fn));
}

// Deterministic monotonic millisecond clock for testing production grace/idle/cooldown windows.
class DeterministicTestClock final {
public:
    explicit DeterministicTestClock(ULONGLONG initialMs = 100000ull) noexcept
        : nowMs_(initialMs) {}

    void Reset(ULONGLONG initialMs = 100000ull) noexcept
    {
        nowMs_.store(initialMs, std::memory_order_release);
    }

    [[nodiscard]] ULONGLONG Now() const noexcept
    {
        return nowMs_.load(std::memory_order_acquire);
    }

    void Set(ULONGLONG valueMs) noexcept
    {
        nowMs_.store(valueMs, std::memory_order_release);
    }

    ULONGLONG Advance(ULONGLONG deltaMs) noexcept
    {
        return nowMs_.fetch_add(deltaMs, std::memory_order_acq_rel) + deltaMs;
    }

private:
    std::atomic<ULONGLONG> nowMs_;
};

// RAII guard binding a DeterministicTestClock to a process-level clock hook setter and clearing on exit.
template <auto SetterFn>
class ScopedTestClockOverride final {
public:
    explicit ScopedTestClockOverride(ULONGLONG initialMs = 100000ull) noexcept
    {
        Clock().Reset(initialMs);
        SetterFn(&ReadClock);
    }

    ~ScopedTestClockOverride() noexcept
    {
        SetterFn(nullptr);
    }

    ScopedTestClockOverride(const ScopedTestClockOverride&) = delete;
    ScopedTestClockOverride& operator=(const ScopedTestClockOverride&) = delete;

    [[nodiscard]] ULONGLONG Now() const noexcept { return Clock().Now(); }
    void Set(ULONGLONG valueMs) noexcept { Clock().Set(valueMs); }
    ULONGLONG Advance(ULONGLONG deltaMs) noexcept { return Clock().Advance(deltaMs); }

private:
    static DeterministicTestClock& Clock() noexcept
    {
        static DeterministicTestClock s_clock{100000ull};
        return s_clock;
    }

    static ULONGLONG ReadClock() noexcept
    {
        return Clock().Now();
    }
};

// RAII VirtualProtect guard that automatically restores the previous page protection on scope exit.
class ScopedVirtualProtect final {
public:
    ScopedVirtualProtect() noexcept = default;
    ~ScopedVirtualProtect() noexcept { Restore(); }

    ScopedVirtualProtect(const ScopedVirtualProtect&) = delete;
    ScopedVirtualProtect& operator=(const ScopedVirtualProtect&) = delete;

    bool Apply(void* address, size_t sizeBytes, DWORD newProtect) noexcept
    {
        Restore();
        if (!address || sizeBytes == 0u) {
            return false;
        }
        DWORD oldProt = 0u;
        if (!::VirtualProtect(address, sizeBytes, newProtect, &oldProt)) {
            return false;
        }
        address_ = address;
        sizeBytes_ = sizeBytes;
        oldProtect_ = oldProt;
        active_ = true;
        return true;
    }

    bool Restore() noexcept
    {
        if (!active_) {
            return true;
        }
        DWORD ignored = 0u;
        const BOOL ok = ::VirtualProtect(address_, sizeBytes_, oldProtect_, &ignored);
        active_ = false;
        address_ = nullptr;
        sizeBytes_ = 0u;
        oldProtect_ = 0u;
        return ok != FALSE;
    }

    [[nodiscard]] DWORD PreviousProtect() const noexcept { return oldProtect_; }
    [[nodiscard]] bool Active() const noexcept { return active_; }

private:
    void* address_ = nullptr;
    size_t sizeBytes_ = 0u;
    DWORD oldProtect_ = 0u;
    bool active_ = false;
};

// RAII guard for temporarily overriding a process environment variable.
class ScopedEnvVar final {
public:
    ScopedEnvVar(const wchar_t* name, const wchar_t* value) : name_(name ? name : L"")
    {
        if (name_.empty()) {
            return;
        }
        const DWORD needed = ::GetEnvironmentVariableW(name_.c_str(), nullptr, 0u);
        if (needed > 0u) {
            previous_.resize(needed);
            const DWORD copied = ::GetEnvironmentVariableW(name_.c_str(), previous_.data(), needed);
            if (copied > 0u && copied < needed) {
                previous_.resize(copied);
                hadPrevious_ = true;
            } else {
                previous_.clear();
            }
        }
        ::SetEnvironmentVariableW(name_.c_str(), value);
        active_ = true;
    }

    ~ScopedEnvVar() noexcept
    {
        if (!active_ || name_.empty()) {
            return;
        }
        ::SetEnvironmentVariableW(name_.c_str(), hadPrevious_ ? previous_.c_str() : nullptr);
    }

    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

private:
    std::wstring name_;
    std::wstring previous_;
    bool hadPrevious_ = false;
    bool active_ = false;
};

inline LARGE_INTEGER QueryQpcFrequency() noexcept
{
    LARGE_INTEGER freq{};
    ::QueryPerformanceFrequency(&freq);
    return freq;
}

inline double TicksToMs(LARGE_INTEGER start, LARGE_INTEGER end, LARGE_INTEGER freq) noexcept
{
    if (freq.QuadPart <= 0 || end.QuadPart <= start.QuadPart) {
        return 0.0;
    }
    return static_cast<double>(end.QuadPart - start.QuadPart) * 1000.0 /
        static_cast<double>(freq.QuadPart);
}

inline void SpinMicroseconds(double us, LARGE_INTEGER freq) noexcept
{
    if (us <= 0.0 || freq.QuadPart <= 0) {
        return;
    }
    LARGE_INTEGER start{}, now{};
    ::QueryPerformanceCounter(&start);
    const LONGLONG targetTicks = static_cast<LONGLONG>(us * static_cast<double>(freq.QuadPart) / 1000000.0);
    do {
        YieldProcessor();
        ::QueryPerformanceCounter(&now);
    } while (now.QuadPart - start.QuadPart < targetTicks);
}

} // namespace pc_compat::test_fixtures
