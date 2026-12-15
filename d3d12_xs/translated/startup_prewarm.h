#pragma once

#include <windows.h>
#include <mutex>

namespace pc_compat::translated_shader_cache {

// Track accepted owners through publication. Queue depth alone reaches zero
// while DXC and driver calls are still running. Followers have no extra work.
class StartupPrewarm {
public:
    struct Status {
        UINT total{}, finished{}, hits{}, failed{}, running{};
        ULONGLONG pausedMs{};
        bool held{};

        UINT Waiting() const noexcept { return total-finished-running; }
    };

    bool Admit(ULONGLONG now) noexcept
    {
        const std::lock_guard lock(mutex_);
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

    // Count actual execution, not the pool size. A cache miss can requeue or
    // join another owner, so end the scope before transition or publication.
    class WorkerScope {
    public:
        explicit WorkerScope(StartupPrewarm* batch) noexcept : batch_(batch)
        {
            if (!batch_) return;
            const std::lock_guard lock(batch_->mutex_);
            ++batch_->status_.running;
        }
        WorkerScope(const WorkerScope&)=delete;
        ~WorkerScope()
        {
            if (!batch_) return;
            const std::lock_guard lock(batch_->mutex_);
            --batch_->status_.running;
        }
    private:
        StartupPrewarm* batch_;
    };

    // A stream with borrowed input-layout data must be built synchronously.
    // It can keep the producer busy between two asynchronous submissions.
    // Do not count the stream as another owner of a queued PSO.
    class StreamScope {
    public:
        explicit StreamScope(StartupPrewarm& batch) noexcept : batch_(batch)
        {
            const std::lock_guard lock(batch_.mutex_);
            ++batch_.streams_;
        }
        StreamScope(const StreamScope&)=delete;
        ~StreamScope()
        {
            const std::lock_guard lock(batch_.mutex_);
            if (!--batch_.streams_ && batch_.status_.held)
                batch_.drained_=GetTickCount64();
        }
    private:
        StartupPrewarm& batch_;
    };

    // A stalled splash frame is not evidence that the producer has drained.
    // Only a fenced frame can confirm quiet after the final publication.
    void OnPresent(ULONGLONG now) noexcept
    {
        const std::lock_guard lock(mutex_);
        if (!status_.held) return;
        Update(now);
        if (!presented_) {
            presented_=true;
            drained_=now;
        }
        constexpr ULONGLONG quietMs=3000;
        if (!streams_ && status_.total==status_.finished && now>=drained_+quietMs)
            status_.held=false;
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
        if (now>=start_ && now-start_>status_.pausedMs) status_.pausedMs=now-start_;
    }

    std::mutex mutex_;
    Status status_{};
    UINT streams_{};
    bool presented_{};
    ULONGLONG start_{}, drained_{};
};

inline StartupPrewarm startupPrewarm;

} // namespace pc_compat::translated_shader_cache
