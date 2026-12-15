#pragma once

#include <windows.h>
#include <mutex>

namespace pc_compat::translated_shader_cache {

// Track accepted owners through publication. Queue depth alone reaches zero
// while DXC and driver calls are still running. Followers have no extra work.
class StartupPrewarm {
public:
    struct Status {
        UINT total{}, finished{}, hits{}, failed{};
        ULONGLONG pausedMs{};
        bool held{};
    };

    bool Admit(ULONGLONG now) noexcept
    {
        const std::lock_guard lock(mutex_);
        Update(now);
        if (status_.total && !status_.held) return false; // never freeze gameplay
        if (!status_.total) {
            start_=now;
            status_.held=true;
        }
        ++status_.total;
        return true;
    }

    void Finish(ULONGLONG now, bool success, bool hit) noexcept
    {
        const std::lock_guard lock(mutex_);
        if (!success) ++status_.failed;
        else if (hit) ++status_.hits;
        if (++status_.finished==status_.total) drained_=now;
    }

    // The title publishes pipelines in bursts, interleaved with synchronous
    // creation. An empty worker pool before the first frame cannot certify
    // that the bootstrap batch was submitted.
    void FirstPresent(ULONGLONG now) noexcept
    {
        const std::lock_guard lock(mutex_);
        if (presented_) return;
        presented_=true;
        if (status_.held && status_.total==status_.finished) drained_=now;
    }

    Status Read(ULONGLONG now=GetTickCount64()) noexcept
    {
        const std::lock_guard lock(mutex_);
        Update(now);
        return status_;
    }

private:
    void Update(ULONGLONG now) noexcept
    {
        if (!status_.held) return;
        // Creation comes in bursts. Use the same quiet period as LARP.
        // Polling from input also releases the hold when Present is idle.
        constexpr ULONGLONG quietMs=3000;
        if (presented_ && status_.total==status_.finished && now>=drained_+quietMs) {
            status_.held=false;
            now=drained_+quietMs;
        }
        if (now>=start_ && now-start_>status_.pausedMs) status_.pausedMs=now-start_;
    }

    std::mutex mutex_;
    Status status_{};
    bool presented_{};
    ULONGLONG start_{}, drained_{};
};

inline StartupPrewarm startupPrewarm;

} // namespace pc_compat::translated_shader_cache
