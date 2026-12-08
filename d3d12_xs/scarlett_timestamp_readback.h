#pragma once

#include "scarlett_command_submission.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace pc_compat {

struct GpuUtilizationSnapshot {
    double frameSpanMs = 0.0;
    double frameSpanMaxMs = 0.0;
    double activeGpuMs = 0.0;
    double activeGpuMaxMs = 0.0;
    double gpuBusyPct = 0.0;
    UINT64 gpuFrequencyHz = 0ull;
    UINT64 frameSamples3d = 0ull;
    UINT64 activeFrameSamples3d = 0ull;
    UINT64 activeSubmitCount3d = 0ull;
};

// Lock-free process-wide GPU timestamp telemetry counters shared between
// ScarlettGpuFrameTimestampTracker (Present-boundary GPU timing) and
// ScarlettTimestampReadback (real GPU readback batches).
struct ScarlettGpuTimestampProfile {
    std::atomic<UINT64> gpuFrequencyHz{0ull};
    std::atomic<UINT64> frameSamples3d{0ull};
    std::atomic<UINT64> frameTicksSum3d{0ull};
    std::atomic<UINT64> frameTicksMax3d{0ull};
    std::atomic<UINT64> presentCopyTicksSum3d{0ull};
    std::atomic<UINT64> presentCopyTicksMax3d{0ull};
    std::atomic<UINT64> activeGpuTicksSum3d{0ull};
    std::atomic<UINT64> activeGpuTicksMax3d{0ull};
    std::atomic<UINT64> activeGpuLastTicks3d{0ull};
    std::atomic<UINT64> activeGpuFrameSamples3d{0ull};
    std::atomic<UINT64> activeGpuSubmitCount3d{0ull};
    std::atomic<UINT64> readbackFrequencyHz{0ull};
    std::atomic<UINT64> readbackSamples{0ull};
    std::atomic<UINT64> readbackDeltaTicksSum{0ull};
    std::atomic<UINT64> readbackDeltaTicksMax{0ull};
    std::atomic<UINT64> synchronousReadbackWaits{0ull};
    std::atomic<UINT64> synchronousReadbackWaitTicks{0ull};
    std::atomic<UINT64> maxSynchronousReadbackWaitTicks{0ull};

    static void AtomicUpdateMax(std::atomic<UINT64>& target, UINT64 value) noexcept;

    void RecordFrameDelta(UINT64 freqHz, UINT64 frameTicks, UINT64 presentCopyTicks, bool is3d) noexcept;

    void RecordSubmitActiveGpuTicks(UINT64 freqHz, UINT64 activeTicks, bool is3d = true) noexcept;

    [[nodiscard]] static double ComputeGpuBusyPct(double activeGpuMs, double frameSpanMs) noexcept;

    [[nodiscard]] GpuUtilizationSnapshot GetUtilizationSnapshot3d() const noexcept;

    void RecordReadbackDelta(UINT64 freqHz, UINT64 deltaTicks) noexcept;
};

ScarlettGpuTimestampProfile& GetScarlettGpuTimestampProfile() noexcept;

// Lightweight per-slot GPU timestamp ring designed to piggyback on an existing
// fence-synchronized Present copy slot ring (zero extra fence waits, zero hot-path allocations).
class ScarlettGpuFrameTimestampTracker {
public:
    static constexpr UINT kMaxSlots = 8u;

    ScarlettGpuFrameTimestampTracker() = default;
    ScarlettGpuFrameTimestampTracker(const ScarlettGpuFrameTimestampTracker&) = delete;
    ScarlettGpuFrameTimestampTracker& operator=(const ScarlettGpuFrameTimestampTracker&) = delete;

    HRESULT Initialize(ID3D12Device* device, ID3D12CommandQueue* queue, UINT slotCount) noexcept;
    void Shutdown() noexcept;
    void DetachResourcesOnAbandon() noexcept;
    void ResetTracking() noexcept;

    [[nodiscard]] bool IsEnabled() const noexcept { return enabled_; }

    void RecordBegin(ID3D12GraphicsCommandList* commands, UINT slotIndex) noexcept;
    void RecordEndAndResolve(ID3D12GraphicsCommandList* commands, UINT slotIndex) noexcept;
    void MarkSlotSubmitted(UINT slotIndex, bool is3dFrame) noexcept;

    bool ConsumeCompletedSlot(UINT slotIndex,
                              UINT64* outFrameTicks = nullptr,
                              UINT64* outCopyTicks = nullptr) noexcept;

    // Call only after all in-flight GPU work for all slots has retired.
    void DrainCompletedSlots() noexcept;

private:
    struct SlotMeta {
        UINT64 seq = 0ull;
        bool is3dFrame = false;
        bool recorded = false;
    };

    Microsoft::WRL::ComPtr<ID3D12QueryHeap> queryHeap_;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback_;
    const unsigned char* mappedReadback_ = nullptr;
    std::array<SlotMeta, kMaxSlots> slotMeta_{};
    UINT64 frequencyHz_ = 0ull;
    UINT64 nextSeq_ = 0ull;
    UINT64 lastRetiredEndTick_ = 0ull;
    UINT64 lastRetiredSeq_ = 0ull;
    UINT slotCount_ = 0u;
    bool hasLastRetiredEndTick_ = false;
    bool enabled_ = false;
};

// One instance per open desktop command-list recording. Xbox slot 0x240
// at title RVA 0x2482B31 records (titleAddress, 0, 0, 1) into a QWORD in
// a CPU heap array. Record appends EndQuery + ResolveQueryData to that list.
class ScarlettTimestampReadback {
public:
    ScarlettTimestampReadback() = default;
    ScarlettTimestampReadback(const ScarlettTimestampReadback&) = delete;
    ScarlettTimestampReadback& operator=(const ScarlettTimestampReadback&) = delete;
    ScarlettTimestampReadback(ScarlettTimestampReadback&&) noexcept = default;
    ScarlettTimestampReadback& operator=(ScarlettTimestampReadback&&) noexcept = default;

    // The caller owns the CPU allocation and must synchronize its lifetime
    // and accesses through SubmitAndPublish. Page and value snapshots detect
    // changes but cannot identify a recycled heap slot with the same bytes.
    // nodeMask identifies the list's node when creating query and buffer objects.
    // hostMonotonicFastPath records a non-blocking submission-boundary host-monotonic
    // timestamp target (used in production for title WriteTimestampX to avoid per-submit
    // GPU fence stalls); pass false to record a real ID3D12QueryHeap GPU timestamp.
    HRESULT Record(ID3D12GraphicsCommandList* list, std::uintptr_t titleAddress,
                   UINT64 word1, UINT64 word2, UINT selector, UINT nodeMask = 0,
                   bool hostMonotonicFastPath = false);

    [[nodiscard]] bool HasTimestamps() const noexcept { return activeChunkCount_ > 0 || !hostMonotonicTargets_.empty(); }

    // Call after successful native Reset, or when discarding a list that
    // will never be submitted again. Reuses pooled query/readback chunks
    // across recordings instead of recreating them on every ResetX.
    void Reset(bool recycleActive = true) noexcept;

    // Use at a queue submission boundary where the caller can wait and
    // publish before the title consumes the results. Pass the parallel batch
    // array in native list order. Use nullptr for lists without timestamps.
    // The caller serializes list Reset and any other submissions or CPU
    // activity that can touch the same addresses. Other keepAlive objects
    // (including allocators) follow the existing submission contract.
    //
    // A closed timestamp recording can be replayed. The caller must order
    // previous GPU executions and CPU publication before reusing its queries.
    // A failed Execute may still have enqueued work; the submission helper
    // retains GPU resources independently of the publication result.
    static HRESULT SubmitAndPublish(ScarlettCommandSubmission& submission,
                                    std::span<ID3D12CommandList* const> lists,
                                    std::span<ScarlettTimestampReadback* const> batches,
                                    std::span<IUnknown* const> keepAlive = {},
                                    bool allowHostMonotonicFastPath = false,
                                    bool listDevicesPrevalidated = false,
                                    bool keepAliveAlreadyDeduplicated = false,
                                    SubmissionTimings* timings = nullptr);

    // Zero-copy overload: appends timestamp query/readback objects directly into caller's
    // scratch keepAlive vector without duplicating the existing keepAlive entries.
    // beforePublicationWait runs after native execution and fence signal, before CPU publication waits.
    static HRESULT SubmitAndPublish(ScarlettCommandSubmission& submission,
                                    std::span<ID3D12CommandList* const> lists,
                                    std::span<ScarlettTimestampReadback* const> batches,
                                    std::vector<IUnknown*>& keepAliveInOut,
                                    bool allowHostMonotonicFastPath = false,
                                    bool listDevicesPrevalidated = false,
                                    bool keepAliveAlreadyDeduplicated = false,
                                    SubmissionTimings* timings = nullptr,
                                    UINT64* completionValue = nullptr,
                                    bool* nativeExecuted = nullptr,
                                    UINT commonPrologueCount = 0,
                                    void (*beforePublicationWait)(const void*, UINT64) noexcept = nullptr,
                                    const void* publicationWaitContext = nullptr,
                                    std::span<const std::shared_ptr<XMemCompatPhysicalLayoutLease>> physicalLayouts = {},
                                    SubmissionLayoutAdmission admission = {});

private:
    static constexpr UINT kQueriesPerChunk = 64;
    static constexpr std::size_t kMaxPooledChunks = 4;

    static uint64_t QueryTicks() noexcept;
    static UINT64 AllocateHostMonotonicTimestamps(std::size_t count) noexcept;
    static bool WriteTimestampGuarded(std::uintptr_t address, UINT64 value) noexcept;

    struct Target {
        std::uintptr_t titleAddress = 0;
        std::uintptr_t address = 0;
        const void* allocation = nullptr;
        UINT64 originalValue = 0;
    };

    struct Chunk {
        Microsoft::WRL::ComPtr<ID3D12QueryHeap> queries;
        Microsoft::WRL::ComPtr<ID3D12Resource> readback;
        std::array<Target, kQueriesPerChunk> targets{};
        UINT count = 0;
    };

    struct Publication {
        Target target;
        UINT64 value;
    };

    static std::uintptr_t ResolveTimestampAddress(std::uintptr_t address) noexcept;
    static HRESULT CaptureTarget(std::uintptr_t address, Target& target);
    static HRESULT RefreshSnapshot(const Target& target, bool allowValueChange, Target& current);
    HRESULT EnsureActiveChunk(ID3D12GraphicsCommandList* list, UINT nodeMask);
    HRESULT AddChunk(ID3D12GraphicsCommandList* list, UINT nodeMask);

    std::vector<Chunk> chunks_;
    std::size_t activeChunkCount_ = 0;
    std::vector<std::uintptr_t> hostMonotonicTargets_;
    Microsoft::WRL::ComPtr<IUnknown> poolDeviceIdentity_;
    UINT poolNodeMask_ = 0;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list_;
    UINT nodeMask_ = 0;
    bool attemptedSubmission_ = false;
};

}  // namespace pc_compat
