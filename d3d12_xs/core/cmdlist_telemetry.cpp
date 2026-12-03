#include "d3d12_xs_internal.h"
#include "cmdlist_telemetry.h"
#include "queue_state/queue_execution_metrics.h"
#include "translated_gfx/translated_gfx_internal.h"
#include "../scarlett_command_allocator.h"
#include "../scarlett_fence.h"
#include "../scarlett_gpu_shared_memory.h"
#include "../memory/scarlett_texture_readback.h"
#include "../memory/scarlett_translated_page_directory.h"
#include "../translated/translated_ambient_pass.h"
#include "../translated/translated_depth_plane_blit.h"
#include "../translated/translated_graphics_bridge.h"
#include "../translated/translated_root_signature_cache.h"
#include "uma/uma_buffer_refresh.h"
#include "../../xmem/xmem_region_metadata.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace pc_compat::d3d12_internal {

UINT64 GetNativeGraphicsIndirectChunkCount() noexcept;
void GetTranslatedGraphicsTelemetrySnapshot(
    UINT64& execIndexed, UINT64& execInstanced, UINT64& execMesh, UINT64& skipped, UINT64& noOverlay) noexcept;
void GetTranslatedGraphicsSkipBreakdown(
    pc_compat::translated_gfx::TranslatedGraphicsSkipBreakdown& out) noexcept;
void FormatTranslatedIndirectSkipSummary(char* outBuf, size_t outBufBytes) noexcept;
void GetTranslatedGfxTableResolveErrorCounts(UINT64& outOom, UINT64& outInv) noexcept;
UINT64 GetSrvWriteDedupHits() noexcept;

namespace cmdlist3d {
bool FormatUmaMemoryDomainTelemetry(char* outBuf, size_t outBufBytes) noexcept;
} // namespace cmdlist3d

using namespace cmdlist_telemetry;
using namespace cmdlist_support;

namespace cmdlist_telemetry {

UmaCopySyncTelemetry g_umaCopySyncTelemetry{};
OpenListOptTelemetry g_openListOptTelemetry{};

bool IsPhaseProfileEnabledFast() noexcept
{
    // Enabled() already caches known env vars and honors ShouldBypassEnvVarCache().
    return Enabled(L"PC_COMPAT_D3D12_PHASE_PROFILE");
}

bool IsTraceListIdentityEnabledFast() noexcept
{
    return Enabled(L"PC_COMPAT_D3D12_TRACE_LIST_IDENTITY");
}

} // namespace cmdlist_telemetry

namespace {

SRWLOCK g_telemetryDescriptorBridgeLock = SRWLOCK_INIT;
std::weak_ptr<pc_compat::ScarlettDescriptorBridge> g_telemetryDescriptorBridge{};

std::shared_ptr<pc_compat::ScarlettDescriptorBridge> LockTelemetryDescriptorBridge() noexcept
{
    AcquireSRWLockShared(&g_telemetryDescriptorBridgeLock);
    auto locked = g_telemetryDescriptorBridge.lock();
    ReleaseSRWLockShared(&g_telemetryDescriptorBridgeLock);
    return locked;
}

std::wstring ReadTelemetryFilePathUncached() noexcept
{
    const DWORD lastError = GetLastError();
    wchar_t buf[2048]{};
    const DWORD len = GetEnvironmentVariableW(
        L"PC_COMPAT_TELEMETRY_FILE", buf, static_cast<DWORD>(std::size(buf)));
    SetLastError(lastError);
    if (len == 0u || len >= std::size(buf)) {
        return {};
    }
    return std::wstring(buf, len);
}

const std::wstring& GetTelemetryFilePathCachedRef() noexcept
{
    static const std::wstring s_path = ReadTelemetryFilePathUncached();
    return s_path;
}

const std::wstring& ResolveTelemetryFilePath(std::wstring& uncachedStorage) noexcept
{
    if (ShouldBypassEnvVarCache()) {
        uncachedStorage = ReadTelemetryFilePathUncached();
        return uncachedStorage;
    }
    return GetTelemetryFilePathCachedRef();
}

bool TelemetryFileEnabled() noexcept
{
    if (ShouldBypassEnvVarCache()) {
        return !ReadTelemetryFilePathUncached().empty();
    }
    static const bool s_enabled = !GetTelemetryFilePathCachedRef().empty();
    return s_enabled;
}

struct FrameTimingSeries {
    static constexpr size_t kCapacity = 16384u;
    std::array<float, kCapacity> dtSamples{};
    size_t writeIndex = 0u;
    size_t filledCount = 0u;
    UINT64 totalFrames = 0ull;
    UINT64 totalSamples = 0ull;
    double dtSumMs = 0.0;
    double dtMinMs = 0.0;
    double dtMaxMs = 0.0;
    double presSumMs = 0.0;
    double reclaimSumMs = 0.0;
    UINT64 gbDrawsTotal = 0ull;
    UINT64 gbDrawsMax = 0ull;

    void Reset() noexcept
    {
        writeIndex = 0u;
        filledCount = 0u;
        totalFrames = 0ull;
        totalSamples = 0ull;
        dtSumMs = 0.0;
        dtMinMs = 0.0;
        dtMaxMs = 0.0;
        presSumMs = 0.0;
        reclaimSumMs = 0.0;
        gbDrawsTotal = 0ull;
        gbDrawsMax = 0ull;
    }

    void Record(double dtMs, double presMs, double reclaimMs, UINT64 gbDraws) noexcept
    {
        ++totalFrames;
        gbDrawsTotal += gbDraws;
        if (gbDraws > gbDrawsMax) {
            gbDrawsMax = gbDraws;
        }
        if (presMs >= 0.0 && std::isfinite(presMs)) {
            presSumMs += presMs;
        }
        if (reclaimMs >= 0.0 && std::isfinite(reclaimMs)) {
            reclaimSumMs += reclaimMs;
        }
        if (dtMs > 0.0 && std::isfinite(dtMs)) {
            ++totalSamples;
            dtSumMs += dtMs;
            if (totalSamples == 1ull || dtMs < dtMinMs) {
                dtMinMs = dtMs;
            }
            if (dtMs > dtMaxMs) {
                dtMaxMs = dtMs;
            }
            dtSamples[writeIndex] = static_cast<float>(dtMs);
            writeIndex = (writeIndex + 1u) % kCapacity;
            if (filledCount < kCapacity) {
                ++filledCount;
            }
        }
    }
};

struct FrameSeriesSnapshot {
    std::vector<float> samples;
    UINT64 totalFrames = 0ull;
    UINT64 totalSamples = 0ull;
    double dtSumMs = 0.0;
    double dtMinMs = 0.0;
    double dtMaxMs = 0.0;
    double presSumMs = 0.0;
    double reclaimSumMs = 0.0;
    UINT64 gbDrawsTotal = 0ull;
    UINT64 gbDrawsMax = 0ull;
};

struct FrameSeriesSummary {
    double medianMs = 0.0;
    double p95Ms = 0.0;
    double p99Ms = 0.0;
    double avgMs = 0.0;
    double minMs = 0.0;
    double maxMs = 0.0;
    double fpsMedian = 0.0;
    double fpsAvg = 0.0;
    double presAvgMs = 0.0;
    double reclaimAvgMs = 0.0;
};

double ComputeLinearPercentile(const std::vector<float>& sorted, double p) noexcept
{
    if (sorted.empty()) {
        return 0.0;
    }
    if (sorted.size() == 1u) {
        return static_cast<double>(sorted[0]);
    }
    const double pos = p * static_cast<double>(sorted.size() - 1u);
    const size_t lo = static_cast<size_t>(std::floor(pos));
    const size_t hi = (lo + 1u < sorted.size()) ? (lo + 1u) : (sorted.size() - 1u);
    const double frac = pos - static_cast<double>(lo);
    return static_cast<double>(sorted[lo]) * (1.0 - frac) + static_cast<double>(sorted[hi]) * frac;
}

FrameSeriesSummary SummarizeSeries(FrameSeriesSnapshot& snap) noexcept
{
    FrameSeriesSummary out{};
    if (!snap.samples.empty()) {
        std::sort(snap.samples.begin(), snap.samples.end());
        out.medianMs = ComputeLinearPercentile(snap.samples, 0.50);
        out.p95Ms = ComputeLinearPercentile(snap.samples, 0.95);
        out.p99Ms = ComputeLinearPercentile(snap.samples, 0.99);
    }
    if (snap.totalSamples > 0ull) {
        out.avgMs = snap.dtSumMs / static_cast<double>(snap.totalSamples);
        out.minMs = snap.dtMinMs;
        out.maxMs = snap.dtMaxMs;
    }
    if (out.medianMs > 0.0) {
        out.fpsMedian = 1000.0 / out.medianMs;
    }
    if (out.avgMs > 0.0) {
        out.fpsAvg = 1000.0 / out.avgMs;
    }
    if (snap.totalFrames > 0ull) {
        out.presAvgMs = snap.presSumMs / static_cast<double>(snap.totalFrames);
        out.reclaimAvgMs = snap.reclaimSumMs / static_cast<double>(snap.totalFrames);
    }
    return out;
}

bool WriteFileAndFlush(const std::wstring& path, const std::string& payload) noexcept
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    const char* ptr = payload.data();
    size_t remaining = payload.size();
    bool ok = true;
    while (remaining > 0u) {
        const DWORD chunk = static_cast<DWORD>((std::min<size_t>)(remaining, 64u * 1024u));
        DWORD written = 0u;
        if (!WriteFile(h, ptr, chunk, &written, nullptr) || written != chunk) {
            ok = false;
            break;
        }
        ptr += chunk;
        remaining -= chunk;
    }
    if (ok) {
        ok = FlushFileBuffers(h) != FALSE;
    }
    CloseHandle(h);
    return ok;
}

bool WriteTelemetryAtomic(const std::wstring& path, const std::string& payload) noexcept
{
    if (path.empty()) {
        return false;
    }
    const std::wstring tmpPath = path + L".tmp";
    if (WriteFileAndFlush(tmpPath, payload)) {
        if (MoveFileExW(tmpPath.c_str(), path.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE) {
            return true;
        }
        DeleteFileW(tmpPath.c_str());
    }
    return WriteFileAndFlush(path, payload);
}

class InProcessTelemetryCollector {
public:
    InProcessTelemetryCollector() noexcept
        : startQpc_(QueryPerfNow())
    {
        lastFlushQpc_.store(startQpc_, std::memory_order_relaxed);
    }

    ~InProcessTelemetryCollector() noexcept
    {
        if (!exitFlushed_.load(std::memory_order_acquire)) {
            Flush(true);
        } else {
            StopAsyncWorker();
        }
    }

    static constexpr size_t kCounterStripeCount = 64u;
    struct alignas(64) CounterStripe {
        std::atomic<UINT64> closes{0ull};
        std::atomic<UINT64> closeFailures{0ull};
        std::atomic<UINT64> recordingFailures{0ull};
        std::atomic<UINT64> clearRtvs{0ull};
        std::atomic<UINT64> clearDsvs{0ull};
        std::atomic<UINT64> barriers{0ull};
        std::atomic<UINT64> copyMem{0ull};
        std::atomic<UINT64> frameMarkers{0ull};
        std::atomic<UINT64> completions{0ull};
        std::atomic<UINT64> timestamps{0ull};
        UINT64 pad_[6]{};
    };

    void IncRecordingFailures(UINT slot, HRESULT hr) noexcept
    {
        CurrentStripe().recordingFailures.fetch_add(1ull, std::memory_order_relaxed);
        if (firstRecordingFailure_.load(std::memory_order_relaxed) == 0ull) {
            UINT64 expected = 0ull;
            const UINT64 packed = (UINT64{slot} << 32) | static_cast<DWORD>(hr);
            firstRecordingFailure_.compare_exchange_strong(expected, packed, std::memory_order_relaxed);
        }
    }
    void IncClearRtvs() noexcept { CurrentStripe().clearRtvs.fetch_add(1ull, std::memory_order_relaxed); }
    void IncClearDsvs() noexcept { CurrentStripe().clearDsvs.fetch_add(1ull, std::memory_order_relaxed); }
    void IncBarriers() noexcept { CurrentStripe().barriers.fetch_add(1ull, std::memory_order_relaxed); }
    void IncCopyMem() noexcept { CurrentStripe().copyMem.fetch_add(1ull, std::memory_order_relaxed); }
    void IncFrameMarkers() noexcept { CurrentStripe().frameMarkers.fetch_add(1ull, std::memory_order_relaxed); }
    void IncCompletions() noexcept { CurrentStripe().completions.fetch_add(1ull, std::memory_order_relaxed); }
    void IncTimestamps() noexcept { CurrentStripe().timestamps.fetch_add(1ull, std::memory_order_relaxed); }

    void RecordDirectPresent(UINT64 gbDraws, bool isScene3dActive, double presMs, double reclaimMs) noexcept
    {
        const UINT64 now = QueryPerfNow();
        const double msPerTick = 1000.0 / static_cast<double>(QueryPerfFreqCached());
        double dtMs = 0.0;
        UINT64 presents = 0ull;
        bool isFirst3d = false;
        const UINT64 translated3dDraws =
            pendingTranslated3dDraws_.exchange(0ull, std::memory_order_acq_rel);
        const UINT64 effective3dDraws = (gbDraws > 0ull) ? gbDraws : translated3dDraws;
        {
            SrwExclusiveGuard lock(frameLock_);
            if (!hasDirectPresent_) {
                allFrames_.Reset();
                scene3dFrames_.Reset();
                Reset3dGapLocked();
                hasDirectPresent_ = true;
                hasDirectPresentAtomic_.store(true, std::memory_order_release);
                lastPresentQpc_ = now;
            } else {
                if (now >= lastPresentQpc_) {
                    dtMs = static_cast<double>(now - lastPresentQpc_) * msPerTick;
                }
                lastPresentQpc_ = now;
            }
            allFrames_.Record(dtMs, presMs, reclaimMs, effective3dDraws);
            const bool is3d = (effective3dDraws > 0ull || isScene3dActive);
            if (is3d) {
                if (!first3dFlushTriggered_) {
                    first3dFlushTriggered_ = true;
                    isFirst3d = true;
                }
                scene3dFrames_.Record(dtMs, presMs, reclaimMs, effective3dDraws);
                if (TelemetryFileEnabled() && IsPhaseProfileEnabledFast()) {
                    RecordFrameExecutionLocked(now, dtMs, effective3dDraws);
                }
            }
            Record3dGapLocked(is3d, dtMs);
            presents = allFrames_.totalFrames;
        }

        if (TelemetryFileEnabled()) {
            const bool firstPresentMilestone =
                (presents == 30ull && flushCount_.load(std::memory_order_relaxed) == 0ull);
            if (isFirst3d || firstPresentMilestone || ShouldPeriodicFlush(now)) {
                RequestAsyncFlush();
            }
        }
    }

    void RecordFrameExecutionLocked(UINT64 now, double dtMs, UINT64 draws) noexcept
    {
        const auto& phase = GetPhaseProfileCounters();
        const auto& retire = GetScarlettSubmissionWaitProfile();
        const double msPerTick = 1000.0 / static_cast<double>(QueryPerfFreqCached());
        const UINT64 compute = phase.computeDispatchTicks.load();
        const UINT64 submit = phase.execListsTicks.load(std::memory_order_relaxed);
        const UINT64 objects = retire.workerRetiredObjects.load(std::memory_order_relaxed);
        const UINT64 dispatches = phase.computeDispatchCount.load();
        FrameExecutionSample sample{};
        sample.present = allFrames_.totalFrames;
        sample.presentsSince3d = sample.present - lastProfiledPresent_;
        sample.draws = draws;
        sample.dtMs = dtMs;
        if (lastProfiledPresent_) {
            sample.intervalMs = static_cast<double>(now - lastProfiledQpc_) * msPerTick;
            sample.computeMs = static_cast<double>(compute - previousComputeTicks_) * msPerTick;
            sample.submitMs = static_cast<double>(submit - previousSubmitTicks_) * msPerTick;
            sample.retiredObjects = objects - previousRetiredObjects_;
            sample.dispatches = dispatches - previousDispatches_;
        }
        for (size_t i = 0; i < sample.queues.size(); ++i) {
            const auto current = queue_state_detail::g_queueExecutionCounters[i].Snapshot();
            if (lastProfiledPresent_) sample.queues[i] = current.Since(previousQueueCounts_[i]);
            previousQueueCounts_[i] = current;
        }
        if (lastProfiledPresent_) {
            frameExecutionSamples_[frameExecutionCount_++ % frameExecutionSamples_.size()] = sample;
        }
        lastProfiledPresent_ = sample.present;
        lastProfiledQpc_ = now;
        previousComputeTicks_ = compute;
        previousSubmitTicks_ = submit;
        previousRetiredObjects_ = objects;
        previousDispatches_ = dispatches;
    }

    void OnClose(const ActivePassSharedState* shared, bool failed) noexcept
    {
        auto& stripe = CurrentStripe();
        stripe.closes.fetch_add(1ull, std::memory_order_relaxed);
        if (failed) {
            stripe.closeFailures.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (shared) {
            const UINT64 t3d = shared->translated3dDrawsThisFrame.load(std::memory_order_relaxed);
            UINT64 prevT3d = lastSeenTranslated3dDraws_.load(std::memory_order_relaxed);
            if (t3d != prevT3d) {
                while (!lastSeenTranslated3dDraws_.compare_exchange_weak(
                           prevT3d, t3d, std::memory_order_relaxed, std::memory_order_relaxed)) {
                    if (t3d == prevT3d) {
                        break;
                    }
                }
                if (t3d != prevT3d) {
                    const UINT64 deltaT3d = (t3d > prevT3d) ? (t3d - prevT3d) : t3d;
                    if (deltaT3d > 0ull) {
                        pendingTranslated3dDraws_.fetch_add(deltaT3d, std::memory_order_relaxed);
                    }
                }
            }
        }
        if (!TelemetryFileEnabled()) {
            return;
        }
        thread_local UINT64 tlLocalCloses = 0ull;
        const UINT64 localCloses = ++tlLocalCloses;
        bool frameAdvanced = false;
        if (shared) {
            const UINT64 fc = shared->frameCounter.load(std::memory_order_relaxed);
            if (fc != cachedObservedFrameCounter_.load(std::memory_order_relaxed)) {
                if (hasDirectPresentAtomic_.load(std::memory_order_acquire)) {
                    // Fast lock-free path once PresentX owns frame timing: at most one thread
                    // snapshots the live scene3d counters per frame with zero SRWLOCK or QPC calls.
                    if (cachedObservedFrameCounter_.exchange(fc, std::memory_order_relaxed) != fc) {
                        latestFrameCounter_.store(fc, std::memory_order_relaxed);
                        latestScene3dPresented_.store(
                            shared->scene3dFramesPresented.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
                    }
                } else {
                    const UINT64 now = QueryPerfNow();
                    const double msPerTick = 1000.0 / static_cast<double>(QueryPerfFreqCached());
                    const UINT64 s3dPres = shared->scene3dFramesPresented.load(std::memory_order_relaxed);
                    const UINT64 translated3dNow =
                        shared->translated3dDrawsThisFrame.load(std::memory_order_relaxed);
                    const bool is3dActive = (translated3dNow > 0ull);
                    latestFrameCounter_.store(fc, std::memory_order_relaxed);
                    latestScene3dPresented_.store(s3dPres, std::memory_order_relaxed);
                    {
                        SrwExclusiveGuard lock(frameLock_);
                        if (!hasDirectPresent_ && fc > lastObservedFrameCounter_) {
                            const UINT64 deltaFrames = fc - lastObservedFrameCounter_;
                            const UINT64 effective3dDraws =
                                pendingTranslated3dDraws_.exchange(0ull, std::memory_order_acq_rel);
                            double dtMs = 0.0;
                            if (lastObservedFrameCounter_ > 0ull && now >= lastObservedFrameQpc_ && deltaFrames > 0ull) {
                                dtMs = (static_cast<double>(now - lastObservedFrameQpc_) * msPerTick) /
                                       static_cast<double>(deltaFrames);
                            }
                            allFrames_.Record(dtMs, 0.0, 0.0, effective3dDraws);
                            const bool is3d = (effective3dDraws > 0ull || is3dActive);
                            if (is3d) {
                                scene3dFrames_.Record(dtMs, 0.0, 0.0, effective3dDraws);
                            }
                            Record3dGapLocked(is3d, dtMs * static_cast<double>(deltaFrames));
                            lastObservedFrameCounter_ = fc;
                            lastObservedFrameQpc_ = now;
                            frameAdvanced = true;
                        }
                    }
                    cachedObservedFrameCounter_.store(fc, std::memory_order_relaxed);
                }
            }
        }
        // Offscreen workloads do not advance the Present counter and can
        // finish with fewer than 1024 closes. Sample their existing telemetry
        // asynchronously without inventing frame/present timing.
        const bool withoutPresent = !hasDirectPresentAtomic_.load(std::memory_order_acquire);
        const UINT64 closeMask = withoutPresent ? 31ull : 1023ull;
        if (frameAdvanced || (localCloses & closeMask) == 0ull) {
            const UINT64 now = QueryPerfNow();
            const bool firstOffscreenSample = withoutPresent &&
                flushCount_.load(std::memory_order_relaxed) == 0ull;
            if (firstOffscreenSample || ShouldPeriodicFlush(now)) {
                RequestAsyncFlush();
            }
        }
    }

    void Flush(bool isExit) noexcept
    {
        if (isExit) {
            StopAsyncWorker();
        }
        FlushSync(isExit);
    }

    void RequestAsyncFlush() noexcept
    {
        if (stopWorker_.load(std::memory_order_acquire)) {
            return;
        }
        uint32_t state = workerState_.load(std::memory_order_acquire);
        if (state == 2u) {
            if (!flushRequested_.exchange(true, std::memory_order_acq_rel)) {
                if (HANDLE ev = flushEvent_) {
                    SetEvent(ev);
                }
            }
            return;
        }
        if (state == 0u &&
            workerState_.compare_exchange_strong(state, 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            HANDLE thr = nullptr;
            if (ev) {
                flushEvent_ = ev;
                thr = CreateThread(nullptr, 64u * 1024u, &AsyncFlushThreadProc, this, 0u, nullptr);
            }
            if (thr) {
                SetThreadPriority(thr, THREAD_PRIORITY_BELOW_NORMAL);
                workerThread_ = thr;
                flushRequested_.store(true, std::memory_order_release);
                uint32_t expectedStarting = 1u;
                if (!workerState_.compare_exchange_strong(
                        expectedStarting, 2u, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    stopWorker_.store(true, std::memory_order_release);
                    SetEvent(ev);
                    WaitForSingleObject(thr, 200u);
                    CloseHandle(thr);
                    workerThread_ = nullptr;
                    flushEvent_ = nullptr;
                    CloseHandle(ev);
                    return;
                }
                SetEvent(ev);
                return;
            }
            if (ev) {
                flushEvent_ = nullptr;
                CloseHandle(ev);
            }
            workerState_.store(3u, std::memory_order_release);
        }
    }

private:
    static DWORD WINAPI AsyncFlushThreadProc(LPVOID param) noexcept
    {
        auto* self = static_cast<InProcessTelemetryCollector*>(param);
        for (;;) {
            HANDLE ev = self->flushEvent_;
            if (!ev) {
                break;
            }
            const DWORD wr = WaitForSingleObject(ev, INFINITE);
            if (wr != WAIT_OBJECT_0 || self->stopWorker_.load(std::memory_order_acquire)) {
                break;
            }
            if (self->flushRequested_.exchange(false, std::memory_order_acq_rel)) {
                self->FlushSync(false);
            }
        }
        return 0u;
    }

    void StopAsyncWorker() noexcept
    {
        stopWorker_.store(true, std::memory_order_release);
        const uint32_t prevState = workerState_.exchange(3u, std::memory_order_acq_rel);
        if (prevState == 2u) {
            if (flushEvent_) {
                SetEvent(flushEvent_);
            }
            if (workerThread_) {
                const DWORD wr = WaitForSingleObject(workerThread_, 200u);
                if (wr == WAIT_OBJECT_0) {
                    // Worker exited cleanly or was already terminated by ExitProcess.
                    flushInProgress_.store(false, std::memory_order_release);
                }
                CloseHandle(workerThread_);
                workerThread_ = nullptr;
            }
            if (flushEvent_) {
                CloseHandle(flushEvent_);
                flushEvent_ = nullptr;
            }
        }
    }

    void FlushSync(bool isExit) noexcept
    {
        std::wstring uncachedPath;
        const std::wstring& path = ResolveTelemetryFilePath(uncachedPath);
        if (path.empty()) {
            return;
        }
        if (isExit) {
            for (int spin = 0; spin < 200; ++spin) {
                if (!flushInProgress_.exchange(true, std::memory_order_acquire)) {
                    break;
                }
                Sleep(1);
                if (spin == 199) {
                    return;
                }
            }
            exitFlushed_.store(true, std::memory_order_release);
        } else {
            if (flushInProgress_.exchange(true, std::memory_order_acquire)) {
                return;
            }
        }

        try {
            const UINT64 now = QueryPerfNow();
            const UINT64 freq = QueryPerfFreqCached();
            const double msPerTick = 1000.0 / static_cast<double>(freq);
            const double elapsedSec = (now >= startQpc_)
                ? static_cast<double>(now - startQpc_) / static_cast<double>(freq)
                : 0.0;

            const auto& phase = GetPhaseProfileCounters();
            const UINT64 phaseCloses = phase.closeCount.load(std::memory_order_relaxed);
            const double refreshMs = static_cast<double>(phase.closeRefreshTicks.load(std::memory_order_relaxed)) * msPerTick;
            const double nativeCloseMs = static_cast<double>(phase.closeNativeTicks.load(std::memory_order_relaxed)) * msPerTick;
            const UINT64 computeDispatches = phase.computeDispatchCount.load(std::memory_order_relaxed);
            const double computeMs = static_cast<double>(phase.computeDispatchTicks.load(std::memory_order_relaxed)) * msPerTick;
            const UINT64 cbvStageCount = phase.cbvStageCount.load(std::memory_order_relaxed);
            const double cbvStageMs = static_cast<double>(phase.cbvStageTicks.load(std::memory_order_relaxed)) * msPerTick;
            const UINT64 srvWriteCount = phase.srvWriteCount.load(std::memory_order_relaxed);
            const double srvWriteMs = static_cast<double>(phase.srvWriteTicks.load(std::memory_order_relaxed)) * msPerTick;
            const UINT64 copyDescCount = phase.copyDescCount.load(std::memory_order_relaxed);
            const double copyDescMs = static_cast<double>(phase.copyDescTicks.load(std::memory_order_relaxed)) * msPerTick;
            const UINT64 execListsCount = phase.execListsCount.load(std::memory_order_relaxed);
            const double execListsMs = static_cast<double>(phase.execListsTicks.load(std::memory_order_relaxed)) * msPerTick;
            const auto& fenceProf = pc_compat::GetScarlettFenceWaitProfile();
            const UINT64 fenceWaitCount = fenceProf.callCount.load(std::memory_order_relaxed);
            const UINT64 fenceNullEventCount = fenceProf.nullEventCount.load(std::memory_order_relaxed);
            const double fenceWaitMs = static_cast<double>(fenceProf.ticks.load(std::memory_order_relaxed)) * msPerTick;

            FrameSeriesSnapshot& allSnap = allSnapScratch_;
            FrameSeriesSnapshot& s3dSnap = s3dSnapScratch_;
            bool directPresent = false;
            UINT64 latestFc = 0ull;
            UINT64 latestS3dPres = 0ull;
            UINT64 snapConsecutive3dIntervals = 0ull;
            double snapNon3dGapTotalMs = 0.0;
            double snapNon3dGapMaxMs = 0.0;
            UINT64 snapNon3dGapFrames = 0ull;

            auto copySeries = [](const FrameTimingSeries& src, FrameSeriesSnapshot& dst) {
                dst.samples.resize(src.filledCount);
                if (src.filledCount > 0u) {
                    std::memcpy(dst.samples.data(), src.dtSamples.data(), src.filledCount * sizeof(float));
                }
                dst.totalFrames = src.totalFrames;
                dst.totalSamples = src.totalSamples;
                dst.dtSumMs = src.dtSumMs;
                dst.dtMinMs = src.dtMinMs;
                dst.dtMaxMs = src.dtMaxMs;
                dst.presSumMs = src.presSumMs;
                dst.reclaimSumMs = src.reclaimSumMs;
                dst.gbDrawsTotal = src.gbDrawsTotal;
                dst.gbDrawsMax = src.gbDrawsMax;
            };

            {
                SrwSharedGuard lock(frameLock_);
                copySeries(allFrames_, allSnap);
                copySeries(scene3dFrames_, s3dSnap);
                directPresent = hasDirectPresent_;
                snapConsecutive3dIntervals = consecutive3dIntervals_;
                snapNon3dGapTotalMs = non3dGapTotalMs_;
                snapNon3dGapMaxMs = non3dGapMaxMs_;
                snapNon3dGapFrames = non3dFramesBetween3dTotal_;
            }
            latestFc = latestFrameCounter_.load(std::memory_order_relaxed);
            latestS3dPres = latestScene3dPresented_.load(std::memory_order_relaxed);

            const FrameSeriesSummary allStats = SummarizeSeries(allSnap);
            const FrameSeriesSummary s3dStats = SummarizeSeries(s3dSnap);
            const UINT64 flushes = flushCount_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;

            std::string& out = outBufScratch_;
            out.clear();
            if (out.capacity() < 4096u) {
                out.reserve(4096u);
            }
            char line[1024]{};
            auto appendFmt = [&](int n) {
                if (n > 0) {
                    const size_t clamped = (std::min<size_t>)(static_cast<size_t>(n), sizeof(line) - 1u);
                    out.append(line, clamped);
                }
            };

            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][telemetry_meta] pid=%lu elapsed_s=%.2f reason=%s trace_enabled=%u "
                "phase_profile_enabled=%u timing_source=%s flushes=%llu\n",
                static_cast<unsigned long>(GetCurrentProcessId()),
                elapsedSec,
                isExit ? "exit" : "periodic",
                pc_compat::TraceEnabled() ? 1u : 0u,
                IsPhaseProfileEnabledFast() ? 1u : 0u,
                directPresent ? "present_x" : "close_frame_counter",
                static_cast<unsigned long long>(flushes)));

            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][phase_profile] closes=%llu refresh=%.2fms nativeClose=%.2fms "
                "computeDispatches=%llu compute=%.2fms\n",
                static_cast<unsigned long long>(phaseCloses),
                refreshMs, nativeCloseMs,
                static_cast<unsigned long long>(computeDispatches), computeMs));
            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][compute_subphase] udResolve=%.2fms tblUma=%.2fms matDirty=%.2fms "
                "bindlessUma=%.2fms uavShadow=%.2fms nativeRec=%.2fms fallback=%.2fms slotMem=%.2fms\n",
                static_cast<double>(phase.computeSubUdResolveTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<double>(phase.computeSubTblUmaTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<double>(phase.computeSubMatDirtyTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<double>(phase.computeSubBindlessUmaTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<double>(phase.computeSubUavShadowTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<double>(phase.computeSubNativeRecTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<double>(phase.computeSubFallbackTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<double>(phase.computeSubSlotMemoryTicks.load(std::memory_order_relaxed)) * msPerTick));
            if (const auto pageDir = pc_compat::ScarlettTranslatedPageDirectory::GetPrimaryInstance()) {
                const auto sm = pageDir->SnapshotStats();
                appendFmt(std::snprintf(
                    line, sizeof(line),
                    "[pc_compat][slot_memory_telemetry] init=%u ready=%u cpuFault=%u synced=%u "
                    "copies=%u active=%u titleBufs=%u arenas=%u pages=%u arenaPages=%u heaps=%u "
                    "faultsDrained=%llu faultPages=%llu dirSyncs=%llu dirChunks=%llu "
                    "arenaUploads=%llu dwordsMerged=%llu openedWr=%llu unreg=%llu bvhReady=%u pendingFaults=%u residentFaultArena=%u faultRefresh=%llu faultRetry=%llu arenaRead4k=%llu arenaSkip4k=%llu arenaReadFail=%llu retrySuppressed=%llu submitRefresh=%llu submitRefreshFail=%llu arenaMirrorReservedBytes=%llu arenaMirrorCommittedBytes=%llu arenaGpuBytes=%llu arenaRetiredGpuBytes=%llu uploadSnapshotDecommittedBytes=%llu\n",
                    sm.initialized ? 1u : 0u,
                    sm.runtimeWiringReady ? 1u : 0u,
                    sm.faultBufferCpuMapped ? 1u : 0u,
                    sm.gpuDirectorySynced ? 1u : 0u,
                    sm.copyCount,
                    sm.activeCopyCount,
                    sm.titleBufferCopyCount,
                    sm.arenaCount,
                    sm.populatedPageCount,
                    sm.arenaPageCount,
                    sm.boundHeapCount,
                    static_cast<unsigned long long>(sm.faultsDrained),
                    static_cast<unsigned long long>(sm.faultPagesMapped),
                    static_cast<unsigned long long>(sm.directorySyncs),
                    static_cast<unsigned long long>(sm.directoryChunksUploaded),
                    static_cast<unsigned long long>(sm.arenaPageUploads),
                    static_cast<unsigned long long>(sm.arenaDwordsMerged),
                    static_cast<unsigned long long>(sm.titleBuffersOpenedForWrite),
                    static_cast<unsigned long long>(sm.titleBuffersUnregistered),
                    pageDir->HasCompletedBvhBuild() ? 1u : 0u,
                    sm.pendingFaultPages,
                    sm.residentFaultArenaPages,
                    static_cast<unsigned long long>(sm.faultArenaRefreshes),
                    static_cast<unsigned long long>(sm.faultRetries),
                    static_cast<unsigned long long>(sm.arenaRefreshPiecesRead),
                    static_cast<unsigned long long>(sm.arenaRefreshPiecesSkipped),
                    static_cast<unsigned long long>(sm.arenaRefreshReadFailures),
                    static_cast<unsigned long long>(sm.arenaReadRetrySuppressed),
                    static_cast<unsigned long long>(sm.arenaSubmitRefreshPages),
                    static_cast<unsigned long long>(sm.arenaSubmitRefreshFailures),
                    static_cast<unsigned long long>(sm.arenaMirrorReservedBytes),
                    static_cast<unsigned long long>(sm.arenaMirrorCommittedBytes),
                    static_cast<unsigned long long>(sm.arenaGpuBytes),
                    static_cast<unsigned long long>(sm.arenaRetiredGpuBytes),
                    static_cast<unsigned long long>(sm.uploadSnapshotDecommittedBytes)));
                appendFmt(std::snprintf(
                    line, sizeof(line),
                    "[pc_compat][arena_refresh_telemetry] initialSnapshots=%llu initialRead4k=%llu existingRead4k=%llu readCalls=%llu submitInitial=%llu submitExisting=%llu "
                    "journal(ok=%llu fail=%llu clean=%llu) submitJournal(ok=%llu fail=%llu clean=%llu) "
                    "guard(clean=%llu fastGen=%llu arm=%llu nonStream=%llu preArm=%llu fail=%llu) "
                    "recordingWindows(hit=%llu pagesAvoided=%llu lockFree=%llu) pools(rec=%llu/%llu stg=%llu/%llu) retrySuppressed=%llu submitRetrySuppressed=%llu coalescedReads=%llu invalidId=%llu retryExhaust=%llu us(lock=%llu id=%llu arm=%llu read=%llu evict=%llu sync=%llu) evictPages=%llu evictTier3=%llu evictTier4=%llu evictDrains=%llu\n",
                    static_cast<unsigned long long>(sm.arenaInitialSnapshotPages),
                    static_cast<unsigned long long>(sm.arenaRefreshInitialPiecesRead),
                    static_cast<unsigned long long>(sm.arenaRefreshPiecesRead - sm.arenaRefreshInitialPiecesRead),
                    static_cast<unsigned long long>(sm.arenaRefreshReadCalls),
                    static_cast<unsigned long long>(sm.arenaSubmitInitialRefreshPages),
                    static_cast<unsigned long long>(sm.arenaSubmitRefreshPages - sm.arenaSubmitInitialRefreshPages),
                    static_cast<unsigned long long>(sm.arenaJournalQuerySuccesses),
                    static_cast<unsigned long long>(sm.arenaJournalQueryFailures),
                    static_cast<unsigned long long>(sm.arenaJournalCleanPages),
                    static_cast<unsigned long long>(sm.arenaSubmitJournalQuerySuccesses),
                    static_cast<unsigned long long>(sm.arenaSubmitJournalQueryFailures),
                    static_cast<unsigned long long>(sm.arenaSubmitJournalCleanPages),
                    static_cast<unsigned long long>(sm.arenaGuardCleanSkips),
                    static_cast<unsigned long long>(sm.arenaGuardFastGenSkips),
                    static_cast<unsigned long long>(sm.arenaGuardArms),
                    static_cast<unsigned long long>(sm.arenaGuardNonStreamArms),
                    static_cast<unsigned long long>(sm.arenaGuardPreArms),
                    static_cast<unsigned long long>(sm.arenaGuardArmFailures),
                    static_cast<unsigned long long>(sm.arenaRecordingWindowHits),
                    static_cast<unsigned long long>(sm.arenaRecordingWindowPagesAvoided),
                    static_cast<unsigned long long>(sm.arenaLockFreeWindowHits),
                    static_cast<unsigned long long>(sm.uploadRecorderPoolHits),
                    static_cast<unsigned long long>(sm.uploadRecorderPoolMisses),
                    static_cast<unsigned long long>(sm.uploadStagingPoolHits),
                    static_cast<unsigned long long>(sm.uploadStagingPoolMisses),
                    static_cast<unsigned long long>(sm.arenaJournalRetrySuppressed),
                    static_cast<unsigned long long>(sm.arenaSubmitJournalRetrySuppressed),
                    static_cast<unsigned long long>(sm.arenaReadCallsCoalesced),
                    static_cast<unsigned long long>(sm.arenaInvalidIdentitySkips),
                    static_cast<unsigned long long>(sm.arenaSubmitRetryExhaustions),
                    static_cast<unsigned long long>(sm.arenaLockWaitUs),
                    static_cast<unsigned long long>(sm.arenaIdentityQueryUs),
                    static_cast<unsigned long long>(sm.arenaGuardArmUs),
                    static_cast<unsigned long long>(sm.arenaReadMergeUs),
                    static_cast<unsigned long long>(sm.arenaEvictUs),
                    static_cast<unsigned long long>(sm.arenaSyncRecordUs),
                    static_cast<unsigned long long>(sm.arenaEvictPages),
                    static_cast<unsigned long long>(sm.arenaEvictTier3),
                    static_cast<unsigned long long>(sm.arenaEvictTier4),
                    static_cast<unsigned long long>(sm.arenaEvictDrains)));
            }
            {
                const auto amb = pc_compat::ScarlettTranslatedAmbientPass::SnapshotGlobalTelemetry();
                appendFmt(std::snprintf(
                    line, sizeof(line),
                    "[pc_compat][ambient_fallback_telemetry] radiance=%llu resolve=%llu air=%llu active=%u "
                    "matchedPso=%llu seen=%llu ind=%llu resFail=%llu imgFail=%llu depthFail=%llu "
                    "depthFb=%llu shapeFail=%llu\n",
                    static_cast<unsigned long long>(amb.radiance),
                    static_cast<unsigned long long>(amb.resolve),
                    static_cast<unsigned long long>(amb.air),
                    amb.active ? 1u : 0u,
                    static_cast<unsigned long long>(amb.matchedPso),
                    static_cast<unsigned long long>(amb.dispatchesSeen),
                    static_cast<unsigned long long>(amb.indirectSeen),
                    static_cast<unsigned long long>(amb.resolveFail),
                    static_cast<unsigned long long>(amb.resolveImgFail),
                    static_cast<unsigned long long>(amb.resolveDepthFail),
                    static_cast<unsigned long long>(amb.resolveDepthFallback),
                    static_cast<unsigned long long>(amb.shapeFail)));
            }
            {
                const auto db = pc_compat::ScarlettDepthPlaneBlitPass::SnapshotGlobalTelemetry();
                appendFmt(std::snprintf(
                    line, sizeof(line),
                    "[pc_compat][uav_depth_twin_telemetry] depthBlits=%llu singlePlane=%llu stencil=%llu fail=%llu\n",
                    static_cast<unsigned long long>(db.depthBlits),
                    static_cast<unsigned long long>(db.singlePlaneCopies),
                    static_cast<unsigned long long>(db.stencilCopies),
                    static_cast<unsigned long long>(db.blitFailures)));
            }

            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][phase_profile_ext] cbvStage=%llu(%.2fms) srvWrite=%llu(%.2fms) "
                "srvDedup=%llu copyDesc=%llu(%.2fms) execLists=%llu(%.2fms) fenceWait=%llu/%llu(%.2fms)\n",
                static_cast<unsigned long long>(cbvStageCount), cbvStageMs,
                static_cast<unsigned long long>(srvWriteCount), srvWriteMs,
                static_cast<unsigned long long>(GetSrvWriteDedupHits()),
                static_cast<unsigned long long>(copyDescCount), copyDescMs,
                static_cast<unsigned long long>(execListsCount), execListsMs,
                static_cast<unsigned long long>(fenceWaitCount),
                static_cast<unsigned long long>(fenceNullEventCount), fenceWaitMs));

            const auto rawDescWork = pc_compat::descriptor_bridge_detail::GetRawDescriptorWork();
            appendFmt(std::snprintf(line, sizeof(line),
                "[pc_compat][raw_descriptor_work] srvStaged=%llu srvStageDedup=%llu srvSameBytesMiss=%llu "
                "srvHistoryReuse=%llu srvHistoryNew=%llu matHistoryHit=%llu matDecode=%llu matVisit=%llu\n",
                static_cast<unsigned long long>(rawDescWork[0]),
                static_cast<unsigned long long>(rawDescWork[1]),
                static_cast<unsigned long long>(rawDescWork[2]),
                static_cast<unsigned long long>(rawDescWork[3]),
                static_cast<unsigned long long>(rawDescWork[4]),
                static_cast<unsigned long long>(rawDescWork[5]),
                static_cast<unsigned long long>(rawDescWork[6]),
                static_cast<unsigned long long>(rawDescWork[7])));

            // Snapshot without reconciling mappings or draining deferred
            // unmaps. The title logical counters and section commitment are
            // separate accounting dimensions and must not be summed.
            if (const HMODULE xmem = GetModuleHandleW(L"xmem.dll")) {
                using QueryAccounting = BOOL (WINAPI*)(XMEM_COMPAT_MEMORY_ACCOUNTING*);
                const auto query = reinterpret_cast<QueryAccounting>(
                    GetProcAddress(xmem, "XMemCompatQueryMemoryAccounting"));
                XMEM_COMPAT_MEMORY_ACCOUNTING a{};
                if (query && query(&a)) {
                    appendFmt(std::snprintf(line, sizeof(line),
                        "[pc_compat][xmem_accounting] conventionalBytes=%llu physicalBytes=%llu virtualBytes=%llu "
                        "gpuOptimalBytes=%llu sectionCount=%llu sectionBytes=%llu sectionCommittedBytes=%llu "
                        "demandSectionBytes=%llu demandCommittedBytes=%llu\n",
                        static_cast<unsigned long long>(a.conventionalBytes),
                        static_cast<unsigned long long>(a.physicalBytes),
                        static_cast<unsigned long long>(a.virtualBytes),
                        static_cast<unsigned long long>(a.gpuOptimalBytes),
                        static_cast<unsigned long long>(a.sectionCount),
                        static_cast<unsigned long long>(a.sectionBytes),
                        static_cast<unsigned long long>(a.sectionCommittedBytes),
                        static_cast<unsigned long long>(a.demandSectionBytes),
                        static_cast<unsigned long long>(a.demandCommittedBytes)));
                }
            }
            AppendExecSubphaseAndVramTelemetryLines(out, msPerTick);
            {
                const auto allocStats = pc_compat::ScarlettCommandAllocator::GetRebuildStats();
                appendFmt(std::snprintf(
                    line, sizeof(line),
                    "[pc_compat][cmd_alloc_telemetry] "
                    "allocCreated=%llu allocResets=%llu allocRebuilds=%llu allocFail=%llu "
                    "allocFenceSkips=%llu allocClosedOpen=%llu allocMaxRes=%u allocThresh=%u "
                    "reclaimed(lists=%llu leases=%llu) "
                    "openList(kept=%llu resetSkip=%llu closeMismatch=%llu closeExec=%llu closeDestroy=%llu)\n",
                    static_cast<unsigned long long>(allocStats.createdCount),
                    static_cast<unsigned long long>(allocStats.totalResets),
                    static_cast<unsigned long long>(allocStats.rebuildCount),
                    static_cast<unsigned long long>(allocStats.rebuildFailures),
                    static_cast<unsigned long long>(allocStats.deferredFenceSkips),
                    static_cast<unsigned long long>(allocStats.deferredOpenClosed),
                    static_cast<unsigned>(allocStats.maxResetCount),
                    static_cast<unsigned>(allocStats.threshold),
                    static_cast<unsigned long long>(allocStats.reclaimedLists),
                    static_cast<unsigned long long>(allocStats.reclaimedLeases),
                    static_cast<unsigned long long>(g_openListOptTelemetry.keptOpen.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_openListOptTelemetry.resetSkips.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_openListOptTelemetry.closedByMismatch.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_openListOptTelemetry.closedByExec.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_openListOptTelemetry.closedByDestroy.load(std::memory_order_relaxed))));
            }
            cmdlist3d::AppendUmaMaterialTelemetryFields(out);
            {
                char memDomainBuf[384]{};
                if (cmdlist3d::FormatUmaMemoryDomainTelemetry(memDomainBuf, sizeof(memDomainBuf)) &&
                    memDomainBuf[0] != '\0') {
                    appendFmt(std::snprintf(line, sizeof(line), "[pc_compat][memory_domains] %s\n", memDomainBuf));
                }
            }

            const auto& pack = pc_compat::translated_shader_cache::PackCache::DefaultInstance();
            if (pack.IsLoaded()) {
                const auto& translated = pc_compat::scarlett_compute::GetTranslatedComputeDispatchCounters();
                const auto stats = pack.FormatTelemetryLine();
                const auto prewarm = pc_compat::translated_shader_cache::SnapshotComputePrewarmProgress();
                appendFmt(std::snprintf(line, sizeof(line),
                    "[pc_compat][compute_prewarm] queued=%llu outstanding=%llu ready=%llu failed=%llu cancelled=%llu prefetched=%llu adopted=%llu\n",
                    static_cast<unsigned long long>(prewarm.queued),
                    static_cast<unsigned long long>(prewarm.outstanding),
                    static_cast<unsigned long long>(prewarm.ready),
                    static_cast<unsigned long long>(prewarm.failed),
                    static_cast<unsigned long long>(prewarm.cancelled),
                    static_cast<unsigned long long>(prewarm.prefetched),
                    static_cast<unsigned long long>(prewarm.adopted)));
                const auto gfxPrewarm = pc_compat::translated_gfx::SnapshotGraphicsPrewarmProgress();
                appendFmt(std::snprintf(line, sizeof(line),
                    "[pc_compat][graphics_prewarm] queued=%llu outstanding=%llu ready=%llu failed=%llu stale=%llu cancelled=%llu\n",
                    static_cast<unsigned long long>(gfxPrewarm.queued),
                    static_cast<unsigned long long>(gfxPrewarm.outstanding),
                    static_cast<unsigned long long>(gfxPrewarm.ready),
                    static_cast<unsigned long long>(gfxPrewarm.failed),
                    static_cast<unsigned long long>(gfxPrewarm.stale),
                    static_cast<unsigned long long>(gfxPrewarm.cancelled)));
                pc_compat::translated_shader_cache::PipelineLibraryTelemetry libTel{};
                pc_compat::translated_shader_cache::PsoWorkerPoolTelemetry poolTel{};
                if (pc_compat::translated_shader_cache::SnapshotPrimaryPsoTelemetry(libTel, poolTel)) {
                    const auto internTel =
                        pc_compat::translated_shader_cache::SnapshotTranslationCacheTelemetry();
                    const auto ull = [](uint64_t v) noexcept { return static_cast<unsigned long long>(v); };
                    appendFmt(std::snprintf(line, sizeof(line),
                        "[pc_compat][pso_pipeline_telemetry] warm=%u serving=%u shards=%u "
                        "workers(cache=%u cold=%u screen=%u) queues(cache=%u cold=%u screen=%u) "
                        "mem(lim=%u commit=%u mod=%u) slowThr=%u boost=%llu defer=%llu "
                        "hits(load=%llu dedup=%llu store=%llu miss=%llu coalesced=%llu) dedupActive=%llu "
                        "intern(rsHit=%llu rsMiss=%llu rsEnt=%llu planHit=%llu planMiss=%llu planEnt=%llu) "
                        "stageUs(queue=%llu/%llu/%llu prep=%llu/%llu/%llu cache=%llu/%llu/%llu cold=%llu/%llu/%llu memThr=%llu/%llu/%llu)\n",
                        libTel.warmOnDisk ? 1u : 0u,
                        libTel.warmCacheServing ? 1u : 0u,
                        libTel.libraryShardCount,
                        poolTel.cacheLoadWorkers,
                        poolTel.coldCompileWorkers,
                        poolTel.screenWorkers,
                        poolTel.cacheQueueDepth,
                        poolTel.coldQueueDepth,
                        poolTel.screenQueueDepth,
                        poolTel.limitedHostRam ? 1u : 0u,
                        poolTel.commitPressure ? 1u : 0u,
                        poolTel.moderateMemoryPressure ? 1u : 0u,
                        poolTel.slowThrottleActive ? 1u : 0u,
                        ull(poolTel.priorityBoostCount),
                        ull(poolTel.memoryDeferRetryCount),
                        ull(libTel.loadedCount),
                        ull(libTel.lazyDedupHitCount),
                        ull(libTel.storedCount),
                        ull(libTel.compileMissCount),
                        ull(libTel.inFlightCoalescedCount),
                        ull(libTel.activeDedupEntries),
                        ull(internTel.rootSigInternHits),
                        ull(internTel.rootSigInternMisses),
                        ull(internTel.rootSigInternEntries),
                        ull(internTel.computePlanHits),
                        ull(internTel.computePlanMisses),
                        ull(internTel.computePlanEntries),
                        ull(libTel.queueWait.count), ull(libTel.queueWait.totalUs), ull(libTel.queueWait.maxUs),
                        ull(libTel.prepare.count), ull(libTel.prepare.totalUs), ull(libTel.prepare.maxUs),
                        ull(libTel.cacheLoad.count), ull(libTel.cacheLoad.totalUs), ull(libTel.cacheLoad.maxUs),
                        ull(libTel.coldCompile.count), ull(libTel.coldCompile.totalUs), ull(libTel.coldCompile.maxUs),
                        ull(libTel.memoryThrottle.count), ull(libTel.memoryThrottle.totalUs), ull(libTel.memoryThrottle.maxUs)));
                }
                UINT64 gfxIdx = 0ull, gfxInst = 0ull, gfxMesh = 0ull, gfxSkip = 0ull, gfxNoOv = 0ull;
                GetTranslatedGraphicsTelemetrySnapshot(gfxIdx, gfxInst, gfxMesh, gfxSkip, gfxNoOv);
                UINT64 indDraw = 0ull, indIdx = 0ull, indDisp = 0ull, indMesh = 0ull, indSkip = 0ull;
                GetTranslatedIndirectTelemetrySnapshot(indDraw, indIdx, indDisp, indMesh, indSkip);
                pc_compat::translated_gfx::TranslatedGraphicsSkipBreakdown gfxBk{};
                GetTranslatedGraphicsSkipBreakdown(gfxBk);
                appendFmt(std::snprintf(line, sizeof(line),
                    "[pc_compat][translated_pack_telemetry] %s csRecorded=%llu csSkipped=%llu "
                    "csSkip(heap=%llu ud=%llu[c=%llu tu=%llu tr=%llu th=%llu tl=%llu] rd=%llu va=%llu str=%llu al=%llu) "
                    "slotMemorySkip(direct=%llu indirect=%llu) "
                    "gfxIdx=%llu gfxInst=%llu gfxMesh=%llu gfxSkip=%llu gfxNoOv=%llu "
                    "indDraw=%llu indIdx=%llu indDisp=%llu indMesh=%llu indSkip=%llu\n",
                    stats.data(),
                    static_cast<unsigned long long>(translated.recorded.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(translated.skipped.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(translated.skipHeap.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(translated.skipUserData.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(translated.skipUdConst.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(translated.skipUdTableUnbound.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(translated.skipUdTableResolve.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(translated.skipUdTableHeapBound.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(translated.skipUdTableLimit.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(translated.skipRootDesc.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(translated.skipRootVa.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(translated.skipStride.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(translated.skipAlias.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(translated.skipSlotMemoryDirect.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(translated.skipSlotMemoryIndirect.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(gfxIdx),
                    static_cast<unsigned long long>(gfxInst),
                    static_cast<unsigned long long>(gfxMesh),
                    static_cast<unsigned long long>(gfxSkip),
                    static_cast<unsigned long long>(gfxNoOv),
                    static_cast<unsigned long long>(indDraw),
                    static_cast<unsigned long long>(indIdx),
                    static_cast<unsigned long long>(indDisp),
                    static_cast<unsigned long long>(indMesh),
                    static_cast<unsigned long long>(indSkip)));
                const auto& recording = GetPhaseProfileCounters();
                appendFmt(std::snprintf(line, sizeof(line),
                    "[pc_compat][recording_workload] gfxAttempts=%llu csAttempts=%llu indirectAttempts=%llu "
                    "nativeGfxDirect=%llu nativeCsTotal=%llu nativeGfxIndirectChunks=%llu nativeCsIndirectChunks=%llu\n",
                    static_cast<unsigned long long>(recording.graphicsRecordingAttempts.load()),
                    static_cast<unsigned long long>(recording.computeRecordingAttempts.load()),
                    static_cast<unsigned long long>(recording.indirectRecordingAttempts.load()),
                    static_cast<unsigned long long>(gfxIdx + gfxInst + gfxMesh),
                    static_cast<unsigned long long>(pc_compat::scarlett_compute::GetComputeDispatchCounters().nativeDispatches.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(GetNativeGraphicsIndirectChunkCount()),
                    static_cast<unsigned long long>(recording.indirectComputeChunks.load())));
                appendFmt(std::snprintf(line, sizeof(line),
                    "[pc_compat][uma_copy_sync] bufCpu=%llu bufGpu=%llu bufMirror=%llu "
                    "texCpu=%llu texGpu=%llu texSub=%llu cpuMB=%.2f slabs(gpu=%llu std=%llu) "
                    "barStagedMB=%.2f systemStagedMB=%.2f "
                    "bufRej(prx=%llu gwr=%llu dsc=%llu bnd=%llu acc=%llu stg=%llu) "
                    "texRej(prx=%llu gwr=%llu dsc=%llu bnd=%llu acc=%llu stg=%llu)\n",
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.bufCpuSrc.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.bufGpuSrc.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.bufDstMirror.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.texCpuSrc.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.texGpuSrc.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.texSubSrc.load(std::memory_order_relaxed)),
                    static_cast<double>(g_umaCopySyncTelemetry.cpuBytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.gpuUploadSlabs.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.stdUploadSlabs.load(std::memory_order_relaxed)),
                    static_cast<double>(g_umaCopySyncTelemetry.barCopyBytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
                    static_cast<double>(g_umaCopySyncTelemetry.systemCopyBytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.bufRejProxy.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.bufRejGpuWr.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.bufRejDesc.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.bufRejCpuBnd.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.bufRejCpuAcc.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.bufRejStage.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.texPlacedRejProxy.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.texPlacedRejGpuWr.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.texPlacedRejDesc.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.texPlacedRejCpuBnd.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.texPlacedRejCpuAcc.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(g_umaCopySyncTelemetry.texPlacedRejStage.load(std::memory_order_relaxed))));
                {
                    char bufRefLine[768]{};
                    if (FormatUmaBufferRefreshTelemetry(bufRefLine, sizeof(bufRefLine)) && bufRefLine[0] != '\0') {
                        out.append("[pc_compat][uma_buffer_refresh] ");
                        out.append(bufRefLine);
                        out.push_back('\n');
                    }
                    if (IsPhaseProfileEnabledFast()) {
                        char bufProfLine[768]{};
                        if (FormatUmaBufferRefreshProfTelemetry(bufProfLine, sizeof(bufProfLine), msPerTick) &&
                            bufProfLine[0] != '\0') {
                            out.append("[pc_compat][uma_refresh_prof] ");
                            out.append(bufProfLine);
                            out.push_back('\n');
                        }
                    }
                }
                UINT64 gfxTableOom = 0ull;
                UINT64 gfxTableInv = 0ull;
                GetTranslatedGfxTableResolveErrorCounts(gfxTableOom, gfxTableInv);
                appendFmt(std::snprintf(line, sizeof(line),
                    "[pc_compat][translated_gfx_skip_breakdown] rec=%llu pend=%llu c=%llu h=%llu "
                    "pNo=%llu pRtv=%llu pDsv=%llu pStr=%llu pOth=%llu top=%llu ia=%llu "
                    "str=%llu life=%llu bInv=%llu bH=%llu bT=%llu bVa=%llu tOom=%llu tInv=%llu\n",
                    static_cast<unsigned long long>(gfxBk.recording),
                    static_cast<unsigned long long>(gfxBk.pendingCustom),
                    static_cast<unsigned long long>(gfxBk.constant),
                    static_cast<unsigned long long>(gfxBk.heaps),
                    static_cast<unsigned long long>(gfxBk.providerNoPlan),
                    static_cast<unsigned long long>(gfxBk.providerRtv),
                    static_cast<unsigned long long>(gfxBk.providerDsv),
                    static_cast<unsigned long long>(gfxBk.providerStride),
                    static_cast<unsigned long long>(gfxBk.providerOther),
                    static_cast<unsigned long long>(gfxBk.topology),
                    static_cast<unsigned long long>(gfxBk.iaStage),
                    static_cast<unsigned long long>(gfxBk.strides),
                    static_cast<unsigned long long>(gfxBk.lifetime),
                    static_cast<unsigned long long>(gfxBk.bridgeInvalid),
                    static_cast<unsigned long long>(gfxBk.bridgeHeap),
                    static_cast<unsigned long long>(gfxBk.bridgeTable),
                    static_cast<unsigned long long>(gfxBk.bridgeRootVa),
                    static_cast<unsigned long long>(gfxTableOom),
                    static_cast<unsigned long long>(gfxTableInv)));
                {
                    char indSkipBuf[512]{};
                    FormatTranslatedIndirectSkipSummary(indSkipBuf, sizeof(indSkipBuf));
                    if (indSkipBuf[0] != '\0') {
                        appendFmt(std::snprintf(line, sizeof(line),
                            "[pc_compat][translated_indirect_skip_breakdown] %s\n", indSkipBuf));
                    }
                }
                {
                    char dropSampleBuf[2048]{};
                    FormatTranslatedComputeDropSummary(dropSampleBuf, sizeof(dropSampleBuf));
                    if (dropSampleBuf[0] != '\0') {
                        appendFmt(std::snprintf(line, sizeof(line),
                            "[pc_compat][translated_compute_drop_samples] %s\n", dropSampleBuf));
                    }
                }
                if (auto bridge = LockTelemetryDescriptorBridge()) {
                    const auto ms = bridge->GetCpuMirrorStats();
                    appendFmt(std::snprintf(line, sizeof(line),
                        "[pc_compat][cpu_mirror_telemetry] tableSyncs=%llu cbv=%llu srv=%llu uav=%llu "
                        "lazy=%llu null=%llu bindlessPages=%llu bindlessSlots=%llu ww=%llu "
                        "resOom=%llu resInv=%llu resDir=%llu resDyn=%llu poolDrain=%llu "
                        "bSweep(ovf=%llu frm=%llu z=%llu inc=%llu) "
                        "srvReuse(cand=%llu hit=%llu pCand=%llu pHit=%llu)\n",
                        static_cast<unsigned long long>(ms.tableSyncs),
                        static_cast<unsigned long long>(ms.cbvMirrored),
                        static_cast<unsigned long long>(ms.srvMirrored),
                        static_cast<unsigned long long>(ms.uavMirrored),
                        static_cast<unsigned long long>(ms.lazyMirrored),
                        static_cast<unsigned long long>(ms.nullSlots),
                        static_cast<unsigned long long>(ms.bindlessPages),
                        static_cast<unsigned long long>(ms.bindlessSlots),
                        static_cast<unsigned long long>(ms.writeWatchActive),
                        static_cast<unsigned long long>(ms.resolveOom),
                        static_cast<unsigned long long>(ms.resolveInv),
                        static_cast<unsigned long long>(ms.resolveDirectInPlace),
                        static_cast<unsigned long long>(ms.resolveDynLease),
                        static_cast<unsigned long long>(ms.poolPressureDrains),
                        static_cast<unsigned long long>(ms.bindlessSweepOverflow),
                        static_cast<unsigned long long>(ms.bindlessSweepFrame),
                        static_cast<unsigned long long>(ms.bindlessSweepZero),
                        static_cast<unsigned long long>(ms.bindlessIncDrains),
                        static_cast<unsigned long long>(ms.srvTableReuseCandidates),
                        static_cast<unsigned long long>(ms.srvTableReuseHits),
                        static_cast<unsigned long long>(ms.pendingSrvTableCandidates),
                        static_cast<unsigned long long>(ms.pendingSrvTableReuseHits)));
                    if (IsPhaseProfileEnabledFast()) {
                        appendFmt(std::snprintf(line, sizeof(line),
                            "[pc_compat][ud_resolve_prof] setup=%.2fms sync=%.2fms(dir=%.2fms[pend=%.2fms defTex=%.2fms] cbv=%.2fms mat=%.2fms) copy=%.2fms popOther=%.2fms "
                            "cnt(copyRuns=%llu stripeLocks=%llu syncCalls=%llu[dir=%llu cbv=%llu mat=%llu])\n",
                            static_cast<double>(ms.profUdSetupTicks) * msPerTick,
                            static_cast<double>(ms.profUdSyncTicks) * msPerTick,
                            static_cast<double>(ms.profUdSyncDirTicks) * msPerTick,
                            static_cast<double>(ms.profUdSyncPendTicks) * msPerTick,
                            static_cast<double>(ms.profUdSyncDefTexTicks) * msPerTick,
                            static_cast<double>(ms.profUdSyncCbvTicks) * msPerTick,
                            static_cast<double>(ms.profUdSyncMatTicks) * msPerTick,
                            static_cast<double>(ms.profUdCopyTicks) * msPerTick,
                            static_cast<double>(ms.profUdPopOtherTicks) * msPerTick,
                            static_cast<unsigned long long>(ms.profUdCopyRuns),
                            static_cast<unsigned long long>(ms.profUdStripeLocks),
                            static_cast<unsigned long long>(ms.profUdSyncCalls),
                            static_cast<unsigned long long>(ms.profUdSyncDirCalls),
                            static_cast<unsigned long long>(ms.profUdSyncCbvCalls),
                            static_cast<unsigned long long>(ms.profUdSyncMatCalls)));
                    }
                    const auto epochs = bridge->SnapshotMirrorEpochs();
                    for (const auto& entry : bridge->SnapshotDescriptorPools()) {
                        const auto& pool = entry.pool;
                        appendFmt(std::snprintf(line, sizeof(line),
                            "[pc_compat][descriptor_pool_telemetry] heapId=%llu heapType=%u base=%u "
                            "capacity=%u used=%u peakUsed=%u free=%u minFree=%u largestFreeRun=%u freeRuns=%u "
                            "liveLeases=%u peakLiveLeases=%u totalAllocCount=%llu totalReleaseCount=%llu "
                            "highEndAllocCount=%llu lowEndAllocCount=%llu pressureDrainCalls=%llu "
                            "pressureDrainSucceeded=%llu pressureDrainFailed=%llu activeShareHits=%llu\n",
                            static_cast<unsigned long long>(entry.heapId), static_cast<UINT>(entry.type),
                            entry.baseSlot, pool.capacity, pool.usedSlots, pool.peakUsedSlots, pool.freeSlots,
                            pool.minFreeSlots, pool.largestFreeRun, pool.freeRunCount, pool.liveLeaseCount,
                            pool.peakLiveLeaseCount, static_cast<unsigned long long>(pool.totalAllocCount),
                            static_cast<unsigned long long>(pool.totalReleaseCount),
                            static_cast<unsigned long long>(pool.highEndAllocCount),
                            static_cast<unsigned long long>(pool.lowEndAllocCount),
                            static_cast<unsigned long long>(pool.pressureDrainCalls),
                            static_cast<unsigned long long>(pool.pressureDrainSucceeded),
                            static_cast<unsigned long long>(pool.pressureDrainFailed),
                            static_cast<unsigned long long>(pool.activeShareHits)));
                        appendFmt(std::snprintf(line, sizeof(line),
                            "[pc_compat][descriptor_pool_diag] heapId=%llu "
                            "peakBuckets(1=%u/%u 2-16=%u/%u 17-64=%u/%u 65-128=%u/%u 129-256=%u/%u >256=%u/%u) "
                            "share(liveRec=%llu epRej=%llu prefShort=%llu cbvVaDiff=%llu evict=%llu/%llu "
                            "unshare[half=%llu nonTok=%llu cbvLim=%llu cbvFail=%llu ep=%llu]) "
                            "epochs(dir=%llu inv=%llu rec=%llu tex=%llu top=%llu)\n",
                            static_cast<unsigned long long>(entry.heapId),
                            pool.peakBucketLeases[0], pool.peakBucketSlots[0],
                            pool.peakBucketLeases[1], pool.peakBucketSlots[1],
                            pool.peakBucketLeases[2], pool.peakBucketSlots[2],
                            pool.peakBucketLeases[3], pool.peakBucketSlots[3],
                            pool.peakBucketLeases[4], pool.peakBucketSlots[4],
                            pool.peakBucketLeases[5], pool.peakBucketSlots[5],
                            static_cast<unsigned long long>(pool.shareLiveRecHits),
                            static_cast<unsigned long long>(pool.shareEpochReject),
                            static_cast<unsigned long long>(pool.sharePrefixShort),
                            static_cast<unsigned long long>(pool.shareKeyDiffCbvOnly),
                            static_cast<unsigned long long>(pool.shareSrcEvicts),
                            static_cast<unsigned long long>(pool.shareContentEvicts),
                            static_cast<unsigned long long>(pool.shareNotShareHalf),
                            static_cast<unsigned long long>(pool.shareNotShareNonTok),
                            static_cast<unsigned long long>(pool.shareNotShareCbvLim),
                            static_cast<unsigned long long>(pool.shareNotShareCbvFail),
                            static_cast<unsigned long long>(pool.shareNotShareEpoch),
                            static_cast<unsigned long long>(epochs.directMirror),
                            static_cast<unsigned long long>(epochs.vaInvalidation),
                            static_cast<unsigned long long>(epochs.recordEvict),
                            static_cast<unsigned long long>(epochs.deferredTexEvict),
                            static_cast<unsigned long long>(epochs.vaTopology)));
                    }
                    appendFmt(std::snprintf(line, sizeof(line),
                        "[pc_compat][srv_table_reuse] candidates=%llu hits=%llu pendingCandidates=%llu pendingHits=%llu\n",
                        static_cast<unsigned long long>(ms.srvTableReuseCandidates),
                        static_cast<unsigned long long>(ms.srvTableReuseHits),
                        static_cast<unsigned long long>(ms.pendingSrvTableCandidates),
                        static_cast<unsigned long long>(ms.pendingSrvTableReuseHits)));
                }
                char rtvMismatchBuf[512]{};
                FormatTranslatedRtvMismatchSummary(rtvMismatchBuf, sizeof(rtvMismatchBuf));
                if (rtvMismatchBuf[0] != '\0') {
                    appendFmt(std::snprintf(line, sizeof(line),
                        "[pc_compat][translated_rtv_mismatch] %s\n", rtvMismatchBuf));
                }
            }

            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][frame_stats_all] presents=%llu samples=%llu dt_median_ms=%.2f dt_p95_ms=%.2f "
                "dt_p99_ms=%.2f dt_avg_ms=%.2f dt_min_ms=%.2f dt_max_ms=%.2f fps_median=%.1f fps_avg=%.1f "
                "pres_avg_ms=%.2f reclaim_avg_ms=%.2f\n",
                static_cast<unsigned long long>(allSnap.totalFrames),
                static_cast<unsigned long long>(allSnap.totalSamples),
                allStats.medianMs, allStats.p95Ms, allStats.p99Ms,
                allStats.avgMs, allStats.minMs, allStats.maxMs,
                allStats.fpsMedian, allStats.fpsAvg,
                allStats.presAvgMs, allStats.reclaimAvgMs));

            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][frame_stats_3d] frames=%llu samples=%llu dt_median_ms=%.2f dt_p95_ms=%.2f "
                "dt_p99_ms=%.2f dt_avg_ms=%.2f dt_min_ms=%.2f dt_max_ms=%.2f fps_median=%.1f fps_avg=%.1f "
                "gb_draws_total=%llu gb_draws_max=%llu pres_avg_ms=%.2f reclaim_avg_ms=%.2f\n",
                static_cast<unsigned long long>(s3dSnap.totalFrames),
                static_cast<unsigned long long>(s3dSnap.totalSamples),
                s3dStats.medianMs, s3dStats.p95Ms, s3dStats.p99Ms,
                s3dStats.avgMs, s3dStats.minMs, s3dStats.maxMs,
                s3dStats.fpsMedian, s3dStats.fpsAvg,
                static_cast<unsigned long long>(s3dSnap.gbDrawsTotal),
                static_cast<unsigned long long>(s3dSnap.gbDrawsMax),
                s3dStats.presAvgMs, s3dStats.reclaimAvgMs));

            const auto& presProf = pc_compat::GetScarlettPresentTimingProfile();
            const UINT64 pres3dCount = presProf.pres3dCount.load(std::memory_order_relaxed);
            const UINT64 pres3dWaitTicksSum = presProf.pres3dWaitTicksSum.load(std::memory_order_relaxed);
            const UINT64 pres3dWaitTicksMax = presProf.pres3dWaitTicksMax.load(std::memory_order_relaxed);
            const UINT64 pres3dWaitBlocked = presProf.pres3dWaitBlockedCount.load(std::memory_order_relaxed);
            const UINT64 pres3dCallTicksSum = presProf.pres3dCallTicksSum.load(std::memory_order_relaxed);
            const UINT64 pres3dCallTicksMax = presProf.pres3dCallTicksMax.load(std::memory_order_relaxed);
            const UINT64 presUiCount = presProf.presUiCount.load(std::memory_order_relaxed);
            const UINT64 presUiWaitTicksSum = presProf.presUiWaitTicksSum.load(std::memory_order_relaxed);
            const UINT64 presUiCallTicksSum = presProf.presUiCallTicksSum.load(std::memory_order_relaxed);

            const double pres3dWaitAvgMs = (pres3dCount > 0ull)
                ? (static_cast<double>(pres3dWaitTicksSum) * msPerTick / static_cast<double>(pres3dCount))
                : 0.0;
            const double pres3dWaitMaxMs = static_cast<double>(pres3dWaitTicksMax) * msPerTick;
            const double pres3dCallAvgMs = (pres3dCount > 0ull)
                ? (static_cast<double>(pres3dCallTicksSum) * msPerTick / static_cast<double>(pres3dCount))
                : 0.0;
            const double pres3dCallMaxMs = static_cast<double>(pres3dCallTicksMax) * msPerTick;
            const double presUiWaitAvgMs = (presUiCount > 0ull)
                ? (static_cast<double>(presUiWaitTicksSum) * msPerTick / static_cast<double>(presUiCount))
                : 0.0;
            const double presUiCallAvgMs = (presUiCount > 0ull)
                ? (static_cast<double>(presUiCallTicksSum) * msPerTick / static_cast<double>(presUiCount))
                : 0.0;

            double pres3dWaitMedianMs = 0.0;
            const UINT64 waitSeq = presProf.pres3dWaitSampleWriteSeq.load(std::memory_order_relaxed);
            const size_t waitSampleCount = static_cast<size_t>(
                (std::min<UINT64>)(waitSeq, pc_compat::ScarlettPresentTimingProfile::kWaitSampleCapacity));
            if (waitSampleCount > 0u) {
                std::vector<float>& waitSamplesMs = waitSamplesScratch_;
                waitSamplesMs.clear();
                if (waitSamplesMs.capacity() < waitSampleCount) {
                    waitSamplesMs.reserve(waitSampleCount);
                }
                for (size_t i = 0u; i < waitSampleCount; ++i) {
                    const uint32_t us = presProf.pres3dWaitUsSamples[i].load(std::memory_order_relaxed);
                    waitSamplesMs.push_back(static_cast<float>(us) * 0.001f);
                }
                std::sort(waitSamplesMs.begin(), waitSamplesMs.end());
                pres3dWaitMedianMs = ComputeLinearPercentile(waitSamplesMs, 0.50);
            }

            const double non3dGapAvgMs = (snapConsecutive3dIntervals > 0ull)
                ? (snapNon3dGapTotalMs / static_cast<double>(snapConsecutive3dIntervals))
                : 0.0;

            const auto& gpuProf = pc_compat::GetScarlettGpuTimestampProfile();
            const pc_compat::GpuUtilizationSnapshot gpuUtil = gpuProf.GetUtilizationSnapshot3d();
            const UINT64 gpuFreqHz = gpuUtil.gpuFrequencyHz;
            const UINT64 gpuSamples3d = gpuUtil.frameSamples3d;
            const double gpuMsPerTick = (gpuFreqHz > 0ull) ? (1000.0 / static_cast<double>(gpuFreqHz)) : 0.0;
            const double gpuCopyAvgMs = (gpuFreqHz > 0ull && gpuSamples3d > 0ull)
                ? (static_cast<double>(gpuProf.presentCopyTicksSum3d.load(std::memory_order_relaxed)) * gpuMsPerTick /
                   static_cast<double>(gpuSamples3d))
                : 0.0;
            const UINT64 rbFreqHz = gpuProf.readbackFrequencyHz.load(std::memory_order_relaxed);
            const UINT64 rbSamples = gpuProf.readbackSamples.load(std::memory_order_relaxed);
            const double gpuReadbackAvgMs = (rbFreqHz > 0ull && rbSamples > 0ull)
                ? (static_cast<double>(gpuProf.readbackDeltaTicksSum.load(std::memory_order_relaxed)) *
                   (1000.0 / static_cast<double>(rbFreqHz)) / static_cast<double>(rbSamples))
                : 0.0;

            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][frame_stats_3d_wait] frames_3d=%llu pres_wait_median_ms=%.2f pres_wait_avg_ms=%.2f "
                "pres_wait_max_ms=%.2f pres_wait_blocked=%llu pres_call_avg_ms=%.2f pres_call_max_ms=%.2f "
                "pres_ui_wait_avg_ms=%.2f pres_ui_call_avg_ms=%.2f non_3d_gap_ms=%.2f non_3d_gap_max_ms=%.2f "
                "non_3d_gap_frames=%llu gpu_frame_avg_ms=%.2f gpu_frame_max_ms=%.2f gpu_copy_avg_ms=%.2f "
                "gpu_ts_samples=%llu gpu_readback_avg_ms=%.2f gpu_readback_samples=%llu "
                "gpu_active_avg_ms=%.2f gpu_busy_pct=%.1f\n",
                static_cast<unsigned long long>(pres3dCount),
                pres3dWaitMedianMs, pres3dWaitAvgMs, pres3dWaitMaxMs,
                static_cast<unsigned long long>(pres3dWaitBlocked),
                pres3dCallAvgMs, pres3dCallMaxMs,
                presUiWaitAvgMs, presUiCallAvgMs,
                non3dGapAvgMs, snapNon3dGapMaxMs,
                static_cast<unsigned long long>(snapNon3dGapFrames),
                gpuUtil.frameSpanMs, gpuUtil.frameSpanMaxMs, gpuCopyAvgMs,
                static_cast<unsigned long long>(gpuSamples3d),
                gpuReadbackAvgMs,
                static_cast<unsigned long long>(rbSamples),
                gpuUtil.activeGpuMs,
                gpuUtil.gpuBusyPct));

            AppendFrameExecutionSamples(out);
            const auto rbStats = pc_compat::SnapshotPlacedBufferReadbackStats();
            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][cmdlist_counters] closes=%llu close_fail=%llu rec_fail=%llu clear_rtv=%llu "
                "clear_dsv=%llu barriers=%llu copy_mem=%llu frame_markers=%llu completions=%llu timestamps=%llu "
                "rb_q=%llu rb_pub=%llu rb_drop=%llu rb_fail=%llu rb_big=%llu rb_bytes=%llu\n",
                static_cast<unsigned long long>(SumCounter(&CounterStripe::closes)),
                static_cast<unsigned long long>(SumCounter(&CounterStripe::closeFailures)),
                static_cast<unsigned long long>(SumCounter(&CounterStripe::recordingFailures)),
                static_cast<unsigned long long>(SumCounter(&CounterStripe::clearRtvs)),
                static_cast<unsigned long long>(SumCounter(&CounterStripe::clearDsvs)),
                static_cast<unsigned long long>(SumCounter(&CounterStripe::barriers)),
                static_cast<unsigned long long>(SumCounter(&CounterStripe::copyMem)),
                static_cast<unsigned long long>(SumCounter(&CounterStripe::frameMarkers)),
                static_cast<unsigned long long>(SumCounter(&CounterStripe::completions)),
                static_cast<unsigned long long>(SumCounter(&CounterStripe::timestamps)),
                static_cast<unsigned long long>(rbStats.queued),
                static_cast<unsigned long long>(rbStats.published),
                static_cast<unsigned long long>(rbStats.droppedRemap),
                static_cast<unsigned long long>(rbStats.failed),
                static_cast<unsigned long long>(rbStats.rejectedTooLarge),
                static_cast<unsigned long long>(rbStats.publishedBytes)));

            const UINT64 firstFailure = firstRecordingFailure_.load(std::memory_order_relaxed);
            if (firstFailure) {
                appendFmt(std::snprintf(line, sizeof(line),
                    "[pc_compat][cmdlist_first_failure] slot=0x%X hr=0x%08lX\n",
                    static_cast<UINT>(firstFailure >> 32), static_cast<DWORD>(firstFailure)));
            }

            appendFmt(std::snprintf(
                line, sizeof(line),
                "[pc_compat][scene3d_counters] frame_counter=%llu scene3d_presented=%llu\n",
                static_cast<unsigned long long>(latestFc),
                static_cast<unsigned long long>(latestS3dPres)));

            WriteTelemetryAtomic(path, out);
            if (pack.IsLoaded() && Enabled(L"PC_COMPAT_D3D12_SHADER_AUDIT")) {
                const auto entries = pack.SnapshotAuditEntries();
                constexpr char hex[] = "0123456789abcdef";
                const auto appendSha = [&](std::string& target, const auto& sha) {
                    for (uint8_t byte : sha) {
                        target += hex[byte >> 4u];
                        target += hex[byte & 0x0fu];
                    }
                };
                if (!entries.empty()) {
                    std::string audit;
                    audit.reserve(entries.size() * 128u);
                    for (const auto& entry : entries) {
                        char sha[65]{};
                        for (size_t i = 0u; i < entry.sourceSha256.size(); ++i) {
                            sha[i * 2u] = hex[entry.sourceSha256[i] >> 4u];
                            sha[i * 2u + 1u] = hex[entry.sourceSha256[i] & 0x0fu];
                        }
                        const int len = std::snprintf(line, sizeof(line),
                            "stage=%u inPack=%u sha=%s feat=0x%03X rej=0x%03X hits=%u\n",
                            static_cast<UINT>(entry.stage), entry.foundInPack ? 1u : 0u,
                            sha, static_cast<UINT>(entry.featureMask),
                            static_cast<UINT>(entry.rejectedFeatureBits), entry.hitCount);
                        if (len > 0 && static_cast<size_t>(len) < sizeof(line)) {
                            audit.append(line, static_cast<size_t>(len));
                        }
                    }
                    WriteTelemetryAtomic(path + L".shaders.txt", audit);
                }
                const auto pairs = pack.SnapshotMissingMeshPairs();
                if (!pairs.empty()) {
                    std::string manifest;
                    manifest.reserve(pairs.size() * 130u);
                    for (const auto& pair : pairs) {
                        appendSha(manifest, pair.mesh);
                        manifest += '\t';
                        appendSha(manifest, pair.pixel);
                        manifest += '\n';
                    }
                    WriteTelemetryAtomic(path + L".mesh_pairs.tsv", manifest);
                }
            }
            lastFlushQpc_.store(now, std::memory_order_relaxed);
        } catch (...) {
        }
        flushInProgress_.store(false, std::memory_order_release);
    }

    CounterStripe& CurrentStripe() noexcept
    {
        thread_local CounterStripe* tlStripePtr = nullptr;
        if (!tlStripePtr) {
            const uint32_t idx = nextStripe_.fetch_add(1u, std::memory_order_relaxed) &
                                 static_cast<uint32_t>(kCounterStripeCount - 1u);
            tlStripePtr = &stripes_[idx];
        }
        return *tlStripePtr;
    }

    UINT64 SumCounter(std::atomic<UINT64> CounterStripe::* member) const noexcept
    {
        UINT64 total = 0ull;
        for (const auto& stripe : stripes_) {
            total += (stripe.*member).load(std::memory_order_relaxed);
        }
        return total;
    }

    void Reset3dGapLocked() noexcept
    {
        hasSeen3dFrame_ = false;
        pendingNon3dGapMs_ = 0.0;
        pendingNon3dFrames_ = 0ull;
        consecutive3dIntervals_ = 0ull;
        non3dGapTotalMs_ = 0.0;
        non3dGapMaxMs_ = 0.0;
        non3dFramesBetween3dTotal_ = 0ull;
    }

    void Record3dGapLocked(bool is3d, double dtMs) noexcept
    {
        if (is3d) {
            if (hasSeen3dFrame_) {
                ++consecutive3dIntervals_;
                non3dGapTotalMs_ += pendingNon3dGapMs_;
                if (pendingNon3dGapMs_ > non3dGapMaxMs_) {
                    non3dGapMaxMs_ = pendingNon3dGapMs_;
                }
                non3dFramesBetween3dTotal_ += pendingNon3dFrames_;
            } else {
                hasSeen3dFrame_ = true;
            }
            pendingNon3dGapMs_ = 0.0;
            pendingNon3dFrames_ = 0ull;
        } else if (hasSeen3dFrame_) {
            if (dtMs > 0.0 && std::isfinite(dtMs)) {
                pendingNon3dGapMs_ += dtMs;
            }
            ++pendingNon3dFrames_;
        }
    }

    bool ShouldPeriodicFlush(UINT64 now) const noexcept
    {
        const UINT64 prev = lastFlushQpc_.load(std::memory_order_relaxed);
        if (now < prev) {
            return false;
        }
        const UINT64 freq = QueryPerfFreqCached();
        // First flush after 1 second so short timeout runs capture data; then every 2 seconds off-thread.
        const UINT64 intervalTicks = (flushCount_.load(std::memory_order_relaxed) == 0ull)
            ? freq
            : (freq * 2ull);
        return (now - prev) >= intervalTicks;
    }

    UINT64 startQpc_ = 0ull;
    std::atomic<UINT64> lastFlushQpc_{0ull};
    std::atomic<UINT64> flushCount_{0ull};
    std::atomic<bool> flushInProgress_{false};
    std::atomic<bool> exitFlushed_{false};
    std::atomic<uint32_t> workerState_{0u}; // 0=uninit, 1=starting, 2=running, 3=stopped/failed
    std::atomic<bool> flushRequested_{false};
    std::atomic<bool> stopWorker_{false};
    HANDLE flushEvent_ = nullptr;
    HANDLE workerThread_ = nullptr;
    std::atomic<UINT64> cachedObservedFrameCounter_{0ull};
    std::atomic<uint32_t> nextStripe_{0u};
    std::array<CounterStripe, kCounterStripeCount> stripes_{};
    std::atomic<UINT64> firstRecordingFailure_{0ull};
    std::atomic<bool> hasDirectPresentAtomic_{false};
    mutable SRWLOCK frameLock_ = SRWLOCK_INIT;
    bool hasDirectPresent_ = false;
    bool first3dFlushTriggered_ = false;
    UINT64 lastPresentQpc_ = 0ull;
    UINT64 lastObservedFrameCounter_ = 0ull;
    UINT64 lastObservedFrameQpc_ = 0ull;
    std::atomic<UINT64> latestFrameCounter_{0ull};
    std::atomic<UINT64> latestScene3dPresented_{0ull};
    std::atomic<UINT64> lastSeenTranslated3dDraws_{0ull};
    std::atomic<UINT64> pendingTranslated3dDraws_{0ull};
    bool hasSeen3dFrame_ = false;
    double pendingNon3dGapMs_ = 0.0;
    UINT64 pendingNon3dFrames_ = 0ull;
    UINT64 consecutive3dIntervals_ = 0ull;
    double non3dGapTotalMs_ = 0.0;
    double non3dGapMaxMs_ = 0.0;
    UINT64 non3dFramesBetween3dTotal_ = 0ull;
    struct FrameExecutionSample {
        UINT64 present = 0;
        UINT64 presentsSince3d = 0;
        UINT64 draws = 0;
        UINT64 dispatches = 0;
        UINT64 retiredObjects = 0;
        double dtMs = 0;
        double intervalMs = 0;
        double computeMs = 0;
        double submitMs = 0;
        std::array<queue_state_detail::QueueExecutionCounts, 3> queues{};
    };

    void AppendFrameExecutionSamples(std::string& out)
    {
        decltype(frameExecutionSamples_) samples{};
        UINT64 count = 0;
        {
            SrwSharedGuard lock(frameLock_);
            count = frameExecutionCount_;
            if (!count) return;
            samples = frameExecutionSamples_;
        }
        const UINT64 first = count - (std::min<UINT64>)(count, samples.size());
        for (UINT64 i = first; i < count; ++i) {
            const auto& sample = samples[i % samples.size()];
            const auto& direct = sample.queues[0];
            const auto& compute = sample.queues[1];
            const auto& copy = sample.queues[2];
            const auto ull = [](UINT64 value) { return static_cast<unsigned long long>(value); };
            char row[512]{};
            const int len = std::snprintf(row, sizeof(row),
                "[pc_compat][frame_execution] present=%llu presentGap=%llu dtMs=%.2f intervalMs=%.2f "
                "draws=%llu dispatches=%llu computeMs=%.2f submitMs=%.2f retiredObjects=%llu "
                "direct=%llu/%llu/%llu compute=%llu/%llu/%llu copy=%llu/%llu/%llu batchedPrologues=%llu\n",
                ull(sample.present), ull(sample.presentsSince3d), sample.dtMs, sample.intervalMs,
                ull(sample.draws), ull(sample.dispatches), sample.computeMs, sample.submitMs,
                ull(sample.retiredObjects), ull(direct.calls), ull(direct.batches), ull(direct.drained),
                ull(compute.calls), ull(compute.batches), ull(compute.drained), ull(copy.calls),
                ull(copy.batches), ull(copy.drained), ull(direct.prologues + compute.prologues + copy.prologues));
            if (len > 0 && static_cast<size_t>(len) < sizeof(row)) out.append(row, static_cast<size_t>(len));
        }
    }

    std::array<FrameExecutionSample, 96> frameExecutionSamples_{};
    std::array<queue_state_detail::QueueExecutionCounts, 3> previousQueueCounts_{};
    UINT64 frameExecutionCount_ = 0;
    UINT64 lastProfiledPresent_ = 0;
    UINT64 lastProfiledQpc_ = 0;
    UINT64 previousComputeTicks_ = 0;
    UINT64 previousSubmitTicks_ = 0;
    UINT64 previousRetiredObjects_ = 0;
    UINT64 previousDispatches_ = 0;
    FrameTimingSeries allFrames_{};
    FrameTimingSeries scene3dFrames_{};
    FrameSeriesSnapshot allSnapScratch_{};
    FrameSeriesSnapshot s3dSnapScratch_{};
    std::vector<float> waitSamplesScratch_;
    std::string outBufScratch_;
};

InProcessTelemetryCollector& GetTelemetryCollector() noexcept
{
    static InProcessTelemetryCollector s_collector;
    static const bool s_atexitArmed = []() noexcept {
        std::atexit([]() { s_collector.Flush(true); });
        return true;
    }();
    (void)s_atexitArmed;
    return s_collector;
}

} // namespace

namespace cmdlist_telemetry {

// Suppress hot-path OutputDebugStringA whenever PC_COMPAT_TRACE=0 or
// PC_COMPAT_TELEMETRY_FILE is enabled (in-process low-overhead telemetry mode).
bool ShouldEmitHotDebugTrace() noexcept
{
    return pc_compat::TraceEnabled() && !TelemetryFileEnabled();
}

void IncRecordingFailures(UINT slot, HRESULT hr) noexcept
{
    GetTelemetryCollector().IncRecordingFailures(slot, hr);
}

void IncClearRtvs() noexcept { GetTelemetryCollector().IncClearRtvs(); }
void IncClearDsvs() noexcept { GetTelemetryCollector().IncClearDsvs(); }
void IncBarriers() noexcept { GetTelemetryCollector().IncBarriers(); }
void IncCopyMem() noexcept { GetTelemetryCollector().IncCopyMem(); }
void IncFrameMarkers() noexcept { GetTelemetryCollector().IncFrameMarkers(); }
void IncCompletions() noexcept { GetTelemetryCollector().IncCompletions(); }
void IncTimestamps() noexcept { GetTelemetryCollector().IncTimestamps(); }

void OnClose(const ActivePassSharedState* shared, bool failed) noexcept
{
    GetTelemetryCollector().OnClose(shared, failed);
}

void Flush(bool isExit) noexcept { GetTelemetryCollector().Flush(isExit); }

} // namespace cmdlist_telemetry

void RegisterTelemetryDescriptorBridge(const std::shared_ptr<pc_compat::ScarlettDescriptorBridge>& bridge) noexcept
{
    AcquireSRWLockExclusive(&g_telemetryDescriptorBridgeLock);
    g_telemetryDescriptorBridge = bridge;
    ReleaseSRWLockExclusive(&g_telemetryDescriptorBridgeLock);
}

void RecordPresentTelemetry(UINT64 gbDraws, bool isScene3dActive,
                            double presMs, double reclaimMs) noexcept
{
    GetTelemetryCollector().RecordDirectPresent(gbDraws, isScene3dActive, presMs, reclaimMs);
}

} // namespace pc_compat::d3d12_internal
