#include "../../scarlett_timestamp_readback.h"

#include <windows.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <utility>

namespace pc_compat {

// ---------------------------------------------------------------------------
// ScarlettGpuTimestampProfile
// ---------------------------------------------------------------------------

void ScarlettGpuTimestampProfile::AtomicUpdateMax(std::atomic<UINT64>& target, UINT64 value) noexcept
{
    UINT64 prev = target.load(std::memory_order_relaxed);
    while (value > prev &&
           !target.compare_exchange_weak(prev, value, std::memory_order_relaxed)) {
    }
}

void ScarlettGpuTimestampProfile::RecordFrameDelta(UINT64 freqHz, UINT64 frameTicks,
                                                   UINT64 presentCopyTicks, bool is3d) noexcept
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

void ScarlettGpuTimestampProfile::RecordSubmitActiveGpuTicks(UINT64 freqHz, UINT64 activeTicks,
                                                             bool is3d) noexcept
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

void ScarlettGpuTimestampProfile::RecordFrameActiveGpuTicks(UINT64 freqHz, UINT64 frameActiveTicks,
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

double ScarlettGpuTimestampProfile::ComputeGpuBusyPct(double activeGpuMs, double frameSpanMs) noexcept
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

GpuUtilizationSnapshot ScarlettGpuTimestampProfile::GetUtilizationSnapshot3d() const noexcept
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

void ScarlettGpuTimestampProfile::RecordReadbackDelta(UINT64 freqHz, UINT64 deltaTicks) noexcept
{
    if (freqHz > 0ull) {
        readbackFrequencyHz.store(freqHz, std::memory_order_relaxed);
    }
    readbackSamples.fetch_add(1ull, std::memory_order_relaxed);
    readbackDeltaTicksSum.fetch_add(deltaTicks, std::memory_order_relaxed);
    AtomicUpdateMax(readbackDeltaTicksMax, deltaTicks);
}

ScarlettGpuTimestampProfile& GetScarlettGpuTimestampProfile() noexcept
{
    static ScarlettGpuTimestampProfile profile{};
    return profile;
}

// ---------------------------------------------------------------------------
// ScarlettGpuFrameTimestampTracker
// ---------------------------------------------------------------------------

HRESULT ScarlettGpuFrameTimestampTracker::Initialize(ID3D12Device* device,
                                                     ID3D12CommandQueue* queue,
                                                     UINT slotCount) noexcept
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

void ScarlettGpuFrameTimestampTracker::Shutdown() noexcept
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

void ScarlettGpuFrameTimestampTracker::DetachResourcesOnAbandon() noexcept
{
    enabled_ = false;
    frequencyHz_ = 0ull;
    slotCount_ = 0u;
    ResetTracking();
    mappedReadback_ = nullptr;
    static_cast<void>(readback_.Detach());
    static_cast<void>(queryHeap_.Detach());
}

void ScarlettGpuFrameTimestampTracker::ResetTracking() noexcept
{
    for (auto& meta : slotMeta_) {
        meta = {};
    }
    hasLastRetiredEndTick_ = false;
    lastRetiredEndTick_ = 0ull;
    lastRetiredSeq_ = 0ull;
}

void ScarlettGpuFrameTimestampTracker::RecordBegin(ID3D12GraphicsCommandList* commands,
                                                   UINT slotIndex) noexcept
{
    if (!enabled_ || !commands || slotIndex >= slotCount_) {
        return;
    }
    commands->EndQuery(queryHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slotIndex * 2u);
}

void ScarlettGpuFrameTimestampTracker::RecordEndAndResolve(ID3D12GraphicsCommandList* commands,
                                                           UINT slotIndex) noexcept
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

void ScarlettGpuFrameTimestampTracker::MarkSlotSubmitted(UINT slotIndex, bool is3dFrame) noexcept
{
    if (!enabled_ || slotIndex >= slotCount_) {
        return;
    }
    auto& meta = slotMeta_[slotIndex];
    meta.seq = ++nextSeq_;
    meta.is3dFrame = is3dFrame;
    meta.recorded = true;
}

bool ScarlettGpuFrameTimestampTracker::ConsumeCompletedSlot(UINT slotIndex,
                                                            UINT64* outFrameTicks,
                                                            UINT64* outCopyTicks) noexcept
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

void ScarlettGpuFrameTimestampTracker::DrainCompletedSlots() noexcept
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

// ---------------------------------------------------------------------------
// ScarlettTimestampReadback
// ---------------------------------------------------------------------------

HRESULT ScarlettTimestampReadback::Record(ID3D12GraphicsCommandList* list, std::uintptr_t titleAddress,
                                          UINT64 word1, UINT64 word2, UINT selector, UINT nodeMask,
                                          bool mockFastPath)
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

void ScarlettTimestampReadback::Reset(bool recycleActive) noexcept
{
    // A failed publication may leave a submitted query resolve in flight.
    // The submission owns its query heaps and readbacks until the GPU fence.
    if (!recycleActive) {
        chunks_.clear();
        activeChunkCount_ = 0;
    }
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

HRESULT ScarlettTimestampReadback::SubmitAndPublish(ScarlettCommandSubmission& submission,
                                                    std::span<ID3D12CommandList* const> lists,
                                                    std::span<ScarlettTimestampReadback* const> batches,
                                                    std::span<IUnknown* const> keepAlive,
                                                    bool allowMockFastPath,
                                                    bool listDevicesPrevalidated,
                                                    bool keepAliveAlreadyDeduplicated,
                                                    SubmissionTimings* timings)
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

HRESULT ScarlettTimestampReadback::SubmitAndPublish(ScarlettCommandSubmission& submission,
                                                    std::span<ID3D12CommandList* const> lists,
                                                    std::span<ScarlettTimestampReadback* const> batches,
                                                    std::vector<IUnknown*>& keepAliveInOut,
                                                    bool allowMockFastPath,
                                                    bool listDevicesPrevalidated,
                                                    bool keepAliveAlreadyDeduplicated,
                                                    SubmissionTimings* timings,
                                                    UINT64* completionValue,
                                                    bool* nativeExecuted,
                                                    UINT commonPrologueCount)
{
    if (nativeExecuted) *nativeExecuted = false;
    if (completionValue) {
        *completionValue = 0;
    }
    if (lists.empty() || lists.size() != batches.size() || lists.size() > UINT_MAX) {
        return E_INVALIDARG;
    }

    const std::size_t origKeepAliveSize = keepAliveInOut.size();
    // Never substitute a host timestamp for a recorded native query.
    const bool mockOnly = std::none_of(batches.begin(), batches.end(), [](const auto* batch) {
        return batch && batch->activeChunkCount_ != 0;
    });
    if (allowMockFastPath && mockOnly) {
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
                if (batch->list_.Get() != lists[i] ||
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
                timings, nativeExecuted, commonPrologueCount);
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
            timings, nativeExecuted, commonPrologueCount);
        if (FAILED(hr)) {
            return hr;
        }

        const uint64_t pubStart = timings ? QueryTicks() : 0ull;
        UINT64 timestamp = AllocateMonotonicMockTimestamps(tlMockTargets.size());
        HRESULT publishHr = S_OK;
        for (const std::uintptr_t address : tlMockTargets) {
            if (!WriteTimestampGuarded(address, timestamp++)) {
                publishHr = HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
                break;
            }
        }
        MemoryBarrier();
        if (timings) {
            const uint64_t pubEnd = QueryTicks();
            if (pubEnd >= pubStart) {
                timings->timestampPublishTicks += (pubEnd - pubStart);
            }
        }
        return publishHr;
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
            if (batch->list_.Get() != lists[i] ||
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
                    Target snapshot{};
                    // A prior execution wrote a new timestamp to this slot.
                    // Revalidate the allocation and snapshot its current bytes
                    // for this execution rather than demanding the old value.
                    const HRESULT hr = RefreshSnapshot(target, batch->attemptedSubmission_, snapshot);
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
                    publications.push_back({snapshot, 0});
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
            completionValue,
            keepAliveInOut,
            listDevicesPrevalidated,
            keepAliveAlreadyDeduplicated,
            timings, nativeExecuted, commonPrologueCount);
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
        timings, nativeExecuted, commonPrologueCount);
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
            Target current{};
            hr = RefreshSnapshot(item.target, false, current);
            if (FAILED(hr)) {
                recordPostTicks();
                return hr;
            }
        }
        for (const auto& item : publications) {
            if (!WriteTimestampGuarded(item.target.address, item.value)) {
                recordPostTicks();
                return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
            }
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
            if (!WriteTimestampGuarded(address, timestamp++)) {
                recordPostTicks();
                return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
            }
        }
        MemoryBarrier();
    }
    recordPostTicks();
    return S_OK;
}

uint64_t ScarlettTimestampReadback::QueryTicks() noexcept
{
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart > 0 ? static_cast<uint64_t>(now.QuadPart) : 0ull;
}

UINT64 ScarlettTimestampReadback::AllocateMonotonicMockTimestamps(std::size_t count) noexcept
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

bool ScarlettTimestampReadback::WriteTimestampGuarded(std::uintptr_t address, UINT64 value) noexcept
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

std::uintptr_t ScarlettTimestampReadback::ResolveTimestampAddress(std::uintptr_t address) noexcept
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

HRESULT ScarlettTimestampReadback::CaptureTarget(std::uintptr_t address, Target& target)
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
    target = {address, resolved, region.AllocationBase, oldValue};
    return S_OK;
}

HRESULT ScarlettTimestampReadback::RefreshSnapshot(const Target& target, bool allowValueChange, Target& current)
{
    const HRESULT hr = CaptureTarget(target.titleAddress, current);
    if (FAILED(hr)) {
        return hr;
    }
    const bool valueOk = allowValueChange || current.originalValue == target.originalValue;
    return (current.address == target.address && current.allocation == target.allocation && valueOk)
        ? S_OK : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
}

HRESULT ScarlettTimestampReadback::EnsureActiveChunk(ID3D12GraphicsCommandList* list, UINT nodeMask)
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

HRESULT ScarlettTimestampReadback::AddChunk(ID3D12GraphicsCommandList* list, UINT nodeMask)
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

}  // namespace pc_compat
