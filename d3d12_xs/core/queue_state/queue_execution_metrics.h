#pragma once

#include "../../scarlett_command_submission.h"

#include <array>
#include <atomic>

namespace pc_compat::d3d12_internal::queue_state_detail {

// Process-wide breakdown for the title's native submission path, in
// DIRECT, COMPUTE, COPY order. Presentation has independent timing.
struct QueueExecutionCounts {
    UINT64 calls = 0;
    UINT64 batches = 0;
    UINT64 drained = 0;
    UINT64 prologues = 0;

    QueueExecutionCounts Since(const QueueExecutionCounts& previous) const noexcept
    {
        return {calls - previous.calls, batches - previous.batches,
            drained - previous.drained, prologues - previous.prologues};
    }
};

struct alignas(64) QueueExecutionCounters {
    std::atomic<UINT64> calls{0};
    std::atomic<UINT64> batches{0};
    std::atomic<UINT64> drained{0};
    std::atomic<UINT64> prologues{0};
    std::array<UINT64, 4> pad{};

    void Add(const SubmissionTimings& timing) noexcept
    {
        calls.fetch_add(timing.nativeCalls, std::memory_order_relaxed);
        batches.fetch_add(timing.nativeBatches, std::memory_order_relaxed);
        drained.fetch_add(timing.drainedBatches, std::memory_order_relaxed);
        prologues.fetch_add(timing.batchedPrologues, std::memory_order_relaxed);
    }

    QueueExecutionCounts Snapshot() const noexcept
    {
        return {calls.load(std::memory_order_relaxed), batches.load(std::memory_order_relaxed),
            drained.load(std::memory_order_relaxed), prologues.load(std::memory_order_relaxed)};
    }
};

inline std::array<QueueExecutionCounters, 3> g_queueExecutionCounters{};

inline void RecordQueueExecution(D3D12_COMMAND_LIST_TYPE type, const SubmissionTimings& timing) noexcept
{
    switch (type) {
    case D3D12_COMMAND_LIST_TYPE_DIRECT: g_queueExecutionCounters[0].Add(timing); break;
    case D3D12_COMMAND_LIST_TYPE_COMPUTE: g_queueExecutionCounters[1].Add(timing); break;
    case D3D12_COMMAND_LIST_TYPE_COPY: g_queueExecutionCounters[2].Add(timing); break;
    default: break;
    }
}

} // namespace pc_compat::d3d12_internal::queue_state_detail
