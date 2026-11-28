#pragma once

#include "scarlett_command_submission.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <span>
#include <stdexcept>
#include <utility>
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
    std::atomic<UINT64> frameLastTicks3d{0ull};
    std::atomic<UINT64> presentCopyTicksSum3d{0ull};
    std::atomic<UINT64> presentCopyTicksMax3d{0ull};
    std::atomic<UINT64> frameSamplesAll{0ull};
    std::atomic<UINT64> frameTicksSumAll{0ull};
    std::atomic<UINT64> activeGpuTicksSum3d{0ull};
    std::atomic<UINT64> activeGpuTicksMax3d{0ull};
    std::atomic<UINT64> activeGpuLastTicks3d{0ull};
    std::atomic<UINT64> activeGpuFrameSamples3d{0ull};
    std::atomic<UINT64> activeGpuSubmitCount3d{0ull};
    std::atomic<UINT64> activeGpuTicksSumAll{0ull};
    std::atomic<UINT64> activeGpuSubmitCountAll{0ull};
    std::atomic<UINT64> readbackFrequencyHz{0ull};
    std::atomic<UINT64> readbackSamples{0ull};
    std::atomic<UINT64> readbackDeltaTicksSum{0ull};
    std::atomic<UINT64> readbackDeltaTicksMax{0ull};
    std::atomic<UINT64> synchronousReadbackWaits{0ull};
    std::atomic<UINT64> synchronousReadbackWaitTicks{0ull};
    std::atomic<UINT64> maxSynchronousReadbackWaitTicks{0ull};

    static void AtomicUpdateMax(std::atomic<UINT64>& target, UINT64 value) noexcept
    {
        UINT64 prev = target.load(std::memory_order_relaxed);
        while (value > prev &&
               !target.compare_exchange_weak(prev, value, std::memory_order_relaxed)) {
        }
    }

    void RecordFrameDelta(UINT64 freqHz, UINT64 frameTicks, UINT64 presentCopyTicks, bool is3d) noexcept
    {
        if (freqHz == 0ull) {
            return;
        }
        gpuFrequencyHz.store(freqHz, std::memory_order_relaxed);
        frameSamplesAll.fetch_add(1ull, std::memory_order_relaxed);
        frameTicksSumAll.fetch_add(frameTicks, std::memory_order_relaxed);
        if (is3d) {
            frameSamples3d.fetch_add(1ull, std::memory_order_relaxed);
            frameTicksSum3d.fetch_add(frameTicks, std::memory_order_relaxed);
            AtomicUpdateMax(frameTicksMax3d, frameTicks);
            frameLastTicks3d.store(frameTicks, std::memory_order_relaxed);
            presentCopyTicksSum3d.fetch_add(presentCopyTicks, std::memory_order_relaxed);
            AtomicUpdateMax(presentCopyTicksMax3d, presentCopyTicks);
        }
    }

    void RecordSubmitActiveGpuTicks(UINT64 freqHz, UINT64 activeTicks, bool is3d = true) noexcept
    {
        if (freqHz > 0ull) {
            gpuFrequencyHz.store(freqHz, std::memory_order_relaxed);
        }
        activeGpuSubmitCountAll.fetch_add(1ull, std::memory_order_relaxed);
        activeGpuTicksSumAll.fetch_add(activeTicks, std::memory_order_relaxed);
        if (is3d) {
            activeGpuSubmitCount3d.fetch_add(1ull, std::memory_order_relaxed);
            activeGpuTicksSum3d.fetch_add(activeTicks, std::memory_order_relaxed);
        }
    }

    void RecordFrameActiveGpuTicks(UINT64 freqHz, UINT64 frameActiveTicks,
                                   UINT32 submitCount, bool is3d) noexcept
    {
        if (freqHz > 0ull) {
            gpuFrequencyHz.store(freqHz, std::memory_order_relaxed);
        }
        activeGpuSubmitCountAll.fetch_add(static_cast<UINT64>(submitCount), std::memory_order_relaxed);
        activeGpuTicksSumAll.fetch_add(frameActiveTicks, std::memory_order_relaxed);
        if (is3d) {
            activeGpuFrameSamples3d.fetch_add(1ull, std::memory_order_relaxed);
            activeGpuTicksSum3d.fetch_add(frameActiveTicks, std::memory_order_relaxed);
            AtomicUpdateMax(activeGpuTicksMax3d, frameActiveTicks);
            activeGpuLastTicks3d.store(frameActiveTicks, std::memory_order_relaxed);
            activeGpuSubmitCount3d.fetch_add(static_cast<UINT64>(submitCount), std::memory_order_relaxed);
        }
    }

    [[nodiscard]] static double ComputeGpuBusyPct(double activeGpuMs, double frameSpanMs) noexcept
    {
        if (!std::isfinite(activeGpuMs) || !std::isfinite(frameSpanMs) ||
            activeGpuMs <= 0.0 || frameSpanMs <= 0.0) {
            return 0.0;
        }
        const double pct = (activeGpuMs / frameSpanMs) * 100.0;
        if (!std::isfinite(pct) || pct <= 0.0) {
            return 0.0;
        }
        return (pct >= 100.0) ? 100.0 : pct;
    }

    [[nodiscard]] GpuUtilizationSnapshot GetUtilizationSnapshot3d() const noexcept
    {
        GpuUtilizationSnapshot snap{};
        const UINT64 freqHz = gpuFrequencyHz.load(std::memory_order_relaxed);
        const UINT64 samples3d = frameSamples3d.load(std::memory_order_relaxed);
        const UINT64 activeSamples3d = activeGpuFrameSamples3d.load(std::memory_order_relaxed);
        snap.gpuFrequencyHz = freqHz;
        snap.frameSamples3d = samples3d;
        snap.activeFrameSamples3d = activeSamples3d;
        snap.activeSubmitCount3d = activeGpuSubmitCount3d.load(std::memory_order_relaxed);
        if (freqHz == 0ull) {
            return snap;
        }
        const double msPerTick = 1000.0 / static_cast<double>(freqHz);
        if (samples3d > 0ull) {
            snap.frameSpanMs = static_cast<double>(frameTicksSum3d.load(std::memory_order_relaxed)) * msPerTick /
                static_cast<double>(samples3d);
            snap.frameSpanMaxMs = static_cast<double>(frameTicksMax3d.load(std::memory_order_relaxed)) * msPerTick;
        }
        const UINT64 activeDenom = (activeSamples3d > 0ull) ? activeSamples3d : samples3d;
        if (activeDenom > 0ull) {
            snap.activeGpuMs = static_cast<double>(activeGpuTicksSum3d.load(std::memory_order_relaxed)) * msPerTick /
                static_cast<double>(activeDenom);
        }
        if (activeSamples3d > 0ull) {
            snap.activeGpuMaxMs = static_cast<double>(activeGpuTicksMax3d.load(std::memory_order_relaxed)) * msPerTick;
        }
        snap.gpuBusyPct = ComputeGpuBusyPct(snap.activeGpuMs, snap.frameSpanMs);
        return snap;
    }

    void RecordReadbackDelta(UINT64 freqHz, UINT64 deltaTicks) noexcept
    {
        if (freqHz > 0ull) {
            readbackFrequencyHz.store(freqHz, std::memory_order_relaxed);
        }
        readbackSamples.fetch_add(1ull, std::memory_order_relaxed);
        readbackDeltaTicksSum.fetch_add(deltaTicks, std::memory_order_relaxed);
        AtomicUpdateMax(readbackDeltaTicksMax, deltaTicks);
    }

    void Reset() noexcept
    {
        gpuFrequencyHz.store(0ull, std::memory_order_relaxed);
        frameSamples3d.store(0ull, std::memory_order_relaxed);
        frameTicksSum3d.store(0ull, std::memory_order_relaxed);
        frameTicksMax3d.store(0ull, std::memory_order_relaxed);
        frameLastTicks3d.store(0ull, std::memory_order_relaxed);
        presentCopyTicksSum3d.store(0ull, std::memory_order_relaxed);
        presentCopyTicksMax3d.store(0ull, std::memory_order_relaxed);
        frameSamplesAll.store(0ull, std::memory_order_relaxed);
        frameTicksSumAll.store(0ull, std::memory_order_relaxed);
        activeGpuTicksSum3d.store(0ull, std::memory_order_relaxed);
        activeGpuTicksMax3d.store(0ull, std::memory_order_relaxed);
        activeGpuLastTicks3d.store(0ull, std::memory_order_relaxed);
        activeGpuFrameSamples3d.store(0ull, std::memory_order_relaxed);
        activeGpuSubmitCount3d.store(0ull, std::memory_order_relaxed);
        activeGpuTicksSumAll.store(0ull, std::memory_order_relaxed);
        activeGpuSubmitCountAll.store(0ull, std::memory_order_relaxed);
        readbackFrequencyHz.store(0ull, std::memory_order_relaxed);
        readbackSamples.store(0ull, std::memory_order_relaxed);
        readbackDeltaTicksSum.store(0ull, std::memory_order_relaxed);
        readbackDeltaTicksMax.store(0ull, std::memory_order_relaxed);
        synchronousReadbackWaits.store(0ull, std::memory_order_relaxed);
        synchronousReadbackWaitTicks.store(0ull, std::memory_order_relaxed);
        maxSynchronousReadbackWaitTicks.store(0ull, std::memory_order_relaxed);
    }
};

inline ScarlettGpuTimestampProfile& GetScarlettGpuTimestampProfile() noexcept
{
    static ScarlettGpuTimestampProfile profile{};
    return profile;
}

// Lightweight per-slot GPU timestamp ring designed to piggyback on an existing
// fence-synchronized Present copy slot ring (zero extra fence waits, zero hot-path allocations).
class ScarlettGpuFrameTimestampTracker {
public:
    static constexpr UINT kMaxSlots = 8u;

    ScarlettGpuFrameTimestampTracker() = default;
    ScarlettGpuFrameTimestampTracker(const ScarlettGpuFrameTimestampTracker&) = delete;
    ScarlettGpuFrameTimestampTracker& operator=(const ScarlettGpuFrameTimestampTracker&) = delete;

    HRESULT Initialize(ID3D12Device* device, ID3D12CommandQueue* queue, UINT slotCount) noexcept
    {
        Shutdown();
        if (!device || !queue || slotCount == 0u || slotCount > kMaxSlots) {
            return E_INVALIDARG;
        }
        UINT64 freqHz = 0ull;
        HRESULT hr = queue->GetTimestampFrequency(&freqHz);
        if (FAILED(hr)) {
            return hr;
        }
        if (freqHz == 0ull) {
            return DXGI_ERROR_UNSUPPORTED;
        }

        const UINT queryCount = slotCount * 2u;
        Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap;
        const D3D12_QUERY_HEAP_DESC queryDesc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, queryCount, 0u};
        hr = device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(heap.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }

        const D3D12_HEAP_PROPERTIES rbHeap{
            D3D12_HEAP_TYPE_READBACK,
            D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN,
            1u,
            1u,
        };
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbDesc.Width = UINT64{queryCount} * sizeof(UINT64);
        rbDesc.Height = 1u;
        rbDesc.DepthOrArraySize = 1u;
        rbDesc.MipLevels = 1u;
        rbDesc.Format = DXGI_FORMAT_UNKNOWN;
        rbDesc.SampleDesc = {1u, 0u};
        rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Microsoft::WRL::ComPtr<ID3D12Resource> readback;
        hr = device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(readback.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }

        const D3D12_RANGE readRange{0u, static_cast<SIZE_T>(rbDesc.Width)};
        void* mapped = nullptr;
        hr = readback->Map(0, &readRange, &mapped);
        if (FAILED(hr) || !mapped) {
            return FAILED(hr) ? hr : E_POINTER;
        }
        mappedReadback_ = static_cast<const unsigned char*>(mapped);
        queryHeap_ = std::move(heap);
        readback_ = std::move(readback);
        frequencyHz_ = freqHz;
        slotCount_ = slotCount;
        enabled_ = true;
        ResetTracking();
        GetScarlettGpuTimestampProfile().gpuFrequencyHz.store(freqHz, std::memory_order_relaxed);
        return S_OK;
    }

    void Shutdown() noexcept
    {
        enabled_ = false;
        frequencyHz_ = 0ull;
        slotCount_ = 0u;
        ResetTracking();
        if (mappedReadback_) {
            const D3D12_RANGE noWrite{0u, 0u};
            readback_->Unmap(0u, &noWrite);
            mappedReadback_ = nullptr;
        }
        readback_.Reset();
        queryHeap_.Reset();
    }

    void DetachResourcesOnAbandon() noexcept
    {
        enabled_ = false;
        frequencyHz_ = 0ull;
        slotCount_ = 0u;
        ResetTracking();
        mappedReadback_ = nullptr;
        static_cast<void>(readback_.Detach());
        static_cast<void>(queryHeap_.Detach());
    }

    void ResetTracking() noexcept
    {
        for (auto& meta : slotMeta_) {
            meta = {};
        }
        hasLastRetiredEndTick_ = false;
        lastRetiredEndTick_ = 0ull;
        lastRetiredSeq_ = 0ull;
    }

    [[nodiscard]] bool IsEnabled() const noexcept { return enabled_; }
    [[nodiscard]] UINT64 GetFrequencyHz() const noexcept { return frequencyHz_; }

    void RecordBegin(ID3D12GraphicsCommandList* commands, UINT slotIndex) noexcept
    {
        if (!enabled_ || !commands || slotIndex >= slotCount_) {
            return;
        }
        commands->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slotIndex * 2u);
    }

    void RecordEndAndResolve(ID3D12GraphicsCommandList* commands, UINT slotIndex) noexcept
    {
        if (!enabled_ || !commands || slotIndex >= slotCount_) {
            return;
        }
        const UINT baseQuery = slotIndex * 2u;
        commands->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, baseQuery + 1u);
        commands->ResolveQueryData(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                                   baseQuery, 2u, readback_.Get(),
                                   UINT64{baseQuery} * sizeof(UINT64));
    }

    void MarkSlotSubmitted(UINT slotIndex, bool is3dFrame) noexcept
    {
        if (!enabled_ || slotIndex >= slotCount_) {
            return;
        }
        auto& meta = slotMeta_[slotIndex];
        meta.seq = ++nextSeq_;
        meta.is3dFrame = is3dFrame;
        meta.activeGpuTicks = 0ull;
        meta.submitCount = 0u;
        meta.hasActiveGpuTicks = false;
        meta.recorded = true;
    }

    void MarkSlotSubmittedWithActive(UINT slotIndex, bool is3dFrame,
                                     UINT64 activeGpuTicks, UINT32 submitCount = 1u) noexcept
    {
        if (!enabled_ || slotIndex >= slotCount_) {
            return;
        }
        auto& meta = slotMeta_[slotIndex];
        meta.seq = ++nextSeq_;
        meta.is3dFrame = is3dFrame;
        meta.activeGpuTicks = activeGpuTicks;
        meta.submitCount = submitCount;
        meta.hasActiveGpuTicks = true;
        meta.recorded = true;
    }

    bool ConsumeCompletedSlot(UINT slotIndex,
                              UINT64* outFrameTicks = nullptr,
                              UINT64* outCopyTicks = nullptr) noexcept
    {
        if (outFrameTicks) {
            *outFrameTicks = 0ull;
        }
        if (outCopyTicks) {
            *outCopyTicks = 0ull;
        }
        if (!enabled_ || slotIndex >= slotCount_ || !slotMeta_[slotIndex].recorded) {
            return false;
        }
        const SlotMeta meta = slotMeta_[slotIndex];
        slotMeta_[slotIndex].recorded = false;

        const SIZE_T byteOffset = static_cast<SIZE_T>(slotIndex) * 2u * sizeof(UINT64);
        UINT64 ticks[2]{0ull, 0ull};
        std::memcpy(ticks, mappedReadback_ + byteOffset, sizeof(ticks));

        const UINT64 startTick = ticks[0];
        const UINT64 endTick = ticks[1];
        const UINT64 copyTicks = (endTick >= startTick) ? (endTick - startTick) : 0ull;
        if (outCopyTicks) {
            *outCopyTicks = copyTicks;
        }
        if (meta.hasActiveGpuTicks) {
            GetScarlettGpuTimestampProfile().RecordFrameActiveGpuTicks(
                frequencyHz_, meta.activeGpuTicks, meta.submitCount, meta.is3dFrame);
        }

        bool emittedDelta = false;
        if (hasLastRetiredEndTick_ &&
            meta.seq == lastRetiredSeq_ + 1ull &&
            endTick >= lastRetiredEndTick_) {
            const UINT64 frameTicks = endTick - lastRetiredEndTick_;
            if (outFrameTicks) {
                *outFrameTicks = frameTicks;
            }
            GetScarlettGpuTimestampProfile().RecordFrameDelta(
                frequencyHz_, frameTicks, copyTicks, meta.is3dFrame);
            emittedDelta = true;
        }
        lastRetiredEndTick_ = endTick;
        lastRetiredSeq_ = meta.seq;
        hasLastRetiredEndTick_ = true;
        return emittedDelta;
    }

    // Call only after all in-flight GPU work for all slots has retired.
    void DrainCompletedSlots() noexcept
    {
        if (!enabled_) {
            return;
        }
        for (UINT pass = 0u; pass < slotCount_; ++pass) {
            UINT bestIndex = slotCount_;
            UINT64 bestSeq = (std::numeric_limits<UINT64>::max)();
            for (UINT i = 0u; i < slotCount_; ++i) {
                if (slotMeta_[i].recorded && slotMeta_[i].seq < bestSeq) {
                    bestSeq = slotMeta_[i].seq;
                    bestIndex = i;
                }
            }
            if (bestIndex >= slotCount_) {
                break;
            }
            static_cast<void>(ConsumeCompletedSlot(bestIndex));
        }
    }

private:
    struct SlotMeta {
        UINT64 seq = 0ull;
        UINT64 activeGpuTicks = 0ull;
        UINT32 submitCount = 0u;
        bool is3dFrame = false;
        bool recorded = false;
        bool hasActiveGpuTicks = false;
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

// Lightweight per-slot, per-submit GPU active duration ring.
// Each submit inside a frame brackets its GPU work with BeginSubmit/EndSubmit
// (2 timestamp queries per submit). When the frame slot retires, ConsumeCompletedSlot
// sums each submit's active duration (excluding inter-submit GPU idle gaps) and
// publishes activeGpuTicks into ScarlettGpuTimestampProfile.
class ScarlettGpuSubmitActiveTracker {
public:
    static constexpr UINT kMaxSlots = ScarlettGpuFrameTimestampTracker::kMaxSlots;
    static constexpr UINT kMaxSubmitsPerSlot = 128u;

    ScarlettGpuSubmitActiveTracker() = default;
    ScarlettGpuSubmitActiveTracker(const ScarlettGpuSubmitActiveTracker&) = delete;
    ScarlettGpuSubmitActiveTracker& operator=(const ScarlettGpuSubmitActiveTracker&) = delete;

    HRESULT Initialize(ID3D12Device* device, ID3D12CommandQueue* queue,
                       UINT slotCount, UINT maxSubmitsPerSlot = kMaxSubmitsPerSlot) noexcept
    {
        Shutdown();
        if (!device || !queue || slotCount == 0u || slotCount > kMaxSlots ||
            maxSubmitsPerSlot == 0u || maxSubmitsPerSlot > kMaxSubmitsPerSlot) {
            return E_INVALIDARG;
        }
        UINT64 freqHz = 0ull;
        HRESULT hr = queue->GetTimestampFrequency(&freqHz);
        if (FAILED(hr)) {
            return hr;
        }
        if (freqHz == 0ull) {
            return DXGI_ERROR_UNSUPPORTED;
        }

        const UINT queryCount = slotCount * maxSubmitsPerSlot * 2u;
        Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap;
        const D3D12_QUERY_HEAP_DESC queryDesc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, queryCount, 0u};
        hr = device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(heap.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }

        const D3D12_HEAP_PROPERTIES rbHeap{
            D3D12_HEAP_TYPE_READBACK,
            D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN,
            1u,
            1u,
        };
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbDesc.Width = UINT64{queryCount} * sizeof(UINT64);
        rbDesc.Height = 1u;
        rbDesc.DepthOrArraySize = 1u;
        rbDesc.MipLevels = 1u;
        rbDesc.Format = DXGI_FORMAT_UNKNOWN;
        rbDesc.SampleDesc = {1u, 0u};
        rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Microsoft::WRL::ComPtr<ID3D12Resource> readback;
        hr = device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(readback.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }

        const D3D12_RANGE readRange{0u, static_cast<SIZE_T>(rbDesc.Width)};
        void* mapped = nullptr;
        hr = readback->Map(0, &readRange, &mapped);
        if (FAILED(hr) || !mapped) {
            return FAILED(hr) ? hr : E_POINTER;
        }
        mappedReadback_ = static_cast<const unsigned char*>(mapped);
        queryHeap_ = std::move(heap);
        readback_ = std::move(readback);
        frequencyHz_ = freqHz;
        slotCount_ = slotCount;
        maxSubmitsPerSlot_ = maxSubmitsPerSlot;
        enabled_ = true;
        ResetSlots();
        return S_OK;
    }

    void Shutdown() noexcept
    {
        enabled_ = false;
        frequencyHz_ = 0ull;
        slotCount_ = 0u;
        maxSubmitsPerSlot_ = 0u;
        ResetSlots();
        if (mappedReadback_) {
            const D3D12_RANGE noWrite{0u, 0u};
            readback_->Unmap(0u, &noWrite);
            mappedReadback_ = nullptr;
        }
        readback_.Reset();
        queryHeap_.Reset();
    }

    void ResetSlots() noexcept
    {
        for (auto& s : slots_) {
            s = {};
        }
    }

    [[nodiscard]] bool IsEnabled() const noexcept { return enabled_; }
    [[nodiscard]] UINT64 GetFrequencyHz() const noexcept { return frequencyHz_; }

    bool RecordBeginSubmit(ID3D12GraphicsCommandList* commands, UINT slotIndex, UINT& outSubmitIndex) noexcept
    {
        outSubmitIndex = 0u;
        if (!enabled_ || !commands || slotIndex >= slotCount_) {
            return false;
        }
        auto& slot = slots_[slotIndex];
        if (slot.recordedCount >= maxSubmitsPerSlot_) {
            return false;
        }
        const UINT submitIdx = slot.recordedCount++;
        const UINT queryIndex = (slotIndex * maxSubmitsPerSlot_ + submitIdx) * 2u;
        commands->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryIndex);
        outSubmitIndex = submitIdx;
        return true;
    }

    void RecordEndAndResolveSubmit(ID3D12GraphicsCommandList* commands, UINT slotIndex, UINT submitIndex) noexcept
    {
        if (!enabled_ || !commands || slotIndex >= slotCount_ || submitIndex >= maxSubmitsPerSlot_) {
            return;
        }
        const UINT baseQuery = (slotIndex * maxSubmitsPerSlot_ + submitIndex) * 2u;
        commands->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, baseQuery + 1u);
        commands->ResolveQueryData(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                                   baseQuery, 2u, readback_.Get(),
                                   UINT64{baseQuery} * sizeof(UINT64));
    }

    bool ConsumeCompletedSlot(UINT slotIndex, bool is3dFrame,
                              UINT64* outActiveTicks = nullptr,
                              UINT32* outSubmitCount = nullptr) noexcept
    {
        if (outActiveTicks) {
            *outActiveTicks = 0ull;
        }
        if (outSubmitCount) {
            *outSubmitCount = 0u;
        }
        if (!enabled_ || slotIndex >= slotCount_) {
            return false;
        }
        auto& slot = slots_[slotIndex];
        const UINT count = slot.recordedCount;
        slot.recordedCount = 0u;
        if (count == 0u) {
            return false;
        }
        UINT64 activeSum = 0ull;
        const UINT slotBaseQuery = slotIndex * maxSubmitsPerSlot_ * 2u;
        for (UINT i = 0u; i < count; ++i) {
            const SIZE_T byteOffset = static_cast<SIZE_T>(slotBaseQuery + i * 2u) * sizeof(UINT64);
            UINT64 ticks[2]{0ull, 0ull};
            std::memcpy(ticks, mappedReadback_ + byteOffset, sizeof(ticks));
            if (ticks[1] >= ticks[0]) {
                activeSum += (ticks[1] - ticks[0]);
            }
        }
        if (outActiveTicks) {
            *outActiveTicks = activeSum;
        }
        if (outSubmitCount) {
            *outSubmitCount = count;
        }
        GetScarlettGpuTimestampProfile().RecordFrameActiveGpuTicks(
            frequencyHz_, activeSum, count, is3dFrame);
        return true;
    }

private:
    struct SlotState {
        UINT recordedCount = 0u;
    };

    Microsoft::WRL::ComPtr<ID3D12QueryHeap> queryHeap_;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback_;
    const unsigned char* mappedReadback_ = nullptr;
    std::array<SlotState, kMaxSlots> slots_{};
    UINT64 frequencyHz_ = 0ull;
    UINT slotCount_ = 0u;
    UINT maxSubmitsPerSlot_ = 0u;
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

    // The caller owns the CPU allocation and must synchronize its lifetime
    // and accesses through SubmitAndPublish. Page and value snapshots detect
    // changes but cannot identify a recycled heap slot with the same bytes.
    // nodeMask identifies the list's node when creating query and buffer objects.
    HRESULT Record(ID3D12GraphicsCommandList* list, std::uintptr_t titleAddress,
                   UINT64 word1, UINT64 word2, UINT selector, UINT nodeMask = 0,
                   bool mockFastPath = false)
    {
        (void)word1;
        if ((word2 != 0 && word2 != 0x800) || (selector != 0 && selector != 1)) {
            return E_NOTIMPL;
        }
        if (!list || (list_ && list_.Get() != list) || attemptedSubmission_) {
            return E_INVALIDARG;
        }
        const auto type = list->GetType();
        if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
            return E_INVALIDARG;
        }
        if (list_ && nodeMask != nodeMask_) {
            return E_INVALIDARG;
        }
        if (mockFastPath) {
            if (!titleAddress || titleAddress % alignof(UINT64) != 0 ||
                titleAddress > (std::numeric_limits<std::uintptr_t>::max)() - (sizeof(UINT64) - 1)) {
                return E_INVALIDARG;
            }
            const std::uintptr_t resolved = ResolveTimestampAddress(titleAddress);
            if (!resolved || resolved % alignof(UINT64) != 0 ||
                resolved > (std::numeric_limits<std::uintptr_t>::max)() - (sizeof(UINT64) - 1)) {
                return E_INVALIDARG;
            }
            try {
                mockTargets_.push_back(resolved);
            } catch (const std::bad_alloc&) {
                return E_OUTOFMEMORY;
            } catch (const std::length_error&) {
                return E_OUTOFMEMORY;
            }
            list_ = list;
            nodeMask_ = nodeMask;
            return S_OK;
        }
        Target target{};
        const HRESULT targetHr = CaptureTarget(titleAddress, target);
        if (FAILED(targetHr)) {
            return targetHr;
        }
        const HRESULT chunkHr = EnsureActiveChunk(list, nodeMask);
        if (FAILED(chunkHr)) {
            return chunkHr;
        }

        auto& chunk = chunks_[activeChunkCount_ - 1];
        const UINT index = chunk.count++;
        chunk.targets[index] = target;
        list_ = list;
        nodeMask_ = nodeMask;
        list->EndQuery(chunk.queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index);
        list->ResolveQueryData(chunk.queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index, 1,
                               chunk.readback.Get(), UINT64{index} * sizeof(UINT64));
        return S_OK;
    }

    [[nodiscard]] bool HasTimestamps() const noexcept { return activeChunkCount_ > 0 || !mockTargets_.empty(); }

    // Call after successful native Reset, or when discarding a list that
    // will never be submitted again. Reuses pooled query/readback chunks
    // across recordings instead of recreating them on every ResetX.
    void Reset() noexcept
    {
        for (std::size_t i = 0; i < activeChunkCount_; ++i) {
            chunks_[i].count = 0;
        }
        if (chunks_.size() > kMaxPooledChunks) {
            chunks_.resize(kMaxPooledChunks);
        }
        activeChunkCount_ = 0;
        if (mockTargets_.capacity() > 256u) {
            std::vector<std::uintptr_t>{}.swap(mockTargets_);
        } else {
            mockTargets_.clear();
        }
        list_ = nullptr;
        nodeMask_ = 0;
        attemptedSubmission_ = false;
    }

    // Use at a queue submission boundary where the caller can wait and
    // publish before the title consumes the results. Pass the parallel batch
    // array in native list order. Use nullptr for lists without timestamps.
    // The caller serializes list Reset and any other submissions or CPU
    // activity that can touch the same addresses. Other keepAlive objects
    // (including allocators) follow the existing submission contract.
    //
    // Each timestamp-bearing recording is submitted once. If Execute is
    // attempted and fails, it may have enqueued the lists before a Signal
    // failure. The queuing helper retains the GPU resources in that case.
    static HRESULT SubmitAndPublish(ScarlettCommandSubmission& submission,
                                    std::span<ID3D12CommandList* const> lists,
                                    std::span<ScarlettTimestampReadback* const> batches,
                                    std::span<IUnknown* const> keepAlive = {},
                                    bool allowMockFastPath = false,
                                    bool listDevicesPrevalidated = false,
                                    bool keepAliveAlreadyDeduplicated = false,
                                    SubmissionTimings* timings = nullptr)
    {
        if (lists.empty() || lists.size() != batches.size() || lists.size() > UINT_MAX) {
            return E_INVALIDARG;
        }
        bool anyTimestamps = false;
        for (const auto* batch : batches) {
            if (batch && batch->HasTimestamps()) {
                anyTimestamps = true;
                break;
            }
        }
        if (!anyTimestamps) {
            return submission.Execute(
                static_cast<UINT>(lists.size()),
                lists.data(),
                nullptr,
                keepAlive,
                listDevicesPrevalidated,
                keepAliveAlreadyDeduplicated,
                timings);
        }
        std::vector<IUnknown*> retained;
        try {
            retained.assign(keepAlive.begin(), keepAlive.end());
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (const std::length_error&) {
            return E_OUTOFMEMORY;
        }
        return SubmitAndPublish(
            submission,
            lists,
            batches,
            retained,
            allowMockFastPath,
            listDevicesPrevalidated,
            keepAliveAlreadyDeduplicated,
            timings);
    }

    // Zero-copy overload: appends timestamp query/readback objects directly into caller's
    // scratch keepAlive vector without duplicating the existing keepAlive entries.
    static HRESULT SubmitAndPublish(ScarlettCommandSubmission& submission,
                                    std::span<ID3D12CommandList* const> lists,
                                    std::span<ScarlettTimestampReadback* const> batches,
                                    std::vector<IUnknown*>& keepAliveInOut,
                                    bool allowMockFastPath = false,
                                    bool listDevicesPrevalidated = false,
                                    bool keepAliveAlreadyDeduplicated = false,
                                    SubmissionTimings* timings = nullptr,
                                    UINT64* completionValue = nullptr)
    {
        if (completionValue) {
            *completionValue = 0;
        }
        if (lists.empty() || lists.size() != batches.size() || lists.size() > UINT_MAX) {
            return E_INVALIDARG;
        }

        const std::size_t origKeepAliveSize = keepAliveInOut.size();
        if (allowMockFastPath) {
            const uint64_t gatherStart = timings ? QueryTicks() : 0ull;
            static thread_local std::vector<std::uintptr_t> tlMockTargets;
            tlMockTargets.clear();
            struct MockTargetsGuard {
                std::vector<std::uintptr_t>& targets;
                ~MockTargetsGuard() noexcept
                {
                    if (targets.capacity() > 1024u) {
                        std::vector<std::uintptr_t>{}.swap(targets);
                    } else {
                        targets.clear();
                    }
                }
            } mockGuard{tlMockTargets};
            try {
                for (std::size_t i = 0; i < lists.size(); ++i) {
                    const auto* batch = batches[i];
                    if (!batch || !batch->HasTimestamps()) {
                        continue;
                    }
                    if (batch->list_.Get() != lists[i] || batch->attemptedSubmission_ ||
                        std::find(batches.begin(), batches.begin() + i, batch) != batches.begin() + i) {
                        keepAliveInOut.resize(origKeepAliveSize);
                        if (timings) {
                            const uint64_t gatherEnd = QueryTicks();
                            if (gatherEnd >= gatherStart) {
                                timings->timestampPublishTicks += (gatherEnd - gatherStart);
                            }
                        }
                        return E_INVALIDARG;
                    }
                    for (std::size_t c = 0; c < batch->activeChunkCount_; ++c) {
                        const auto& chunk = batch->chunks_[c];
                        keepAliveInOut.push_back(chunk.queries.Get());
                        keepAliveInOut.push_back(chunk.readback.Get());
                        for (UINT index = 0; index < chunk.count; ++index) {
                            tlMockTargets.push_back(chunk.targets[index].address);
                        }
                    }
                    if (!batch->mockTargets_.empty()) {
                        tlMockTargets.insert(tlMockTargets.end(),
                                             batch->mockTargets_.begin(),
                                             batch->mockTargets_.end());
                    }
                }
            } catch (const std::bad_alloc&) {
                keepAliveInOut.resize(origKeepAliveSize);
                if (timings) {
                    const uint64_t gatherEnd = QueryTicks();
                    if (gatherEnd >= gatherStart) {
                        timings->timestampPublishTicks += (gatherEnd - gatherStart);
                    }
                }
                return E_OUTOFMEMORY;
            } catch (const std::length_error&) {
                keepAliveInOut.resize(origKeepAliveSize);
                if (timings) {
                    const uint64_t gatherEnd = QueryTicks();
                    if (gatherEnd >= gatherStart) {
                        timings->timestampPublishTicks += (gatherEnd - gatherStart);
                    }
                }
                return E_OUTOFMEMORY;
            }
            if (timings) {
                const uint64_t gatherEnd = QueryTicks();
                if (gatherEnd >= gatherStart) {
                    timings->timestampPublishTicks += (gatherEnd - gatherStart);
                }
            }

            if (tlMockTargets.empty()) {
                return submission.Execute(
                    static_cast<UINT>(lists.size()),
                    lists.data(),
                    completionValue,
                    keepAliveInOut,
                    listDevicesPrevalidated,
                    keepAliveAlreadyDeduplicated,
                    timings);
            }
            for (auto* batch : batches) {
                if (batch && batch->HasTimestamps()) {
                    batch->attemptedSubmission_ = true;
                }
            }
            const HRESULT hr = submission.Execute(
                static_cast<UINT>(lists.size()),
                lists.data(),
                completionValue,
                keepAliveInOut,
                listDevicesPrevalidated,
                keepAliveAlreadyDeduplicated,
                timings);
            if (FAILED(hr)) {
                return hr;
            }

            const uint64_t pubStart = timings ? QueryTicks() : 0ull;
            UINT64 timestamp = AllocateMonotonicMockTimestamps(tlMockTargets.size());
            for (const std::uintptr_t address : tlMockTargets) {
                static_cast<void>(WriteTimestampGuarded(address, timestamp++));
            }
            MemoryBarrier();
            if (timings) {
                const uint64_t pubEnd = QueryTicks();
                if (pubEnd >= pubStart) {
                    timings->timestampPublishTicks += (pubEnd - pubStart);
                }
            }
            return S_OK;
        }

        const uint64_t preVerifyStart = timings ? QueryTicks() : 0ull;
        std::vector<Publication> publications;
        std::vector<std::uintptr_t> mockFallbackTargets;
        try {
            for (std::size_t i = 0; i < lists.size(); ++i) {
                const auto* batch = batches[i];
                if (!batch || !batch->HasTimestamps()) {
                    continue;
                }
                if (batch->list_.Get() != lists[i] || batch->attemptedSubmission_ ||
                    std::find(batches.begin(), batches.begin() + i, batch) != batches.begin() + i) {
                    keepAliveInOut.resize(origKeepAliveSize);
                    if (timings) {
                        const uint64_t preVerifyEnd = QueryTicks();
                        if (preVerifyEnd >= preVerifyStart) {
                            timings->timestampPublishTicks += (preVerifyEnd - preVerifyStart);
                        }
                    }
                    return E_INVALIDARG;
                }
                for (std::size_t c = 0; c < batch->activeChunkCount_; ++c) {
                    const auto& chunk = batch->chunks_[c];
                    keepAliveInOut.push_back(chunk.queries.Get());
                    keepAliveInOut.push_back(chunk.readback.Get());
                    for (UINT index = 0; index < chunk.count; ++index) {
                        const auto& target = chunk.targets[index];
                        const HRESULT hr = VerifySnapshot(target, false);
                        if (FAILED(hr)) {
                            keepAliveInOut.resize(origKeepAliveSize);
                            if (timings) {
                                const uint64_t preVerifyEnd = QueryTicks();
                                if (preVerifyEnd >= preVerifyStart) {
                                    timings->timestampPublishTicks += (preVerifyEnd - preVerifyStart);
                                }
                            }
                            return hr;
                        }
                        publications.push_back({target, 0});
                    }
                }
                if (!batch->mockTargets_.empty()) {
                    mockFallbackTargets.insert(mockFallbackTargets.end(),
                                               batch->mockTargets_.begin(),
                                               batch->mockTargets_.end());
                }
            }
        } catch (const std::bad_alloc&) {
            keepAliveInOut.resize(origKeepAliveSize);
            if (timings) {
                const uint64_t preVerifyEnd = QueryTicks();
                if (preVerifyEnd >= preVerifyStart) {
                    timings->timestampPublishTicks += (preVerifyEnd - preVerifyStart);
                }
            }
            return E_OUTOFMEMORY;
        } catch (const std::length_error&) {
            keepAliveInOut.resize(origKeepAliveSize);
            if (timings) {
                const uint64_t preVerifyEnd = QueryTicks();
                if (preVerifyEnd >= preVerifyStart) {
                    timings->timestampPublishTicks += (preVerifyEnd - preVerifyStart);
                }
            }
            return E_OUTOFMEMORY;
        }
        if (timings) {
            const uint64_t preVerifyEnd = QueryTicks();
            if (preVerifyEnd >= preVerifyStart) {
                timings->timestampPublishTicks += (preVerifyEnd - preVerifyStart);
            }
        }

        if (publications.empty() && mockFallbackTargets.empty()) {
            return submission.Execute(
                static_cast<UINT>(lists.size()),
                lists.data(),
                nullptr,
                keepAliveInOut,
                listDevicesPrevalidated,
                keepAliveAlreadyDeduplicated,
                timings);
        }
        for (auto* batch : batches) {
            if (batch && batch->HasTimestamps()) {
                batch->attemptedSubmission_ = true;
            }
        }
        UINT64 fenceValue = 0;
        HRESULT hr = submission.Execute(
            static_cast<UINT>(lists.size()),
            lists.data(),
            publications.empty() && !completionValue ? nullptr : &fenceValue,
            keepAliveInOut,
            listDevicesPrevalidated,
            keepAliveAlreadyDeduplicated,
            timings);
        if (FAILED(hr)) {
            return hr;
        }
        if (completionValue) {
            *completionValue = fenceValue;
        }
        const uint64_t postStart = timings ? QueryTicks() : 0ull;
        auto recordPostTicks = [&]() noexcept {
            if (timings) {
                const uint64_t postEnd = QueryTicks();
                if (postEnd >= postStart) {
                    timings->timestampPublishTicks += (postEnd - postStart);
                }
            }
        };
        if (!publications.empty()) {
            // Title-address publication is synchronous by contract. The
            // Present timing ring is independent and never enters this path.
            UINT64 waitTicks = 0;
            hr = submission.WaitForCompletion(fenceValue, &waitTicks);
            if (waitTicks) {
                auto& profile = GetScarlettGpuTimestampProfile();
                ScarlettSubmissionWaitProfile::Record(profile.synchronousReadbackWaits,
                    profile.synchronousReadbackWaitTicks, profile.maxSynchronousReadbackWaitTicks, waitTicks);
            }
            if (FAILED(hr)) {
                recordPostTicks();
                return hr;
            }

            std::size_t publicationIndex = 0;
            for (const auto* batch : batches) {
                if (!batch) {
                    continue;
                }
                for (std::size_t c = 0; c < batch->activeChunkCount_; ++c) {
                    const auto& chunk = batch->chunks_[c];
                    const D3D12_RANGE readRange{0, SIZE_T{chunk.count} * sizeof(UINT64)};
                    void* mapped = nullptr;
                    hr = chunk.readback->Map(0, &readRange, &mapped);
                    if (FAILED(hr)) {
                        recordPostTicks();
                        return hr;
                    }
                    const auto* values = static_cast<const UINT64*>(mapped);
                    for (UINT index = 0; index < chunk.count; ++index) {
                        publications[publicationIndex++].value = values[index];
                    }
                    const D3D12_RANGE writtenRange{0, 0};
                    chunk.readback->Unmap(0, &writtenRange);
                }
            }

            // Revalidate the entire batch before storing any results. Repeated
            // addresses publish in list and recording order, so the last wins.
            for (const auto& item : publications) {
                hr = VerifySnapshot(item.target, false);
                if (FAILED(hr)) {
                    recordPostTicks();
                    return hr;
                }
            }
            for (const auto& item : publications) {
                std::memcpy(reinterpret_cast<void*>(item.target.address), &item.value, sizeof(item.value));
            }
            if (publications.size() >= 2u) {
                UINT64 minTick = publications[0].value;
                UINT64 maxTick = publications[0].value;
                for (std::size_t i = 1u; i < publications.size(); ++i) {
                    if (publications[i].value < minTick) {
                        minTick = publications[i].value;
                    }
                    if (publications[i].value > maxTick) {
                        maxTick = publications[i].value;
                    }
                }
                auto& gpuProfile = GetScarlettGpuTimestampProfile();
                gpuProfile.RecordReadbackDelta(submission.TimestampFrequencyHz(), maxTick - minTick);
            }
        }
        if (!mockFallbackTargets.empty()) {
            UINT64 timestamp = AllocateMonotonicMockTimestamps(mockFallbackTargets.size());
            for (const std::uintptr_t address : mockFallbackTargets) {
                static_cast<void>(WriteTimestampGuarded(address, timestamp++));
            }
            MemoryBarrier();
        }
        recordPostTicks();
        return S_OK;
    }

private:
    static constexpr UINT kQueriesPerChunk = 64;
    static constexpr std::size_t kMaxPooledChunks = 4;

    static uint64_t QueryTicks() noexcept
    {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return now.QuadPart > 0 ? static_cast<uint64_t>(now.QuadPart) : 0ull;
    }

    static UINT64 AllocateMonotonicMockTimestamps(std::size_t count) noexcept
    {
        static const UINT64 qpcFreq = []() noexcept {
            LARGE_INTEGER freq{};
            return (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0)
                ? static_cast<UINT64>(freq.QuadPart)
                : 10'000'000ull;
        }();
        static std::atomic<UINT64> s_lastTimestamp{0ull};

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const UINT64 rawTicks = (now.QuadPart > 0) ? static_cast<UINT64>(now.QuadPart) : 1ull;
        constexpr UINT64 kTargetHz = 100'000'000ull;
        const UINT64 scaled = (rawTicks / qpcFreq) * kTargetHz +
                              ((rawTicks % qpcFreq) * kTargetHz) / qpcFreq;
        const UINT64 candidate = (scaled > 0ull) ? scaled : 1ull;
        const UINT64 span = (count > 0u) ? static_cast<UINT64>(count) : 1ull;

        UINT64 prev = s_lastTimestamp.load(std::memory_order_relaxed);
        for (;;) {
            const UINT64 first = (candidate > prev) ? candidate : (prev + 1ull);
            const UINT64 last = first + (span - 1ull);
            if (s_lastTimestamp.compare_exchange_weak(prev, last, std::memory_order_relaxed)) {
                return first;
            }
        }
    }

    static bool WriteTimestampGuarded(std::uintptr_t address, UINT64 value) noexcept
    {
        __try {
            *reinterpret_cast<volatile UINT64*>(address) = value;
            return true;
        } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
                    GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ||
                    GetExceptionCode() == EXCEPTION_GUARD_PAGE
                        ? EXCEPTION_EXECUTE_HANDLER
                        : EXCEPTION_CONTINUE_SEARCH) {
            return false;
        }
    }

    struct Target {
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

    static std::uintptr_t ResolveTimestampAddress(std::uintptr_t address) noexcept
    {
        if (!address) {
            return 0;
        }
        using TranslateAliasFn = UINT64(WINAPI*)(UINT64);
        static std::atomic<TranslateAliasFn> s_fn{nullptr};
        TranslateAliasFn fn = s_fn.load(std::memory_order_acquire);
        if (!fn) {
            HMODULE hXmem = GetModuleHandleW(L"xmem.dll");
            if (hXmem) {
                fn = reinterpret_cast<TranslateAliasFn>(
                    GetProcAddress(hXmem, "XMemCompatTranslateAliasAddress"));
                if (fn) {
                    s_fn.store(fn, std::memory_order_release);
                }
            }
        }
        return fn ? static_cast<std::uintptr_t>(fn(static_cast<UINT64>(address))) : address;
    }

    static HRESULT CaptureTarget(std::uintptr_t address, Target& target)
    {
        if (!address || address % alignof(UINT64) != 0 ||
            address > (std::numeric_limits<std::uintptr_t>::max)() - (sizeof(UINT64) - 1)) {
            return E_INVALIDARG;
        }
        const std::uintptr_t resolved = ResolveTimestampAddress(address);
        if (!resolved || resolved % alignof(UINT64) != 0 ||
            resolved > (std::numeric_limits<std::uintptr_t>::max)() - (sizeof(UINT64) - 1)) {
            return E_INVALIDARG;
        }
        MEMORY_BASIC_INFORMATION region{};
        const auto* pointer = reinterpret_cast<const void*>(resolved);
        if (!VirtualQuery(pointer, &region, sizeof(region)) || region.State != MEM_COMMIT ||
            (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0 || region.RegionSize < sizeof(UINT64)) {
            return E_POINTER;
        }
        const DWORD baseProtect = region.Protect & 0xFFu;
        if (baseProtect != PAGE_READWRITE && baseProtect != PAGE_EXECUTE_READWRITE) {
            return E_POINTER;
        }
        const auto regionBase = reinterpret_cast<std::uintptr_t>(region.BaseAddress);
        if (resolved < regionBase || resolved - regionBase > region.RegionSize - sizeof(UINT64)) {
            return E_POINTER;
        }
        UINT64 oldValue = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), pointer, &oldValue, sizeof(oldValue), nullptr)) {
            return E_POINTER;
        }
        target = {resolved, region.AllocationBase, oldValue};
        return S_OK;
    }

    static HRESULT VerifySnapshot(const Target& target, bool allowValueChange = false)
    {
        Target current{};
        const HRESULT hr = CaptureTarget(target.address, current);
        if (FAILED(hr)) {
            return hr;
        }
        const bool valueOk = allowValueChange || current.originalValue == target.originalValue;
        return (current.allocation == target.allocation && valueOk)
            ? S_OK : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }

    HRESULT EnsureActiveChunk(ID3D12GraphicsCommandList* list, UINT nodeMask)
    {
        if (activeChunkCount_ > 0 && chunks_[activeChunkCount_ - 1].count < kQueriesPerChunk) {
            return S_OK;
        }
        if (activeChunkCount_ == 0 && !chunks_.empty()) {
            bool compatible = (nodeMask == poolNodeMask_);
            if (compatible) {
                Microsoft::WRL::ComPtr<ID3D12Device> device;
                Microsoft::WRL::ComPtr<IUnknown> identity;
                if (FAILED(list->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) ||
                    FAILED(device.As(&identity)) ||
                    identity.Get() != poolDeviceIdentity_.Get()) {
                    compatible = false;
                }
            }
            if (!compatible) {
                chunks_.clear();
                poolDeviceIdentity_.Reset();
                poolNodeMask_ = 0;
            }
        }
        if (activeChunkCount_ < chunks_.size()) {
            chunks_[activeChunkCount_].count = 0;
            ++activeChunkCount_;
            return S_OK;
        }
        const HRESULT hr = AddChunk(list, nodeMask);
        if (SUCCEEDED(hr)) {
            ++activeChunkCount_;
        }
        return hr;
    }

    HRESULT AddChunk(ID3D12GraphicsCommandList* list, UINT nodeMask)
    {
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        HRESULT hr = list->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
        Microsoft::WRL::ComPtr<IUnknown> identity;
        if (chunks_.empty()) {
            hr = device.As(&identity);
            if (FAILED(hr)) {
                return hr;
            }
        }
        Chunk chunk{};
        const D3D12_QUERY_HEAP_DESC queryDesc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kQueriesPerChunk, nodeMask};
        hr = device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(chunk.queries.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
        const UINT heapNodeMask = nodeMask ? nodeMask : 1;
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                          D3D12_MEMORY_POOL_UNKNOWN, heapNodeMask, heapNodeMask};
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = UINT64{kQueriesPerChunk} * sizeof(UINT64);
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(chunk.readback.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
        static_cast<void>(chunk.readback->SetName(L"ScarlettTimestampReadback"));
        try {
            chunks_.push_back(std::move(chunk));
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (const std::length_error&) {
            return E_OUTOFMEMORY;
        }
        if (identity) {
            poolDeviceIdentity_ = std::move(identity);
            poolNodeMask_ = nodeMask;
        }
        return S_OK;
    }

    std::vector<Chunk> chunks_;
    std::size_t activeChunkCount_ = 0;
    std::vector<std::uintptr_t> mockTargets_;
    Microsoft::WRL::ComPtr<IUnknown> poolDeviceIdentity_;
    UINT poolNodeMask_ = 0;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list_;
    UINT nodeMask_ = 0;
    bool attemptedSubmission_ = false;
};

}  // namespace pc_compat
