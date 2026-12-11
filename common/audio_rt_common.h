#pragma once

#include "../debug_trace.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

static_assert(sizeof(void*) == 8, "Audio probe offsets use the Win64 ABI");

namespace pc_compat::audio_rt {

// Returns true only when the environment variable is explicitly set to "0".
inline bool EnvVarEqualsZero(const wchar_t* name) noexcept {
    const DWORD lastError = GetLastError();
    wchar_t val[4]{};
    const DWORD len = GetEnvironmentVariableW(name, val, static_cast<DWORD>(sizeof(val) / sizeof(val[0])));
    SetLastError(lastError);
    return len == 1u && val[0] == L'0';
}

// Cached once per DLL load in pc_compat::TraceEnabled(): zero overhead unless PC_COMPAT_TRACE=1.
inline bool AudioTraceEnabled() noexcept {
    return ::pc_compat::TraceEnabled();
}

// Acquire 1 ms Windows system timer resolution for the current process so the
// title's 5.333 ms (256-sample @ 48 kHz) single-threaded audio mixer loop
// (WaitForSingleObject(hSpatialEvent, 4) / Sleep(1..4)) wakes on time instead
// of oversleeping to the 15.625 ms default desktop timer tick (which starves
// Windows' 10 ms / 480-sample ISpatialAudioObjectRenderStream into 50%
// alternating silence dropouts across Bink2, loading BGM, and 3D audio).
// Acquire once for each active engine lifetime. Explicit release happens outside
// the loader lock; process termination reclaims any remaining timer request.
struct ProcessTimerResolution1ms {
    using PFN_TimePeriod = UINT(WINAPI*)(UINT);

    SRWLOCK lock = SRWLOCK_INIT;
    uint32_t active = 0u;
    PFN_TimePeriod pEndPeriod{nullptr};

    static ProcessTimerResolution1ms& Instance() noexcept {
        static ProcessTimerResolution1ms s;
        return s;
    }

    bool Acquire() noexcept {
        static const bool enabled = !EnvVarEqualsZero(L"PC_COMPAT_AUDIO_TIMER_1MS");
        if (!enabled) {
            return false;
        }
        const DWORD savedErr = GetLastError();
        AcquireSRWLockExclusive(&lock);
        if (active != 0u) {
            ++active;
            ReleaseSRWLockExclusive(&lock);
            SetLastError(savedErr);
            return true;
        }
        static HMODULE winmmMod = LoadLibraryExW(L"winmm.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        bool ok = false;
        if (winmmMod) {
            const auto pBegin = reinterpret_cast<PFN_TimePeriod>(GetProcAddress(winmmMod, "timeBeginPeriod"));
            const auto pEnd = reinterpret_cast<PFN_TimePeriod>(GetProcAddress(winmmMod, "timeEndPeriod"));
            if (pBegin && pEnd && pBegin(1u) == 0u) {
                pEndPeriod = pEnd;
                active = 1u;
                ok = true;
            }
        }
        ReleaseSRWLockExclusive(&lock);
        if (ok && AudioTraceEnabled()) {
            ::pc_compat::Trace("[pc_compat] AUDIO TimerResolution periodMs=1 active=1\n");
        }
        SetLastError(savedErr);
        return ok;
    }

    void Release() noexcept {
        const DWORD savedErr = GetLastError();
        AcquireSRWLockExclusive(&lock);
        if (active != 0u && --active == 0u) {
            (void)pEndPeriod(1u);
            pEndPeriod = nullptr;
        }
        ReleaseSRWLockExclusive(&lock);
        SetLastError(savedErr);
    }
};

inline uint32_t WINAPI AcquireAudioTimerResolution1ms() noexcept {
    return ProcessTimerResolution1ms::Instance().Acquire() ? 1u : 0u;
}

inline void WINAPI ReleaseAudioTimerResolution1ms() noexcept {
    ProcessTimerResolution1ms::Instance().Release();
}

// Keep the request for the lifetime of the caller that acquired it. Failed
// acquisitions must never decrement another caller's live timer reference.
class AudioTimerResolutionLease {
public:
    AudioTimerResolutionLease() noexcept = default;
    ~AudioTimerResolutionLease() noexcept { Reset(); }
    AudioTimerResolutionLease(const AudioTimerResolutionLease&) = delete;
    AudioTimerResolutionLease& operator=(const AudioTimerResolutionLease&) = delete;

    bool Acquire(
        decltype(&AcquireAudioTimerResolution1ms) acquire = &AcquireAudioTimerResolution1ms,
        decltype(&ReleaseAudioTimerResolution1ms) release = &ReleaseAudioTimerResolution1ms) noexcept {
        if (!release_ && acquire && release && acquire()) release_ = release;
        return release_ != nullptr;
    }

    void Reset() noexcept {
        if (auto release = release_) {
            release_ = nullptr;
            release();
        }
    }

private:
    decltype(&ReleaseAudioTimerResolution1ms) release_ = nullptr;
};

namespace detail {

struct MmcssFunctions {
    HANDLE (WINAPI* join)(LPCWSTR, LPDWORD) = nullptr;
    BOOL (WINAPI* prioritize)(HANDLE, int) = nullptr;
    BOOL (WINAPI* revert)(HANDLE) = nullptr;
};

struct MmcssExitTask {
    HANDLE handle;
    decltype(MmcssFunctions::revert) revert;
    DWORD ownerThread;
};

inline MmcssExitTask*& CurrentMmcssExitTask() noexcept {
    // TLS belongs to the OS thread. Unlike the FLS value, it never follows a
    // fiber moved or deleted by another thread.
    static thread_local MmcssExitTask* task = nullptr;
    return task;
}

inline void CALLBACK RevertMmcssOnExit(void* value) noexcept {
    auto* task = static_cast<MmcssExitTask*>(value);
    const DWORD savedError = GetLastError();
    if (task->ownerThread == GetCurrentThreadId() && CurrentMmcssExitTask() == task) {
        CurrentMmcssExitTask() = nullptr;
        (void)task->revert(task->handle);
    }
    delete task;
    SetLastError(savedError);
}

// Call only from the executable or a module already pinned for its published
// audio state. The FLS callback can outlive any ordinary LoadLibrary reference.
inline bool TryJoinMmcssWithExitRevert(const MmcssFunctions& api, DWORD& avrtError) noexcept {
    if (!api.join || !api.revert || IsThreadAFiber()) return false;
    if (CurrentMmcssExitTask()) return true;

    static const DWORD slot = FlsAlloc(&RevertMmcssOnExit);
    if (slot == FLS_OUT_OF_INDEXES) return false;

    DWORD taskIndex = 0u;
    const HANDLE handle = api.join(L"Pro Audio", &taskIndex);
    if (!handle) {
        avrtError = GetLastError();
        return false;
    }
    auto* task = new (std::nothrow) MmcssExitTask{handle, api.revert, GetCurrentThreadId()};
    if (!task || !FlsSetValue(slot, task)) {
        delete task;
        (void)api.revert(handle);
        return false;
    }
    CurrentMmcssExitTask() = task;
    if (api.prioritize) {
        constexpr int kAvrtPriorityCritical = 2;
        (void)api.prioritize(handle, kAvrtPriorityCritical);
    }
    return true;
}

inline const MmcssFunctions& SystemMmcssFunctions() noexcept {
    static const MmcssFunctions api = []() noexcept -> MmcssFunctions {
        const HMODULE avrt = LoadLibraryExW(L"avrt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!avrt) return {};
        return {
            reinterpret_cast<decltype(MmcssFunctions::join)>(GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW")),
            reinterpret_cast<decltype(MmcssFunctions::prioritize)>(GetProcAddress(avrt, "AvSetMmThreadPriority")),
            reinterpret_cast<decltype(MmcssFunctions::revert)>(GetProcAddress(avrt, "AvRevertMmThreadCharacteristics")),
        };
    }();
    return api;
}

} // namespace detail

using BoostSharedAudioThread = void (WINAPI*)() noexcept;
using ResolveSharedAudioBoost = BoostSharedAudioThread (*)() noexcept;

// Protect the title's audio mixer thread between commands. An unloadable caller
// can use a published owner, or fall back to Win32 priority without an AVRT task.
inline void BoostAudioThreadPriorityOnce(bool processLifetimeOwner,
                                        ResolveSharedAudioBoost resolveOwner = nullptr) noexcept {
    thread_local bool sBoosted = false;
    if (sBoosted) {
        return;
    }
    sBoosted = true;
    static const bool boostEnabled = !EnvVarEqualsZero(L"PC_COMPAT_AUDIO_BOOST");
    if (!boostEnabled) {
        return;
    }
    const DWORD savedErr = GetLastError();
    const HANDLE hThread = GetCurrentThread();
    const int initialPrio = GetThreadPriority(hThread);
    // Never re-register MMCSS or demote a thread already running at real-time/MMCSS priority
    // (e.g. when xapu.dll already joined MMCSS "Pro Audio" and AcpHal.dll/chad.dll run on the same thread).
    if (initialPrio != THREAD_PRIORITY_ERROR_RETURN && initialPrio >= THREAD_PRIORITY_TIME_CRITICAL) {
        if (AudioTraceEnabled()) {
            ::pc_compat::Trace(
                "[pc_compat] AUDIO ThreadBoost tid=0x%lX mmcss=1 reused=1 prio=%d\n",
                static_cast<unsigned long>(GetCurrentThreadId()),
                initialPrio);
        }
        SetLastError(savedErr);
        return;
    }

    if (resolveOwner) {
        if (const auto boost = resolveOwner()) {
            boost();
            SetLastError(savedErr);
            return;
        }
    }

    DWORD avrtErr = ERROR_SUCCESS;
    const bool mmcssOk = processLifetimeOwner &&
        detail::TryJoinMmcssWithExitRevert(detail::SystemMmcssFunctions(), avrtErr);
    if (!mmcssOk) {
        const int curPrio = GetThreadPriority(hThread);
        const bool alreadyHigherOrEqual =
            (curPrio != THREAD_PRIORITY_ERROR_RETURN && curPrio >= THREAD_PRIORITY_HIGHEST);
        if (avrtErr != ERROR_THREAD_ALREADY_IN_TASK && !alreadyHigherOrEqual) {
            (void)SetThreadPriority(hThread, THREAD_PRIORITY_HIGHEST);
        }
    }
    if (AudioTraceEnabled()) {
        const int finalPrio = GetThreadPriority(hThread);
        ::pc_compat::Trace(
            "[pc_compat] AUDIO ThreadBoost tid=0x%lX mmcss=%d avrtErr=%lu prio=%d\n",
            static_cast<unsigned long>(GetCurrentThreadId()),
            mmcssOk ? 1 : 0,
            static_cast<unsigned long>(avrtErr),
            finalPrio);
    }
    SetLastError(savedErr);
}

// Zero-syscall SEH page probe: verifies every 4 KiB page + final byte is writable
// without invoking VirtualQuery (which contends on the kernel process address-space lock).
inline bool ProbeWritablePages(void* destination, std::size_t bytes) noexcept {
    if (bytes == 0u) {
        return true;
    }
    if (!destination) {
        return false;
    }
    __try {
        auto* volatile ptr = static_cast<volatile unsigned char*>(destination);
        constexpr std::size_t kPageSize = 4096u;
        for (std::size_t off = 0u; off < bytes; off += kPageSize) {
            const unsigned char v = ptr[off];
            ptr[off] = v;
        }
        const std::size_t last = bytes - 1u;
        const unsigned char vLast = ptr[last];
        ptr[last] = vLast;
        return true;
    } __except (
        GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
        GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ||
        GetExceptionCode() == STATUS_GUARD_PAGE_VIOLATION
            ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

inline bool ProbeReadablePages(const void* source, std::size_t bytes) noexcept {
    if (bytes == 0u) {
        return true;
    }
    if (!source) {
        return false;
    }
    __try {
        const auto* volatile ptr = static_cast<const volatile unsigned char*>(source);
        constexpr std::size_t kPageSize = 4096u;
        volatile unsigned char sink = 0u;
        for (std::size_t off = 0u; off < bytes; off += kPageSize) {
            sink = ptr[off];
        }
        sink = ptr[bytes - 1u];
        (void)sink;
        return true;
    } __except (
        GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
        GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ||
        GetExceptionCode() == STATUS_GUARD_PAGE_VIOLATION
            ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

inline bool SafeCopyBytes(void* destination, const void* source, std::size_t bytes) noexcept {
    if (bytes == 0u) return true;
    if (!destination || !source) return false;
    __try {
        std::memmove(destination, source, bytes);
        return true;
    } __except (
        GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
        GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ||
        GetExceptionCode() == STATUS_GUARD_PAGE_VIOLATION
            ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

inline bool SafeZeroBytes(void* destination, std::size_t bytes) noexcept {
    if (bytes == 0u) return true;
    if (!destination) return false;
    __try {
        std::memset(destination, 0, bytes);
        return true;
    } __except (
        GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
        GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ||
        GetExceptionCode() == STATUS_GUARD_PAGE_VIOLATION
            ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

inline bool ShouldLogSampled(uint64_t count) noexcept {
    return count == 1u || count == 2u || count == 4u || count == 8u ||
           count == 64u || count == 512u || count == 4096u ||
           (count > 4096u && (count & (count - 1u)) == 0u);
}

inline int64_t QueryQpcTicks() noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

inline int64_t QueryQpcFreq() noexcept {
    static const int64_t freq = []() noexcept {
        LARGE_INTEGER li{};
        QueryPerformanceFrequency(&li);
        return li.QuadPart > 0 ? li.QuadPart : 10000000LL;
    }();
    return freq;
}

// Low-overhead atomic latency tracker: emits summary every 4096 calls and on detach.
struct AudioHotPerfTracker {
    const char* dllName = "";
    const char* opName = "";
    std::atomic<uint64_t> calls{0u};
    std::atomic<uint64_t> totalTicks{0u};
    std::atomic<uint64_t> maxTicks{0u};
    std::atomic<uint64_t> fastSkips{0u};

    AudioHotPerfTracker(const char* dll, const char* op) noexcept : dllName(dll), opName(op) {}

    ~AudioHotPerfTracker() noexcept {
        const uint64_t c = calls.load(std::memory_order_relaxed);
        if (c > 0u && AudioTraceEnabled()) {
            EmitSummary(c, true);
        }
    }

    void Record(int64_t elapsedTicks, bool wasFastSkip = false) noexcept {
        const uint64_t ticks = elapsedTicks > 0 ? static_cast<uint64_t>(elapsedTicks) : 0u;
        const uint64_t c = calls.fetch_add(1u, std::memory_order_relaxed) + 1u;
        totalTicks.fetch_add(ticks, std::memory_order_relaxed);
        if (wasFastSkip) {
            fastSkips.fetch_add(1u, std::memory_order_relaxed);
        }
        uint64_t prevMax = maxTicks.load(std::memory_order_relaxed);
        while (ticks > prevMax && !maxTicks.compare_exchange_weak(prevMax, ticks, std::memory_order_relaxed)) {
        }
        if ((c & 4095u) == 0u && AudioTraceEnabled()) {
            EmitSummary(c, false);
        }
    }

    void EmitSummary(uint64_t c, bool isFinal) const noexcept {
        const double freq = static_cast<double>(QueryQpcFreq());
        const double totalUs = (static_cast<double>(totalTicks.load(std::memory_order_relaxed)) * 1e6) / freq;
        const double avgUs = (c > 0u) ? (totalUs / static_cast<double>(c)) : 0.0;
        const double maxUs = (static_cast<double>(maxTicks.load(std::memory_order_relaxed)) * 1e6) / freq;
        const uint64_t skips = fastSkips.load(std::memory_order_relaxed);
        ::pc_compat::Trace(
            "[pc_compat] AUDIO %s %sPerf%s calls=%llu avgUs=%.2f maxUs=%.2f totalMs=%.2f fastSkips=%llu\n",
            dllName,
            opName,
            isFinal ? "(final)" : "",
            static_cast<unsigned long long>(c),
            avgUs,
            maxUs,
            totalUs / 1000.0,
            static_cast<unsigned long long>(skips));
    }
};

} // namespace pc_compat::audio_rt

// Each call site has its own counter. Record the startup calls in full, then
// sample at powers of two so polling paths cannot flood the debugger.
#define PC_COMPAT_AUDIO_TRACE(dll, entry, format, ...)                                                    \
    do {                                                                                                \
        if (::pc_compat::audio_rt::AudioTraceEnabled()) {                                               \
            static std::atomic<unsigned long long> calls{0};                                            \
            const auto count = calls.fetch_add(1, std::memory_order_relaxed) + 1;                         \
            if (count <= 8 || (count & (count - 1)) == 0) {                                               \
                ::pc_compat::Trace("[pc_compat] AUDIO " dll " " entry " count=%llu " format "\n",         \
                                   count, __VA_ARGS__);                                                \
            }                                                                                           \
        }                                                                                               \
    } while (false)
