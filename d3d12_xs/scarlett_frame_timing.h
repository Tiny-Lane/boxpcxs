#pragma once

#include <dxgi.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>

namespace pc_compat {

struct ScarlettFrameEventRecord {
    UINT32 eventType;      // +0x00: 0x1000 / 0x10000
    UINT32 reserved04;     // +0x04
    UINT8 status;          // +0x08: 0 == completed/ok
    UINT8 reserved09[7];   // +0x09..+0x0F
    UINT64 reserved10;     // +0x10
    UINT64 timestamp;      // +0x18: QueryPerformanceCounter ticks
    UINT64 reserved20[3];  // +0x20..+0x37
};
static_assert(sizeof(ScarlettFrameEventRecord) == 0x38);
static_assert(offsetof(ScarlettFrameEventRecord, eventType) == 0x00);
static_assert(offsetof(ScarlettFrameEventRecord, status) == 0x08);
static_assert(offsetof(ScarlettFrameEventRecord, timestamp) == 0x18);

enum class ScarlettFrameTimingMode {
    Disabled,
    Diagnostic,
    Clock,
};

// Select once per device. The existing graphics diagnostic uses its original
// behavior unless the separate clock opt-in is explicitly set to 1.
inline ScarlettFrameTimingMode SelectScarlettFrameTimingMode(bool graphicsMock) noexcept
{
    const DWORD lastError = GetLastError();
    wchar_t value[2]{};
    const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_FRAME_TIMING", value, 2);
    SetLastError(lastError);
    if (len == 1 && value[0] == L'1') {
        return ScarlettFrameTimingMode::Clock;
    }
    return graphicsMock ? ScarlettFrameTimingMode::Diagnostic : ScarlettFrameTimingMode::Disabled;
}

class ScarlettFrameTiming {
public:
    static constexpr UINT OriginEvent = 0;
    static constexpr UINT VBlankEvent = 1;
    static constexpr UINT FlipEvent = 2;
    static constexpr UINT EventCount = 3;
    static constexpr UINT WaitFlagAllowMissed = 1u;
    static constexpr UINT WaitFlagTokenOnTimeout = 2u;
    static constexpr UINT WaitFlagKnownMask = WaitFlagAllowMissed | WaitFlagTokenOnTimeout;
    static constexpr UINT FrameEventPresent = 0x1000u;
    static constexpr UINT FrameEventFlip = 0x10000u;

    explicit ScarlettFrameTiming(ScarlettFrameTimingMode mode = ScarlettFrameTimingMode::Disabled) noexcept
        : mode_(mode)
    {
    }

    HRESULT SetFrameIntervalX(IDXGIOutput*, UINT intervalUs, UINT period, UINT flags)
    {
        if (mode_ != ScarlettFrameTimingMode::Clock) {
            return NonClockStatus();
        }
        if (flags) {
            return DXGI_ERROR_UNSUPPORTED;
        }
        if (!intervalUs || !period) {
            return E_INVALIDARG;
        }

        // The output and period are display/latency inputs. The PC clock uses
        // the requested interval in microseconds as its cadence.
        const auto interval = std::chrono::microseconds(intervalUs);
        {
            std::lock_guard lock(mutex_);
            if (interval_ == interval) {
                return S_OK;
            }
            interval_ = interval;
            epoch_ = Clock::now();
            for (UINT evIdx = 0u; evIdx < EventCount; ++evIdx) {
                auto& ev = events_[evIdx];
                if (ev.scheduled && ev.offset < interval_) {
                    ev.nextTick = FirstTickAfter(epoch_, ev.offset);
                } else if (evIdx == OriginEvent) {
                    ev.scheduled = false;
                } else {
                    // Display-driven VBLANK (1) and FLIP (2) events run on the
                    // active interval cadence as soon as SetFrameIntervalX is set.
                    ev.offset = std::chrono::microseconds(0);
                    ev.nextTick = FirstTickAfter(epoch_, ev.offset);
                    ev.scheduled = true;
                }
            }
        }
        changed_.notify_all();
        return S_OK;
    }

    HRESULT ScheduleFrameEventX(UINT event, UINT offsetUs, const void* parameters, UINT flags)
    {
        if (mode_ != ScarlettFrameTimingMode::Clock) {
            return NonClockStatus();
        }
        if (event >= EventCount || parameters || flags) {
            return DXGI_ERROR_UNSUPPORTED;
        }

        const auto offset = std::chrono::microseconds(offsetUs);
        {
            std::lock_guard lock(mutex_);
            if (!interval_.count()) {
                return DXGI_ERROR_INVALID_CALL;
            }
            if (offset >= interval_) {
                return E_INVALIDARG;
            }
            auto& ev = events_[event];
            if (ev.scheduled && ev.offset == offset) {
                return S_OK;
            }
            ev.offset = offset;
            ev.nextTick = FirstTickAfter(Clock::now(), ev.offset);
            ev.scheduled = true;
        }
        changed_.notify_all();
        return S_OK;
    }

    HRESULT WaitFrameEventX(UINT event, UINT timeoutMs, const void* parameters, UINT flags, UINT64* token)
    {
        if (!token) {
            return E_POINTER;
        }
        if (mode_ == ScarlettFrameTimingMode::Clock &&
            (event >= EventCount || parameters != nullptr || (flags & ~WaitFlagKnownMask) != 0u)) {
            // Reject unsupported event kinds, non-null opaque parameter blocks, or unknown flags.
            return DXGI_ERROR_UNSUPPORTED;
        }
        *token = 0;
        if (mode_ == ScarlettFrameTimingMode::Disabled) {
            return E_NOTIMPL;
        }
        if (mode_ == ScarlettFrameTimingMode::Diagnostic) {
            std::lock_guard lock(mutex_);
            *token = NextToken();
            return S_OK;
        }

        const auto entryNow = Clock::now();
        const auto timeoutAt = (timeoutMs == INFINITE)
            ? (Clock::time_point::max)()
            : (timeoutMs == 0u ? entryNow : entryNow + std::chrono::milliseconds(timeoutMs));
        const bool tokenOnTimeout = (flags & WaitFlagTokenOnTimeout) != 0u;
        std::unique_lock lock(mutex_);
        auto& ev = events_[event];
        if (!ev.scheduled) {
            if (timeoutMs == 0u && tokenOnTimeout) {
                // Retail titles poll with timeoutMs == 0 and TOKEN_ON_TIMEOUT before
                // ScheduleFrameEventX; issue a valid tracked token on timeout.
                *token = NextToken();
                return DXGI_ERROR_WAIT_TIMEOUT;
            }
            return DXGI_ERROR_INVALID_CALL;
        }
        while (ev.scheduled) {
            const auto now = Clock::now();
            if (now >= ev.nextTick && (timeoutMs == 0u || ev.nextTick <= timeoutAt)) {
                // Skip all elapsed ticks on late frames while keeping the original
                // phase, avoiding any extra full-interval sleep after slow frames.
                ev.nextTick = FirstTickAfter(now, ev.offset);
                *token = NextToken();
                return S_OK;
            }
            if (now >= timeoutAt) {
                if (tokenOnTimeout) {
                    *token = NextToken();
                }
                return DXGI_ERROR_WAIT_TIMEOUT;
            }
            changed_.wait_until(lock, ev.nextTick < timeoutAt ? ev.nextTick : timeoutAt);
        }
        if (timeoutMs == 0u && tokenOnTimeout) {
            *token = NextToken();
            return DXGI_ERROR_WAIT_TIMEOUT;
        }
        return DXGI_ERROR_INVALID_CALL;
    }

    // Scarlett device slot 0x288 (game_scarlett_master.exe+0x2482710).
    // Populates 0x38-byte frame event records with QPC timestamps matching the
    // caller's QueryPerformanceCounter domain when frameToken was issued by
    // WaitFrameEventX. Returns S_OK with *pInOutCount = 0 for unissued tokens
    // or zero capacity.
    HRESULT GetFrameEventsX(UINT64 frameToken, UINT eventMask, UINT* pInOutCount,
                            ScarlettFrameEventRecord* pOutEvents, bool allowDiagnosticFallback = false)
    {
        if (mode_ == ScarlettFrameTimingMode::Disabled && !allowDiagnosticFallback) {
            return E_NOTIMPL;
        }
        if (!pInOutCount) {
            return E_INVALIDARG;
        }
        const UINT capacity = *pInOutCount;
        if (capacity > 0 && !pOutEvents) {
            return E_INVALIDARG;
        }
        *pInOutCount = 0;
        if (capacity == 0 || frameToken == 0) {
            return S_OK;
        }

        UINT64 originQpc = 0;
        bool found = false;
        {
            std::lock_guard lock(mutex_);
            const auto& entry = tokenHistory_[static_cast<std::size_t>(frameToken % tokenHistory_.size())];
            if (entry.token == frameToken && entry.qpc != 0) {
                originQpc = entry.qpc;
                found = true;
            }
        }
        if (!found) {
            return S_OK;
        }

        const UINT64 nowQpc = QueryQpc();
        const UINT64 flipQpc = nowQpc >= originQpc ? nowQpc : originQpc;
        UINT written = 0;
        const auto emit = [&](UINT32 eventType, UINT64 timestamp) {
            if (written < capacity) {
                ScarlettFrameEventRecord record{};
                record.eventType = eventType;
                record.status = 0;
                record.timestamp = timestamp;
                pOutEvents[written++] = record;
            }
        };
        if ((eventMask & FrameEventPresent) != 0u) {
            emit(FrameEventPresent, originQpc);
        }
        if ((eventMask & FrameEventFlip) != 0u) {
            emit(FrameEventFlip, flipQpc);
        }
        *pInOutCount = written;
        return S_OK;
    }

private:
    // MSVC steady_clock reads Windows QueryPerformanceCounter. Keeping the
    // timeline in that clock also makes it independent of system time changes.
    using Clock = std::chrono::steady_clock;

    struct TokenTimestamp {
        UINT64 token = 0;
        UINT64 qpc = 0;
    };

    struct EventState {
        std::chrono::microseconds offset{};
        Clock::time_point nextTick{};
        bool scheduled = false;
    };

    static UINT64 QueryQpc() noexcept
    {
        LARGE_INTEGER counter{};
        QueryPerformanceCounter(&counter);
        return counter.QuadPart > 0 ? static_cast<UINT64>(counter.QuadPart) : 1ull;
    }

    HRESULT NonClockStatus() const noexcept
    {
        return mode_ == ScarlettFrameTimingMode::Diagnostic ? S_OK : E_NOTIMPL;
    }

    Clock::time_point FirstTickAfter(Clock::time_point now, std::chrono::microseconds offset) const noexcept
    {
        const auto phase = epoch_ + offset;
        if (now < phase) {
            return phase;
        }
        if (interval_.count() <= 0) {
            return now;
        }
        return now + interval_ - ((now - phase) % interval_);
    }

    UINT64 NextToken() noexcept
    {
        if (nextToken_ == 0) {
            nextToken_ = 1;
        }
        const UINT64 token = nextToken_++;
        tokenHistory_[static_cast<std::size_t>(token % tokenHistory_.size())] = {token, QueryQpc()};
        return token;
    }

    const ScarlettFrameTimingMode mode_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::chrono::microseconds interval_{};
    Clock::time_point epoch_{};
    std::array<EventState, EventCount> events_{};
    UINT64 nextToken_{1};
    std::array<TokenTimestamp, 64> tokenHistory_{};
};

} // namespace pc_compat
