#pragma once

#include <dxgi.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>

namespace pc_compat {

// GDKX 261000 tagged-union payloads. Time fields are QPC ticks; zero in
// unmeasured fields is an unavailable value, not a synthesized measurement.
struct ScarlettFrameIntervalStatistics { UINT32 lengthUs, period, flags; };
struct ScarlettFrameEventStatistics {
    UINT eventType;
    UINT64 waitCallTime, signalTime, waitReturnTime;
    UINT32 intervalOffsetUs, signalFlags, statisticsFlags;
};
struct ScarlettInputStatistics { UINT64 context, originTime, availableTime, queryTime; };
struct ScarlettRenderStatistics { UINT8 planeIndex; UINT64 gpuWriteCompleteTime, gpuBusyDuration; };
struct ScarlettPresentStatistics {
    UINT8 planeIndex, planeCount, viewCount;
    UINT64 presentCallTime, presentQueueTime, presentReturnTime, gpuProcessTime;
    UINT8 queuedFrameCount;
    UINT16 planeSwapMask;
    UINT flags;
};
struct ScarlettDisplayStatistics { UINT8 planeIndex; UINT64 vsyncTime, flipTime; FLOAT percentScanned; };
struct ScarlettPowerScalingStatistics { UINT8 planeIndex; UINT64 gpuBusyDurationScaled; double scaleFactor; };
struct ScarlettFrameStatistics {
    UINT type;
    union {
        ScarlettFrameIntervalStatistics interval;
        ScarlettFrameEventStatistics event;
        ScarlettInputStatistics input;
        ScarlettRenderStatistics render;
        ScarlettPresentStatistics present;
        ScarlettDisplayStatistics display;
        ScarlettPowerScalingStatistics powerScaling;
    };
};
static_assert(sizeof(ScarlettFrameStatistics) == 56u);
static_assert(alignof(ScarlettFrameStatistics) == 8u);
static_assert(offsetof(ScarlettFrameStatistics, present) == 8u);
static_assert(offsetof(ScarlettPresentStatistics, presentQueueTime) == 16u);
static_assert(offsetof(ScarlettDisplayStatistics, flipTime) == 16u);

enum class ScarlettFrameTimingMode {
    Disabled,
    Diagnostic,
    Clock,
};

// Select once per device. The existing graphics diagnostic uses its original
// behavior unless the separate clock opt-in is explicitly set to 1.
inline ScarlettFrameTimingMode SelectScarlettFrameTimingMode(bool diagnosticFallback) noexcept
{
    const DWORD lastError = GetLastError();
    wchar_t value[2]{};
    const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_FRAME_TIMING", value, 2);
    SetLastError(lastError);
    if (len == 1 && value[0] == L'1') {
        return ScarlettFrameTimingMode::Clock;
    }
    return diagnosticFallback ? ScarlettFrameTimingMode::Diagnostic : ScarlettFrameTimingMode::Disabled;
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
    static constexpr UINT StatisticsPresent = 0x1000u;
    static constexpr UINT StatisticsDisplay = 0x10000u;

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

    // Only publish statistics for a real successful PresentX on a known token.
    // The PC presenter has no Xbox queue/scanout timestamps: do not invent them.
    void RecordPresent(UINT64 token, UINT planeIndex, UINT planeCount,
                       UINT64 callTime, UINT64 returnTime) noexcept
    {
        if (!token || planeCount == 0u || planeCount > 2u || planeIndex >= planeCount ||
            !callTime || returnTime < callTime) return;
        std::lock_guard lock(mutex_);
        auto& entry = tokenHistory_[static_cast<std::size_t>(token % tokenHistory_.size())];
        if (entry.token != token) return;
        ScarlettPresentStatistics record{};
        record.planeIndex = static_cast<UINT8>(planeIndex);
        record.planeCount = static_cast<UINT8>(planeCount);
        record.viewCount = 1u; // The desktop presenter supports one composed view.
        record.presentCallTime = callTime;
        record.presentReturnTime = returnTime;
        entry.present[planeIndex] = record;
        entry.presentMask |= 1u << planeIndex;
    }

    HRESULT GetFrameStatisticsX(UINT64 frameToken, UINT typeSet, UINT* count,
                                ScarlettFrameStatistics* out)
    {
        if (!count) return E_INVALIDARG;
        const UINT capacity = *count;
        *count = 0;
        if (capacity && !out) return E_INVALIDARG;
        if (!capacity || !frameToken || !(typeSet & StatisticsPresent)) return S_OK;

        std::lock_guard lock(mutex_);
        const auto& entry = tokenHistory_[static_cast<std::size_t>(frameToken % tokenHistory_.size())];
        if (entry.token != frameToken) return S_OK;
        for (UINT plane = 0; plane < entry.present.size() && *count < capacity; ++plane) {
            if (!(entry.presentMask & (1u << plane))) continue;
            ScarlettFrameStatistics record{};
            record.type = StatisticsPresent;
            record.present = entry.present[plane];
            out[(*count)++] = record;
        }
        return S_OK;
    }

private:
    // MSVC steady_clock reads Windows QueryPerformanceCounter. Keeping the
    // timeline in that clock also makes it independent of system time changes.
    using Clock = std::chrono::steady_clock;

    struct TokenStatistics {
        UINT64 token = 0;
        UINT presentMask = 0;
        std::array<ScarlettPresentStatistics, 2> present{};
    };

    struct EventState {
        std::chrono::microseconds offset{};
        Clock::time_point nextTick{};
        bool scheduled = false;
    };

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
        tokenHistory_[static_cast<std::size_t>(token % tokenHistory_.size())] = {token};
        return token;
    }

    const ScarlettFrameTimingMode mode_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::chrono::microseconds interval_{};
    Clock::time_point epoch_{};
    std::array<EventState, EventCount> events_{};
    UINT64 nextToken_{1};
    std::array<TokenStatistics, 64> tokenHistory_{};
};

} // namespace pc_compat
